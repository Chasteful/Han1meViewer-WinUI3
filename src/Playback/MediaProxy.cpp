// Loopback-only media proxy: HLS playlist rewriting + streaming Range forwarding.
//
// Security model: the listener binds 127.0.0.1 only, on an ephemeral port, and every
// proxy URL carries a random per-start token (capability URL). Request URLs are
// validated to be http(s) before being handed to libcurl; non-http schemes are rejected.
// Cookies and proxy tokens are never logged.
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>

#include <curl/curl.h>

#include "hanime/Error.h"
#include "hanime/MediaProxy.h"
#include "hanime/Models.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <random>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "bcrypt.lib")

namespace hanime {
namespace {

// ---------------------------------------------------------------------------
// Small ASCII helpers
// ---------------------------------------------------------------------------

constexpr std::size_t kMaxRequestHeaderBytes = 64 * 1024;
constexpr std::size_t kMaxPlaylistBytes = 8 * 1024 * 1024;
constexpr const char* kExposeHeaders =
    "Range, Content-Type, Content-Length, Content-Range, Accept-Ranges";
constexpr const char* kAllowHeaders =
    "Range, Content-Type, Content-Length, Content-Range, Accept-Ranges, Accept, Origin, If-Range";
constexpr const char* kDefaultReferer = "https://hanime1.me/";
constexpr const char* kNoproxyLocal = "127.0.0.1,localhost,::1";

bool is_ascii_space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
}

std::string_view trim_view(std::string_view s) {
    std::size_t b = 0;
    std::size_t e = s.size();
    while (b < e && is_ascii_space(s[b])) ++b;
    while (e > b && is_ascii_space(s[e - 1])) --e;
    return s.substr(b, e - b);
}

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

bool starts_with_ci(std::string_view s, std::string_view prefix) {
    if (s.size() < prefix.size()) return false;
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        char a = s[i];
        char b = prefix[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

bool is_http_url(std::string_view s) {
    if (!starts_with_ci(s, "http://") && !starts_with_ci(s, "https://")) return false;
    for (unsigned char c : s) {
        if (c < 0x20 || c == 0x7f) return false;
    }
    return true;
}

// Percent-encodes everything outside RFC 3986 unreserved characters. Used for the `u`
// query parameter of local proxy URLs.
std::string percent_encode(std::string_view s) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 3);
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0f]);
        }
    }
    return out;
}

int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Decodes an application/x-www-form-urlencoded query component ('+' => space). Invalid
// percent escapes are kept literally.
std::string percent_decode_plus(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (c == '+') {
            out.push_back(' ');
        } else if (c == '%' && i + 2 < s.size()) {
            int hi = hex_value(s[i + 1]);
            int lo = hex_value(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
            } else {
                out.push_back(c);
            }
        } else {
            out.push_back(c);
        }
    }
    return out;
}

// libcurl's URL parser rejects raw spaces / control bytes. Real playlists occasionally
// contain unescaped spaces or non-ASCII bytes in segment names, so escape only those
// bytes while leaving the rest of the URL (including existing %XX) untouched.
std::string escape_unsafe_url_bytes(std::string_view s) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        if (c <= 0x20 || c >= 0x7f) {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0f]);
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// RFC 3986 reference resolution (no dependency on a URL library)
// ---------------------------------------------------------------------------

struct UrlParts {
    std::string scheme;
    bool has_authority = false;
    std::string authority;
    std::string path;
    bool has_query = false;
    std::string query;
    bool has_fragment = false;
    std::string fragment;
};

bool is_alpha(unsigned char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }

bool is_scheme_char(unsigned char c) {
    return is_alpha(c) || (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.';
}

// True when the string starts with a syntactically valid scheme followed by ':'.
bool has_scheme(std::string_view s) {
    if (s.empty() || !is_alpha(static_cast<unsigned char>(s[0]))) return false;
    for (std::size_t i = 1; i < s.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == ':') return true;
        if (!is_scheme_char(c)) return false;
    }
    return false;
}

void split_path_query_fragment(std::string_view s, std::string& path, bool& has_query,
                               std::string& query, bool& has_fragment, std::string& fragment) {
    has_query = false;
    has_fragment = false;
    query.clear();
    fragment.clear();
    std::size_t hash = s.find('#');
    if (hash != std::string_view::npos) {
        has_fragment = true;
        fragment.assign(s.substr(hash + 1));
        s = s.substr(0, hash);
    }
    std::size_t q = s.find('?');
    if (q != std::string_view::npos) {
        has_query = true;
        query.assign(s.substr(q + 1));
        s = s.substr(0, q);
    }
    path.assign(s);
}

bool parse_absolute_url(std::string_view s, UrlParts& out) {
    if (!has_scheme(s)) return false;
    std::size_t colon = s.find(':');
    out.scheme.assign(s.substr(0, colon));
    std::string_view rest = s.substr(colon + 1);
    if (rest.size() >= 2 && rest[0] == '/' && rest[1] == '/') {
        out.has_authority = true;
        rest.remove_prefix(2);
        std::size_t aend = rest.find_first_of("/?#");
        if (aend == std::string_view::npos) {
            out.authority.assign(rest);
            rest = {};
        } else {
            out.authority.assign(rest.substr(0, aend));
            rest.remove_prefix(aend);
        }
    }
    bool has_q = false;
    bool has_f = false;
    std::string q;
    std::string f;
    split_path_query_fragment(rest, out.path, has_q, q, has_f, f);
    out.has_query = has_q;
    out.query = std::move(q);
    out.has_fragment = has_f;
    out.fragment = std::move(f);
    return true;
}

void pop_last_segment(std::string& out) {
    std::size_t pos = out.find_last_of('/');
    if (pos == std::string::npos) {
        out.clear();
    } else {
        out.erase(pos);
    }
}

