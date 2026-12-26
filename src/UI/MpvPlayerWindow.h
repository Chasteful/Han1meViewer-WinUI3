#pragma once

// A standalone player window in the spirit of Bili.Copilot's MpvPlayerWindow (backed by
// richasy/mpv-kernel): the window is a plain AppWindow, libmpv renders the video directly into
// it (vo=gpu-next + wid), and the app's own XAML chrome is layered on top through a
// DesktopWindowXamlSource. The VideoView page keeps ownership of the chrome elements and the
// playback state; this class only owns the native window, the mpv client and window modes.

#include "Playback/MpvClient.h"

#include <winrt/Windows.Graphics.h>
#include <winrt/Microsoft.UI.Windowing.h>
#include <winrt/Microsoft.UI.Content.h>
#include <winrt/Microsoft.UI.Xaml.Hosting.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace hanime::ui {

class MpvPlayerWindow;

enum class PlayerWindowMode {
    Normal = 0,
    Theater = 1,
    Fullscreen = 2,
    Compact = 3,
};

class MpvPlayerWindow final : public std::enable_shared_from_this<MpvPlayerWindow> {
public:
    struct Callbacks {
        std::function<void()> on_file_loaded;
        std::function<void(int reason, int error)> on_end_file;
        // Raised on the UI thread while the mpv client is still alive, right before the window
        // (or Close()) tears playback down. Carries the last position/duration in seconds.
        std::function<void(double position, double duration)> on_before_close;
        // Raised on the UI thread after the window was shown or resized (client area size).
        std::function<void(int width, int height)> on_resized;
        // Raised on the UI thread once the window is gone (user closed it or Close() was called).
        std::function<void(MpvPlayerWindow* window)> on_closed;
    };

    static std::shared_ptr<MpvPlayerWindow> Create(Callbacks callbacks, const std::string& title, std::string* error);
    ~MpvPlayerWindow();

    MpvPlayerWindow(const MpvPlayerWindow&) = delete;
    MpvPlayerWindow& operator=(const MpvPlayerWindow&) = delete;

    // The element tree that gets hosted over the video. Call before Show().
    bool SetContent(winrt::Microsoft::UI::Xaml::UIElement const& content);
    void Show();
    // Tears the mpv client down and destroys the native window. Idempotent.
    void Close();
    bool IsAlive() const { return alive_.load(); }

    // ---- playback ----------------------------------------------------------------
    bool Load(const std::string& url, double start_seconds);
    void Seek(double seconds);
    bool Paused();
    void SetPaused(bool paused);
    void SetSpeed(double speed);
    void SetVolume(double volume);
    void SetMuted(bool muted);
    void SetPictureMode(int mode);
    void Screenshot(const std::string& path, std::function<void(bool, const std::string&)> done);
    double Position();
    double Duration();
    double BufferingPercent();
    bool PausedForCache();
    winrt::Windows::Graphics::SizeInt32 ClientSize();
    int VideoWidth();
    int VideoHeight();
    bool EofReached();

    // ---- window chrome / modes ----------------------------------------------------
    bool SetMode(PlayerWindowMode mode);
    PlayerWindowMode Mode() const { return mode_; }

private:
    explicit MpvPlayerWindow(Callbacks callbacks);
    bool init_(const std::string& title, std::string* error);
    void update_xaml_source_size_();
    void shutdown_mpv_();
    void notify_before_close_();
    void notify_closed_();
    void on_app_changed_(winrt::Microsoft::UI::Windowing::AppWindowChangedEventArgs const& args);
    void on_app_closing_();
    void on_app_destroying_();

    winrt::Microsoft::UI::Windowing::AppWindow app_window_{nullptr};
    winrt::Microsoft::UI::Xaml::Hosting::DesktopWindowXamlSource xaml_source_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Grid root_{nullptr};
    winrt::event_token changed_token_{};
    winrt::event_token closing_token_{};
    winrt::event_token destroying_token_{};
    bool has_tokens_ = false;

    std::unique_ptr<playback::MpvClient> client_;
    Callbacks callbacks_;
    HWND hwnd_ = nullptr;
    std::atomic<bool> alive_{true};
    bool shutting_down_ = false;
    bool close_notified_ = false;
    bool before_close_notified_ = false;

    PlayerWindowMode mode_ = PlayerWindowMode::Normal;
    winrt::Windows::Graphics::RectInt32 normal_rect_{};
    bool has_normal_rect_ = false;
};

}  // namespace hanime::ui
