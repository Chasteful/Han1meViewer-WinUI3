#pragma once
// Hidden, long-lived WebView2 host that solves Cloudflare challenges for the business HTTP
// client. It shares the app's WebView2 profile (<data_dir>/WebView2) with the manual login /
// verification windows and can temporarily show itself for interactive challenges.
#include "hanime/Service.h"

#include <functional>
#include <memory>
#include <string>

namespace hanime::ui {

// WebView2 profile location + browser arguments shared by the hidden bypass host and the
// visible auth windows. WebView2 refuses to open the same user-data folder with conflicting
// browser arguments, so both must derive them from these helpers.
std::wstring webview2_user_data_folder(const std::string& data_dir);
std::wstring webview2_additional_browser_arguments();

class CloudflareBypass {
public:
    // `owner_hwnd` (optional) owns the helper window; `notify` is called on the UI thread with
    // user-facing status messages. Must be constructed on the UI thread.
    CloudflareBypass(std::string data_dir, void* owner_hwnd,
                     std::function<void(const std::wstring&)> notify);
    ~CloudflareBypass();
    CloudflareBypass(const CloudflareBypass&) = delete;
    CloudflareBypass& operator=(const CloudflareBypass&) = delete;

    // Blocking worker-thread entry point. Returns empty cookies when the challenge could not be
    // solved, was cancelled, or the host is shutting down.
    CloudflareSolution solve(const std::string& url, const std::string& method);

    // Hides or shows the helper window (visible mode lets the user complete an interactive
    // challenge). UI thread only.
    void set_visible(bool visible);

    // Stops any active challenge and releases the WebView2 controller/window. Safe to call from
    // any thread; teardown runs on the UI thread (synchronously when already there).
    void shutdown();

    struct Impl;

private:
    std::shared_ptr<Impl> impl_;
};

}  // namespace hanime::ui