// RFC 3986 section 5.2.4.
std::string remove_dot_segments(std::string in) {
    std::string out;
    while (!in.empty()) {
        if (in.rfind("../", 0) == 0) {
            in.erase(0, 3);
        } else if (in.rfind("./", 0) == 0) {
            in.erase(0, 2);
        } else if (in.rfind("/./", 0) == 0) {
            in.replace(0, 3, "/");
        } else if (in == "/.") {
            in = "/";
        } else if (in.rfind("/../", 0) == 0) {
            in.replace(0, 4, "/");
            pop_last_segment(out);
        } else if (in == "/..") {
            in = "/";
            pop_last_segment(out);
        } else if (in == "." || in == "..") {
            in.clear();
        } else {
            std::size_t start = (in[0] == '/') ? 1 : 0;
            std::size_t next = in.find('/', start);
            if (next == std::string::npos) {
                out += in;
                in.clear();
            } else {
                out.append(in, 0, next);
                in.erase(0, next);
            }
        }
    }
    return out;
}

bool is_redirect_status(int status) {
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

bool url_path_ends_with_m3u8(std::string_view url) {
    std::size_t hash = url.find('#');
    if (hash != std::string_view::npos) url = url.substr(0, hash);
    std::size_t q = url.find('?');
    if (q != std::string_view::npos) url = url.substr(0, q);
    std::size_t scheme = url.find("://");
    if (scheme != std::string_view::npos) {
        std::size_t path_start = url.find('/', scheme + 3);
        if (path_start == std::string_view::npos) return false;
        url = url.substr(path_start);
    }
    return url.size() >= 5 && to_lower_ascii(url.substr(url.size() - 5)) == ".m3u8";
}

const char* reason_phrase(int status) {
    switch (status) {
        case 200: return "OK";
        case 201: return "Created";
        case 202: return "Accepted";
        case 203: return "Non-Authoritative Information";
        case 204: return "No Content";
        case 206: return "Partial Content";
        case 300: return "Multiple Choices";
        case 301: return "Moved Permanently";
        case 302: return "Found";
        case 303: return "See Other";
        case 304: return "Not Modified";
        case 307: return "Temporary Redirect";
        case 308: return "Permanent Redirect";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 408: return "Request Timeout";
        case 411: return "Length Required";
        case 413: return "Payload Too Large";
        case 416: return "Range Not Satisfiable";
        case 429: return "Too Many Requests";
        case 500: return "Internal Server Error";
        case 501: return "Not Implemented";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        case 504: return "Gateway Timeout";
        default: return "Status";
    }
}

// Rewrites every `URI="..."` attribute value found at an attribute boundary (start of
// line, after ':' or after ','). Quoted values of other attributes are skipped intact.
std::string rewrite_attribute_uris(
    const std::string& line, const std::string& base_url,
    const std::function<std::string(const std::string&)>& resolve_and_proxy) {
    std::string out;
    out.reserve(line.size() + 64);
    bool in_quotes = false;
    std::size_t i = 0;
    const std::size_t n = line.size();
    while (i < n) {
        char c = line[i];
        if (!in_quotes && line.compare(i, 5, "URI=\"") == 0) {
            bool at_boundary = (i == 0);
            if (!at_boundary) {
                std::size_t j = i;
                while (j > 0 && (line[j - 1] == ' ' || line[j - 1] == '\t')) --j;
                if (j > 0 && (line[j - 1] == ':' || line[j - 1] == ',')) at_boundary = true;
            }
            if (at_boundary) {
                out.append(line, i, 5);  // URI="
                std::size_t value_start = i + 5;
                std::size_t close = line.find('"', value_start);
                if (close == std::string::npos) {
                    out.append(line, value_start, std::string::npos);
                    return out;
                }
                std::string raw = line.substr(value_start, close - value_start);
                std::string resolved = media::resolve_url(base_url, raw);
                out += resolve_and_proxy(resolved);
                out.push_back('"');
                i = close + 1;
                continue;
            }
        }
        if (c == '"') in_quotes = !in_quotes;
        out.push_back(c);
        ++i;
    }
    return out;
}

}  // namespace

// ===========================================================================
// Pure HLS rewriting helpers (declared in include/hanime/MediaProxy.h)
// ===========================================================================

