#pragma once
#include "MainWindow.g.h"
#include "pch.h"

namespace winrt::Han1meViewer::implementation {
struct MainWindow : MainWindowT<MainWindow> {
    MainWindow();
};
}  // namespace winrt::Han1meViewer::implementation

namespace winrt::Han1meViewer::factory_implementation {
struct MainWindow : MainWindowT<MainWindow, implementation::MainWindow> {};
}  // namespace winrt::Han1meViewer::factory_implementation
