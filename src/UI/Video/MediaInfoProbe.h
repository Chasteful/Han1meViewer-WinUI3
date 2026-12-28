#pragma once

// Background technical-metadata probe for the playback statistics overlay.
// Uses the official MediaInfo.dll (dynamically loaded, no import library) and
// reads remote media through libcurl so the player's proxy/direct URLs work
// without downloading the whole video. The completion callback runs on a
// worker thread; callers marshal back to the UI thread themselves.

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace hanime::ui::video {

struct MediaInfoField {
    std::string label;
    std::string value;
};

struct MediaInfoSection {
    std::string title;
    std::vector<MediaInfoField> fields;
};

struct MediaInfoReport {
    bool ok = false;
    std::string error;
    std::vector<MediaInfoSection> sections;
};

class MediaInfoProbe {
public:
    using Callback = std::function<void(MediaInfoReport)>;

    // Starts parsing in the background. The returned handle can be dropped at
    // any time; cancel() asks the worker to stop its current HTTP request.
    static std::shared_ptr<MediaInfoProbe> start(std::string url, Callback on_done);

    void cancel();
    ~MediaInfoProbe();

    MediaInfoProbe(const MediaInfoProbe&) = delete;
    MediaInfoProbe& operator=(const MediaInfoProbe&) = delete;

private:
    MediaInfoProbe() = default;
    MediaInfoReport run_(const std::string& url);

    std::atomic_bool cancelled_{false};
};

} // namespace hanime::ui::video
