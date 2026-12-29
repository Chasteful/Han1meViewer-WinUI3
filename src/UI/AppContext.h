#pragma once
#include "hanime/MediaProxy.h"
#include "hanime/Service.h"
#include <functional>
#include <future>
#include <string>

namespace hanime::ui {

enum class Route { Home, Search, Video, User, Library, Notifications, Settings };

class NotificationCenter;

// Builds the Search route parameter for a structured filter jump (artist / genre / tag).
// The result starts with '?' and uses percent-encoded `genre`, `query` and `tag` fields.
std::string search_param_for(const std::string& query, const std::string& genre, const std::string& tag);

// Library route parameter that opens one playlist directly: "playlists?list=<code>&title=<name>".
std::string playlist_param_for(const std::string& list_code, const std::string& title = {});

// Implemented by MainWindow. Views are plain C++ classes that call host() to navigate and
// access shared services. Every blocking call must run off the UI thread.
class AppHost {
public:
    virtual ~AppHost() = default;
    virtual AppServices& services() = 0;
    virtual MediaProxy& media() = 0;

    // param: empty for Home/Settings; query string for Search; video code for Video;
    // for Library: "watch_later" | "favorites" | "playlists" | "online" | "history".
    virtual void navigate(Route route, const std::string& param = {}) = 0;
    virtual void open_video(const std::string& video_code) = 0;
    virtual void open_search(const std::string& query = {}) = 0;
    virtual void open_user(const std::string& user_id) { navigate(Route::User, user_id); }
    virtual void open_playlist(const std::string& list_code, const std::string& title = {}) {
        if (!list_code.empty()) navigate(Route::Library, playlist_param_for(list_code, title));
    }
    virtual void open_search_filtered(const std::string& query, const std::string& genre,
                                      const std::string& tag) {
        navigate(Route::Search, search_param_for(query, genre, tag));
    }

    // Dialogs implemented by lead in AuthDialogs.*
    virtual void open_login() = 0;         // cookie import or WebView2 options
    virtual void open_web_login() = 0;     // WebView2 site login, imports cookies
    virtual void open_verify() = 0;        // WebView2 Cloudflare verification
    virtual void logout() = 0;

    virtual void show_toast(const std::wstring& message) = 0;
    virtual void set_theme(const std::string& preference, bool persist = true) = 0;
    // Applies navigation pane preferences that are already persisted by AppServices.
    virtual void apply_navigation_settings(bool auto_hide, bool collapsed) {}
    // Shared unread-notification state; null for hosts without a notification bell.
    virtual NotificationCenter* notification_center() { return nullptr; }
    virtual bool is_dark() const = 0;
    virtual std::string theme_preference() const = 0;
    virtual winrt::Microsoft::UI::Dispatching::DispatcherQueue dispatcher() const = 0;

    // Homepage request started at process startup (on a worker thread) before the shell is
    // built. The first Home view consumes this future so parsing overlaps window construction
    // and the page does not issue a second, duplicate request. Invalid when no prefetch exists.
    virtual std::shared_future<HomePage> take_home_prefetch() { return {}; }

    // Video presentation modes. Hosts that do not support a mode keep the no-op defaults
    // so the player UI still builds (the controls simply stay in the normal page layout).
    virtual void set_video_theater(bool) {}
    virtual void set_window_fullscreen(bool) {}
    virtual bool set_compact_overlay(bool) { return false; }
    virtual bool is_compact_overlay() const { return false; }

    // Called after login/logout; MainWindow rebuilds current view (or lets views refresh).
    virtual void notify_session_changed() = 0;
};

AppHost& host();
void set_host(AppHost* h);

// Posts work back to the UI thread. Safe to call from worker threads.
void ui_post(std::function<void()> fn);
void ui_log(const std::string& message);

}  // namespace hanime::ui
