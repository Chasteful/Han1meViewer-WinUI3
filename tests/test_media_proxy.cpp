// Tests for hanime::MediaProxy and the pure HLS helpers in namespace hanime::media.
//
// Pure tests cover RFC 3986 relative resolution, URI="..." attribute rewriting
// and full playlist rewriting (bare URIs, key/map/media/i-frame/session URIs,
// query strings, data URLs, CRLF, BOM).  Loopback tests start a tiny Winsock2
// upstream server and drive the real proxy over 127.0.0.1: mocked redirects,
// nested master/media playlists, AES key, byte-range segment/video requests,
// HEAD, OPTIONS, CORS, cookie/UA/Referer forwarding, chunked responses,
// error paths and clean stop/restart.
//
// Build (x64 Native Tools / vcvars64):
//   cl /nologo /std:c++20 /utf-8 /EHsc /W4 /I include /I third_party\curl\include ^
//      tests\test_media_proxy.cpp src\Playback\MediaProxy.cpp ^
//      /Fo:build\playback-test\ /Fe:build\playback-test\test_media_proxy.exe ^
//      third_party\curl\lib\libcurl.lib ws2_32.lib bcrypt.lib
//   copy third_party\curl\bin\libcurl-x64.dll build\playback-test\
//   build\playback-test\test_media_proxy.exe

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#pragma comment(lib, "ws2_32.lib")

#include "hanime/Error.h"
#include "hanime/MediaProxy.h"
#include "hanime/Models.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

int g_checks = 0;
int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        ++g_checks;                                                              \
        if (!(cond)) {                                                           \
            ++g_failures;                                                        \
            std::fprintf(stderr, "FAIL %s:%d: CHECK(%s)\n", __FILE__, __LINE__, \
                         #cond);                                                 \
        }                                                                        \
    } while (false)

#define CHECK_EQ(actual, expected)                                              \
    do {                                                                        \
        ++g_checks;                                                             \
        const auto& va = (actual);                                              \
        const auto& vb = (expected);                                            \
        if (!(va == vb)) {                                                      \
            ++g_failures;                                                       \
            std::ostringstream os;                                              \
            os << "FAIL " << __FILE__ << ":" << __LINE__ << ": " #actual       \
                  " == " #expected                                              \
               << "\n    actual:   [" << va << "]\n    expected: [" << vb      \
               << "]";                                                          \
            std::fprintf(stderr, "%s\n", os.str().c_str());                     \
        }                                                                       \
    } while (false)

#define CHECK_THROWS(expr)                                                      \
    do {                                                                        \
        ++g_checks;                                                             \
        bool threw = false;                                                     \
        try {                                                                   \
            expr;                                                               \
        } catch (...) {                                                         \
            threw = true;                                                       \
        }                                                                       \
        if (!threw) {                                                           \
            ++g_failures;                                                       \
            std::fprintf(stderr, "FAIL %s:%d: expected exception from %s\n",   \
                         __FILE__, __LINE__, #expr);                            \
        }                                                                       \
    } while (false)

std::string to_lower(std::string_view s) {
    std::string r(s);
    for (char& c : r) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return r;
}

std::string trim_copy(std::string_view s) {
    size_t b = 0;
    size_t e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t')) --e;
    return std::string(s.substr(b, e - b));
}

// Same encoding the proxy produces for the `u` query value (RFC 3986 unreserved).
std::string enc(const std::string& s) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() + 16);
    for (unsigned char c : s) {
        const bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                                (c >= '0' && c <= '9') || c == '-' || c == '.' ||
                                c == '_' || c == '~';
        if (unreserved) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// Raw upstream HTTP server (one request per connection, handler-provided raw
// response).  Used to verify exactly what the proxy sends upstream.
// ---------------------------------------------------------------------------
class RawServer {
public:
    struct Request {
        std::string method;
        std::string target;
        std::vector<std::pair<std::string, std::string>> headers;

        std::string header(std::string_view lower_name) const {
            for (const auto& h : headers) {
                if (h.first == lower_name) return h.second;
            }
            return {};
        }
    };
    using Handler = std::function<std::string(const Request&)>;

    RawServer() {
        SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) throw std::runtime_error("RawServer: socket failed");
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(0);
        if (::bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
            ::closesocket(s);
            throw std::runtime_error("RawServer: bind failed");
        }
        if (::listen(s, SOMAXCONN) != 0) {
            ::closesocket(s);
            throw std::runtime_error("RawServer: listen failed");
        }
        sockaddr_in bound{};
        int len = sizeof(bound);
        if (::getsockname(s, reinterpret_cast<sockaddr*>(&bound), &len) != 0) {
            ::closesocket(s);
            throw std::runtime_error("RawServer: getsockname failed");
        }
        listen_ = s;
        port_ = ntohs(bound.sin_port);
        thread_ = std::thread([this] { loop(); });
    }

    ~RawServer() { stop(); }
    RawServer(const RawServer&) = delete;
    RawServer& operator=(const RawServer&) = delete;

    void stop() {
        stop_.store(true);
        if (thread_.joinable()) thread_.join();
        if (listen_ != INVALID_SOCKET) {
            ::closesocket(listen_);
            listen_ = INVALID_SOCKET;
        }
    }

    void set_handler(Handler h) {
        std::lock_guard<std::mutex> lk(mu_);
        handler_ = std::move(h);
    }
    int port() const { return port_; }
    std::vector<Request> requests() const {
        std::lock_guard<std::mutex> lk(mu_);
        return requests_;
    }
    void clear_requests() {
        std::lock_guard<std::mutex> lk(mu_);
        requests_.clear();
    }

private:
    void loop() {
        while (!stop_.load()) {
            fd_set fds;
            FD_ZERO(&fds);
            FD_SET(listen_, &fds);
            timeval tv{0, 50 * 1000};
            int r = ::select(0, &fds, nullptr, nullptr, &tv);
            if (r <= 0) continue;
            SOCKET c = ::accept(listen_, nullptr, nullptr);
            if (c == INVALID_SOCKET) continue;
            serve(c);
            ::closesocket(c);
        }
    }

    void serve(SOCKET c) {
        DWORD timeout = 10000;
        ::setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout),
                     sizeof(timeout));
        std::string raw;
        char buf[2048];
        while (raw.find("\r\n\r\n") == std::string::npos && raw.size() < 65536) {
            int n = ::recv(c, buf, sizeof(buf), 0);
            if (n <= 0) break;
            raw.append(buf, static_cast<size_t>(n));
        }
        if (raw.empty()) return;

        Request req;
        size_t line_end = raw.find("\r\n");
        std::string request_line = raw.substr(0, line_end);
        size_t sp1 = request_line.find(' ');
        size_t sp2 = (sp1 == std::string::npos) ? std::string::npos : request_line.find(' ', sp1 + 1);
        if (sp1 != std::string::npos) req.method = request_line.substr(0, sp1);
        if (sp2 != std::string::npos) req.target = request_line.substr(sp1 + 1, sp2 - sp1 - 1);
        size_t pos = (line_end == std::string::npos) ? raw.size() : line_end + 2;
        while (pos < raw.size()) {
            size_t next = raw.find("\r\n", pos);
            if (next == std::string::npos || next == pos) break;
            std::string line = raw.substr(pos, next - pos);
            size_t colon = line.find(':');
            if (colon != std::string::npos) {
                req.headers.emplace_back(to_lower(line.substr(0, colon)),
                                         trim_copy(line.substr(colon + 1)));
            }
            pos = next + 2;
        }

        Handler h;
        {
            std::lock_guard<std::mutex> lk(mu_);
            requests_.push_back(req);
            h = handler_;
        }
        std::string resp;
        if (h) {
            try {
                resp = h(req);
            } catch (...) {
                resp = "HTTP/1.1 500 Internal Server Error\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            }
        }
        if (resp.empty()) {
            resp = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        }
        size_t sent = 0;
        while (sent < resp.size()) {
            size_t chunk = std::min<size_t>(resp.size() - sent, 1u << 16);
            int n = ::send(c, resp.data() + sent, static_cast<int>(chunk), 0);
            if (n <= 0) break;
            sent += static_cast<size_t>(n);
        }
    }

    SOCKET listen_ = INVALID_SOCKET;
    int port_ = 0;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    mutable std::mutex mu_;
    Handler handler_;
    std::vector<Request> requests_;
};

