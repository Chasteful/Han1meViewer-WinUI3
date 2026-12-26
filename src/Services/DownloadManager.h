#pragma once
// Background offline downloader. Owns a single worker thread that sequentially streams
// queued videos to `<data_dir>/downloads` and persists progress in `<data_dir>/downloads.json`.
// Thread-safe: every public method may be called from any thread; none performs network I/O
// on the calling thread.
#include "hanime/Models.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace hanime {

class DownloadManager {
public:
    using CookieProvider = std::function<std::string(const std::string& url)>;
    using RefererProvider = std::function<std::string()>;

    DownloadManager(std::string data_dir, CookieProvider cookie_provider,
                    RefererProvider referer_provider);
    ~DownloadManager();
    DownloadManager(const DownloadManager&) = delete;
    DownloadManager& operator=(const DownloadManager&) = delete;

    std::vector<DownloadRecord> snapshot() const;
    std::string enqueue(const DownloadRequest& request);
    void pause(const std::string& id);
    void resume(const std::string& id);
    void remove(const std::string& id);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace hanime
