#pragma once
// Minimal synchronous libcurl transport + browser-compatible persistent cookie jar used by
// the service layer. This is an internal contract (not part of Service.h); tests may drive
// CookieJar and HttpClient directly.
//
// - CookieJar is a pure, self-contained RFC 6265-style jar (no networking, no filesystem).
// - HttpClient owns a CookieJar, performs blocking requests with manual redirect handling,
//   gzip/br decoding (libcurl), browser default headers and reference error mapping.
// - Transport failures throw hanime::AppError ("network"); HTTP status checks are the
//   caller's responsibility (HttpClient::send returns the final response as-is).
#include "hanime/Service.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace hanime {

struct HttpRequest {
    std::string method = "GET";  // GET, POST, DELETE (others are passed through as custom methods)
    std::string url;
    // Extra request headers ("Name", "value"). Defaults (Accept, Accept-Language, User-Agent)
    // are applied unless the caller supplies the same header name.
    std::vector<std::pair<std::string, std::string>> headers;
    // When non-empty the request is sent as application/x-www-form-urlencoded with this body.
    std::vector<std::pair<std::string, std::string>> form;
    // Raw body (used when `form` is empty). For POST the body is sent even when empty.
    std::string body;
    std::string content_type;  // Content-Type for a raw body
    bool follow_redirects = true;
    int max_redirects = 10;
    int timeout_ms = 40000;
    int connect_timeout_ms = 15000;
};

struct HttpResponse {
    long status = 0;
    std::string body;
    std::string final_url;
    std::string content_type;
    // True when Cloudflare answered with a challenge / mitigation rather than content.
    bool cf_challenge = false;
    // Headers of the final response (lower-case names, values trimmed, in wire order).
    std::vector<std::pair<std::string, std::string>> headers;

    [[nodiscard]] std::optional<std::string> header(std::string_view name) const;
};

// One cookie as stored in the jar.
struct StoredCookie {
    std::string name;
    std::string value;
    std::string domain;  // lower-case, no leading dot
    std::string path = "/";
    bool host_only = true;
    bool secure = false;
    bool http_only = false;
    std::int64_t expires = 0;  // Unix seconds; 0 = session cookie
    std::uint64_t creation = 0;  // insertion order for RFC 6265 cookie ordering (not persisted)
};

// Pure cookie jar. Callers pass an explicit `now` (Unix seconds) so expiry is deterministic.
class CookieJar {
public:
    // Applies one Set-Cookie header received for `url` (e.g. "https://hanime1.me/").
    void apply_set_cookie(const std::string& url, const std::string& set_cookie, std::int64_t now);

    // Imports a cookie captured from WebView2. Only cookies for the site host (or a parent
    // domain of it) are accepted. An `expires` in the past removes a matching stored cookie.
    void import_cookie_input(const CookieInput& cookie, const std::string& site_host, std::int64_t now);

    // "name=value; name2=value2" suitable for a Cookie request header, or "".
    [[nodiscard]] std::string cookie_header(const std::string& url, std::int64_t now) const;

    // Cookies for handing back to WebView2 / persistence.
    [[nodiscard]] std::vector<CookieInput> export_cookies() const;

    // Removes expired entries; returns the number removed.
    std::size_t purge_expired(std::int64_t now);

    void clear();
    // Logout semantics: drop every cookie except Cloudflare's clearance cookie.
    void clear_auth();

    [[nodiscard]] const std::vector<StoredCookie>& cookies() const { return cookies_; }
    [[nodiscard]] bool empty() const { return cookies_.empty(); }
    [[nodiscard]] std::size_t size() const { return cookies_.size(); }

    // Reference-compatible persistence: JSON array of {"url": ..., "value": <raw Set-Cookie>}.
    [[nodiscard]] std::string to_json() const;
    // Never throws: malformed JSON yields an empty jar. `now` filters expired cookies.
    static CookieJar from_json(const std::string& json, std::int64_t now);

    static bool is_expired(const StoredCookie& cookie, std::int64_t now);
    static bool domain_matches(const std::string& host, const std::string& cookie_domain, bool host_only);
    static bool path_matches(const std::string& request_path, const std::string& cookie_path);

private:
    std::vector<StoredCookie> cookies_;
    std::uint64_t next_creation_ = 1;
};

class HttpClient {
public:
    // `cookieFile` is optional; when given, existing cookies are loaded and every mutation is
    // persisted atomically (best effort) so logins survive restarts.
    explicit HttpClient(std::string cookieFile = {});
    ~HttpClient();
    HttpClient(const HttpClient&) = delete;
    HttpClient& operator=(const HttpClient&) = delete;
    HttpClient(HttpClient&&) = delete;
    HttpClient& operator=(HttpClient&&) = delete;

    void set_cookie_file(const std::string& cookieFile);
    [[nodiscard]] const std::string& cookie_file() const;

    void import_cookies(const std::vector<CookieInput>& cookies, const std::string& site_host);
    [[nodiscard]] std::vector<CookieInput> export_cookies() const;
    void clear_auth_cookies();
    void clear_cookies();

    // Optional Cloudflare challenge handler (see AppServices::CloudflareSolver). The handler is
    // invoked while the client mutex is held, so it must not call back into HttpClient.
    using CloudflareHandler =
        std::function<CloudflareSolution(const std::string& url, const std::string& method)>;
    void set_cloudflare_handler(CloudflareHandler handler);

    // Performs the request (following redirects when requested). Throws AppError("network")
    // on transport errors. The returned response is always the final HTTP response.
    [[nodiscard]] HttpResponse send(const HttpRequest& request);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace hanime
