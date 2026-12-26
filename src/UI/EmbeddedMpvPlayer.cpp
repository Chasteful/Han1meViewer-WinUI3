#include "pch.h"
#include "UI/EmbeddedMpvPlayer.h"
#include "UI/AppContext.h"
#include "mpv/render_d3d11.h"

#include <d3d11_1.h>
#include <dxgi1_3.h>
#include <microsoft.ui.xaml.media.dxinterop.h>

#include <cmath>
#include <condition_variable>
#include <limits>
#include <mutex>

using namespace winrt::Microsoft::UI::Xaml::Controls;

namespace hanime::ui {
namespace {

std::string fmt_seconds(double v) {
    if (!(v >= 0.0) || v > 1e9) v = 0.0;
    char buf[64]{};
    snprintf(buf, sizeof(buf), "%.3f", v);
    return buf;
}

void log_async(const std::string& text) {
    ui_post([line = "[embedded mpv] " + text]() { ui_log(line); });
}

HRESULT create_d3d_device(winrt::com_ptr<ID3D11Device>& device,
                          winrt::com_ptr<ID3D11DeviceContext>& context) {
    const UINT base_flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    // VIDEO_SUPPORT enables hardware video decoding interop. It is not available in every
    // environment, so fall back to a plain composition-capable device if it is rejected.
    HRESULT hr = ::D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                     base_flags | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0,
                                     D3D11_SDK_VERSION, device.put(), nullptr, context.put());
    if (FAILED(hr)) {
        device = nullptr;
        context = nullptr;
        hr = ::D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, base_flags, nullptr, 0,
                                 D3D11_SDK_VERSION, device.put(), nullptr, context.put());
    }
    return hr;
}

}  // namespace

struct EmbeddedMpvPlayer::Impl {
    Callbacks callbacks;
    SwapChainPanel panel{nullptr};

    std::unique_ptr<playback::MpvClient> client;
    std::thread render_thread;

    std::atomic<bool> alive{false};
    std::atomic<bool> stopping{false};
    std::atomic<bool> dirty{false};
    std::atomic<bool> resize_dirty{true};
    std::atomic<int> target_width{16};
    std::atomic<int> target_height{16};
    std::atomic<float> target_scale_x{1.0f};
    std::atomic<float> target_scale_y{1.0f};
    std::mutex wake_mutex;
    std::condition_variable wake_cv;

    winrt::com_ptr<ID3D11Device> device;
    winrt::com_ptr<ID3D11DeviceContext> context;
    winrt::com_ptr<IDXGISwapChain1> swap_chain;
    winrt::com_ptr<IDXGISwapChain2> swap_chain2;
    winrt::com_ptr<ID3D11RenderTargetView> render_target;
    winrt::com_ptr<ISwapChainPanelNative> panel_native;

    winrt::event_token size_token{};
    winrt::event_token scale_token{};
    bool has_size_token = false;
    bool has_scale_token = false;

    bool closed = false;
    int swap_width = 0;
    int swap_height = 0;
    bool render_error_logged = false;
    bool present_error_logged = false;

    static void update_callback(void* ctx) {
        auto* self = static_cast<Impl*>(ctx);
        if (!self) return;
        {
            std::lock_guard<std::mutex> lock(self->wake_mutex);
            self->dirty.store(true);
        }
        self->wake_cv.notify_one();
    }

    void log_render_error(const std::string& text) {
        if (render_error_logged) return;
        render_error_logged = true;
        log_async(text);
    }

    void log_present_error(const std::string& text) {
        if (present_error_logged) return;
        present_error_logged = true;
        log_async(text);
    }

