#include "pch.h"
#include "Playback/MpvClient.h"
#include "mpv/render_d3d11.h"

namespace hanime::playback {

namespace {

const char* kLogLevelName(int level) {
    switch (level) {
    case MPV_LOG_LEVEL_FATAL: return "fatal";
    case MPV_LOG_LEVEL_ERROR: return "error";
    case MPV_LOG_LEVEL_WARN: return "warn";
    case MPV_LOG_LEVEL_INFO: return "info";
    case MPV_LOG_LEVEL_V: return "verbose";
    case MPV_LOG_LEVEL_DEBUG: return "debug";
    case MPV_LOG_LEVEL_TRACE: return "trace";
    default: return "log";
    }
}

// libmpv is loaded at runtime (LoadLibrary) instead of being linked against an import library:
// the upstream LGPL build ships only libmpv-2.dll, so nothing but the DLL has to be vendored.
struct MpvApi {
    HMODULE module = nullptr;
    decltype(&::mpv_create) create = nullptr;
    decltype(&::mpv_initialize) initialize = nullptr;
    decltype(&::mpv_terminate_destroy) terminate_destroy = nullptr;
    decltype(&::mpv_error_string) error_string = nullptr;
    decltype(&::mpv_set_option_string) set_option_string = nullptr;
    decltype(&::mpv_set_property) set_property = nullptr;
    decltype(&::mpv_set_property_string) set_property_string = nullptr;
    decltype(&::mpv_get_property) get_property = nullptr;
    decltype(&::mpv_command) command = nullptr;
    decltype(&::mpv_command_async) command_async = nullptr;
    decltype(&::mpv_request_log_messages) request_log_messages = nullptr;
    decltype(&::mpv_wait_event) wait_event = nullptr;
    decltype(&::mpv_wakeup) wakeup = nullptr;
    decltype(&::mpv_free) free_ = nullptr;
    decltype(&::mpv_render_context_create) render_create = nullptr;
    decltype(&::mpv_render_context_free) render_free = nullptr;
    decltype(&::mpv_render_context_set_update_callback) render_set_update_callback = nullptr;
    decltype(&::mpv_render_context_update) render_update = nullptr;
    decltype(&::mpv_render_context_render) render_render = nullptr;
    decltype(&::mpv_render_context_report_swap) render_report_swap = nullptr;