namespace media {

std::string resolve_url(const std::string& base_url, const std::string& raw) {
    std::string_view ref = trim_view(raw);
    if (ref.empty()) ref = std::string_view();

    // Any absolute URI (data:, http:, https:, ...) is returned unchanged.
    if (has_scheme(ref)) return std::string(ref);

    UrlParts base;
    if (!parse_absolute_url(base_url, base)) return std::string(ref);

    // Network-path reference: inherit the base scheme.
    if (ref.size() >= 2 && ref[0] == '/' && ref[1] == '/') {
        std::string_view rest = ref.substr(2);
        std::string authority;
        std::size_t aend = rest.find_first_of("/?#");
        if (aend == std::string_view::npos) {
            authority.assign(rest);
            rest = {};
        } else {
            authority.assign(rest.substr(0, aend));
            rest.remove_prefix(aend);
        }
        std::string path;
        std::string query;
        std::string fragment;
        bool has_q = false;
        bool has_f = false;
        split_path_query_fragment(rest, path, has_q, query, has_f, fragment);
        std::string out = base.scheme + "://" + authority + remove_dot_segments(path);
        if (has_q) out += "?" + query;
        if (has_f) out += "#" + fragment;
        return out;
    }

    std::string ref_path;
    std::string ref_query;
    std::string ref_fragment;
    bool ref_has_query = false;
    bool ref_has_fragment = false;
    split_path_query_fragment(ref, ref_path, ref_has_query, ref_query, ref_has_fragment,
                              ref_fragment);

    std::string target_path;
    bool target_has_query = false;
    std::string target_query;

    if (ref_path.empty()) {
        target_path = base.path;
        if (ref_has_query) {
            target_has_query = true;
            target_query = ref_query;
        } else {
            target_has_query = base.has_query;
            target_query = base.query;
        }
    } else {
        if (ref_path[0] == '/') {
            target_path = remove_dot_segments(ref_path);
        } else {
            std::string merged;
            if (base.has_authority && base.path.empty()) {
                merged = "/" + ref_path;
            } else {
                std::size_t slash = base.path.rfind('/');
                if (slash == std::string::npos) {
                    merged = ref_path;
                } else {
                    merged = base.path.substr(0, slash + 1) + ref_path;
                }
            }
            target_path = remove_dot_segments(merged);
        }
        target_has_query = ref_has_query;
        target_query = ref_query;
    }

    std::string out = base.scheme + ":";
    if (base.has_authority) out += "//" + base.authority;
    out += target_path;
    if (target_has_query) out += "?" + target_query;
    if (ref_has_fragment) out += "#" + ref_fragment;
    return out;
}

std::string rewrite_attributes(
    const std::string& line, const std::string& base_url,
    const std::function<std::string(const std::string&)>& resolve_and_proxy) {
    return rewrite_attribute_uris(line, base_url, resolve_and_proxy);
}

std::string rewrite_playlist(
    const std::string& body, const std::string& base_url,
    const std::function<std::string(const std::string&)>& resolve_and_proxy) {
    std::string out;
    out.reserve(body.size() + 256);
    std::size_t i = 0;
    // Preserve a UTF-8 BOM so the first tag is still recognised as a tag.
    if (body.size() >= 3 && static_cast<unsigned char>(body[0]) == 0xEF &&
        static_cast<unsigned char>(body[1]) == 0xBB &&
        static_cast<unsigned char>(body[2]) == 0xBF) {
        out.append(body, 0, 3);
        i = 3;
    }
    while (i < body.size()) {
        std::size_t nl = body.find('\n', i);
        std::string line = body.substr(i, nl == std::string::npos ? std::string::npos : nl - i);
        if (!line.empty() && line.back() == '\r') line.pop_back();

        std::string_view trimmed = trim_view(line);
        if (trimmed.empty()) {
            out.push_back('\n');
        } else if (trimmed.front() == '#') {
            if (trimmed.find("URI=\"") != std::string_view::npos) {
                out += rewrite_attribute_uris(line, base_url, resolve_and_proxy);
            } else {
                out.append(line);
            }
            out.push_back('\n');
        } else {
            std::string resolved = resolve_url(base_url, std::string(trimmed));
            out += resolve_and_proxy(resolved);
            out.push_back('\n');
        }
        if (nl == std::string::npos) break;
        i = nl + 1;
    }
    return out;
}

}  // namespace media

// ===========================================================================
// Process-wide library initialisation
// ===========================================================================

