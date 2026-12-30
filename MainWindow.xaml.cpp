#include "pch.h"
#include <commctrl.h>
#include <filesystem>
#include <future>
#include <unordered_map>
#include "MainWindow.xaml.h"
#if __has_include("MainWindow.g.cpp")
#include "MainWindow.g.cpp"
#endif

#include "AppContext.h"
#include "AuthDialogs.h"
#include "CloudflareBypass.h"
#include "NotificationCenter.h"
#include "Ui.h"
#include "Views.h"
#include "hanime/MediaProxy.h"
#include "hanime/Service.h"

#pragma comment(lib, "comctl32.lib")

namespace ui = hanime::ui;
using namespace hanime;

using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using namespace winrt::Microsoft::UI::Xaml::Media;
using namespace winrt::Microsoft::UI::Windowing;

namespace {

bool system_is_dark() {
    DWORD value = 1;
    DWORD size = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &value, &size) == ERROR_SUCCESS) {
        return value == 0;
    }
    return true;
}

std::string normalise_theme(const std::string& value) {
    if (value == "light" || value == "dark") return value;
    return "system";
}

DWORD registry_dword(HKEY root, const wchar_t* subkey, const wchar_t* name, DWORD fallback) {
    DWORD value = fallback;
    DWORD size = sizeof(value);
    if (RegGetValueW(root, subkey, name, RRF_RT_REG_DWORD, nullptr, &value, &size) == ERROR_SUCCESS) {
        return value;
    }
    return fallback;
}

// Mica is a Windows 11 material. On Windows 10 (still in the supported range) and when
// transparency effects are turned off, the shell falls back to the solid canvas colour.
bool mica_available() {
    wchar_t build_text[32]{};
    DWORD size = sizeof(build_text);
    DWORD type = 0;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion",
                     L"CurrentBuildNumber", RRF_RT_REG_SZ, &type, build_text, &size) != ERROR_SUCCESS) {
        return false;
    }
    if (_wtoi(build_text) < 22000) return false;
    const DWORD transparency = registry_dword(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"EnableTransparency", 1);
    return transparency != 0;
}

}  // namespace

namespace winrt::Han1meViewer::implementation {

class ShellHost final : public ui::AppHost, public std::enable_shared_from_this<ShellHost> {
public:
    explicit ShellHost(MainWindow* owner) : owner_(owner) {
        try {
            settings_ = services_.get_settings();
        } catch (...) {
        }
        theme_pref_ = normalise_theme(settings_.theme);
        is_dark_ = theme_pref_ == "dark" || (theme_pref_ == "system" && system_is_dark());
        nav_auto_hide_ = settings_.nav_auto_hide;
        nav_collapsed_ = settings_.nav_collapsed;
        dispatcher_ = winrt::Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
        media_.set_cookie_provider([this](const std::string& url) -> std::string {
            try {
                return services_.cookie_header_for_url(url);
            } catch (...) {
                return {};
            }
        });
        media_.set_referer_provider([this]() -> std::string {
            try {
                return services_.base_url() + "/";
            } catch (...) {
                return {};
            }
        });
        install_min_size_hook();
    }

    AppServices& services() override { return services_; }
    MediaProxy& media() override { return media_; }
    ui::NotificationCenter* notification_center() override { return &notification_center_; }
    winrt::Microsoft::UI::Dispatching::DispatcherQueue dispatcher() const override { return dispatcher_; }
    bool is_dark() const override { return is_dark_; }
    std::string theme_preference() const override { return theme_pref_; }
    bool alive() const { return alive_; }

    // Starts the first homepage fetch immediately, on a worker thread, so it overlaps the
    // shell/navigation UI construction on the main thread. The result is handed to the first
    // Home view through take_home_prefetch(); errors are stored in the future and rethrown there.
    void start_home_prefetch(std::weak_ptr<ShellHost> weak) {
        auto promise = std::make_shared<std::promise<HomePage>>();
        home_prefetch_ = promise->get_future().share();
        std::thread([weak, promise]() {
            auto host = weak.lock();
            if (!host) {
                promise->set_value(HomePage{});
                return;
            }
            try {
                promise->set_value(host->services().get_home());
            } catch (...) {
                promise->set_exception(std::current_exception());
            }
            ui::ui_post([weak]() {
                if (auto h = weak.lock(); h && h->alive()) h->on_background_session_refresh();
            });
        }).detach();
    }

    std::shared_future<HomePage> take_home_prefetch() override {
        std::shared_future<HomePage> future = home_prefetch_;
        home_prefetch_ = {};
        return future;
    }

    // Video presentation modes ---------------------------------------------------------
    // "大屏" keeps the normal window but hides the navigation pane and lets the player fill
    // the content area. "全屏" uses the fullscreen AppWindow presenter, and "小窗" uses the
    // CompactOverlay presenter. The host owns the actual window state; the player only asks
    // for a mode and draws the matching overlay chrome.
    void set_video_theater(bool on) override {
        theater_active_ = on;
        refresh_video_chrome_();
    }

    void set_window_fullscreen(bool on) override {
        if (on && !fullscreen_active_ && !compact_active_) save_window_placement_();
        fullscreen_active_ = on;
        refresh_video_presentation_();
    }

    bool set_compact_overlay(bool on) override {
        if (on && !compact_active_ && !fullscreen_active_) save_window_placement_();
        compact_active_ = on;
        refresh_video_presentation_();
        return true;
    }

    bool is_compact_overlay() const override { return compact_active_; }

    void start_media() {
        try {
            media_.start();
        } catch (...) {
        }
    }

    // Creates the resident hidden WebView2 host and wires it as the business HTTP client's
    // Cloudflare solver. WebView2 is created lazily on the first challenge; only the Win32 host
    // window exists up front.
    void start_cloudflare_bypass() {
        void* hwnd = nullptr;
        try {
            hwnd = reinterpret_cast<void*>(
                winrt::Microsoft::UI::GetWindowFromWindowId(owner_->AppWindow().Id()));
        } catch (...) {
        }
        std::weak_ptr<ShellHost> weak = weak_from_this();
        try {
            cloudflare_ = std::make_shared<ui::CloudflareBypass>(
                services_.data_dir(), hwnd, [weak](const std::wstring& message) {
                    if (auto host = weak.lock(); host && host->alive() && !host->closed_) {
                        host->show_toast(message);
                    }
                });
            services_.set_cloudflare_solver(
                [solver = cloudflare_](const std::string& url, const std::string& method) {
                    return solver ? solver->solve(url, method) : CloudflareSolution{};
                });
        } catch (...) {
            cloudflare_.reset();
        }
    }

