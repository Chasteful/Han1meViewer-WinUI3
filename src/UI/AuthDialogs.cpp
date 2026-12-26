#include "pch.h"
#include "AuthDialogs.h"
#include "AppContext.h"
#include "Ui.h"
#include "hanime/Error.h"
#include "hanime/Service.h"
#include "hanime/CookieImport.h"
#include <filesystem>

// WinUI 3 authentication surfaces:
//  * show_login_dialog    - ContentDialog for importing cookies (with shortcuts to the web flows).
//  * show_web_login       - separate WinUI 3 Window hosting the site login page in WebView2 and
//                           importing the resulting cookies into the application cookie jar.
//  * show_verify          - same WebView2 host, used to pass a Cloudflare challenge and import
//                           the fresh cf_clearance (and any session) cookies.
//  * logout_with_web_cleanup - confirm, then clear the native cookie jar (keeps cf_clearance) and
//                           close any open auth windows.
//
// Blocking service calls always run on detached std::thread workers; UI updates are marshalled back
// with ui::ui_post. Callbacks (Done) are invoked at most once, on the UI thread.
//
// Known limitation: the shared WebView2 profile's own cookie store is not wiped by logout (dropping
// WebView2 browsing data requires an extra hidden WebView2 host and is intentionally out of scope
// here). The native cookie jar is cleared and the server-side session is invalidated by logout(),
// and any auth windows are closed so a stale logged-in page is not left on screen.

