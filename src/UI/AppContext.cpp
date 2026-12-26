#include "pch.h"
#include "AppContext.h"
#include <fstream>

namespace hanime::ui {
namespace {
AppHost* g_host = nullptr;

std::string encode_component(const std::string& value) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size() * 3);
    for (unsigned char c : value) {
        const bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                                (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
        if (unreserved) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0x0F]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}
}  // namespace

AppHost& host() { return *g_host; }
void set_host(AppHost* h) { g_host = h; }

std::string playlist_param_for(const std::string& list_code, const std::string& title) {
    std::string param = "playlists?list=" + encode_component(list_code);
    if (!title.empty()) param += "&title=" + encode_component(title);
    return param;
}

void ui_log(const std::string& message) {
    try {
        wchar_t dir[MAX_PATH]{};
        GetTempPathW(MAX_PATH, dir);
        std::wstring path = std::wstring(dir) + L"Han1meViewer_ui.log";
        std::ofstream out(path, std::ios::binary | std::ios::app);
        SYSTEMTIME t{};
        GetLocalTime(&t);
        char stamp[64]{};
        sprintf_s(stamp, "[%02u:%02u:%02u.%03u] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
        out << stamp << message << "\r\n";
    } catch (...) {
    }
}

void ui_post(std::function<void()> fn) {
    if (!g_host || !fn) return;
    try {
        g_host->dispatcher().TryEnqueue([fn = std::move(fn)]() {
            try {
                fn();
            } catch (const winrt::hresult_error& e) {
                ui_log("ui_post hresult " + std::to_string(static_cast<unsigned long>(e.code().value)) +
                       " " + winrt::to_string(e.message()));
            } catch (const std::exception& e) {
                ui_log(std::string("ui_post std::exception ") + e.what());
            } catch (...) {
                ui_log("ui_post unknown exception");
            }
        });
    } catch (const winrt::hresult_error& e) {
        ui_log("ui_post enqueue hresult " + std::to_string(static_cast<unsigned long>(e.code().value)) +
               " " + winrt::to_string(e.message()));
    } catch (...) {
        ui_log("ui_post enqueue failed");
    }
}

}  // namespace hanime::ui
