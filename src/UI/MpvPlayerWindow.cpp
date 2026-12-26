#include "pch.h"
#include "UI/MpvPlayerWindow.h"
#include "AppContext.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

using namespace winrt;
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
namespace W = winrt::Microsoft::UI::Windowing;

namespace hanime::ui {
namespace {

std::string fmt_seconds(double v) {
    if (!(v >= 0.0) || v > 1e9) v = 0.0;
    char buf[64]{};
    snprintf(buf, sizeof(buf), "%.3f", v);
    return buf;
}

winrt::hstring to_hstring_utf8(const std::string& text) {
    if (text.empty()) return {};
    const int len = ::MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring wide(static_cast<size_t>(len), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), len);
    return winrt::hstring(wide);
}

}  // namespace

std::shared_ptr<MpvPlayerWindow> MpvPlayerWindow::Create(Callbacks callbacks, const std::string& title, std::string* error) {
    std::shared_ptr<MpvPlayerWindow> self(new MpvPlayerWindow(std::move(callbacks)));
    if (!self->init_(title, error)) return nullptr;
    return self;
}

MpvPlayerWindow::MpvPlayerWindow(Callbacks callbacks) : callbacks_(std::move(callbacks)) {}

MpvPlayerWindow::~MpvPlayerWindow() {
    // Normally empty by now: the window turns itself off. Make sure no mpv thread survives.
    try {
        shutdown_mpv_();
    } catch (...) {
    }
}

bool MpvPlayerWindow::init_(const std::string& title, std::string* error) {
    try {
        app_window_ = W::AppWindow::Create();
    } catch (winrt::hresult_error const& e) {
        if (error) *error = winrt::to_string(e.message());
        return false;
    }
    if (!app_window_) {
        if (error) *error = "无法创建播放窗口。";
        return false;
    }

    try {
        app_window_.Title(to_hstring_utf8(title));
    } catch (...) {
    }
    try {
        app_window_.AssociateWithDispatcherQueue(winrt::Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread());
    } catch (...) {
    }

    hwnd_ = static_cast<HWND>(winrt::Microsoft::UI::GetWindowFromWindowId(app_window_.Id()));
    if (!hwnd_) {
        if (error) *error = "无法获取播放窗口句柄。";
        Close();
        return false;
    }

    std::weak_ptr<MpvPlayerWindow> weak = weak_from_this();
    try {
        changed_token_ = app_window_.Changed([weak](W::AppWindow const&, W::AppWindowChangedEventArgs const& args) {
            if (auto self = weak.lock()) self->on_app_changed_(args);
        });
        closing_token_ = app_window_.Closing([weak](W::AppWindow const&, W::AppWindowClosingEventArgs const&) {
            if (auto self = weak.lock()) self->on_app_closing_();
        });
        destroying_token_ = app_window_.Destroying([weak](W::AppWindow const&, winrt::Windows::Foundation::IInspectable const&) {
            if (auto self = weak.lock()) self->on_app_destroying_();
        });
        has_tokens_ = true;
    } catch (winrt::hresult_error const& e) {
        ui_log(std::string("mpv window: subscribe failed: ") + winrt::to_string(e.message()));
    }

    // Initial 16:9 window centred on the work area of the display it opens on.
    try {
        auto area = W::DisplayArea::GetFromWindowId(app_window_.Id(), W::DisplayAreaFallback::Primary);
        auto work = area.WorkArea();
        int w = std::clamp(static_cast<int>(work.Width * 0.82), 640, 1280);
        int h = w * 9 / 16;
        if (h > static_cast<int>(work.Height * 0.82)) {
            h = std::max(360, static_cast<int>(work.Height * 0.82));
            w = h * 16 / 9;
        }
        const int x = work.X + std::max(0, (work.Width - w) / 2);
        const int y = work.Y + std::max(0, (work.Height - h) / 2);
        app_window_.MoveAndResize({x, y, w, h});
        normal_rect_ = {x, y, w, h};
        has_normal_rect_ = true;
    } catch (...) {
    }

    try {
        xaml_source_ = winrt::Microsoft::UI::Xaml::Hosting::DesktopWindowXamlSource{};
        xaml_source_.Initialize(app_window_.Id());
        root_ = Grid{};
        root_.RequestedTheme(ElementTheme::Dark);
        xaml_source_.Content(root_);
    } catch (winrt::hresult_error const& e) {
        if (error) *error = winrt::to_string(e.message());
        Close();
        return false;
    } catch (...) {
        if (error) *error = "无法初始化播放器界面。";
        Close();
        return false;
    }

    client_ = std::make_unique<playback::MpvClient>();
    playback::MpvClient::Callbacks cbs;
    cbs.on_file_loaded = [weak]() {
        ui_post([weak]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load() && self->callbacks_.on_file_loaded) self->callbacks_.on_file_loaded();
            }
        });
    };
    cbs.on_end_file = [weak](int reason, int err) {
        ui_post([weak, reason, err]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load() && self->callbacks_.on_end_file) self->callbacks_.on_end_file(reason, err);
            }
        });
    };
    cbs.on_log = [weak](int level, const std::string& text) {
        // Only warnings/errors reach the app log: ui_log appends to a file on every call.
        if (level > MPV_LOG_LEVEL_WARN) return;
        std::string line = "[mpv] " + text;
        ui_post([line = std::move(line)]() { ui_log(line); });
    };

    std::string mpv_error;
    if (!client_->Initialize(hwnd_, std::move(cbs), &mpv_error)) {
        if (error) *error = "无法启动 mpv：" + mpv_error;
        Close();
        return false;
    }
    return true;
}