    void apply_resize() {
        if (!device || !context || !swap_chain) return;

        const int width = std::max(1, target_width.load());
        const int height = std::max(1, target_height.load());
        const float scale_x = std::max(0.01f, target_scale_x.load());
        const float scale_y = std::max(0.01f, target_scale_y.load());

        if (width != swap_width || height != swap_height || !render_target) {
            // Every reference to the back buffers has to be released before ResizeBuffers().
            // mpv may have left render-target bindings behind after its last render pass.
            context->OMSetRenderTargets(0, nullptr, nullptr);
            context->ClearState();
            context->Flush();
            render_target = nullptr;

            HRESULT hr = swap_chain->ResizeBuffers(0, static_cast<UINT>(width), static_cast<UINT>(height),
                                                   DXGI_FORMAT_UNKNOWN, 0);
            if (FAILED(hr)) {
                log_render_error("ResizeBuffers failed (0x" + [&]() {
                    char buf[16]{};
                    snprintf(buf, sizeof(buf), "%08X", static_cast<unsigned>(hr));
                    return std::string(buf);
                }() + ")");
                return;
            }
            swap_width = width;
            swap_height = height;

            winrt::com_ptr<ID3D11Texture2D> back_buffer;
            hr = swap_chain->GetBuffer(0, IID_PPV_ARGS(back_buffer.put()));
            if (FAILED(hr) || !back_buffer) {
                log_render_error("swap chain GetBuffer failed");
                return;
            }
            hr = device->CreateRenderTargetView(back_buffer.get(), nullptr, render_target.put());
            if (FAILED(hr) || !render_target) {
                log_render_error("CreateRenderTargetView failed");
                return;
            }
        }

        if (swap_chain2) {
            // SwapChainPanel applies its own composition scale to the swap chain. Compensate with
            // the inverse transform so the buffer maps 1:1 to the panel's DIP-sized bounds.
            DXGI_MATRIX_3X2_F transform{};
            transform._11 = 1.0f / scale_x;
            transform._22 = 1.0f / scale_y;
            const HRESULT hr = swap_chain2->SetMatrixTransform(&transform);
            if (FAILED(hr)) log_render_error("SetMatrixTransform failed");
        }
    }

    void draw_frame() {
        if (!context || !swap_chain || !render_target || !client) return;

        winrt::com_ptr<ID3D11Texture2D> back_buffer;
        HRESULT hr = swap_chain->GetBuffer(0, IID_PPV_ARGS(back_buffer.put()));
        if (FAILED(hr) || !back_buffer) {
            log_present_error("swap chain GetBuffer failed while drawing");
            return;
        }

        ID3D11RenderTargetView* views[] = {render_target.get()};
        context->OMSetRenderTargets(1, views, nullptr);

        mpv_d3d11_fbo fbo{};
        fbo.tex = back_buffer.get();
        int block_for_target_time = 0;
        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_D3D11_FBO, &fbo},
            {MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, &block_for_target_time},
            {MPV_RENDER_PARAM_INVALID, nullptr},
        };
        const int rc = client->Render(params);
        if (rc < 0) {
            log_render_error("render failed: " + playback::MpvClient::ErrorString(rc));
            return;
        }

        hr = swap_chain->Present(1, 0);
        if (FAILED(hr)) {
            log_present_error("Present failed");
            return;
        }
        client->ReportSwap();
    }

    void render_loop() {
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(wake_mutex);
                wake_cv.wait(lock, [this]() {
                    return stopping.load() || dirty.load() || resize_dirty.load();
                });
            }
            if (stopping.load()) break;

            // Clear the update flag before calling into mpv. An update callback raised while we
            // render or present sets it again, causing another pass instead of being lost.
            {
                std::lock_guard<std::mutex> lock(wake_mutex);
                dirty.store(false);
            }

            const bool resized = resize_dirty.exchange(false);
            if (resized) apply_resize();

            if (!client) continue;
            const int flags = client->RenderContextUpdate();
            if ((flags & MPV_RENDER_UPDATE_FRAME) || resized) draw_frame();
        }
    }
};

EmbeddedMpvPlayer::EmbeddedMpvPlayer() : impl_(std::make_unique<Impl>()) {}

EmbeddedMpvPlayer::~EmbeddedMpvPlayer() {
    try {
        Close();
    } catch (...) {
    }
}

std::shared_ptr<EmbeddedMpvPlayer> EmbeddedMpvPlayer::Create(Callbacks callbacks, std::string* error) {
    std::shared_ptr<EmbeddedMpvPlayer> self(new EmbeddedMpvPlayer());
    if (!self->init_(std::move(callbacks), error)) return nullptr;
    return self;
}