namespace {

void ensure_winsock() {
    static std::once_flag flag;
    std::call_once(flag, [] {
        WSADATA data{};
        int rc = WSAStartup(MAKEWORD(2, 2), &data);
        if (rc != 0) {
            throw AppError::network("Media proxy: WSAStartup failed (error " + std::to_string(rc) + ")");
        }
    });
}

void ensure_curl() {
    static std::once_flag flag;
    std::call_once(flag, [] {
        CURLcode rc = curl_global_init(CURL_GLOBAL_DEFAULT);
        if (rc != CURLE_OK) {
            throw AppError::network(std::string("Media proxy: curl_global_init failed: ") +
                                    curl_easy_strerror(rc));
        }
    });
}

std::string generate_token() {
    unsigned char bytes[16]{};
    NTSTATUS st = BCryptGenRandom(nullptr, bytes, static_cast<ULONG>(sizeof(bytes)),
                                  BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (st < 0) {
        std::random_device rd;
        for (unsigned char& b : bytes) b = static_cast<unsigned char>(rd() & 0xff);
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string token;
    token.reserve(sizeof(bytes) * 2);
    for (unsigned char b : bytes) {
        token.push_back(kHex[b >> 4]);
        token.push_back(kHex[b & 0x0f]);
    }
    return token;
}

std::string find_header(const std::vector<std::pair<std::string, std::string>>& headers,
                        std::string_view lower_name) {
    std::string result;
    for (const auto& kv : headers) {
        if (kv.first == lower_name) result = kv.second;  // last occurrence wins
    }
    return result;
}

std::string strip_crlf(std::string s) {
    s.erase(std::remove_if(s.begin(), s.end(), [](char c) { return c == '\r' || c == '\n'; }),
            s.end());
    return s;
}

}  // namespace

// ===========================================================================
// MediaProxy::Impl
// ===========================================================================

struct MediaProxy::Impl {
    // Lifecycle (start/stop serialised) --------------------------------------
    mutable std::mutex lifecycle_mutex;
    std::atomic<bool> running{false};

    // Local origin/token (shared with proxify/depoxify) ----------------------
    mutable std::shared_mutex state_mutex;
    std::string origin;
    std::string token;
    std::string prefix;  // origin + "/p/" + token

    // Optional upstream Cookie provider --------------------------------------
    mutable std::mutex cookie_mutex;
    MediaProxy::CookieProvider cookie_provider;

    // Optional upstream Referer provider -------------------------------------
    mutable std::mutex referer_mutex;
    MediaProxy::RefererProvider referer_provider;

    // Loopback listener -------------------------------------------------------
    SOCKET listen_socket = INVALID_SOCKET;
    std::thread accept_thread;
    std::atomic<bool> stop_requested{false};

    // Active client connections ----------------------------------------------
    std::mutex connections_mutex;
    std::condition_variable connections_cv;
    std::unordered_set<SOCKET> sockets;
    int active_workers = 0;

    struct TransferContext {
        Impl* impl = nullptr;
        SOCKET client = INVALID_SOCKET;
        bool is_head = false;
        bool headers_sent = false;
        bool buffering = false;
        bool headers_complete = false;
        bool client_failed = false;
        bool aborted = false;
        bool too_large = false;
        int status = 0;
        std::string current_url;
        std::string header_line_buffer;
        std::vector<std::pair<std::string, std::string>> headers;
        std::string playlist_body;
    };

    ~Impl() = default;

    void start();
    void stop();
    bool is_running() const { return running.load(); }
    std::string local_origin() const;
    std::string proxify(const std::string& upstream_url) const;
    std::string depoxify(const std::string& url) const;

    void accept_loop();
    void worker_entry(SOCKET client);
    void handle_connection(SOCKET client);
    bool token_matches(std::string_view path) const;

    std::string get_cookie(const std::string& upstream_url) const;
    std::string get_referer() const;
    bool send_all(SOCKET s, const char* data, std::size_t len) const;
    void send_simple(SOCKET s, int status, const std::string& body, const std::string& content_type,
                     bool head_only) const;
    void send_options(SOCKET s) const;
    bool send_stream_headers(TransferContext& ctx) const;
    void send_buffered_playlist(TransferContext& ctx, const std::string& effective_url) const;

    static std::size_t header_cb(char* buffer, std::size_t size, std::size_t nitems,
                                 void* userdata);
    static std::size_t write_cb(char* ptr, std::size_t size, std::size_t nmemb, void* userdata);
    static int progress_cb(void* clientp, curl_off_t dltotal, curl_off_t dlnow,
                           curl_off_t ultotal, curl_off_t ulnow);

    void process_header_line(TransferContext& ctx, const std::string& line) const;
};

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

void MediaProxy::Impl::start() {
    std::lock_guard<std::mutex> lifecycle(lifecycle_mutex);
    if (running.load()) return;

    stop_requested.store(false);
    ensure_winsock();
    ensure_curl();

    SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        throw AppError::network("Media proxy: socket() failed (WSA " +
                                std::to_string(WSAGetLastError()) + ")");
    }
    BOOL exclusive = TRUE;
    ::setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive),
                 static_cast<int>(sizeof(exclusive)));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(0);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);  // 127.0.0.1 only

    if (::bind(s, reinterpret_cast<sockaddr*>(&addr), static_cast<int>(sizeof(addr))) ==
        SOCKET_ERROR) {
        int err = WSAGetLastError();
        ::closesocket(s);
        throw AppError::network("Media proxy: bind(127.0.0.1:0) failed (WSA " +
                                std::to_string(err) + ")");
    }
    if (::listen(s, SOMAXCONN) == SOCKET_ERROR) {
        int err = WSAGetLastError();
        ::closesocket(s);
        throw AppError::network("Media proxy: listen() failed (WSA " + std::to_string(err) + ")");
    }
    sockaddr_in bound{};
    int bound_len = static_cast<int>(sizeof(bound));
    if (::getsockname(s, reinterpret_cast<sockaddr*>(&bound), &bound_len) == SOCKET_ERROR) {
        int err = WSAGetLastError();
        ::closesocket(s);
        throw AppError::network("Media proxy: getsockname() failed (WSA " +
                                std::to_string(err) + ")");
    }

    const unsigned short port = ntohs(bound.sin_port);
    std::string new_token;
    try {
        new_token = generate_token();
    } catch (...) {
        ::closesocket(s);
        throw AppError::internal("Media proxy: failed to generate URL token");
    }
    std::string new_origin = "http://127.0.0.1:" + std::to_string(port);

    listen_socket = s;
    {
        std::unique_lock<std::shared_mutex> lock(state_mutex);
        origin = new_origin;
        token = new_token;
        prefix = new_origin + "/p/" + new_token;
    }
    running.store(true);
    try {
        accept_thread = std::thread(&Impl::accept_loop, this);
    } catch (...) {
        running.store(false);
        stop_requested.store(true);
        {
            std::unique_lock<std::shared_mutex> lock(state_mutex);
            origin.clear();
            token.clear();
            prefix.clear();
        }
        ::closesocket(listen_socket);
        listen_socket = INVALID_SOCKET;
        throw AppError::internal("Media proxy: failed to start accept thread");
    }
}

void MediaProxy::Impl::stop() {
    std::lock_guard<std::mutex> lifecycle(lifecycle_mutex);
    stop_requested.store(true);
    running.store(false);
    {
        std::unique_lock<std::shared_mutex> lock(state_mutex);
        origin.clear();
        token.clear();
        prefix.clear();
    }
    if (accept_thread.joinable()) accept_thread.join();  // exits within ~100 ms; closes listener
    listen_socket = INVALID_SOCKET;

    // Interrupt in-flight client sockets (and via the libcurl progress callback, aborts
    // upstream transfers) and wait until every worker has released the Impl.
    std::unique_lock<std::mutex> lock(connections_mutex);
    while (active_workers > 0) {
        for (SOCKET s : sockets) ::shutdown(s, SD_BOTH);
        connections_cv.wait_for(lock, std::chrono::milliseconds(100),
                                [this] { return active_workers == 0; });
    }
}

std::string MediaProxy::Impl::local_origin() const {
    std::shared_lock<std::shared_mutex> lock(state_mutex);
    return origin;
}

