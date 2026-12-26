#pragma once
#include "pch.h"
#include <functional>

namespace hanime::ui::auth {
using Done = std::function<void(bool changed)>;

// Cookie import ContentDialog (paste a raw Cookie header or a browser-extension JSON export,
// with links to open the WebView2 login / verify windows).
void show_login_dialog(winrt::Microsoft::UI::Xaml::XamlRoot const& root, Done done);
// Opens a WinUI 3 window hosting WebView2 on the site login page and imports cookies on success.
void show_web_login(Done done);
// Opens a WinUI 3 window hosting WebView2 for Cloudflare verification; saves cookies for retry.
void show_verify(Done done);
// Confirms logout, closes any open auth windows, then calls services().logout() on a worker thread
// (the native cookie jar is cleared while the Cloudflare clearance cookie is kept).
void logout_with_web_cleanup(winrt::Microsoft::UI::Xaml::XamlRoot const& root, Done done);
}  // namespace hanime::ui::auth
