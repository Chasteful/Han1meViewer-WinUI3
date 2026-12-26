#include "pch.h"
#include "App.xaml.h"
#include "MainWindow.xaml.h"
#include "AppContext.h"

namespace winrt::Han1meViewer::implementation {

App::App() {
    InitializeComponent();
    UnhandledException([](winrt::Windows::Foundation::IInspectable const&,
                          winrt::Microsoft::UI::Xaml::UnhandledExceptionEventArgs const& e) {
        std::string detail = "UNHANDLED: " + winrt::to_string(e.Message());
        detail += " | hresult=" + std::to_string(static_cast<unsigned long>(e.Exception().value));
        hanime::ui::ui_log(detail);
    });
#if defined(_DEBUG) && !defined(DISABLE_XAML_GENERATED_BREAK_ON_UNHANDLED_EXCEPTION)
    UnhandledException([](winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::UnhandledExceptionEventArgs const&) {
    });
#endif
}

void App::OnLaunched(winrt::Microsoft::UI::Xaml::LaunchActivatedEventArgs const&) {
    window = winrt::make<MainWindow>();
    window.Activate();
}

}  // namespace winrt::Han1meViewer::implementation