std::string MediaProxy::Impl::proxify(const std::string& upstream_url) const {
    std::string_view trimmed = trim_view(upstream_url);
    if (trimmed.empty()) return upstream_url;
    if (!starts_with_ci(trimmed, "http://") && !starts_with_ci(trimmed, "https://")) {
        return upstream_url;
    }
    std::shared_lock<std::shared_mutex> lock(state_mutex);
    if (!running.load() || origin.empty() || token.empty()) return upstream_url;
    return origin + "/p/" + token + "?u=" + percent_encode(trimmed);
}

std::string MediaProxy::Impl::depoxify(const std::string& url) const {
    std::string prefix_copy;
    {
        std::shared_lock<std::shared_mutex> lock(state_mutex);
        if (!running.load() || prefix.empty()) return url;
        prefix_copy = prefix;
    }
    if (url.size() <= prefix_copy.size()) return url;
    if (url.compare(0, prefix_copy.size(), prefix_copy) != 0) return url;
    if (url[prefix_copy.size()] != '?') return url;
    std::string_view query(url.data() + prefix_copy.size() + 1,
                           url.size() - prefix_copy.size() - 1);
    while (!query.empty()) {
        std::size_t amp = query.find('&');
        std::string_view part = (amp == std::string_view::npos) ? query : query.substr(0, amp);
        std::size_t eq = part.find('=');
        if (eq != std::string_view::npos && part.substr(0, eq) == "u") {
            return percent_decode_plus(part.substr(eq + 1));
        }
        if (amp == std::string_view::npos) break;
        query.remove_prefix(amp + 1);
    }
    return url;
}

bool MediaProxy::Impl::token_matches(std::string_view path) const {
    std::shared_lock<std::shared_mutex> lock(state_mutex);
    if (token.empty()) return false;
    std::string expected = "/p/" + token;
    if (path.size() != expected.size()) return false;
    unsigned char diff = 0;
    for (std::size_t i = 0; i < expected.size(); ++i) {
        diff |= static_cast<unsigned char>(path[i]) ^ static_cast<unsigned char>(expected[i]);
    }
    return diff == 0;
}

std::string MediaProxy::Impl::get_cookie(const std::string& upstream_url) const {
    MediaProxy::CookieProvider provider;
    {
        std::lock_guard<std::mutex> lock(cookie_mutex);
        provider = cookie_provider;
    }
    if (!provider) return {};
    try {
        return provider(upstream_url);
    } catch (...) {
        return {};
    }
}

std::string MediaProxy::Impl::get_referer() const {
    MediaProxy::RefererProvider provider;
    {
        std::lock_guard<std::mutex> lock(referer_mutex);
        provider = referer_provider;
    }
    std::string referer;
    if (provider) {
        try {
            referer = strip_crlf(provider());
        } catch (...) {
        }
    }
    if (referer.empty()) referer = kDefaultReferer;
    return referer;
}

// ---------------------------------------------------------------------------
// Listener + worker threads
// ---------------------------------------------------------------------------

void MediaProxy::Impl::accept_loop() {
    for (;;) {
        if (stop_requested.load()) break;
        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET(listen_socket, &readfds);
        timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = 100 * 1000;
        int ready = ::select(0, &readfds, nullptr, nullptr, &tv);
        if (ready < 0) {
            if (stop_requested.load()) break;
            continue;
        }
        if (ready == 0) continue;

        SOCKET client = ::accept(listen_socket, nullptr, nullptr);
        if (client == INVALID_SOCKET) {
            if (stop_requested.load()) break;
            continue;
        }

        int one = 1;
        ::setsockopt(client, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one),
                     static_cast<int>(sizeof(one)));
        DWORD recv_timeout = 15000;
        DWORD send_timeout = 60000;
        ::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&recv_timeout),
                     static_cast<int>(sizeof(recv_timeout)));
        ::setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&send_timeout),
                     static_cast<int>(sizeof(send_timeout)));

        bool spawn = false;
        {
            std::lock_guard<std::mutex> lock(connections_mutex);
            if (!stop_requested.load()) {
                sockets.insert(client);
                ++active_workers;
                spawn = true;
            }
        }
        if (!spawn) {
            ::closesocket(client);
            break;
        }
        try {
            std::thread(&Impl::worker_entry, this, client).detach();
        } catch (...) {
            {
                std::lock_guard<std::mutex> lock(connections_mutex);
                sockets.erase(client);
                --active_workers;
            }
            connections_cv.notify_all();
            ::closesocket(client);
        }
    }
    if (listen_socket != INVALID_SOCKET) {
        ::closesocket(listen_socket);
        listen_socket = INVALID_SOCKET;
    }
}

void MediaProxy::Impl::worker_entry(SOCKET client) {
    try {
        handle_connection(client);
    } catch (...) {
        // Never let an exception escape a worker thread.
    }
    {
        std::lock_guard<std::mutex> lock(connections_mutex);
        sockets.erase(client);
        ::closesocket(client);
        --active_workers;
    }
    connections_cv.notify_all();
}

// ---------------------------------------------------------------------------
// Response helpers
// ---------------------------------------------------------------------------

bool MediaProxy::Impl::send_all(SOCKET s, const char* data, std::size_t len) const {
    std::size_t sent = 0;
    while (sent < len) {
        if (stop_requested.load()) return false;
        std::size_t remaining = len - sent;
        int chunk = static_cast<int>(std::min<std::size_t>(remaining, 1u << 20));
        int n = ::send(s, data + sent, chunk, 0);
        if (n > 0) {
            sent += static_cast<std::size_t>(n);
            continue;
        }
        if (n == SOCKET_ERROR) {
            int err = WSAGetLastError();
            if (err == WSAEINTR || err == WSAEWOULDBLOCK) continue;
        }
        return false;
    }
    return true;
}