bool EmbeddedMpvPlayer::init_(Callbacks callbacks, std::string* error) {
    auto& d = *impl_;
    d.callbacks = std::move(callbacks);

    try {
        d.panel = SwapChainPanel{};

        HRESULT hr = create_d3d_device(d.device, d.context);
        if (FAILED(hr) || !d.device || !d.context) {
            if (error) *error = "无法创建 Direct3D 11 设备。";
            Close();
            return false;
        }

        winrt::com_ptr<IDXGIDevice> dxgi_device;
        hr = d.device->QueryInterface(IID_PPV_ARGS(dxgi_device.put()));
        if (FAILED(hr) || !dxgi_device) {
            if (error) *error = "无法获取 DXGI 设备。";
            Close();
            return false;
        }
        winrt::com_ptr<IDXGIAdapter> adapter;
        hr = dxgi_device->GetAdapter(adapter.put());
        if (FAILED(hr) || !adapter) {
            if (error) *error = "无法获取 DXGI 适配器。";
            Close();
            return false;
        }
        winrt::com_ptr<IDXGIFactory2> factory;
        hr = adapter->GetParent(IID_PPV_ARGS(factory.put()));
        if (FAILED(hr) || !factory) {
            if (error) *error = "无法获取 DXGI 工厂。";
            Close();
            return false;
        }

        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = 16;
        desc.Height = 16;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.Scaling = DXGI_SCALING_STRETCH;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

        hr = factory->CreateSwapChainForComposition(d.device.get(), &desc, nullptr, d.swap_chain.put());
        if (FAILED(hr) || !d.swap_chain) {
            if (error) *error = "无法创建视频交换链。";
            Close();
            return false;
        }
        hr = d.swap_chain->QueryInterface(IID_PPV_ARGS(d.swap_chain2.put()));
        if (FAILED(hr) || !d.swap_chain2) {
            if (error) *error = "无法获取交换链变换接口。";
            Close();
            return false;
        }
        // The WinUI interop header declares IID_ISwapChainPanelNative but the SDK does not
        // export that symbol, so use the interface's uuid directly.
        hr = winrt::get_unknown(d.panel)->QueryInterface(__uuidof(ISwapChainPanelNative), d.panel_native.put_void());
        if (FAILED(hr) || !d.panel_native) {
            if (error) *error = "当前 SwapChainPanel 不支持本机交换链绑定。";
            Close();
            return false;
        }
        hr = d.panel_native->SetSwapChain(d.swap_chain.get());
        if (FAILED(hr)) {
            if (error) *error = "无法将交换链绑定到视频界面。";
            Close();
            return false;
        }

        std::weak_ptr<EmbeddedMpvPlayer> weak = weak_from_this();
        d.size_token = d.panel.SizeChanged(
            [weak](winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::SizeChangedEventArgs const&) {
                if (auto self = weak.lock()) self->queue_resize_();
            });
        d.has_size_token = true;
        d.scale_token = d.panel.CompositionScaleChanged(
            [weak](SwapChainPanel const&, winrt::Windows::Foundation::IInspectable const&) {
                if (auto self = weak.lock()) self->queue_resize_();
            });
        d.has_scale_token = true;

        d.client = std::make_unique<playback::MpvClient>();
        playback::MpvClient::Callbacks cbs;
        cbs.on_file_loaded = [weak]() {
            ui_post([weak]() {
                if (auto self = weak.lock()) {
                    if (self->impl_->alive.load() && self->impl_->callbacks.on_file_loaded) {
                        self->impl_->callbacks.on_file_loaded();
                    }
                }
            });
        };
        cbs.on_end_file = [weak](int reason, int err) {
            ui_post([weak, reason, err]() {
                if (auto self = weak.lock()) {
                    if (self->impl_->alive.load() && self->impl_->callbacks.on_end_file) {
                        self->impl_->callbacks.on_end_file(reason, err);
                    }
                }
            });
        };
        cbs.on_log = [](int level, const std::string& text) {
            // Only warnings and errors reach the app log: ui_log appends to a file on every call.
            if (level > MPV_LOG_LEVEL_WARN) return;
            const std::string line = "[mpv] " + text;
            ui_post([line]() { ui_log(line); });
        };

        std::string mpv_error;
        if (!d.client->InitializeRender(d.device.get(), std::move(cbs), &mpv_error)) {
            if (error) *error = "无法启动 mpv：" + mpv_error;
            Close();
            return false;
        }
        std::string render_error;
        if (!d.client->CreateRenderContext(d.device.get(), &Impl::update_callback, &d, &render_error)) {
            if (error) *error = render_error;
            Close();
            return false;
        }

        d.alive.store(true);
        d.dirty.store(true);
        d.render_thread = std::thread([impl = &d]() { impl->render_loop(); });
        queue_resize_();
        return true;
    } catch (const winrt::hresult_error& e) {
        if (error) *error = winrt::to_string(e.message());
        Close();
        return false;
    } catch (const std::exception& e) {
        if (error) *error = e.what();
        Close();
        return false;
    } catch (...) {
        if (error) *error = "无法初始化内嵌播放器。";
        Close();
        return false;
    }
}

