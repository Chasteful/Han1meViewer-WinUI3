#pragma once
#include "App.xaml.g.h"
#include "pch.h"

namespace winrt::Han1meViewer::implementation {
struct App : AppT<App> {
    App();
    void OnLaunched(winrt::Microsoft::UI::Xaml::LaunchActivatedEventArgs const&);

private:
    winrt::Microsoft::UI::Xaml::Window window{nullptr};
};
}  // namespace winrt::Han1meViewer::implementation
