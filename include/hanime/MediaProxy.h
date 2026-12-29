#pragma once
// Loopback-only media/image proxy. Rewrites HLS playlists (including URI="..." attributes)
// so all variants, segments, keys, maps and renditions stay on the local origin.
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace hanime {

namespace media {
// Pure, testable HLS rewriting helpers. `resolve_and_proxy` maps an upstream absolute/relative
// URI (resolved against `base_url`) to a loopback URL.
std::string rewrite_playlist(
    const std::string& body, const std::string& base_url,
    const std::function<std::string(const std::string&)>& resolve_and_proxy);
std::string rewrite_attributes(
    const std::string& line, const std::string& base_url,
    const std::function<std::string(const std::string&)>& resolve_and_proxy);
std::string resolve_url(const std::string& base_url, const std::string& raw);
}  // namespace media

class MediaProxy {
public:
    MediaProxy();
    ~MediaProxy();
    MediaProxy(const MediaProxy&) = delete;
    MediaProxy& operator=(const MediaProxy&) = delete;

    // Optional provider for upstream Cookie headers (called from proxy worker threads).
    using CookieProvider = std::function<std::string(const std::string& upstream_url)>;
    void set_cookie_provider(CookieProvider provider);

    // Optional provider for the upstream Referer header. Callers should return the configured
    // site origin (e.g. "https://hanime1.asia/"); when absent or empty the default is used.
    using RefererProvider = std::function<std::string()>;
    void set_referer_provider(RefererProvider provider);

    // Starts a loopback server on an ephemeral port with a random path token. Idempotent.
    // Throws hanime::AppError on bind/listen failure.
    void start();
    void stop();
    bool running() const;

    // Origin used for local URLs, e.g. "http://127.0.0.1:51234". Empty before start().
    std::string local_origin() const;
    // Wraps an upstream http(s) URL; returns non-URLs (empty, data:) unchanged. Thread-safe,
    // may be called before start() (will start lazily or return raw URL if not running).
    std::string proxify(const std::string& upstream_url) const;
    // Returns the original upstream URL for a local proxy URL, else the input unchanged.
    std::string depoxify(const std::string& url) const;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

}  // namespace hanime
