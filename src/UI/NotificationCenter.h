#pragma once
#include "hanime/Service.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace hanime::ui {

// Global unread-notification counter shared by the navigation bell and the notification page,
// mirroring Han1meViewer's NotificationCenter.kt:
//  * prefer the server's reported unread_count when it agrees with the rendered unread items;
//  * otherwise count the unread-filter pages (deduplicated, at most 4 pages, capped at 100).
// Blocking methods must be called from a worker thread.
class NotificationCenter {
public:
    explicit NotificationCenter(AppServices& services);

    // Callback is invoked on whatever thread produced the new count; hosts marshal to the UI.
    void set_on_unread_changed(std::function<void(int)> callback);
    int unread_count() const;
    std::string csrf_token() const;

    void refresh_unread_count();
    void reset();

    // Optimistically decrements 1..99, then POSTs; refreshes on failure.
    bool mark_read(const std::string& notification_id, const std::string& kind);
    // Marks each given notification read with at most 4 concurrent requests, then refreshes.
    bool mark_all_read(const std::vector<HanimeNotification>& unread);
    // Fetches every unread-filter page (max 100) and returns the unique unread items.
    std::optional<std::vector<HanimeNotification>> load_all_unread();

private:
    void commit_count(uint64_t generation, int count);
    void notify_changed(int count);
    bool ensure_csrf_token(std::string& token);

    AppServices& services_;
    mutable std::mutex mu_;
    int unread_count_ = 0;
    std::string csrf_token_;
    std::function<void(int)> on_changed_;
    std::atomic<uint64_t> generation_{0};
};

}  // namespace hanime::ui
