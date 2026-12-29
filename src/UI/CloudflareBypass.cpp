#include "pch.h"
#include "CloudflareBypass.h"
#include "Ui.h"

#include <winrt/Microsoft.Web.WebView2.Core.h>
#include <winrt/Microsoft.UI.Dispatching.h>
#include <winrt/Windows.Foundation.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

namespace hanime::ui {

namespace wvc = winrt::Microsoft::Web::WebView2::Core;

namespace {

constexpr wchar_t kWindowClass[] = L"Han1meViewerCloudflareBypass";
constexpr wchar_t kWindowTitle[] = L"Han1meViewer 人机验证";
constexpr int kHiddenWidth = 1024;
constexpr int kHiddenHeight = 768;
constexpr auto kPollInterval = std::chrono::milliseconds(500);
constexpr auto kHiddenTimeout = std::chrono::milliseconds(15000);
constexpr auto kVisibleTimeout = std::chrono::milliseconds(90000);
constexpr auto kSolveTimeout = std::chrono::milliseconds(130000);

std::string origin_of(const std::string& url) {
    const auto scheme = url.find("://");
    if (scheme == std::string::npos) return {};
    const auto host_start = scheme + 3;
    const auto host_end = url.find_first_of("/?#", host_start);
    return url.substr(0, host_end == std::string::npos ? url.size() : host_end);
}

}  // namespace

std::wstring webview2_user_data_folder(const std::string& data_dir) {
    std::filesystem::path folder =
        std::filesystem::absolute(std::filesystem::path(wstr(data_dir))) / L"WebView2";
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    return folder.wstring();
}

std::wstring webview2_additional_browser_arguments() {
    return L"--disable-background-timer-throttling --disable-renderer-backgrounding "
           L"--disable-backgrounding-occluded-windows --disable-features=CalculateNativeWinOcclusion";
}

LRESULT CALLBACK cloudflare_window_proc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);

struct CloudflareBypass::Impl : std::enable_shared_from_this<CloudflareBypass::Impl> {
    std::string data_dir;
    void* owner_hwnd = nullptr;
    std::function<void(const std::wstring&)> notify;
    DWORD ui_thread_id = 0;
    winrt::Microsoft::UI::Dispatching::DispatcherQueue dispatcher{nullptr};

    HWND hwnd = nullptr;
    wvc::CoreWebView2Environment environment{nullptr};
    wvc::CoreWebView2Controller controller{nullptr};
    wvc::CoreWebView2 core{nullptr};
    bool webview_ready = false;
    bool init_in_flight = false;
    bool visible = false;
    bool torn_down = false;
    bool poll_in_flight = false;
    winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer poll_timer{nullptr};
    winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer hidden_timer{nullptr};
    winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer visible_timer{nullptr};

    mutable std::mutex mutex;
    std::condition_variable cv;
    std::mutex solve_mutex;
    std::atomic<bool> closing{false};
    uint64_t next_id = 0;
    uint64_t active_id = 0;
    bool has_active = false;
    bool finished = false;
    CloudflareSolution solution;
    std::string pending_url;
    std::string pending_method;
    std::string site_origin;

    void notify_safe(const std::wstring& message) {
        if (!notify || message.empty()) return;
        try {
            notify(message);
        } catch (...) {
        }
    }

    bool is_current(uint64_t id) {
        std::lock_guard<std::mutex> lock(mutex);
        return !closing.load() && has_active && !finished && active_id == id;
    }

    void stop_timers_ui() {
        try {
            if (poll_timer) {
                poll_timer.Stop();
                poll_timer = nullptr;
            }
        } catch (...) {
            poll_timer = nullptr;
        }
        try {
            if (hidden_timer) {
                hidden_timer.Stop();
                hidden_timer = nullptr;
            }
        } catch (...) {
            hidden_timer = nullptr;
        }
        try {
            if (visible_timer) {
                visible_timer.Stop();
                visible_timer = nullptr;
            }
        } catch (...) {
            visible_timer = nullptr;
        }
    }

