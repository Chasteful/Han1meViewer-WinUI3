#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "hanime/HttpClient.h"

#include "ServiceInternals.h"
#include "hanime/Error.h"

#include <curl/curl.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <limits>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace hanime {

namespace {

constexpr std::size_t kMaxBodyBytes = 64u * 1024u * 1024u;

std::string http_date(std::int64_t unix_seconds) {
    static const char* kWeekdays[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char* kMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                    "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    const std::time_t t = static_cast<std::time_t>(unix_seconds);
    std::tm g{};
#if defined(_MSC_VER)
    gmtime_s(&g, &t);
#else
    gmtime_r(&t, &g);
#endif
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "%s, %02d %s %04d %02d:%02d:%02d GMT", kWeekdays[g.tm_wday % 7],
                  g.tm_mday, kMonths[g.tm_mon % 12], g.tm_year + 1900, g.tm_hour, g.tm_min, g.tm_sec);
    return std::string(buffer);
}

std::string default_cookie_path(const std::string& request_path) {
    if (request_path.empty() || request_path.front() != '/') return "/";
    const std::size_t last = request_path.rfind('/');
    if (last == std::string::npos || last == 0) return "/";
    return request_path.substr(0, last);
}

bool is_ip_literal(const std::string& host) {
    if (host.find(':') != std::string::npos) return true;
    if (host.find('[') != std::string::npos) return true;
    bool dots = false;
    for (const char ch : host) {
        if (ch == '.') {
            dots = true;
            continue;
        }
        if (ch < '0' || ch > '9') return false;
    }
    return dots;
}

struct HeaderSink {
    std::vector<std::pair<std::string, std::string>> headers;
};

std::size_t header_callback(char* buffer, std::size_t size, std::size_t nitems, void* userdata) {
    const std::size_t total = size * nitems;
    auto* sink = static_cast<HeaderSink*>(userdata);
    std::string line(buffer, total);
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
    if (line.rfind("HTTP/", 0) == 0) {
        // A new response (redirect hop, "100 Continue", proxy CONNECT) starts: keep only its headers.
        sink->headers.clear();
        return total;
    }
    if (line.empty()) return total;
    const std::size_t colon = line.find(':');
    if (colon == std::string::npos) return total;
    std::string name = svc::lower_ascii(svc::trim_ascii(std::string_view(line).substr(0, colon)));
    const std::string value = svc::trim_ascii(std::string_view(line).substr(colon + 1));
    if (!name.empty()) sink->headers.emplace_back(std::move(name), value);
    return total;
}

std::size_t write_callback(char* data, std::size_t size, std::size_t nitems, void* userdata) {
    const std::size_t total = size * nitems;
    auto* body = static_cast<std::string*>(userdata);
    if (body->size() + total > kMaxBodyBytes) return 0;  // aborts the transfer
    body->append(data, total);
    return total;
}

bool contains_ci(std::string_view haystack, std::string_view needle) {
    if (needle.empty()) return true;
    const std::string lower_hay = svc::lower_ascii(haystack);
    const std::string lower_needle = svc::lower_ascii(needle);
    return lower_hay.find(lower_needle) != std::string::npos;
}

bool detect_cf_challenge(long status, const std::vector<std::pair<std::string, std::string>>& headers,
                         const std::string& body) {
    for (const auto& [name, value] : headers) {
        if (name == "cf-mitigated" && contains_ci(value, "challenge")) return true;
    }
    if (status != 403 && status != 429 && status != 503) return false;
    // Signature of Cloudflare's interstitial pages (not a generic "Attention Required" block page).
    static const char* kSignatures[] = {
        "Just a moment", "cf-chl", "challenge-platform", "cf-browser-verification",
        "__cf_chl", "Enable JavaScript and cookies to continue", "challenge-error-text",
    };
    const std::size_t limit = std::min<std::size_t>(body.size(), 512 * 1024);
    const std::string_view head(body.data(), limit);
    for (const char* signature : kSignatures) {
        if (head.find(signature) != std::string_view::npos) return true;
    }
    return false;
}

AppError map_curl_error(CURLcode code) {
    switch (code) {
        case CURLE_OPERATION_TIMEDOUT:
            return AppError::network("请求超时，请检查网络连接后重试。");
        case CURLE_COULDNT_CONNECT:
        case CURLE_COULDNT_RESOLVE_HOST:
        case CURLE_COULDNT_RESOLVE_PROXY:
        case CURLE_SSL_CONNECT_ERROR:
        case CURLE_PEER_FAILED_VERIFICATION:
        case CURLE_SSL_CERTPROBLEM:
        case CURLE_SSL_CACERT_BADFILE:
        case CURLE_SSL_CRL_BADFILE:
        case CURLE_SSL_ISSUER_ERROR:
        case CURLE_SSL_INVALIDCERTSTATUS:
            return AppError::network("无法连接到站点，请检查网络连接或设置中的站点地址。");
        case CURLE_TOO_MANY_REDIRECTS:
            return AppError::network("站点重定向异常，请稍后重试。");
        case CURLE_WRITE_ERROR:
            return AppError::network("网络请求失败：响应内容过大或写入失败。");
        default:
            return AppError::network(std::string("网络请求失败：") + curl_easy_strerror(code));
    }
}

// Resolves a possibly-relative Location header against the current URL. Throws on non-http(s).
std::string resolve_location(const std::string& current, const std::string& location) {
    CURLU* handle = curl_url();
    if (!handle) throw AppError::network("站点重定向异常，请稍后重试。");
    char* out = nullptr;
    std::string resolved;
    bool ok = false;
    if (curl_url_set(handle, CURLUPART_URL, current.c_str(), 0) == CURLUE_OK &&
        curl_url_set(handle, CURLUPART_URL, location.c_str(), 0) == CURLUE_OK &&
        curl_url_get(handle, CURLUPART_URL, &out, 0) == CURLUE_OK && out != nullptr) {
        resolved = out;
        ok = true;
    }
    if (out) curl_free(out);
    curl_url_cleanup(handle);
    if (!ok) throw AppError::network("站点重定向异常，请稍后重试。");
    const std::string scheme = svc::url_scheme(resolved);
    if (scheme != "http" && scheme != "https") throw AppError::network("站点重定向异常，请稍后重试。");
    return resolved;
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// CookieJar
// ---------------------------------------------------------------------------------------------

bool CookieJar::is_expired(const StoredCookie& cookie, std::int64_t now) {
    return cookie.expires != 0 && cookie.expires <= now;
}

bool CookieJar::domain_matches(const std::string& host, const std::string& cookie_domain, bool host_only) {
    const std::string h = svc::lower_ascii(host);
    const std::string d = svc::lower_ascii(cookie_domain);
    if (d.empty()) return false;
    if (h == d) return true;
    if (host_only) return false;
    return h.size() > d.size() && h.compare(h.size() - d.size(), d.size(), d) == 0 &&
           h[h.size() - d.size() - 1] == '.';
}

bool CookieJar::path_matches(const std::string& request_path, const std::string& cookie_path) {
    const std::string request = request_path.empty() ? "/" : request_path;
    const std::string cookie = (cookie_path.empty() || cookie_path.front() != '/') ? "/" : cookie_path;
    if (request == cookie) return true;
    if (request.size() <= cookie.size()) return false;
    if (request.compare(0, cookie.size(), cookie) != 0) return false;
    if (cookie.back() == '/') return true;
    return request[cookie.size()] == '/';
}

void CookieJar::apply_set_cookie(const std::string& url, const std::string& set_cookie, std::int64_t now) {
    const std::string host = svc::url_host(url);
    if (host.empty()) return;
    const std::string request_path = svc::url_path(url);
    const std::string header = svc::trim_ascii(set_cookie);
    if (header.empty()) return;

    std::vector<std::string> parts;
    {
        std::size_t start = 0;
        while (start <= header.size()) {
            const std::size_t semi = header.find(';', start);
            const std::size_t end = semi == std::string::npos ? header.size() : semi;
            parts.push_back(header.substr(start, end - start));
            if (semi == std::string::npos) break;
            start = semi + 1;
        }
    }
    if (parts.empty()) return;
    const std::string& first = parts.front();
    const std::size_t eq = first.find('=');
    if (eq == std::string::npos) return;
    const std::string name = svc::trim_ascii(std::string_view(first).substr(0, eq));
    const std::string value = svc::trim_ascii(std::string_view(first).substr(eq + 1));
    if (name.empty()) return;

    std::string domain_attr;
    std::string path_attr;
    bool secure = false;
    bool http_only = false;
    bool has_max_age = false;
    std::int64_t max_age = 0;
    bool has_expires = false;
    std::int64_t expires = 0;

    for (std::size_t i = 1; i < parts.size(); ++i) {
        std::string attr = svc::trim_ascii(parts[i]);
        if (attr.empty()) continue;
        std::string attr_name;
        std::string attr_value;
        const std::size_t aeq = attr.find('=');
        if (aeq == std::string::npos) {
            attr_name = svc::lower_ascii(attr);
        } else {
            attr_name = svc::lower_ascii(svc::trim_ascii(std::string_view(attr).substr(0, aeq)));
            attr_value = svc::trim_ascii(std::string_view(attr).substr(aeq + 1));
        }
        if (attr_name == "domain") {
            std::size_t p = 0;
            while (p < attr_value.size() && attr_value[p] == '.') ++p;
            domain_attr = svc::lower_ascii(std::string_view(attr_value).substr(p));
            while (!domain_attr.empty() && domain_attr.back() == '.') domain_attr.pop_back();
        } else if (attr_name == "path") {
            if (!attr_value.empty() && attr_value.front() == '/') path_attr = attr_value;
        } else if (attr_name == "max-age") {
            if (!attr_value.empty()) {
                std::size_t p = 0;
                bool negative = false;
                if (attr_value[p] == '-' || attr_value[p] == '+') {
                    negative = attr_value[p] == '-';
                    ++p;
                }
                bool digits = p < attr_value.size();
                std::int64_t seconds = 0;
                for (; p < attr_value.size() && digits; ++p) {
                    if (attr_value[p] < '0' || attr_value[p] > '9') {
                        digits = false;
                        break;
                    }
                    if (seconds > 1000000000000LL) {
                        seconds = 1000000000000LL;
                    } else {
                        seconds = seconds * 10 + (attr_value[p] - '0');
                    }
                }
                if (digits) {
                    has_max_age = true;
                    max_age = negative ? -seconds : seconds;
                }
            }
        } else if (attr_name == "expires") {
            const std::time_t parsed = curl_getdate(attr_value.c_str(), nullptr);
            if (parsed != static_cast<std::time_t>(-1)) {
                has_expires = true;
                expires = static_cast<std::int64_t>(parsed);
            }
        } else if (attr_name == "secure") {
            secure = true;
        } else if (attr_name == "httponly") {
            http_only = true;
        }
    }

    StoredCookie cookie;
    cookie.name = name;
    cookie.value = value;
    cookie.secure = secure;
    cookie.http_only = http_only;

    if (!domain_attr.empty()) {
        if (!domain_matches(host, domain_attr, false)) return;  // reject foreign-domain cookies
        cookie.domain = domain_attr;
        cookie.host_only = false;
    } else {
        cookie.domain = host;
        cookie.host_only = true;
    }
    cookie.path = path_attr.empty() ? default_cookie_path(request_path) : path_attr;

    if (has_max_age) {
        if (max_age <= 0) {
            cookie.expires = now;
        } else {
            cookie.expires = now + max_age;
        }
    } else if (has_expires) {
        cookie.expires = expires;
    } else {
        cookie.expires = 0;
    }

    const bool expired = is_expired(cookie, now);
    auto matches = [&](const StoredCookie& c) {
        return c.name == cookie.name && c.domain == cookie.domain && c.path == cookie.path;
    };
    const auto existing = std::find_if(cookies_.begin(), cookies_.end(), matches);
    if (expired) {
        if (existing != cookies_.end()) cookies_.erase(existing);
        return;
    }
    if (existing != cookies_.end()) {
        cookie.creation = existing->creation;  // RFC 6265: keep original creation time on replace
        *existing = std::move(cookie);
    } else {
        cookie.creation = next_creation_++;
        cookies_.push_back(std::move(cookie));
    }
}

void CookieJar::import_cookie_input(const CookieInput& input, const std::string& site_host, std::int64_t now) {
    const std::string host = svc::lower_ascii(svc::trim_ascii(site_host));
    if (host.empty() || input.name.empty()) return;

    std::string domain;
    for (const char ch : input.domain) {
        if (ch == '.') {
            if (domain.empty()) continue;
        }
        domain += static_cast<char>((ch >= 'A' && ch <= 'Z') ? ch - 'A' + 'a' : ch);
    }
    while (!domain.empty() && domain.back() == '.') domain.pop_back();
    if (!domain.empty() && !domain_matches(host, domain, false)) return;

    std::string header = input.name + "=" + input.value;
    if (!input.path.empty()) {
        header += "; Path=";
        header += input.path.front() == '/' ? input.path : "/" + input.path;
    }
    if (!domain.empty()) header += "; Domain=" + domain;
    if (input.secure) header += "; Secure";
    if (input.http_only) header += "; HttpOnly";
    if (input.expires > 0) header += "; Max-Age=" + std::to_string(input.expires - now);

    apply_set_cookie("https://" + host + "/", header, now);
}

std::string CookieJar::cookie_header(const std::string& url, std::int64_t now) const {
    const std::string host = svc::url_host(url);
    if (host.empty()) return {};
    const std::string scheme = svc::url_scheme(url);
    const std::string path = svc::url_path(url);
    std::string header;
    for (const auto& cookie : cookies_) {
        if (is_expired(cookie, now)) continue;
        if (cookie.secure && scheme != "https") continue;
        if (!domain_matches(host, cookie.domain, cookie.host_only)) continue;
        if (!path_matches(path, cookie.path)) continue;
        if (!header.empty()) header += "; ";
        header += cookie.name;
        header += '=';
        header += cookie.value;
    }
    return header;
}

std::vector<CookieInput> CookieJar::export_cookies() const {
    std::vector<CookieInput> out;
    out.reserve(cookies_.size());
    for (const auto& cookie : cookies_) {
        CookieInput input;
        input.name = cookie.name;
        input.value = cookie.value;
        input.domain = cookie.domain;
        input.path = cookie.path;
        input.secure = cookie.secure;
        input.http_only = cookie.http_only;
        input.expires = cookie.expires;
        out.push_back(std::move(input));
    }
    return out;
}

std::size_t CookieJar::purge_expired(std::int64_t now) {
    const auto before = cookies_.size();
    cookies_.erase(std::remove_if(cookies_.begin(), cookies_.end(),
                                  [&](const StoredCookie& c) { return is_expired(c, now); }),
                   cookies_.end());
    return before - cookies_.size();
}

void CookieJar::clear() { cookies_.clear(); }

void CookieJar::clear_auth() {
    // Logout keeps only the Cloudflare clearance cookie (reference: logout()).
    cookies_.erase(std::remove_if(cookies_.begin(), cookies_.end(),
                                  [](const StoredCookie& c) { return c.name != "cf_clearance"; }),
                   cookies_.end());
}

std::string CookieJar::to_json() const {
    nlohmann::json array = nlohmann::json::array();
    for (const auto& cookie : cookies_) {
        std::string value = cookie.name + "=" + cookie.value;
        if (!cookie.host_only) value += "; Domain=" + cookie.domain;
        value += "; Path=" + cookie.path;
        if (cookie.secure) value += "; Secure";
        if (cookie.http_only) value += "; HttpOnly";
        if (cookie.expires > 0) value += "; Expires=" + http_date(cookie.expires);
        std::string url = "https://" + cookie.domain;
        url += cookie.path.empty() ? "/" : cookie.path;
        array.push_back(nlohmann::json{{"url", url}, {"value", value}});
    }
    return array.dump();
}

CookieJar CookieJar::from_json(const std::string& json, std::int64_t now) {
    CookieJar jar;
    try {
        const nlohmann::json parsed = nlohmann::json::parse(json);
        if (!parsed.is_array()) return jar;
        for (const auto& record : parsed) {
            if (!record.is_object()) continue;
            const auto url_it = record.find("url");
            const auto value_it = record.find("value");
            if (url_it == record.end() || value_it == record.end()) continue;
            if (!url_it->is_string() || !value_it->is_string()) continue;
            jar.apply_set_cookie(url_it->get<std::string>(), value_it->get<std::string>(), now);
        }
    } catch (...) {
        // Corrupt or unexpected cookie files must never crash; keep whatever was parsed so far.
    }
    return jar;
}

// ---------------------------------------------------------------------------------------------
// HttpClient
// ---------------------------------------------------------------------------------------------

struct HttpClient::Impl {
    std::string cookie_file;
    CookieJar jar;
    CURL* easy = nullptr;
    std::string user_agent = kDefaultUserAgent;
    CloudflareHandler cloudflare_handler;
    mutable std::mutex mutex;

    ~Impl() {
        if (easy) curl_easy_cleanup(easy);
    }

    void persist_locked() {
        if (cookie_file.empty()) return;
        std::string ignored;
        svc::write_file_atomic(cookie_file, jar.to_json(), &ignored);
    }
};

namespace {
std::once_flag g_curl_once;

void ensure_curl_global() {
    std::call_once(g_curl_once, []() { curl_global_init(CURL_GLOBAL_DEFAULT); });
}
}  // namespace

HttpClient::HttpClient(std::string cookieFile) : impl_(std::make_unique<Impl>()) {
    ensure_curl_global();
    impl_->easy = curl_easy_init();
    impl_->user_agent = user_agent_string();
    impl_->cookie_file = std::move(cookieFile);
    if (!impl_->cookie_file.empty()) {
        if (const auto data = svc::read_text_file(impl_->cookie_file)) {
            impl_->jar = CookieJar::from_json(*data, svc::now_seconds());
        }
    }
}

HttpClient::~HttpClient() = default;

void HttpClient::set_cookie_file(const std::string& cookieFile) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->cookie_file = cookieFile;
    impl_->jar = CookieJar();
    if (!cookieFile.empty()) {
        if (const auto data = svc::read_text_file(cookieFile)) {
            impl_->jar = CookieJar::from_json(*data, svc::now_seconds());
        }
    }
}

const std::string& HttpClient::cookie_file() const { return impl_->cookie_file; }

void HttpClient::import_cookies(const std::vector<CookieInput>& cookies, const std::string& siteHost) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const std::int64_t now = svc::now_seconds();
    for (const auto& cookie : cookies) impl_->jar.import_cookie_input(cookie, siteHost, now);
    impl_->persist_locked();
}