void EmbeddedMpvPlayer::queue_resize_() {
    auto& d = *impl_;
    if (!d.panel) return;
    try {
        const double width = d.panel.ActualWidth();
        const double height = d.panel.ActualHeight();
        if (!(width > 0.5) || !(height > 0.5)) return;  // Layout has not produced a size yet.
        float scale_x = d.panel.CompositionScaleX();
        float scale_y = d.panel.CompositionScaleY();
        if (!(scale_x > 0.01f) || !std::isfinite(scale_x)) scale_x = 1.0f;
        if (!(scale_y > 0.01f) || !std::isfinite(scale_y)) scale_y = 1.0f;

        const int pixel_width = std::clamp(static_cast<int>(std::lround(width * scale_x)), 1, 16384);
        const int pixel_height = std::clamp(static_cast<int>(std::lround(height * scale_y)), 1, 16384);
        d.target_width.store(pixel_width);
        d.target_height.store(pixel_height);
        d.target_scale_x.store(scale_x);
        d.target_scale_y.store(scale_y);
        {
            std::lock_guard<std::mutex> lock(d.wake_mutex);
            d.resize_dirty.store(true);
        }
        d.wake_cv.notify_one();
    } catch (...) {
    }
}

void EmbeddedMpvPlayer::Close() {
    auto& d = *impl_;
    if (d.closed) return;
    d.closed = true;
    d.alive.store(false);
    d.stopping.store(true);
    d.wake_cv.notify_all();

    // The render thread may still be inside mpv until it has observed the stop flag. Join it
    // before freeing the render context, mpv handle or swap chain.
    if (d.render_thread.joinable()) {
        try {
            d.render_thread.join();
        } catch (...) {
        }
    }

    if (d.client) {
        try {
            d.client->Shutdown();
        } catch (...) {
        }
        d.client.reset();
    }

    if (d.panel) {
        try {
            if (d.has_size_token) d.panel.SizeChanged(d.size_token);
            if (d.has_scale_token) d.panel.CompositionScaleChanged(d.scale_token);
        } catch (...) {
        }
    }
    d.has_size_token = false;
    d.has_scale_token = false;

    if (d.panel_native) {
        try {
            d.panel_native->SetSwapChain(nullptr);
        } catch (...) {
        }
        d.panel_native = nullptr;
    }
    d.render_target = nullptr;
    d.context = nullptr;
    d.swap_chain2 = nullptr;
    d.swap_chain = nullptr;
    d.device = nullptr;
    d.callbacks = {};
}

winrt::Microsoft::UI::Xaml::Controls::SwapChainPanel EmbeddedMpvPlayer::Panel() const {
    return impl_->panel;
}

bool EmbeddedMpvPlayer::IsAlive() const {
    return impl_->alive.load();
}

bool EmbeddedMpvPlayer::Load(const std::string& url, double start_seconds) {
    auto& d = *impl_;
    if (!d.client || !d.alive.load() || url.empty()) return false;
    d.client->Command({"stop"});
    std::vector<std::string> args{"loadfile", url, "replace"};
    // mpv's loadfile syntax is `loadfile <url> [<flags> [<index> [<options>]]]`. Since mpv
    // 0.38 the third argument is the playlist insertion index and per-file options (such as
    // `start=`) belong in the fourth argument. Passing "start=N" as the third argument makes
    // mpv parse it as the numeric index and reject the whole command with
    // MPV_ERROR_INVALID_PARAMETER, so every reload that resumes at a non-zero position
    // `replace` ignores the index, so pass -1 as a placeholder before the options list.
    if (start_seconds > 0.05) {
        args.push_back("-1");
        args.push_back("start=" + std::to_string(static_cast<long long>(start_seconds)));
    }
    const int r = d.client->Command(args);
    if (r < 0) log_async("loadfile failed: " + playback::MpvClient::ErrorString(r));
    return r >= 0;
}