bool MpvPlayerWindow::SetContent(UIElement const& content) {
    if (!root_) return false;
    try {
        root_.Children().Clear();
        if (content) root_.Children().Append(content);
        update_xaml_source_size_();
        return true;
    } catch (winrt::hresult_error const& e) {
        ui_log(std::string("mpv window: SetContent failed: ") + winrt::to_string(e.message()));
        return false;
    }
}

void MpvPlayerWindow::Show() {
    if (!app_window_) return;
    try {
        app_window_.Show();
        update_xaml_source_size_();
    } catch (winrt::hresult_error const& e) {
        ui_log(std::string("mpv window: Show failed: ") + winrt::to_string(e.message()));
    }
    try {
        if (callbacks_.on_resized) {
            const auto size = app_window_.ClientSize();
            callbacks_.on_resized(size.Width, size.Height);
        }
    } catch (...) {
    }
}

void MpvPlayerWindow::update_xaml_source_size_() {
    if (!app_window_ || !xaml_source_) return;
    try {
        auto bridge = xaml_source_.SiteBridge();
        if (!bridge) return;
        const auto size = app_window_.ClientSize();
        bridge.MoveAndResize({0, 0, size.Width, size.Height});
    } catch (...) {
    }
}

void MpvPlayerWindow::shutdown_mpv_() {
    if (client_) {
        // Tear mpv down before the window (its vid target) goes away.
        try {
            client_->Shutdown();
        } catch (...) {
        }
        client_.reset();
    }
}

void MpvPlayerWindow::notify_closed_() {
    if (close_notified_) return;
    close_notified_ = true;
    auto cb = callbacks_.on_closed;
    callbacks_ = {};
    if (cb) {
        try {
            cb(this);
        } catch (winrt::hresult_error const& e) {
            ui_log(std::string("mpv window: on_closed threw: ") + winrt::to_string(e.message()));
        } catch (...) {
        }
    }
}

void MpvPlayerWindow::notify_before_close_() {
    if (before_close_notified_) return;
    before_close_notified_ = true;
    auto cb = callbacks_.on_before_close;
    if (!cb) return;
    double position = 0.0;
    double duration = 0.0;
    try {
        position = Position();
        duration = Duration();
        if (!(position >= 0.0) || position > 1e8) position = 0.0;
        if (!(duration >= 0.0) || duration > 1e8) duration = 0.0;
    } catch (...) {
    }
    try {
        cb(position, duration);
    } catch (...) {
    }
}

void MpvPlayerWindow::Close() {
    auto self = weak_from_this().lock();
    if (!self) return;
    if (shutting_down_) return;
    shutting_down_ = true;
    alive_.store(false);

    notify_before_close_();
    shutdown_mpv_();

    if (has_tokens_) {
        has_tokens_ = false;
        try {
            if (app_window_) {
                app_window_.Changed(changed_token_);
                app_window_.Closing(closing_token_);
                app_window_.Destroying(destroying_token_);
            }
        } catch (...) {
        }
    }
    try {
        if (root_) root_.Children().Clear();
        if (xaml_source_) xaml_source_.Content(nullptr);
    } catch (...) {
    }
    root_ = nullptr;
    try {
        if (app_window_) app_window_.Destroy();
    } catch (...) {
    }
    app_window_ = nullptr;
    xaml_source_ = nullptr;
    hwnd_ = nullptr;
    notify_closed_();
}