std::string build_response(int status, const std::string& reason,
                           std::vector<std::pair<std::string, std::string>> headers,
                           const std::string& body, bool omit_body = false) {
    std::string r = "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\n";
    bool has_len = false;
    for (const auto& h : headers) {
        if (to_lower(h.first) == "content-length") has_len = true;
        r += h.first + ": " + h.second + "\r\n";
    }
    if (!has_len) r += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    r += "Connection: close\r\n\r\n";
    if (!omit_body) r += body;
    return r;
}

// Upstream handler: byte-range aware media response mimicking a real CDN.
std::string serve_range(const RawServer::Request& req, const std::string& content_type,
                        const std::string& data) {
    const bool head = (req.method == "HEAD");
    const std::string range = req.header("range");
    std::vector<std::pair<std::string, std::string>> headers = {
        {"Content-Type", content_type},
        {"Accept-Ranges", "bytes"},
        {"Cache-Control", "public, max-age=60"},
        {"ETag", "\"v1\""},
        {"Set-Cookie", "upstream_session=leakme; HttpOnly"},
    };
    const long long total = static_cast<long long>(data.size());
    if (!range.empty() && range.rfind("bytes=", 0) == 0) {
        std::string spec = range.substr(6);
        size_t comma = spec.find(',');
        if (comma != std::string::npos) spec = spec.substr(0, comma);
        size_t dash = spec.find('-');
        if (dash != std::string::npos) {
            long long start = -1;
            long long end = -1;
            const std::string a = spec.substr(0, dash);
            const std::string b = spec.substr(dash + 1);
            if (!a.empty()) start = std::atoll(a.c_str());
            if (!b.empty()) end = std::atoll(b.c_str());
            if (start < 0 && end >= 0) {  // suffix range: last N bytes
                start = total - end;
                end = total - 1;
                if (start < 0) start = 0;
            } else if (start >= 0 && end < 0) {
                end = total - 1;
            }
            if (start < 0 || start >= total || end < start) {
                return build_response(416, "Range Not Satisfiable",
                                      {{"Content-Range", "bytes */" + std::to_string(total)}}, "",
                                      head);
            }
            if (end >= total) end = total - 1;
            const std::string part =
                data.substr(static_cast<size_t>(start), static_cast<size_t>(end - start + 1));
            headers.push_back({"Content-Range", "bytes " + std::to_string(start) + "-" +
                                                     std::to_string(end) + "/" +
                                                     std::to_string(total)});
            headers.push_back({"Content-Length", std::to_string(part.size())});
            return build_response(206, "Partial Content", headers, part, head);
        }
    }
    headers.push_back({"Content-Length", std::to_string(data.size())});
    return build_response(200, "OK", headers, data, head);
}

// ---------------------------------------------------------------------------
// Tiny HTTP/1.1 client used to talk to the proxy (reads until EOF).
// ---------------------------------------------------------------------------
struct ClientResponse {
    int status = 0;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;

    std::string header(std::string_view lower_name) const {
        for (const auto& h : headers) {
            if (h.first == lower_name) return h.second;
        }
        return {};
    }
    bool has_header(std::string_view lower_name) const {
        for (const auto& h : headers) {
            if (h.first == lower_name) return true;
        }
        return false;
    }
};

ClientResponse http_request(const std::string& full_url, const std::string& method = "GET",
                            const std::vector<std::string>& extra_headers = {}) {
    const std::string scheme = "http://";
    if (full_url.rfind(scheme, 0) != 0) {
        throw std::runtime_error("http_request: only http:// URLs are supported");
    }
    std::string rest = full_url.substr(scheme.size());
    size_t slash = rest.find('/');
    std::string hostport = (slash == std::string::npos) ? rest : rest.substr(0, slash);
    std::string path = (slash == std::string::npos) ? "/" : rest.substr(slash);
    size_t colon = hostport.find(':');
    if (colon == std::string::npos) throw std::runtime_error("http_request: missing port");
    std::string host = hostport.substr(0, colon);
    int port = std::atoi(hostport.substr(colon + 1).c_str());

    SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) throw std::runtime_error("http_request: socket failed");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<u_short>(port));
    if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) {
        ::closesocket(s);
        throw std::runtime_error("http_request: bad host");
    }
    if (::connect(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::closesocket(s);
        return ClientResponse{};
    }
    DWORD timeout = 15000;
    ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout),
                 sizeof(timeout));
    ::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout),
                 sizeof(timeout));

    std::string req = method + " " + path + " HTTP/1.1\r\nHost: " + hostport +
                      "\r\nConnection: close\r\nAccept: */*\r\n";
    for (const auto& h : extra_headers) req += h + "\r\n";
    req += "\r\n";
    size_t sent = 0;
    while (sent < req.size()) {
        int n = ::send(s, req.data() + sent, static_cast<int>(req.size() - sent), 0);
        if (n <= 0) break;
        sent += static_cast<size_t>(n);
    }

    std::string raw;
    char buf[4096];
    for (;;) {
        int n = ::recv(s, buf, sizeof(buf), 0);
        if (n > 0) {
            raw.append(buf, static_cast<size_t>(n));
        } else {
            break;
        }
    }
    ::closesocket(s);

    ClientResponse res;
    size_t hdr_end = raw.find("\r\n\r\n");
    if (hdr_end == std::string::npos) return res;
    std::string head = raw.substr(0, hdr_end);
    res.body = raw.substr(hdr_end + 4);
    size_t line_end = head.find("\r\n");
    std::string status_line = head.substr(0, line_end);
    size_t sp = status_line.find(' ');
    if (sp != std::string::npos) res.status = std::atoi(status_line.c_str() + sp + 1);
    size_t pos = (line_end == std::string::npos) ? head.size() : line_end + 2;
    while (pos < head.size()) {
        size_t next = head.find("\r\n", pos);
        if (next == std::string::npos) next = head.size();
        std::string line = head.substr(pos, next - pos);
        size_t hcolon = line.find(':');
        if (hcolon != std::string::npos) {
            res.headers.emplace_back(to_lower(line.substr(0, hcolon)),
                                     trim_copy(line.substr(hcolon + 1)));
        }
        pos = next + 2;
    }
    return res;
}

const RawServer::Request* find_request(const std::vector<RawServer::Request>& reqs,
                                       const std::string& method, const std::string& target) {
    for (const auto& r : reqs) {
        if (r.method == method && r.target == target) return &r;
    }
    return nullptr;
}

std::string token_from_local(const std::string& local, const std::string& origin) {
    const std::string prefix = origin + "/p/";
    if (local.rfind(prefix, 0) != 0) return {};
    size_t q = local.find('?', prefix.size());
    return local.substr(prefix.size(), q == std::string::npos ? std::string::npos : q - prefix.size());
}

// ===========================================================================
// Pure tests
// ===========================================================================

// Fake resolver used by pure helper tests: wraps http(s) absolute URLs in
// P(...), leaves data: URLs untouched (just like MediaProxy::proxify does).
std::string P(const std::string& abs) {
    if (abs.rfind("http://", 0) == 0 || abs.rfind("https://", 0) == 0) {
        return "P(" + abs + ")";
    }
    return abs;
}