    void apply_window_icon() {
        // icon.ico is generated from the site favicon by scripts\make_icons.py and copied next
        // to the executable after build.  The same file is embedded via app.rc for Explorer.
        try {
            wchar_t module[MAX_PATH]{};
            if (!GetModuleFileNameW(nullptr, module, MAX_PATH)) return;
            const std::filesystem::path exe_dir = std::filesystem::path(module).parent_path();
            const std::filesystem::path candidates[] = {
                exe_dir / L"assets" / L"icons" / L"icon.ico",
                exe_dir.parent_path() / L"assets" / L"icons" / L"icon.ico",
                exe_dir.parent_path().parent_path() / L"assets" / L"icons" / L"icon.ico",
                std::filesystem::path(L"assets") / L"icons" / L"icon.ico"};
            std::error_code ec;
            for (const auto& candidate : candidates) {
                if (std::filesystem::exists(candidate, ec)) {
                    owner_->AppWindow().SetIcon(candidate.wstring());
                    return;
                }
            }
        } catch (...) {
        }
    }

    void bootstrap() {
        apply_window_icon();
        enable_backdrop();
        build_shell();
        navigate_impl(ui::Route::Home, {});
        std::weak_ptr<ShellHost> weak = weak_from_this();
        notification_center_.set_on_unread_changed([weak](int count) {
            ui::ui_post([weak, count]() {
                if (auto host = weak.lock(); host && host->alive() && !host->closed_) {
                    host->update_notification_badge(count);
                }
            });
        });
        refresh_notifications_async();
        wchar_t test_video[64]{};
        if (GetEnvironmentVariableW(L"HANIME_TEST_VIDEO", test_video, 64) > 0) {
            navigate_impl(ui::Route::Video, winrt::to_string(test_video));
        }
    }

    void navigate(ui::Route route, const std::string& param) override { navigate_impl(route, param); }
    void open_video(const std::string& code) override { navigate_impl(ui::Route::Video, code); }
    void open_search(const std::string& query) override { navigate_impl(ui::Route::Search, query); }

    void open_login() override {
        try {
            auto root = owner_->Content().XamlRoot();
            ui::auth::show_login_dialog(root, [this](bool changed) {
                if (changed) after_auth_change();
            });
        } catch (...) {
        }
    }
    void open_web_login() override {
        ui::auth::show_web_login([this](bool changed) {
            if (changed) after_auth_change();
        });
    }
    void open_verify() override {
        ui::auth::show_verify([this](bool changed) {
            if (changed) after_auth_change();
        });
    }
    void logout() override {
        try {
            auto root = owner_->Content().XamlRoot();
            ui::auth::logout_with_web_cleanup(root, [this](bool) { after_auth_change(); });
        } catch (...) {
        }
    }

    void notify_session_changed() override {
        ui::ui_post([this]() { after_auth_change(); });
    }

    void on_window_activated() {
        if (closed_ || !alive_) return;
        refresh_notifications_async();
    }

    void refresh_notifications_async() {
        std::weak_ptr<ShellHost> weak = weak_from_this();
        std::thread([weak]() {
            if (auto host = weak.lock(); host && host->alive()) {
                host->notification_center_.refresh_unread_count();
            }
        }).detach();
    }

    void update_notification_badge(int count) {
        if (!notification_badge_) return;
        try {
            if (count > 0) {
                notification_badge_.Value(std::min(count, 100));
                notification_badge_.Visibility(Visibility::Visible);
            } else {
                notification_badge_.Value(-1);
                notification_badge_.Visibility(Visibility::Collapsed);
            }
        } catch (...) {
        }
    }

    void show_toast(const std::wstring& message) override {
        if (!toast_ || !toast_text_) return;
        const uint64_t seq = ++toast_seq_;
        toast_text_.Text(winrt::hstring(message));
        toast_.Visibility(Visibility::Visible);
        auto timer = dispatcher_.CreateTimer();
        timer.Interval(std::chrono::milliseconds(3200));
        timer.IsRepeating(false);
        timer.Tick([this, seq, timer](auto&&, auto&&) mutable {
            try {
                if (seq == toast_seq_ && toast_) toast_.Visibility(Visibility::Collapsed);
                timer.Stop();
            } catch (...) {
            }
        });
        timer.Start();
    }

    void set_theme(const std::string& preference, bool persist) override {
        const std::string pref = normalise_theme(preference);
        theme_pref_ = pref;
        is_dark_ = pref == "dark" || (pref == "system" && system_is_dark());
        if (persist) {
            try {
                Settings s = services_.get_settings();
                s.theme = pref;
                settings_ = services_.save_settings(s);
            } catch (...) {
            }
        }
        apply_theme();
    }

    void apply_navigation_settings(bool auto_hide, bool collapsed) override {
        nav_auto_hide_ = auto_hide;
        nav_collapsed_ = collapsed;
        apply_nav_presentation_();
    }

    void on_background_session_refresh() {
        if (alive_) rebuild_session_avatar();
    }

    void shutdown() {
        alive_ = false;
        closed_ = true;
        remove_min_size_hook();
        if (cloudflare_) {
            try {
                cloudflare_->shutdown();
            } catch (...) {
            }
        }
        try {
            media_.stop();
        } catch (...) {
        }
        try {
            if (current_) current_->OnNavigatedFrom();
        } catch (...) {
        }
        if (theater_active_ || fullscreen_active_ || compact_active_) {
            compact_active_ = false;
            fullscreen_active_ = false;
            theater_active_ = false;
            try {
                refresh_video_presentation_();
                refresh_video_chrome_();
            } catch (...) {
            }
        }
    }

private:
    // Minimum window size, in device-independent pixels. WM_GETMINMAXINFO works on the physical
    // window (frame included) and fires on every interactive resize, so the limit survives
    // presenter switches and follows per-monitor DPI automatically.
    static constexpr UINT_PTR kMinSizeSubclassId = 0x4D494E31u;
    static constexpr int kMinWindowWidthDip = 800;
    static constexpr int kMinWindowHeightDip = 600;

