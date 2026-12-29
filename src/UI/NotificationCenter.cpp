#include "pch.h"
#include "NotificationCenter.h"
#include "hanime/Error.h"

#include <algorithm>
#include <thread>
#include <unordered_set>

namespace hanime::ui {

namespace {
constexpr int kMaxUnread = 100;        // displayed as 99+
constexpr uint32_t kMaxUnreadPages = 4;
constexpr uint32_t kMaxMarkAllPages = 100;
constexpr size_t kMarkAllConcurrency = 4;
}  // namespace

NotificationCenter::NotificationCenter(AppServices& services) : services_(services) {}

void NotificationCenter::set_on_unread_changed(std::function<void(int)> callback) {
    std::lock_guard lock(mu_);
    on_changed_ = std::move(callback);
}

int NotificationCenter::unread_count() const {
    std::lock_guard lock(mu_);
    return unread_count_;
}

std::string NotificationCenter::csrf_token() const {
    std::lock_guard lock(mu_);
    return csrf_token_;
}

void NotificationCenter::notify_changed(int count) {
    std::function<void(int)> callback;
    {
        std::lock_guard lock(mu_);
        callback = on_changed_;
    }
    if (callback) {
        try {
            callback(count);
        } catch (...) {
        }
    }
}

void NotificationCenter::commit_count(uint64_t generation, int count) {
    count = std::clamp(count, 0, kMaxUnread);
    {
        std::lock_guard lock(mu_);
        if (generation_.load() != generation) return;
        unread_count_ = count;
    }
    // Always push the committed count to the UI. The host starts with an empty badge and the
    // first refresh after login often yields 0 (same as the initial stored value); skipping
    // the callback in that case would leave the placeholder visible forever.
    notify_changed(count);
}

void NotificationCenter::reset() {
    {
        std::lock_guard lock(mu_);
        ++generation_;
        unread_count_ = 0;
    }
    notify_changed(0);
}

bool NotificationCenter::ensure_csrf_token(std::string& token) {
    {
        std::lock_guard lock(mu_);
        if (!csrf_token_.empty()) {
            token = csrf_token_;
            return true;
        }
    }
    try {
        const NotificationDropdown dropdown = services_.get_notification_dropdown();
        if (dropdown.csrf_token && !dropdown.csrf_token->empty()) {
            std::lock_guard lock(mu_);
            csrf_token_ = *dropdown.csrf_token;
            token = csrf_token_;
            return true;
        }
    } catch (...) {
    }
    return false;
}

void NotificationCenter::refresh_unread_count() {
    bool logged_in = false;
    try {
        logged_in = services_.session().logged_in;
    } catch (...) {
    }
    if (!logged_in) {
        reset();
        return;
    }

    uint64_t generation = 0;
    {
        std::lock_guard lock(mu_);
        generation = ++generation_;
    }

    try {
        const NotificationDropdown dropdown = services_.get_notification_dropdown();
        if (dropdown.csrf_token && !dropdown.csrf_token->empty()) {
            std::lock_guard lock(mu_);
            csrf_token_ = *dropdown.csrf_token;
        }
        const int reported = std::max(0, dropdown.reported_unread_count);
        int rendered = 0;
        for (const auto& item : dropdown.items) {
            if (item.is_unread) ++rendered;
        }
        if (reported > 0 && reported >= rendered) {
            commit_count(generation, std::min(reported, kMaxUnread));
            return;
        }

        int total = 0;
        bool failed = false;
        std::unordered_set<std::string> counted_ids;
        for (uint32_t page = 1; page <= kMaxUnreadPages; ++page) {
            if (generation_.load() != generation) return;
            NotificationPage payload;
            try {
                payload = services_.get_notifications(NotificationFilter::Unread, page);
            } catch (...) {
                failed = true;
                break;
            }
            for (const auto& item : payload.items) {
                if (item.is_unread && counted_ids.insert(item.id).second) ++total;
            }
            if (total >= kMaxUnread) {
                commit_count(generation, kMaxUnread);
                return;
            }
            if (!payload.has_more) {
                commit_count(generation, total);
                return;
            }
        }
        // Error or page guard: keep the lower bound we already counted, never overwrite with 0.
        const int fallback = std::max(reported, rendered);
        if (total > 0) {
            commit_count(generation, std::min(total, kMaxUnread));
        } else if (fallback > 0) {
            commit_count(generation, std::min(fallback, kMaxUnread));
        } else if (!failed) {
            commit_count(generation, 0);
        }
    } catch (...) {
        // Network failure: keep the previous count.
    }
}

bool NotificationCenter::mark_read(const std::string& notification_id, const std::string& kind) {
    int count = 0;
    bool changed = false;
    {
        std::lock_guard lock(mu_);
        ++generation_;
        if (unread_count_ >= 1 && unread_count_ <= 99) {
            --unread_count_;
            changed = true;
        }
        count = unread_count_;
    }
    if (changed) notify_changed(count);

    std::string token;
    if (!ensure_csrf_token(token)) {
        refresh_unread_count();
        return false;
    }
    const bool ok = services_.mark_notification_read(notification_id, kind, token);
    if (!ok) refresh_unread_count();
    return ok;
}

bool NotificationCenter::mark_all_read(const std::vector<HanimeNotification>& unread) {
    bool logged_in = false;
    try {
        logged_in = services_.session().logged_in;
    } catch (...) {
    }
    if (!logged_in) return false;
    if (unread.empty()) {
        refresh_unread_count();
        return true;
    }

    std::string token;
    if (!ensure_csrf_token(token)) {
        refresh_unread_count();
        return false;
    }

    int count = 0;
    {
        std::lock_guard lock(mu_);
        ++generation_;
        count = unread_count_;
        unread_count_ = 0;
    }
    if (count != 0) notify_changed(0);

    std::atomic<size_t> next{0};
    std::atomic<bool> all_ok{true};
    const size_t worker_count = std::min(kMarkAllConcurrency, unread.size());
    std::vector<std::thread> workers;
    workers.reserve(worker_count);
    for (size_t i = 0; i < worker_count; ++i) {
        workers.emplace_back([&]() {
            while (true) {
                const size_t index = next.fetch_add(1);
                if (index >= unread.size()) return;
                const auto& item = unread[index];
                if (!services_.mark_notification_read(item.id, item.kind, token)) {
                    all_ok.store(false);
                }
            }
        });
    }
    for (auto& worker : workers) worker.join();
    refresh_unread_count();
    return all_ok.load();
}

std::optional<std::vector<HanimeNotification>> NotificationCenter::load_all_unread() {
    std::vector<HanimeNotification> unique;
    std::unordered_set<std::string> seen;
    try {
        for (uint32_t page = 1; page <= kMaxMarkAllPages; ++page) {
            const NotificationPage payload = services_.get_notifications(NotificationFilter::Unread, page);
            for (const auto& item : payload.items) {
                if (item.is_unread && seen.insert(item.id).second) unique.push_back(item);
            }
            if (!payload.has_more) return unique;
        }
    } catch (...) {
        return std::nullopt;
    }
    return std::nullopt;
}

}  // namespace hanime::ui