void MpvPlayerWindow::on_app_changed_(W::AppWindowChangedEventArgs const& args) {
    try {
        if (mode_ == PlayerWindowMode::Normal) {
            const auto size = app_window_.Size();
            const auto pos = app_window_.Position();
            if (size.Width >= 200 && size.Height >= 100) {
                normal_rect_ = {pos.X, pos.Y, size.Width, size.Height};
                has_normal_rect_ = true;
            }
        }
    } catch (...) {
    }
    update_xaml_source_size_();
    try {
        if (callbacks_.on_resized && app_window_) {
            const auto size = app_window_.ClientSize();
            callbacks_.on_resized(size.Width, size.Height);
        }
    } catch (...) {
    }
    (void)args;
}

void MpvPlayerWindow::on_app_closing_() {
    // Let the default close happen; Destroying performs the actual teardown.
}

void MpvPlayerWindow::on_app_destroying_() {
    // The native window is already going away; drop mpv first, then detach from the events
    // without touching the destroyed window.
    alive_.store(false);
    shutting_down_ = true;
    notify_before_close_();
    shutdown_mpv_();
    has_tokens_ = false;
    try {
        if (root_) root_.Children().Clear();
    } catch (...) {
    }
    root_ = nullptr;
    xaml_source_ = nullptr;
    app_window_ = nullptr;
    hwnd_ = nullptr;
    notify_closed_();
}

bool MpvPlayerWindow::Load(const std::string& url, double start_seconds) {
    if (!client_ || !alive_.load() || url.empty()) return false;
    client_->Command({"stop"});
    std::vector<std::string> args{"loadfile", url, "replace"};
    // loadfile <url> [<flags> [<index> [<options>]]]: the index argument is mandatory before
    // per-file options since mpv 0.38, so "start=N" must be the fourth argument with -1 as
    // the (unused for `replace`) insertion index.
    if (start_seconds > 0.05) {
        args.push_back("-1");
        args.push_back("start=" + std::to_string(static_cast<long long>(start_seconds)));
    }
    const int r = client_->Command(args);
    if (r < 0) ui_log("mpv loadfile failed: " + playback::MpvClient::ErrorString(r));
    return r >= 0;
}

void MpvPlayerWindow::Seek(double seconds) {
    if (!client_ || !alive_.load()) return;
    if (!(seconds >= 0.0)) seconds = 0.0;
    client_->CommandAsync({"seek", fmt_seconds(seconds), "absolute", "exact"}, nullptr);
}

bool MpvPlayerWindow::Paused() {
    return client_ ? client_->GetFlag("pause", false) : true;
}

void MpvPlayerWindow::SetPaused(bool paused) {
    if (client_) client_->SetProperty("pause", paused);
}

void MpvPlayerWindow::SetSpeed(double speed) {
    if (client_) client_->SetProperty("speed", std::clamp(speed, 0.1, 8.0));
}

void MpvPlayerWindow::SetVolume(double volume) {
    if (client_) client_->SetProperty("volume", std::clamp(volume, 0.0, 1.0) * 100.0);
}

void MpvPlayerWindow::SetMuted(bool muted) {
    if (client_) client_->SetProperty("mute", muted);
}

void MpvPlayerWindow::SetPictureMode(int mode) {
    if (!client_) return;
    // mode 0: fit (letterbox) / 1: fill by cropping / 2: stretch.
    if (mode == 1) {
        client_->SetProperty("keepaspect", "yes");
        client_->SetProperty("panscan", 1.0);
    } else if (mode == 2) {
        client_->SetProperty("panscan", 0.0);
        client_->SetProperty("keepaspect", "no");
    } else {
        client_->SetProperty("panscan", 0.0);
        client_->SetProperty("keepaspect", "yes");
    }
}