    bool load(std::string* error) {
        if (module) return true;
        module = ::LoadLibraryW(L"libmpv-2.dll");
        if (!module) {
            // Also try next to the executable explicitly (LoadLibrary already searches there for
            // unpackaged apps, but the full path makes the error message and lookup unambiguous).
            wchar_t exe[MAX_PATH]{};
            const DWORD n = ::GetModuleFileNameW(nullptr, exe, MAX_PATH);
            if (n > 0 && n < MAX_PATH) {
                std::wstring path(exe, n);
                const auto slash = path.find_last_of(L"\\/");
                if (slash != std::wstring::npos) {
                    path = path.substr(0, slash + 1) + L"libmpv-2.dll";
                    module = ::LoadLibraryW(path.c_str());
                }
            }
        }
        if (!module) {
            if (error) *error = "找不到 libmpv-2.dll（错误码 " + std::to_string(::GetLastError()) + "）。";
            return false;
        }
        bool ok = true;
#define HANIME_LOAD_MPV(field, name)                                                       \
    field = reinterpret_cast<decltype(field)>(::GetProcAddress(module, #name));           \
    if (!field) ok = false;
        HANIME_LOAD_MPV(create, mpv_create)
        HANIME_LOAD_MPV(initialize, mpv_initialize)
        HANIME_LOAD_MPV(terminate_destroy, mpv_terminate_destroy)
        HANIME_LOAD_MPV(error_string, mpv_error_string)
        HANIME_LOAD_MPV(set_option_string, mpv_set_option_string)
        HANIME_LOAD_MPV(set_property, mpv_set_property)
        HANIME_LOAD_MPV(set_property_string, mpv_set_property_string)
        HANIME_LOAD_MPV(get_property, mpv_get_property)
        HANIME_LOAD_MPV(command, mpv_command)
        HANIME_LOAD_MPV(command_async, mpv_command_async)
        HANIME_LOAD_MPV(request_log_messages, mpv_request_log_messages)
        HANIME_LOAD_MPV(wait_event, mpv_wait_event)
        HANIME_LOAD_MPV(wakeup, mpv_wakeup)
        HANIME_LOAD_MPV(free_, mpv_free)
        HANIME_LOAD_MPV(render_create, mpv_render_context_create)
        HANIME_LOAD_MPV(render_free, mpv_render_context_free)
        HANIME_LOAD_MPV(render_set_update_callback, mpv_render_context_set_update_callback)
        HANIME_LOAD_MPV(render_update, mpv_render_context_update)
        HANIME_LOAD_MPV(render_render, mpv_render_context_render)
        HANIME_LOAD_MPV(render_report_swap, mpv_render_context_report_swap)
#undef HANIME_LOAD_MPV
        if (!ok) {
            if (error) *error = "libmpv-2.dll 不是受支持的版本（缺少必要的导出函数）。";
            ::FreeLibrary(module);
            module = nullptr;
            return false;
        }
        return true;
    }
};

MpvApi* g_mpv_api = nullptr;
MpvApi g_mpv_api_storage;

#define mpv_create(...) (g_mpv_api->create(__VA_ARGS__))
#define mpv_initialize(...) (g_mpv_api->initialize(__VA_ARGS__))
#define mpv_terminate_destroy(...) (g_mpv_api->terminate_destroy(__VA_ARGS__))
#define mpv_error_string(...) (g_mpv_api->error_string(__VA_ARGS__))
#define mpv_set_option_string(...) (g_mpv_api->set_option_string(__VA_ARGS__))
#define mpv_set_property(...) (g_mpv_api->set_property(__VA_ARGS__))
#define mpv_set_property_string(...) (g_mpv_api->set_property_string(__VA_ARGS__))
#define mpv_get_property(...) (g_mpv_api->get_property(__VA_ARGS__))
#define mpv_command(...) (g_mpv_api->command(__VA_ARGS__))
#define mpv_command_async(...) (g_mpv_api->command_async(__VA_ARGS__))
#define mpv_request_log_messages(...) (g_mpv_api->request_log_messages(__VA_ARGS__))
#define mpv_wait_event(...) (g_mpv_api->wait_event(__VA_ARGS__))
#define mpv_wakeup(...) (g_mpv_api->wakeup(__VA_ARGS__))
#define mpv_free(...) (g_mpv_api->free_(__VA_ARGS__))
#define mpv_render_context_create(...) (g_mpv_api->render_create(__VA_ARGS__))
#define mpv_render_context_free(...) (g_mpv_api->render_free(__VA_ARGS__))
#define mpv_render_context_set_update_callback(...) (g_mpv_api->render_set_update_callback(__VA_ARGS__))
#define mpv_render_context_update(...) (g_mpv_api->render_update(__VA_ARGS__))
#define mpv_render_context_render(...) (g_mpv_api->render_render(__VA_ARGS__))
#define mpv_render_context_report_swap(...) (g_mpv_api->render_report_swap(__VA_ARGS__))

}  // namespace

MpvClient::~MpvClient() {
    Shutdown();
}

std::string MpvClient::ErrorString(int error) {
    if (!g_mpv_api || !g_mpv_api->error_string) return "mpv error " + std::to_string(error);
    const char* text = mpv_error_string(error);
    return text ? std::string(text) : std::string("mpv error ") + std::to_string(error);
}

int MpvClient::SetOption(const std::string& name, const std::string& value) {
    if (!handle_) return MPV_ERROR_UNINITIALIZED;
    return mpv_set_option_string(handle_, name.c_str(), value.c_str());
}

bool MpvClient::Initialize(void* hwnd, Callbacks callbacks, std::string* error) {
    return InitializeInternal_(hwnd, false, std::move(callbacks), error);
}

bool MpvClient::InitializeRender(void* d3d11_device, Callbacks callbacks, std::string* error) {
    return InitializeInternal_(d3d11_device, true, std::move(callbacks), error);
}

bool MpvClient::InitializeInternal_(void* hwnd, bool external_render, Callbacks callbacks, std::string* error) {
    if (handle_) return true;
    callbacks_ = std::move(callbacks);

    if (!g_mpv_api) {
        std::string load_error;
        if (!g_mpv_api_storage.load(&load_error)) {
            if (error) *error = load_error;
            return false;
        }
        g_mpv_api = &g_mpv_api_storage;
    }

    handle_ = mpv_create();
    if (!handle_) {
        if (error) *error = "无法创建 mpv 实例。";
        return false;
    }

    // The same baseline the mpv-kernel profiles use (vo=gpu-next / hwdec=auto / ao=wasapi) plus
    // the options needed for embedding: mpv draws into the window handed to it via wid and keeps
    // the last frame after the end of the file. No mpv.conf / user scripts are loaded so playback
    // is deterministic and follows the app's own settings.
    SetOption("config", "no");
    SetOption("load-scripts", "no");
    SetOption("input-default-bindings", "no");
    SetOption("input-vo-keyboard", "no");
    SetOption("osc", "no");
    SetOption("osd-level", "0");
    SetOption("terminal", "no");
    SetOption("msg-level", "all=info");
    if (external_render) {
        SetOption("vo", "libmpv");
    } else {
        SetOption("vo", "gpu-next");
        SetOption("gpu-api", "d3d11");
    }
    SetOption("hwdec", "auto-safe");
    SetOption("ao", "wasapi");
    SetOption("audio-client-name", "Han1meViewer");
    SetOption("idle", "yes");
    SetOption("keep-open", "yes");
    SetOption("hr-seek", "yes");
    SetOption("cursor-autohide", "no");
    SetOption("screenshot-format", "png");
    SetOption("pause", "no");
    if (!external_render) SetOption("wid", std::to_string(reinterpret_cast<uintptr_t>(hwnd)));

    const int init = mpv_initialize(handle_);
    if (init < 0) {
        if (error) *error = ErrorString(init);
        mpv_terminate_destroy(handle_);
        handle_ = nullptr;
        callbacks_ = {};
        return false;
    }

    mpv_request_log_messages(handle_, "info");
    stopping_.store(false);
    worker_ = std::thread([this]() { event_thread_(); });
    return true;
}

bool MpvClient::CreateRenderContext(void* d3d11_device, RenderUpdateCallback on_update, void* callback_ctx,
                                    std::string* error) {
    if (!handle_ || !g_mpv_api || !d3d11_device) {
        if (error) *error = "播放器或 Direct3D 设备尚未就绪。";
        return false;
    }
    if (render_context_) return true;

    mpv_d3d11_init_params d3d{};
    d3d.device = d3d11_device;
    int advanced_control = 1;
    mpv_render_param params[] = {
        {MPV_RENDER_PARAM_API_TYPE, const_cast<char*>(MPV_RENDER_API_TYPE_D3D11)},
        {MPV_RENDER_PARAM_D3D11_INIT_PARAMS, &d3d},
        {MPV_RENDER_PARAM_RENDERER, const_cast<char*>(MPV_RENDER_RENDERER_GPU_NEXT)},
        {MPV_RENDER_PARAM_ADVANCED_CONTROL, &advanced_control},
        {MPV_RENDER_PARAM_INVALID, nullptr},
    };
    mpv_render_context* context = nullptr;
    const int rc = mpv_render_context_create(&context, handle_, params);
    if (rc < 0 || !context) {
        if (error) *error = "无法创建 mpv 渲染上下文：" + ErrorString(rc);
        return false;
    }
    render_context_ = context;
    mpv_render_context_set_update_callback(render_context_, on_update, callback_ctx);
    return true;
}

void MpvClient::DestroyRenderContext() {
    if (!render_context_ || !g_mpv_api) return;
    mpv_render_context_set_update_callback(render_context_, nullptr, nullptr);
    mpv_render_context_free(render_context_);
    render_context_ = nullptr;
}

int MpvClient::RenderContextUpdate() {
    return render_context_ ? static_cast<int>(mpv_render_context_update(render_context_)) : 0;
}

int MpvClient::Render(mpv_render_param* params) {
    return render_context_ ? mpv_render_context_render(render_context_, params) : MPV_ERROR_UNINITIALIZED;
}

void MpvClient::ReportSwap() {
    if (render_context_) mpv_render_context_report_swap(render_context_);
}

void MpvClient::Shutdown() {
    if (!handle_) {
        DestroyRenderContext();
        return;
    }
    stopping_.store(true);
    try {
        mpv_wakeup(handle_);
    } catch (...) {
    }
    if (worker_.joinable()) worker_.join();
    {
        std::lock_guard<std::mutex> lock(reply_mutex_);
        replies_.clear();
    }
    // The render context must be destroyed before the mpv handle it was created from.
    // Callers must stop their render thread before calling Shutdown().
    DestroyRenderContext();
    mpv_terminate_destroy(handle_);
    handle_ = nullptr;
    callbacks_ = {};
}

int MpvClient::Command(const std::vector<std::string>& args) {
    if (!handle_) return MPV_ERROR_UNINITIALIZED;
    if (args.empty()) return MPV_ERROR_INVALID_PARAMETER;
    std::vector<const char*> argv;
    argv.reserve(args.size() + 1);
    for (const auto& a : args) argv.push_back(a.c_str());
    argv.push_back(nullptr);
    return mpv_command(handle_, argv.data());
}

void MpvClient::CommandAsync(const std::vector<std::string>& args, std::function<void(int)> done) {
    if (!handle_ || args.empty()) {
        if (done) done(MPV_ERROR_UNINITIALIZED);
        return;
    }
    const uint64_t id = next_reply_id_.fetch_add(1);
    {
        std::lock_guard<std::mutex> lock(reply_mutex_);
        replies_[id] = std::move(done);
    }
    std::vector<const char*> argv;
    argv.reserve(args.size() + 1);
    for (const auto& a : args) argv.push_back(a.c_str());
    argv.push_back(nullptr);
    const int r = mpv_command_async(handle_, id, argv.data());
    if (r < 0) {
        std::function<void(int)> fn;
        {
            std::lock_guard<std::mutex> lock(reply_mutex_);
            auto it = replies_.find(id);
            if (it != replies_.end()) {
                fn = std::move(it->second);
                replies_.erase(it);
            }
        }
        if (fn) fn(r);
    }
}

bool MpvClient::SetProperty(const std::string& name, const char* value) {
    if (!handle_) return false;
    return mpv_set_property_string(handle_, name.c_str(), value) >= 0;
}

bool MpvClient::SetProperty(const std::string& name, double value) {
    if (!handle_) return false;
    return mpv_set_property(handle_, name.c_str(), MPV_FORMAT_DOUBLE, &value) >= 0;
}

bool MpvClient::SetProperty(const std::string& name, int64_t value) {
    if (!handle_) return false;
    return mpv_set_property(handle_, name.c_str(), MPV_FORMAT_INT64, &value) >= 0;
}

bool MpvClient::SetProperty(const std::string& name, bool value) {
    if (!handle_) return false;
    int flag = value ? 1 : 0;
    return mpv_set_property(handle_, name.c_str(), MPV_FORMAT_FLAG, &flag) >= 0;
}

double MpvClient::GetDouble(const std::string& name, double fallback) {
    if (!handle_) return fallback;
    double value = 0.0;
    if (mpv_get_property(handle_, name.c_str(), MPV_FORMAT_DOUBLE, &value) < 0) return fallback;
    return value;
}

bool MpvClient::GetFlag(const std::string& name, bool fallback) {
    if (!handle_) return fallback;
    int value = 0;
    if (mpv_get_property(handle_, name.c_str(), MPV_FORMAT_FLAG, &value) < 0) return fallback;
    return value != 0;
}

int64_t MpvClient::GetInt(const std::string& name, int64_t fallback) {
    if (!handle_) return fallback;
    int64_t value = 0;
    if (mpv_get_property(handle_, name.c_str(), MPV_FORMAT_INT64, &value) < 0) return fallback;
    return value;
}

std::string MpvClient::GetString(const std::string& name, const std::string& fallback) {
    if (!handle_) return fallback;
    char* raw = nullptr;
    if (mpv_get_property(handle_, name.c_str(), MPV_FORMAT_STRING, &raw) < 0 || !raw) return fallback;
    std::string value(raw);
    mpv_free(raw);
    return value;
}

void MpvClient::event_thread_() {
    while (!stopping_.load()) {
        mpv_event* ev = mpv_wait_event(handle_, 0.2);
        if (!ev || ev->event_id == MPV_EVENT_NONE) continue;
        switch (ev->event_id) {
        case MPV_EVENT_SHUTDOWN:
            stopping_.store(true);
            break;
        case MPV_EVENT_LOG_MESSAGE: {
            auto* msg = static_cast<mpv_event_log_message*>(ev->data);
            if (msg && msg->text && callbacks_.on_log) {
                std::string line;
                const char* level = kLogLevelName(static_cast<int>(msg->log_level));
                line += "[";
                line += level;
                line += "] ";
                if (msg->prefix && msg->prefix[0]) {
                    line += msg->prefix;
                    line += ": ";
                }
                line += msg->text;
                while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
                callbacks_.on_log(static_cast<int>(msg->log_level), line);
            }
            break;
        }
        case MPV_EVENT_FILE_LOADED:
            if (callbacks_.on_file_loaded) callbacks_.on_file_loaded();
            break;
        case MPV_EVENT_END_FILE: {
            auto* end = static_cast<mpv_event_end_file*>(ev->data);
            if (end && callbacks_.on_end_file) callbacks_.on_end_file(static_cast<int>(end->reason), static_cast<int>(end->error));
            break;
        }
        case MPV_EVENT_COMMAND_REPLY: {
            std::function<void(int)> fn;
            {
                std::lock_guard<std::mutex> lock(reply_mutex_);
                auto it = replies_.find(ev->reply_userdata);
                if (it != replies_.end()) {
                    fn = std::move(it->second);
                    replies_.erase(it);
                }
            }
            if (fn) fn(static_cast<int>(ev->error));
            break;
        }
        default:
            break;
        }
    }
}

}  // namespace hanime::playback
