#pragma once
#include "AppContext.h"
#include "hanime/Models.h"
#include "hanime/Error.h"
#include <functional>
#include <string>

namespace hanime::ui {

using winrt::Microsoft::UI::Xaml::Controls::Control;
using winrt::Microsoft::UI::Xaml::Controls::Grid;
using winrt::Microsoft::UI::Xaml::Controls::StackPanel;
using winrt::Microsoft::UI::Xaml::Controls::TextBlock;
using winrt::Microsoft::UI::Xaml::UIElement;
using winrt::Microsoft::UI::Xaml::FrameworkElement;
using winrt::Microsoft::UI::Xaml::Media::SolidColorBrush;

// UTF-8 <-> UTF-16 helpers.
winrt::hstring hs(const std::string& utf8);
std::string us(const winrt::hstring& text);
std::wstring wstr(const std::string& utf8);
std::string utf8(const std::wstring& text);

// Semantic colours used by the programmatically built UI. A PaletteColor remembers which palette
// slot it came from, so brushes created from it can be recoloured in place on a theme switch.
enum class PaletteToken : uint8_t {
    Bg,
    Sidebar,
    Surface,
    SurfaceAlt,
    Card,
    Border,
    Text,
    TextMuted,
    Accent,
    AccentSoft,
    AccentSoftHover,
    Danger,
    Success,
    Chip,
    Overlay,
    OnAccent,
    PrimaryHover,
    PrimaryPressed,
    ButtonHover,
    ButtonPressed,
    SubtleHover,
    SubtlePressed,
    CardHover,
    CardPressed,
    ChipHover,
    ChipPressed,
    SuccessSoft,
    SuccessHover,
    SuccessPressed,
    DangerSoft,
    DangerHover,
    DangerPressed,
    Flyout,
};

struct PaletteColor {
    winrt::Windows::UI::Color value{};
    PaletteToken token = PaletteToken::Bg;
    PaletteColor() = default;
    PaletteColor(winrt::Windows::UI::Color v, PaletteToken t) : value(v), token(t) {}
    operator winrt::Windows::UI::Color() const { return value; }
};

struct Palette {
    PaletteColor bg;
    PaletteColor sidebar;
    PaletteColor surface;
    PaletteColor surface_alt;
    PaletteColor card;
    PaletteColor border;
    PaletteColor text;
    PaletteColor text_muted;
    PaletteColor accent;
    PaletteColor accent_soft;
    PaletteColor accent_soft_hover;
    PaletteColor danger;
    PaletteColor success;
    PaletteColor chip;
    PaletteColor overlay;
    PaletteColor on_accent;
    PaletteColor primary_hover;
    PaletteColor primary_pressed;
    PaletteColor button_hover;
    PaletteColor button_pressed;
    PaletteColor subtle_hover;
    PaletteColor subtle_pressed;
    PaletteColor card_hover;
    PaletteColor card_pressed;
    PaletteColor chip_hover;
    PaletteColor chip_pressed;
    PaletteColor success_soft;
    PaletteColor success_hover;
    PaletteColor success_pressed;
    PaletteColor danger_soft;
    PaletteColor danger_hover;
    PaletteColor danger_pressed;
    PaletteColor flyout;
};
Palette palette();

winrt::Windows::UI::Color color(uint32_t rgb, double alpha = 1.0);
SolidColorBrush brush(winrt::Windows::UI::Color c);
SolidColorBrush brush(const PaletteColor& c);
SolidColorBrush brush(uint32_t rgb, double alpha = 1.0);
// Recolours every live brush created with brush(PaletteColor) from the current palette.
void refresh_theme_brushes();

// Basic widget factory helpers.
TextBlock text(std::string value, double font_size = 14.0, bool bold = false, bool muted = false);
TextBlock heading(std::string value, double font_size = 26.0);
winrt::Microsoft::UI::Xaml::Controls::Button button(std::string label, bool primary = false, double font_size = 14.0);
winrt::Microsoft::UI::Xaml::Controls::Button ghost_button(std::string label, double font_size = 14.0);
// Pill-shaped filter button shared by the user page and notification page.
// `compact` selects the smaller mobile sizing used by the user page.
winrt::Microsoft::UI::Xaml::Controls::Button filter_button(std::string label, bool active, bool compact = false);
void style_filter_button(winrt::Microsoft::UI::Xaml::Controls::Button const& button, bool active, bool compact = false);
winrt::Microsoft::UI::Xaml::Controls::Button icon_button(std::wstring glyph, std::wstring tooltip = L"");
winrt::Microsoft::UI::Xaml::Controls::FontIcon icon(std::wstring glyph, double size = 16.0, bool muted = false);
winrt::Microsoft::UI::Xaml::Controls::Border card(UIElement child, double corner_radius = 12.0, double padding = 14.0);
winrt::Microsoft::UI::Xaml::Controls::Border chip(std::string label, bool accented = false);
// Rounded image frame. When `default_avatar` is set, the bundled default avatar is shown
// underneath the picture so it acts as a placeholder until the real image has loaded.
winrt::Microsoft::UI::Xaml::Controls::Border round_image(std::string url, double width, double height, double radius = 10.0, bool default_avatar = false);
winrt::Microsoft::UI::Xaml::Controls::ProgressRing spinner(double size = 28.0);
winrt::Microsoft::UI::Xaml::Controls::StackPanel empty_state(std::wstring glyph, std::string title, std::string subtitle, std::string action_label = {});
void set_margin(FrameworkElement const& el, double left, double top, double right, double bottom);
void set_padding(Control const& el, double left, double top, double right, double bottom);

// Appends button click handlers safely on the UI thread.
void on_click(winrt::Microsoft::UI::Xaml::Controls::Button const& b, std::function<void()> fn);

// Minimal view contract implemented by each page class.
class View {
public:
    virtual ~View() = default;
    virtual UIElement Root() = 0;
    virtual void OnNavigatedTo() {}
    virtual void OnNavigatedFrom() {}
};

// Formats independent of server locale.
std::string format_duration(int64_t seconds);
std::string format_count(int64_t count);
std::string format_size(int64_t bytes);

}  // namespace hanime::ui