    static LRESULT CALLBACK min_size_subclass_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                                   UINT_PTR id, DWORD_PTR ref_data) {
        const LRESULT result = DefSubclassProc(hwnd, msg, wParam, lParam);
        auto* self = reinterpret_cast<ShellHost*>(ref_data);
        if (msg == WM_GETMINMAXINFO) {
            // Fullscreen and the "小窗" CompactOverlay presenter have their own sizing rules.
            if (self && self->presenter_mode_ == 0) {
                auto* info = reinterpret_cast<MINMAXINFO*>(lParam);
                const UINT dpi = GetDpiForWindow(hwnd);
                const int scale = dpi ? static_cast<int>(dpi) : 96;
                info->ptMinTrackSize.x = MulDiv(kMinWindowWidthDip, scale, 96);
                info->ptMinTrackSize.y = MulDiv(kMinWindowHeightDip, scale, 96);
            }
        } else if (msg == WM_NCDESTROY) {
            if (self) self->min_size_hwnd_ = nullptr;
            RemoveWindowSubclass(hwnd, &ShellHost::min_size_subclass_proc, id);
        }
        return result;
    }

    void install_min_size_hook() {
        try {
            const HWND hwnd = winrt::Microsoft::UI::GetWindowFromWindowId(owner_->AppWindow().Id());
            if (!hwnd) return;
            if (SetWindowSubclass(hwnd, &ShellHost::min_size_subclass_proc, kMinSizeSubclassId,
                                  reinterpret_cast<DWORD_PTR>(this))) {
                min_size_hwnd_ = hwnd;
            }
        } catch (...) {
        }
    }

    void remove_min_size_hook() {
        if (!min_size_hwnd_) return;
        const HWND hwnd = min_size_hwnd_;
        min_size_hwnd_ = nullptr;
        RemoveWindowSubclass(hwnd, &ShellHost::min_size_subclass_proc, kMinSizeSubclassId);
    }

    struct NavEntry {
        NavigationViewItem item{nullptr};
        ui::Route route = ui::Route::Home;
        std::string param;
    };

    static bool item_matches(const NavEntry& entry, ui::Route route, const std::string& param) {
        if (entry.route == ui::Route::Search) return route == ui::Route::Search;
        if (entry.route == ui::Route::Notifications) return route == ui::Route::Notifications;
        if (entry.route == ui::Route::Settings) return route == ui::Route::Settings;
        if (entry.route == ui::Route::Library && entry.param == "playlists") {
            return route == ui::Route::Library &&
                   (param == "playlists" || param.rfind("playlists?", 0) == 0);
        }
        return entry.route == route && entry.param == param;
    }

    void enable_backdrop() {
        mica_active_ = false;
        if (!mica_available()) return;
        try {
            MicaBackdrop backdrop;
            owner_->SystemBackdrop(backdrop);
            mica_active_ = true;
        } catch (...) {
            mica_active_ = false;
        }
    }

    void apply_caption_theme() {
        try {
            auto tb = owner_->AppWindow().TitleBar();
            if (!tb) return;
            const auto pal = ui::palette();
            const uint32_t rgb = is_dark_ ? 0xFFFFFF : 0x000000;
            tb.ButtonBackgroundColor(ui::color(0x000000, 0.0));
            tb.ButtonInactiveBackgroundColor(ui::color(0x000000, 0.0));
            tb.ButtonForegroundColor(pal.text.value);
            tb.ButtonInactiveForegroundColor(pal.text_muted.value);
            tb.ButtonHoverBackgroundColor(ui::color(rgb, is_dark_ ? 0.08 : 0.05));
            tb.ButtonHoverForegroundColor(pal.text.value);
            tb.ButtonPressedBackgroundColor(ui::color(rgb, is_dark_ ? 0.12 : 0.08));
            tb.ButtonPressedForegroundColor(pal.text.value);
        } catch (...) {
        }
    }

    void refresh_video_chrome_() {
        const bool hide_titlebar = fullscreen_active_ || compact_active_;
        try {
            if (titlebar_) {
                titlebar_.Visibility(hide_titlebar ? Visibility::Collapsed : Visibility::Visible);
            }
            if (shell_ && shell_.RowDefinitions().Size() >= 2) {
                shell_.RowDefinitions().GetAt(0).Height(
                    GridLength{hide_titlebar ? 0.0 : 48.0, GridUnitType::Pixel});
            }
        } catch (...) {
        }
        // While immersive video modes are active the pane is hidden as a left-minimal overlay.
        // Leaving them restores the configured docked / auto-hide presentation.
        apply_nav_presentation_();
    }

    bool nav_overlay_active_() const {
        return nav_auto_hide_ || theater_active_ || fullscreen_active_ || compact_active_;
    }

    // Auto-hide (the default) uses a light-dismiss LeftMinimal overlay that is closed until the
    // title bar button opens it. Turning auto-hide off docks the pane in Left mode: the same
    // button then switches between the expanded pane and the icon-only compact rail.
    void apply_nav_presentation_() {
        if (!nav_) return;
        try {
            if (nav_overlay_active_()) {
                nav_.PaneDisplayMode(NavigationViewPaneDisplayMode::LeftMinimal);
                nav_.IsPaneOpen(false);
            } else {
                nav_.PaneDisplayMode(NavigationViewPaneDisplayMode::Left);
                nav_.IsPaneOpen(!nav_collapsed_);
            }
        } catch (...) {
        }
    }