void test_resolve_url() {
    using hanime::media::resolve_url;
    struct Case {
        const char* base;
        const char* ref;
        const char* expected;
    };
    static const Case cases[] = {
        // RFC 3986 section 5.4 (normal + abnormal examples) + practical cases.
        {"http://a/b/c/d;p?q", "g:h", "g:h"},
        {"http://a/b/c/d;p?q", "g", "http://a/b/c/g"},
        {"http://a/b/c/d;p?q", "./g", "http://a/b/c/g"},
        {"http://a/b/c/d;p?q", "g/", "http://a/b/c/g/"},
        {"http://a/b/c/d;p?q", "/g", "http://a/g"},
        {"http://a/b/c/d;p?q", "//g", "http://g"},
        {"http://a/b/c/d;p?q", "?y", "http://a/b/c/d;p?y"},
        {"http://a/b/c/d;p?q", "g?y", "http://a/b/c/g?y"},
        {"http://a/b/c/d;p?q", "#s", "http://a/b/c/d;p?q#s"},
        {"http://a/b/c/d;p?q", "g#s", "http://a/b/c/g#s"},
        {"http://a/b/c/d;p?q", "g?y#s", "http://a/b/c/g?y#s"},
        {"http://a/b/c/d;p?q", ";x", "http://a/b/c/;x"},
        {"http://a/b/c/d;p?q", "g;x", "http://a/b/c/g;x"},
        {"http://a/b/c/d;p?q", "g;x?y#s", "http://a/b/c/g;x?y#s"},
        {"http://a/b/c/d;p?q", "", "http://a/b/c/d;p?q"},
        {"http://a/b/c/d;p?q", ".", "http://a/b/c/"},
        {"http://a/b/c/d;p?q", "./", "http://a/b/c/"},
        {"http://a/b/c/d;p?q", "..", "http://a/b/"},
        {"http://a/b/c/d;p?q", "../", "http://a/b/"},
        {"http://a/b/c/d;p?q", "../g", "http://a/b/g"},
        {"http://a/b/c/d;p?q", "../..", "http://a/"},
        {"http://a/b/c/d;p?q", "../../", "http://a/"},
        {"http://a/b/c/d;p?q", "../../g", "http://a/g"},
        {"http://a/b/c/d;p?q", "../../../g", "http://a/g"},
        {"http://a/b/c/d;p?q", "../../../../g", "http://a/g"},
        {"http://a/b/c/d;p?q", "/./g", "http://a/g"},
        {"http://a/b/c/d;p?q", "/../g", "http://a/g"},
        {"http://a/b/c/d;p?q", "g.", "http://a/b/c/g."},
        {"http://a/b/c/d;p?q", ".g", "http://a/b/c/.g"},
        {"http://a/b/c/d;p?q", "g..", "http://a/b/c/g.."},
        {"http://a/b/c/d;p?q", "..g", "http://a/b/c/..g"},
        {"http://a/b/c/d;p?q", "./../g", "http://a/b/g"},
        {"http://a/b/c/d;p?q", "./g/.", "http://a/b/c/g/"},
        {"http://a/b/c/d;p?q", "g/./h", "http://a/b/c/g/h"},
        {"http://a/b/c/d;p?q", "g/../h", "http://a/b/c/h"},
        {"http://a/b/c/d;p?q", "g;x=1/./y", "http://a/b/c/g;x=1/y"},
        {"http://a/b/c/d;p?q", "g;x=1/../y", "http://a/b/c/y"},
        {"http://a/b/c/d;p?q", "g?y/./x", "http://a/b/c/g?y/./x"},
        {"http://a/b/c/d;p?q", "g?y/../x", "http://a/b/c/g?y/../x"},
        {"http://a/b/c/d;p?q", "g#s/./x", "http://a/b/c/g#s/./x"},
        {"http://a/b/c/d;p?q", "g#s/../x", "http://a/b/c/g#s/../x"},
        // RFC 3986 strict parsing: any reference with a scheme is absolute.
        {"http://a/b/c/d;p?q", "http:g", "http:g"},
        // Real HLS-style bases.
        {"https://cdn.example.com/hls/abc/index.m3u8?token=abc&exp=123", "seg.ts",
         "https://cdn.example.com/hls/abc/seg.ts"},
        {"https://cdn.example.com/hls/abc/index.m3u8?token=abc&exp=123", "seg.ts?a=1&b=%2F",
         "https://cdn.example.com/hls/abc/seg.ts?a=1&b=%2F"},
        {"https://cdn.example.com/hls/abc/index.m3u8?token=abc&exp=123", "?only=1",
         "https://cdn.example.com/hls/abc/index.m3u8?only=1"},
        {"https://cdn.example.com/hls/abc/index.m3u8?token=abc&exp=123", "#frag",
         "https://cdn.example.com/hls/abc/index.m3u8?token=abc&exp=123#frag"},
        {"https://cdn.example.com/hls/abc/index.m3u8?token=abc&exp=123", "",
         "https://cdn.example.com/hls/abc/index.m3u8?token=abc&exp=123"},
        {"https://cdn.example.com/hls/abc/index.m3u8?token=abc", "/abs/path?x=1",
         "https://cdn.example.com/abs/path?x=1"},
        {"https://cdn.example.com/hls/abc/index.m3u8?token=abc", "../up/seg.ts?x=1",
         "https://cdn.example.com/hls/up/seg.ts?x=1"},
        {"https://cdn.example.com/hls/abc/index.m3u8?token=abc", "//cdn2.example.com/seg.ts?x=1",
         "https://cdn2.example.com/seg.ts?x=1"},
        {"https://cdn.example.com/hls/abc/index.m3u8", "https://other.example.com/seg.ts?a=b&c=d",
         "https://other.example.com/seg.ts?a=b&c=d"},
        {"https://cdn.example.com/hls/abc/index.m3u8", "HTTP://Other.Example.com/x",
         "HTTP://Other.Example.com/x"},
        {"https://cdn.example.com/hls/abc/index.m3u8", "data:text/plain;base64,SGVsbG8=",
         "data:text/plain;base64,SGVsbG8="},
        {"https://cdn.example.com", "seg.ts", "https://cdn.example.com/seg.ts"},
        {"https://cdn.example.com/", "seg.ts", "https://cdn.example.com/seg.ts"},
        {"https://edge.example.net/redirected/dir/index.m3u8?sig=1", "../key.bin?k=2",
         "https://edge.example.net/redirected/key.bin?k=2"},
        {"https://cdn.example.com/hls/abc/index.m3u8", "seg 1.ts?x=a b", "https://cdn.example.com/hls/abc/seg 1.ts?x=a b"},
        {"HTTPS://cdn.example.com/a/b.m3u8", "c.ts", "HTTPS://cdn.example.com/a/c.ts"},
        {"https://cdn.example.com/a/b.m3u8", "  seg.ts  ", "https://cdn.example.com/a/seg.ts"},
        {"https://cdn.example.com/a/b.m3u8", "data:video/mp2t;base64,AAAA", "data:video/mp2t;base64,AAAA"},
        {"https://user:pass@cdn.example.com/a/b.m3u8", "../c.ts", "https://user:pass@cdn.example.com/c.ts"},
    };
    for (const auto& c : cases) {
        CHECK_EQ(resolve_url(c.base, c.ref), std::string(c.expected));
    }
}