    void on_window_size(int width, int height) {
        if (!controller || torn_down) return;
        try {
            if (width < 1) width = 1;
            if (height < 1) height = 1;
            controller.Bounds(winrt::Windows::Foundation::Rect{
                0.f, 0.f, static_cast<float>(width), static_cast<float>(height)});
        } catch (...) {
        }
    }

    void set_visible_ui(bool show) {
        if (!hwnd || torn_down) return;
        visible = show;
        if (show) {
            HMONITOR monitor =
                MonitorFromWindow(owner_hwnd ? static_cast<HWND>(owner_hwnd) : hwnd, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            RECT work{0, 0, 1280, 800};
            if (monitor && GetMonitorInfoW(monitor, &mi)) work = mi.rcWork;
            const int max_w = std::max(360, static_cast<int>(work.right - work.left) - 40);
            const int max_h = std::max(480, static_cast<int>(work.bottom - work.top) - 40);
            const int width = std::min(640, max_w);
            const int height = std::min(760, max_h);
            const int x = work.left + ((work.right - work.left) - width) / 2;
            const int y = work.top + ((work.bottom - work.top) - height) / 2;
            SetWindowPos(hwnd, HWND_TOP, x, y, width, height, SWP_SHOWWINDOW);
            ShowWindow(hwnd, SW_SHOW);
            SetForegroundWindow(hwnd);
        } else {
            ShowWindow(hwnd, SW_HIDE);
            SetWindowPos(hwnd, nullptr, -32000, -32000, kHiddenWidth, kHiddenHeight,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }

    void on_window_close() {
        if (torn_down) return;
        uint64_t id = 0;
        bool active = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            active = has_active && !finished;
            id = active_id;
        }
        if (active) {
            fail_challenge_ui(id, L"已取消 Cloudflare 验证。");
        } else {
            set_visible_ui(false);
        }
    }

    void create_window_ui() {
        if (hwnd || torn_down) return;
        static std::once_flag once;
        std::call_once(once, []() {
            WNDCLASSEXW wc{};
            wc.cbSize = sizeof(wc);
            wc.style = CS_HREDRAW | CS_VREDRAW;
            wc.lpfnWndProc = cloudflare_window_proc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            wc.hbrBackground = reinterpret_cast<HBRUSH>(GetStockObject(WHITE_BRUSH));
            wc.lpszClassName = kWindowClass;
            RegisterClassExW(&wc);
        });
        hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, kWindowClass, kWindowTitle, WS_OVERLAPPEDWINDOW,
                               -32000, -32000, kHiddenWidth, kHiddenHeight,
                               static_cast<HWND>(owner_hwnd), nullptr, GetModuleHandleW(nullptr), this);
        if (!hwnd) return;
        RECT rc{};
        if (GetClientRect(hwnd, &rc)) on_window_size(rc.right - rc.left, rc.bottom - rc.top);
    }

    void start_timers_ui(uint64_t id) {
        stop_timers_ui();
        auto weak = weak_from_this();
        try {
            poll_timer = dispatcher.CreateTimer();
            poll_timer.Interval(kPollInterval);
            poll_timer.IsRepeating(true);
            poll_timer.Tick([weak, id](auto&&, auto&&) {
                if (auto self = weak.lock()) self->poll_cookies_async(id);
            });
            poll_timer.Start();

            hidden_timer = dispatcher.CreateTimer();
            hidden_timer.Interval(kHiddenTimeout);
            hidden_timer.IsRepeating(false);
            hidden_timer.Tick([weak, id](auto&&, auto&&) {
                if (auto self = weak.lock()) self->on_hidden_timeout_ui(id);
            });
            hidden_timer.Start();
        } catch (...) {
        }
    }

    void on_hidden_timeout_ui(uint64_t id) {
        if (!is_current(id) || visible) return;
        set_visible_ui(true);
        notify_safe(L"需要人工完成 Cloudflare 验证，请在弹出窗口中操作。");
        auto weak = weak_from_this();
        try {
            if (visible_timer) {
                visible_timer.Stop();
                visible_timer = nullptr;
            }
            visible_timer = dispatcher.CreateTimer();
            visible_timer.Interval(kVisibleTimeout);
            visible_timer.IsRepeating(false);
            visible_timer.Tick([weak, id](auto&&, auto&&) {
                if (auto self = weak.lock())
                    self->fail_challenge_ui(id, L"Cloudflare 验证超时，请稍后重试。");
            });
            visible_timer.Start();
        } catch (...) {
        }
    }

    winrt::fire_and_forget poll_cookies_async(uint64_t id) {
        auto keep = shared_from_this();
        if (closing.load() || !webview_ready || poll_in_flight) co_return;
        poll_in_flight = true;
        struct Guard {
            bool& flag;
            ~Guard() { flag = false; }
        } guard{poll_in_flight};
        try {
            std::string origin;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (closing.load() || !has_active || finished || active_id != id) co_return;
                origin = site_origin;
            }
            auto manager = core.CookieManager();
            std::vector<wvc::CoreWebView2Cookie> collected;
            // GetCookiesAsync takes a full URI (not a path) and only returns the cookies applicable
            // to it, so probe a few of the site's paths and merge the results.
            for (const char* path : {"/", "/login", "/member"}) {
                try {
                    auto list = co_await manager.GetCookiesAsync(hs(origin + path));
                    for (auto const& cookie : list) collected.push_back(cookie);
                } catch (...) {
                }
            }
            if (closing.load() || !is_current(id)) co_return;
            std::vector<CookieInput> merged;
            bool has_clearance = false;
            for (auto const& cookie : collected) {
                CookieInput input;
                input.name = winrt::to_string(cookie.Name());
                input.value = winrt::to_string(cookie.Value());
                input.domain = winrt::to_string(cookie.Domain());
                input.path = winrt::to_string(cookie.Path());
                if (input.path.empty()) input.path = "/";
                input.secure = cookie.IsSecure();
                input.http_only = cookie.IsHttpOnly();
                const double expires = cookie.Expires();
                input.expires = (cookie.IsSession() || expires <= 0.0 || expires > 4.0e12)
                                    ? 0LL
                                    : static_cast<long long>(expires);
                auto existing = std::find_if(merged.begin(), merged.end(), [&](const CookieInput& c) {
                    return c.name == input.name && c.domain == input.domain && c.path == input.path;
                });
                if (existing != merged.end()) {
                    *existing = input;
                } else {
                    merged.push_back(std::move(input));
                }
                if (cookie.Name() == L"cf_clearance") {
                    has_clearance = true;
                }
            }
            if (!has_clearance || merged.empty()) co_return;

            CloudflareSolution sol;
            std::string ua;
            try {
                ua = winrt::to_string(core.Settings().UserAgent());
            } catch (...) {
            }
            if (ua.empty()) ua = user_agent_string();
            sol.cookies = std::move(merged);
            sol.user_agent = ua;
            complete_challenge_ui(id, std::move(sol));
        } catch (...) {
        }
    }