namespace hanime::ui::auth {
namespace {

using winrt::Microsoft::UI::Xaml::Controls::Border;
using winrt::Microsoft::UI::Xaml::Controls::Button;
using winrt::Microsoft::UI::Xaml::Controls::ContentDialog;
using winrt::Microsoft::UI::Xaml::Controls::ContentDialogButton;
using winrt::Microsoft::UI::Xaml::Controls::ContentDialogButtonClickEventArgs;
using winrt::Microsoft::UI::Xaml::Controls::ContentDialogResult;
using winrt::Microsoft::UI::Xaml::Controls::Grid;
using winrt::Microsoft::UI::Xaml::Controls::ProgressRing;
using winrt::Microsoft::UI::Xaml::Controls::StackPanel;
using winrt::Microsoft::UI::Xaml::Controls::TextBlock;
using winrt::Microsoft::UI::Xaml::Controls::TextBox;
using winrt::Microsoft::UI::Xaml::Controls::WebView2;
using winrt::Microsoft::UI::Xaml::Controls::Orientation;
using winrt::Microsoft::UI::Xaml::CornerRadius;
using winrt::Microsoft::UI::Xaml::ElementTheme;
using winrt::Microsoft::UI::Xaml::GridLength;
using winrt::Microsoft::UI::Xaml::GridUnitType;
using winrt::Microsoft::UI::Xaml::HorizontalAlignment;
using winrt::Microsoft::UI::Xaml::RoutedEventArgs;
using winrt::Microsoft::UI::Xaml::TextAlignment;
using winrt::Microsoft::UI::Xaml::TextWrapping;
using winrt::Microsoft::UI::Xaml::Thickness;
using winrt::Microsoft::UI::Xaml::VerticalAlignment;
using winrt::Microsoft::UI::Xaml::Visibility;
using winrt::Microsoft::UI::Xaml::Window;
using winrt::Microsoft::UI::Xaml::WindowEventArgs;
using winrt::Microsoft::UI::Xaml::XamlRoot;
using winrt::Microsoft::UI::Xaml::Controls::ColumnDefinition;
using winrt::Microsoft::UI::Xaml::Controls::RowDefinition;

namespace wvc = winrt::Microsoft::Web::WebView2::Core;

// ---------------------------------------------------------------------------------------------
// Small shared helpers
// ---------------------------------------------------------------------------------------------

// Invokes the callback exactly once: moves it out of the slot first and swallows exceptions.
void invoke_done(Done& done, bool changed) noexcept {
    Done callback = std::move(done);
    done = nullptr;
    if (!callback) return;
    try {
        callback(changed);
    } catch (...) {
    }
}

void toast_safe(std::wstring const& message) noexcept {
    try {
        ui::host().show_toast(message);
    } catch (...) {
    }
}

winrt::hstring hs_w(std::wstring const& text) { return winrt::hstring(text.c_str()); }

std::wstring wstring_from_hstring(winrt::hstring const& text) {
    return std::wstring(text.c_str(), text.size());
}

// Defined in the WebView2 section below; the cookie dialog hands off to it for web login/verify.
void open_web_window(bool verify, Done done);

// ---------------------------------------------------------------------------------------------
// Cookie login dialog
// ---------------------------------------------------------------------------------------------

struct LoginDialogState {
    ContentDialog dialog{nullptr};
    TextBox cookie_box{nullptr};
    TextBlock status_text{nullptr};
    ProgressRing progress{nullptr};
    Button verify_button{nullptr};
    Done done;
    bool busy = false;           // a cookie import worker is in flight
    bool completed = false;      // Done has been invoked, or handed off to a web window
    bool dialog_closed = false;  // ShowAsync() completed (dialog no longer on screen)
};

void clear_login_ui(LoginDialogState& state) {
    // Break the state -> dialog -> event-handler -> state reference cycle once the dialog is gone.
    state.dialog = nullptr;
    state.cookie_box = nullptr;
    state.status_text = nullptr;
    state.progress = nullptr;
    state.verify_button = nullptr;
}

void set_login_status(LoginDialogState& state, std::wstring const& message, bool error) {
    if (!state.status_text) return;
    try {
        state.status_text.Text(hs_w(message));
        state.status_text.Foreground(ui::brush(error ? ui::palette().danger : ui::palette().text_muted));
    } catch (...) {
    }
}

void set_login_busy(LoginDialogState& state, bool busy) {
    state.busy = busy;
    try {
        if (state.cookie_box) state.cookie_box.IsEnabled(!busy);
    } catch (...) {
    }
    try {
        if (state.verify_button) state.verify_button.IsEnabled(!busy);
    } catch (...) {
    }
    // ContentDialog has no IsCloseButtonEnabled: the close (取消) path stays available. If the
    // user closes the dialog while a request is in flight, its result finishes Done exactly once.
    try {
        if (state.dialog) state.dialog.IsPrimaryButtonEnabled(!busy);
    } catch (...) {
    }
    try {
        if (state.dialog) state.dialog.IsSecondaryButtonEnabled(!busy);
    } catch (...) {
    }
    try {
        if (state.progress) {
            state.progress.IsActive(busy);
            state.progress.Visibility(busy ? Visibility::Visible : Visibility::Collapsed);
        }
    } catch (...) {
    }
}

// Called on the UI thread when the cookie import worker has finished.
void login_finished(std::shared_ptr<LoginDialogState> state, bool ok, std::wstring message, std::wstring username) {
    if (!state || state->completed) return;
    if (ok) {
        state->busy = false;
        state->completed = true;
        toast_safe(username.empty() ? std::wstring(L"Cookies 已导入") : (L"欢迎回来，" + username));
        if (!state->dialog_closed) {
            try {
                if (state->dialog) state->dialog.Hide();
            } catch (...) {
            }
        }
        invoke_done(state->done, true);
        if (state->dialog_closed) clear_login_ui(*state);
        return;
    }
    if (state->dialog_closed) {
        // The user dismissed the dialog while the request was in flight. Report completion now
        // (there is no dialog left to show the error in) so that Done still fires exactly once.
        state->busy = false;
        state->completed = true;
        invoke_done(state->done, false);
        clear_login_ui(*state);
        return;
    }
    set_login_busy(*state, false);
    set_login_status(*state, message.empty() ? std::wstring(L"Cookies 导入失败，请检查后重试。") : message, true);
}

void begin_login_attempt(std::shared_ptr<LoginDialogState> const& state) {
    if (!state || state->completed || state->busy || state->dialog_closed) return;
    const std::string raw = state->cookie_box ? ui::utf8(wstring_from_hstring(state->cookie_box.Text())) : std::string();
    std::vector<hanime::CookieInput> cookies = hanime::parse_cookie_import(raw);
    if (cookies.empty()) {
        set_login_status(*state, raw.empty() || raw.find_first_not_of(" \t\r\n") == std::string::npos
                                      ? L"请粘贴 Cookies，例如 hanime1_session=...; cf_clearance=..."
                                      : L"未找到有效的 Cookies，请检查格式后重试。",
                         true);
        try {
            if (state->cookie_box) state->cookie_box.Focus(winrt::Microsoft::UI::Xaml::FocusState::Programmatic);
        } catch (...) {
        }
        return;
    }

    set_login_busy(*state, true);
    set_login_status(*state, L"正在导入并校验 Cookies，请稍候…", false);

    std::thread([state, cookies = std::move(cookies)]() {
        bool ok = false;
        std::wstring message;
        std::wstring username;
        try {
            (void)ui::host().services().login_with_cookies(cookies);
            // login_with_cookies() falls back to the cached session on failure for the WebView
            // flow. Manually pasted cookies must be verified with a fresh session check.
            const hanime::SessionInfo session = ui::host().services().refresh_session();
            if (session.logged_in) {
                ok = true;
                if (session.username && !session.username->empty()) username = ui::wstr(*session.username);
            } else {
                message = L"Cookies 已导入，但未检测到登录状态。请确认 Cookies 来自已登录的浏览器且未过期。";
            }
        } catch (hanime::AppError const& error) {
            message = ui::wstr(error.message());
            if (error.code() == "auth") {
                message = L"未能通过 Cookies 登录，请确认 Cookies 完整且未过期。";
            }
        } catch (std::exception const& error) {
            message = L"Cookies 导入失败：" + ui::wstr(error.what());
        } catch (...) {
            message = L"Cookies 导入失败，请稍后重试。";
        }
        try {
            ui::ui_post([state, ok, message, username]() { login_finished(state, ok, message, username); });
        } catch (...) {
        }
    }).detach();
}

void show_login_dialog_impl(XamlRoot const& root, Done done) {
    if (!root) {
        toast_safe(L"登录窗口正在初始化，请稍后再试。");
        invoke_done(done, false);
        return;
    }

    auto state = std::make_shared<LoginDialogState>();
    try {
        ContentDialog dialog;
        dialog.XamlRoot(root);
        dialog.Title(winrt::box_value(winrt::hstring(L"登录 Hanime1")));
        dialog.PrimaryButtonText(L"导入Cookies");
        dialog.SecondaryButtonText(L"网页登录");
        dialog.CloseButtonText(L"取消");
        dialog.DefaultButton(ContentDialogButton::Primary);

        // Fluent layout: the native ContentDialog supplies the 24 px dialog padding and the single
        // accent (Primary) action; inner rhythm is 16 px between field groups, with an 8 px corner
        // radius on every control.
        StackPanel panel;
        panel.Width(400);
        panel.Spacing(0);

        TextBlock intro = ui::text("登录后可同步收藏、稍后观看、播放列表与观看记录。", 14.0, false, true);
        intro.TextWrapping(TextWrapping::Wrap);
        ui::set_margin(intro, 0, 0, 0, 16);
        panel.Children().Append(intro);

        TextBlock cookie_label = ui::text("Cookies", 13.0, true, false);
        ui::set_margin(cookie_label, 0, 0, 0, 6);
        panel.Children().Append(cookie_label);

        TextBox cookie_box;
        cookie_box.PlaceholderText(L"粘贴 Cookies（name=value; ...）或 JSON 导出");
        cookie_box.AcceptsReturn(true);
        cookie_box.TextWrapping(TextWrapping::Wrap);
        cookie_box.IsSpellCheckEnabled(false);
        cookie_box.CornerRadius(CornerRadius{8, 8, 8, 8});
        cookie_box.MinHeight(112);
        cookie_box.MaxHeight(190);
        ui::set_margin(cookie_box, 0, 0, 0, 12);
        panel.Children().Append(cookie_box);

        StackPanel status_row;
        status_row.Orientation(Orientation::Horizontal);
        status_row.Spacing(8);
        status_row.MinHeight(20);
        ui::set_margin(status_row, 0, 0, 0, 10);
        ProgressRing progress = ui::spinner(16.0);
        progress.IsActive(false);
        progress.Visibility(Visibility::Collapsed);
        progress.VerticalAlignment(VerticalAlignment::Center);
        TextBlock status_text = ui::text("", 12.5, false, true);
        status_text.TextWrapping(TextWrapping::Wrap);
        status_text.MaxWidth(376);
        status_text.VerticalAlignment(VerticalAlignment::Center);
        status_row.Children().Append(progress);
        status_row.Children().Append(status_text);
        panel.Children().Append(status_row);

        Button verify_button = ui::ghost_button("遇到 Cloudflare 验证？", 13.0);
        verify_button.HorizontalAlignment(HorizontalAlignment::Left);
        verify_button.Padding(Thickness{0, 4, 0, 4});
        ui::set_margin(verify_button, 0, 4, 0, 0);
        panel.Children().Append(verify_button);

        TextBlock hint = ui::text(
            "支持粘贴浏览器请求头中的 Cookie，或 Cookie-Editor、EditThisCookie 导出的 JSON。Cookies 仅保存在本机。\n"
            "网页登录支持第三方登录与注册新账号，登录成功后会自动导入。",
            12.0, false, true);
        hint.TextWrapping(TextWrapping::Wrap);
        ui::set_margin(hint, 0, 12, 0, 0);
        panel.Children().Append(hint);

        dialog.Content(panel);

        state->dialog = dialog;
        state->cookie_box = cookie_box;
        state->status_text = status_text;
        state->progress = progress;
        state->verify_button = verify_button;
        state->done = done;

        dialog.PrimaryButtonClick([state](ContentDialog const&, ContentDialogButtonClickEventArgs const& args) {
            // Always keep the dialog open here: we close it ourselves (Hide) only after success.
            args.Cancel(true);
            try {
                begin_login_attempt(state);
            } catch (...) {
                if (!state->completed && !state->dialog_closed) {
                    set_login_busy(*state, false);
                    set_login_status(*state, L"Cookies 导入失败，请稍后重试。", true);
                }
            }
        });

        dialog.SecondaryButtonClick([state](ContentDialog const&, ContentDialogButtonClickEventArgs const& args) {
            args.Cancel(true);
            if (state->completed || state->busy) return;
            state->completed = true;
            Done outer = std::move(state->done);
            state->done = nullptr;
            try {
                if (state->dialog) state->dialog.Hide();
            } catch (...) {
            }
            open_web_window(false, std::move(outer));
        });

        ui::on_click(verify_button, [state]() {
            if (state->completed || state->busy) return;
            state->completed = true;
            Done outer = std::move(state->done);
            state->done = nullptr;
            try {
                if (state->dialog) state->dialog.Hide();
            } catch (...) {
            }
            open_web_window(true, std::move(outer));
        });

        dialog.ShowAsync().Completed(
            [state](winrt::Windows::Foundation::IAsyncOperation<ContentDialogResult> const&,
                    winrt::Windows::Foundation::AsyncStatus const) {
                state->dialog_closed = true;
                if (!state->completed) {
                    if (state->busy) {
                        // A worker is still running: login_finished() will complete Done later.
                        return;
                    }
                    state->completed = true;
                    invoke_done(state->done, false);
                }
                clear_login_ui(*state);
            });
    } catch (winrt::hresult_error const& error) {
        toast_safe(L"无法打开登录窗口：" + std::wstring(error.message().c_str()));
        invoke_done(state->done ? state->done : done, false);
        clear_login_ui(*state);
    } catch (...) {
        toast_safe(L"无法打开登录窗口，请稍后重试。");
        invoke_done(state->done ? state->done : done, false);
        clear_login_ui(*state);
    }
}

// ---------------------------------------------------------------------------------------------
// WebView2 login / verification window
// ---------------------------------------------------------------------------------------------

struct WebAuthState {
    Window window{nullptr};
    WebView2 webview{nullptr};
    TextBlock status_text{nullptr};
    Button import_button{nullptr};
    Button cancel_button{nullptr};
    Done done;
    bool verify = false;
    std::string base_url;
    std::string page_url;
    bool ready = false;        // CoreWebView2 is initialized and navigation has been requested
    bool importing = false;    // cookie read / cookie import in flight
    bool init_started = false; // Loaded handler already kicked off EnsureCoreWebView2Async
    bool finished = false;     // Done has been invoked, or result is pending a worker
    bool closed = false;       // the Window has closed
};

std::mutex g_web_mutex;
std::vector<std::shared_ptr<WebAuthState>> g_web_windows;

void register_web_window(std::shared_ptr<WebAuthState> const& state) {
    std::lock_guard<std::mutex> lock(g_web_mutex);
    g_web_windows.push_back(state);
}

void unregister_web_window(WebAuthState* raw) {
    std::shared_ptr<WebAuthState> removed;
    {
        std::lock_guard<std::mutex> lock(g_web_mutex);
        for (auto it = g_web_windows.begin(); it != g_web_windows.end(); ++it) {
            if (it->get() == raw) {
                removed = *it;
                g_web_windows.erase(it);
                break;
            }
        }
    }
    // `removed` is released here, outside the lock.
}

// Closes any login/verification windows still open. Called on the UI thread after logout.
void close_all_web_windows() {
    std::vector<std::shared_ptr<WebAuthState>> copy;
    {
        std::lock_guard<std::mutex> lock(g_web_mutex);
        copy = g_web_windows;
    }
    for (auto& state : copy) {
        if (!state || state->closed) continue;
        try {
            if (state->window) state->window.Close();
        } catch (...) {
        }
    }
}

void set_web_status(WebAuthState& state, std::wstring const& message, bool error) {
    if (!state.status_text) return;
    try {
        state.status_text.Text(hs_w(message));
        state.status_text.Foreground(ui::brush(error ? ui::palette().danger : ui::palette().text_muted));
    } catch (...) {
    }
}

std::wstring web_ready_message(bool verify) {
    return verify ? std::wstring(L"请在页面中完成人机验证，然后点击“完成并导入”。")
                  : std::wstring(L"请在上方页面中完成登录，然后点击“完成并导入”。");
}

// Called on the UI thread when the cookie import worker has finished.
void finish_web_import(std::shared_ptr<WebAuthState> const& state, bool ok, std::wstring const& message,
                       std::wstring const& username) {
    if (!state || state->finished) return;
    state->importing = false;
    if (ok) {
        state->finished = true;
        std::wstring toast;
        if (state->verify) {
            toast = username.empty() ? std::wstring(L"验证成功，可以继续操作了") : (L"验证成功，欢迎回来，" + username);
        } else {
            toast = username.empty() ? std::wstring(L"登录成功") : (L"欢迎回来，" + username);
        }
        toast_safe(toast);
        Done callback = std::move(state->done);
        state->done = nullptr;
        if (!state->closed) {
            try {
                if (state->window) state->window.Close();
            } catch (...) {
            }
        }
        invoke_done(callback, true);
        return;
    }
    if (state->closed) {
        // Window went away while the import was running: just report completion once.
        state->finished = true;
        Done callback = std::move(state->done);
        state->done = nullptr;
        invoke_done(callback, false);
        return;
    }
    try {
        if (state->import_button) state->import_button.IsEnabled(state->ready);
    } catch (...) {
    }
    try {
        if (state->cancel_button) state->cancel_button.IsEnabled(true);
    } catch (...) {
    }
    set_web_status(*state, message.empty() ? std::wstring(L"导入登录状态失败，请稍后重试。") : message, true);
}

void merge_cookie(std::vector<hanime::CookieInput>& cookies, hanime::CookieInput&& cookie) {
    for (auto& existing : cookies) {
        if (existing.name == cookie.name && existing.domain == cookie.domain && existing.path == cookie.path) {
            existing = std::move(cookie);
            return;
        }
    }
    cookies.push_back(std::move(cookie));
}

winrt::fire_and_forget ensure_webview(std::shared_ptr<WebAuthState> state) {
    try {
        if (!state || state->closed || state->finished) co_return;
        WebView2 webview = state->webview;
        if (!webview) co_return;
        // Keep the WebView2 profile (cookies/cache) in the app data directory rather than in a
        // Han1meViewer.exe.WebView2 folder next to the executable. That keeps the release folder
        // clean and lets the app run from a read-only location.
        winrt::hstring user_data_folder;
        try {
            std::filesystem::path folder(ui::wstr(ui::host().services().data_dir()));
            if (!folder.empty()) {
                std::error_code ec;
                folder = std::filesystem::absolute(folder, ec);
                folder /= L"WebView2";
                std::filesystem::create_directories(folder, ec);
                user_data_folder = winrt::hstring(folder.wstring());
            }
        } catch (...) {
            user_data_folder = winrt::hstring{};
        }
        wvc::CoreWebView2EnvironmentOptions options;
        auto environment = co_await wvc::CoreWebView2Environment::CreateWithOptionsAsync(
            winrt::hstring{}, user_data_folder, options);
        co_await webview.EnsureCoreWebView2Async(environment);
        if (!state || state->closed || state->finished) co_return;
        auto core = webview.CoreWebView2();
        if (!core) {
            set_web_status(*state, L"内嵌浏览器初始化失败，请确认已安装 Microsoft Edge WebView2 Runtime 后重试。", true);
            co_return;
        }
        try {
            core.Settings().IsScriptEnabled(true);
        } catch (...) {
        }
        state->ready = true;
        try {
            if (state->import_button) state->import_button.IsEnabled(true);
        } catch (...) {
        }
        set_web_status(*state, L"正在加载页面…", false);
        core.Navigate(ui::hs(state->page_url));
    } catch (winrt::hresult_error const& error) {
        if (state && !state->closed && !state->finished) {
            set_web_status(*state,
                           L"内嵌浏览器初始化失败：" + std::wstring(error.message().c_str()) +
                               L"。请确认已安装 Microsoft Edge WebView2 Runtime 后重试。",
                           true);
        }
    } catch (...) {
        if (state && !state->closed && !state->finished) {
            set_web_status(*state, L"内嵌浏览器初始化失败，请关闭窗口后重试。", true);
        }
    }
}

winrt::fire_and_forget read_and_import_cookies(std::shared_ptr<WebAuthState> state) {
    std::vector<hanime::CookieInput> cookies;
    std::wstring error;
    bool ok = false;
    try {
        if (!state || state->closed || state->finished) co_return;
        WebView2 webview = state->webview;
        wvc::CoreWebView2 core{nullptr};
        if (webview) core = webview.CoreWebView2();
        if (!core) {
            error = L"网页尚未准备就绪，请稍后重试。";
        } else {
            auto manager = core.CookieManager();
            // GetCookiesAsync(uri) only returns cookies applicable to that URI, so probe a few of
            // the site's paths (auth cookies live on "/") and merge the results.
            std::vector<std::string> uris;
            uris.push_back(state->base_url + "/");
            uris.push_back(state->base_url + "/login");
            uris.push_back(state->base_url + "/member");
            for (auto const& uri : uris) {
                auto list = co_await manager.GetCookiesAsync(ui::hs(uri));
                for (auto const& cookie : list) {
                    hanime::CookieInput item;
                    item.name = ui::us(cookie.Name());
                    if (item.name.empty()) continue;
                    item.value = ui::us(cookie.Value());
                    item.domain = ui::us(cookie.Domain());
                    item.path = ui::us(cookie.Path());
                    if (item.path.empty()) item.path = "/";
                    item.secure = cookie.IsSecure();
                    item.http_only = cookie.IsHttpOnly();
                    double expires = 0.0;
                    try {
                        expires = cookie.Expires();
                    } catch (...) {
                        expires = 0.0;
                    }
                    // Session cookies carry no meaningful expiry (WebView2 reports a sentinel);
                    // represent them as 0 (session cookie) in the application's cookie jar.
                    if (cookie.IsSession() || !(expires > 0.0) || expires > 4.0e12) {
                        item.expires = 0;
                    } else {
                        item.expires = static_cast<std::int64_t>(expires);
                    }
                    merge_cookie(cookies, std::move(item));
                }
            }
            ok = true;
        }
    } catch (winrt::hresult_error const& e) {
        error = L"读取网页登录状态失败：" + std::wstring(e.message().c_str());
    } catch (std::exception const& e) {
        error = L"读取网页登录状态失败：" + ui::wstr(e.what());
    } catch (...) {
        error = L"读取网页登录状态失败，请稍后重试。";
    }

    if (!ok) {
        const std::wstring message = error.empty() ? std::wstring(L"读取网页登录状态失败，请稍后重试。") : error;
        try {
            ui::ui_post([state, message]() { finish_web_import(state, false, message, std::wstring()); });
        } catch (...) {
        }
        co_return;
    }

    const bool verify = state->verify;
    try {
        std::thread([state, cookies = std::move(cookies), verify]() {
            bool success = false;
            std::wstring message;
            std::wstring username;
            try {
                hanime::AppServices& services = ui::host().services();
                if (verify) {
                    // Import first so the fresh cf_clearance (and any session cookies) are captured,
                    // then force a fresh session check: login_with_cookies() swallows refresh errors
                    // and would fall back to the cached session, which cannot tell us whether the
                    // challenge was actually passed.
                    services.login_with_cookies(cookies);
                    const hanime::SessionInfo session = services.refresh_session();
                    success = true;
                    if (session.logged_in && session.username && !session.username->empty()) {
                        username = ui::wstr(*session.username);
                    }
                } else {
                    const hanime::SessionInfo session = services.login_with_cookies(cookies);
                    if (session.logged_in) {
                        success = true;
                        if (session.username && !session.username->empty()) username = ui::wstr(*session.username);
                    } else {
                        message = L"登录未完成，请在页面中完成登录后重试。";
                    }
                }
            } catch (hanime::AppError const& e) {
                message = ui::wstr(e.message());
            } catch (std::exception const& e) {
                message = L"导入登录状态失败：" + ui::wstr(e.what());
            } catch (...) {
                message = L"导入登录状态失败，请稍后重试。";
            }
            try {
                ui::ui_post([state, success, message, username]() {
                    finish_web_import(state, success, message, username);
                });
            } catch (...) {
            }
        }).detach();
    } catch (std::exception const& e) {
        finish_web_import(state, false, L"导入登录状态失败：" + ui::wstr(e.what()), std::wstring());
    } catch (...) {
        finish_web_import(state, false, L"导入登录状态失败，请稍后重试。", std::wstring());
    }
    co_return;
}

void begin_web_import(std::shared_ptr<WebAuthState> const& state) {
    if (!state || state->finished || state->closed || state->importing || !state->ready) return;
    state->importing = true;
    try {
        if (state->import_button) state->import_button.IsEnabled(false);
    } catch (...) {
    }
    try {
        if (state->cancel_button) state->cancel_button.IsEnabled(false);
    } catch (...) {
    }
    set_web_status(*state, L"正在读取登录状态，请稍候…", false);
    read_and_import_cookies(state);
}

void open_web_window(bool verify, Done done) {
    std::shared_ptr<WebAuthState> state;
    try {
        std::string base_url;
        try {
            base_url = ui::host().services().base_url();
        } catch (...) {
            base_url.clear();
        }
        if (base_url.empty()) base_url = hanime::kDefaultBaseUrl;
        while (!base_url.empty() && (base_url.back() == '/' || base_url.back() == '\\')) base_url.pop_back();
        if (base_url.empty()) base_url = hanime::kDefaultBaseUrl;

        state = std::make_shared<WebAuthState>();
        state->verify = verify;
        state->done = std::move(done);
        state->base_url = base_url;
        state->page_url = verify ? (base_url + "/") : (base_url + "/login");

        const ui::Palette pal = ui::palette();

        Window window;
        window.Title(winrt::hstring(verify ? L"Cloudflare 验证 - Hanime1" : L"登录 Hanime1"));
        try {
            window.AppWindow().Resize(winrt::Windows::Graphics::SizeInt32{1100, 760});
        } catch (...) {
        }

        Grid root;
        root.Background(ui::brush(pal.bg));
        try {
            root.RequestedTheme(ui::host().is_dark() ? ElementTheme::Dark : ElementTheme::Light);
        } catch (...) {
        }
        RowDefinition header_row;
        header_row.Height(GridLength{0.0, GridUnitType::Auto});
        RowDefinition web_row;
        web_row.Height(GridLength{1.0, GridUnitType::Star});
        root.RowDefinitions().Append(header_row);
        root.RowDefinitions().Append(web_row);

        // Top bar: title + actions + status line.
        Border header;
        header.Background(ui::brush(pal.surface));
        header.BorderBrush(ui::brush(pal.border));
        header.BorderThickness(Thickness{0, 0, 0, 1});
        header.Padding(Thickness{24, 16, 24, 12});
        Grid::SetRow(header, 0);

        StackPanel header_stack;
        header_stack.Spacing(6);

        Grid title_row;
        ColumnDefinition title_col;
        title_col.Width(GridLength{1.0, GridUnitType::Star});
        ColumnDefinition actions_col;
        actions_col.Width(GridLength{0.0, GridUnitType::Auto});
        title_row.ColumnDefinitions().Append(title_col);
        title_row.ColumnDefinitions().Append(actions_col);

        TextBlock title = ui::text(verify ? "Cloudflare 验证" : "网页登录", 20.0, true, false);
        title.VerticalAlignment(VerticalAlignment::Center);
        title_row.Children().Append(title);

        Button import_button = ui::button("完成并导入", true, 13.0);
        import_button.IsEnabled(false);
        Button cancel_button = ui::ghost_button("取消", 13.0);
        StackPanel actions;
        actions.Orientation(Orientation::Horizontal);
        actions.Spacing(8);
        actions.HorizontalAlignment(HorizontalAlignment::Right);
        actions.VerticalAlignment(VerticalAlignment::Center);
        actions.Children().Append(import_button);
        actions.Children().Append(cancel_button);
        Grid::SetColumn(actions, 1);
        title_row.Children().Append(actions);
        header_stack.Children().Append(title_row);

        TextBlock status_text = ui::text("正在准备内嵌浏览器…", 12.5, false, true);
        status_text.TextWrapping(TextWrapping::Wrap);
        header_stack.Children().Append(status_text);

        header.Child(header_stack);
        root.Children().Append(header);

        WebView2 webview;
        webview.HorizontalAlignment(HorizontalAlignment::Stretch);
        webview.VerticalAlignment(VerticalAlignment::Stretch);
        Grid::SetRow(webview, 1);
        root.Children().Append(webview);

        state->window = window;
        state->webview = webview;
        state->status_text = status_text;
        state->import_button = import_button;
        state->cancel_button = cancel_button;

        // Every handler keeps only a weak reference: the registry keeps the state alive while the
        // window is open, so the window <-> handler <-> state graph cannot form a cycle.
        const std::weak_ptr<WebAuthState> weak = state;

        webview.Loaded([weak](winrt::Windows::Foundation::IInspectable const&, RoutedEventArgs const&) {
            auto locked = weak.lock();
            if (!locked || locked->finished || locked->closed || locked->init_started) return;
            locked->init_started = true;
            ensure_webview(locked);
        });

        webview.NavigationCompleted(
            [weak](WebView2 const&, wvc::CoreWebView2NavigationCompletedEventArgs const& args) {
                auto locked = weak.lock();
                if (!locked || locked->finished || locked->closed) return;
                try {
                    if (args.IsSuccess()) {
                        if (locked->ready) set_web_status(*locked, web_ready_message(locked->verify), false);
                        return;
                    }
                    const wvc::CoreWebView2WebErrorStatus error_status = args.WebErrorStatus();
                    if (error_status == wvc::CoreWebView2WebErrorStatus::OperationCanceled) return;
                    set_web_status(*locked,
                                   L"页面加载失败（错误代码 " +
                                       std::to_wstring(static_cast<int>(error_status)) + L"），请检查网络后重试。",
                                   true);
                } catch (...) {
                }
            });

        window.Closed([weak](winrt::Windows::Foundation::IInspectable const& sender, WindowEventArgs const&) {
            auto locked = weak.lock();
            if (!locked) return;
            // Hold the Window for the duration of its own Closed callback.
            auto keep = sender.try_as<Window>();
            (void)keep;
            locked->closed = true;
            locked->ready = false;
            unregister_web_window(locked.get());
            if (locked->finished) return;
            if (locked->importing) {
                // Cookie import is still running: its worker will finish Done (and skip UI work
                // because `closed` is set).
                return;
            }
            locked->finished = true;
            Done callback = std::move(locked->done);
            locked->done = nullptr;
            invoke_done(callback, false);
        });

        ui::on_click(import_button, [weak]() {
            if (auto locked = weak.lock()) begin_web_import(locked);
        });

        ui::on_click(cancel_button, [weak]() {
            auto locked = weak.lock();
            if (!locked || locked->finished) return;
            if (locked->importing) {
                try {
                    if (locked->window) locked->window.Close();
                } catch (...) {
                }
                return;  // Closed handler defers Done until the running import completes
            }
            locked->finished = true;
            Done callback = std::move(locked->done);
            locked->done = nullptr;
            try {
                if (locked->window) locked->window.Close();
            } catch (...) {
            }
            invoke_done(callback, false);
        });

        window.Content(root);
        register_web_window(state);
        window.Activate();
    } catch (winrt::hresult_error const& error) {
        toast_safe((verify ? std::wstring(L"无法打开验证窗口：") : std::wstring(L"无法打开登录窗口：")) +
                   std::wstring(error.message().c_str()));
        Done callback;
        if (state) {
            state->finished = true;
            callback = std::move(state->done);
            state->done = nullptr;
            if (!state->closed) {
                try {
                    if (state->window) state->window.Close();
                } catch (...) {
                }
            }
            unregister_web_window(state.get());
        } else {
            callback = std::move(done);
        }
        invoke_done(callback, false);
    } catch (...) {
        toast_safe(verify ? L"无法打开验证窗口，请稍后重试。" : L"无法打开登录窗口，请稍后重试。");
        Done callback;
        if (state) {
            state->finished = true;
            callback = std::move(state->done);
            state->done = nullptr;
            if (!state->closed) {
                try {
                    if (state->window) state->window.Close();
                } catch (...) {
                }
            }
            unregister_web_window(state.get());
        } else {
            callback = std::move(done);
        }
        invoke_done(callback, false);
    }
}

// ---------------------------------------------------------------------------------------------
// Logout confirmation dialog
// ---------------------------------------------------------------------------------------------

struct LogoutDialogState {
    ContentDialog dialog{nullptr};
    Done done;
};

void logout_with_web_cleanup_impl(XamlRoot const& root, Done done) {
    if (!root) {
        toast_safe(L"退出登录窗口正在初始化，请稍后再试。");
        invoke_done(done, false);
        return;
    }

    auto state = std::make_shared<LogoutDialogState>();
    try {
        ContentDialog dialog;
        dialog.XamlRoot(root);
        dialog.Title(winrt::box_value(winrt::hstring(L"退出登录")));
        dialog.PrimaryButtonText(L"退出登录");
        dialog.CloseButtonText(L"取消");
        dialog.DefaultButton(ContentDialogButton::Close);

        StackPanel panel;
        panel.Width(400);
        panel.Spacing(12);
        TextBlock warning = ui::text("将清除站点登录状态（保留 Cloudflare 验证）。", 14.0, false, false);
        warning.TextWrapping(TextWrapping::Wrap);
        panel.Children().Append(warning);
        TextBlock note = ui::text("同时会关闭已打开的登录/验证窗口。", 12.5, false, true);
        note.TextWrapping(TextWrapping::Wrap);
        panel.Children().Append(note);
        dialog.Content(panel);

        state->dialog = dialog;
        state->done = done;

        dialog.ShowAsync().Completed(
            [state](winrt::Windows::Foundation::IAsyncOperation<ContentDialogResult> const& operation,
                    winrt::Windows::Foundation::AsyncStatus const) {
                ContentDialogResult result = ContentDialogResult::None;
                try {
                    result = operation.GetResults();
                } catch (...) {
                    result = ContentDialogResult::None;
                }
                state->dialog = nullptr;
                Done callback = std::move(state->done);
                state->done = nullptr;
                if (result != ContentDialogResult::Primary) {
                    invoke_done(callback, false);
                    return;
                }
                try {
                    // Capture a copy of the callback: both the success path (posted back to the UI
                    // thread) and the failure paths can then settle Done exactly once.
                    std::thread([callback]() {
                        bool ok = false;
                        std::wstring message;
                        try {
                            ui::host().services().logout();
                            ok = true;
                        } catch (hanime::AppError const& e) {
                            message = ui::wstr(e.message());
                        } catch (std::exception const& e) {
                            message = L"退出登录失败：" + ui::wstr(e.what());
                        } catch (...) {
                            message = L"退出登录失败，请稍后重试。";
                        }
                        try {
                            ui::ui_post([callback, ok, message]() mutable {
                                if (ok) {
                                    close_all_web_windows();
                                    toast_safe(L"已退出登录");
                                } else {
                                    toast_safe(message.empty() ? std::wstring(L"退出登录失败，请稍后重试。") : message);
                                }
                                Done settled = callback;
                                invoke_done(settled, ok);
                            });
                        } catch (...) {
                            Done settled = callback;
                            invoke_done(settled, false);
                        }
                    }).detach();
                } catch (...) {
                    toast_safe(L"无法退出登录，请稍后重试。");
                    invoke_done(callback, false);
                }
            });
    } catch (winrt::hresult_error const& error) {
        toast_safe(L"无法打开退出登录窗口：" + std::wstring(error.message().c_str()));
        if (state) {
            state->dialog = nullptr;
            invoke_done(state->done ? state->done : done, false);
        } else {
            invoke_done(done, false);
        }
    } catch (...) {
        toast_safe(L"无法打开退出登录窗口，请稍后重试。");
        if (state) {
            state->dialog = nullptr;
            invoke_done(state->done ? state->done : done, false);
        } else {
            invoke_done(done, false);
        }
    }
}

}  // namespace

void show_login_dialog(winrt::Microsoft::UI::Xaml::XamlRoot const& root, Done done) {
    show_login_dialog_impl(root, std::move(done));
}

void show_web_login(Done done) { open_web_window(false, std::move(done)); }

void show_verify(Done done) { open_web_window(true, std::move(done)); }

void logout_with_web_cleanup(winrt::Microsoft::UI::Xaml::XamlRoot const& root, Done done) {
    logout_with_web_cleanup_impl(root, std::move(done));
}

}  // namespace hanime::ui::auth