void test_rewrite_attributes() {
    using hanime::media::rewrite_attributes;
    const std::string base = "https://cdn.example.com/hls/a/index.m3u8?x=1";

    CHECK_EQ(rewrite_attributes("#EXT-X-VERSION:3", base, P), std::string("#EXT-X-VERSION:3"));

    CHECK_EQ(rewrite_attributes("#EXT-X-KEY:METHOD=AES-128,URI=\"key.bin?k=1&v=2\",IV=0x1234", base, P),
             "#EXT-X-KEY:METHOD=AES-128,URI=\"" +
                 P("https://cdn.example.com/hls/a/key.bin?k=1&v=2") + "\",IV=0x1234");

    CHECK_EQ(rewrite_attributes("#EXT-X-MAP:URI=\"init.mp4\",BYTERANGE=\"720@0\"", base, P),
             "#EXT-X-MAP:URI=\"" + P("https://cdn.example.com/hls/a/init.mp4") +
                 "\",BYTERANGE=\"720@0\"");

    CHECK_EQ(rewrite_attributes(
                 "#EXT-X-MEDIA:TYPE=SUBTITLES,GROUP-ID=\"subs\",NAME=\"English\",URI=\"subs/en.m3u8?l=en\",FORCED=NO",
                 base, P),
             "#EXT-X-MEDIA:TYPE=SUBTITLES,GROUP-ID=\"subs\",NAME=\"English\",URI=\"" +
                 P("https://cdn.example.com/hls/a/subs/en.m3u8?l=en") + "\",FORCED=NO");

    // Unknown EXT tag: every URI="..." attribute is still rewritten.
    CHECK_EQ(rewrite_attributes("#EXT-X-CUSTOM:URI=\"foo/bar.ts\",NAME=\"x\"", base, P),
             "#EXT-X-CUSTOM:URI=\"" + P("https://cdn.example.com/hls/a/foo/bar.ts") +
                 "\",NAME=\"x\"");

    // Multiple URI attributes on the same line.
    CHECK_EQ(rewrite_attributes("#EXT-X-MULTI:URI=\"a.ts\",NAME=\"x\",URI=\"/b.ts?q=1\"", base, P),
             "#EXT-X-MULTI:URI=\"" + P("https://cdn.example.com/hls/a/a.ts") +
                 "\",NAME=\"x\",URI=\"" + P("https://cdn.example.com/b.ts?q=1") + "\"");

    // Absolute http(s) URI still goes through the resolver (proxified).
    CHECK_EQ(rewrite_attributes("#EXT-X-SESSION-KEY:METHOD=AES-128,URI=\"https://other.example.com/k.bin?q=1\"",
                                base, P),
             "#EXT-X-SESSION-KEY:METHOD=AES-128,URI=\"" +
                 P("https://other.example.com/k.bin?q=1") + "\"");

    // data: URI is left untouched.
    CHECK_EQ(rewrite_attributes(
                 "#EXT-X-SESSION-DATA:DATA-ID=\"t\",URI=\"data:text/plain;base64,SGVsbG8=\"", base, P),
             "#EXT-X-SESSION-DATA:DATA-ID=\"t\",URI=\"data:text/plain;base64,SGVsbG8=\"");

    // Non-URI attributes that merely end with "URI" must not be rewritten.
    CHECK_EQ(rewrite_attributes("#EXT-X-FOO:DATA-URI=\"a.ts\",NAME=\"x\"", base, P),
             "#EXT-X-FOO:DATA-URI=\"a.ts\",NAME=\"x\"");
    CHECK_EQ(rewrite_attributes("#EXT-X-FOO:URI=\"a.ts\",X-URI=\"b.ts\"", base, P),
             "#EXT-X-FOO:URI=\"" + P("https://cdn.example.com/hls/a/a.ts") +
                 "\",X-URI=\"b.ts\"");

    // Unquoted / lowercase attribute names are not HLS URI attributes.
    CHECK_EQ(rewrite_attributes("#EXT-X-FOO:uri=\"a.ts\",URI=key.bin", base, P),
             "#EXT-X-FOO:uri=\"a.ts\",URI=key.bin");

    // Unclosed quote: leave the line untouched.
    CHECK_EQ(rewrite_attributes("#EXT-X-KEY:METHOD=AES-128,URI=\"key.bin", base, P),
             "#EXT-X-KEY:METHOD=AES-128,URI=\"key.bin");

    // A quoted attribute value that contains URI="..." (not an attribute boundary).
    CHECK_EQ(rewrite_attributes("#EXT-X-FOO:NAME=\"value URI=\"x\"\",URI=\"real.ts\"", base, P),
             "#EXT-X-FOO:NAME=\"value URI=\"x\"\",URI=\"" +
                 P("https://cdn.example.com/hls/a/real.ts") + "\"");
}

void test_rewrite_playlist() {
    using hanime::media::rewrite_playlist;

    // Empty body.
    CHECK_EQ(rewrite_playlist("", "https://cdn.example.com/x/index.m3u8", P), std::string(""));

    const std::string base = "https://cdn.example.com/hls/abc/index.m3u8?token=abc&exp=123";
    const std::string expectedKey = P("https://cdn.example.com/hls/keys/k.bin?x=1&y=2");
    const std::string expectedMap = P("https://cdn.example.com/hls/abc/init.mp4");
    const std::string expectedSeg1 = P("https://cdn.example.com/hls/abc/seg-1.ts?part=1&sig=a%2Fb");
    const std::string expectedAbs = P("https://cdn.example.com/root/abs.ts");
    const std::string expectedOther = P("https://other.cdn.example.com/full/seg.ts?q=1");

    const std::string body =
        "#EXTM3U\n"
        "#EXT-X-VERSION:3\n"
        "#EXT-X-TARGETDURATION:6\n"
        "#EXT-X-KEY:METHOD=AES-128,URI=\"../keys/k.bin?x=1&y=2\",IV=0x00000000000000000000000000000001\n"
        "#EXT-X-MAP:URI=\"init.mp4\"\n"
        "#EXTINF:6.0,\n"
        "seg-1.ts?part=1&sig=a%2Fb\n"
        "#EXTINF:6.0,\n"
        "/root/abs.ts\n"
        "#EXTINF:6.0,\n"
        "https://other.cdn.example.com/full/seg.ts?q=1\n"
        "#EXT-X-ENDLIST\n";
    const std::string expected =
        "#EXTM3U\n"
        "#EXT-X-VERSION:3\n"
        "#EXT-X-TARGETDURATION:6\n"
        "#EXT-X-KEY:METHOD=AES-128,URI=\"" + expectedKey +
        "\",IV=0x00000000000000000000000000000001\n"
        "#EXT-X-MAP:URI=\"" + expectedMap + "\"\n"
        "#EXTINF:6.0,\n" + expectedSeg1 + "\n"
        "#EXTINF:6.0,\n" + expectedAbs + "\n"
        "#EXTINF:6.0,\n" + expectedOther + "\n"
        "#EXT-X-ENDLIST\n";
    CHECK_EQ(rewrite_playlist(body, base, P), expected);

    // Master playlist: EXT-X-MEDIA, variant bare URI, I-FRAME-STREAM-INF,
    // SESSION-KEY, SESSION-DATA (data URI untouched) and an absolute variant.
    const std::string masterBase = "https://cdn.example.com/hls/master/master.m3u8?token=abc";
    const std::string master =
        "#EXTM3U\n"
        "#EXT-X-VERSION:4\n"
        "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud\",NAME=\"English\",DEFAULT=YES,URI=\"audio/en.m3u8?lang=en\"\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=800000,RESOLUTION=640x360,AUDIO=\"aud\"\n"
        "low/index.m3u8\n"
        "#EXT-X-I-FRAME-STREAM-INF:BANDWIDTH=90000,URI=\"iframe/index.m3u8\"\n"
        "#EXT-X-SESSION-KEY:METHOD=AES-128,URI=\"https://keys.example.com/session.key?k=1\"\n"
        "#EXT-X-SESSION-DATA:DATA-ID=\"com.example.title\",URI=\"data:text/plain;base64,SGVsbG8=\"\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=1600000,CODECS=\"avc1.4d401f,mp4a.40.2\",RESOLUTION=1280x720\n"
        "https://cdn2.example.com/720p/index.m3u8?token=z\n";
    const std::string expectedMaster =
        "#EXTM3U\n"
        "#EXT-X-VERSION:4\n"
        "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud\",NAME=\"English\",DEFAULT=YES,URI=\"" +
        P("https://cdn.example.com/hls/master/audio/en.m3u8?lang=en") + "\"\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=800000,RESOLUTION=640x360,AUDIO=\"aud\"\n" +
        P("https://cdn.example.com/hls/master/low/index.m3u8") + "\n"
        "#EXT-X-I-FRAME-STREAM-INF:BANDWIDTH=90000,URI=\"" +
        P("https://cdn.example.com/hls/master/iframe/index.m3u8") + "\"\n"
        "#EXT-X-SESSION-KEY:METHOD=AES-128,URI=\"" +
        P("https://keys.example.com/session.key?k=1") + "\"\n"
        "#EXT-X-SESSION-DATA:DATA-ID=\"com.example.title\",URI=\"data:text/plain;base64,SGVsbG8=\"\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=1600000,CODECS=\"avc1.4d401f,mp4a.40.2\",RESOLUTION=1280x720\n" +
        P("https://cdn2.example.com/720p/index.m3u8?token=z") + "\n";
    const std::string masterOut = rewrite_playlist(master, masterBase, P);
    CHECK_EQ(masterOut, expectedMaster);
    CHECK(masterOut.find("URI=\"data:text/plain") != std::string::npos);

    // Nested media playlist: follow the rewritten "low" variant (unwrap P(...))
    // and rewrite the media playlist against that effective URL.
    std::string lowAbs;
    {
        std::istringstream iss(masterOut);
        std::string line;
        while (std::getline(iss, line)) {
            if (line.find("P(") == 0 && line.find("/low/index.m3u8") != std::string::npos) {
                lowAbs = line.substr(2, line.size() - 3);
                break;
            }
        }
    }
    CHECK_EQ(lowAbs, std::string("https://cdn.example.com/hls/master/low/index.m3u8"));
    const std::string media =
        "#EXTM3U\n"
        "#EXT-X-VERSION:7\n"
        "#EXT-X-TARGETDURATION:6\n"
        "#EXT-X-MEDIA-SEQUENCE:0\n"
        "#EXT-X-MAP:URI=\"../init/init.mp4?m=1\"\n"
        "#EXT-X-KEY:METHOD=AES-128,URI=\"../key.bin?k=1\"\n"
        "#EXTINF:6.0,\n"
        "seg-1.ts?part=1\n"
        "#EXTINF:6.0,\n"
        "seg-2.ts?part=2\n"
        "#EXT-X-ENDLIST\n";
    const std::string expectedMedia =
        "#EXTM3U\n"
        "#EXT-X-VERSION:7\n"
        "#EXT-X-TARGETDURATION:6\n"
        "#EXT-X-MEDIA-SEQUENCE:0\n"
        "#EXT-X-MAP:URI=\"" + P("https://cdn.example.com/hls/master/init/init.mp4?m=1") + "\"\n"
        "#EXT-X-KEY:METHOD=AES-128,URI=\"" + P("https://cdn.example.com/hls/master/key.bin?k=1") + "\"\n"
        "#EXTINF:6.0,\n" + P("https://cdn.example.com/hls/master/low/seg-1.ts?part=1") + "\n"
        "#EXTINF:6.0,\n" + P("https://cdn.example.com/hls/master/low/seg-2.ts?part=2") + "\n"
        "#EXT-X-ENDLIST\n";
    CHECK_EQ(rewrite_playlist(media, lowAbs, P), expectedMedia);

    // Query-only URI line and bare data: URI line.
    CHECK_EQ(rewrite_playlist("?token=new\n", base, P),
             P("https://cdn.example.com/hls/abc/index.m3u8?token=new") + "\n");
    CHECK_EQ(rewrite_playlist("data:video/mp2t;base64,AAAA\n", base, P),
             std::string("data:video/mp2t;base64,AAAA\n"));

    // CRLF is normalized to LF and \r is not left in rewritten URIs.
    CHECK_EQ(rewrite_playlist("#EXTM3U\r\n#EXTINF:5,\r\nseg.ts\r\n#EXT-X-ENDLIST\r\n", base, P),
             "#EXTM3U\n#EXTINF:5,\n" + P("https://cdn.example.com/hls/abc/seg.ts") +
                 "\n#EXT-X-ENDLIST\n");

    // UTF-8 BOM is preserved at the start of the output.
    CHECK_EQ(rewrite_playlist("\xEF\xBB\xBF#EXTM3U\n#EXTINF:1,\nseg.ts\n", base, P),
             std::string("\xEF\xBB\xBF#EXTM3U\n#EXTINF:1,\n") +
                 P("https://cdn.example.com/hls/abc/seg.ts") + "\n");

    // Blank lines are preserved; surrounding spaces around a bare URI are trimmed.
    CHECK_EQ(rewrite_playlist("#EXTM3U\n\n#EXTINF:1,\n\n  seg.ts  \n", base, P),
             "#EXTM3U\n\n#EXTINF:1,\n\n" + P("https://cdn.example.com/hls/abc/seg.ts") + "\n");

    // Non-EXT comment lines are never rewritten, even if they mention URI=.
    CHECK_EQ(rewrite_playlist("#EXTM3U\n# comment URI=\"foo.ts\"\n#EXT-X-ENDLIST\n", base, P),
             "#EXTM3U\n# comment URI=\"foo.ts\"\n#EXT-X-ENDLIST\n");

    // No trailing newline: output still ends with a newline per line.
    CHECK_EQ(rewrite_playlist("#EXTM3U", base, P), std::string("#EXTM3U\n"));
}

