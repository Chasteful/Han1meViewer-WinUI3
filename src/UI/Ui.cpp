#include "pch.h"
#include "Ui.h"
#include <winrt/Windows.UI.ViewManagement.h>
#include <algorithm>
#include <cmath>
#include <cwctype>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <vector>

namespace hanime::ui {

using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using namespace winrt::Microsoft::UI::Xaml::Media;
using namespace winrt::Microsoft::UI::Xaml::Media::Imaging;
using namespace winrt::Microsoft::UI::Xaml::Shapes;
using winrt::Windows::UI::Text::FontWeights;
using winrt::box_value;

winrt::hstring hs(const std::string& utf8_text) { return winrt::to_hstring(utf8_text); }
std::string us(const winrt::hstring& text_value) { return winrt::to_string(text_value); }
std::wstring wstr(const std::string& utf8_text) { return winrt::to_hstring(utf8_text).c_str(); }
std::string utf8(const std::wstring& text_value) { return winrt::to_string(winrt::hstring(text_value)); }

winrt::Windows::UI::Color color(uint32_t rgb, double alpha) {
    const double clamped = std::max(0.0, std::min(1.0, alpha));
    return winrt::Windows::UI::Color{
        static_cast<uint8_t>(std::lround(clamped * 255.0)),
        static_cast<uint8_t>((rgb >> 16) & 0xFF),
        static_cast<uint8_t>((rgb >> 8) & 0xFF),
        static_cast<uint8_t>(rgb & 0xFF)};
}

namespace {

double channel_luminance(uint8_t value) {
    const double v = value / 255.0;
    return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
}

double relative_luminance(const winrt::Windows::UI::Color& c) {
    return 0.2126 * channel_luminance(c.R) + 0.7152 * channel_luminance(c.G) +
           0.0722 * channel_luminance(c.B);
}

double contrast_ratio(const winrt::Windows::UI::Color& a, const winrt::Windows::UI::Color& b) {
    const double la = relative_luminance(a);
    const double lb = relative_luminance(b);
    return (std::max(la, lb) + 0.05) / (std::min(la, lb) + 0.05);
}

winrt::Windows::UI::Color mix_color(const winrt::Windows::UI::Color& a,
                                    const winrt::Windows::UI::Color& b, double t) {
    const auto lerp = [t](uint8_t x, uint8_t y) {
        return static_cast<uint8_t>(std::lround(x + (static_cast<double>(y) - x) * t));
    };
    return winrt::Windows::UI::Color{255, lerp(a.R, b.R), lerp(a.G, b.G), lerp(a.B, b.B)};
}

// Nudges a foreground colour toward black or white until it is legible on the given surface.
winrt::Windows::UI::Color ensure_contrast(const winrt::Windows::UI::Color& fg,
                                          const winrt::Windows::UI::Color& bg, double minimum) {
    if (contrast_ratio(fg, bg) >= minimum) return fg;
    const winrt::Windows::UI::Color target =
        relative_luminance(bg) < 0.5 ? color(0xFFFFFF) : color(0x000000);
    for (int step = 1; step <= 20; ++step) {
        const auto candidate = mix_color(fg, target, step / 20.0);
        if (contrast_ratio(candidate, bg) >= minimum) return candidate;
    }
    return target;
}

winrt::Windows::UI::Color system_accent() {
    try {
        winrt::Windows::UI::ViewManagement::UISettings settings;
        const auto accent = settings.GetColorValue(
            winrt::Windows::UI::ViewManagement::UIColorType::Accent);
        if (accent.A != 0) {
            auto opaque = accent;
            opaque.A = 255;
            return opaque;
        }
    } catch (...) {
    }
    return color(0x0078D4);
}

void override_button_resources(const Button& b, bool subtle) {
    const Palette pal = palette();
    auto res = b.Resources();
    res.Insert(box_value(L"ButtonBackgroundPointerOver"),
               brush(subtle ? pal.subtle_hover : pal.button_hover));
    res.Insert(box_value(L"ButtonBackgroundPressed"),
               brush(subtle ? pal.subtle_pressed : pal.button_pressed));
    res.Insert(box_value(L"ButtonBackgroundDisabled"), brush(0x000000, 0.0));
}

bool apply_accent_style(const Button& b) {
    try {
        auto resources = Application::Current().Resources();
        auto style = resources.Lookup(box_value(L"AccentButtonStyle")).as<Style>();
        if (style) {
            b.Style(style);
            return true;
        }
    } catch (...) {
    }
    return false;
}

struct RegisteredBrush {
    SolidColorBrush target{nullptr};
    PaletteToken token;
};

std::mutex g_brush_mutex;
std::vector<RegisteredBrush> g_theme_brushes;

winrt::Windows::UI::Color palette_color(const Palette& p, PaletteToken token) {
    switch (token) {
        case PaletteToken::Bg: return p.bg.value;
        case PaletteToken::Sidebar: return p.sidebar.value;
        case PaletteToken::Surface: return p.surface.value;
        case PaletteToken::SurfaceAlt: return p.surface_alt.value;
        case PaletteToken::Card: return p.card.value;
        case PaletteToken::Border: return p.border.value;
        case PaletteToken::Text: return p.text.value;
        case PaletteToken::TextMuted: return p.text_muted.value;
        case PaletteToken::Accent: return p.accent.value;
        case PaletteToken::AccentSoft: return p.accent_soft.value;
        case PaletteToken::AccentSoftHover: return p.accent_soft_hover.value;
        case PaletteToken::Danger: return p.danger.value;
        case PaletteToken::Success: return p.success.value;
        case PaletteToken::Chip: return p.chip.value;
        case PaletteToken::Overlay: return p.overlay.value;
        case PaletteToken::OnAccent: return p.on_accent.value;
        case PaletteToken::PrimaryHover: return p.primary_hover.value;
        case PaletteToken::PrimaryPressed: return p.primary_pressed.value;
        case PaletteToken::ButtonHover: return p.button_hover.value;
        case PaletteToken::ButtonPressed: return p.button_pressed.value;
        case PaletteToken::SubtleHover: return p.subtle_hover.value;
        case PaletteToken::SubtlePressed: return p.subtle_pressed.value;
        case PaletteToken::CardHover: return p.card_hover.value;
        case PaletteToken::CardPressed: return p.card_pressed.value;
        case PaletteToken::ChipHover: return p.chip_hover.value;
        case PaletteToken::ChipPressed: return p.chip_pressed.value;
        case PaletteToken::SuccessSoft: return p.success_soft.value;
        case PaletteToken::SuccessHover: return p.success_hover.value;
        case PaletteToken::SuccessPressed: return p.success_pressed.value;
        case PaletteToken::DangerSoft: return p.danger_soft.value;
        case PaletteToken::DangerHover: return p.danger_hover.value;
        case PaletteToken::DangerPressed: return p.danger_pressed.value;
    }
    return p.bg.value;
}

}  // namespace

Palette palette() {
    bool dark = false;
    try {
        dark = host().is_dark();
    } catch (...) {
    }
    Palette p{};
    const winrt::Windows::UI::Color accent_base = system_accent();
    if (dark) {
        p.bg = PaletteColor{color(0x202020), PaletteToken::Bg};
        p.sidebar = PaletteColor{color(0x242424), PaletteToken::Sidebar};
        p.surface = PaletteColor{color(0x2B2B2B), PaletteToken::Surface};
        p.surface_alt = PaletteColor{color(0x303030), PaletteToken::SurfaceAlt};
        p.card = PaletteColor{color(0x323232), PaletteToken::Card};
        p.border = PaletteColor{color(0xFFFFFF, 0.09), PaletteToken::Border};
        p.text = PaletteColor{color(0xFFFFFF), PaletteToken::Text};
        p.text_muted = PaletteColor{color(0xC5C5C5), PaletteToken::TextMuted};
        p.accent = PaletteColor{ensure_contrast(accent_base, p.bg.value, 4.5), PaletteToken::Accent};
        auto soft = accent_base;
        soft.A = static_cast<uint8_t>(std::lround(0.18 * 255.0));
        p.accent_soft = PaletteColor{soft, PaletteToken::AccentSoft};
        auto soft_hover = accent_base;
        soft_hover.A = static_cast<uint8_t>(std::lround(0.28 * 255.0));
        p.accent_soft_hover = PaletteColor{soft_hover, PaletteToken::AccentSoftHover};
        p.danger = PaletteColor{color(0xFF99A4), PaletteToken::Danger};
        p.success = PaletteColor{color(0x57D5AC), PaletteToken::Success};
        p.success_soft = PaletteColor{mix_color(p.bg.value, p.success.value, 0.16), PaletteToken::SuccessSoft};
        p.success_hover = PaletteColor{mix_color(p.bg.value, p.success.value, 0.24), PaletteToken::SuccessHover};
        p.success_pressed = PaletteColor{mix_color(p.bg.value, p.success.value, 0.32), PaletteToken::SuccessPressed};
        p.danger_soft = PaletteColor{mix_color(p.bg.value, p.danger.value, 0.16), PaletteToken::DangerSoft};
        p.danger_hover = PaletteColor{mix_color(p.bg.value, p.danger.value, 0.24), PaletteToken::DangerHover};
        p.danger_pressed = PaletteColor{mix_color(p.bg.value, p.danger.value, 0.32), PaletteToken::DangerPressed};
        p.chip = PaletteColor{color(0xFFFFFF, 0.06), PaletteToken::Chip};
        p.overlay = PaletteColor{color(0x000000, 0.62), PaletteToken::Overlay};
        p.button_hover = PaletteColor{color(0xFFFFFF, 0.08), PaletteToken::ButtonHover};
        p.button_pressed = PaletteColor{color(0xFFFFFF, 0.12), PaletteToken::ButtonPressed};
        p.subtle_hover = PaletteColor{color(0xFFFFFF, 0.06), PaletteToken::SubtleHover};
        p.subtle_pressed = PaletteColor{color(0xFFFFFF, 0.09), PaletteToken::SubtlePressed};
        p.card_hover = PaletteColor{color(0x383838), PaletteToken::CardHover};
        p.card_pressed = PaletteColor{color(0x2E2E2E), PaletteToken::CardPressed};
        p.chip_hover = PaletteColor{color(0x383838), PaletteToken::ChipHover};
        p.chip_pressed = PaletteColor{color(0x404040), PaletteToken::ChipPressed};
        p.flyout = PaletteColor{color(0x383838), PaletteToken::Flyout};
    } else {
        p.bg = PaletteColor{color(0xF3F3F3), PaletteToken::Bg};
        p.sidebar = PaletteColor{color(0xEEEEEE), PaletteToken::Sidebar};
        p.surface = PaletteColor{color(0xFFFFFF), PaletteToken::Surface};
        p.surface_alt = PaletteColor{color(0xF7F7F7), PaletteToken::SurfaceAlt};
        p.card = PaletteColor{color(0xFFFFFF), PaletteToken::Card};
        p.border = PaletteColor{color(0x000000, 0.08), PaletteToken::Border};
        p.text = PaletteColor{color(0x1B1B1B), PaletteToken::Text};
        p.text_muted = PaletteColor{color(0x5F5F5F), PaletteToken::TextMuted};
        p.accent = PaletteColor{ensure_contrast(accent_base, p.bg.value, 4.5), PaletteToken::Accent};
        auto soft = accent_base;
        soft.A = static_cast<uint8_t>(std::lround(0.14 * 255.0));
        p.accent_soft = PaletteColor{soft, PaletteToken::AccentSoft};
        auto soft_hover = accent_base;
        soft_hover.A = static_cast<uint8_t>(std::lround(0.22 * 255.0));
        p.accent_soft_hover = PaletteColor{soft_hover, PaletteToken::AccentSoftHover};
        p.danger = PaletteColor{color(0xC42B1C), PaletteToken::Danger};
        p.success = PaletteColor{color(0x0F7B0F), PaletteToken::Success};
        p.success_soft = PaletteColor{mix_color(p.bg.value, p.success.value, 0.12), PaletteToken::SuccessSoft};
        p.success_hover = PaletteColor{mix_color(p.bg.value, p.success.value, 0.20), PaletteToken::SuccessHover};
        p.success_pressed = PaletteColor{mix_color(p.bg.value, p.success.value, 0.28), PaletteToken::SuccessPressed};
        p.danger_soft = PaletteColor{mix_color(p.bg.value, p.danger.value, 0.12), PaletteToken::DangerSoft};
        p.danger_hover = PaletteColor{mix_color(p.bg.value, p.danger.value, 0.20), PaletteToken::DangerHover};
        p.danger_pressed = PaletteColor{mix_color(p.bg.value, p.danger.value, 0.28), PaletteToken::DangerPressed};
        p.chip = PaletteColor{color(0x000000, 0.05), PaletteToken::Chip};
        p.overlay = PaletteColor{color(0x0B1220, 0.35), PaletteToken::Overlay};
        p.button_hover = PaletteColor{color(0x000000, 0.05), PaletteToken::ButtonHover};
        p.button_pressed = PaletteColor{color(0x000000, 0.08), PaletteToken::ButtonPressed};
        p.subtle_hover = PaletteColor{color(0x000000, 0.04), PaletteToken::SubtleHover};
        p.subtle_pressed = PaletteColor{color(0x000000, 0.06), PaletteToken::SubtlePressed};
        p.card_hover = PaletteColor{color(0xF9F9F9), PaletteToken::CardHover};
        p.card_pressed = PaletteColor{color(0xF2F2F2), PaletteToken::CardPressed};
        p.chip_hover = PaletteColor{color(0xFAFAFA), PaletteToken::ChipHover};
        p.chip_pressed = PaletteColor{color(0xF2F2F2), PaletteToken::ChipPressed};
        p.flyout = PaletteColor{color(0xFFFFFF), PaletteToken::Flyout};

    }
    const winrt::Windows::UI::Color on_accent =
        relative_luminance(p.accent.value) > 0.42 ? color(0x000000) : color(0xFFFFFF);
    p.on_accent = PaletteColor{on_accent, PaletteToken::OnAccent};
    p.primary_hover =
        PaletteColor{mix_color(p.accent.value, on_accent, 0.12), PaletteToken::PrimaryHover};
    p.primary_pressed =
        PaletteColor{mix_color(p.accent.value, on_accent, 0.22), PaletteToken::PrimaryPressed};
    return p;
}

SolidColorBrush brush(winrt::Windows::UI::Color c) { return SolidColorBrush(c); }
SolidColorBrush brush(const PaletteColor& c) {
    SolidColorBrush b(c.value);
    std::lock_guard<std::mutex> lock(g_brush_mutex);
    g_theme_brushes.push_back(RegisteredBrush{b, c.token});
    return b;
}
SolidColorBrush brush(uint32_t rgb, double alpha) { return SolidColorBrush(color(rgb, alpha)); }

void refresh_theme_brushes() {
    const Palette pal = palette();
    std::lock_guard<std::mutex> lock(g_brush_mutex);
    size_t updated = 0;
    size_t failed = 0;
    for (auto& entry : g_theme_brushes) {
        try {
            entry.target.Color(palette_color(pal, entry.token));
            ++updated;
        } catch (...) {
            ++failed;
        }
    }
    ui_log("refresh_theme_brushes total=" + std::to_string(g_theme_brushes.size()) +
           " updated=" + std::to_string(updated) + " failed=" + std::to_string(failed));
}

TextBlock text(std::string value, double font_size, bool bold, bool muted) {
    TextBlock tb;
    tb.Text(hs(value));
    tb.FontSize(font_size);
    tb.Foreground(brush(muted ? palette().text_muted : palette().text));
    if (bold) tb.FontWeight(winrt::Windows::UI::Text::FontWeights::SemiBold());
    tb.TextWrapping(TextWrapping::NoWrap);
    tb.VerticalAlignment(VerticalAlignment::Center);
    return tb;
}

TextBlock heading(std::string value, double font_size) {
    TextBlock tb = text(std::move(value), font_size, true, false);
    tb.FontWeight(winrt::Windows::UI::Text::FontWeights::Bold());
    tb.TextWrapping(TextWrapping::Wrap);
    return tb;
}

void set_margin(FrameworkElement const& el, double left, double top, double right, double bottom) {
    el.Margin(Thickness{left, top, right, bottom});
}

void set_padding(Control const& el, double left, double top, double right, double bottom) {
    el.Padding(Thickness{left, top, right, bottom});
}

Button button(std::string label, bool primary, double font_size) {
    Button b;
    b.Content(box_value(hs(label)));
    b.FontSize(font_size);
    if (primary) {
        if (!apply_accent_style(b)) {
            // Fallback for environments where the built-in accent style cannot be resolved.
            const Palette pal = palette();
            b.Background(brush(pal.accent));
            b.Foreground(brush(pal.on_accent));
            auto res = b.Resources();
            res.Insert(box_value(L"ButtonBackgroundPointerOver"), brush(pal.primary_hover));
            res.Insert(box_value(L"ButtonBackgroundPressed"), brush(pal.primary_pressed));
            res.Insert(box_value(L"ButtonBackgroundDisabled"), brush(0x808080, 0.35));
        }
    }
    return b;
}

void style_filter_button(Button const& b, bool active, bool compact) {
    b.FontSize(compact ? 12.0 : 13.0);
    b.FontWeight(active ? FontWeights::SemiBold() : FontWeights::Normal());
    b.Padding(Thickness{compact ? 13.0 : 16.0, 6.0, compact ? 13.0 : 16.0, 6.0});
    b.MinWidth(0);
    b.MinHeight(0);
    b.CornerRadius(CornerRadius{18, 18, 18, 18});
    b.BorderThickness(Thickness{0, 0, 0, 0});
}

Button filter_button(std::string label, bool active, bool compact) {
    Button b;
    b.Content(box_value(hs(label)));
    style_filter_button(b, active, compact);
    return b;
}
Button ghost_button(std::string label, double font_size) {
    Button b;
    b.Content(box_value(hs(label)));
    b.FontSize(font_size);
    b.Padding(Thickness{10, 6, 10, 6});
    b.CornerRadius(CornerRadius{6, 6, 6, 6});
    b.Background(brush(0x000000, 0.0));
    b.Foreground(brush(palette().text_muted));
    b.BorderThickness(Thickness{0, 0, 0, 0});
    override_button_resources(b, true);
    return b;
}


FontIcon icon(std::wstring glyph, double size, bool muted) {
    FontIcon ic;
    ic.Glyph(glyph);
    ic.FontSize(size);
    ic.Foreground(brush(muted ? palette().text_muted : palette().text));
    return ic;
}

Button icon_button(std::wstring glyph, std::wstring tooltip_text) {
    Button b;
    b.Content(icon(glyph, 16.0, false));
    b.Width(36);
    b.Height(36);
    b.Padding(Thickness{0, 0, 0, 0});
    b.CornerRadius(CornerRadius{6, 6, 6, 6});
    b.Background(brush(0x000000, 0.0));
    b.BorderThickness(Thickness{0, 0, 0, 0});
    override_button_resources(b, true);
    if (!tooltip_text.empty()) {
        ToolTipService::SetToolTip(b, box_value(hs(utf8(tooltip_text))));
        winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(b, hs(utf8(tooltip_text)));
    }
    return b;
}

Border card(UIElement child, double corner_radius, double padding) {
    Border b;
    b.Background(brush(palette().card));
    b.BorderBrush(brush(palette().border));
    b.BorderThickness(Thickness{1, 1, 1, 1});
    b.CornerRadius(CornerRadius{float(corner_radius), float(corner_radius), float(corner_radius),
                               float(corner_radius)});
    b.Padding(Thickness{padding, padding, padding, padding});
    b.Child(child);
    return b;
}

Border chip(std::string label, bool accented) {
    Border b;
    b.Background(brush(accented ? palette().accent_soft : palette().chip));
    b.CornerRadius(CornerRadius{12, 12, 12, 12});
    b.Padding(Thickness{10, 4, 10, 5});
    TextBlock tb = text(std::move(label), 11.5, false, false);
    tb.Foreground(brush(accented ? palette().accent : palette().text_muted));
    b.Child(tb);
    return b;
}

ProgressRing spinner(double size) {
    ProgressRing r;
    r.IsActive(true);
    r.Width(size);
    r.Height(size);
    r.Foreground(brush(palette().accent));
    r.Background(brush(0x000000, 0.0));
    return r;
}

constexpr wchar_t kDefaultAvatarUri[] = L"ms-appx:///assets/avatar/user_default_image.jpg";

namespace {

// Reuse decoded BitmapImage instances so rebuilding a list (comments, covers, ...) does not
// re-download/re-decode every image. Keyed by source URI plus decode width.
BitmapImage cached_bitmap(const std::wstring& uri, int decode_width) {
    static std::mutex mutex;
    static std::unordered_map<std::wstring, BitmapImage> cache;
    std::wstring key = uri;
    if (decode_width > 0) key += L"|" + std::to_wstring(decode_width);
    std::lock_guard<std::mutex> lock(mutex);
    auto it = cache.find(key);
    if (it != cache.end()) return it->second;
    if (cache.size() >= 512) cache.clear();
    BitmapImage bmp;
    if (decode_width > 0) bmp.DecodePixelWidth(decode_width);
    bmp.UriSource(winrt::Windows::Foundation::Uri(uri));
    cache.emplace(std::move(key), bmp);
    return bmp;
}

}  // namespace

Border round_image(std::string url, double width, double height, double radius, bool default_avatar) {
    Border frame;
    frame.Width(width);
    frame.Height(height);
    frame.CornerRadius(
        CornerRadius{float(radius), float(radius), float(radius), float(radius)});
    frame.Background(brush(palette().surface_alt));
    RectangleGeometry clip;
    clip.Rect(winrt::Windows::Foundation::Rect{0.0f, 0.0f, float(width), float(height)});
    frame.Clip(clip);

    Image img;
    img.Stretch(Stretch::UniformToFill);
    img.Width(width);
    img.Height(height);
    auto show_default = [weak = winrt::make_weak(img)]() {
        if (auto target = weak.get()) {
            try {
                target.Source(cached_bitmap(kDefaultAvatarUri, 0));
            } catch (...) {
            }
        }
    };

    bool has_real_source = false;
    if (!url.empty()) {
        std::string local = host().media().proxify(url);
        if (!local.empty()) {
            try {
                img.Source(cached_bitmap(wstr(local),
                                         static_cast<int>(std::max(width, 80.0) * 1.5)));
                has_real_source = true;
            } catch (...) {
            }
        }
    }

    if (!has_real_source) {
        // No real source at all: show the bundled default avatar directly (if requested).
        if (default_avatar) show_default();
    } else if (default_avatar) {
        // Single Image, like <img src="..." onerror="default">: no placeholder is ever drawn
        // behind the real avatar; the default only appears if the real image fails to load.
        img.ImageFailed([weak = winrt::make_weak(img)](
                            winrt::Windows::Foundation::IInspectable const&,
                            winrt::Microsoft::UI::Xaml::ExceptionRoutedEventArgs const&) {
            if (auto target = weak.get()) {
                try {
                    target.Source(cached_bitmap(kDefaultAvatarUri, 0));
                } catch (...) {
                }
            }
        });
    }
    frame.Child(img);
    return frame;
}

StackPanel empty_state(std::wstring glyph, std::string title, std::string subtitle,
                       std::string action_label) {
    StackPanel p;
    p.HorizontalAlignment(HorizontalAlignment::Center);
    p.VerticalAlignment(VerticalAlignment::Center);
    p.Spacing(10);
    FontIcon ic;
    ic.Glyph(glyph);
    ic.FontSize(44);
    ic.Foreground(brush(palette().text_muted));
    ic.HorizontalAlignment(HorizontalAlignment::Center);
    TextBlock t = text(std::move(title), 18, true, false);
    t.HorizontalAlignment(HorizontalAlignment::Center);
    t.TextWrapping(TextWrapping::Wrap);
    t.TextAlignment(TextAlignment::Center);
    TextBlock s = text(std::move(subtitle), 13, false, true);
    s.HorizontalAlignment(HorizontalAlignment::Center);
    s.TextWrapping(TextWrapping::Wrap);
    s.MaxWidth(420);
    s.TextAlignment(TextAlignment::Center);
    p.Children().Append(ic);
    p.Children().Append(t);
    p.Children().Append(s);
    if (!action_label.empty()) {
        Button action = button(std::move(action_label), true, 13.5);
        action.HorizontalAlignment(HorizontalAlignment::Center);
        action.Margin(Thickness{0, 8, 0, 0});
        p.Children().Append(action);
    }
    return p;
}

void on_click(Button const& b, std::function<void()> fn) {
    b.Click([fn = std::move(fn)](winrt::Windows::Foundation::IInspectable const&,
                                 RoutedEventArgs const&) {
        try {
            fn();
        } catch (...) {
        }
    });
}

std::string format_duration(int64_t seconds) {
    if (seconds < 0) seconds = 0;
    const int64_t h = seconds / 3600;
    const int64_t m = (seconds % 3600) / 60;
    const int64_t s = seconds % 60;
    std::ostringstream os;
    if (h > 0) os << h << ':' << std::setw(2) << std::setfill('0') << m;
    else os << m;
    os << ':' << std::setw(2) << std::setfill('0') << s;
    return os.str();
}

std::string format_count(int64_t count) {
    if (count >= 100000000) {
        std::ostringstream os;
        os << std::fixed << std::setprecision(1) << (static_cast<double>(count) / 100000000.0) << "亿";
        return os.str();
    }
    if (count >= 10000) {
        std::ostringstream os;
        os << std::fixed << std::setprecision(1) << (static_cast<double>(count) / 10000.0) << "万";
        return os.str();
    }
    return std::to_string(count);
}

std::string format_size(int64_t bytes) {
    if (bytes < 0) bytes = 0;
    if (bytes < 1024) return std::to_string(bytes) + " B";
    if (bytes < 1024 * 1024) {
        std::ostringstream os;
        os << std::fixed << std::setprecision(1) << (bytes / 1024.0) << " KB";
        return os.str();
    }
    if (bytes >= static_cast<int64_t>(1024) * 1024 * 1024) {
        std::ostringstream os;
        os << std::fixed << std::setprecision(2) << (bytes / (1024.0 * 1024.0 * 1024.0)) << " GB";
        return os.str();
    }
    std::ostringstream os;
    os << std::fixed << std::setprecision(1) << (bytes / (1024.0 * 1024.0)) << " MB";
    return os.str();
}

}  // namespace hanime::ui
