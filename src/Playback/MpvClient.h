#pragma once

// A thin wrapper around the libmpv C API (mpv/client.h). It owns one mpv handle and a dedicated
// thread that drains mpv's event queue, translating events into plain callbacks. The design
// mirrors the mpv-kernel client used by Bili.Copilot: the kernel only exposes read/write access
// to mpv properties, commands and events; windowing and UI stay in the caller.
//
// Threading: every callback is invoked on the event thread. Callers that touch XAML must marshal
// back to the UI thread themselves (MpvPlayerWindow does this through ui_post).

#include <mpv/client.h>
#include <mpv/render.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace hanime::playback {

class MpvClient final {
public:
    struct Callbacks {
        std::function<void()> on_file_loaded;
        std::function<void(int reason, int error)> on_end_file;
        std::function<void(int log_level, const std::string& message)> on_log;
    };

    MpvClient() = default;
    ~MpvClient();

    MpvClient(const MpvClient&) = delete;
    MpvClient& operator=(const MpvClient&) = delete;

    // Creates the mpv handle, applies the fixed playback configuration and starts the event
    // thread. |hwnd| receives the video through mpv's own window (vo=gpu-next + wid).
    bool Initialize(void* hwnd, Callbacks callbacks, std::string* error);

    // Creates an mpv handle configured for external rendering (vo=libmpv). After the handle is
    // initialized, CreateRenderContext() must be called on the thread that owns |d3d11_device|.
    bool InitializeRender(void* d3d11_device, Callbacks callbacks, std::string* error);

    // ---- external render API (d3d11) -----------------------------------------------
    // The update callback is invoked from an mpv-owned thread. It must only signal the render
    // thread; mpv_render_* calls must be made from the render thread afterwards.
    using RenderUpdateCallback = void (*)(void*);
    bool CreateRenderContext(void* d3d11_device, RenderUpdateCallback on_update, void* callback_ctx,
                             std::string* error);
    void DestroyRenderContext();
    int RenderContextUpdate();
    int Render(mpv_render_param* params);
    void ReportSwap();

    // Stops the event thread and destroys the mpv handle. Idempotent.
    void Shutdown();
    bool IsRunning() const { return handle_ != nullptr; }

    // Runs a command synchronously. Returns an mpv error code (0 = success).
    int Command(const std::vector<std::string>& args);

    // Runs a command asynchronously. |done| is invoked on the event thread with the error code.
    void CommandAsync(const std::vector<std::string>& args, std::function<void(int)> done);

    bool SetProperty(const std::string& name, const char* value);
    bool SetProperty(const std::string& name, double value);
    bool SetProperty(const std::string& name, int64_t value);
    bool SetProperty(const std::string& name, bool value);

    double GetDouble(const std::string& name, double fallback = 0.0);
    bool GetFlag(const std::string& name, bool fallback = false);
    int64_t GetInt(const std::string& name, int64_t fallback = 0);
    std::string GetString(const std::string& name, const std::string& fallback = std::string());

    static std::string ErrorString(int error);

private:
    bool InitializeInternal_(void* hwnd, bool external_render, Callbacks callbacks, std::string* error);
    int SetOption(const std::string& name, const std::string& value);
    void event_thread_();

    mpv_handle* handle_ = nullptr;
    Callbacks callbacks_;
    std::thread worker_;
    std::atomic<bool> stopping_{false};
    std::atomic<uint64_t> next_reply_id_{1};
    std::mutex reply_mutex_;
    std::unordered_map<uint64_t, std::function<void(int)>> replies_;
    mpv_render_context* render_context_ = nullptr;
};

}  // namespace hanime::playback