void EmbeddedMpvPlayer::Seek(double seconds) {
    auto& d = *impl_;
    if (!d.client || !d.alive.load()) return;
    if (!(seconds >= 0.0)) seconds = 0.0;
    d.client->CommandAsync({"seek", fmt_seconds(seconds), "absolute", "exact"}, nullptr);
}

bool EmbeddedMpvPlayer::Paused() {
    auto& d = *impl_;
    return d.client ? d.client->GetFlag("pause", false) : true;
}

void EmbeddedMpvPlayer::SetPaused(bool paused) {
    auto& d = *impl_;
    if (d.client) d.client->SetProperty("pause", paused);
}

void EmbeddedMpvPlayer::SetSpeed(double speed) {
    auto& d = *impl_;
    if (d.client) d.client->SetProperty("speed", std::clamp(speed, 0.1, 8.0));
}

void EmbeddedMpvPlayer::SetVolume(double volume) {
    auto& d = *impl_;
    if (d.client) d.client->SetProperty("volume", std::clamp(volume, 0.0, 1.0) * 100.0);
}

void EmbeddedMpvPlayer::SetMuted(bool muted) {
    auto& d = *impl_;
    if (d.client) d.client->SetProperty("mute", muted);
}

void EmbeddedMpvPlayer::SetPictureMode(int mode) {
    auto& d = *impl_;
    if (!d.client) return;
    // mode 0: fit (letterbox) / 1: fill by cropping / 2: stretch.
    if (mode == 1) {
        d.client->SetProperty("keepaspect", "yes");
        d.client->SetProperty("panscan", 1.0);
    } else if (mode == 2) {
        d.client->SetProperty("panscan", 0.0);
        d.client->SetProperty("keepaspect", "no");
    } else {
        d.client->SetProperty("panscan", 0.0);
        d.client->SetProperty("keepaspect", "yes");
    }
}

void EmbeddedMpvPlayer::Screenshot(const std::string& path, std::function<void(bool, const std::string&)> done) {
    auto& d = *impl_;
    if (!d.client || !d.alive.load() || path.empty()) {
        if (done) done(false, "播放器尚未就绪");
        return;
    }
    d.client->CommandAsync({"screenshot-to-file", path, "subtitles"}, [done = std::move(done)](int r) {
        if (!done) return;
        if (r < 0) {
            done(false, playback::MpvClient::ErrorString(r));
        } else {
            done(true, std::string());
        }
    });
}

double EmbeddedMpvPlayer::Position() {
    auto& d = *impl_;
    return d.client ? d.client->GetDouble("time-pos", 0.0) : 0.0;
}

double EmbeddedMpvPlayer::Duration() {
    auto& d = *impl_;
    return d.client ? d.client->GetDouble("duration", 0.0) : 0.0;
}

double EmbeddedMpvPlayer::BufferingPercent() {
    auto& d = *impl_;
    if (!d.client) return 0.0;
    return std::clamp(d.client->GetDouble("cache-buffering-state", 0.0), 0.0, 100.0);
}

bool EmbeddedMpvPlayer::PausedForCache() {
    auto& d = *impl_;
    return d.client && d.client->GetFlag("paused-for-cache", false);
}

int EmbeddedMpvPlayer::VideoWidth() {
    auto& d = *impl_;
    return d.client ? static_cast<int>(d.client->GetInt("dwidth", 0)) : 0;
}

int EmbeddedMpvPlayer::VideoHeight() {
    auto& d = *impl_;
    return d.client ? static_cast<int>(d.client->GetInt("dheight", 0)) : 0;
}

bool EmbeddedMpvPlayer::EofReached() {
    auto& d = *impl_;
    return d.client && d.client->GetFlag("eof-reached", false);
}

}  // namespace hanime::ui