void MediaProxy::Impl::send_simple(SOCKET s, int status, const std::string& body,
                                   const std::string& content_type, bool head_only) const {
    std::string head = "HTTP/1.1 " + std::to_string(status) + " " + reason_phrase(status) + "\r\n";
    head += "Access-Control-Allow-Origin: *\r\n";
    head += std::string("Access-Control-Expose-Headers: ") + kExposeHeaders + "\r\n";
    head += "Content-Type: " + content_type + "\r\n";
    head += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    if (status == 405) head += "Allow: GET, HEAD, OPTIONS\r\n";
    head += "Cache-Control: no-store\r\n";
    head += "Connection: close\r\n\r\n";
    if (!send_all(s, head.data(), head.size())) return;
    if (!head_only && !body.empty()) send_all(s, body.data(), body.size());
}

void MediaProxy::Impl::send_options(SOCKET s) const {
    std::string head = "HTTP/1.1 204 No Content\r\n";
    head += "Allow: GET, HEAD, OPTIONS\r\n";
    head += "Access-Control-Allow-Origin: *\r\n";
    head += "Access-Control-Allow-Methods: GET, HEAD, OPTIONS\r\n";
    head += std::string("Access-Control-Allow-Headers: ") + kAllowHeaders + "\r\n";
    head += std::string("Access-Control-Expose-Headers: ") + kExposeHeaders + "\r\n";
    head += "Access-Control-Max-Age: 600\r\n";
    head += "Content-Length: 0\r\n";
    head += "Cache-Control: no-store\r\n";
    head += "Connection: close\r\n\r\n";
    send_all(s, head.data(), head.size());
}

bool MediaProxy::Impl::send_stream_headers(TransferContext& ctx) const {
    ctx.headers_sent = true;
    std::string head =
        "HTTP/1.1 " + std::to_string(ctx.status) + " " + reason_phrase(ctx.status) + "\r\n";
    head += "Access-Control-Allow-Origin: *\r\n";
    head += std::string("Access-Control-Expose-Headers: ") + kExposeHeaders + "\r\n";
    const auto append = [&](const char* canonical, const char* lower) {
        std::string value = strip_crlf(find_header(ctx.headers, lower));
        if (!value.empty()) {
            head += canonical;
            head += ": ";
            head += value;
            head += "\r\n";
        }
    };
    append("Content-Type", "content-type");
    append("Content-Length", "content-length");
    append("Content-Range", "content-range");
    append("Accept-Ranges", "accept-ranges");
    append("Cache-Control", "cache-control");
    append("ETag", "etag");
    append("Last-Modified", "last-modified");
    append("Content-Encoding", "content-encoding");
    head += "Connection: close\r\n\r\n";
    return send_all(ctx.client, head.data(), head.size());
}

void MediaProxy::Impl::send_buffered_playlist(TransferContext& ctx,
                                              const std::string& effective_url) const {
    std::string content_type = strip_crlf(find_header(ctx.headers, "content-type"));
    if (content_type.empty()) content_type = "application/vnd.apple.mpegurl";
    std::string rewritten = media::rewrite_playlist(
        ctx.playlist_body, effective_url,
        [this](const std::string& absolute) { return this->proxify(absolute); });

    std::string head = "HTTP/1.1 200 OK\r\n";
    head += "Access-Control-Allow-Origin: *\r\n";
    head += std::string("Access-Control-Expose-Headers: ") + kExposeHeaders + "\r\n";
    head += "Content-Type: " + content_type + "\r\n";
    head += "Content-Length: " + std::to_string(rewritten.size()) + "\r\n";
    head += "Cache-Control: no-store\r\n";
    head += "Connection: close\r\n\r\n";
    ctx.headers_sent = true;
    if (!send_all(ctx.client, head.data(), head.size())) return;
    if (!rewritten.empty()) send_all(ctx.client, rewritten.data(), rewritten.size());
}

// ---------------------------------------------------------------------------
// libcurl callbacks
// ---------------------------------------------------------------------------

void MediaProxy::Impl::process_header_line(TransferContext& ctx, const std::string& line) const {
    if (line.rfind("HTTP/", 0) == 0) {
        ctx.headers.clear();
        ctx.headers_complete = false;
        ctx.status = 0;
        std::size_t sp = line.find(' ');
        if (sp != std::string::npos) {
            std::size_t i = sp + 1;
            while (i < line.size() && line[i] == ' ') ++i;
            int status = 0;
            bool any = false;
            while (i < line.size() && line[i] >= '0' && line[i] <= '9') {
                status = status * 10 + (line[i] - '0');
                any = true;
                ++i;
                if (status > 9999) break;
            }
            ctx.status = any ? status : 0;
        }
        return;
    }
    if (line.empty()) {
        ctx.headers_complete = true;
        if (is_redirect_status(ctx.status)) {
            std::string location = find_header(ctx.headers, "location");
            if (!location.empty()) ctx.current_url = media::resolve_url(ctx.current_url, location);
            return;  // redirect responses are never rewritten/streamed; libcurl follows them
        }
        if (!ctx.is_head && ctx.status >= 200 && ctx.status < 300) {
            std::string content_type = to_lower_ascii(find_header(ctx.headers, "content-type"));
            bool playlist = content_type.find("mpegurl") != std::string::npos ||
                            url_path_ends_with_m3u8(ctx.current_url);
            if (playlist) ctx.buffering = true;
        }
        return;
    }
    if (line[0] == ' ' || line[0] == '\t') return;  // obs-fold continuation: ignored
    std::size_t colon = line.find(':');
    if (colon == std::string::npos) return;
    std::string name = to_lower_ascii(std::string(trim_view(std::string_view(line).substr(0, colon))));
    std::string value = strip_crlf(
        std::string(trim_view(std::string_view(line).substr(colon + 1))));
    if (name.empty()) return;
    for (auto& kv : ctx.headers) {
        if (kv.first == name) {
            kv.second = value;
            return;
        }
    }
    ctx.headers.emplace_back(std::move(name), std::move(value));
}

