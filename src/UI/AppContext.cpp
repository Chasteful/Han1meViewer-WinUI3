#include "pch.h"
#include "AppContext.h"
#include <fstream>

namespace hanime::ui {
namespace {
AppHost* g_host = nullptr;
}

AppHost& host() { return *g_host; }
void set_host(AppHost* h) { g_host = h; }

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