void MpvPlayerWindow::Screenshot(const std::string& path, std::function<void(bool, const std::string&)> done) {
    if (!client_ || !alive_.load() || path.empty()) {
        if (done) done(false, "播放器尚未就绪");
        return;
    }
    client_->CommandAsync({"screenshot-to-file", path, "subtitles"}, [done = std::move(done)](int r) {
        if (!done) return;
        if (r < 0) {
            done(false, playback::MpvClient::ErrorString(r));
        } else {
            done(true, std::string());
        }
    });
}

double MpvPlayerWindow::Position() {
    return client_ ? client_->GetDouble("time-pos", 0.0) : 0.0;
}

double MpvPlayerWindow::Duration() {
    return client_ ? client_->GetDouble("duration", 0.0) : 0.0;
}

double MpvPlayerWindow::BufferingPercent() {
    if (!client_) return 0.0;
    return std::clamp(client_->GetDouble("cache-buffering-state", 0.0), 0.0, 100.0);
}

bool MpvPlayerWindow::PausedForCache() {
    return client_ && client_->GetFlag("paused-for-cache", false);
}

winrt::Windows::Graphics::SizeInt32 MpvPlayerWindow::ClientSize() {
    if (!app_window_) return {0, 0};
    try {
        return app_window_.ClientSize();
    } catch (...) {
        return {0, 0};
    }
}

int MpvPlayerWindow::VideoWidth() {
    return client_ ? static_cast<int>(client_->GetInt("dwidth", 0)) : 0;
}

int MpvPlayerWindow::VideoHeight() {
    return client_ ? static_cast<int>(client_->GetInt("dheight", 0)) : 0;
}

bool MpvPlayerWindow::EofReached() {
    return client_ && client_->GetFlag("eof-reached", false);
}

bool MpvPlayerWindow::SetMode(PlayerWindowMode mode) {
    if (!app_window_ || !alive_.load()) return false;
    try {
        auto overlapped = app_window_.Presenter().try_as<W::OverlappedPresenter>();
        auto display_id = winrt::Microsoft::UI::Windowing::DisplayArea::GetFromWindowId(
            app_window_.Id(), winrt::Microsoft::UI::Windowing::DisplayAreaFallback::Primary);
        const auto bounds = display_id.OuterBounds();
        const auto work = display_id.WorkArea();

        if (mode == PlayerWindowMode::Normal) {
            if (overlapped) {
                overlapped.IsAlwaysOnTop(false);
                overlapped.SetBorderAndTitleBar(true, true);
            }
            winrt::Windows::Graphics::RectInt32 rect = normal_rect_;
            if (!has_normal_rect_) rect = {bounds.X + bounds.Width / 8, bounds.Y + bounds.Height / 8, std::max(640, bounds.Width * 3 / 4), std::max(360, bounds.Height * 3 / 4)};
            app_window_.MoveAndResize(rect);
        } else if (mode == PlayerWindowMode::Theater) {
            if (overlapped) {
                overlapped.IsAlwaysOnTop(false);
                overlapped.SetBorderAndTitleBar(true, true);
            }
            int w = bounds.Width;
            int h = w * 9 / 16;
            if (h > bounds.Height) h = bounds.Height;
            app_window_.MoveAndResize({bounds.X, bounds.Y + std::max(0, (work.Height - h) / 2), w, h});
        } else if (mode == PlayerWindowMode::Fullscreen) {
            if (overlapped) {
                overlapped.IsAlwaysOnTop(false);
                overlapped.SetBorderAndTitleBar(false, false);
            }
            app_window_.MoveAndResize({bounds.X, bounds.Y, bounds.Width, bounds.Height});
        } else if (mode == PlayerWindowMode::Compact) {
            if (overlapped) {
                overlapped.SetBorderAndTitleBar(true, false);
                overlapped.IsAlwaysOnTop(true);
            }
            constexpr int w = 420;
            constexpr int h = 236;
            app_window_.MoveAndResize({work.X + std::max(0, work.Width - w - 16), work.Y + std::max(0, work.Height - h - 16), w, h});
        }
        mode_ = mode;
        update_xaml_source_size_();
        return true;
    } catch (winrt::hresult_error const& e) {
        ui_log(std::string("mpv window: SetMode failed: ") + winrt::to_string(e.message()));
        return false;
    } catch (...) {
        return false;
    }
}

}  // namespace hanime::ui