std::size_t MediaProxy::Impl::header_cb(char* buffer, std::size_t size, std::size_t nitems,
                                        void* userdata) {
    auto* ctx = static_cast<TransferContext*>(userdata);
    const std::size_t len = size * nitems;
    if (ctx == nullptr || ctx->impl == nullptr) return len;
    ctx->header_line_buffer.append(buffer, len);
    for (;;) {
        std::size_t nl = ctx->header_line_buffer.find('\n');
        if (nl == std::string::npos) break;
        std::string line = ctx->header_line_buffer.substr(0, nl);
        ctx->header_line_buffer.erase(0, nl + 1);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        ctx->impl->process_header_line(*ctx, line);
    }
    return len;
}

std::size_t MediaProxy::Impl::write_cb(char* ptr, std::size_t size, std::size_t nmemb,
                                       void* userdata) {
    auto* ctx = static_cast<TransferContext*>(userdata);
    const std::size_t len = size * nmemb;
    if (ctx == nullptr || ctx->impl == nullptr) return 0;
    if (ctx->impl->stop_requested.load()) {
        ctx->aborted = true;
        return 0;
    }
    if (ctx->buffering) {
        if (ctx->playlist_body.size() + len > kMaxPlaylistBytes) {
            ctx->too_large = true;
            return 0;
        }
        ctx->playlist_body.append(ptr, len);
        return len;
    }
    if (!ctx->headers_sent) {
        if (!ctx->headers_complete || ctx->status <= 0 || !ctx->impl->send_stream_headers(*ctx)) {
            ctx->client_failed = true;
            return 0;
        }
    }
    if (!ctx->impl->send_all(ctx->client, ptr, len)) {
        ctx->client_failed = true;
        return 0;
    }
    return len;
}