// ===========================================================================
// Proxy object tests (no loopback traffic)
// ===========================================================================

void test_proxify_lifecycle() {
    hanime::MediaProxy proxy;
    CHECK(!proxy.running());
    CHECK(proxy.local_origin().empty());

    const std::string raw =
        "https://cdn.example.com/path/seg 1.ts?x=1&y=a+b&z=100%25&w=/(a),'!'~-._";
    // Not started: raw URL is returned untouched.
    CHECK_EQ(proxy.proxify(raw), raw);
    CHECK_EQ(proxy.proxify("data:text/plain,hi"), std::string("data:text/plain,hi"));
    CHECK_EQ(proxy.proxify(""), std::string(""));
    CHECK_EQ(proxy.depoxify("https://cdn.example.com/x"), std::string("https://cdn.example.com/x"));
    CHECK_EQ(proxy.depoxify(""), std::string(""));

    proxy.start();
    CHECK(proxy.running());
    const std::string origin = proxy.local_origin();
    CHECK(origin.rfind("http://127.0.0.1:", 0) == 0);
    CHECK(origin.find("0.0.0.0") == std::string::npos);
    CHECK(origin.find("localhost") == std::string::npos);
    CHECK(proxy.local_origin() == origin);

    const std::string local = proxy.proxify(raw);
    CHECK(local.rfind(origin + "/p/", 0) == 0);
    CHECK(local.find("https://") == std::string::npos);  // upstream URL is encoded
    CHECK(local.find("%3A%2F%2F") != std::string::npos);
    CHECK(local.find(' ') == std::string::npos);
    CHECK(local.find("%20") != std::string::npos);
    CHECK(local.find("a%2Bb") != std::string::npos);
    CHECK(local.find("%25") != std::string::npos);
    CHECK(local.find("~-._") != std::string::npos);  // unreserved characters stay raw
    CHECK(local.find("%2F") != std::string::npos);   // path separators are encoded in `u`
    CHECK_EQ(proxy.depoxify(local), raw);
    CHECK_EQ(proxy.depoxify(local + "&extra=1"), raw);
    CHECK_EQ(proxy.depoxify(origin + "/p/other?u=x"), origin + "/p/other?u=x");
    CHECK_EQ(proxy.depoxify(origin + "/p/"), origin + "/p/");
    CHECK_EQ(proxy.depoxify(origin + "/p/other?u=" + enc("https://cdn.example.com/x")),
             origin + "/p/other?u=" + enc("https://cdn.example.com/x"));
    CHECK_EQ(proxy.depoxify(local), raw);
    {
        const std::string ptoken =
            local.substr(origin.size() + 3, local.find('?') - (origin.size() + 3));
        const std::string direct =
            origin + "/p/" + ptoken + "?u=" + enc("https://cdn.example.com/a%2Fb c+d");
        CHECK_EQ(proxy.depoxify(direct), std::string("https://cdn.example.com/a%2Fb c+d"));
    }
    CHECK_EQ(proxy.depoxify(origin + "/p/" + std::string(32, '0') + "?u=" + enc("https://cdn.example.com/x")),
             origin + "/p/" + std::string(32, '0') + "?u=" + enc("https://cdn.example.com/x"));

    // Non-http(s) URLs are never wrapped.
    CHECK_EQ(proxy.proxify("data:text/plain,hi"), std::string("data:text/plain,hi"));
    CHECK_EQ(proxy.proxify("file:///C:/Windows/win.ini"), std::string("file:///C:/Windows/win.ini"));
    CHECK_EQ(proxy.proxify("ftp://example.com/a"), std::string("ftp://example.com/a"));
    CHECK_EQ(proxy.proxify(""), std::string(""));
    CHECK_EQ(proxy.proxify("/relative/path"), std::string("/relative/path"));

    // start() is idempotent and keeps the same origin/token.
    proxy.start();
    CHECK(proxy.running());
    CHECK(proxy.local_origin() == origin);
    CHECK_EQ(proxy.proxify(raw), local);

    // A URL from a previous run is not accepted once stopped.
    proxy.stop();
    CHECK(!proxy.running());
    CHECK(proxy.local_origin().empty());
    CHECK_EQ(proxy.proxify(raw), raw);
    proxy.stop();  // idempotent
    CHECK(!proxy.running());

    // Restart yields a fresh token (and no longer accepts the old URL).
    proxy.start();
    CHECK(proxy.running());
    const std::string origin2 = proxy.local_origin();
    CHECK(origin2.rfind("http://127.0.0.1:", 0) == 0);
    const std::string local2 = proxy.proxify(raw);
    CHECK(local2 != local);
    CHECK_EQ(proxy.depoxify(local2), raw);
    CHECK_EQ(proxy.depoxify(local), local);  // old token no longer recognized
    proxy.stop();
    CHECK(!proxy.running());

    // Destructor while running must stop cleanly without throwing.
    {
        hanime::MediaProxy scoped;
        scoped.start();
        CHECK(scoped.running());
        CHECK(scoped.proxify(raw).rfind(scoped.local_origin() + "/p/", 0) == 0);
    }
    CHECK(true);
}