std::vector<CookieInput> HttpClient::export_cookies() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->jar.export_cookies();
}

void HttpClient::clear_auth_cookies() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->jar.clear_auth();
    impl_->persist_locked();
}

void HttpClient::clear_cookies() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->jar.clear();
    impl_->persist_locked();
}

void HttpClient::set_cloudflare_handler(CloudflareHandler handler) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->cloudflare_handler = std::move(handler);
}

std::optional<std::string> HttpResponse::header(std::string_view name) const {
    const std::string wanted = svc::lower_ascii(name);
    for (const auto& [key, value] : headers) {
        if (key == wanted) return value;
    }
    return std::nullopt;
}

HttpResponse HttpClient::send(const HttpRequest& request) {
    if (!impl_->easy) throw AppError::network("网络请求失败：HTTP 传输未初始化。");
    if (request.url.empty()) throw AppError::invalid("请求地址为空。");

    std::lock_guard<std::mutex> lock(impl_->mutex);

    const int max_redirects = std::max(0, request.max_redirects);

    // Form encoding: application/x-www-form-urlencoded (spaces as '+').
    std::string body;
    if (!request.form.empty()) {
        for (const auto& [key, value] : request.form) {
            if (!body.empty()) body += '&';
            body += svc::url_encode(key);
            body += '=';
            body += svc::url_encode(value);
        }
    } else {
        body = request.body;
    }

    std::string method = request.method.empty() ? "GET" : request.method;
    for (char& ch : method) {
        if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
    }

    // Default browser-like headers; caller headers override by name.
    std::vector<std::pair<std::string, std::string>> headers;
    auto caller_has = [&](std::string_view name) {
        for (const auto& [key, value] : request.headers) {
            (void)value;
            if (svc::lower_ascii(key) == name) return true;
        }
        return false;
    };
    if (!caller_has("accept")) {
        headers.emplace_back("Accept", "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8");
    }
    if (!caller_has("accept-language")) headers.emplace_back("Accept-Language", "zh-CN,zh;q=0.9,zh-TW;q=0.8");
    for (const auto& header : request.headers) headers.push_back(header);
    const bool has_body = method == "POST" || method == "DELETE" || method == "PUT" || method == "PATCH";
    if (!caller_has("content-type") && has_body) {
        if (!request.content_type.empty()) {
            headers.emplace_back("Content-Type", request.content_type);
        } else if (method == "POST" || (method == "DELETE" && (!request.form.empty() || !request.body.empty()))) {
            headers.emplace_back("Content-Type", "application/x-www-form-urlencoded");
        }
    }
    if (!caller_has("expect")) headers.emplace_back("Expect", "");
    if (!caller_has("accept-encoding")) {
        // Decompression is driven by CURLOPT_ACCEPT_ENCODING; no explicit header needed.
    }

    // At most one Cloudflare retry: the first attempt may be answered with a challenge, the
    // handler solves it and refreshes cookies/User-Agent, then the original request is replayed.
    const int max_attempts = impl_->cloudflare_handler ? 2 : 1;
    for (int attempt = 0; attempt < max_attempts; ++attempt) {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(1, request.timeout_ms));
        std::string url = request.url;
        std::string final_method = method;
        std::string final_body = body;

        for (int hop = 0; hop <= max_redirects + 1; ++hop) {
        if (final_method == "GET" || final_method == "HEAD") {
            final_body.clear();
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) throw AppError::network("请求超时，请检查网络连接后重试。");
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();

        curl_easy_reset(impl_->easy);
        CURL* easy = impl_->easy;

        std::string response_body;
        HeaderSink sink;
        const std::string cookie_header = impl_->jar.cookie_header(url, svc::now_seconds());

        curl_slist* slist = nullptr;
        for (const auto& [name, value] : headers) {
            const std::string line = value.empty() ? name + ":" : name + ": " + value;
            slist = curl_slist_append(slist, line.c_str());
        }

        curl_easy_setopt(easy, CURLOPT_URL, url.c_str());
        curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(easy, CURLOPT_USERAGENT, impl_->user_agent.c_str());
        curl_easy_setopt(easy, CURLOPT_ACCEPT_ENCODING, "");
        curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 0L);
        curl_easy_setopt(easy, CURLOPT_HTTPHEADER, slist);
        curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, write_callback);
        curl_easy_setopt(easy, CURLOPT_WRITEDATA, &response_body);
        curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, header_callback);
        curl_easy_setopt(easy, CURLOPT_HEADERDATA, &sink);
        curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT_MS,
                         static_cast<long>(std::max<long long>(1, std::min<long long>(request.connect_timeout_ms, remaining))));
        curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, static_cast<long>(std::max<long long>(1, remaining)));
        curl_easy_setopt(easy, CURLOPT_PROTOCOLS_STR, "http,https");
        curl_easy_setopt(easy, CURLOPT_TCP_KEEPALIVE, 1L);
        if (!cookie_header.empty()) curl_easy_setopt(easy, CURLOPT_COOKIE, cookie_header.c_str());

        const char* method_cstr = nullptr;
        if (final_method == "POST") {
            curl_easy_setopt(easy, CURLOPT_POST, 1L);
            curl_easy_setopt(easy, CURLOPT_POSTFIELDS, final_body.c_str());
            curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(final_body.size()));
        } else if (final_method == "DELETE") {
            curl_easy_setopt(easy, CURLOPT_CUSTOMREQUEST, "DELETE");
            if (!final_body.empty()) {
                curl_easy_setopt(easy, CURLOPT_POSTFIELDS, final_body.c_str());
                curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(final_body.size()));
            }
        } else if (final_method != "GET" && final_method != "HEAD") {
            method_cstr = final_method.c_str();
            curl_easy_setopt(easy, CURLOPT_CUSTOMREQUEST, method_cstr);
            if (!final_body.empty()) {
                curl_easy_setopt(easy, CURLOPT_POSTFIELDS, final_body.c_str());
                curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(final_body.size()));
            }
        }

        const CURLcode result = curl_easy_perform(easy);
        curl_slist_free_all(slist);
        if (result != CURLE_OK) throw map_curl_error(result);

        long status = 0;
        curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &status);

        // Apply Set-Cookie from this hop to the jar.
        bool cookies_changed = false;
        for (const auto& [name, value] : sink.headers) {
            if (name == "set-cookie") {
                impl_->jar.apply_set_cookie(url, value, svc::now_seconds());
                cookies_changed = true;
            }
        }
        if (cookies_changed) impl_->persist_locked();

        HttpResponse response;
        response.status = status;
        response.body = std::move(response_body);
        response.final_url = url;
        response.headers = std::move(sink.headers);
        if (const auto ct = response.header("content-type")) response.content_type = *ct;
        response.cf_challenge = detect_cf_challenge(response.status, response.headers, response.body);

        const bool is_redirect = request.follow_redirects &&
                                 (status == 301 || status == 302 || status == 303 || status == 307 || status == 308);
        if (!is_redirect) {
            if (response.cf_challenge && attempt + 1 < max_attempts && impl_->cloudflare_handler) {
                CloudflareSolution solution;
                bool solved = false;
                try {
                    solution = impl_->cloudflare_handler(response.final_url, method);
                    solved = !solution.cookies.empty();
                } catch (...) {
                    solved = false;
                }
                if (solved) {
                    const std::int64_t now = svc::now_seconds();
                    const std::string site_host = svc::url_host(response.final_url);
                    bool has_clearance = false;
                    for (const auto& cookie : solution.cookies) {
                        impl_->jar.import_cookie_input(cookie, site_host, now);
                        if (cookie.name == "cf_clearance" && !cookie.value.empty()) has_clearance = true;
                    }
                    impl_->persist_locked();
                    if (!solution.user_agent.empty()) {
                        impl_->user_agent = solution.user_agent;
                        set_process_user_agent(solution.user_agent);
                    }
                    if (has_clearance) break;  // leave the hop loop and replay the original request
                }
            }
            return response;
        }

        const auto location = response.header("location");
        if (!location || svc::trim_ascii(*location).empty()) return response;

        const std::string next_url = resolve_location(url, svc::trim_ascii(*location));
        if (status == 303 || ((status == 301 || status == 302) && final_method == "POST")) {
            final_method = "GET";
            final_body.clear();
        }
        // Remove per-hop body-only content-type when switching to GET is handled by has_body above:
        // the header list is static; harmless for GET requests.
            url = next_url;
        }
    }

    throw AppError::network("站点重定向异常，请稍后重试。");
}

}  // namespace hanime
