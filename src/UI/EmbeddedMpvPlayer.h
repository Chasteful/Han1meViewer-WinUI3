#pragma once

// In-page libmpv player. mpv renders with the external render API (d3d11) into a composition
// swap chain owned by this class; the swap chain is attached to a SwapChainPanel supplied by the
// VideoView page. All mpv_render_* calls happen on one dedicated render thread.
//
// Callbacks are raised on the UI thread while the player is still alive. Close() is idempotent
// and must be called from the UI thread before the panel is removed from the page.

#include "Playback/MpvClient.h"

#include <winrt/Microsoft.UI.Xaml.Controls.h>

#include <functional>
#include <memory>
#include <string>

namespace hanime::ui {

class EmbeddedMpvPlayer final : public std::enable_shared_from_this<EmbeddedMpvPlayer> {
public:
    struct Callbacks {
        std::function<void()> on_file_loaded;
        std::function<void(int reason, int error)> on_end_file;
    };

    static std::shared_ptr<EmbeddedMpvPlayer> Create(Callbacks callbacks, std::string* error);
    ~EmbeddedMpvPlayer();

    EmbeddedMpvPlayer(const EmbeddedMpvPlayer&) = delete;
    EmbeddedMpvPlayer& operator=(const EmbeddedMpvPlayer&) = delete;

    // XAML surface to insert into the video stage before calling Load().
    winrt::Microsoft::UI::Xaml::Controls::SwapChainPanel Panel() const;

    // Stops the render thread, destroys mpv and detaches the swap chain. Idempotent.
    void Close();
    bool IsAlive() const;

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
    int VideoWidth();
    int VideoHeight();
    bool EofReached();

private:
    struct Impl;

    explicit EmbeddedMpvPlayer();
    bool init_(Callbacks callbacks, std::string* error);
    void queue_resize_();

    std::unique_ptr<Impl> impl_;
};

}  // namespace hanime::ui