void test_proxify_threads() {
    hanime::MediaProxy proxy;
    proxy.start();
    CHECK(proxy.running());
    const std::string raw = "https://cdn.example.com/live/seg.ts?x=a%2Fb+c&n=1";
    std::atomic<bool> ok{true};
    std::atomic<int> done{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&] {
            const std::string expect_local_prefix = proxy.local_origin();
            for (int i = 0; i < 1500; ++i) {
                const std::string local = proxy.proxify(raw);
                if (local.rfind(expect_local_prefix + "/p/", 0) != 0) ok.store(false);
                if (proxy.depoxify(local) != raw) ok.store(false);
                if (!proxy.local_origin().empty() &&
                    proxy.local_origin().rfind("http://127.0.0.1:", 0) != 0) {
                    ok.store(false);
                }
            }
            done.fetch_add(1);
        });
    }
    for (auto& th : threads) th.join();
    CHECK(ok.load());
    CHECK_EQ(done.load(), 4);
    // set_cookie_provider from several threads must not race/crash.
    std::vector<std::thread> setters;
    for (int t = 0; t < 4; ++t) {
        setters.emplace_back([&, t] {
            for (int i = 0; i < 50; ++i) {
                proxy.set_cookie_provider([t](const std::string&) {
                    return std::string("t=") + std::to_string(t);
                });
            }
        });
    }
    for (auto& th : setters) th.join();
    proxy.stop();
    CHECK(!proxy.running());
    CHECK_EQ(proxy.proxify(raw), raw);
}

// ===========================================================================
// Loopback integration tests
// ===========================================================================