    void cleanup_ui(uint64_t id) {
        if (closing.load() || torn_down) return;
        uint64_t current = 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            current = active_id;
        }
        if (current != id) return;
        stop_timers_ui();
        set_visible_ui(false);
    }

    void complete_challenge_ui(uint64_t id, CloudflareSolution sol) {
        if (!is_current(id)) return;
        stop_timers_ui();
        set_visible_ui(false);
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (closing.load() || !has_active || finished || active_id != id) return;
            finished = true;
            solution = std::move(sol);
        }
        notify_safe(L"Cloudflare 验证已通过，正在继续…");
        cv.notify_all();
    }

    void fail_challenge_ui(uint64_t id, const std::wstring& message) {
        if (closing.load() || torn_down) return;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!has_active || finished || active_id != id) return;
        }
        stop_timers_ui();
        set_visible_ui(false);
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (closing.load() || !has_active || finished || active_id != id) return;
            finished = true;
            solution = CloudflareSolution{};
        }
        notify_safe(message);
        cv.notify_all();
    }

    void on_navigation_completed_ui() {
        uint64_t id = 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!has_active || finished) return;
            id = active_id;
        }
        poll_cookies_async(id);
    }

    void on_process_failed_ui() {
        uint64_t id = 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!has_active || finished) return;
            id = active_id;
        }
        fail_challenge_ui(id, L"后台验证组件异常退出，请稍后重试。");
    }

    void begin_navigation_ui(uint64_t id) {
        if (!core || !is_current(id)) return;
        std::string url, method, origin;
        {
            std::lock_guard<std::mutex> lock(mutex);
            url = pending_url;
            method = pending_method;
            origin = site_origin;
        }
        std::string upper = method;
        for (char& ch : upper) {
            if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
        }
        std::string target = origin + "/";
        if ((upper == "GET" || upper == "HEAD") && !url.empty()) target = url;
        try {
            core.CookieManager().DeleteCookies(L"cf_clearance", hs(origin + "/"));
        } catch (...) {
        }
        set_visible_ui(false);
        try {
            core.Navigate(hs(target));
        } catch (...) {
            fail_challenge_ui(id, L"无法打开验证页面，请稍后重试。");
            return;
        }
        start_timers_ui(id);
    }

    winrt::fire_and_forget initialize_webview_async(uint64_t id) {
        auto self = shared_from_this();
        try {
            if (closing.load() || !hwnd) co_return;
            wvc::CoreWebView2EnvironmentOptions options;
            options.AdditionalBrowserArguments(winrt::hstring(webview2_additional_browser_arguments()));
            auto environment =
                co_await wvc::CoreWebView2Environment::CreateWithOptionsAsync(
                    winrt::hstring{}, winrt::hstring(webview2_user_data_folder(data_dir)), options);
            if (closing.load()) co_return;
            auto controller = co_await environment.CreateCoreWebView2ControllerAsync(
                wvc::CoreWebView2ControllerWindowReference::CreateFromWindowHandle(
                    reinterpret_cast<uint64_t>(hwnd)));
            if (closing.load()) {
                try {
                    controller.Close();
                } catch (...) {
                }
                co_return;
            }
            this->environment = environment;
            this->controller = controller;
            RECT rc{};
            GetClientRect(hwnd, &rc);
            controller.Bounds(winrt::Windows::Foundation::Rect{
                0.f, 0.f, static_cast<float>(std::max<LONG>(1, rc.right - rc.left)),
                static_cast<float>(std::max<LONG>(1, rc.bottom - rc.top))});
            controller.IsVisible(true);
            core = controller.CoreWebView2();
            if (!core) {
                init_in_flight = false;
                fail_challenge_ui(id, L"后台验证组件初始化失败，请稍后重试。");
                co_return;
            }
            try {
                core.Settings().IsScriptEnabled(true);
            } catch (...) {
            }
            auto weak = weak_from_this();
            core.NavigationCompleted(
                [weak](wvc::CoreWebView2 const&, wvc::CoreWebView2NavigationCompletedEventArgs const&) {
                    if (auto self = weak.lock()) {
                        if (!self->closing.load()) self->on_navigation_completed_ui();
                    }
                });
            core.ProcessFailed([weak](wvc::CoreWebView2 const&, wvc::CoreWebView2ProcessFailedEventArgs const&) {
                if (auto self = weak.lock()) {
                    if (!self->closing.load()) self->on_process_failed_ui();
                }
            });
            webview_ready = true;
            init_in_flight = false;
            if (is_current(id)) begin_navigation_ui(id);
        } catch (...) {
            init_in_flight = false;
            fail_challenge_ui(
                id, L"后台验证组件初始化失败，请确认已安装 Microsoft Edge WebView2 Runtime 后重试。");
        }
    }

    void start_challenge_ui(uint64_t id) {
        if (closing.load()) return;
        if (!is_current(id)) return;
        notify_safe(L"检测到 Cloudflare 验证，正在后台自动处理…");
        if (!hwnd) create_window_ui();
        if (!hwnd) {
            fail_challenge_ui(id, L"无法创建后台验证窗口。");
            return;
        }
        if (webview_ready) {
            begin_navigation_ui(id);
        } else if (!init_in_flight) {
            init_in_flight = true;
            initialize_webview_async(id);
        }
    }

    void teardown_ui() {
        if (torn_down) return;
        torn_down = true;
        stop_timers_ui();
        try {
            if (controller) controller.Close();
        } catch (...) {
        }
        controller = nullptr;
        core = nullptr;
        environment = nullptr;
        webview_ready = false;
        if (hwnd) {
            DestroyWindow(hwnd);
            hwnd = nullptr;
        }
    }

    CloudflareSolution solve(const std::string& url, const std::string& method) {
        std::lock_guard<std::mutex> solve_lock(solve_mutex);
        if (closing.load()) return {};
        const std::string origin = origin_of(url);
        if (origin.empty()) return {};
        uint64_t id = 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (closing.load()) return {};
            id = ++next_id;
            active_id = id;
            has_active = true;
            finished = false;
            solution = CloudflareSolution{};
            pending_url = url;
            pending_method = method;
            site_origin = origin;
        }
        auto self = shared_from_this();
        bool posted = false;
        try {
            posted = dispatcher && dispatcher.TryEnqueue([self, id]() { self->start_challenge_ui(id); });
        } catch (...) {
            posted = false;
        }
        if (!posted) {
            std::lock_guard<std::mutex> lock(mutex);
            if (active_id == id) {
                finished = true;
                has_active = false;
                solution = CloudflareSolution{};
            }
            return {};
        }
        CloudflareSolution result;
        {
            std::unique_lock<std::mutex> lock(mutex);
            cv.wait_for(lock, kSolveTimeout, [this]() { return finished || closing.load(); });
            if (closing.load()) {
                result = CloudflareSolution{};
                has_active = false;
            } else if (!finished) {
                result = CloudflareSolution{};
            } else {
                result = std::move(solution);
                solution = CloudflareSolution{};
            }
            has_active = false;
        }
        try {
            if (dispatcher) dispatcher.TryEnqueue([self, id]() { self->cleanup_ui(id); });
        } catch (...) {
        }
        return result;
    }

    void shutdown() {
        closing.store(true);
        cv.notify_all();
        if (GetCurrentThreadId() == ui_thread_id) {
            teardown_ui();
        } else if (dispatcher) {
            auto self = shared_from_this();
            try {
                dispatcher.TryEnqueue([self]() { self->teardown_ui(); });
            } catch (...) {
            }
        }
    }
};