int MediaProxy::Impl::progress_cb(void* clientp, curl_off_t, curl_off_t, curl_off_t,
                                  curl_off_t) {
    auto* ctx = static_cast<TransferContext*>(clientp);
    if (ctx == nullptr || ctx->impl == nullptr) return 0;
    if (ctx->impl->stop_requested.load()) {
        ctx->aborted = true;
        return 1;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// HTTP request handling
// ---------------------------------------------------------------------------

void MediaProxy::Impl::handle_connection(SOCKET client) {
    // ---- read request head -------------------------------------------------
    std::string raw;
    char buf[4096];
    while (raw.size() < kMaxRequestHeaderBytes) {
        int n = ::recv(client, buf, static_cast<int>(sizeof(buf)), 0);
        if (n > 0) {
            raw.append(buf, static_cast<std::size_t>(n));
            if (raw.find("\r\n\r\n") != std::string::npos ||
                raw.find("\n\n") != std::string::npos) {
                break;
            }
        } else if (n == 0) {
            break;
        } else {
            int err = WSAGetLastError();
            if (err == WSAEINTR) continue;
            break;
        }
    }
    if (raw.empty()) return;

    // ---- request line -------------------------------------------------------
    std::size_t line_end = raw.find('\n');
    std::string first = raw.substr(0, line_end == std::string::npos ? raw.size() : line_end);
    if (!first.empty() && first.back() == '\r') first.pop_back();
    std::size_t sp1 = first.find(' ');
    std::size_t sp2 = (sp1 == std::string::npos) ? std::string::npos : first.find(' ', sp1 + 1);
    if (sp1 == std::string::npos || sp2 == std::string::npos || sp2 == sp1 + 1) {
        send_simple(client, 400, "bad request\n", "text/plain; charset=utf-8", false);
        return;
    }
    std::string method = first.substr(0, sp1);
    std::string target = first.substr(sp1 + 1, sp2 - sp1 - 1);
    // (HTTP version token is not validated beyond being present.)

    // ---- headers ------------------------------------------------------------
    std::vector<std::pair<std::string, std::string>> request_headers;
    if (line_end != std::string::npos) {
        std::size_t pos = line_end + 1;
        while (pos < raw.size()) {
            std::size_t nl = raw.find('\n', pos);
            std::string line = raw.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) break;
            std::size_t colon = line.find(':');
            if (colon != std::string::npos) {
                std::string name =
                    to_lower_ascii(std::string(trim_view(std::string_view(line).substr(0, colon))));
                std::string value = std::string(
                    trim_view(std::string_view(line).substr(colon + 1)));
                if (!name.empty()) request_headers.emplace_back(std::move(name), std::move(value));
            }
            if (nl == std::string::npos) break;
            pos = nl + 1;
        }
    }

    const bool is_head = (method == "HEAD");
    if (method == "OPTIONS") {
        send_options(client);
        return;
    }
    if (method != "GET" && method != "HEAD") {
        send_simple(client, 405, "method not allowed\n", "text/plain; charset=utf-8", false);
        return;
    }

    // ---- route: /p/{token}?u={encoded upstream url} -------------------------
    std::string path = target;
    std::string query;
    std::size_t qpos = target.find('?');
    if (qpos != std::string::npos) {
        path = target.substr(0, qpos);
        query = target.substr(qpos + 1);
    }
    if (!token_matches(path)) {
        send_simple(client, 403, "forbidden\n", "text/plain; charset=utf-8", is_head);
        return;
    }

    std::string encoded_u;
    bool found_u = false;
    {
        std::string_view qs = query;
        while (!qs.empty()) {
            std::size_t amp = qs.find('&');
            std::string_view part = (amp == std::string_view::npos) ? qs : qs.substr(0, amp);
            std::size_t eq = part.find('=');
            if (eq != std::string_view::npos && part.substr(0, eq) == "u") {
                encoded_u.assign(part.substr(eq + 1));
                found_u = true;
                break;
            }
            if (amp == std::string_view::npos) break;
            qs.remove_prefix(amp + 1);
        }
    }
    if (!found_u) {
        send_simple(client, 400, "missing url\n", "text/plain; charset=utf-8", is_head);
        return;
    }

    std::string upstream = percent_decode_plus(encoded_u);
    if (!is_http_url(upstream)) {
        send_simple(client, 400, "invalid or unsupported url\n", "text/plain; charset=utf-8",
                    is_head);
        return;
    }

    // ---- upstream request ---------------------------------------------------
    CURL* curl = curl_easy_init();
    if (curl == nullptr) {
        send_simple(client, 502, "upstream client unavailable\n", "text/plain; charset=utf-8",
                    is_head);
        return;
    }

    TransferContext ctx;
    ctx.impl = this;
    ctx.client = client;
    ctx.is_head = is_head;
    std::string request_url = escape_unsafe_url_bytes(upstream);
    ctx.current_url = request_url;

    std::string cookie = strip_crlf(get_cookie(upstream));
    std::string range = strip_crlf(find_header(request_headers, "range"));
    std::string if_range = strip_crlf(find_header(request_headers, "if-range"));

    curl_slist* curl_headers = nullptr;
    const auto add_header = [&curl_headers](const std::string& h) {
        curl_slist* next = curl_slist_append(curl_headers, h.c_str());
        if (next != nullptr) curl_headers = next;
    };
    add_header("Accept: */*");
    add_header("Accept-Encoding: identity");
    add_header(std::string("Referer: ") + get_referer());
    if (!cookie.empty()) add_header("Cookie: " + cookie);
    if (!range.empty()) add_header("Range: " + range);
    if (!if_range.empty()) add_header("If-Range: " + if_range);

    std::string noproxy = kNoproxyLocal;
    if (const char* env_no_proxy = std::getenv("NO_PROXY"); env_no_proxy != nullptr && *env_no_proxy) {
        noproxy = std::string(env_no_proxy) + "," + noproxy;
    } else if (const char* env_no_proxy_lc = std::getenv("no_proxy");
               env_no_proxy_lc != nullptr && *env_no_proxy_lc) {
        noproxy = std::string(env_no_proxy_lc) + "," + noproxy;
    }

    curl_easy_setopt(curl, CURLOPT_URL, request_url.c_str());
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_NOPROXY, noproxy.c_str());
    const std::string user_agent = user_agent_string();
    curl_easy_setopt(curl, CURLOPT_USERAGENT, user_agent.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, curl_headers);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, &Impl::header_cb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &Impl::write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, &Impl::progress_cb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &ctx);
    if (is_head) {
        curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
    } else {
        curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    }

    CURLcode rc = curl_easy_perform(curl);

    char* effective = nullptr;
    if (rc == CURLE_OK) curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &effective);
    std::string final_url =
        (effective != nullptr && *effective != '\0') ? std::string(effective) : ctx.current_url;
    curl_slist_free_all(curl_headers);
    curl_easy_cleanup(curl);

    // ---- relay result -------------------------------------------------------
    if (ctx.client_failed || ctx.aborted) return;  // client gone or shutdown requested
    if (ctx.too_large) {
        send_simple(client, 502, "upstream playlist too large\n", "text/plain; charset=utf-8",
                    is_head);
        return;
    }
    if (rc != CURLE_OK) {
        if (ctx.headers_sent) return;  // truncated stream: closing the socket signals it
        const int status = (rc == CURLE_OPERATION_TIMEDOUT) ? 504 : 502;
        send_simple(client, status,
                    std::string("upstream request failed: ") + curl_easy_strerror(rc) + "\n",
                    "text/plain; charset=utf-8", is_head);
        return;
    }
    if (!ctx.headers_complete || ctx.status <= 0) {
        if (!ctx.headers_sent) {
            send_simple(client, 502, "upstream returned no response\n",
                        "text/plain; charset=utf-8", is_head);
        }
        return;
    }

    if (ctx.buffering && ctx.status >= 200 && ctx.status < 300) {
        std::string encoding = to_lower_ascii(strip_crlf(find_header(ctx.headers, "content-encoding")));
        if (!encoding.empty() && encoding != "identity") {
            send_simple(client, 502, "unsupported upstream playlist encoding\n",
                        "text/plain; charset=utf-8", false);
            return;
        }
        send_buffered_playlist(ctx, final_url);
        return;
    }

    if (!ctx.headers_sent) send_stream_headers(ctx);
}

// ===========================================================================
// MediaProxy public facade
// ===========================================================================

MediaProxy::MediaProxy() : impl_(std::make_unique<Impl>()) {}

MediaProxy::~MediaProxy() {
    if (impl_) {
        try {
            impl_->stop();
        } catch (...) {
            // Destructors must not throw.
        }
    }
}

void MediaProxy::set_cookie_provider(CookieProvider provider) {
    std::lock_guard<std::mutex> lock(impl_->cookie_mutex);
    impl_->cookie_provider = std::move(provider);
}

void MediaProxy::set_referer_provider(RefererProvider provider) {
    std::lock_guard<std::mutex> lock(impl_->referer_mutex);
    impl_->referer_provider = std::move(provider);
}

void MediaProxy::start() { impl_->start(); }

void MediaProxy::stop() { impl_->stop(); }

bool MediaProxy::running() const { return impl_->is_running(); }

std::string MediaProxy::local_origin() const { return impl_->local_origin(); }

std::string MediaProxy::proxify(const std::string& upstream_url) const {
    return impl_->proxify(upstream_url);
}

std::string MediaProxy::depoxify(const std::string& url) const { return impl_->depoxify(url); }

}  // namespace hanime