void test_loopback() {
    // 256-byte patterned payload for range tests (contains NUL / high bytes).
    std::string mp4;
    mp4.reserve(256);
    for (int i = 0; i < 256; ++i) mp4.push_back(static_cast<char>(i));
    const std::string key_bytes = std::string("\x00\x01\x02\x03", 4) + "KEYKEY";

    const std::string master_body =
        "#EXTM3U\n"
        "#EXT-X-VERSION:3\n"
        "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud\",NAME=\"English\",DEFAULT=YES,URI=\"audio/en.m3u8?lang=en\"\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=800000,RESOLUTION=640x360,AUDIO=\"aud\"\n"
        "low/index.m3u8\n"
        "#EXT-X-I-FRAME-STREAM-INF:BANDWIDTH=90000,URI=\"iframe/index.m3u8\"\n"
        "#EXT-X-SESSION-KEY:METHOD=AES-128,URI=\"https://keys.example.invalid/session.key?k=1\"\n"
        "#EXT-X-SESSION-DATA:DATA-ID=\"com.example.title\",URI=\"data:text/plain;base64,SGVsbG8=\"\n";
    const std::string media_body =
        "#EXTM3U\n"
        "#EXT-X-VERSION:7\n"
        "#EXT-X-TARGETDURATION:6\n"
        "#EXT-X-MEDIA-SEQUENCE:0\n"
        "#EXT-X-MAP:URI=\"../init/init.mp4?m=1\"\n"
        "#EXT-X-KEY:METHOD=AES-128,URI=\"../key.bin?k=1\"\n"
        "#EXTINF:6.0,\n"
        "seg-1.ts?part=1\n"
        "#EXTINF:6.0,\n"
        "seg-2.ts?part=2\n"
        "#EXT-X-ENDLIST\n";

    RawServer upstream;
    const std::string up = "http://127.0.0.1:" + std::to_string(upstream.port());

    upstream.set_handler([&](const RawServer::Request& req) -> std::string {
        const std::string& t = req.target;
        if (t == "/redirect/master.m3u8?x=1") {
            return build_response(302, "Found", {{"Location", "/hls/final/master.m3u8?token=abc"}}, "");
        }
        if (t == "/hls/final/master.m3u8?token=abc") {
            return build_response(200, "OK",
                                  {{"Content-Type", "application/vnd.apple.mpegurl"},
                                   {"Cache-Control", "public, max-age=60"}},
                                  master_body);
        }
        if (t == "/hls/final/low/index.m3u8") {
            return build_response(200, "OK",
                                  {{"Content-Type", "application/x-mpegURL; charset=utf-8"}},
                                  media_body);
        }
        if (t == "/hls/final/key.bin?k=1") {
            return build_response(200, "OK", {{"Content-Type", "application/octet-stream"}}, key_bytes);
        }
        if (t == "/hls/final/low/seg-1.ts?part=1") {
            return serve_range(req, "video/mp2t", mp4);
        }
        if (t == "/slow.bin") {
            std::this_thread::sleep_for(std::chrono::milliseconds(1500));
            return build_response(200, "OK", {{"Content-Type", "application/octet-stream"}}, "slow");
        }
        if (t == "/chunked.bin") {
            return "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
                   "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
                   "5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n";
        }
        if (t == "/notfound") {
            return build_response(404, "Not Found", {{"Content-Type", "text/plain"}}, "nope\n");
        }
        if (t == "/empty") {
            return build_response(204, "No Content", {}, "");
        }
        if (t == "/redirect/video.mp4") {
            return build_response(302, "Found", {{"Location", "/media.mp4?sig=abc"}}, "");
        }
        if (t == "/media.mp4" || t == "/media.mp4?sig=abc" || t == "/media.mp4?a=b+c" ||
            t == "/media%20space.mp4") {
            return serve_range(req, "video/mp4", mp4);
        }
        return build_response(404, "Not Found", {{"Content-Type", "text/plain"}}, "unknown\n");
    });

    hanime::MediaProxy proxy;
    proxy.start();
    CHECK(proxy.running());
    const std::string origin = proxy.local_origin();
    const std::string token = token_from_local(proxy.proxify("https://placeholder.example/"), origin);
    CHECK_EQ(token.size(), 32u);
    CHECK_EQ(enc("AZaz09-._~"), std::string("AZaz09-._~"));

    std::mutex cookie_mu;
    std::string last_cookie_url;
    std::atomic<int> cookie_calls{0};
    proxy.set_cookie_provider([&](const std::string& url) -> std::string {
        {
            std::lock_guard<std::mutex> lk(cookie_mu);
            last_cookie_url = url;
        }
        cookie_calls.fetch_add(1);
        return "session=s3cr3t; theme=dark";
    });
    auto last_cookie = [&] {
        std::lock_guard<std::mutex> lk(cookie_mu);
        return last_cookie_url;
    };

    // ---------------------------------------------------------------- master
    const std::string master_up = up + "/redirect/master.m3u8?x=1";
    const std::string master_local = proxy.proxify(master_up);
    CHECK(master_local.rfind(origin + "/p/" + token + "?u=", 0) == 0);
    ClientResponse mr = http_request(master_local, "GET");
    CHECK_EQ(mr.status, 200);
    CHECK_EQ(to_lower(mr.header("content-type")), std::string("application/vnd.apple.mpegurl"));
    CHECK_EQ(mr.header("access-control-allow-origin"), std::string("*"));
    CHECK(to_lower(mr.header("cache-control")).find("no-store") != std::string::npos);
    CHECK_EQ(mr.header("content-length"), std::to_string(mr.body.size()));
    CHECK(!mr.body.empty());
    CHECK_EQ(mr.header("connection"), std::string("close"));
    CHECK(!mr.has_header("set-cookie"));
    // Redirected final base is used: `hls/final/` (not `/redirect/`).
    CHECK(mr.body.find(proxy.proxify(up + "/hls/final/low/index.m3u8")) != std::string::npos);
    CHECK(mr.body.find(proxy.proxify(up + "/hls/final/audio/en.m3u8?lang=en")) != std::string::npos);
    CHECK(mr.body.find(proxy.proxify(up + "/hls/final/iframe/index.m3u8")) != std::string::npos);
    CHECK(mr.body.find(proxy.proxify("https://keys.example.invalid/session.key?k=1")) !=
          std::string::npos);
    CHECK(mr.body.find("URI=\"data:text/plain;base64,SGVsbG8=\"") != std::string::npos);
    CHECK(mr.body.find("low/index.m3u8") == std::string::npos);
    CHECK(mr.body.find("audio/en.m3u8") == std::string::npos);
    CHECK(mr.body.find("https://keys.example.invalid/session.key") == std::string::npos);
    // The upstream redirect was followed by curl: two upstream requests.
    CHECK(cookie_calls.load() >= 1);
    CHECK_EQ(last_cookie(), master_up);

    {
        auto reqs = upstream.requests();
        const RawServer::Request* r1 = find_request(reqs, "GET", "/redirect/master.m3u8?x=1");
        CHECK(r1 != nullptr);
        if (r1 != nullptr) {
            CHECK_EQ(r1->header("user-agent"), std::string(hanime::kDefaultUserAgent));
            CHECK_EQ(r1->header("referer"), std::string("https://hanime1.me/"));
            CHECK_EQ(r1->header("cookie"), std::string("session=s3cr3t; theme=dark"));
            CHECK_EQ(r1->header("accept-encoding"), std::string("identity"));
            CHECK(r1->header("accept").find("*/*") != std::string::npos);
        }
        const RawServer::Request* r2 = find_request(reqs, "GET", "/hls/final/master.m3u8?token=abc");
        CHECK(r2 != nullptr);
        if (r2 != nullptr) {
            CHECK_EQ(r2->header("user-agent"), std::string(hanime::kDefaultUserAgent));
            CHECK_EQ(r2->header("referer"), std::string("https://hanime1.me/"));
            CHECK_EQ(r2->header("cookie"), std::string("session=s3cr3t; theme=dark"));
            CHECK_EQ(r2->header("accept-encoding"), std::string("identity"));
        }
    }

    // ------------------------------------------------------------- media (low)
    upstream.clear_requests();
    const std::string low_up = up + "/hls/final/low/index.m3u8";
    const std::string low_local = proxy.proxify(low_up);
    ClientResponse lr = http_request(low_local, "GET");
    CHECK_EQ(lr.status, 200);
    CHECK_EQ(lr.header("access-control-allow-origin"), std::string("*"));
    CHECK(to_lower(lr.header("content-type")).find("mpegurl") != std::string::npos);
    CHECK_EQ(lr.header("content-length"), std::to_string(lr.body.size()));
    CHECK(to_lower(lr.header("cache-control")).find("no-store") != std::string::npos);
    CHECK(lr.body.find("URI=\"" + proxy.proxify(up + "/hls/final/init/init.mp4?m=1") + "\"") !=
          std::string::npos);
    CHECK(lr.body.find("URI=\"" + proxy.proxify(up + "/hls/final/key.bin?k=1") + "\"") !=
          std::string::npos);
    CHECK(lr.body.find(proxy.proxify(up + "/hls/final/low/seg-1.ts?part=1")) != std::string::npos);
    CHECK(lr.body.find(proxy.proxify(up + "/hls/final/low/seg-2.ts?part=2")) != std::string::npos);
    CHECK(lr.body.find("../key.bin") == std::string::npos);
    CHECK(lr.body.find("seg-1.ts?part=1\n") == std::string::npos);
    {
        // The media playlist request upstream carried the cookie as well.
        auto reqs = upstream.requests();
        const RawServer::Request* r = find_request(reqs, "GET", "/hls/final/low/index.m3u8");
        CHECK(r != nullptr);
        if (r != nullptr) CHECK_EQ(r->header("cookie"), std::string("session=s3cr3t; theme=dark"));
    }

    // ------------------------------------------------------------------- key
    const std::string key_local = proxy.proxify(up + "/hls/final/key.bin?k=1");
    ClientResponse kr = http_request(key_local, "GET");
    CHECK_EQ(kr.status, 200);
    CHECK_EQ(kr.body, key_bytes);
    CHECK_EQ(kr.header("content-length"), std::to_string(key_bytes.size()));
    CHECK_EQ(kr.header("content-type"), std::string("application/octet-stream"));
    CHECK_EQ(kr.header("access-control-allow-origin"), std::string("*"));
    CHECK(!kr.has_header("set-cookie"));

    // ------------------------------------------------------- segment with Range
    upstream.clear_requests();
    const std::string seg_up = up + "/hls/final/low/seg-1.ts?part=1";
    const std::string seg_local = proxy.proxify(seg_up);
    ClientResponse sr = http_request(seg_local, "GET",
                                     {"Range: bytes=4-9", "X-Client-Secret: do-not-forward"});
    CHECK_EQ(sr.status, 206);
    CHECK_EQ(sr.body, mp4.substr(4, 6));
    CHECK_EQ(sr.header("content-length"), std::string("6"));
    CHECK_EQ(sr.header("content-range"), std::string("bytes 4-9/256"));
    CHECK_EQ(sr.header("accept-ranges"), std::string("bytes"));
    CHECK_EQ(to_lower(sr.header("cache-control")), std::string("public, max-age=60"));
    CHECK_EQ(sr.header("content-type"), std::string("video/mp2t"));
    CHECK_EQ(sr.header("etag"), std::string("\"v1\""));
    CHECK_EQ(sr.header("access-control-allow-origin"), std::string("*"));
    CHECK_EQ(sr.header("access-control-expose-headers"),
             std::string("Range, Content-Type, Content-Length, Content-Range, Accept-Ranges"));
    CHECK(!sr.has_header("set-cookie"));  // upstream Set-Cookie must not leak to the player
    {
        auto reqs = upstream.requests();
        const RawServer::Request* r = find_request(reqs, "GET", "/hls/final/low/seg-1.ts?part=1");
        CHECK(r != nullptr);
        if (r != nullptr) {
            CHECK_EQ(r->header("range"), std::string("bytes=4-9"));
            CHECK_EQ(r->header("referer"), std::string("https://hanime1.me/"));
            CHECK_EQ(r->header("cookie"), std::string("session=s3cr3t; theme=dark"));
            CHECK(!r->header("x-client-secret").size());
            CHECK(r->header("x-client-secret").empty());
        }
    }

    // Full segment (no Range) -> 200 with all bytes.
    ClientResponse sfull = http_request(seg_local, "GET");
    CHECK_EQ(sfull.status, 200);
    CHECK_EQ(sfull.body.size(), 256u);
    CHECK_EQ(sfull.body, mp4);
    CHECK_EQ(sfull.header("content-length"), std::string("256"));

    // ------------------------------------------------------------ direct video
    const std::string mp4_up = up + "/media.mp4?sig=abc";
    const std::string mp4_local = proxy.proxify(mp4_up);
    ClientResponse vr = http_request(mp4_local, "GET", {"Range: bytes=250-255"});
    CHECK_EQ(vr.status, 206);
    CHECK_EQ(vr.body, mp4.substr(250, 6));
    CHECK_EQ(vr.header("content-range"), std::string("bytes 250-255/256"));
    CHECK_EQ(vr.header("content-length"), std::string("6"));
    CHECK_EQ(vr.header("content-type"), std::string("video/mp4"));
    CHECK(!vr.has_header("set-cookie"));

    // Suffix range and open-ended range.
    ClientResponse suffix = http_request(mp4_local, "GET", {"Range: bytes=-4"});
    CHECK_EQ(suffix.status, 206);
    CHECK_EQ(suffix.body, mp4.substr(252, 4));
    CHECK_EQ(suffix.header("content-range"), std::string("bytes 252-255/256"));
    ClientResponse open = http_request(mp4_local, "GET", {"Range: bytes=250-"});
    CHECK_EQ(open.status, 206);
    CHECK_EQ(open.body, mp4.substr(250, 6));

    // HEAD: headers only, no body, Content-Length forwarded.
    upstream.clear_requests();
    ClientResponse hr = http_request(mp4_local, "HEAD");
    CHECK_EQ(hr.status, 200);
    CHECK(hr.body.empty());
    CHECK_EQ(hr.header("content-length"), std::string("256"));
    CHECK_EQ(hr.header("content-type"), std::string("video/mp4"));
    CHECK_EQ(hr.header("accept-ranges"), std::string("bytes"));
    CHECK_EQ(hr.header("access-control-allow-origin"), std::string("*"));
    {
        auto reqs = upstream.requests();
        const RawServer::Request* r = find_request(reqs, "HEAD", "/media.mp4?sig=abc");
        CHECK(r != nullptr);
        if (r != nullptr) CHECK_EQ(r->header("range"), std::string(""));
    }

    // Redirect on a non-playlist request: final body is streamed back.
    upstream.clear_requests();
    const std::string redir_video_local = proxy.proxify(up + "/redirect/video.mp4");
    ClientResponse rvr = http_request(redir_video_local, "GET");
    CHECK_EQ(rvr.status, 200);
    CHECK_EQ(rvr.body.size(), 256u);
    CHECK_EQ(rvr.body, mp4);
    CHECK_EQ(rvr.header("content-type"), std::string("video/mp4"));
    CHECK(!rvr.has_header("location"));
    CHECK(!rvr.has_header("set-cookie"));
    {
        auto reqs = upstream.requests();
        CHECK(find_request(reqs, "GET", "/redirect/video.mp4") != nullptr);
        CHECK(find_request(reqs, "GET", "/media.mp4?sig=abc") != nullptr);
    }

    // URL with raw space / plus in query string survives proxify + upstream.
    ClientResponse sp = http_request(proxy.proxify(up + "/media space.mp4"), "GET");
    CHECK_EQ(sp.status, 200);
    CHECK_EQ(sp.body, mp4);
    {
        auto reqs = upstream.requests();
        CHECK(find_request(reqs, "GET", "/media%20space.mp4") != nullptr);
    }
    ClientResponse plus = http_request(proxy.proxify(up + "/media.mp4?a=b+c"), "GET");
    CHECK_EQ(plus.status, 200);
    CHECK_EQ(plus.body, mp4);
    {
        auto reqs = upstream.requests();
        CHECK(find_request(reqs, "GET", "/media.mp4?a=b+c") != nullptr);
    }

    // ----------------------------------------------------- 404 / 204 / chunked
    ClientResponse nf = http_request(proxy.proxify(up + "/notfound"), "GET");
    CHECK_EQ(nf.status, 404);
    CHECK_EQ(nf.body, std::string("nope\n"));
    CHECK_EQ(nf.header("access-control-allow-origin"), std::string("*"));
    CHECK_EQ(nf.header("content-type"), std::string("text/plain"));

    ClientResponse empty = http_request(proxy.proxify(up + "/empty"), "GET");
    CHECK_EQ(empty.status, 204);
    CHECK(empty.body.empty());
    CHECK_EQ(empty.header("access-control-allow-origin"), std::string("*"));

    ClientResponse ch = http_request(proxy.proxify(up + "/chunked.bin"), "GET");
    CHECK_EQ(ch.status, 200);
    CHECK_EQ(ch.body, std::string("hello world"));
    CHECK_EQ(ch.header("content-type"), std::string("application/octet-stream"));
    CHECK(!ch.has_header("transfer-encoding"));
    CHECK_EQ(ch.header("access-control-allow-origin"), std::string("*"));

    // ------------------------------------------------------------- CORS/OPTIONS
    ClientResponse opt = http_request(origin + "/p/" + token + "?u=x", "OPTIONS");
    CHECK_EQ(opt.status, 204);
    CHECK(opt.body.empty());
    CHECK_EQ(opt.header("access-control-allow-origin"), std::string("*"));
    CHECK(opt.header("access-control-allow-methods").find("GET") != std::string::npos);
    CHECK(opt.header("access-control-allow-methods").find("HEAD") != std::string::npos);
    CHECK(opt.header("access-control-allow-methods").find("OPTIONS") != std::string::npos);
    {
        const std::string allow_headers = opt.header("access-control-allow-headers");
        CHECK(allow_headers.find("Range") != std::string::npos);
        CHECK(allow_headers.find("Content-Type") != std::string::npos);
    }
    CHECK(opt.header("access-control-expose-headers").find("Content-Range") != std::string::npos);
    CHECK(opt.header("access-control-expose-headers").find("Accept-Ranges") != std::string::npos);
    CHECK(!opt.header("access-control-max-age").empty());
    CHECK(opt.header("allow").find("OPTIONS") != std::string::npos);

    // -------------------------------------------------------------- error paths
    {
        const ClientResponse bad_token =
            http_request(origin + "/p/" + std::string(32, 'f') + "?u=" + enc(up + "/media.mp4"), "GET");
        CHECK_EQ(bad_token.status, 403);
        CHECK_EQ(bad_token.header("access-control-allow-origin"), std::string("*"));
        CHECK_EQ(bad_token.header("content-type"), std::string("text/plain; charset=utf-8"));

        const ClientResponse no_u = http_request(origin + "/p/" + token + "?foo=bar", "GET");
        CHECK_EQ(no_u.status, 400);

        const ClientResponse empty_u = http_request(origin + "/p/" + token + "?u=", "GET");
        CHECK_EQ(empty_u.status, 400);

        const ClientResponse file_u =
            http_request(origin + "/p/" + token + "?u=" + enc("file:///C:/Windows/win.ini"), "GET");
        CHECK_EQ(file_u.status, 400);

        const ClientResponse bad_pct = http_request(origin + "/p/" + token + "?u=%ZZ", "GET");
        CHECK_EQ(bad_pct.status, 400);

        const ClientResponse post = http_request(origin + "/p/" + token + "?u=x", "POST");
        CHECK_EQ(post.status, 405);
        CHECK(post.header("allow").find("GET") != std::string::npos);

        // A request target that is not the token path is rejected as forbidden.
        const ClientResponse wrong_path = http_request(origin + "/other?u=x", "GET");
        CHECK_EQ(wrong_path.status, 403);
    }

    // --------------------------------------- cookie provider update + clearing
    upstream.clear_requests();
    {
        proxy.set_cookie_provider([](const std::string&) { return std::string("fresh=1"); });
        ClientResponse r = http_request(mp4_local, "GET", {"Range: bytes=0-3"});
        CHECK_EQ(r.status, 206);
        CHECK_EQ(r.body, mp4.substr(0, 4));
        auto reqs = upstream.requests();
        const RawServer::Request* rq = find_request(reqs, "GET", "/media.mp4?sig=abc");
        CHECK(rq != nullptr);
        if (rq != nullptr) CHECK_EQ(rq->header("cookie"), std::string("fresh=1"));
    }
    {
        proxy.set_cookie_provider({});
        upstream.clear_requests();
        ClientResponse r = http_request(mp4_local, "GET", {"Range: bytes=0-3"});
        CHECK_EQ(r.status, 206);
        auto reqs = upstream.requests();
        const RawServer::Request* rq = find_request(reqs, "GET", "/media.mp4?sig=abc");
        CHECK(rq != nullptr);
        if (rq != nullptr) CHECK(rq->header("cookie").empty());
    }

    // --------------------------------------------- stop() with in-flight request
    {
        const std::string slow_local = proxy.proxify(up + "/slow.bin");
        ClientResponse slow_resp;
        std::thread slow_client([&] { slow_resp = http_request(slow_local, "GET"); });
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        const auto t0 = std::chrono::steady_clock::now();
        proxy.stop();
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - t0)
                                 .count();
        slow_client.join();
        CHECK(!proxy.running());
        CHECK(elapsed < 3000);
        CHECK(slow_resp.status == 0 || slow_resp.status >= 400);
        CHECK_EQ(proxy.proxify(up + "/media.mp4"), up + "/media.mp4");
        // Allow the raw upstream thread (sleeping in the handler) to finish.
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    // ---------------------------------------------------------- restart cleans up
    {
        proxy.start();
        CHECK(proxy.running());
        CHECK(proxy.local_origin() != origin);
        const std::string new_local = proxy.proxify(up + "/media.mp4?sig=abc");
        ClientResponse r = http_request(new_local, "GET", {"Range: bytes=0-3"});
        CHECK_EQ(r.status, 206);
        CHECK_EQ(r.body, mp4.substr(0, 4));
        CHECK_EQ(r.header("content-range"), std::string("bytes 0-3/256"));
        proxy.stop();
        CHECK(!proxy.running());
    }
}

}  // namespace

int main() {
    WSADATA wsa{};
    if (::WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        std::fprintf(stderr, "WSAStartup failed\n");
        return 2;
    }

    auto run = [](const char* name, void (*fn)()) {
        const int before = g_failures;
        try {
            fn();
        } catch (const std::exception& e) {
            ++g_failures;
            std::fprintf(stderr, "UNCAUGHT in %s: %s\n", name, e.what());
        } catch (...) {
            ++g_failures;
            std::fprintf(stderr, "UNCAUGHT in %s: unknown exception\n", name);
        }
        std::printf("%-28s %s\n", name, (g_failures == before) ? "ok" : "FAILED");
    };

    run("test_resolve_url", &test_resolve_url);
    run("test_rewrite_attributes", &test_rewrite_attributes);
    run("test_rewrite_playlist", &test_rewrite_playlist);
    run("test_proxify_lifecycle", &test_proxify_lifecycle);
    run("test_proxify_threads", &test_proxify_threads);
    run("test_loopback", &test_loopback);

    ::WSACleanup();
    std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
