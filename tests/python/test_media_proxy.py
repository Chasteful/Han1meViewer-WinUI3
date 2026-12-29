"""Tests for hanime::MediaProxy and the pure HLS helpers in namespace hanime::media.

Ported from tests/test_media_proxy.cpp.  The pure tests cover RFC 3986 relative
resolution, URI="..." attribute rewriting and full playlist rewriting (bare
URIs, key/map/media/i-frame/session URIs, query strings, data URLs, CRLF, BOM).
Loopback tests start a tiny raw upstream HTTP server and drive the real proxy
over 127.0.0.1: mocked redirects, nested master/media playlists, AES key,
byte-range segment/video requests, HEAD, OPTIONS, CORS, cookie/UA/Referer
forwarding, chunked responses, error paths and clean stop/restart.

The production C++ code is reached through the prebuilt native test bridge
(see tests/native/proxy_bridge.cpp); Python owns the server and the assertions.
"""
from __future__ import annotations

import socket
import socketserver
import threading
import time

from hanime_harness import (
    call,
    check,
    contains,
    eq,
    ne,
    not_contains,
    raises_error,
    test,
)


# ---------------------------------------------------------------------------
# Helpers mirroring the old C++ test helpers
# ---------------------------------------------------------------------------

def enc(s: str) -> str:
    """Same encoding the proxy produces for the `u` query value (RFC 3986 unreserved)."""
    hexdigits = "0123456789ABCDEF"
    out: list[str] = []
    for b in s.encode("utf-8"):
        c = chr(b)
        if ("A" <= c <= "Z") or ("a" <= c <= "z") or ("0" <= c <= "9") or c in "-._~":
            out.append(c)
        else:
            out.append("%" + hexdigits[b >> 4] + hexdigits[b & 0x0F])
    return "".join(out)


def P(abs_url: str) -> str:
    """Fake resolver used by pure helper tests: wraps http(s) URLs in P(...)."""
    if abs_url.startswith("http://") or abs_url.startswith("https://"):
        return "P(" + abs_url + ")"
    return abs_url


# ---------------------------------------------------------------------------
# Raw upstream HTTP server (one request per connection, handler-provided raw
# response).  Used to verify exactly what the proxy sends upstream.
# ---------------------------------------------------------------------------

class UpstreamRequest:
    def __init__(self, method: str, target: str,
                 headers: list[tuple[str, str]]) -> None:
        self.method = method
        self.target = target
        self.headers = headers

    def header(self, lower_name: str) -> str:
        for name, value in self.headers:
            if name == lower_name:
                return value
        return ""