LRESULT CALLBACK cloudflare_window_proc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
        case WM_NCCREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            break;
        }
        case WM_SIZE: {
            auto* self =
                reinterpret_cast<CloudflareBypass::Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
            if (self) self->on_window_size(LOWORD(lParam), HIWORD(lParam));
            break;
        }
        case WM_CLOSE: {
            auto* self =
                reinterpret_cast<CloudflareBypass::Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
            if (self) self->on_window_close();
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        default:
            break;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

CloudflareBypass::CloudflareBypass(std::string data_dir, void* owner_hwnd,
                                   std::function<void(const std::wstring&)> notify)
    : impl_(std::make_shared<Impl>()) {
    impl_->data_dir = std::move(data_dir);
    impl_->owner_hwnd = owner_hwnd;
    impl_->notify = std::move(notify);
    impl_->ui_thread_id = GetCurrentThreadId();
    impl_->dispatcher = winrt::Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
}

CloudflareBypass::~CloudflareBypass() {
    if (impl_) impl_->shutdown();
}

CloudflareSolution CloudflareBypass::solve(const std::string& url, const std::string& method) {
    return impl_ ? impl_->solve(url, method) : CloudflareSolution{};
}

void CloudflareBypass::set_visible(bool visible) {
    if (impl_) impl_->set_visible_ui(visible);
}

void CloudflareBypass::shutdown() {
    if (impl_) impl_->shutdown();
}

}  // namespace hanime::ui