    void toggle_nav_pane_() {
        if (!nav_) return;
        try {
            if (nav_overlay_active_()) {
                nav_.IsPaneOpen(!nav_.IsPaneOpen());
                return;
            }
            const bool open = !nav_.IsPaneOpen();
            nav_.IsPaneOpen(open);
            const bool collapsed = !open;
            if (nav_collapsed_ == collapsed) return;
            nav_collapsed_ = collapsed;
            try {
                Settings s = services_.get_settings();
                s.nav_collapsed = collapsed;
                settings_ = services_.save_settings(s);
            } catch (...) {
            }
        } catch (...) {
        }
    }

    void save_window_placement_() {
        if (window_placement_saved_) return;
        try {
            const HWND hwnd = winrt::Microsoft::UI::GetWindowFromWindowId(owner_->AppWindow().Id());
            if (!hwnd) return;
            window_saved_maximized_ = IsZoomed(hwnd) != FALSE;
            if (!window_saved_maximized_) {
                RECT r{};
                if (GetWindowRect(hwnd, &r)) window_saved_rect_ = r;
            }
            window_placement_saved_ = true;
        } catch (...) {
        }
    }

    void restore_window_placement_() {
        if (!window_placement_saved_) return;
        window_placement_saved_ = false;
        try {
            const HWND hwnd = winrt::Microsoft::UI::GetWindowFromWindowId(owner_->AppWindow().Id());
            if (!hwnd) return;
            if (window_saved_maximized_) {
                ShowWindow(hwnd, SW_MAXIMIZE);
            } else if (window_saved_rect_.right > window_saved_rect_.left &&
                       window_saved_rect_.bottom > window_saved_rect_.top) {
                SetWindowPos(hwnd, nullptr, window_saved_rect_.left, window_saved_rect_.top,
                             window_saved_rect_.right - window_saved_rect_.left,
                             window_saved_rect_.bottom - window_saved_rect_.top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
        } catch (...) {
        }
    }

    void refresh_video_presentation_() {
        try {
            const int want = compact_active_ ? 2 : (fullscreen_active_ ? 1 : 0);
            if (want == 2) {
                if (presenter_mode_ != 2) {
                    try {
                        owner_->AppWindow().SetPresenter(AppWindowPresenterKind::CompactOverlay);
                        presenter_mode_ = 2;
                    } catch (...) {
                    }
                }
                try {
                    owner_->AppWindow().Resize({480, 270});
                } catch (...) {
                }
            } else if (want == 1) {
                if (presenter_mode_ != 1) {
                    try {
                        owner_->AppWindow().SetPresenter(AppWindowPresenterKind::FullScreen);
                        presenter_mode_ = 1;
                    } catch (...) {
                    }
                }
            } else {
                if (presenter_mode_ != 0) {
                    try {
                        owner_->AppWindow().SetPresenter(AppWindowPresenterKind::Overlapped);
                        presenter_mode_ = 0;
                    } catch (...) {
                    }
                }
                restore_window_placement_();
            }
        } catch (...) {
        }
        refresh_video_chrome_();
    }

    void navigate_impl(ui::Route route, const std::string& raw_param, bool record = true) {
        if (closed_) return;
        ui::ui_log("navigate_impl route=" + std::to_string(static_cast<int>(route)) + " param=" + raw_param);
        std::string param = raw_param;
        if (route == ui::Route::Library && param.empty()) param = "watch_later";
        if (record && has_current_ && (route != current_route_ || param != current_param_)) {
            back_stack_.emplace_back(current_route_, current_param_);
            forward_stack_.clear();
        }
        if (current_) {
            try {
                current_->OnNavigatedFrom();
            } catch (...) {
            }
        }
        std::shared_ptr<ui::View> next;
        try {
            switch (route) {
                case ui::Route::Home: next = ui::make_home_view(); break;
                case ui::Route::Search: next = ui::make_search_view(param); break;
                case ui::Route::Video: next = ui::make_video_view(param); break;
                case ui::Route::User: next = ui::make_user_view(param); break;
                case ui::Route::Library: next = ui::make_library_view(param); break;
                case ui::Route::Notifications: next = ui::make_notifications_view(); break;
                case ui::Route::Settings: next = ui::make_settings_view(); break;
            }
        } catch (const winrt::hresult_error& e) {
            ui::ui_log("make_view hresult " + std::to_string(static_cast<unsigned long>(e.code().value)) + " " + winrt::to_string(e.message()));
        } catch (const std::exception& e) {
            ui::ui_log(std::string("make_view std::exception ") + e.what());
        } catch (...) {
            ui::ui_log("make_view unknown exception");
        }
        current_route_ = route;
        current_param_ = param;
        has_current_ = true;
        current_ = next;
        if (content_host_) {
            try {
                content_host_.Children().Clear();
            } catch (...) {
            }
        }
        if (current_ && content_host_) {
            try {
                views_.push_back(current_);
                content_host_.Children().Append(current_->Root());
                ui::ui_log("root appended");
                current_->OnNavigatedTo();
                ui::ui_log("OnNavigatedTo returned");
            } catch (const winrt::hresult_error& e) {
                ui::ui_log("append/nav hresult " + std::to_string(static_cast<unsigned long>(e.code().value)) + " " + winrt::to_string(e.message()));
            } catch (const std::exception& e) {
                ui::ui_log(std::string("append/nav std::exception ") + e.what());
            } catch (...) {
                ui::ui_log("append/nav unknown exception");
            }
        }
        update_nav_selection();
    }

    void reload_current() {
        const ui::Route route = current_route_;
        const std::string param = current_param_;
        navigate_impl(route, param, false);
    }

    void go_back() {
        if (closed_ || back_stack_.empty()) return;
        auto entry = back_stack_.back();
        back_stack_.pop_back();
        forward_stack_.emplace_back(current_route_, current_param_);
        navigate_impl(entry.first, entry.second, false);
    }

    void go_forward() {
        if (closed_ || forward_stack_.empty()) return;
        auto entry = forward_stack_.back();
        forward_stack_.pop_back();
        back_stack_.emplace_back(current_route_, current_param_);
        navigate_impl(entry.first, entry.second, false);
    }

    void after_auth_change() {
        if (closed_) return;
        rebuild_session_avatar();
        reload_current();
        refresh_notifications_async();
    }

    void apply_theme() {
        if (closed_) return;
        // Recolour the existing tree in place. The shell and the current view stay mounted, so a
        // theme switch never navigates and no page state or in-flight request is lost.
        try {
            ui::refresh_theme_brushes();
        } catch (...) {
        }
        if (shell_) {
            shell_.RequestedTheme(is_dark_ ? ElementTheme::Dark : ElementTheme::Light);
        }
        apply_caption_theme();
        update_theme_toggle();
        // The account flyout lives in its own popup, so refresh its content for the new theme.
        hide_account_card();
        rebuild_session_avatar();
    }

    void update_theme_toggle() {
        if (!theme_btn_) return;
        try {
            if (auto glyph_icon = theme_btn_.Content().try_as<FontIcon>()) {
                glyph_icon.Glyph(is_dark_ ? L"\uE706" : L"\uE708");
            }
            const std::wstring tip = is_dark_ ? L"切换到浅色主题" : L"切换到深色主题";
            ToolTipService::SetToolTip(theme_btn_, winrt::box_value(ui::hs(ui::utf8(tip))));
            winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(
                theme_btn_, ui::hs(ui::utf8(tip)));
        } catch (...) {
        }
    }

    void build_shell() {
        auto shell = owner_->Content().as<Grid>();
        shell_ = shell;
        shell.Children().Clear();
        shell.RequestedTheme(is_dark_ ? ElementTheme::Dark : ElementTheme::Light);
        auto const pal = ui::palette();
        shell.Background(mica_active_ ? ui::brush(0x000000, 0.0) : ui::brush(pal.bg));
        shell.RowDefinitions().Clear();
        RowDefinition title_row;
        title_row.Height(GridLength{48, GridUnitType::Pixel});
        RowDefinition body_row;
        body_row.Height(GridLength{1, GridUnitType::Star});
        shell.RowDefinitions().Append(title_row);
        shell.RowDefinitions().Append(body_row);

        // The system-drawn caption buttons sit in the top-right corner. Reserve exactly the
        // width Windows tells us so our own actions never slide underneath them.
        double caption_inset = 138.0;
        double dpi_scale = 1.0;
        try {
            // XamlRoot is not available yet this early in the window bootstrap, so read the
            // DPI straight from the HWND instead.
            const HWND hwnd = winrt::Microsoft::UI::GetWindowFromWindowId(owner_->AppWindow().Id());
            if (hwnd) {
                const UINT dpi = GetDpiForWindow(hwnd);
                if (dpi > 0) dpi_scale = static_cast<double>(dpi) / 96.0;
            }
        } catch (...) {
        }
        if (dpi_scale < 0.1) dpi_scale = 1.0;
        try {
            owner_->ExtendsContentIntoTitleBar(true);
            if (auto tb = owner_->AppWindow().TitleBar()) {
                try {
                    tb.PreferredHeightOption(winrt::Microsoft::UI::Windowing::TitleBarHeightOption::Tall);
                } catch (...) {
                }
                // Read RightInset after setting the height option: the tall caption buttons are
                // wider (48 DIP each) than the default ones, and the inset must reflect that.
                const double inset = tb.RightInset();
                // AppWindowTitleBar reports its insets in physical pixels, while this Grid is
                // laid out in DIPs.
                if (inset > 8.0) caption_inset = inset / dpi_scale;
                ui::ui_log("caption inset raw=" + std::to_string(static_cast<int>(inset)) +
                           " dip=" + std::to_string(static_cast<int>(caption_inset)) +
                           " scale=" + std::to_string(dpi_scale));
            }
        } catch (...) {
        }
        apply_caption_theme();

        // Title bar row ---------------------------------------------------------------------
        // Columns: [nav] [back] [forward] [drag *] [avatar] [theme] [system caption buttons].
        // The page title and the quick-search button were removed from the title bar; the
        // navigation pane already exposes both.  The avatar and theme switch sit flush against
        // the caption buttons and share their square hover treatment.
        Grid titlebar;
        titlebar_ = titlebar;
        titlebar.Height(48);
        for (int i = 0; i < 7; ++i) titlebar.ColumnDefinitions().Append(ColumnDefinition{});
        for (int i : {0, 1, 2, 4, 5}) {
            titlebar.ColumnDefinitions().GetAt(i).Width(GridLength{0, GridUnitType::Auto});
        }
        titlebar.ColumnDefinitions().GetAt(3).Width(GridLength{1, GridUnitType::Star});
        titlebar.ColumnDefinitions().GetAt(6).Width(GridLength{caption_inset, GridUnitType::Pixel});

        // The drag region spans the interactive-free part of the row (all buttons are appended
        // afterwards, so they stay on top in hit-testing).
        Border drag_region;
        drag_region_ = drag_region = Border{};
        drag_region_.Background(ui::brush(0x000000, 0.0));
        drag_region_.HorizontalAlignment(HorizontalAlignment::Stretch);
        drag_region_.VerticalAlignment(VerticalAlignment::Stretch);
        Grid::SetColumn(drag_region_, 0);
        Grid::SetColumnSpan(drag_region_, 4);
        titlebar.Children().Append(drag_region_);

        Button nav_toggle = ui::icon_button(L"\uE700", L"展开 / 折叠导航");
        nav_toggle.Width(40);
        nav_toggle.Height(36);
        nav_toggle.Margin(Thickness{8, 0, 2, 0});
        nav_toggle.VerticalAlignment(VerticalAlignment::Center);
        ui::on_click(nav_toggle, [this]() { toggle_nav_pane_(); });
        titlebar.Children().Append(nav_toggle);

        back_btn_ = ui::icon_button(L"\uE72B", L"返回");
        back_btn_.Height(36);
        back_btn_.Margin(Thickness{0, 0, 2, 0});
        back_btn_.VerticalAlignment(VerticalAlignment::Center);
        ui::on_click(back_btn_, [this]() { go_back(); });
        Grid::SetColumn(back_btn_, 1);
        titlebar.Children().Append(back_btn_);

        forward_btn_ = ui::icon_button(L"\uE72A", L"前进");
        forward_btn_.Height(36);
        forward_btn_.Margin(Thickness{0, 0, 2, 0});
        forward_btn_.VerticalAlignment(VerticalAlignment::Center);
        ui::on_click(forward_btn_, [this]() { go_forward(); });
        Grid::SetColumn(forward_btn_, 2);
        titlebar.Children().Append(forward_btn_);

        // Buttons in the caption corner mirror the system caption buttons: 48x48, square
        // (not rounded) hover/pressed fills with the same alpha as the caption theme.
        auto make_caption_style_button = [&](std::wstring glyph, std::wstring tooltip) {
            Button b;
            b.Width(48);
            b.Height(48);
            b.MinWidth(0);
            b.MinHeight(0);
            b.Padding(Thickness{0, 0, 0, 0});
            b.HorizontalContentAlignment(HorizontalAlignment::Center);
            b.VerticalContentAlignment(VerticalAlignment::Center);
            b.Background(ui::brush(0x000000, 0.0));
            b.BorderThickness(Thickness{0, 0, 0, 0});
            b.CornerRadius(CornerRadius{0, 0, 0, 0});
            b.Content(ui::icon(glyph, 16.0, false));
            auto res = b.Resources();
            res.Insert(winrt::box_value(L"ButtonBackgroundPointerOver"),
                       ui::brush(pal.button_hover));
            res.Insert(winrt::box_value(L"ButtonBackgroundPressed"),
                       ui::brush(pal.button_pressed));
            res.Insert(winrt::box_value(L"ButtonBackgroundDisabled"), ui::brush(0x000000, 0.0));
            res.Insert(winrt::box_value(L"ButtonForegroundPointerOver"), ui::brush(pal.text));
            res.Insert(winrt::box_value(L"ButtonForegroundPressed"), ui::brush(pal.text));
            if (!tooltip.empty()) {
                ToolTipService::SetToolTip(b, winrt::box_value(ui::hs(ui::utf8(tooltip))));
                winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(
                    b, ui::hs(ui::utf8(tooltip)));
            }
            return b;
        };

        // Avatar sits directly to the left of the theme switch, flush with the caption buttons.
        account_avatar_ = make_caption_style_button(L"\uE77B", L"");
        Grid::SetColumn(account_avatar_, 4);
        titlebar.Children().Append(account_avatar_);

        account_flyout_ = Flyout{};
        account_flyout_.Placement(
            winrt::Microsoft::UI::Xaml::Controls::Primitives::FlyoutPlacementMode::BottomEdgeAlignedRight);
        ui::on_click(account_avatar_, [this]() { show_account_card(); });

        // Theme switch lives directly to the left of the system caption buttons.
        theme_btn_ = make_caption_style_button(is_dark_ ? L"\uE706" : L"\uE708",
                                               is_dark_ ? L"切换到浅色主题" : L"切换到深色主题");
        ui::on_click(theme_btn_, [this]() { set_theme(is_dark_ ? "light" : "dark", true); });
        Grid::SetColumn(theme_btn_, 5);
        titlebar.Children().Append(theme_btn_);
        Grid::SetRow(titlebar, 0);
        shell.Children().Append(titlebar);

        // NavigationView shell --------------------------------------------------------------
        NavigationView nav;
        nav_ = nav;
        nav.IsPaneToggleButtonVisible(false);
        nav.IsSettingsVisible(false);
        nav.IsBackButtonVisible(NavigationViewBackButtonVisible::Collapsed);
        // Auto-hide presents the pane as a light-dismiss overlay (LeftMinimal) that never
        // re-measures the page. With auto-hide off it is docked in Left mode, where closing
        // collapses it to the icon-only compact rail instead of hiding it completely.
        if (nav_overlay_active_()) {
            nav.PaneDisplayMode(NavigationViewPaneDisplayMode::LeftMinimal);
        } else {
            nav.PaneDisplayMode(NavigationViewPaneDisplayMode::Left);
        }
        nav.OpenPaneLength(240.0);
        nav.CompactPaneLength(48.0);
        nav.IsPaneOpen(nav_overlay_active_() ? false : !nav_collapsed_);
        nav.AlwaysShowHeader(false);
        nav.IsTitleBarAutoPaddingEnabled(false);
        nav.Background(mica_active_ ? ui::brush(0x000000, 0.0) : ui::brush(pal.bg));
        nav.HorizontalAlignment(HorizontalAlignment::Stretch);
        nav.VerticalAlignment(VerticalAlignment::Stretch);
        Grid::SetRow(nav, 1);
        shell.Children().Append(nav);

        nav_items_.clear();
        auto add_header = [&](const std::string& label) {
            NavigationViewItemHeader header;
            header.Content(winrt::box_value(ui::hs(label)));
            nav.MenuItems().Append(header);
        };
        auto add_nav = [&](const std::string& label, const wchar_t* glyph, ui::Route route,
                           const std::string& param) {
            NavigationViewItem item;
            item.Content(winrt::box_value(ui::hs(label)));
            FontIcon glyph_icon;
            glyph_icon.Glyph(glyph);
            glyph_icon.FontSize(16);
            item.Icon(glyph_icon);
            item.Tag(winrt::box_value(static_cast<int>(nav_items_.size())));
            nav_items_.push_back(NavEntry{item, route, param});
            nav.MenuItems().Append(item);
            return item;
        };
        add_nav("首页", L"\uE80F", ui::Route::Home, {});
        add_nav("搜索", L"\uE721", ui::Route::Search, {});
        add_nav("下载", L"\uE896", ui::Route::Library, "downloads");
        add_nav("稍后观看", L"\uE728", ui::Route::Library, "watch_later");
        add_nav("我的收藏", L"\uE734", ui::Route::Library, "favorites");
        add_nav("播放列表", L"\uE8FD", ui::Route::Library, "playlists");
        add_nav("在线观看记录", L"\uE81C", ui::Route::Library, "online");
        add_nav("本地观看记录", L"\uE823", ui::Route::Library, "history");

        {
            NavigationViewItem notify_item;
            notify_item.Content(winrt::box_value(ui::hs("通知")));
            FontIcon notify_icon;
            notify_icon.Glyph(L"\uEA8F");
            notify_icon.FontSize(16);
            notify_item.Icon(notify_icon);
            notify_item.Tag(winrt::box_value(static_cast<int>(nav_items_.size())));
            InfoBadge badge;
            badge.Value(-1);
            badge.Visibility(Visibility::Collapsed);
            notify_item.InfoBadge(badge);
            notification_badge_ = badge;
            nav_items_.push_back(NavEntry{notify_item, ui::Route::Notifications, {}});
            nav.FooterMenuItems().Append(notify_item);
        }

        {
            NavigationViewItem settings_item;
            settings_item.Content(winrt::box_value(ui::hs("设置")));
            FontIcon settings_icon;
            settings_icon.Glyph(L"\uE713");
            settings_icon.FontSize(16);
            settings_item.Icon(settings_icon);
            settings_item.Tag(winrt::box_value(static_cast<int>(nav_items_.size())));
            nav_items_.push_back(NavEntry{settings_item, ui::Route::Settings, {}});
            nav.FooterMenuItems().Append(settings_item);
        }

        nav.ItemInvoked([this](NavigationView const&, NavigationViewItemInvokedEventArgs const& args) {
            try {
                auto container = args.InvokedItemContainer();
                if (!container) return;
                auto item = container.try_as<NavigationViewItem>();
                if (!item || !item.Tag()) return;
                const int index = winrt::unbox_value<int>(item.Tag());
                if (index < 0 || index >= static_cast<int>(nav_items_.size())) return;
                const NavEntry entry = nav_items_[static_cast<size_t>(index)];
                navigate_impl(entry.route, entry.param);
                if (nav_overlay_active_()) nav_.IsPaneOpen(false);
            } catch (...) {
            }
        });

        content_host_ = Grid{};
        content_host_.HorizontalAlignment(HorizontalAlignment::Stretch);
        content_host_.VerticalAlignment(VerticalAlignment::Stretch);
        nav.Content(content_host_);

        // Toast overlay ---------------------------------------------------------------------
        toast_text_ = ui::text("", 13, false, false);
        toast_text_.Foreground(ui::brush(pal.bg));
        toast_ = Border{};
        toast_.Background(ui::brush(pal.text));
        toast_.CornerRadius(CornerRadius{22, 22, 22, 22});
        toast_.Padding(Thickness{18, 10, 18, 10});
        toast_.HorizontalAlignment(HorizontalAlignment::Center);
        toast_.VerticalAlignment(VerticalAlignment::Bottom);
        toast_.Margin(Thickness{0, 0, 0, 28});
        toast_.Child(toast_text_);
        toast_.Visibility(Visibility::Collapsed);
        Grid::SetRowSpan(toast_, 2);
        shell.Children().Append(toast_);

        rebuild_session_avatar();
        update_nav_selection();
        update_title_bar();

        try {
            owner_->SetTitleBar(drag_region_);
        } catch (...) {
        }
    }

    void update_title_bar() {
        if (back_btn_) {
            back_btn_.IsEnabled(!back_stack_.empty());
        }
        if (forward_btn_) {
            forward_btn_.IsEnabled(!forward_stack_.empty());
        }
    }

    void update_nav_selection() {
        if (nav_) {
            NavigationViewItem selected{nullptr};
            for (auto const& entry : nav_items_) {
                if (item_matches(entry, current_route_, current_param_)) {
                    selected = entry.item;
                    break;
                }
            }
            try {
                nav_.SelectedItem(selected);
            } catch (...) {
            }
        }
        update_title_bar();
    }

    // A circular avatar: the proxied account picture, with the bundled default avatar
    // shown as a placeholder until the real picture has loaded.
    UIElement make_account_face(SessionInfo const& session, double size) {
        const std::string avatar_url =
            (session.logged_in && session.avatar_url) ? *session.avatar_url : std::string();
        return ui::round_image(avatar_url, size, size, size / 2.0, true);
    }

    void rebuild_account_card(SessionInfo const& session) {
        if (!account_flyout_) return;
        auto const pal = ui::palette();
        const bool logged_in = session.logged_in;
        const std::string name = logged_in ? session.username.value_or("已登录用户") : "未登录";

        StackPanel body;
        body.Width(320);
        body.Spacing(14);
        body.RequestedTheme(is_dark_ ? ElementTheme::Dark : ElementTheme::Light);

        Grid top;
        top.ColumnDefinitions().Append(ColumnDefinition{});
        top.ColumnDefinitions().Append(ColumnDefinition{});
        top.ColumnDefinitions().GetAt(0).Width(GridLength{0, GridUnitType::Auto});
        top.ColumnDefinitions().GetAt(1).Width(GridLength{1, GridUnitType::Star});
        top.Children().Append(make_account_face(session, 56));

        StackPanel info;
        info.Spacing(3);
        info.Margin(Thickness{14, 0, 0, 0});
        info.VerticalAlignment(VerticalAlignment::Center);
        info.Children().Append(ui::heading(name, 18.0));
        std::string detail = "尚未登录 Hanime1 账号";
        if (logged_in) {
            detail = (session.user_id && !session.user_id->empty()) ? ("UID " + *session.user_id) : "已登录";
        }
        info.Children().Append(ui::text(detail, 12.5, false, true));
        Grid::SetColumn(info, 1);
        top.Children().Append(info);
        body.Children().Append(top);

        Border separator;
        separator.Height(1);
        separator.Background(ui::brush(pal.border));
        body.Children().Append(separator);

        if (logged_in) {
            StackPanel shortcuts;
            shortcuts.Orientation(Orientation::Horizontal);
            shortcuts.Spacing(8);
            Button profile_btn = ui::button("个人中心", false, 13.5);
            profile_btn.HorizontalAlignment(HorizontalAlignment::Stretch);
            const std::string profile_id = session.user_id.value_or("");
            ui::on_click(profile_btn, [this, profile_id]() {
                hide_account_card();
                if (!profile_id.empty()) open_user(profile_id);
            });
            Button later_btn = ui::button("稍后观看", false, 13.5);
            later_btn.HorizontalAlignment(HorizontalAlignment::Stretch);
            ui::on_click(later_btn, [this]() {
                hide_account_card();
                navigate(ui::Route::Library, "watch_later");
            });
            shortcuts.Children().Append(profile_btn);
            shortcuts.Children().Append(later_btn);
            body.Children().Append(shortcuts);
        }

        TextBlock hint = ui::text(
            logged_in ? "收藏、稍后观看与观看记录会同步到站点账号。"
                      : "登录后即可同步收藏、稍后观看与观看记录。",
            12.5, false, true);
        hint.TextWrapping(TextWrapping::Wrap);
        body.Children().Append(hint);

        if (logged_in) {
            Button logout_btn = ui::button("退出登录", false, 13.5);
            logout_btn.HorizontalAlignment(HorizontalAlignment::Right);
            logout_btn.Foreground(ui::brush(pal.danger));
            ui::on_click(logout_btn, [this]() {
                hide_account_card();
                logout();
            });
            body.Children().Append(logout_btn);
        } else {
            Button login_btn = ui::button("登录", true, 13.5);
            login_btn.HorizontalAlignment(HorizontalAlignment::Right);
            ui::on_click(login_btn, [this]() {
                hide_account_card();
                open_login();
            });
            body.Children().Append(login_btn);
        }

        account_flyout_.Content(body);
    }

    void show_account_card() {
        if (closed_ || !account_flyout_ || !account_avatar_) return;
        try {
            if (!account_flyout_.IsOpen()) account_flyout_.ShowAt(account_avatar_);
        } catch (...) {
        }
    }

    void hide_account_card() {
        try {
            if (account_flyout_ && account_flyout_.IsOpen()) account_flyout_.Hide();
        } catch (...) {
        }
    }

    void rebuild_session_avatar() {
        if (!account_avatar_) return;
        SessionInfo session;
        try {
            session = services_.session();
        } catch (...) {
        }
        const bool logged_in = session.logged_in;
        const std::string name = logged_in ? session.username.value_or("已登录用户") : "未登录";
        account_avatar_.Content(make_account_face(session, 32));
        winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(
            account_avatar_, ui::hs(logged_in ? ("账号：" + name) : "登录"));
        rebuild_account_card(session);
    }

    MainWindow* owner_ = nullptr;
    AppServices services_;
    MediaProxy media_;
    std::shared_ptr<ui::CloudflareBypass> cloudflare_;
    ui::NotificationCenter notification_center_{services_};
    Settings settings_{};
    std::string theme_pref_ = "system";
    bool nav_auto_hide_ = true;
    bool nav_collapsed_ = false;
    bool is_dark_ = true;
    bool closed_ = false;
    bool mica_active_ = false;
    winrt::Microsoft::UI::Dispatching::DispatcherQueue dispatcher_{nullptr};
    Grid shell_{nullptr};
    Grid titlebar_{nullptr};
    NavigationView nav_{nullptr};
    InfoBadge notification_badge_{nullptr};
    Grid content_host_{nullptr};
    Button account_avatar_{nullptr};
    Flyout account_flyout_{nullptr};
    Button theme_btn_{nullptr};
    Button back_btn_{nullptr};
    Button forward_btn_{nullptr};
    Border drag_region_{nullptr};
    Border toast_{nullptr};
    TextBlock toast_text_{nullptr};
    uint64_t toast_seq_ = 0;
    std::vector<NavEntry> nav_items_;
    std::vector<std::shared_ptr<ui::View>> views_;
    std::shared_ptr<ui::View> current_;
    ui::Route current_route_ = ui::Route::Home;
    std::string current_param_;
    bool has_current_ = false;
    std::shared_future<HomePage> home_prefetch_;
    std::vector<std::pair<ui::Route, std::string>> back_stack_;
    std::vector<std::pair<ui::Route, std::string>> forward_stack_;
    std::atomic<bool> alive_{true};
    bool theater_active_ = false;
    bool fullscreen_active_ = false;
    bool compact_active_ = false;
    bool window_placement_saved_ = false;
    bool window_saved_maximized_ = false;
    RECT window_saved_rect_{};
    int presenter_mode_ = 0;  // 0 overlapped, 1 fullscreen, 2 compact overlay
    HWND min_size_hwnd_ = nullptr;
};

namespace {
std::mutex g_host_mu;
std::unordered_map<MainWindow*, std::shared_ptr<ShellHost>> g_hosts;
std::shared_ptr<ShellHost> find_host(MainWindow* window) {
    std::lock_guard lock(g_host_mu);
    auto it = g_hosts.find(window);
    return it == g_hosts.end() ? nullptr : it->second;
}
}  // namespace

MainWindow::MainWindow() {
    InitializeComponent();
    Title(L"Han1meViewer");
    auto host = std::make_shared<ShellHost>(this);
    {
        std::lock_guard lock(g_host_mu);
        g_hosts[this] = host;
    }
    ui::set_host(host.get());
    host->start_cloudflare_bypass();
    std::weak_ptr<ShellHost> weak = host;
    host->start_home_prefetch(weak);
    host->start_media();
    host->bootstrap();
    std::weak_ptr<ShellHost> weak_host = host;
    Activated([weak_host](winrt::Windows::Foundation::IInspectable const&,
                          WindowActivatedEventArgs const& args) {
        try {
            if (args.WindowActivationState() == WindowActivationState::Deactivated) return;
            if (auto h = weak_host.lock()) h->on_window_activated();
        } catch (...) {
        }
    });
    Closed([this](winrt::Windows::Foundation::IInspectable const&, WindowEventArgs const&) {
        std::shared_ptr<ShellHost> host;
        {
            std::lock_guard lock(g_host_mu);
            auto it = g_hosts.find(this);
            if (it != g_hosts.end()) {
                host = it->second;
                g_hosts.erase(it);
            }
        }
        if (host) host->shutdown();
        ui::set_host(nullptr);
        try {
            Application::Current().Exit();
        } catch (...) {
        }
    });
}

}  // namespace winrt::Han1meViewer::implementation