class _ThreadingServer(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True
    block_on_close = False
    request_queue_size = 64


class _RawHandler(socketserver.BaseRequestHandler):
    def handle(self) -> None:
        conn = self.request
        conn.settimeout(10.0)
        raw = b""
        while b"\r\n\r\n" not in raw and len(raw) < 65536:
            try:
                chunk = conn.recv(2048)
            except OSError:
                break
            if not chunk:
                break
            raw += chunk
        if not raw:
            return

        text = raw.decode("latin-1")
        line_end = text.find("\r\n")
        request_line = text[:line_end] if line_end != -1 else text
        sp1 = request_line.find(" ")
        sp2 = request_line.find(" ", sp1 + 1) if sp1 != -1 else -1
        method = request_line[:sp1] if sp1 != -1 else ""
        target = request_line[sp1 + 1:sp2] if sp2 != -1 else ""
        headers: list[tuple[str, str]] = []
        pos = len(text) if line_end == -1 else line_end + 2
        while pos < len(text):
            next_ = text.find("\r\n", pos)
            if next_ == -1 or next_ == pos:
                break
            line = text[pos:next_]
            colon = line.find(":")
            if colon != -1:
                headers.append(
                    (line[:colon].lower(), line[colon + 1:].strip(" \t"))
                )
            pos = next_ + 2

        req = UpstreamRequest(method, target, headers)
        handler = self.server.raw_server._record_request(req)  # type: ignore[attr-defined]
        response = b""
        if handler is not None:
            try:
                response = handler(req)
            except Exception:
                response = (
                    b"HTTP/1.1 500 Internal Server Error\r\n"
                    b"Content-Length: 0\r\nConnection: close\r\n\r\n"
                )
        if not response:
            response = (
                b"HTTP/1.1 404 Not Found\r\n"
                b"Content-Length: 0\r\nConnection: close\r\n\r\n"
            )
        try:
            conn.sendall(response)
        except OSError:
            pass


class RawServer:
    def __init__(self) -> None:
        self._lock = threading.Lock()
        self._handler = None
        self._requests: list[UpstreamRequest] = []
        self._server = _ThreadingServer(("127.0.0.1", 0), _RawHandler)
        self._server.raw_server = self  # type: ignore[attr-defined]
        self.port = self._server.server_address[1]
        self._thread = threading.Thread(
            target=self._server.serve_forever,
            kwargs={"poll_interval": 0.05},
            daemon=True,
        )
        self._thread.start()

    def _record_request(self, req: UpstreamRequest):
        with self._lock:
            self._requests.append(req)
            return self._handler

    def set_handler(self, handler) -> None:
        with self._lock:
            self._handler = handler

    def requests(self) -> list[UpstreamRequest]:
        with self._lock:
            return list(self._requests)

    def clear_requests(self) -> None:
        with self._lock:
            self._requests.clear()

    def stop(self) -> None:
        self._server.shutdown()
        self._server.server_close()
        self._thread.join(timeout=5)


def build_response(status: int, reason: str,
                   headers: list[tuple[str, str]], body: bytes,
                   omit_body: bool = False) -> bytes:
    head = f"HTTP/1.1 {status} {reason}\r\n"
    has_len = False
    for name, value in headers:
        if name.lower() == "content-length":
            has_len = True
        head += f"{name}: {value}\r\n"
    if not has_len:
        head += f"Content-Length: {len(body)}\r\n"
    head += "Connection: close\r\n\r\n"
    data = head.encode("latin-1")
    if not omit_body:
        data += body
    return data


# Upstream handler: byte-range aware media response mimicking a real CDN.
def serve_range(req: UpstreamRequest, content_type: str, data: bytes) -> bytes:
    head = req.method == "HEAD"
    range_header = req.header("range")
    headers: list[tuple[str, str]] = [
        ("Content-Type", content_type),
        ("Accept-Ranges", "bytes"),
        ("Cache-Control", "public, max-age=60"),
        ("ETag", '"v1"'),
        ("Set-Cookie", "upstream_session=leakme; HttpOnly"),
    ]
    total = len(data)
    if range_header and range_header.startswith("bytes="):
        spec = range_header[6:]
        comma = spec.find(",")
        if comma != -1:
            spec = spec[:comma]
        dash = spec.find("-")
        if dash != -1:
            a = spec[:dash]
            b = spec[dash + 1:]
            start = int(a) if a else -1
            end = int(b) if b else -1
            if start < 0 and end >= 0:  # suffix range: last N bytes
                start = total - end
                end = total - 1
                if start < 0:
                    start = 0
            elif start >= 0 and end < 0:
                end = total - 1
            if start < 0 or start >= total or end < start:
                return build_response(
                    416, "Range Not Satisfiable",
                    [("Content-Range", f"bytes */{total}")], b"", head,
                )
            if end >= total:
                end = total - 1
            part = data[start:end + 1]
            headers.append(
                ("Content-Range", f"bytes {start}-{end}/{total}")
            )
            headers.append(("Content-Length", str(len(part))))
            return build_response(206, "Partial Content", headers, part, head)
    headers.append(("Content-Length", str(len(data))))
    return build_response(200, "OK", headers, data, head)


# ---------------------------------------------------------------------------
# Tiny HTTP/1.1 client used to talk to the proxy (reads until EOF).
# ---------------------------------------------------------------------------

class ClientResponse:
    def __init__(self, status: int = 0,
                 headers: list[tuple[str, str]] | None = None,
                 body: bytes = b"") -> None:
        self.status = status
        self.headers = headers or []
        self.body = body

    def header(self, lower_name: str) -> str:
        for name, value in self.headers:
            if name == lower_name:
                return value
        return ""

    def has_header(self, lower_name: str) -> bool:
        return any(name == lower_name for name, _ in self.headers)


def http_request(full_url: str, method: str = "GET",
                 extra_headers: list[str] | None = None) -> ClientResponse:
    scheme = "http://"
    if not full_url.startswith(scheme):
        raise RuntimeError("http_request: only http:// URLs are supported")
    rest = full_url[len(scheme):]
    slash = rest.find("/")
    hostport = rest if slash == -1 else rest[:slash]
    path = "/" if slash == -1 else rest[slash:]
    colon = hostport.find(":")
    if colon == -1:
        raise RuntimeError("http_request: missing port")
    host = hostport[:colon]
    port = int(hostport[colon + 1:])

    try:
        sock = socket.create_connection((host, port), timeout=15)
    except OSError:
        return ClientResponse()
    try:
        sock.settimeout(15)
        request = (
            f"{method} {path} HTTP/1.1\r\n"
            f"Host: {hostport}\r\n"
            "Connection: close\r\n"
            "Accept: */*\r\n"
        )
        for header in extra_headers or []:
            request += header + "\r\n"
        request += "\r\n"
        try:
            sock.sendall(request.encode("latin-1"))
        except OSError:
            pass
        chunks: list[bytes] = []
        while True:
            try:
                data = sock.recv(4096)
            except OSError:
                break
            if not data:
                break
            chunks.append(data)
        raw = b"".join(chunks)
    finally:
        sock.close()

    response = ClientResponse()
    hdr_end = raw.find(b"\r\n\r\n")
    if hdr_end == -1:
        return response
    head = raw[:hdr_end].decode("latin-1")
    response.body = raw[hdr_end + 4:]
    line_end = head.find("\r\n")
    status_line = head[:line_end] if line_end != -1 else head
    sp = status_line.find(" ")
    if sp != -1:
        token = status_line[sp + 1:].split(" ", 1)[0]
        try:
            response.status = int(token)
        except ValueError:
            response.status = 0
    pos = len(head) if line_end == -1 else line_end + 2
    while pos < len(head):
        next_ = head.find("\r\n", pos)
        if next_ == -1:
            next_ = len(head)
        line = head[pos:next_]
        hcolon = line.find(":")
        if hcolon != -1:
            response.headers.append(
                (line[:hcolon].lower(), line[hcolon + 1:].strip(" \t"))
            )
        pos = next_ + 2
    return response


def find_request(reqs: list[UpstreamRequest], method: str,
                 target: str) -> UpstreamRequest | None:
    for r in reqs:
        if r.method == method and r.target == target:
            return r
    return None


def token_from_local(local: str, origin: str) -> str:
    prefix = origin + "/p/"
    if not local.startswith(prefix):
        return ""
    q = local.find("?", len(prefix))
    return local[len(prefix):] if q == -1 else local[len(prefix):q]


# ===========================================================================
# Pure tests
# ===========================================================================

@test
def test_resolve_url() -> None:
    cases = [
        # RFC 3986 section 5.4 (normal + abnormal examples) + practical cases.
        ("http://a/b/c/d;p?q", "g:h", "g:h"),
        ("http://a/b/c/d;p?q", "g", "http://a/b/c/g"),
        ("http://a/b/c/d;p?q", "./g", "http://a/b/c/g"),
        ("http://a/b/c/d;p?q", "g/", "http://a/b/c/g/"),
        ("http://a/b/c/d;p?q", "/g", "http://a/g"),
        ("http://a/b/c/d;p?q", "//g", "http://g"),
        ("http://a/b/c/d;p?q", "?y", "http://a/b/c/d;p?y"),
        ("http://a/b/c/d;p?q", "g?y", "http://a/b/c/g?y"),
        ("http://a/b/c/d;p?q", "#s", "http://a/b/c/d;p?q#s"),
        ("http://a/b/c/d;p?q", "g#s", "http://a/b/c/g#s"),
        ("http://a/b/c/d;p?q", "g?y#s", "http://a/b/c/g?y#s"),
        ("http://a/b/c/d;p?q", ";x", "http://a/b/c/;x"),
        ("http://a/b/c/d;p?q", "g;x", "http://a/b/c/g;x"),
        ("http://a/b/c/d;p?q", "g;x?y#s", "http://a/b/c/g;x?y#s"),
        ("http://a/b/c/d;p?q", "", "http://a/b/c/d;p?q"),
        ("http://a/b/c/d;p?q", ".", "http://a/b/c/"),
        ("http://a/b/c/d;p?q", "./", "http://a/b/c/"),
        ("http://a/b/c/d;p?q", "..", "http://a/b/"),
        ("http://a/b/c/d;p?q", "../", "http://a/b/"),
        ("http://a/b/c/d;p?q", "../g", "http://a/b/g"),
        ("http://a/b/c/d;p?q", "../..", "http://a/"),
        ("http://a/b/c/d;p?q", "../../", "http://a/"),
        ("http://a/b/c/d;p?q", "../../g", "http://a/g"),
        ("http://a/b/c/d;p?q", "../../../g", "http://a/g"),
        ("http://a/b/c/d;p?q", "../../../../g", "http://a/g"),
        ("http://a/b/c/d;p?q", "/./g", "http://a/g"),
        ("http://a/b/c/d;p?q", "/../g", "http://a/g"),
        ("http://a/b/c/d;p?q", "g.", "http://a/b/c/g."),
        ("http://a/b/c/d;p?q", ".g", "http://a/b/c/.g"),
        ("http://a/b/c/d;p?q", "g..", "http://a/b/c/g.."),
        ("http://a/b/c/d;p?q", "..g", "http://a/b/c/..g"),
        ("http://a/b/c/d;p?q", "./../g", "http://a/b/g"),
        ("http://a/b/c/d;p?q", "./g/.", "http://a/b/c/g/"),
        ("http://a/b/c/d;p?q", "g/./h", "http://a/b/c/g/h"),
        ("http://a/b/c/d;p?q", "g/../h", "http://a/b/c/h"),
        ("http://a/b/c/d;p?q", "g;x=1/./y", "http://a/b/c/g;x=1/y"),
        ("http://a/b/c/d;p?q", "g;x=1/../y", "http://a/b/c/y"),
        ("http://a/b/c/d;p?q", "g?y/./x", "http://a/b/c/g?y/./x"),
        ("http://a/b/c/d;p?q", "g?y/../x", "http://a/b/c/g?y/../x"),
        ("http://a/b/c/d;p?q", "g#s/./x", "http://a/b/c/g#s/./x"),
        ("http://a/b/c/d;p?q", "g#s/../x", "http://a/b/c/g#s/../x"),
        # RFC 3986 strict parsing: any reference with a scheme is absolute.
        ("http://a/b/c/d;p?q", "http:g", "http:g"),
        # Real HLS-style bases.
        ("https://cdn.example.com/hls/abc/index.m3u8?token=abc&exp=123", "seg.ts",
         "https://cdn.example.com/hls/abc/seg.ts"),
        ("https://cdn.example.com/hls/abc/index.m3u8?token=abc&exp=123", "seg.ts?a=1&b=%2F",
         "https://cdn.example.com/hls/abc/seg.ts?a=1&b=%2F"),
        ("https://cdn.example.com/hls/abc/index.m3u8?token=abc&exp=123", "?only=1",
         "https://cdn.example.com/hls/abc/index.m3u8?only=1"),
        ("https://cdn.example.com/hls/abc/index.m3u8?token=abc&exp=123", "#frag",
         "https://cdn.example.com/hls/abc/index.m3u8?token=abc&exp=123#frag"),
        ("https://cdn.example.com/hls/abc/index.m3u8?token=abc&exp=123", "",
         "https://cdn.example.com/hls/abc/index.m3u8?token=abc&exp=123"),
        ("https://cdn.example.com/hls/abc/index.m3u8?token=abc", "/abs/path?x=1",
         "https://cdn.example.com/abs/path?x=1"),
        ("https://cdn.example.com/hls/abc/index.m3u8?token=abc", "../up/seg.ts?x=1",
         "https://cdn.example.com/hls/up/seg.ts?x=1"),
        ("https://cdn.example.com/hls/abc/index.m3u8?token=abc", "//cdn2.example.com/seg.ts?x=1",
         "https://cdn2.example.com/seg.ts?x=1"),
        ("https://cdn.example.com/hls/abc/index.m3u8", "https://other.example.com/seg.ts?a=b&c=d",
         "https://other.example.com/seg.ts?a=b&c=d"),
        ("https://cdn.example.com/hls/abc/index.m3u8", "HTTP://Other.Example.com/x",
         "HTTP://Other.Example.com/x"),
        ("https://cdn.example.com/hls/abc/index.m3u8", "data:text/plain;base64,SGVsbG8=",
         "data:text/plain;base64,SGVsbG8="),
        ("https://cdn.example.com", "seg.ts", "https://cdn.example.com/seg.ts"),
        ("https://cdn.example.com/", "seg.ts", "https://cdn.example.com/seg.ts"),
        ("https://edge.example.net/redirected/dir/index.m3u8?sig=1", "../key.bin?k=2",
         "https://edge.example.net/redirected/key.bin?k=2"),
        ("https://cdn.example.com/hls/abc/index.m3u8", "seg 1.ts?x=a b",
         "https://cdn.example.com/hls/abc/seg 1.ts?x=a b"),
        ("HTTPS://cdn.example.com/a/b.m3u8", "c.ts", "HTTPS://cdn.example.com/a/c.ts"),
        ("https://cdn.example.com/a/b.m3u8", "  seg.ts  ", "https://cdn.example.com/a/seg.ts"),
        ("https://cdn.example.com/a/b.m3u8", "data:video/mp2t;base64,AAAA",
         "data:video/mp2t;base64,AAAA"),
        ("https://user:pass@cdn.example.com/a/b.m3u8", "../c.ts",
         "https://user:pass@cdn.example.com/c.ts"),
    ]
    for base, ref, expected in cases:
        eq(call("media.resolve_url", base=base, ref=ref), expected,
           f"resolve_url({base!r}, {ref!r})")


@test
def test_rewrite_attributes() -> None:
    base = "https://cdn.example.com/hls/a/index.m3u8?x=1"

    eq(call("media.rewrite_attributes", body="#EXT-X-VERSION:3", base=base),
       "#EXT-X-VERSION:3")

    eq(call("media.rewrite_attributes",
            body='#EXT-X-KEY:METHOD=AES-128,URI="key.bin?k=1&v=2",IV=0x1234', base=base),
       '#EXT-X-KEY:METHOD=AES-128,URI="' +
       P("https://cdn.example.com/hls/a/key.bin?k=1&v=2") + '",IV=0x1234')

    eq(call("media.rewrite_attributes",
            body='#EXT-X-MAP:URI="init.mp4",BYTERANGE="720@0"', base=base),
       '#EXT-X-MAP:URI="' + P("https://cdn.example.com/hls/a/init.mp4") +
       '",BYTERANGE="720@0"')

    eq(call("media.rewrite_attributes",
            body='#EXT-X-MEDIA:TYPE=SUBTITLES,GROUP-ID="subs",NAME="English",'
                 'URI="subs/en.m3u8?l=en",FORCED=NO',
            base=base),
       '#EXT-X-MEDIA:TYPE=SUBTITLES,GROUP-ID="subs",NAME="English",URI="' +
       P("https://cdn.example.com/hls/a/subs/en.m3u8?l=en") + '",FORCED=NO')

    # Unknown EXT tag: every URI="..." attribute is still rewritten.
    eq(call("media.rewrite_attributes",
            body='#EXT-X-CUSTOM:URI="foo/bar.ts",NAME="x"', base=base),
       '#EXT-X-CUSTOM:URI="' + P("https://cdn.example.com/hls/a/foo/bar.ts") +
       '",NAME="x"')

    # Multiple URI attributes on the same line.
    eq(call("media.rewrite_attributes",
            body='#EXT-X-MULTI:URI="a.ts",NAME="x",URI="/b.ts?q=1"', base=base),
       '#EXT-X-MULTI:URI="' + P("https://cdn.example.com/hls/a/a.ts") +
       '",NAME="x",URI="' + P("https://cdn.example.com/b.ts?q=1") + '"')

    # Absolute http(s) URI still goes through the resolver (proxified).
    eq(call("media.rewrite_attributes",
            body='#EXT-X-SESSION-KEY:METHOD=AES-128,URI="https://other.example.com/k.bin?q=1"',
            base=base),
       '#EXT-X-SESSION-KEY:METHOD=AES-128,URI="' +
       P("https://other.example.com/k.bin?q=1") + '"')

    # data: URI is left untouched.
    eq(call("media.rewrite_attributes",
            body='#EXT-X-SESSION-DATA:DATA-ID="t",URI="data:text/plain;base64,SGVsbG8="',
            base=base),
       '#EXT-X-SESSION-DATA:DATA-ID="t",URI="data:text/plain;base64,SGVsbG8="')

    # Non-URI attributes that merely end with "URI" must not be rewritten.
    eq(call("media.rewrite_attributes",
            body='#EXT-X-FOO:DATA-URI="a.ts",NAME="x"', base=base),
       '#EXT-X-FOO:DATA-URI="a.ts",NAME="x"')
    eq(call("media.rewrite_attributes",
            body='#EXT-X-FOO:URI="a.ts",X-URI="b.ts"', base=base),
       '#EXT-X-FOO:URI="' + P("https://cdn.example.com/hls/a/a.ts") +
       '",X-URI="b.ts"')

    # Unquoted / lowercase attribute names are not HLS URI attributes.
    eq(call("media.rewrite_attributes",
            body='#EXT-X-FOO:uri="a.ts",URI=key.bin', base=base),
       '#EXT-X-FOO:uri="a.ts",URI=key.bin')

    # Unclosed quote: leave the line untouched.
    eq(call("media.rewrite_attributes",
            body='#EXT-X-KEY:METHOD=AES-128,URI="key.bin', base=base),
       '#EXT-X-KEY:METHOD=AES-128,URI="key.bin')

    # A quoted attribute value that contains URI="..." (not an attribute boundary).
    eq(call("media.rewrite_attributes",
            body='#EXT-X-FOO:NAME="value URI="x"",URI="real.ts"', base=base),
       '#EXT-X-FOO:NAME="value URI="x"",URI="' +
       P("https://cdn.example.com/hls/a/real.ts") + '"')


@test
def test_rewrite_playlist() -> None:
    # Empty body.
    eq(call("media.rewrite_playlist", body="",
            base="https://cdn.example.com/x/index.m3u8"), "")

    base = "https://cdn.example.com/hls/abc/index.m3u8?token=abc&exp=123"
    expected_key = P("https://cdn.example.com/hls/keys/k.bin?x=1&y=2")
    expected_map = P("https://cdn.example.com/hls/abc/init.mp4")
    expected_seg1 = P("https://cdn.example.com/hls/abc/seg-1.ts?part=1&sig=a%2Fb")
    expected_abs = P("https://cdn.example.com/root/abs.ts")
    expected_other = P("https://other.cdn.example.com/full/seg.ts?q=1")

    body = (
        "#EXTM3U\n"
        "#EXT-X-VERSION:3\n"
        "#EXT-X-TARGETDURATION:6\n"
        '#EXT-X-KEY:METHOD=AES-128,URI="../keys/k.bin?x=1&y=2",'
        "IV=0x00000000000000000000000000000001\n"
        '#EXT-X-MAP:URI="init.mp4"\n'
        "#EXTINF:6.0,\n"
        "seg-1.ts?part=1&sig=a%2Fb\n"
        "#EXTINF:6.0,\n"
        "/root/abs.ts\n"
        "#EXTINF:6.0,\n"
        "https://other.cdn.example.com/full/seg.ts?q=1\n"
        "#EXT-X-ENDLIST\n"
    )
    expected = (
        "#EXTM3U\n"
        "#EXT-X-VERSION:3\n"
        "#EXT-X-TARGETDURATION:6\n"
        '#EXT-X-KEY:METHOD=AES-128,URI="' + expected_key +
        '",IV=0x00000000000000000000000000000001\n'
        '#EXT-X-MAP:URI="' + expected_map + '"\n'
        "#EXTINF:6.0,\n" + expected_seg1 + "\n"
        "#EXTINF:6.0,\n" + expected_abs + "\n"
        "#EXTINF:6.0,\n" + expected_other + "\n"
        "#EXT-X-ENDLIST\n"
    )
    eq(call("media.rewrite_playlist", body=body, base=base), expected)

    # Master playlist: EXT-X-MEDIA, variant bare URI, I-FRAME-STREAM-INF,
    # SESSION-KEY, SESSION-DATA (data URI untouched) and an absolute variant.
    master_base = "https://cdn.example.com/hls/master/master.m3u8?token=abc"
    master = (
        "#EXTM3U\n"
        "#EXT-X-VERSION:4\n"
        '#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="aud",NAME="English",DEFAULT=YES,'
        'URI="audio/en.m3u8?lang=en"\n'
        '#EXT-X-STREAM-INF:BANDWIDTH=800000,RESOLUTION=640x360,AUDIO="aud"\n'
        "low/index.m3u8\n"
        '#EXT-X-I-FRAME-STREAM-INF:BANDWIDTH=90000,URI="iframe/index.m3u8"\n'
        '#EXT-X-SESSION-KEY:METHOD=AES-128,URI="https://keys.example.com/session.key?k=1"\n'
        '#EXT-X-SESSION-DATA:DATA-ID="com.example.title",'
        'URI="data:text/plain;base64,SGVsbG8="\n'
        '#EXT-X-STREAM-INF:BANDWIDTH=1600000,CODECS="avc1.4d401f,mp4a.40.2",'
        "RESOLUTION=1280x720\n"
        "https://cdn2.example.com/720p/index.m3u8?token=z\n"
    )
    expected_master = (
        "#EXTM3U\n"
        "#EXT-X-VERSION:4\n"
        '#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="aud",NAME="English",DEFAULT=YES,URI="' +
        P("https://cdn.example.com/hls/master/audio/en.m3u8?lang=en") + '"\n'
        '#EXT-X-STREAM-INF:BANDWIDTH=800000,RESOLUTION=640x360,AUDIO="aud"\n' +
        P("https://cdn.example.com/hls/master/low/index.m3u8") + "\n"
        '#EXT-X-I-FRAME-STREAM-INF:BANDWIDTH=90000,URI="' +
        P("https://cdn.example.com/hls/master/iframe/index.m3u8") + '"\n'
        '#EXT-X-SESSION-KEY:METHOD=AES-128,URI="' +
        P("https://keys.example.com/session.key?k=1") + '"\n'
        '#EXT-X-SESSION-DATA:DATA-ID="com.example.title",'
        'URI="data:text/plain;base64,SGVsbG8="\n'
        '#EXT-X-STREAM-INF:BANDWIDTH=1600000,CODECS="avc1.4d401f,mp4a.40.2",'
        "RESOLUTION=1280x720\n" +
        P("https://cdn2.example.com/720p/index.m3u8?token=z") + "\n"
    )
    master_out = call("media.rewrite_playlist", body=master, base=master_base)
    eq(master_out, expected_master)
    contains(master_out, 'URI="data:text/plain')

    # Nested media playlist: follow the rewritten "low" variant (unwrap P(...))
    # and rewrite the media playlist against that effective URL.
    low_abs = ""
    for line in master_out.split("\n"):
        if line.startswith("P(") and "/low/index.m3u8" in line:
            low_abs = line[2:-1]
            break
    eq(low_abs, "https://cdn.example.com/hls/master/low/index.m3u8")
    media = (
        "#EXTM3U\n"
        "#EXT-X-VERSION:7\n"
        "#EXT-X-TARGETDURATION:6\n"
        "#EXT-X-MEDIA-SEQUENCE:0\n"
        '#EXT-X-MAP:URI="../init/init.mp4?m=1"\n'
        '#EXT-X-KEY:METHOD=AES-128,URI="../key.bin?k=1"\n'
        "#EXTINF:6.0,\n"
        "seg-1.ts?part=1\n"
        "#EXTINF:6.0,\n"
        "seg-2.ts?part=2\n"
        "#EXT-X-ENDLIST\n"
    )
    expected_media = (
        "#EXTM3U\n"
        "#EXT-X-VERSION:7\n"
        "#EXT-X-TARGETDURATION:6\n"
        "#EXT-X-MEDIA-SEQUENCE:0\n"
        '#EXT-X-MAP:URI="' + P("https://cdn.example.com/hls/master/init/init.mp4?m=1") + '"\n'
        '#EXT-X-KEY:METHOD=AES-128,URI="' +
        P("https://cdn.example.com/hls/master/key.bin?k=1") + '"\n'
        "#EXTINF:6.0,\n" + P("https://cdn.example.com/hls/master/low/seg-1.ts?part=1") + "\n"
        "#EXTINF:6.0,\n" + P("https://cdn.example.com/hls/master/low/seg-2.ts?part=2") + "\n"
        "#EXT-X-ENDLIST\n"
    )
    eq(call("media.rewrite_playlist", body=media, base=low_abs), expected_media)

    # Query-only URI line and bare data: URI line.
    eq(call("media.rewrite_playlist", body="?token=new\n", base=base),
       P("https://cdn.example.com/hls/abc/index.m3u8?token=new") + "\n")
    eq(call("media.rewrite_playlist", body="data:video/mp2t;base64,AAAA\n", base=base),
       "data:video/mp2t;base64,AAAA\n")

    # CRLF is normalized to LF and \r is not left in rewritten URIs.
    eq(call("media.rewrite_playlist",
            body="#EXTM3U\r\n#EXTINF:5,\r\nseg.ts\r\n#EXT-X-ENDLIST\r\n", base=base),
       "#EXTM3U\n#EXTINF:5,\n" + P("https://cdn.example.com/hls/abc/seg.ts") +
       "\n#EXT-X-ENDLIST\n")

    # UTF-8 BOM is preserved at the start of the output.
    eq(call("media.rewrite_playlist",
            body="\ufeff#EXTM3U\n#EXTINF:1,\nseg.ts\n", base=base),
       "\ufeff#EXTM3U\n#EXTINF:1,\n" +
       P("https://cdn.example.com/hls/abc/seg.ts") + "\n")

    # Blank lines are preserved; surrounding spaces around a bare URI are trimmed.
    eq(call("media.rewrite_playlist", body="#EXTM3U\n\n#EXTINF:1,\n\n  seg.ts  \n", base=base),
       "#EXTM3U\n\n#EXTINF:1,\n\n" + P("https://cdn.example.com/hls/abc/seg.ts") + "\n")

    # Non-EXT comment lines are never rewritten, even if they mention URI=.
    eq(call("media.rewrite_playlist",
            body='#EXTM3U\n# comment URI="foo.ts"\n#EXT-X-ENDLIST\n', base=base),
       '#EXTM3U\n# comment URI="foo.ts"\n#EXT-X-ENDLIST\n')

    # No trailing newline: output still ends with a newline per line.
    eq(call("media.rewrite_playlist", body="#EXTM3U", base=base), "#EXTM3U\n")


# ===========================================================================
# Proxy object tests (no loopback traffic)
# ===========================================================================

@test
def test_proxify_lifecycle() -> None:
    h = call("proxy.create")["handle"]
    try:
        def running() -> bool:
            return call("proxy.running", handle=h)

        def local_origin() -> str:
            return call("proxy.local_origin", handle=h)

        def proxify(url: str) -> str:
            return call("proxy.proxify", handle=h, url=url)

        def depoxify(url: str) -> str:
            return call("proxy.depoxify", handle=h, url=url)

        check(not running())
        eq(local_origin(), "")

        raw = (
            "https://cdn.example.com/path/seg 1.ts?x=1&y=a+b&z=100%25&w=/(a),'!'~-._"
        )
        # Not started: raw URL is returned untouched.
        eq(proxify(raw), raw)
        eq(proxify("data:text/plain,hi"), "data:text/plain,hi")
        eq(proxify(""), "")
        eq(depoxify("https://cdn.example.com/x"), "https://cdn.example.com/x")
        eq(depoxify(""), "")

        call("proxy.start", handle=h)
        check(running())
        origin = local_origin()
        check(origin.startswith("http://127.0.0.1:"))
        not_contains(origin, "0.0.0.0")
        not_contains(origin, "localhost")
        eq(local_origin(), origin)

        local = proxify(raw)
        check(local.startswith(origin + "/p/"))
        not_contains(local, "https://")  # upstream URL is encoded
        contains(local, "%3A%2F%2F")
        not_contains(local, " ")
        contains(local, "%20")
        contains(local, "a%2Bb")
        contains(local, "%25")
        contains(local, "~-._")  # unreserved characters stay raw
        contains(local, "%2F")   # path separators are encoded in `u`
        eq(depoxify(local), raw)
        eq(depoxify(local + "&extra=1"), raw)
        eq(depoxify(origin + "/p/other?u=x"), origin + "/p/other?u=x")
        eq(depoxify(origin + "/p/"), origin + "/p/")
        eq(depoxify(origin + "/p/other?u=" + enc("https://cdn.example.com/x")),
           origin + "/p/other?u=" + enc("https://cdn.example.com/x"))
        eq(depoxify(local), raw)

        ptoken = local[len(origin) + 3:local.find("?")]
        direct = origin + "/p/" + ptoken + "?u=" + enc("https://cdn.example.com/a%2Fb c+d")
        eq(depoxify(direct), "https://cdn.example.com/a%2Fb c+d")

        eq(depoxify(origin + "/p/" + "0" * 32 + "?u=" + enc("https://cdn.example.com/x")),
           origin + "/p/" + "0" * 32 + "?u=" + enc("https://cdn.example.com/x"))

        # Non-http(s) URLs are never wrapped.
        eq(proxify("data:text/plain,hi"), "data:text/plain,hi")
        eq(proxify("file:///C:/Windows/win.ini"), "file:///C:/Windows/win.ini")
        eq(proxify("ftp://example.com/a"), "ftp://example.com/a")
        eq(proxify(""), "")
        eq(proxify("/relative/path"), "/relative/path")

        # start() is idempotent and keeps the same origin/token.
        call("proxy.start", handle=h)
        check(running())
        eq(local_origin(), origin)
        eq(proxify(raw), local)

        # A URL from a previous run is not accepted once stopped.
        call("proxy.stop", handle=h)
        check(not running())
        eq(local_origin(), "")
        eq(proxify(raw), raw)
        call("proxy.stop", handle=h)  # idempotent
        check(not running())

        # Restart yields a fresh token (and no longer accepts the old URL).
        call("proxy.start", handle=h)
        check(running())
        origin2 = local_origin()
        check(origin2.startswith("http://127.0.0.1:"))
        local2 = proxify(raw)
        ne(local2, local)
        eq(depoxify(local2), raw)
        eq(depoxify(local), local)  # old token no longer recognized
        call("proxy.stop", handle=h)
        check(not running())

        # Destructor while running must stop cleanly without throwing.
        scoped = call("proxy.create")["handle"]
        try:
            call("proxy.start", handle=scoped)
            check(call("proxy.running", handle=scoped))
            scoped_origin = call("proxy.local_origin", handle=scoped)
            check(call("proxy.proxify", handle=scoped, url=raw)
                  .startswith(scoped_origin + "/p/"))
        finally:
            call("proxy.destroy", handle=scoped)
        check(True)
    finally:
        call("proxy.destroy", handle=h)


@test
def test_proxify_threads() -> None:
    h = call("proxy.create")["handle"]
    try:
        call("proxy.start", handle=h)
        check(call("proxy.running", handle=h))
        raw = "https://cdn.example.com/live/seg.ts?x=a%2Fb+c&n=1"
        result = call(
            "proxy.threads_check",
            handle=h,
            raw=raw,
            threads=4,
            iterations=1500,
            setter_threads=4,
            setter_iterations=50,
        )
        check(result["ok"])
        eq(result["done"], 4)
        call("proxy.stop", handle=h)
        check(not call("proxy.running", handle=h))
        eq(call("proxy.proxify", handle=h, url=raw), raw)
    finally:
        call("proxy.destroy", handle=h)


# ===========================================================================
# Loopback integration tests
# ===========================================================================

@test
def test_loopback() -> None:
    # 256-byte patterned payload for range tests (contains NUL / high bytes).
    mp4 = bytes(range(256))
    key_bytes = b"\x00\x01\x02\x03" + b"KEYKEY"

    master_body = (
        "#EXTM3U\n"
        "#EXT-X-VERSION:3\n"
        '#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="aud",NAME="English",DEFAULT=YES,'
        'URI="audio/en.m3u8?lang=en"\n'
        '#EXT-X-STREAM-INF:BANDWIDTH=800000,RESOLUTION=640x360,AUDIO="aud"\n'
        "low/index.m3u8\n"
        '#EXT-X-I-FRAME-STREAM-INF:BANDWIDTH=90000,URI="iframe/index.m3u8"\n'
        '#EXT-X-SESSION-KEY:METHOD=AES-128,URI="https://keys.example.invalid/session.key?k=1"\n'
        '#EXT-X-SESSION-DATA:DATA-ID="com.example.title",'
        'URI="data:text/plain;base64,SGVsbG8="\n'
    ).encode("utf-8")
    media_body = (
        "#EXTM3U\n"
        "#EXT-X-VERSION:7\n"
        "#EXT-X-TARGETDURATION:6\n"
        "#EXT-X-MEDIA-SEQUENCE:0\n"
        '#EXT-X-MAP:URI="../init/init.mp4?m=1"\n'
        '#EXT-X-KEY:METHOD=AES-128,URI="../key.bin?k=1"\n'
        "#EXTINF:6.0,\n"
        "seg-1.ts?part=1\n"
        "#EXTINF:6.0,\n"
        "seg-2.ts?part=2\n"
        "#EXT-X-ENDLIST\n"
    ).encode("utf-8")

    def upstream_handler(req: UpstreamRequest) -> bytes:
        target = req.target
        if target == "/redirect/master.m3u8?x=1":
            return build_response(
                302, "Found",
                [("Location", "/hls/final/master.m3u8?token=abc")], b"",
            )
        if target == "/hls/final/master.m3u8?token=abc":
            return build_response(
                200, "OK",
                [("Content-Type", "application/vnd.apple.mpegurl"),
                 ("Cache-Control", "public, max-age=60")],
                master_body,
            )
        if target == "/hls/final/low/index.m3u8":
            return build_response(
                200, "OK",
                [("Content-Type", "application/x-mpegURL; charset=utf-8")],
                media_body,
            )
        if target == "/hls/final/key.bin?k=1":
            return build_response(
                200, "OK",
                [("Content-Type", "application/octet-stream")], key_bytes,
            )
        if target == "/hls/final/low/seg-1.ts?part=1":
            return serve_range(req, "video/mp2t", mp4)
        if target == "/slow.bin":
            time.sleep(1.5)
            return build_response(
                200, "OK",
                [("Content-Type", "application/octet-stream")], b"slow",
            )
        if target == "/chunked.bin":
            return (
                b"HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
                b"Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
                b"5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n"
            )
        if target == "/notfound":
            return build_response(
                404, "Not Found",
                [("Content-Type", "text/plain")], b"nope\n",
            )
        if target == "/empty":
            return build_response(204, "No Content", [], b"")
        if target == "/redirect/video.mp4":
            return build_response(
                302, "Found", [("Location", "/media.mp4?sig=abc")], b"",
            )
        if target in ("/media.mp4", "/media.mp4?sig=abc", "/media.mp4?a=b+c",
                      "/media%20space.mp4"):
            return serve_range(req, "video/mp4", mp4)
        return build_response(
            404, "Not Found",
            [("Content-Type", "text/plain")], b"unknown\n",
        )

    upstream = RawServer()
    h = None
    try:
        upstream.set_handler(upstream_handler)
        up = f"http://127.0.0.1:{upstream.port}"

        h = call("proxy.create")["handle"]
        call("proxy.start", handle=h)
        check(call("proxy.running", handle=h))
        origin = call("proxy.local_origin", handle=h)
        token = token_from_local(
            call("proxy.proxify", handle=h, url="https://placeholder.example/"),
            origin,
        )
        eq(len(token), 32)
        eq(enc("AZaz09-._~"), "AZaz09-._~")

        def proxify(url: str) -> str:
            return call("proxy.proxify", handle=h, url=url)

        def cookie_state() -> dict:
            return call("proxy.cookie_state", handle=h)

        def last_cookie() -> str:
            return cookie_state()["last_url"]

        call("proxy.set_cookie_provider", handle=h,
             cookie="session=s3cr3t; theme=dark")

        # ------------------------------------------------------------ master
        master_up = up + "/redirect/master.m3u8?x=1"
        master_local = proxify(master_up)
        check(master_local.startswith(origin + "/p/" + token + "?u="))
        mr = http_request(master_local, "GET")
        eq(mr.status, 200)
        eq(mr.header("content-type").lower(), "application/vnd.apple.mpegurl")
        eq(mr.header("access-control-allow-origin"), "*")
        contains(mr.header("cache-control").lower(), "no-store")
        eq(mr.header("content-length"), str(len(mr.body)))
        check(len(mr.body) != 0)
        eq(mr.header("connection"), "close")
        check(not mr.has_header("set-cookie"))
        # Redirected final base is used: `hls/final/` (not `/redirect/`).
        mbody = mr.body.decode("utf-8")
        contains(mbody, proxify(up + "/hls/final/low/index.m3u8"))
        contains(mbody, proxify(up + "/hls/final/audio/en.m3u8?lang=en"))
        contains(mbody, proxify(up + "/hls/final/iframe/index.m3u8"))
        contains(mbody, proxify("https://keys.example.invalid/session.key?k=1"))
        contains(mbody, 'URI="data:text/plain;base64,SGVsbG8="')
        not_contains(mbody, "low/index.m3u8")
        not_contains(mbody, "audio/en.m3u8")
        not_contains(mbody, "https://keys.example.invalid/session.key")
        # The upstream redirect was followed by curl: two upstream requests.
        check(cookie_state()["calls"] >= 1)
        eq(last_cookie(), master_up)

        reqs = upstream.requests()
        r1 = find_request(reqs, "GET", "/redirect/master.m3u8?x=1")
        check(r1 is not None)
        if r1 is not None:
            eq(r1.header("user-agent"), call("media.default_user_agent"))
            eq(r1.header("referer"), "https://hanime1.me/")
            eq(r1.header("cookie"), "session=s3cr3t; theme=dark")
            eq(r1.header("accept-encoding"), "identity")
            contains(r1.header("accept"), "*/*")
        r2 = find_request(reqs, "GET", "/hls/final/master.m3u8?token=abc")
        check(r2 is not None)
        if r2 is not None:
            eq(r2.header("user-agent"), call("media.default_user_agent"))
            eq(r2.header("referer"), "https://hanime1.me/")
            eq(r2.header("cookie"), "session=s3cr3t; theme=dark")
            eq(r2.header("accept-encoding"), "identity")

        # --------------------------------------------------------- media (low)
        upstream.clear_requests()
        low_up = up + "/hls/final/low/index.m3u8"
        low_local = proxify(low_up)
        lr = http_request(low_local, "GET")
        eq(lr.status, 200)
        eq(lr.header("access-control-allow-origin"), "*")
        contains(lr.header("content-type").lower(), "mpegurl")
        eq(lr.header("content-length"), str(len(lr.body)))
        contains(lr.header("cache-control").lower(), "no-store")
        lbody = lr.body.decode("utf-8")
        contains(lbody, 'URI="' + proxify(up + "/hls/final/init/init.mp4?m=1") + '"')
        contains(lbody, 'URI="' + proxify(up + "/hls/final/key.bin?k=1") + '"')
        contains(lbody, proxify(up + "/hls/final/low/seg-1.ts?part=1"))
        contains(lbody, proxify(up + "/hls/final/low/seg-2.ts?part=2"))
        not_contains(lbody, "../key.bin")
        not_contains(lbody, "seg-1.ts?part=1\n")
        reqs = upstream.requests()
        r = find_request(reqs, "GET", "/hls/final/low/index.m3u8")
        check(r is not None)
        if r is not None:
            eq(r.header("cookie"), "session=s3cr3t; theme=dark")

        # --------------------------------------------------------------- key
        key_local = proxify(up + "/hls/final/key.bin?k=1")
        kr = http_request(key_local, "GET")
        eq(kr.status, 200)
        eq(kr.body, key_bytes)
        eq(kr.header("content-length"), str(len(key_bytes)))
        eq(kr.header("content-type"), "application/octet-stream")
        eq(kr.header("access-control-allow-origin"), "*")
        check(not kr.has_header("set-cookie"))

        # --------------------------------------------------- segment with Range
        upstream.clear_requests()
        seg_up = up + "/hls/final/low/seg-1.ts?part=1"
        seg_local = proxify(seg_up)
        sr = http_request(seg_local, "GET",
                          ["Range: bytes=4-9", "X-Client-Secret: do-not-forward"])
        eq(sr.status, 206)
        eq(sr.body, mp4[4:10])
        eq(sr.header("content-length"), "6")
        eq(sr.header("content-range"), "bytes 4-9/256")
        eq(sr.header("accept-ranges"), "bytes")
        eq(sr.header("cache-control").lower(), "public, max-age=60")
        eq(sr.header("content-type"), "video/mp2t")
        eq(sr.header("etag"), '"v1"')
        eq(sr.header("access-control-allow-origin"), "*")
        eq(sr.header("access-control-expose-headers"),
           "Range, Content-Type, Content-Length, Content-Range, Accept-Ranges")
        check(not sr.has_header("set-cookie"))  # upstream Set-Cookie must not leak
        reqs = upstream.requests()
        r = find_request(reqs, "GET", "/hls/final/low/seg-1.ts?part=1")
        check(r is not None)
        if r is not None:
            eq(r.header("range"), "bytes=4-9")
            eq(r.header("referer"), "https://hanime1.me/")
            eq(r.header("cookie"), "session=s3cr3t; theme=dark")
            check(len(r.header("x-client-secret")) == 0)
            check(r.header("x-client-secret") == "")

        # Full segment (no Range) -> 200 with all bytes.
        sfull = http_request(seg_local, "GET")
        eq(sfull.status, 200)
        eq(len(sfull.body), 256)
        eq(sfull.body, mp4)
        eq(sfull.header("content-length"), "256")

        # -------------------------------------------------------- direct video
        mp4_up = up + "/media.mp4?sig=abc"
        mp4_local = proxify(mp4_up)
        vr = http_request(mp4_local, "GET", ["Range: bytes=250-255"])
        eq(vr.status, 206)
        eq(vr.body, mp4[250:256])
        eq(vr.header("content-range"), "bytes 250-255/256")
        eq(vr.header("content-length"), "6")
        eq(vr.header("content-type"), "video/mp4")
        check(not vr.has_header("set-cookie"))

        # Suffix range and open-ended range.
        suffix = http_request(mp4_local, "GET", ["Range: bytes=-4"])
        eq(suffix.status, 206)
        eq(suffix.body, mp4[252:256])
        eq(suffix.header("content-range"), "bytes 252-255/256")
        open_ended = http_request(mp4_local, "GET", ["Range: bytes=250-"])
        eq(open_ended.status, 206)
        eq(open_ended.body, mp4[250:256])

        # HEAD: headers only, no body, Content-Length forwarded.
        upstream.clear_requests()
        hr = http_request(mp4_local, "HEAD")
        eq(hr.status, 200)
        eq(hr.body, b"")
        eq(hr.header("content-length"), "256")
        eq(hr.header("content-type"), "video/mp4")
        eq(hr.header("accept-ranges"), "bytes")
        eq(hr.header("access-control-allow-origin"), "*")
        reqs = upstream.requests()
        r = find_request(reqs, "HEAD", "/media.mp4?sig=abc")
        check(r is not None)
        if r is not None:
            eq(r.header("range"), "")

        # Redirect on a non-playlist request: final body is streamed back.
        upstream.clear_requests()
        redir_video_local = proxify(up + "/redirect/video.mp4")
        rvr = http_request(redir_video_local, "GET")
        eq(rvr.status, 200)
        eq(len(rvr.body), 256)
        eq(rvr.body, mp4)
        eq(rvr.header("content-type"), "video/mp4")
        check(not rvr.has_header("location"))
        check(not rvr.has_header("set-cookie"))
        reqs = upstream.requests()
        check(find_request(reqs, "GET", "/redirect/video.mp4") is not None)
        check(find_request(reqs, "GET", "/media.mp4?sig=abc") is not None)

        # URL with raw space / plus in query string survives proxify + upstream.
        sp = http_request(proxify(up + "/media space.mp4"), "GET")
        eq(sp.status, 200)
        eq(sp.body, mp4)
        reqs = upstream.requests()
        check(find_request(reqs, "GET", "/media%20space.mp4") is not None)
        plus = http_request(proxify(up + "/media.mp4?a=b+c"), "GET")
        eq(plus.status, 200)
        eq(plus.body, mp4)
        reqs = upstream.requests()
        check(find_request(reqs, "GET", "/media.mp4?a=b+c") is not None)

        # ------------------------------------------------- 404 / 204 / chunked
        nf = http_request(proxify(up + "/notfound"), "GET")
        eq(nf.status, 404)
        eq(nf.body, b"nope\n")
        eq(nf.header("access-control-allow-origin"), "*")
        eq(nf.header("content-type"), "text/plain")

        empty = http_request(proxify(up + "/empty"), "GET")
        eq(empty.status, 204)
        eq(empty.body, b"")
        eq(empty.header("access-control-allow-origin"), "*")

        ch = http_request(proxify(up + "/chunked.bin"), "GET")
        eq(ch.status, 200)
        eq(ch.body, b"hello world")
        eq(ch.header("content-type"), "application/octet-stream")
        check(not ch.has_header("transfer-encoding"))
        eq(ch.header("access-control-allow-origin"), "*")

        # --------------------------------------------------------- CORS/OPTIONS
        opt = http_request(origin + "/p/" + token + "?u=x", "OPTIONS")
        eq(opt.status, 204)
        eq(opt.body, b"")
        eq(opt.header("access-control-allow-origin"), "*")
        contains(opt.header("access-control-allow-methods"), "GET")
        contains(opt.header("access-control-allow-methods"), "HEAD")
        contains(opt.header("access-control-allow-methods"), "OPTIONS")
        allow_headers = opt.header("access-control-allow-headers")
        contains(allow_headers, "Range")
        contains(allow_headers, "Content-Type")
        contains(opt.header("access-control-expose-headers"), "Content-Range")
        contains(opt.header("access-control-expose-headers"), "Accept-Ranges")
        check(opt.header("access-control-max-age") != "")
        contains(opt.header("allow"), "OPTIONS")

        # ---------------------------------------------------------- error paths
        bad_token = http_request(
            origin + "/p/" + "f" * 32 + "?u=" + enc(up + "/media.mp4"), "GET")
        eq(bad_token.status, 403)
        eq(bad_token.header("access-control-allow-origin"), "*")
        eq(bad_token.header("content-type"), "text/plain; charset=utf-8")

        no_u = http_request(origin + "/p/" + token + "?foo=bar", "GET")
        eq(no_u.status, 400)

        empty_u = http_request(origin + "/p/" + token + "?u=", "GET")
        eq(empty_u.status, 400)

        file_u = http_request(
            origin + "/p/" + token + "?u=" + enc("file:///C:/Windows/win.ini"), "GET")
        eq(file_u.status, 400)

        bad_pct = http_request(origin + "/p/" + token + "?u=%ZZ", "GET")
        eq(bad_pct.status, 400)

        post = http_request(origin + "/p/" + token + "?u=x", "POST")
        eq(post.status, 405)
        contains(post.header("allow"), "GET")

        # A request target that is not the token path is rejected as forbidden.
        wrong_path = http_request(origin + "/other?u=x", "GET")
        eq(wrong_path.status, 403)

        # ----------------------------------- cookie provider update + clearing
        upstream.clear_requests()
        call("proxy.set_cookie_provider", handle=h, cookie="fresh=1")
        r = http_request(mp4_local, "GET", ["Range: bytes=0-3"])
        eq(r.status, 206)
        eq(r.body, mp4[0:4])
        reqs = upstream.requests()
        rq = find_request(reqs, "GET", "/media.mp4?sig=abc")
        check(rq is not None)
        if rq is not None:
            eq(rq.header("cookie"), "fresh=1")

        call("proxy.set_cookie_provider", handle=h, cookie=None)
        upstream.clear_requests()
        r = http_request(mp4_local, "GET", ["Range: bytes=0-3"])
        eq(r.status, 206)
        reqs = upstream.requests()
        rq = find_request(reqs, "GET", "/media.mp4?sig=abc")
        check(rq is not None)
        if rq is not None:
            eq(rq.header("cookie"), "")

        # ----------------------------------------- stop() with in-flight request
        slow_local = proxify(up + "/slow.bin")
        slow_holder: dict[str, ClientResponse] = {}

        def slow_client() -> None:
            slow_holder["resp"] = http_request(slow_local, "GET")

        slow_thread = threading.Thread(target=slow_client)
        slow_thread.start()
        elapsed_ms = 0.0
        try:
            time.sleep(0.150)
            t0 = time.monotonic()
            call("proxy.stop", handle=h)
            elapsed_ms = (time.monotonic() - t0) * 1000.0
        finally:
            slow_thread.join(timeout=10)
        slow_resp = slow_holder.get("resp", ClientResponse())
        check(not call("proxy.running", handle=h))
        check(elapsed_ms < 3000)
        check(slow_resp.status == 0 or slow_resp.status >= 400)
        eq(proxify(up + "/media.mp4"), up + "/media.mp4")
        # Allow the raw upstream thread (sleeping in the handler) to finish.
        time.sleep(0.200)

        # ---------------------------------------------------------- restart cleans up
        call("proxy.start", handle=h)
        check(call("proxy.running", handle=h))
        ne(call("proxy.local_origin", handle=h), origin)
        new_local = proxify(up + "/media.mp4?sig=abc")
        r = http_request(new_local, "GET", ["Range: bytes=0-3"])
        eq(r.status, 206)
        eq(r.body, mp4[0:4])
        eq(r.header("content-range"), "bytes 0-3/256")
        call("proxy.stop", handle=h)
        check(not call("proxy.running", handle=h))
    finally:
        if h is not None:
            try:
                call("proxy.destroy", handle=h)
            except Exception:
                pass
        upstream.stop()
