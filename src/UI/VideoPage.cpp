// Video detail + player + comments page.
//
// The whole page is built programmatically with C++/WinRT (WinUI 3). Every blocking
// AppServices call runs on a detached worker thread; results are delivered back through
// ui::host()'s dispatcher (ui_post) and guarded by weak_ptr + generation counters so a
// late callback can never touch a torn-down page. The MediaPlayer / XAML controls are
// only ever touched from the UI thread.
#include "pch.h"
#include "Views.h"
#include "Ui.h"
#include "VideoCard.h"
#include "AppContext.h"
#include "hanime/Error.h"
#include "hanime/Service.h"

#include <winrt/Windows.Media.Core.h>
#include <winrt/Windows.Media.Playback.h>
#include <winrt/Windows.ApplicationModel.DataTransfer.h>
#include <winrt/Microsoft.UI.Xaml.Hosting.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using namespace winrt::Microsoft::UI::Xaml::Media;
using winrt::Windows::Foundation::IInspectable;
using winrt::Windows::Foundation::TimeSpan;
using winrt::Windows::Foundation::Uri;
using winrt::box_value;
using winrt::Windows::Media::Core::MediaSource;
using winrt::Windows::Media::Playback::MediaPlayer;
using winrt::Windows::Media::Playback::MediaPlayerFailedEventArgs;

namespace hanime::ui {
namespace {

// ---------------------------------------------------------------------------------------------
// Small helpers (anonymous namespace: no external symbols besides make_video_view).
// ---------------------------------------------------------------------------------------------

constexpr double kVideoMaxWidth = 1360.0;
constexpr double kVideoSideMargin = 28.0;
constexpr double kVideoSideWidth = 320.0;
constexpr double kNarrowBreakpoint = 1100.0;

ColumnDefinition col_def(GridLength width) {
    ColumnDefinition c;
    c.Width(width);
    return c;
}

RowDefinition row_def(GridLength height) {
    RowDefinition r;
    r.Height(height);
    return r;
}

std::string ascii_lower(std::string s) {
    for (auto& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

std::string trim_copy(const std::string& s) {
    size_t a = 0;
    size_t b = s.size();
    while (a < b && (static_cast<unsigned char>(s[a]) == ' ' || s[a] == '\t' || s[a] == '\r' ||
                     s[a] == '\n' || s[a] == '\f' || s[a] == '\v')) {
        ++a;
    }
    while (b > a && (static_cast<unsigned char>(s[b - 1]) == ' ' || s[b - 1] == '\t' ||
                     s[b - 1] == '\r' || s[b - 1] == '\n' || s[b - 1] == '\f' || s[b - 1] == '\v')) {
        --b;
    }
    return s.substr(a, b - a);
}

// Number of Unicode code points in a UTF-8 string. Continuation bytes (10xxxxxx) are not
// counted, so every multi-byte sequence counts once regardless of its encoded length.
size_t utf8_codepoint_count(const std::string& s) {
    size_t n = 0;
    for (unsigned char c : s) {
        if ((c & 0xC0) != 0x80) ++n;
    }
    return n;
}

double ticks_to_seconds(const TimeSpan& t) {
    return static_cast<double>(t.count()) / 10000000.0;
}

TimeSpan seconds_to_ticks(double seconds) {
    if (!(seconds > 0.0) || seconds > 1.0e9) seconds = 0.0;
    return TimeSpan{static_cast<int64_t>(std::llround(seconds * 10000000.0))};
}

TextBlock wrapped(std::string value, double font_size = 14.0, bool bold = false, bool muted = false) {
    TextBlock tb = text(std::move(value), font_size, bold, muted);
    tb.TextWrapping(TextWrapping::Wrap);
    return tb;
}

TextBlock section_heading(std::string label, double size = 19.0) {
    TextBlock tb = text(std::move(label), size, true, false);
    tb.HorizontalAlignment(HorizontalAlignment::Left);
    return tb;
}

TextBlock meta_text(std::string value, double size = 12.5) {
    return text(std::move(value), size, false, true);
}

Button small_ghost(std::string label, bool active = false) {
    Button b = ghost_button(std::move(label), 12.5);
    b.Padding(Thickness{8, 4, 8, 4});
    b.VerticalAlignment(VerticalAlignment::Center);
    if (active) {
        b.Foreground(brush(palette().accent));
        b.FontWeight(winrt::Windows::UI::Text::FontWeights::SemiBold());
    }
    return b;
}

// Rough single-line width estimate used to arrange tag chips into rows.
double estimate_utf8_width(const std::string& value, double font_size) {
    double width = 0.0;
    for (unsigned char c : value) {
        if (c < 0x80) {
            width += (c == ' ') ? font_size * 0.32 : font_size * 0.56;
        } else if ((c & 0xE0) == 0xC0) {
            width += font_size * 0.62;
        } else if ((c & 0xF0) == 0xE0) {
            width += font_size;
        } else if ((c & 0xF8) == 0xF0) {
            width += font_size * 1.05;
        }
    }
    return width;
}

// Header actions mirror the rounded pill buttons on the web page. Every action carries an icon
// and a caption so it stays recognisable even when its label changes with the account state.
enum class VideoActionTone { Neutral, Primary, Tonal, Danger };

void paint_video_action(const Button& button, const FontIcon& icon_element, const TextBlock& label,
                        VideoActionTone tone) {
    if (!button) return;
    const Palette pal = palette();
    PaletteColor bg = pal.surface_alt;
    PaletteColor fg = pal.text;
    PaletteColor border = pal.border;
    PaletteColor hover = pal.chip_hover;
    PaletteColor pressed = pal.chip_pressed;
    PaletteColor hover_fg = fg;
    PaletteColor pressed_fg = fg;
    if (tone == VideoActionTone::Primary) {
        bg = pal.accent;
        fg = pal.on_accent;
        border = pal.accent;
        hover = pal.primary_hover;
        pressed = pal.primary_pressed;
        hover_fg = pal.on_accent;
        pressed_fg = pal.on_accent;
    } else if (tone == VideoActionTone::Tonal) {
        bg = pal.accent_soft;
        fg = pal.accent;
        border = pal.accent;
        hover = pal.accent;
        pressed = pal.primary_pressed;
        hover_fg = pal.on_accent;
        pressed_fg = pal.on_accent;
    } else if (tone == VideoActionTone::Danger) {
        fg = pal.danger;
        border = pal.danger;
        hover_fg = pal.danger;
        pressed_fg = pal.danger;
    }
    // Leave the icon and label without a local Foreground so they inherit the ContentPresenter's
    // foreground. The default Button template swaps that brush in the PointerOver/Pressed visual
    // states; setting it directly here would keep the normal-state colour and make Tonal hover
    // accent text sit on an accent background.
    button.Background(brush(bg));
    button.Foreground(brush(fg));
    button.BorderBrush(brush(border));
    button.BorderThickness(Thickness{1, 1, 1, 1});
    auto res = button.Resources();
    res.Insert(box_value(L"ButtonBackgroundPointerOver"), brush(hover));
    res.Insert(box_value(L"ButtonBackgroundPressed"), brush(pressed));
    res.Insert(box_value(L"ButtonBackgroundDisabled"), brush(bg));
    res.Insert(box_value(L"ButtonForegroundPointerOver"), brush(hover_fg));
    res.Insert(box_value(L"ButtonForegroundPressed"), brush(pressed_fg));
    res.Insert(box_value(L"ButtonForegroundDisabled"), brush(pal.text_muted));
    res.Insert(box_value(L"ButtonBorderBrushPointerOver"), brush(border));
    res.Insert(box_value(L"ButtonBorderBrushPressed"), brush(border));
    res.Insert(box_value(L"ButtonBorderBrushDisabled"), brush(border));
}

Button make_video_action_button(std::wstring glyph, std::string caption, VideoActionTone tone,
                                FontIcon& out_icon, TextBlock& out_label) {
    StackPanel content;
    content.Orientation(Orientation::Horizontal);
    content.Spacing(5.0);
    content.VerticalAlignment(VerticalAlignment::Center);
    out_icon = FontIcon{};
    out_icon.Glyph(glyph);
    out_icon.FontSize(14.0);
    out_icon.VerticalAlignment(VerticalAlignment::Center);
    // Unlike text(), do not set a local Foreground: the label must inherit the button's
    // visual-state foreground so hover/pressed colours also apply to the caption.
    out_label = TextBlock{};
    out_label.Text(hs(caption));
    out_label.FontSize(12.5);
    out_label.FontWeight(winrt::Windows::UI::Text::FontWeights::SemiBold());
    out_label.TextWrapping(TextWrapping::NoWrap);
    out_label.VerticalAlignment(VerticalAlignment::Center);
    content.Children().Append(out_icon);
    content.Children().Append(out_label);

    Button b{};
    b.Content(content);
    b.MinWidth(0);
    b.MinHeight(32);
    b.Padding(Thickness{11, 5, 11, 5});
    b.CornerRadius(CornerRadius{16, 16, 16, 16});
    b.HorizontalContentAlignment(HorizontalAlignment::Center);
    b.VerticalContentAlignment(VerticalAlignment::Center);
    b.HorizontalAlignment(HorizontalAlignment::Left);
    b.VerticalAlignment(VerticalAlignment::Center);
    paint_video_action(b, out_icon, out_label, tone);
    return b;
}

// Material Design thumb vectors (Apache-2.0), the same artwork the Android client gets from
// Icons.Outlined/Filled.ThumbUp / ThumbDown. A PathIcon lets the rating pill swap between the
// outline and filled variants when the account state changes.
constexpr wchar_t kThumbUpOutlined[] =
    L"M9 21h9c.83 0 1.54-.5 1.84-1.22l3.02-7.05c.09-.23.14-.47.14-.73v-2c0-1.1-.9-2-2-2h-6.31"
    L"l.95-4.57.03-.32c0-.41-.17-.79-.44-1.06L14.17 1 7.58 7.59C7.22 7.95 7 8.45 7 9v10c0 1.1.9 2 2 2"
    L"zM9 9l4.34-4.34L12 10h9v2l-3 7H9V9zM1 9h4v12H1z";
constexpr wchar_t kThumbUpFilled[] =
    L"M1 21h4V9H1v12zm22-11c0-1.1-.9-2-2-2h-6.31l.95-4.57.03-.32c0-.41-.17-.79-.44-1.06L14.17 1 "
    L"7.59 7.59C7.22 7.95 7 8.45 7 9v10c0 1.1.9 2 2 2h9c.83 0 1.54-.5 1.84-1.22l3.02-7.05c.09-.23.14"
    L"-.47.14-.73v-2z";
constexpr wchar_t kThumbDownOutlined[] =
    L"M15 3H6c-.83 0-1.54.5-1.84 1.22l-3.02 7.05c-.09.23-.14.47-.14.73v2c0 1.1.9 2 2 2h6.31l-.95 4.57"
    L"-.03.32c0 .41.17.79.44 1.06L9.83 23l6.59-6.59c.36-.36.58-.86.58-1.41V5c0-1.1-.9-2-2-2zm0 12"
    L"-4.34 4.34L12 14H3v-2l3-7h9v10zm4-12h4v12h-4z";
constexpr wchar_t kThumbDownFilled[] =
    L"M15 3H6c-.83 0-1.54.5-1.84 1.22l-3.02 7.05c-.09.23-.14.47-.14.73v2c0 1.1.9 2 2 2h6.31l-.95 4.57"
    L"-.03.32c0 .41.17.79.44 1.06L9.83 23l6.59-6.59c.36-.36.58-.86.58-1.41V5c0-1.1-.9-2-2-2zm4 0v12h4V3h-4z";

Geometry thumb_geometry(bool thumbs_up, bool filled) {
    const wchar_t* data = thumbs_up ? (filled ? kThumbUpFilled : kThumbUpOutlined)
                                    : (filled ? kThumbDownFilled : kThumbDownOutlined);
    try {
        // XamlBindingHelper runs the same path-markup converter the XAML Data="..." attribute uses.
        // Do not take the Geometry from a XamlReader-loaded PathIcon: that Geometry is still owned
        // by the temporary icon and assigning it to another PathIcon throws E_INVALIDARG.
        return winrt::Microsoft::UI::Xaml::Markup::XamlBindingHelper::ConvertValue(
                   winrt::xaml_typename<Geometry>(), box_value(winrt::hstring(data)))
            .try_as<Geometry>();
    } catch (...) {
        return nullptr;
    }
}

PathIcon make_thumb_icon(bool thumbs_up, bool filled) {
    PathIcon ic;
    ic.Data(thumb_geometry(thumbs_up, filled));
    ic.HorizontalAlignment(HorizontalAlignment::Center);
    ic.VerticalAlignment(VerticalAlignment::Center);
    return ic;
}

// PathIcon hands its geometry straight to a Path whose Stretch stays None, so the Material
// glyphs (drawn on a 24x24 canvas) would be cropped by a 16x16 PathIcon box. Keep the icon at
// its natural size and let a 16x16 Viewbox fit the whole glyph.
Viewbox wrap_thumb_icon(const PathIcon& icon_element) {
    Viewbox frame;
    frame.Width(16);
    frame.Height(16);
    frame.Stretch(Stretch::Uniform);
    frame.HorizontalAlignment(HorizontalAlignment::Center);
    frame.VerticalAlignment(VerticalAlignment::Center);
    frame.Child(icon_element);
    return frame;
}

// Rating pill (ported 1:1 from the Android VideoRatingButtons): both halves share one neutral
// surface separated by a hairline divider. The accent is intentionally not used here: the like
// half owns green hover/pressed/selected colours, the dislike half owns red ones, and each half
// reacts to the pointer on its own.
void paint_rating_half(const Button& button, const PathIcon& icon_element, const TextBlock& label,
                       bool like_side, bool selected) {
    if (!button) return;
    const Palette pal = palette();
    const PaletteColor accent = like_side ? pal.success : pal.danger;
    const PaletteColor hover = like_side ? pal.success_hover : pal.danger_hover;
    const PaletteColor pressed = like_side ? pal.success_pressed : pal.danger_pressed;
    const PaletteColor bg = selected ? (like_side ? pal.success_soft : pal.danger_soft) : pal.surface_alt;
    const PaletteColor fg = selected ? accent : pal.text_muted;
    if (icon_element) icon_element.Foreground(brush(fg));
    if (label) label.Foreground(brush(fg));
    button.Background(brush(bg));
    button.Foreground(brush(fg));
    auto res = button.Resources();
    res.Insert(box_value(L"ButtonBackgroundPointerOver"), brush(hover));
    res.Insert(box_value(L"ButtonBackgroundPressed"), brush(pressed));
    res.Insert(box_value(L"ButtonBackgroundDisabled"), brush(bg));
    res.Insert(box_value(L"ButtonForegroundPointerOver"), brush(fg));
    res.Insert(box_value(L"ButtonForegroundPressed"), brush(fg));
    res.Insert(box_value(L"ButtonForegroundDisabled"), brush(pal.text_muted));
}

Button make_rating_half(bool like_side, PathIcon& out_icon, TextBlock& out_label) {
    out_label = nullptr;
    out_icon = make_thumb_icon(like_side, false);

    Button b{};
    b.MinWidth(0);
    b.MinHeight(0);
    b.Height(32);
    b.BorderThickness(Thickness{0, 0, 0, 0});
    b.HorizontalContentAlignment(HorizontalAlignment::Center);
    b.VerticalContentAlignment(VerticalAlignment::Center);
    b.HorizontalAlignment(HorizontalAlignment::Left);
    b.VerticalAlignment(VerticalAlignment::Center);
    if (like_side) {
        // Height 32dp, padding start 10 / end 8 / top 6 / bottom 6, 16dp outline icon, 4dp gap,
        // labelMedium (12sp, Medium, +0.5sp tracking) — the Android layout values.
        StackPanel content;
        content.Orientation(Orientation::Horizontal);
        content.Spacing(4.0);
        content.VerticalAlignment(VerticalAlignment::Center);
        content.Children().Append(wrap_thumb_icon(out_icon));
        out_label = text(std::string{}, 12.0, false, false);
        out_label.FontWeight(winrt::Windows::UI::Text::FontWeights::Medium());
        out_label.CharacterSpacing(42);
        out_label.VerticalAlignment(VerticalAlignment::Center);
        content.Children().Append(out_label);
        b.Content(content);
        b.Padding(Thickness{10, 6, 8, 6});
        b.CornerRadius(CornerRadius{16, 0, 0, 16});
    } else {
        // 34dp wide, icon only, rounded on the trailing side.
        b.Content(wrap_thumb_icon(out_icon));
        b.Padding(Thickness{0, 0, 0, 0});
        b.Width(34);
        b.CornerRadius(CornerRadius{0, 16, 16, 0});
    }
    paint_rating_half(b, out_icon, out_label, like_side, false);
    return b;
}

// The collapsed description joins source paragraphs (the web uses pre-line only in its
// expanded state) into one naturally wrapped, three-line clamped block.
std::string collapsed_introduction(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        const char c = raw[i];
        if (c == '\r' || c == '\n') {
            if (c == '\r' && i + 1 < raw.size() && raw[i + 1] == '\n') ++i;
            if (!out.empty() && out.back() != ' ') out.push_back(' ');
        } else {
            out.push_back(c);
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

// Transparent text link: accent on hover, underlined while hovered.
Button text_link_button(std::string label, double font_size = 13.0, bool bold = false, bool muted = false) {
    auto const pal = palette();
    Button b;
    TextBlock tb = text(label, font_size, bold, muted);
    tb.TextWrapping(TextWrapping::Wrap);
    b.Content(tb);
    b.Padding(Thickness{0, 0, 0, 0});
    b.MinWidth(0);
    b.MinHeight(0);
    b.Background(brush(0x000000, 0.0));
    b.BorderThickness(Thickness{0, 0, 0, 0});
    b.HorizontalAlignment(HorizontalAlignment::Left);
    b.VerticalAlignment(VerticalAlignment::Center);
    b.HorizontalContentAlignment(HorizontalAlignment::Left);
    b.VerticalContentAlignment(VerticalAlignment::Center);
    auto res = b.Resources();
    res.Insert(box_value(L"ButtonBackgroundPointerOver"), brush(0x000000, 0.0));
    res.Insert(box_value(L"ButtonBackgroundPressed"), brush(0x000000, 0.0));
    res.Insert(box_value(L"ButtonBackgroundDisabled"), brush(0x000000, 0.0));
    res.Insert(box_value(L"ButtonBorderBrushPointerOver"), brush(0x000000, 0.0));
    res.Insert(box_value(L"ButtonBorderBrushPressed"), brush(0x000000, 0.0));
    res.Insert(box_value(L"ButtonForegroundPointerOver"), brush(pal.accent));
    res.Insert(box_value(L"ButtonForegroundPressed"), brush(pal.accent));
    res.Insert(box_value(L"ButtonForegroundDisabled"), brush(pal.text_muted));
    b.PointerEntered([tb](IInspectable const&, winrt::Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const&) {
        try {
            tb.TextDecorations(winrt::Windows::UI::Text::TextDecorations::Underline);
        } catch (...) {
        }
    });
    b.PointerExited([tb](IInspectable const&, winrt::Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const&) {
        try {
            tb.TextDecorations(winrt::Windows::UI::Text::TextDecorations::None);
        } catch (...) {
        }
    });
    return b;
}

// A flat text tab; the active one is accent-coloured. Keep the same font weight in both
// states: "SemiBold" has no CJK face in Microsoft YaHei UI, so DirectWrite falls back to the
// real Bold face, whose glyphs at 15px are shorter and much heavier than Regular. Switching
// weight on selection therefore makes the label look squashed and its strokes blotchy.
Button tab_text_button(std::string label, bool active) {
    auto const pal = palette();
    Button b = ghost_button(std::move(label), 15.0);
    b.Padding(Thickness{4, 6, 4, 6});
    b.MinWidth(0);
    b.Background(brush(0x000000, 0.0));
    b.BorderThickness(Thickness{0, 0, 0, 0});
    b.Foreground(brush(active ? pal.accent : pal.text_muted));
    b.FontWeight(winrt::Windows::UI::Text::FontWeights::Normal());
    auto res = b.Resources();
    res.Insert(box_value(L"ButtonForegroundPointerOver"), brush(pal.accent));
    res.Insert(box_value(L"ButtonForegroundPressed"), brush(pal.accent));
    res.Insert(box_value(L"ButtonBackgroundPointerOver"), brush(0x000000, 0.0));
    res.Insert(box_value(L"ButtonBackgroundPressed"), brush(0x000000, 0.0));
    return b;
}

// ---- Overlay chrome helpers -------------------------------------------------------------

constexpr double kSpeedOptions[] = {0.5, 0.75, 1.0, 1.25, 1.5, 1.75, 2.0};

std::string rate_label(double rate) {
    std::ostringstream out;
    out << std::fixed << std::setprecision(2) << rate;
    std::string s = out.str();
    while (s.size() > 3 && s.back() == '0') s.pop_back();
    if (!s.empty() && s.back() == '.') s.push_back('0');
    return s + "x";
}

void style_overlay_button(Button const& b) {
    b.Background(brush(0x000000, 0.0));
    b.Foreground(brush(0xFFFFFF));
    b.BorderThickness(Thickness{0, 0, 0, 0});
    b.CornerRadius(CornerRadius{6, 6, 6, 6});
    b.MinWidth(0);
    b.MinHeight(0);
    b.HorizontalContentAlignment(HorizontalAlignment::Center);
    b.VerticalContentAlignment(VerticalAlignment::Center);
    auto res = b.Resources();
    res.Insert(winrt::box_value(L"ButtonBackgroundPointerOver"), brush(0xFFFFFF, 0.16));
    res.Insert(winrt::box_value(L"ButtonBackgroundPressed"), brush(0xFFFFFF, 0.10));
    res.Insert(winrt::box_value(L"ButtonBackgroundDisabled"), brush(0x000000, 0.0));
    res.Insert(winrt::box_value(L"ButtonForegroundPointerOver"), brush(0xFFFFFF));
    res.Insert(winrt::box_value(L"ButtonForegroundPressed"), brush(0xFFFFFF));
    res.Insert(winrt::box_value(L"ButtonForegroundDisabled"), brush(0xFFFFFF, 0.4));
}

Button overlay_icon_button(std::wstring glyph, std::wstring tooltip, FontIcon* out_icon,
                           double glyph_size = 18.0) {
    Button b;
    FontIcon ic;
    ic.Glyph(glyph);
    ic.FontSize(glyph_size);
    ic.Foreground(brush(0xFFFFFF));
    b.Content(ic);
    b.Width(34);
    b.Height(34);
    b.Padding(Thickness{0, 0, 0, 0});
    style_overlay_button(b);
    if (!tooltip.empty()) {
        ToolTipService::SetToolTip(b, winrt::box_value(hs(utf8(tooltip))));
        winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(b, hs(utf8(tooltip)));
    }
    if (out_icon) *out_icon = ic;
    return b;
}

Button overlay_text_button(std::wstring label, std::wstring tooltip, double font_size = 12.0) {
    Button b;
    b.Content(winrt::box_value(hs(utf8(label))));
    b.FontSize(font_size);
    b.Height(32);
    b.Padding(Thickness{9, 0, 9, 0});
    style_overlay_button(b);
    if (!tooltip.empty()) {
        ToolTipService::SetToolTip(b, winrt::box_value(hs(utf8(tooltip))));
        winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(b, hs(utf8(tooltip)));
    }
    return b;
}

// Circular avatar: real proxied image when available, otherwise an initial tile.
UIElement avatar_for(const std::string& url, const std::string& name, double size) {
    if (!url.empty()) return round_image(url, size, size, size / 2.0);
    auto const pal = palette();
    Border b;
    b.Width(size);
    b.Height(size);
    b.CornerRadius(CornerRadius{size / 2.0, size / 2.0, size / 2.0, size / 2.0});
    b.Background(brush(pal.accent_soft));
    b.VerticalAlignment(VerticalAlignment::Top);
    std::wstring w = wstr(name);
    std::wstring initial = w.empty() ? L"?" : w.substr(0, 1);
    TextBlock t = text(utf8(initial), std::max(11.0, size * 0.38), true, false);
    t.Foreground(brush(pal.accent));
    t.HorizontalAlignment(HorizontalAlignment::Center);
    t.VerticalAlignment(VerticalAlignment::Center);
    t.TextAlignment(TextAlignment::Center);
    b.Child(t);
    return b;
}

// The optimistic reaction transition, mirroring Parser::next_reaction (the service returns
// the same shape after a successful like_comment call).
CommentReaction optimistic_reaction(const CommentReaction& a, bool positive) {
    CommentReaction r = a;
    if (a.is_positive && positive) {
        if (a.liked) {
            r.liked = false;
            r.likes_count = std::max<int64_t>(a.likes_count - 1, 0);
            r.likes_sum = a.likes_sum - 1;
        } else {
            r.liked = true;
            r.likes_count = a.likes_count + 1;
            r.likes_sum = a.likes_sum + 1;
        }
    } else if (!a.is_positive && !positive) {
        if (a.disliked) {
            r.disliked = false;
            r.likes_count = a.likes_count + 1;
            r.likes_sum = a.likes_sum + 1;
        } else {
            r.disliked = true;
            r.likes_count = std::max<int64_t>(a.likes_count - 1, 0);
            r.likes_sum = a.likes_sum - 1;
        }
    }
    return r;
}

// A clickable series episode row: enlarged cover + wrapped title + muted meta, light surface.
// The caller wires on_click with the weak_ptr guard.
Button side_link_button(std::string label, double font_size) {
    Button b;
    TextBlock t = text(std::move(label), font_size, true, false);
    t.Foreground(brush(palette().accent));
    t.TextWrapping(TextWrapping::NoWrap);
    t.TextTrimming(TextTrimming::CharacterEllipsis);
    b.Content(t);
    b.Padding(Thickness{0, 1, 0, 1});
    b.MinWidth(0);
    b.MinHeight(0);
    b.HorizontalAlignment(HorizontalAlignment::Left);
    b.VerticalAlignment(VerticalAlignment::Center);
    b.Background(brush(0x000000, 0.0));
    b.BorderThickness(Thickness{0, 0, 0, 0});
    b.CornerRadius(CornerRadius{4, 4, 4, 4});
    auto res = b.Resources();
    const Palette pal = palette();
    res.Insert(box_value(L"ButtonBackgroundPointerOver"), brush(pal.subtle_hover));
    res.Insert(box_value(L"ButtonBackgroundPressed"), brush(pal.subtle_pressed));
    res.Insert(box_value(L"ButtonBackgroundDisabled"), brush(0x000000, 0.0));
    return b;
}

Button media_row_button(const HanimeInfo& item, bool current) {
    auto const pal = palette();
    Button b;
    b.HorizontalAlignment(HorizontalAlignment::Stretch);
    b.HorizontalContentAlignment(HorizontalAlignment::Stretch);
    b.VerticalContentAlignment(VerticalAlignment::Center);
    b.Padding(Thickness{7, 7, 7, 7});
    b.MinHeight(106);
    b.CornerRadius(CornerRadius{8, 8, 8, 8});
    b.BorderThickness(Thickness{1, 1, 1, 1});

    // Do not assign Background / BorderBrush / Foreground as local values here: the default
    // Button template swaps the ContentPresenter's brushes per CommonStates visual state using
    // the Button* theme resources below. Supplying those resources on the button lets every state
    // (Normal / PointerOver / Pressed / Disabled) resolve to a palette colour without a local
    // value shadowing the template's state changes.
    const PaletteColor normal_bg = current ? pal.accent_soft : pal.surface_alt;
    const PaletteColor hover_bg = current ? pal.accent_soft_hover : pal.chip_hover;
    const PaletteColor pressed_bg = current ? pal.accent_soft_hover : pal.chip_pressed;
    const PaletteColor border_color = current ? pal.accent : pal.border;
    auto res = b.Resources();
    res.Insert(box_value(L"ButtonBackground"), brush(normal_bg));
    res.Insert(box_value(L"ButtonBackgroundPointerOver"), brush(hover_bg));
    res.Insert(box_value(L"ButtonBackgroundPressed"), brush(pressed_bg));
    res.Insert(box_value(L"ButtonBackgroundDisabled"), brush(normal_bg));
    res.Insert(box_value(L"ButtonBorderBrush"), brush(border_color));
    res.Insert(box_value(L"ButtonBorderBrushPointerOver"), brush(border_color));
    res.Insert(box_value(L"ButtonBorderBrushPressed"), brush(border_color));
    res.Insert(box_value(L"ButtonBorderBrushDisabled"), brush(border_color));
    res.Insert(box_value(L"ButtonForeground"), brush(pal.text));
    res.Insert(box_value(L"ButtonForegroundPointerOver"), brush(pal.text));
    res.Insert(box_value(L"ButtonForegroundPressed"), brush(pal.text));
    res.Insert(box_value(L"ButtonForegroundDisabled"), brush(pal.text_muted));

    Grid g;
    g.ColumnSpacing(10);
    g.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
    g.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
    // The cover/title/meta are purely presentational: exclude them from hit testing so the Button
    // itself stays the pointer's target. Otherwise crossing from one child (Grid, cover Border,
    // TextBlock) to another raises PointerExited / PointerEntered on the Button, which makes the
    // template flip PointerOver -> Normal while the cursor never left the row.
    g.IsHitTestVisible(false);

    Grid cover_host;
    cover_host.VerticalAlignment(VerticalAlignment::Center);
    Border cover = round_image(item.cover_url, 162, 91.5, 6);
    cover_host.Children().Append(cover);
    if (current) cover_host.Children().Append(video_playing_overlay(6.0));
    g.Children().Append(cover_host);

    StackPanel info;
    info.Spacing(4);
    info.VerticalAlignment(VerticalAlignment::Center);
    info.HorizontalAlignment(HorizontalAlignment::Stretch);

    TextBlock title = wrapped(item.title.empty() ? item.video_code : item.title, 13.5, true);
    title.MaxLines(2);
    title.TextTrimming(TextTrimming::CharacterEllipsis);
    info.Children().Append(title);

    std::string meta;
    if (item.current_artist && !item.current_artist->empty()) meta = *item.current_artist;
    if (item.duration && !item.duration->empty()) {
        if (!meta.empty()) meta += "  ·  ";
        meta += *item.duration;
    }
    if (meta.empty() && item.views && !item.views->empty()) meta = "播放 " + *item.views;
    if (!meta.empty()) {
        TextBlock m = meta_text(meta, 12.0);
        m.TextTrimming(TextTrimming::CharacterEllipsis);
        info.Children().Append(m);
    }
    Grid::SetColumn(info, 1);
    g.Children().Append(info);
    b.Content(g);
    return b;
}

StackPanel centered_status(UIElement content) {
    StackPanel p;
    p.HorizontalAlignment(HorizontalAlignment::Center);
    p.Spacing(8);
    p.Margin(Thickness{0, 14, 0, 14});
    p.Children().Append(content);
    return p;
}

// ---------------------------------------------------------------------------------------------
// The page view. It doubles as the shared state: every async callback captures a weak_ptr,
// locks it on the UI thread and checks alive_ + the request generation before touching XAML.
// ---------------------------------------------------------------------------------------------

// ---------------------------------------------------------------------------------------------
// The page view. It is the shared state for all async work. Workers only touch their own
// copies; results return through ui_post guarded by weak_ptr + generation counters.
// ---------------------------------------------------------------------------------------------

class VideoView final : public View, public std::enable_shared_from_this<VideoView> {
public:
    explicit VideoView(const std::string& video_code);
    void Initialize();
    UIElement Root() override { return root_; }
    void OnNavigatedTo() override;
    void OnNavigatedFrom() override;

private:
    void build_shell_();
    void build_player_ui_();
    void ensure_timer_();
    void apply_layout_(double width);
    void layout_related_(double main_width);
    void update_side_viewport_();
    void update_sticky_side_();
    void reset_sticky_side_();
    void load_detail_();
    void on_detail_loaded_(HanimeVideo v, Settings st);
    void on_detail_error_(const std::string& message);
    void show_detail_loading_();
    void show_detail_error_(const std::string& message);
    void load_local_state_();
    void consider_resume_prompt_();
    void resume_choice_(int mode);
    void save_progress_now_(bool force);

    void setup_versions_();
    void populate_quality_box_();
    int choose_quality_(const std::vector<VideoSource>& sources) const;
    const std::vector<VideoSource>& current_sources_() const;
    void render_content_();

    void ensure_player_();
    void start_source_(bool keep_position);
    void retry_media_();
    void on_media_opened_();
    void on_media_failed_(const std::string& technical);
    void on_media_ended_();
    void show_media_loading_();
    void show_media_error_(const std::string& message);
    void hide_media_overlay_();
    void seek_to_(double seconds);
    double current_position_();
    double current_duration_();
    void on_version_changed_(int index);
    void on_quality_changed_(int index);

    // In-video chrome: presentation modes, transport, settings and context actions.
    bool is_immersive_() const;
    bool is_playing_() const;
    void update_player_chrome_visibility_();
    void track_player_popup_(winrt::Microsoft::UI::Xaml::Controls::Primitives::FlyoutBase const& popup);
    void update_immersive_ui_();
    void enter_theater_();
    void exit_theater_();
    void enter_fullscreen_();
    void exit_fullscreen_();
    void enter_compact_();
    void exit_compact_();
    void exit_current_mode_();
    void update_responsive_controls_(double width);
    void update_transport_ui_();
    void begin_progress_drag_();
    void finish_progress_drag_(bool commit_seek);
    void toggle_play_pause_();
    void toggle_mute_();
    void set_playback_rate_(double rate);
    void set_volume_(double value);
    void set_picture_mode_(int mode);
    void toggle_stats_();
    void update_stats_text_();
    void sync_speed_ui_();
    void sync_picture_ui_();
    void update_context_state_();
    void build_context_menu_();
    void build_settings_flyout_();
    void build_settings_menu_();
    void reload_video_();
    void copy_watch_url_();
    void copy_source_link_();
    std::string current_source_url_() const;
    void copy_to_clipboard_(const std::string& value, const std::string& done);
    void open_settings_flyout_();
    void take_screenshot_();

    UIElement build_actions_();
    UIElement build_controls_();
    UIElement build_title_();
    UIElement build_playlist_picker_();
    UIElement build_download_picker_();
    UIElement build_body_();
    UIElement build_side_();
    UIElement build_info_();
    UIElement build_tags_();
    Grid build_related_();
    UIElement build_comments_();

    void toggle_subscribe_();
    void toggle_favorite_();
    void toggle_dislike_();
    void apply_rate_transition_(bool positive);
    void toggle_watch_later_();
    void update_action_ui_();
    void set_info_tab_(bool related);
    void layout_tags_(double available);
    void toggle_intro_();
    void update_picker_layout_();
    void toggle_playlist_picker_();
    void load_playlists_();
    void render_playlist_picker_();
    void toggle_download_picker_();
    void render_download_picker_();
    void start_download_(int source_index);
    void add_to_playlist_(const std::string& list_code, const std::string& title);
    void create_playlist_and_add_();
    std::string playlist_csrf_() const;

    void load_comments_(bool reset);
    void on_comments_loaded_(bool reset, CommentPage page);
    void on_comments_error_(bool reset, const std::string& code, const std::string& message);
    void render_comments_list_();
    UIElement make_comment_card_(const VideoComment& comment);
    UIElement make_reply_row_(const VideoComment& reply);
    UIElement make_comment_card_impl_(const VideoComment& comment, bool nested);
    void load_replies_(const std::string& key);
    void toggle_replies_(const std::string& key);
    void submit_comment_();
    void submit_reply_(const std::string& key);
    void toggle_reaction_(const std::string& key, bool positive);
    void on_comment_posted_(CommentPosted posted);
    void update_comment_counter_();
    void update_compose_state_();
    bool comments_logged_in_() const;
    std::string current_csrf_() const;
    std::string current_user_id_() const;
    const VideoComment* find_comment_(const std::string& key) const;
    std::string reply_parent_of_(const VideoComment& c) const;
    bool is_expanded_(const std::string& key) const;
    void toast_(const std::string& message);
    void login_prompt_(const std::string& message);

    std::string code_;
    HanimeVideo video_;
    bool video_loaded_ = false;
    bool detail_loading_ = false;
    std::string detail_error_;
    bool started_ = false;
    uint64_t detail_gen_ = 0;
    std::atomic<bool> alive_{true};

    bool remember_progress_ = true;
    std::string preferred_quality_ = "auto";
    double resume_seconds_ = 0.0;
    bool resume_decided_ = false;

    std::vector<VideoVersion> versions_;
    int version_index_ = 0;
    int quality_index_ = 0;
    bool suppress_version_ = false;
    bool suppress_quality_ = false;

    MediaPlayerElement player_element_{nullptr};
    MediaPlayer player_{nullptr};
    bool media_opened_once_ = false;
    bool media_ready_ = false;
    bool media_failed_ = false;
    double media_duration_secs_ = 0.0;
    double failure_position_ = 0.0;
    std::optional<double> pending_seek_;
    winrt::Microsoft::UI::Xaml::DispatcherTimer timer_{nullptr};
    int timer_ticks_ = 0;

    Border resume_prompt_{nullptr};
    TextBlock resume_text_{nullptr};

    Grid root_{nullptr};
    ScrollViewer page_scroll_{nullptr};
    StackPanel page_panel_{nullptr};
    Border player_border_{nullptr};
    Grid media_overlay_{nullptr};
    StackPanel media_overlay_loading_{nullptr};
    StackPanel media_overlay_error_{nullptr};
    TextBlock media_error_text_{nullptr};
    Button media_retry_button_{nullptr};
    Grid body_grid_{nullptr};
    ColumnDefinition body_side_col_{nullptr};
    StackPanel main_col_{nullptr};
    // The series panel lives in a fixed-height Grid: the header takes an Auto row and the
    // episode ScrollViewer a Star row, so it always receives a finite viewport height and
    // scrolls internally instead of growing past the window.
    Grid side_col_{nullptr};
    Border side_frame_{nullptr};
    ScrollViewer side_list_{nullptr};
    // Sticky sidebar: it stays inside the page ScrollViewer and only receives a vertical
    // Translation while it is pinned. The Translation is driven by a composition expression
    // on the ScrollViewer's manipulation Translation, so it is applied in the same frame as
    // the scroll instead of lagging behind a UI-thread TranslateTransform update.
    TranslateTransform sticky_side_transform_{nullptr};
    winrt::Microsoft::UI::Composition::Visual side_visual_{nullptr};
    winrt::Microsoft::UI::Composition::CompositionPropertySet scroll_manip_{nullptr};
    winrt::Microsoft::UI::Composition::ExpressionAnimation sticky_expr_{nullptr};
    double sticky_pin_offset_ = -1.0;
    TextBlock version_label_{nullptr};
    ComboBox version_box_{nullptr};
    ComboBox quality_box_{nullptr};
    bool narrow_mode_applied_ = false;
    double player_height_ = 460.0;

    // Custom player chrome (kept as members so state survives retries and mode changes).
    Grid player_stage_{nullptr};
    Border video_click_catcher_{nullptr};
    Grid player_top_bar_{nullptr};
    TextBlock top_title_text_{nullptr};
    Button top_exit_button_{nullptr};
    Border player_bottom_bar_{nullptr};
    TextBlock time_text_{nullptr};
    Slider progress_slider_{nullptr};
    Button play_button_{nullptr};
    FontIcon play_icon_{nullptr};
    Button skip_back_button_{nullptr};
    Button skip_forward_button_{nullptr};
    Button speed_button_{nullptr};
    Button volume_button_{nullptr};
    FontIcon volume_icon_{nullptr};
    Slider volume_slider_{nullptr};
    Button settings_button_{nullptr};
    Button mini_button_{nullptr};
    Button theater_button_{nullptr};
    Button fullscreen_button_{nullptr};
    FontIcon fullscreen_icon_{nullptr};
    Flyout settings_flyout_{nullptr};
    Flyout volume_flyout_{nullptr};
    MenuFlyout settings_menu_{nullptr};
    MenuFlyoutItem settings_small_window_item_{nullptr};
    HyperlinkButton volume_mute_button_{nullptr};
    TextBlock volume_value_text_{nullptr};
    MenuFlyout speed_flyout_{nullptr};
    MenuFlyout context_menu_{nullptr};
    Border stats_backdrop_{nullptr};
    TextBlock stats_text_{nullptr};
    ToggleMenuFlyoutItem stats_menu_item_{nullptr};
    ToggleMenuFlyoutItem mute_menu_item_{nullptr};
    ComboBox settings_speed_box_{nullptr};
    ComboBox settings_picture_box_{nullptr};
    Slider settings_volume_slider_{nullptr};
    TextBlock settings_volume_label_{nullptr};
    CheckBox settings_stats_check_{nullptr};
    std::vector<ToggleMenuFlyoutItem> speed_menu_items_;
    std::vector<ToggleMenuFlyoutItem> context_speed_items_;
    std::vector<ToggleMenuFlyoutItem> context_picture_items_;
    bool suppress_volume_ = false;
    bool suppress_settings_volume_ = false;
    bool suppress_speed_ = false;
    bool suppress_picture_ = false;
    bool stats_visible_ = false;
    bool slider_dragging_ = false;
    bool suppress_progress_ = false;
    bool slider_resume_after_drag_ = false;
    std::optional<double> slider_seek_target_;
    std::chrono::steady_clock::time_point slider_seek_deadline_{};
    bool pointer_in_player_ = false;
    double playback_rate_ = 1.0;
    double volume_ = 0.8;
    bool muted_ = false;
    int picture_mode_ = 0;
    winrt::Microsoft::UI::Xaml::DispatcherTimer tap_timer_{nullptr};
    bool player_in_root_ = false;
    bool theater_mode_ = false;
    bool fullscreen_mode_ = false;
    bool compact_mode_ = false;
    bool theater_before_fullscreen_ = false;
    bool fullscreen_before_compact_ = false;
    bool theater_before_compact_ = false;
    StackPanel player_section_{nullptr};

    Button subscribe_button_{nullptr};
    FontIcon subscribe_icon_{nullptr};
    TextBlock subscribe_label_{nullptr};
    bool subscribe_busy_ = false;
    Button favorite_button_{nullptr};
    PathIcon favorite_icon_{nullptr};
    TextBlock favorite_label_{nullptr};
    Button dislike_button_{nullptr};
    PathIcon dislike_icon_{nullptr};
    TextBlock dislike_label_{nullptr};
    Button watch_button_{nullptr};
    FontIcon watch_icon_{nullptr};
    TextBlock watch_label_{nullptr};
    Button playlist_button_{nullptr};
    FontIcon playlist_icon_{nullptr};
    TextBlock playlist_label_{nullptr};
    Button download_button_{nullptr};
    FontIcon download_icon_{nullptr};
    TextBlock download_label_{nullptr};
    bool favorite_busy_ = false;
    bool dislike_busy_ = false;
    bool watch_busy_ = false;
    bool playlist_busy_ = false;
    StackPanel picker_host_{nullptr};
    Border playlist_picker_{nullptr};
    StackPanel playlist_picker_body_{nullptr};
    Border download_picker_{nullptr};
    StackPanel download_picker_body_{nullptr};
    TextBox new_playlist_box_{nullptr};
    bool playlists_loaded_ = false;
    bool playlists_loading_ = false;
    std::string playlists_error_;
    PlaylistsResult playlists_{};
    std::string pending_created_title_;

    // Work-info block (formerly split between the title header, the side "作品信息" card and
    // the separate "作品介绍" section).
    TextBlock intro_body_{nullptr};
    std::string intro_original_;
    bool intro_expanded_ = false;
    Grid tags_grid_{nullptr};
    std::vector<std::pair<Button, double>> tag_chips_;

    // Main-column tabs: comments (default) and related recommendations.
    Button comments_tab_button_{nullptr};
    Button related_tab_button_{nullptr};
    StackPanel comments_panel_{nullptr};
    Grid related_panel_{nullptr};
    std::vector<Button> related_cards_;
    bool related_simplified_ = false;
    bool related_tab_active_ = false;
    bool has_side_panel_ = false;

    StackPanel comments_list_{nullptr};
    TextBlock comments_count_label_{nullptr};
    TextBox comment_box_{nullptr};
    TextBlock comment_counter_{nullptr};
    Button post_button_{nullptr};
    TextBlock compose_hint_{nullptr};
    Button compose_login_button_{nullptr};
    std::vector<VideoComment> comments_;
    bool comments_loaded_ = false;
    bool comments_loading_ = false;
    bool comments_has_more_ = false;
    std::optional<uint32_t> comments_next_offset_;
    std::optional<uint32_t> comments_total_;
    std::string comments_error_;
    std::string comments_auth_code_;
    std::string comments_more_error_;
    uint64_t comments_gen_ = 0;
    std::string comment_csrf_;
    std::string comment_user_id_;
    std::unordered_map<std::string, CommentReaction> reactions_;
    std::unordered_map<std::string, uint64_t> reaction_token_;
    std::unordered_set<std::string> reaction_busy_;
    uint64_t reaction_seq_ = 0;
    std::unordered_map<std::string, std::vector<VideoComment>> replies_cache_;
    std::unordered_map<std::string, std::string> replies_error_;
    std::unordered_set<std::string> expanded_;
    std::unordered_set<std::string> replies_loading_;
    std::unordered_map<std::string, std::string> reply_drafts_;
    std::unordered_set<std::string> reply_sending_;
    bool posting_comment_ = false;
};

// ---------------------------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------------------------

VideoView::VideoView(const std::string& video_code) : code_(video_code) {
    alive_.store(true);
}

void VideoView::Initialize() {
    // build_shell_ registers callbacks that hold weak_from_this(). Those must be created
    // after make_shared has assigned ownership, otherwise they expire immediately.
    build_shell_();
}

void VideoView::OnNavigatedTo() {
    if (started_) return;
    started_ = true;
    load_detail_();
    load_local_state_();
}

void VideoView::OnNavigatedFrom() {
    bool was_alive = alive_.exchange(false);
    if (!was_alive) return;

    save_progress_now_(true);

    // Leave any presentation mode before the page goes away; the host would otherwise keep the
    // window in theater/fullscreen/compact state after navigating to another page.
    if (theater_mode_ || fullscreen_mode_ || compact_mode_ || player_in_root_) {
        theater_mode_ = false;
        fullscreen_mode_ = false;
        compact_mode_ = false;
        theater_before_fullscreen_ = false;
        fullscreen_before_compact_ = false;
        theater_before_compact_ = false;
        try {
            host().set_compact_overlay(false);
        } catch (...) {
        }
        try {
            host().set_window_fullscreen(false);
        } catch (...) {
        }
        try {
            host().set_video_theater(false);
        } catch (...) {
        }
        try {
            if (player_in_root_ && root_ && player_section_) {
                if (root_.Children().Size() > 0) root_.Children().RemoveAtEnd();
                player_section_.Children().Append(player_border_);
            }
            player_in_root_ = false;
            if (page_scroll_) page_scroll_.Visibility(Visibility::Visible);
        } catch (...) {
        }
    }
    if (tap_timer_) {
        try {
            tap_timer_.Stop();
        } catch (...) {
        }
        tap_timer_ = nullptr;
    }

    if (timer_) {
        try {
            timer_.Stop();
        } catch (...) {
        }
        timer_ = nullptr;
    }
    slider_dragging_ = false;
    slider_resume_after_drag_ = false;
    slider_seek_target_.reset();
    ++detail_gen_;
    ++comments_gen_;
    ++reaction_seq_;
    pending_seek_.reset();

    try {
        if (player_) {
            player_.Pause();
            player_.Source(nullptr);
        }
    } catch (...) {
    }
    try {
        if (player_element_) player_element_.SetMediaPlayer(nullptr);
    } catch (...) {
    }
    player_ = nullptr;
    media_ready_ = false;
    try {
        if (resume_prompt_) resume_prompt_.Visibility(Visibility::Collapsed);
        if (media_overlay_) media_overlay_.Visibility(Visibility::Collapsed);
    } catch (...) {
    }
    reactions_.clear();
    reaction_busy_.clear();
    reaction_token_.clear();
    replies_loading_.clear();
    reply_sending_.clear();
}

// ---------------------------------------------------------------------------------------------
// Shell and player chrome
// ---------------------------------------------------------------------------------------------

void VideoView::build_shell_() {
    auto const pal = palette();
    root_ = Grid{};
    root_.Background(brush(pal.bg));

    page_panel_ = StackPanel{};
    page_panel_.Spacing(18.0);
    page_panel_.Margin(Thickness{0, 22, 0, 44});
    page_panel_.MaxWidth(kVideoMaxWidth);
    page_panel_.HorizontalAlignment(HorizontalAlignment::Center);
    page_panel_.Width(1100.0);

    page_scroll_ = ScrollViewer{};
    page_scroll_.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
    page_scroll_.HorizontalScrollMode(ScrollMode::Disabled);
    page_scroll_.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
    page_scroll_.VerticalScrollMode(ScrollMode::Auto);
    page_scroll_.Content(page_panel_);
    root_.Children().Append(page_scroll_);

    build_player_ui_();

    std::weak_ptr<VideoView> weak = weak_from_this();
    root_.Loaded([weak](IInspectable const&, RoutedEventArgs const&) {
        if (auto self = weak.lock()) {
            if (!self->alive_.load()) return;
            self->update_sticky_side_();
        }
    });
    page_panel_.LayoutUpdated([weak](IInspectable const&, IInspectable const&) {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->update_sticky_side_();
        }
    });
    page_scroll_.ViewChanged(
        [weak](IInspectable const&, ScrollViewerViewChangedEventArgs const&) {
            if (auto self = weak.lock()) {
                // With the composition expression in place no per-frame work is needed; this
                // only keeps the Transform fallback alive if composition setup failed.
                if (self->alive_.load() && !self->sticky_expr_) self->update_sticky_side_();
            }
        });
    page_scroll_.SizeChanged([weak](IInspectable const&, SizeChangedEventArgs const&) {
        if (auto self = weak.lock()) {
            if (!self->alive_.load()) return;
            self->update_side_viewport_();
            self->update_sticky_side_();
        }
    });
    root_.SizeChanged([weak](IInspectable const&, SizeChangedEventArgs const& args) {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->apply_layout_(args.NewSize().Width);
        }
    });
    show_detail_loading_();
}

void VideoView::build_player_ui_() {
    media_overlay_ = Grid{};
    media_overlay_.Background(brush(0x000000, 0.68));
    media_overlay_.Visibility(Visibility::Collapsed);

    media_overlay_loading_ = StackPanel{};
    media_overlay_loading_.HorizontalAlignment(HorizontalAlignment::Center);
    media_overlay_loading_.VerticalAlignment(VerticalAlignment::Center);
    media_overlay_loading_.Spacing(12);
    {
        ProgressRing ring = spinner(32.0);
        ring.HorizontalAlignment(HorizontalAlignment::Center);
        media_overlay_loading_.Children().Append(ring);
        TextBlock label = text("正在准备播放…", 14.0, false, false);
        label.Foreground(brush(0xFFFFFF, 0.92));
        label.HorizontalAlignment(HorizontalAlignment::Center);
        media_overlay_loading_.Children().Append(label);
    }
    media_overlay_.Children().Append(media_overlay_loading_);

    media_overlay_error_ = StackPanel{};
    media_overlay_error_.HorizontalAlignment(HorizontalAlignment::Center);
    media_overlay_error_.VerticalAlignment(VerticalAlignment::Center);
    media_overlay_error_.Spacing(10);
    media_overlay_error_.MaxWidth(560);
    media_overlay_error_.Visibility(Visibility::Collapsed);
    {
        TextBlock title = text("播放遇到问题", 16.0, true, false);
        title.Foreground(brush(0xFFFFFF, 0.96));
        title.HorizontalAlignment(HorizontalAlignment::Center);
        media_overlay_error_.Children().Append(title);

        media_error_text_ = wrapped("视频加载失败，请检查网络后重试。", 13.5);
        media_error_text_.Foreground(brush(0xFFFFFF, 0.86));
        media_error_text_.TextAlignment(TextAlignment::Center);
        media_error_text_.HorizontalAlignment(HorizontalAlignment::Center);
        media_error_text_.MaxWidth(520);
        media_overlay_error_.Children().Append(media_error_text_);

        media_retry_button_ = button("重试播放", true, 13.5);
        media_retry_button_.HorizontalAlignment(HorizontalAlignment::Center);
        std::weak_ptr<VideoView> weak = weak_from_this();
        on_click(media_retry_button_, [weak]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->retry_media_();
            }
        });
        media_overlay_error_.Children().Append(media_retry_button_);
    }
    media_overlay_.Children().Append(media_overlay_error_);

    player_element_ = MediaPlayerElement{};
    player_element_.AreTransportControlsEnabled(false);
    player_element_.AutoPlay(true);
    player_element_.Stretch(winrt::Microsoft::UI::Xaml::Media::Stretch::Uniform);
    player_element_.HorizontalAlignment(HorizontalAlignment::Stretch);
    player_element_.VerticalAlignment(VerticalAlignment::Stretch);

    player_stage_ = Grid{};
    player_stage_.Background(brush(0x000000));
    player_stage_.Children().Append(player_element_);

    std::weak_ptr<VideoView> weak = weak_from_this();

    // Transparent click layer over the video surface: single click (after a short delay so a
    // double click can cancel it) toggles playback; double click enters full screen.
    video_click_catcher_ = Border{};
    video_click_catcher_.Background(brush(0x000000, 0.01));
    video_click_catcher_.HorizontalAlignment(HorizontalAlignment::Stretch);
    video_click_catcher_.VerticalAlignment(VerticalAlignment::Stretch);
    video_click_catcher_.Tapped([weak](IInspectable const&, winrt::Microsoft::UI::Xaml::Input::TappedRoutedEventArgs const&) {
        if (auto self = weak.lock()) {
            if (!self->alive_.load()) return;
            if (!self->tap_timer_) {
                self->tap_timer_ = winrt::Microsoft::UI::Xaml::DispatcherTimer{};
                self->tap_timer_.Interval(TimeSpan{2200000LL});
                self->tap_timer_.Tick([weak](IInspectable const&, IInspectable const&) {
                    if (auto s = weak.lock()) {
                        if (s->tap_timer_) s->tap_timer_.Stop();
                        if (s->alive_.load()) s->toggle_play_pause_();
                    }
                });
            }
            self->tap_timer_.Stop();
            self->tap_timer_.Start();
        }
    });
    video_click_catcher_.DoubleTapped([weak](IInspectable const&, winrt::Microsoft::UI::Xaml::Input::DoubleTappedRoutedEventArgs const&) {
        if (auto self = weak.lock()) {
            if (!self->alive_.load()) return;
            if (self->tap_timer_) self->tap_timer_.Stop();
            self->enter_fullscreen_();
        }
    });
    player_stage_.Children().Append(video_click_catcher_);

    // Loading/error overlay sits above the click layer so its buttons stay clickable.
    player_stage_.Children().Append(media_overlay_);

    // Playback statistics (top-left, opt-in from settings or the context menu).
    stats_backdrop_ = Border{};
    stats_backdrop_.Background(brush(0x000000, 0.72));
    stats_backdrop_.CornerRadius(CornerRadius{6, 6, 6, 6});
    stats_backdrop_.Padding(Thickness{10, 8, 10, 8});
    stats_backdrop_.HorizontalAlignment(HorizontalAlignment::Left);
    stats_backdrop_.VerticalAlignment(VerticalAlignment::Top);
    stats_backdrop_.Margin(Thickness{14, 56, 0, 0});
    stats_backdrop_.Visibility(Visibility::Collapsed);
    stats_text_ = text("", 11.5, false, false);
    stats_text_.Foreground(brush(0xFFFFFF, 0.94));
    stats_text_.FontFamily(winrt::Microsoft::UI::Xaml::Media::FontFamily(L"Consolas"));
    stats_backdrop_.Child(stats_text_);
    player_stage_.Children().Append(stats_backdrop_);

    // Top bar shown in theater / fullscreen / compact mode.
    player_top_bar_ = Grid{};
    player_top_bar_.VerticalAlignment(VerticalAlignment::Top);
    player_top_bar_.Padding(Thickness{18, 8, 12, 8});
    player_top_bar_.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
    player_top_bar_.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
    {
        winrt::Microsoft::UI::Xaml::Media::LinearGradientBrush fade;
        fade.StartPoint(winrt::Windows::Foundation::Point{0.0f, 0.0f});
        fade.EndPoint(winrt::Windows::Foundation::Point{0.0f, 1.0f});
        GradientStop a;
        a.Color(color(0x000000, 0.66));
        a.Offset(0.0);
        GradientStop b;
        b.Color(color(0x000000, 0.0));
        b.Offset(1.0);
        fade.GradientStops().Append(a);
        fade.GradientStops().Append(b);
        player_top_bar_.Background(fade);
    }
    top_title_text_ = text("正在播放", 14.0, true, false);
    top_title_text_.Foreground(brush(0xFFFFFF));
    top_title_text_.VerticalAlignment(VerticalAlignment::Center);
    top_title_text_.TextTrimming(TextTrimming::CharacterEllipsis);
    top_title_text_.MaxLines(1);
    top_title_text_.Margin(Thickness{2, 0, 12, 0});
    player_top_bar_.Children().Append(top_title_text_);
    top_exit_button_ = overlay_text_button(L"退出全屏", L"退出全屏 / 全窗口");
    on_click(top_exit_button_, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->exit_current_mode_();
        }
    });
    Grid::SetColumn(top_exit_button_, 1);
    player_top_bar_.Children().Append(top_exit_button_);
    player_top_bar_.Visibility(Visibility::Collapsed);
    player_stage_.Children().Append(player_top_bar_);

    // Bottom transport bar.
    player_bottom_bar_ = Border{};
    player_bottom_bar_.VerticalAlignment(VerticalAlignment::Bottom);
    player_bottom_bar_.HorizontalAlignment(HorizontalAlignment::Stretch);
    player_bottom_bar_.Padding(Thickness{14, 26, 14, 8});
    {
        winrt::Microsoft::UI::Xaml::Media::LinearGradientBrush fade;
        fade.StartPoint(winrt::Windows::Foundation::Point{0.0f, 0.0f});
        fade.EndPoint(winrt::Windows::Foundation::Point{0.0f, 1.0f});
        GradientStop a;
        a.Color(color(0x000000, 0.0));
        a.Offset(0.0);
        GradientStop b;
        b.Color(color(0x000000, 0.88));
        b.Offset(1.0);
        fade.GradientStops().Append(a);
        fade.GradientStops().Append(b);
        player_bottom_bar_.Background(fade);
    }

    progress_slider_ = Slider{};
    progress_slider_.Minimum(0.0);
    progress_slider_.Maximum(1.0);
    progress_slider_.StepFrequency(0.001);
    progress_slider_.IsThumbToolTipEnabled(false);
    progress_slider_.Height(24);
    progress_slider_.ValueChanged([weak](IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::Primitives::RangeBaseValueChangedEventArgs const& args) {
        if (auto self = weak.lock()) {
            if (!self->alive_.load() || self->suppress_progress_) return;
            const double dur = self->current_duration_();
            if (dur > 0.0) {
                const double ratio = std::max(0.0, std::min(1.0, args.NewValue()));
                if (self->time_text_) {
                    self->time_text_.Text(hs(format_duration(static_cast<int64_t>(ratio * dur)) + " / " +
                                             format_duration(static_cast<int64_t>(dur))));
                }
            }
        }
    });
    // The Slider's template is a Thumb that marks PointerPressed / PointerReleased as Handled
    // and captures the pointer, so handlers attached with += never see them (slider_dragging_
    // therefore stayed false: releasing never seeked, and the one-second refresh snapped the
    // thumb back to the old position). AddHandler(..., handledEventsToo = true) receives the
    // events even after the Slider's own class handling.
    progress_slider_.AddHandler(
        winrt::Microsoft::UI::Xaml::UIElement::PointerPressedEvent(),
        winrt::box_value(winrt::Microsoft::UI::Xaml::Input::PointerEventHandler{
            [weak](IInspectable const&, winrt::Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const&) {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->begin_progress_drag_();
                }
            }}),
        true);
    progress_slider_.AddHandler(
        winrt::Microsoft::UI::Xaml::UIElement::PointerReleasedEvent(),
        winrt::box_value(winrt::Microsoft::UI::Xaml::Input::PointerEventHandler{
            [weak](IInspectable const&, winrt::Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const&) {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load() || !self->slider_dragging_) return;
                    self->finish_progress_drag_(true);
                }
            }}),
        true);
    auto on_progress_drag_lost = [weak](IInspectable const&, winrt::Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const&) {
        if (auto self = weak.lock()) {
            if (!self->alive_.load() || !self->slider_dragging_) return;
            self->finish_progress_drag_(true);
        }
    };
    progress_slider_.AddHandler(winrt::Microsoft::UI::Xaml::UIElement::PointerCaptureLostEvent(),
                                winrt::box_value(winrt::Microsoft::UI::Xaml::Input::PointerEventHandler{on_progress_drag_lost}), true);
    progress_slider_.AddHandler(winrt::Microsoft::UI::Xaml::UIElement::PointerCanceledEvent(),
                                winrt::box_value(winrt::Microsoft::UI::Xaml::Input::PointerEventHandler{on_progress_drag_lost}), true);

    Grid bottom_root;
    // Leave a little air between the progress thumb and the transport buttons so the
    // thumb is never visually cut off by the row underneath.
    bottom_root.RowSpacing(8.0);
    bottom_root.RowDefinitions().Append(row_def(GridLength{0, GridUnitType::Auto}));
    bottom_root.RowDefinitions().Append(row_def(GridLength{0, GridUnitType::Auto}));
    bottom_root.Children().Append(progress_slider_);

    Grid control_row;
    control_row.ColumnSpacing(6.0);
    control_row.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
    control_row.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));

    StackPanel left;
    left.Orientation(Orientation::Horizontal);
    left.Spacing(2.0);
    left.VerticalAlignment(VerticalAlignment::Center);

    play_button_ = overlay_icon_button(L"\uE768", L"播放 / 暂停", &play_icon_, 19.0);
    on_click(play_button_, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->toggle_play_pause_();
        }
    });
    left.Children().Append(play_button_);

    skip_back_button_ = overlay_icon_button(L"\uE892", L"后退 10 秒", nullptr, 15.0);
    on_click(skip_back_button_, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->seek_to_(self->current_position_() - 10.0);
        }
    });
    left.Children().Append(skip_back_button_);

    skip_forward_button_ = overlay_icon_button(L"\uE893", L"前进 10 秒", nullptr, 15.0);
    on_click(skip_forward_button_, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->seek_to_(self->current_position_() + 10.0);
        }
    });
    left.Children().Append(skip_forward_button_);

    time_text_ = text("00:00 / 00:00", 12.0, false, false);
    time_text_.Foreground(brush(0xFFFFFF, 0.9));
    time_text_.VerticalAlignment(VerticalAlignment::Center);
    time_text_.Margin(Thickness{8, 0, 0, 0});
    left.Children().Append(time_text_);
    Grid::SetColumn(left, 0);
    control_row.Children().Append(left);

    StackPanel right;
    right.Orientation(Orientation::Horizontal);
    right.Spacing(2.0);
    right.VerticalAlignment(VerticalAlignment::Center);

    speed_button_ = overlay_text_button(wstr(rate_label(playback_rate_)), L"播放倍速");
    speed_button_.MinWidth(54);
    speed_flyout_ = MenuFlyout{};
    for (double rate : kSpeedOptions) {
        ToggleMenuFlyoutItem item;
        item.Text(hs(rate_label(rate)));
        item.Click([weak, rate](IInspectable const&, RoutedEventArgs const&) {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->set_playback_rate_(rate);
            }
        });
        speed_flyout_.Items().Append(item);
        speed_menu_items_.push_back(item);
    }
    speed_button_.Flyout(speed_flyout_);
    right.Children().Append(speed_button_);

    volume_button_ = overlay_icon_button(L"\uE767", L"音量", &volume_icon_, 17.0);
    right.Children().Append(volume_button_);

    // The volume control is a popup rather than an always-visible slider: clicking the
    // speaker icon opens a small panel with the slider and the mute toggle.
    volume_flyout_ = Flyout{};
    volume_flyout_.Placement(winrt::Microsoft::UI::Xaml::Controls::Primitives::FlyoutPlacementMode::Top);
    {
        StackPanel panel;
        panel.Width(228);
        panel.Spacing(6.0);
        panel.RequestedTheme(host().is_dark() ? ElementTheme::Dark : ElementTheme::Light);

        Grid caption_row;
        caption_row.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
        caption_row.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
        TextBlock caption = text("音量", 12.5, false, true);
        caption.VerticalAlignment(VerticalAlignment::Center);
        caption_row.Children().Append(caption);

        volume_mute_button_ = HyperlinkButton{};
        volume_mute_button_.Content(winrt::box_value(hs(muted_ ? "取消静音" : "静音")));
        volume_mute_button_.Padding(Thickness{4, 2, 4, 2});
        volume_mute_button_.MinWidth(0);
        volume_mute_button_.MinHeight(0);
        volume_mute_button_.FontSize(12.5);
        volume_mute_button_.Click([weak](IInspectable const&, RoutedEventArgs const&) {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->toggle_mute_();
            }
        });
        Grid::SetColumn(volume_mute_button_, 1);
        caption_row.Children().Append(volume_mute_button_);
        panel.Children().Append(caption_row);

        Grid volume_row;
        volume_row.ColumnSpacing(8.0);
        volume_row.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
        volume_row.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
        volume_slider_ = Slider{};
        volume_slider_.Minimum(0.0);
        volume_slider_.Maximum(100.0);
        volume_slider_.StepFrequency(1.0);
        volume_slider_.Value(volume_ * 100.0);
        volume_slider_.IsThumbToolTipEnabled(false);
        volume_slider_.HorizontalAlignment(HorizontalAlignment::Stretch);
        volume_slider_.ValueChanged([weak](IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::Primitives::RangeBaseValueChangedEventArgs const& args) {
            if (auto self = weak.lock()) {
                if (!self->alive_.load() || self->suppress_volume_) return;
                self->set_volume_(args.NewValue() / 100.0);
            }
        });
        volume_row.Children().Append(volume_slider_);
        volume_value_text_ = text("80%", 12.0, false, false);
        volume_value_text_.VerticalAlignment(VerticalAlignment::Center);
        volume_value_text_.Width(38);
        volume_value_text_.TextAlignment(TextAlignment::Right);
        Grid::SetColumn(volume_value_text_, 1);
        volume_row.Children().Append(volume_value_text_);
        panel.Children().Append(volume_row);

        volume_flyout_.Content(panel);
        volume_button_.Flyout(volume_flyout_);
    }

    settings_button_ = overlay_icon_button(L"\uE713", L"更多设置", nullptr, 17.0);
    right.Children().Append(settings_button_);

    mini_button_ = overlay_icon_button(L"\uE7C4", L"小窗播放", nullptr, 17.0);
    on_click(mini_button_, [weak]() {
        if (auto self = weak.lock()) {
            if (!self->alive_.load()) return;
            if (self->compact_mode_) self->exit_compact_(); else self->enter_compact_();
        }
    });
    right.Children().Append(mini_button_);

    theater_button_ = overlay_icon_button(L"\uE7F4", L"全窗口", nullptr, 17.0);
    on_click(theater_button_, [weak]() {
        if (auto self = weak.lock()) {
            if (!self->alive_.load()) return;
            if (self->theater_mode_) self->exit_theater_(); else self->enter_theater_();
        }
    });
    right.Children().Append(theater_button_);

    fullscreen_button_ = overlay_icon_button(L"\uE740", L"全屏", &fullscreen_icon_, 17.0);
    on_click(fullscreen_button_, [weak]() {
        if (auto self = weak.lock()) {
            if (!self->alive_.load()) return;
            if (self->fullscreen_mode_) self->exit_fullscreen_(); else self->enter_fullscreen_();
        }
    });
    right.Children().Append(fullscreen_button_);
    Grid::SetColumn(right, 1);
    control_row.Children().Append(right);

    Grid::SetRow(control_row, 1);
    bottom_root.Children().Append(control_row);
    player_bottom_bar_.Child(bottom_root);
    player_stage_.Children().Append(player_bottom_bar_);

    player_border_ = Border{};
    player_border_.Background(brush(0x000000));
    player_border_.CornerRadius(CornerRadius{12, 12, 12, 12});
    player_border_.HorizontalAlignment(HorizontalAlignment::Stretch);
    player_border_.Height(player_height_);
    player_border_.Child(player_stage_);
    player_border_.Margin(Thickness{0, 2, 0, 0});

    build_context_menu_();
    build_settings_flyout_();
    build_settings_menu_();
    if (context_menu_) player_stage_.ContextFlyout(context_menu_);
    // Auto-hide the transport/options bar while playing unless the pointer is over the video
    // (or one of the flyouts/menus opened from the bar is still open).
    player_stage_.PointerEntered([weak](IInspectable const&, winrt::Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const&) {
        if (auto self = weak.lock()) {
            if (!self->pointer_in_player_) {
                self->pointer_in_player_ = true;
                self->update_player_chrome_visibility_();
            }
        }
    });
    player_stage_.PointerMoved([weak](IInspectable const&, winrt::Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const&) {
        if (auto self = weak.lock()) {
            if (!self->pointer_in_player_) {
                self->pointer_in_player_ = true;
                self->update_player_chrome_visibility_();
            }
        }
    });
    player_stage_.PointerExited([weak](IInspectable const&, winrt::Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const&) {
        if (auto self = weak.lock()) {
            self->pointer_in_player_ = false;
            self->update_player_chrome_visibility_();
        }
    });
    track_player_popup_(speed_flyout_);
    track_player_popup_(volume_flyout_);
    track_player_popup_(settings_flyout_);
    track_player_popup_(settings_menu_);
    track_player_popup_(context_menu_);
    sync_speed_ui_();
    sync_picture_ui_();
    update_context_state_();
    update_player_chrome_visibility_();
    ensure_timer_();
}

void VideoView::apply_layout_(double width) {
    if (!root_) return;
    if (is_immersive_()) {
        reset_sticky_side_();
        update_responsive_controls_(width > 0.0 ? width : root_.ActualWidth());
        return;
    }
    const double page_width = std::min(std::max(width - 2.0 * kVideoSideMargin, 300.0), kVideoMaxWidth);
    try {
        if (std::abs(page_panel_.Width() - page_width) > 1.0) page_panel_.Width(page_width);
    } catch (...) {
    }
    double h = page_width * 9.0 / 16.0;
    h = std::max(220.0, std::min(640.0, h));
    if (std::abs(h - player_height_) > 1.0) {
        player_height_ = h;
        try {
            if (player_element_) player_element_.Height(h);
            if (player_border_) player_border_.Height(h);
        } catch (...) {
        }
    }
    if (body_grid_) {
        const bool narrow = (root_.ActualWidth() > 0.0 ? root_.ActualWidth() : width) < kNarrowBreakpoint;
        if (narrow != narrow_mode_applied_) {
            narrow_mode_applied_ = narrow;
            try {
                if (narrow) {
                    if (body_side_col_) body_side_col_.Width(GridLength{0, GridUnitType::Pixel});
                    Grid::SetColumn(side_col_, 0);
                    Grid::SetRow(side_col_, 1);
                    Grid::SetColumn(main_col_, 0);
                    Grid::SetRow(main_col_, 0);
                    side_col_.Margin(Thickness{0, 8, 0, 0});
                } else {
                    if (body_side_col_) {
                        body_side_col_.Width(GridLength{has_side_panel_ ? kVideoSideWidth : 0.0, GridUnitType::Pixel});
                    }
                    Grid::SetColumn(side_col_, 1);
                    Grid::SetRow(side_col_, 0);
                    Grid::SetColumn(main_col_, 0);
                    Grid::SetRow(main_col_, 0);
                    side_col_.Margin(Thickness{0, 0, 0, 0});
                }
            } catch (...) {
            }
        }
        const double main_width = narrow ? page_width
                                         : std::max(200.0, page_width - (has_side_panel_ ? kVideoSideWidth + 24.0 : 0.0));
        if (tags_grid_ && !tag_chips_.empty()) layout_tags_(std::max(160.0, main_width - 2.0));
        layout_related_(main_width);
        update_side_viewport_();
        update_picker_layout_();
        update_sticky_side_();
    }
    update_responsive_controls_(page_width);
}

// ---------------------------------------------------------------------------------------------
// In-video chrome: presentation modes, transport and settings state
// ---------------------------------------------------------------------------------------------

bool VideoView::is_immersive_() const {
    return theater_mode_ || fullscreen_mode_ || compact_mode_;
}

bool VideoView::is_playing_() const {
    if (!player_) return false;
    try {
        return player_.PlaybackSession().PlaybackState() == winrt::Windows::Media::Playback::MediaPlaybackState::Playing;
    } catch (...) {
        return false;
    }
}

void VideoView::track_player_popup_(winrt::Microsoft::UI::Xaml::Controls::Primitives::FlyoutBase const& popup) {
    if (!popup) return;
    std::weak_ptr<VideoView> weak = weak_from_this();
    auto refresh = [weak](IInspectable const&, IInspectable const&) {
        if (auto self = weak.lock()) self->update_player_chrome_visibility_();
    };
    popup.Opened(refresh);
    popup.Closed(refresh);
}

void VideoView::update_player_chrome_visibility_() {
    if (!player_bottom_bar_) return;
    bool keep = true;
    try {
        if (is_playing_() && !pointer_in_player_ && !slider_dragging_) {
            auto is_open = [](auto const& flyout) {
                try {
                    return static_cast<bool>(flyout) && flyout.IsOpen();
                } catch (...) {
                    return false;
                }
            };
            keep = is_open(speed_flyout_) || is_open(volume_flyout_) || is_open(settings_flyout_) ||
                   is_open(settings_menu_) || is_open(context_menu_);
        }
    } catch (...) {
        keep = true;
    }
    try {
        player_bottom_bar_.Visibility(keep ? Visibility::Visible : Visibility::Collapsed);
    } catch (...) {
    }
}

void VideoView::update_responsive_controls_(double width) {
    if (!(width > 0.0) && root_) width = root_.ActualWidth();
    auto set_visible = [](auto const& element, bool visible) {
        if (element) {
            try {
                element.Visibility(visible ? Visibility::Visible : Visibility::Collapsed);
            } catch (...) {
            }
        }
    };
    if (compact_mode_) {
        // The compact window keeps only the transport toggle and the three window-mode
        // buttons; volume, settings and the other transport extras stay out of the way.
        set_visible(time_text_, false);
        set_visible(skip_back_button_, false);
        set_visible(skip_forward_button_, false);
        set_visible(speed_button_, false);
        set_visible(volume_button_, false);
        set_visible(settings_button_, false);
        set_visible(mini_button_, true);
        set_visible(theater_button_, true);
        set_visible(fullscreen_button_, true);
        return;
    }
    set_visible(time_text_, width >= 620.0);
    set_visible(skip_back_button_, width >= 560.0);
    set_visible(skip_forward_button_, width >= 560.0);
    set_visible(speed_button_, width >= 440.0);
    set_visible(mini_button_, width >= 330.0);
    set_visible(theater_button_, width >= 280.0);
    set_visible(volume_button_, width >= 240.0);
    set_visible(settings_button_, true);
}

void VideoView::update_immersive_ui_() {
    if (!root_ || !player_border_) return;
    const bool immersive = is_immersive_();
    try {
        if (immersive) {
            if (!player_in_root_ && player_section_) {
                if (player_section_.Children().Size() > 0) player_section_.Children().RemoveAtEnd();
                root_.Children().Append(player_border_);
                player_in_root_ = true;
            }
            if (page_scroll_) page_scroll_.Visibility(Visibility::Collapsed);
            player_border_.Height(std::numeric_limits<double>::quiet_NaN());
            player_border_.Margin(Thickness{0, 0, 0, 0});
            player_border_.CornerRadius(CornerRadius{0, 0, 0, 0});
            player_border_.HorizontalAlignment(HorizontalAlignment::Stretch);
            player_border_.VerticalAlignment(VerticalAlignment::Stretch);
            if (player_element_) {
                player_element_.Height(std::numeric_limits<double>::quiet_NaN());
                player_element_.HorizontalAlignment(HorizontalAlignment::Stretch);
                player_element_.VerticalAlignment(VerticalAlignment::Stretch);
            }
        } else {
            if (player_in_root_ && player_section_) {
                if (root_.Children().Size() > 0) root_.Children().RemoveAtEnd();
                player_section_.Children().Append(player_border_);
                player_in_root_ = false;
            }
            if (page_scroll_) page_scroll_.Visibility(Visibility::Visible);
            player_border_.Height(player_height_);
            player_border_.Margin(Thickness{0, 2, 0, 0});
            player_border_.CornerRadius(CornerRadius{12, 12, 12, 12});
            player_border_.HorizontalAlignment(HorizontalAlignment::Stretch);
            player_border_.VerticalAlignment(VerticalAlignment::Stretch);
            if (player_element_) {
                player_element_.Height(player_height_);
                player_element_.HorizontalAlignment(HorizontalAlignment::Stretch);
                player_element_.VerticalAlignment(VerticalAlignment::Stretch);
            }
        }
        if (player_top_bar_) {
            player_top_bar_.Visibility(immersive ? Visibility::Visible : Visibility::Collapsed);
            // In the compact window the system caption buttons sit on top of the player's
            // top-right corner. Keep the title clear of the close button (we hide our own exit
            // button in compact mode so it does not stack on top of the window close button).
            player_top_bar_.Padding(compact_mode_ ? Thickness{10, 6, 56, 6} : Thickness{18, 8, 12, 8});
        }
        if (top_exit_button_) {
            if (compact_mode_) {
                top_exit_button_.Visibility(Visibility::Collapsed);
            } else {
                top_exit_button_.Visibility(Visibility::Visible);
                const char* label = fullscreen_mode_ ? "退出全屏" : "退出全窗口";
                top_exit_button_.Content(winrt::box_value(hs(label)));
            }
        }
        if (theater_button_) {
            ToolTipService::SetToolTip(theater_button_, winrt::box_value(hs(std::string(theater_mode_ ? "退出全窗口" : "全窗口"))));
        }
        if (mini_button_) {
            ToolTipService::SetToolTip(mini_button_, winrt::box_value(hs(std::string(compact_mode_ ? "退出小窗" : "小窗播放"))));
        }
        if (fullscreen_button_ && fullscreen_icon_) {
            fullscreen_icon_.Glyph(fullscreen_mode_ ? L"\uE73F" : L"\uE740");
        }
        if (settings_small_window_item_) {
            settings_small_window_item_.Text(hs(compact_mode_ ? "退出小窗" : "小窗播放"));
        }
        if (top_title_text_) {
            std::string display = (video_.chinese_title && !video_.chinese_title->empty()) ? *video_.chinese_title : video_.title;
            if (display.empty()) display = code_;
            top_title_text_.Text(hs(display.empty() ? "正在播放" : display));
        }
        update_responsive_controls_(root_.ActualWidth());
        update_player_chrome_visibility_();
    } catch (...) {
    }
}

void VideoView::enter_theater_() {
    if (theater_mode_) return;
    theater_mode_ = true;
    try {
        host().set_video_theater(true);
    } catch (...) {
        theater_mode_ = false;
        toast_("无法进入全窗口模式。");
        return;
    }
    if (fullscreen_mode_) {
        fullscreen_mode_ = false;
        theater_before_fullscreen_ = false;
        try {
            host().set_window_fullscreen(false);
        } catch (...) {
        }
    }
    if (compact_mode_) {
        compact_mode_ = false;
        fullscreen_before_compact_ = false;
        theater_before_compact_ = false;
        try {
            host().set_compact_overlay(false);
        } catch (...) {
        }
    }
    update_immersive_ui_();
    apply_layout_(root_.ActualWidth());
}

void VideoView::exit_theater_() {
    if (!theater_mode_) return;
    theater_mode_ = false;
    try {
        host().set_video_theater(false);
    } catch (...) {
    }
    update_immersive_ui_();
    apply_layout_(root_.ActualWidth());
}

void VideoView::enter_fullscreen_() {
    if (compact_mode_) exit_compact_();
    if (fullscreen_mode_) return;
    theater_before_fullscreen_ = theater_mode_;
    fullscreen_mode_ = true;
    try {
        host().set_window_fullscreen(true);
    } catch (...) {
        fullscreen_mode_ = false;
        toast_("无法进入全屏模式。");
        return;
    }
    if (theater_mode_) {
        theater_mode_ = false;
        try {
            host().set_video_theater(false);
        } catch (...) {
        }
    }
    update_immersive_ui_();
    apply_layout_(root_.ActualWidth());
}

void VideoView::exit_fullscreen_() {
    if (!fullscreen_mode_) return;
    const bool back_theater = theater_before_fullscreen_;
    theater_before_fullscreen_ = false;
    if (back_theater) {
        theater_mode_ = true;
        try {
            host().set_video_theater(true);
        } catch (...) {
            theater_mode_ = false;
        }
    }
    fullscreen_mode_ = false;
    try {
        host().set_window_fullscreen(false);
    } catch (...) {
    }
    update_immersive_ui_();
    apply_layout_(root_.ActualWidth());
}

void VideoView::enter_compact_() {
    if (compact_mode_) return;
    theater_before_compact_ = theater_mode_;
    fullscreen_before_compact_ = fullscreen_mode_;
    compact_mode_ = true;
    try {
        host().set_compact_overlay(true);
    } catch (...) {
        compact_mode_ = false;
        toast_("无法进入小窗模式。");
        return;
    }
    if (fullscreen_mode_) {
        fullscreen_mode_ = false;
        try {
            host().set_window_fullscreen(false);
        } catch (...) {
        }
    }
    if (theater_mode_) {
        theater_mode_ = false;
        try {
            host().set_video_theater(false);
        } catch (...) {
        }
    }
    update_immersive_ui_();
    apply_layout_(root_.ActualWidth());
}

void VideoView::exit_compact_() {
    if (!compact_mode_) return;
    const bool back_fullscreen = fullscreen_before_compact_;
    const bool back_theater = theater_before_compact_;
    fullscreen_before_compact_ = false;
    theater_before_compact_ = false;
    compact_mode_ = false;
    try {
        host().set_compact_overlay(false);
    } catch (...) {
    }
    if (back_fullscreen) {
        fullscreen_mode_ = true;
        try {
            host().set_window_fullscreen(true);
        } catch (...) {
            fullscreen_mode_ = false;
        }
    } else if (back_theater) {
        theater_mode_ = true;
        try {
            host().set_video_theater(true);
        } catch (...) {
            theater_mode_ = false;
        }
    }
    update_immersive_ui_();
    apply_layout_(root_.ActualWidth());
}

void VideoView::exit_current_mode_() {
    if (compact_mode_) {
        exit_compact_();
    } else if (fullscreen_mode_) {
        exit_fullscreen_();
    } else if (theater_mode_) {
        exit_theater_();
    }
}

// Begin a scrub gesture. Like Chromium, the video is paused for the duration of the drag and
// the new position is written to the player only once, on release; otherwise every thumb
// movement would issue another ranged request to the media server.
void VideoView::begin_progress_drag_() {
    if (slider_dragging_) return;
    slider_dragging_ = true;
    slider_seek_target_.reset();
    slider_resume_after_drag_ = false;
    // Only a player that is actually advancing is paused and resumed afterwards. A paused
    // video stays paused, and a source that is still opening/buffering is left alone so its
    // pending auto-play is not disturbed (there are no seeks during the drag either way).
    if (player_ && media_ready_ && is_playing_()) {
        try {
            player_.Pause();
            slider_resume_after_drag_ = true;
        } catch (...) {
            slider_resume_after_drag_ = false;
        }
    }
    update_transport_ui_();
}

// End a scrub gesture: seek once to the Slider's current value, then restore the play state
// that existed before the drag started (playing -> play from the new position, paused -> stay).
void VideoView::finish_progress_drag_(bool commit_seek) {
    if (!slider_dragging_) return;
    slider_dragging_ = false;
    const bool resume = slider_resume_after_drag_;
    slider_resume_after_drag_ = false;
    if (commit_seek && progress_slider_) {
        const double dur = current_duration_();
        if (dur > 0.0) {
            const double ratio = std::max(0.0, std::min(1.0, progress_slider_.Value()));
            const double target = ratio * dur;
            // PlaybackSession.Position is not applied synchronously. Remember the target so
            // the periodic refresh keeps showing it until the player's position catches up;
            // otherwise the thumb would fall back to the old progress during the seek.
            slider_seek_target_ = target;
            slider_seek_deadline_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(5000);
            seek_to_(target);
        }
    }
    if (resume) {
        try {
            if (player_) player_.Play();
        } catch (...) {
        }
    }
    update_transport_ui_();
}

void VideoView::update_transport_ui_() {
    if (!player_) return;
    try {
        bool playing = false;
        try {
            playing = player_.PlaybackSession().PlaybackState() == winrt::Windows::Media::Playback::MediaPlaybackState::Playing;
        } catch (...) {
        }
        if (play_icon_) play_icon_.Glyph(playing ? L"\uE769" : L"\uE768");
        const double pos = current_position_();
        const double dur = current_duration_();
        double display_pos = pos;
        if (slider_dragging_) {
            if (progress_slider_ && dur > 0.0) display_pos = progress_slider_.Value() * dur;
        } else if (slider_seek_target_ && dur > 0.0) {
            const double target = *slider_seek_target_;
            const double tolerance = std::max(0.75, std::min(2.0, dur * 0.002));
            if (std::abs(pos - target) <= tolerance ||
                std::chrono::steady_clock::now() >= slider_seek_deadline_) {
                slider_seek_target_.reset();
            } else {
                display_pos = std::max(0.0, std::min(dur, target));
            }
        }
        if (progress_slider_ && !slider_dragging_ && dur > 0.0) {
            const double ratio = std::max(0.0, std::min(1.0, display_pos / dur));
            suppress_progress_ = true;
            progress_slider_.Value(ratio);
            suppress_progress_ = false;
        }
        if (time_text_) {
            if (dur > 0.0) {
                time_text_.Text(hs(format_duration(static_cast<int64_t>(std::max(0.0, display_pos))) + " / " +
                                   format_duration(static_cast<int64_t>(dur))));
            } else {
                time_text_.Text(hs("00:00 / 00:00"));
            }
        }
        if (stats_visible_) update_stats_text_();
    } catch (...) {
    }
    update_player_chrome_visibility_();
}

void VideoView::toggle_play_pause_() {
    if (!player_) return;
    // The play state is owned by the scrub gesture until the pointer is released.
    if (slider_dragging_) return;
    try {
        const bool playing = player_.PlaybackSession().PlaybackState() == winrt::Windows::Media::Playback::MediaPlaybackState::Playing;
        if (playing) player_.Pause(); else player_.Play();
    } catch (...) {
    }
    update_transport_ui_();
}

void VideoView::set_playback_rate_(double rate) {
    if (!(rate > 0.0) || rate > 8.0) return;
    playback_rate_ = rate;
    try {
        if (player_) player_.PlaybackSession().PlaybackRate(rate);
    } catch (...) {
    }
    sync_speed_ui_();
    update_stats_text_();
    toast_("播放倍速 " + rate_label(rate));
}

void VideoView::set_volume_(double value) {
    value = std::max(0.0, std::min(1.0, value));
    volume_ = value;
    try {
        if (player_) player_.Volume(value);
    } catch (...) {
    }
    if (value > 0.0 && muted_) {
        muted_ = false;
        try {
            if (player_) player_.IsMuted(false);
        } catch (...) {
        }
    }
    update_context_state_();
    update_stats_text_();
}

void VideoView::toggle_mute_() {
    muted_ = !muted_;
    try {
        if (player_) player_.IsMuted(muted_);
    } catch (...) {
    }
    update_context_state_();
    update_stats_text_();
}

void VideoView::set_picture_mode_(int mode) {
    if (mode < 0 || mode > 2) return;
    picture_mode_ = mode;
    try {
        if (player_element_) {
            player_element_.Stretch(mode == 0 ? winrt::Microsoft::UI::Xaml::Media::Stretch::Uniform
                                              : (mode == 1 ? winrt::Microsoft::UI::Xaml::Media::Stretch::UniformToFill
                                                           : winrt::Microsoft::UI::Xaml::Media::Stretch::Fill));
        }
    } catch (...) {
    }
    sync_picture_ui_();
    update_stats_text_();
}

void VideoView::toggle_stats_() {
    stats_visible_ = !stats_visible_;
    try {
        if (stats_backdrop_) stats_backdrop_.Visibility(stats_visible_ ? Visibility::Visible : Visibility::Collapsed);
    } catch (...) {
    }
    update_stats_text_();
    update_context_state_();
}

void VideoView::update_stats_text_() {
    if (!stats_text_) return;
    try {
        std::ostringstream os;
        bool playing = false;
        if (player_) {
            try {
                playing = player_.PlaybackSession().PlaybackState() == winrt::Windows::Media::Playback::MediaPlaybackState::Playing;
            } catch (...) {
            }
        }
        os << "状态：" << (media_failed_ ? "加载失败" : (media_ready_ ? (playing ? "播放中" : "已暂停") : "缓冲中"));
        std::string title = (video_.chinese_title && !video_.chinese_title->empty()) ? *video_.chinese_title : video_.title;
        if (title.empty()) title = code_;
        if (!title.empty()) os << "\n标题：" << title;
        os << "\n清晰度：" << (quality_index_ <= 0 ? "自动" : ("线路 " + std::to_string(quality_index_)));
        if (player_) {
            uint32_t w = 0, h = 0;
            try {
                w = player_.PlaybackSession().NaturalVideoWidth();
                h = player_.PlaybackSession().NaturalVideoHeight();
            } catch (...) {
            }
            if (w > 0 && h > 0) os << "    " << w << "×" << h;
        }
        const double pos = current_position_();
        const double dur = current_duration_();
        os << "\n进度：" << format_duration(static_cast<int64_t>(std::max(0.0, pos))) << " / "
           << format_duration(static_cast<int64_t>(std::max(0.0, dur))) << "  ("
           << std::fixed << std::setprecision(1) << (dur > 0.0 ? std::min(100.0, 100.0 * pos / dur) : 0.0) << "%)";
        os << "\n倍速：" << rate_label(playback_rate_) << "    音量："
           << (muted_ ? std::string("静音") : std::to_string(static_cast<int>(std::lround(volume_ * 100.0))) + "%");
        os << "\n画面：" << (picture_mode_ == 1 ? "填充裁切" : (picture_mode_ == 2 ? "拉伸铺满" : "适应画面"));
        stats_text_.Text(hs(os.str()));
    } catch (...) {
    }
}

void VideoView::sync_speed_ui_() {
    try {
        if (speed_button_) speed_button_.Content(winrt::box_value(hs(rate_label(playback_rate_))));
        for (size_t i = 0; i < speed_menu_items_.size() && i < 7; ++i) {
            speed_menu_items_[i].IsChecked(std::abs(kSpeedOptions[i] - playback_rate_) < 0.001);
        }
        for (size_t i = 0; i < context_speed_items_.size() && i < 7; ++i) {
            context_speed_items_[i].IsChecked(std::abs(kSpeedOptions[i] - playback_rate_) < 0.001);
        }
        if (settings_speed_box_) {
            int nearest = 0;
            double best = 1.0e9;
            for (int i = 0; i < 7; ++i) {
                const double diff = std::abs(kSpeedOptions[i] - playback_rate_);
                if (diff < best) {
                    best = diff;
                    nearest = i;
                }
            }
            suppress_speed_ = true;
            settings_speed_box_.SelectedIndex(nearest);
            suppress_speed_ = false;
        }
    } catch (...) {
    }
}

void VideoView::sync_picture_ui_() {
    try {
        for (size_t i = 0; i < context_picture_items_.size() && i < 3; ++i) {
            context_picture_items_[i].IsChecked(static_cast<int>(i) == picture_mode_);
        }
        if (settings_picture_box_) {
            suppress_picture_ = true;
            settings_picture_box_.SelectedIndex(picture_mode_);
            suppress_picture_ = false;
        }
    } catch (...) {
    }
}

void VideoView::update_context_state_() {
    try {
        if (stats_menu_item_) {
            stats_menu_item_.IsChecked(stats_visible_);
            stats_menu_item_.Text(hs(stats_visible_ ? "隐藏统计信息" : "显示统计信息"));
        }
        if (mute_menu_item_) {
            mute_menu_item_.IsChecked(muted_);
            mute_menu_item_.Text(hs(muted_ ? "取消静音" : "静音"));
        }
        if (settings_stats_check_) settings_stats_check_.IsChecked(stats_visible_);
        if (settings_small_window_item_) {
            settings_small_window_item_.Text(hs(compact_mode_ ? "退出小窗" : "小窗播放"));
        }
        if (volume_icon_) volume_icon_.Glyph(muted_ ? L"\uE74F" : L"\uE767");
        if (volume_mute_button_) {
            volume_mute_button_.Content(winrt::box_value(hs(muted_ ? "取消静音" : "静音")));
        }
        if (volume_value_text_) {
            volume_value_text_.Text(hs(std::to_string(static_cast<int>(std::lround(volume_ * 100.0))) + "%"));
        }
        if (volume_slider_) {
            suppress_volume_ = true;
            volume_slider_.Value(volume_ * 100.0);
            suppress_volume_ = false;
        }
        if (settings_volume_slider_) {
            suppress_settings_volume_ = true;
            settings_volume_slider_.Value(volume_ * 100.0);
            suppress_settings_volume_ = false;
        }
        if (settings_volume_label_) {
            settings_volume_label_.Text(hs(std::to_string(static_cast<int>(std::lround(volume_ * 100.0))) + "%"));
        }
    } catch (...) {
    }
}

void VideoView::build_context_menu_() {
    context_menu_ = MenuFlyout{};
    auto weak = weak_from_this();
    {
        MenuFlyoutItem item;
        item.Text(hs("截图保存"));
        item.Click([weak](IInspectable const&, RoutedEventArgs const&) {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->take_screenshot_();
            }
        });
        context_menu_.Items().Append(item);
    }
    {
        stats_menu_item_ = ToggleMenuFlyoutItem{};
        stats_menu_item_.Text(hs("显示统计信息"));
        stats_menu_item_.Click([weak](IInspectable const&, RoutedEventArgs const&) {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->toggle_stats_();
            }
        });
        context_menu_.Items().Append(stats_menu_item_);
    }
    {
        mute_menu_item_ = ToggleMenuFlyoutItem{};
        mute_menu_item_.Text(hs("静音"));
        mute_menu_item_.Click([weak](IInspectable const&, RoutedEventArgs const&) {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->toggle_mute_();
            }
        });
        context_menu_.Items().Append(mute_menu_item_);
    }
    {
        MenuFlyoutItem item;
        item.Text(hs("重新加载"));
        item.Click([weak](IInspectable const&, RoutedEventArgs const&) {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->reload_video_();
            }
        });
        context_menu_.Items().Append(item);
    }
    context_menu_.Items().Append(MenuFlyoutSeparator{});
    {
        MenuFlyoutItem item;
        item.Text(hs("复制视频地址"));
        item.Click([weak](IInspectable const&, RoutedEventArgs const&) {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->copy_watch_url_();
            }
        });
        context_menu_.Items().Append(item);
    }
    {
        MenuFlyoutItem item;
        item.Text(hs("复制播放直链"));
        item.Click([weak](IInspectable const&, RoutedEventArgs const&) {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->copy_source_link_();
            }
        });
        context_menu_.Items().Append(item);
    }
    context_menu_.Items().Append(MenuFlyoutSeparator{});
    {
        MenuFlyoutSubItem sub;
        sub.Text(hs("画面模式"));
        const wchar_t* names[] = {L"适应画面", L"填充裁切", L"拉伸铺满"};
        for (int i = 0; i < 3; ++i) {
            ToggleMenuFlyoutItem item;
            item.Text(hs(utf8(names[i])));
            item.Click([weak, i](IInspectable const&, RoutedEventArgs const&) {
                if (auto self = weak.lock()) {
                    if (self->alive_.load()) self->set_picture_mode_(i);
                }
            });
            context_picture_items_.push_back(item);
            sub.Items().Append(item);
        }
        context_menu_.Items().Append(sub);
    }
    {
        MenuFlyoutSubItem sub;
        sub.Text(hs("播放倍速"));
        for (double rate : kSpeedOptions) {
            ToggleMenuFlyoutItem item;
            item.Text(hs(rate_label(rate)));
            item.Click([weak, rate](IInspectable const&, RoutedEventArgs const&) {
                if (auto self = weak.lock()) {
                    if (self->alive_.load()) self->set_playback_rate_(rate);
                }
            });
            context_speed_items_.push_back(item);
            sub.Items().Append(item);
        }
        context_menu_.Items().Append(sub);
    }
    context_menu_.Items().Append(MenuFlyoutSeparator{});
    {
        MenuFlyoutItem item;
        item.Text(hs("视频设置…"));
        item.Click([weak](IInspectable const&, RoutedEventArgs const&) {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->open_settings_flyout_();
            }
        });
        context_menu_.Items().Append(item);
    }
}

void VideoView::build_settings_flyout_() {
    settings_flyout_ = Flyout{};
    StackPanel body;
    body.Width(330);
    body.Spacing(10.0);
    body.RequestedTheme(host().is_dark() ? ElementTheme::Dark : ElementTheme::Light);
    auto weak = weak_from_this();

    {
        Grid header;
        header.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
        header.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
        TextBlock title = text("视频设置", 17.0, true, false);
        header.Children().Append(title);
        TextBlock hint = meta_text("清晰度、画面与播放", 11.5);
        hint.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(hint, 1);
        header.Children().Append(hint);
        body.Children().Append(header);
    }
    auto make_row = [](const char* label, FrameworkElement const& control) {
        Grid row;
        row.ColumnSpacing(10.0);
        row.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
        row.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
        TextBlock l = text(label, 13.0, false, false);
        l.VerticalAlignment(VerticalAlignment::Center);
        row.Children().Append(l);
        control.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(control, 1);
        row.Children().Append(control);
        return row;
    };

    quality_box_ = ComboBox{};
    quality_box_.Width(165);
    quality_box_.HorizontalAlignment(HorizontalAlignment::Right);
    quality_box_.PlaceholderText(hs("清晰度"));
    quality_box_.SelectionChanged([weak](IInspectable const&, SelectionChangedEventArgs const&) {
        if (auto self = weak.lock()) {
            if (!self->alive_.load() || self->suppress_quality_ || !self->quality_box_) return;
            self->on_quality_changed_(self->quality_box_.SelectedIndex());
        }
    });
    body.Children().Append(make_row("清晰度", quality_box_));

    settings_picture_box_ = ComboBox{};
    settings_picture_box_.Width(165);
    settings_picture_box_.HorizontalAlignment(HorizontalAlignment::Right);
    settings_picture_box_.Items().Append(winrt::box_value(hs("适应画面")));
    settings_picture_box_.Items().Append(winrt::box_value(hs("填充裁切")));
    settings_picture_box_.Items().Append(winrt::box_value(hs("拉伸铺满")));
    settings_picture_box_.SelectedIndex(picture_mode_);
    settings_picture_box_.SelectionChanged([weak](IInspectable const&, SelectionChangedEventArgs const&) {
        if (auto self = weak.lock()) {
            if (!self->alive_.load() || self->suppress_picture_ || !self->settings_picture_box_) return;
            self->set_picture_mode_(self->settings_picture_box_.SelectedIndex());
        }
    });
    body.Children().Append(make_row("画面模式", settings_picture_box_));

    settings_speed_box_ = ComboBox{};
    settings_speed_box_.Width(165);
    settings_speed_box_.HorizontalAlignment(HorizontalAlignment::Right);
    for (double rate : kSpeedOptions) {
        settings_speed_box_.Items().Append(winrt::box_value(hs(rate_label(rate))));
    }
    settings_speed_box_.SelectedIndex(2);
    settings_speed_box_.SelectionChanged([weak](IInspectable const&, SelectionChangedEventArgs const&) {
        if (auto self = weak.lock()) {
            if (!self->alive_.load() || self->suppress_speed_ || !self->settings_speed_box_) return;
            const int idx = self->settings_speed_box_.SelectedIndex();
            if (idx >= 0 && idx < 7) self->set_playback_rate_(kSpeedOptions[idx]);
        }
    });
    body.Children().Append(make_row("播放倍速", settings_speed_box_));

    {
        StackPanel volume_row;
        volume_row.Orientation(Orientation::Horizontal);
        volume_row.Spacing(8.0);
        volume_row.VerticalAlignment(VerticalAlignment::Center);
        settings_volume_slider_ = Slider{};
        settings_volume_slider_.Minimum(0.0);
        settings_volume_slider_.Maximum(100.0);
        settings_volume_slider_.StepFrequency(1.0);
        settings_volume_slider_.Value(volume_ * 100.0);
        settings_volume_slider_.Width(140);
        settings_volume_slider_.IsThumbToolTipEnabled(false);
        settings_volume_slider_.ValueChanged([weak](IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::Primitives::RangeBaseValueChangedEventArgs const& args) {
            if (auto self = weak.lock()) {
                if (!self->alive_.load() || self->suppress_settings_volume_) return;
                self->set_volume_(args.NewValue() / 100.0);
            }
        });
        volume_row.Children().Append(settings_volume_slider_);
        settings_volume_label_ = text("80%", 12.5, false, false);
        settings_volume_label_.VerticalAlignment(VerticalAlignment::Center);
        settings_volume_label_.Width(38);
        settings_volume_label_.TextAlignment(TextAlignment::Right);
        volume_row.Children().Append(settings_volume_label_);
        body.Children().Append(make_row("音量", volume_row));
    }

    {
        settings_stats_check_ = CheckBox{};
        settings_stats_check_.Content(winrt::box_value(hs("显示统计信息")));
        settings_stats_check_.IsChecked(stats_visible_);
        settings_stats_check_.Click([weak](IInspectable const&, RoutedEventArgs const&) {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->toggle_stats_();
            }
        });
        body.Children().Append(settings_stats_check_);
    }

    {
        Grid actions;
        actions.ColumnSpacing(8.0);
        actions.RowSpacing(8.0);
        actions.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
        actions.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
        actions.RowDefinitions().Append(row_def(GridLength{0, GridUnitType::Auto}));
        actions.RowDefinitions().Append(row_def(GridLength{0, GridUnitType::Auto}));
        auto add_action = [&](std::string label, int row, int column, std::function<void(VideoView&)> fn) {
            Button b = button(std::move(label), false, 12.5);
            b.HorizontalAlignment(HorizontalAlignment::Stretch);
            on_click(b, [weak, fn = std::move(fn)]() {
                if (auto self = weak.lock()) {
                    if (self->alive_.load()) fn(*self);
                }
            });
            Grid::SetRow(b, row);
            Grid::SetColumn(b, column);
            actions.Children().Append(b);
        };
        add_action("截图保存", 0, 0, [](VideoView& v) { v.take_screenshot_(); });
        add_action("重新加载", 0, 1, [](VideoView& v) { v.reload_video_(); });
        add_action("复制视频地址", 1, 0, [](VideoView& v) { v.copy_watch_url_(); });
        add_action("复制播放直链", 1, 1, [](VideoView& v) { v.copy_source_link_(); });
        body.Children().Append(actions);
    }

    {
        Button done = button("完成", true, 12.5);
        done.HorizontalAlignment(HorizontalAlignment::Right);
        on_click(done, [weak]() {
            if (auto self = weak.lock()) {
                try {
                    if (self->settings_flyout_) self->settings_flyout_.Hide();
                } catch (...) {
                }
            }
        });
        body.Children().Append(done);
    }

    settings_flyout_.Content(body);
}

void VideoView::build_settings_menu_() {
    settings_menu_ = MenuFlyout{};
    auto weak = weak_from_this();

    {
        MenuFlyoutItem item;
        item.Text(hs("视频设置"));
        item.Click([weak](IInspectable const&, RoutedEventArgs const&) {
            // Defer opening the flyout until the menu has finished closing.
            ui_post([weak]() {
                if (auto self = weak.lock()) {
                    if (self->alive_.load()) self->open_settings_flyout_();
                }
            });
        });
        settings_menu_.Items().Append(item);
    }
    settings_menu_.Items().Append(MenuFlyoutSeparator{});

    settings_small_window_item_ = MenuFlyoutItem{};
    settings_small_window_item_.Text(hs(compact_mode_ ? "退出小窗" : "小窗播放"));
    settings_small_window_item_.Click([weak](IInspectable const&, RoutedEventArgs const&) {
        if (auto self = weak.lock()) {
            if (!self->alive_.load()) return;
            if (self->compact_mode_) self->exit_compact_(); else self->enter_compact_();
        }
    });
    settings_menu_.Items().Append(settings_small_window_item_);

    if (settings_button_) settings_button_.Flyout(settings_menu_);
}

void VideoView::open_settings_flyout_() {
    if (!settings_flyout_ || !settings_button_) return;
    try {
        if (settings_menu_) settings_menu_.Hide();
    } catch (...) {
    }
    try {
        settings_flyout_.ShowAt(settings_button_);
    } catch (...) {
    }
}

void VideoView::reload_video_() {
    if (!video_loaded_) return;
    toast_("正在重新加载视频…");
    retry_media_();
}

std::string VideoView::current_source_url_() const {
    const auto& sources = current_sources_();
    if (sources.empty()) return {};
    int idx = quality_index_ <= 0 ? 1 : quality_index_;
    if (idx > static_cast<int>(sources.size())) idx = static_cast<int>(sources.size());
    if (idx < 1) idx = 1;
    return sources[static_cast<size_t>(idx - 1)].link;
}

void VideoView::copy_to_clipboard_(const std::string& value, const std::string& done) {
    try {
        winrt::Windows::ApplicationModel::DataTransfer::DataPackage package;
        package.SetText(hs(value));
        winrt::Windows::ApplicationModel::DataTransfer::Clipboard::SetContent(package);
        try {
            winrt::Windows::ApplicationModel::DataTransfer::Clipboard::Flush();
        } catch (...) {
        }
        toast_(done);
    } catch (...) {
        toast_("复制失败，请重试。");
    }
}

void VideoView::copy_watch_url_() {
    std::string base = host().services().base_url();
    while (!base.empty() && base.back() == '/') base.pop_back();
    if (base.empty() || code_.empty()) {
        toast_("暂无可复制的视频地址。");
        return;
    }
    copy_to_clipboard_(base + "/watch?v=" + code_, "已复制视频地址。");
}

void VideoView::copy_source_link_() {
    std::string link = current_source_url_();
    if (link.empty()) {
        toast_("当前没有可复制的播放直链。");
        return;
    }
    copy_to_clipboard_(link, "已复制播放直链。");
}

void VideoView::take_screenshot_() {
    auto keep = weak_from_this().lock();
    if (!keep) return;
    if (!player_stage_ || !root_ || !root_.XamlRoot()) {
        toast_("截图失败：播放器尚未准备好。");
        return;
    }

    struct ShotState {
        winrt::Microsoft::UI::Xaml::Media::Imaging::RenderTargetBitmap rtb{nullptr};
        uint32_t width{0};
        uint32_t height{0};
        std::vector<uint8_t> pixels;
        winrt::Windows::Storage::Streams::InMemoryRandomAccessStream stream{nullptr};
        winrt::Windows::Graphics::Imaging::BitmapEncoder encoder{nullptr};
        std::vector<uint8_t> png;
    };
    auto st = std::make_shared<ShotState>();
    using winrt::Windows::Foundation::AsyncStatus;
    using winrt::Windows::Foundation::IAsyncAction;
    using winrt::Windows::Foundation::IAsyncOperation;
    using winrt::Windows::Storage::Streams::IBuffer;

    auto fail = [keep](const std::string& message) {
        ui_post([keep, message]() {
            if (keep->alive_.load()) keep->toast_(message);
        });
    };

    try {
        st->rtb = winrt::Microsoft::UI::Xaml::Media::Imaging::RenderTargetBitmap{};
        auto render = st->rtb.RenderAsync(player_stage_);
        render.Completed([keep, st, fail](IAsyncAction const&, AsyncStatus const& status) {
            ui_post([keep, st, status, fail]() {
                if (!keep->alive_.load()) return;
                try {
                    if (status != AsyncStatus::Completed) {
                        fail("截图失败：画面渲染未完成。");
                        return;
                    }
                    st->width = st->rtb.PixelWidth();
                    st->height = st->rtb.PixelHeight();
                    if (st->width == 0 || st->height == 0) {
                        fail("截图失败：画面尺寸为空。");
                        return;
                    }
                    auto pixels_op = st->rtb.GetPixelsAsync();
                    pixels_op.Completed([keep, st, fail](IAsyncOperation<IBuffer> const& op, AsyncStatus const& pixel_status) {
                        ui_post([keep, st, op, pixel_status, fail]() {
                            if (!keep->alive_.load()) return;
                            try {
                                if (pixel_status != AsyncStatus::Completed) {
                                    fail("截图失败：无法读取画面像素。");
                                    return;
                                }
                                auto buffer = op.GetResults();
                                st->pixels.resize(buffer.Length());
                                if (!st->pixels.empty()) {
                                    winrt::Windows::Storage::Streams::DataReader reader =
                                        winrt::Windows::Storage::Streams::DataReader::FromBuffer(buffer);
                                    reader.ReadBytes(st->pixels);
                                }
                                st->stream = winrt::Windows::Storage::Streams::InMemoryRandomAccessStream{};
                                auto enc_op = winrt::Windows::Graphics::Imaging::BitmapEncoder::CreateAsync(
                                    winrt::Windows::Graphics::Imaging::BitmapEncoder::PngEncoderId(), st->stream);
                                enc_op.Completed([keep, st, fail](IAsyncOperation<winrt::Windows::Graphics::Imaging::BitmapEncoder> const& eop, AsyncStatus const& enc_status) {
                                    ui_post([keep, st, eop, enc_status, fail]() {
                                        if (!keep->alive_.load()) return;
                                        try {
                                            if (enc_status != AsyncStatus::Completed) {
                                                fail("截图失败：无法创建图片编码器。");
                                                return;
                                            }
                                            st->encoder = eop.GetResults();
                                            st->encoder.SetPixelData(
                                                winrt::Windows::Graphics::Imaging::BitmapPixelFormat::Bgra8,
                                                winrt::Windows::Graphics::Imaging::BitmapAlphaMode::Premultiplied,
                                                st->width, st->height, 96.0, 96.0, st->pixels);
                                            auto flush = st->encoder.FlushAsync();
                                            flush.Completed([keep, st, fail](IAsyncAction const&, AsyncStatus const& flush_status) {
                                                ui_post([keep, st, flush_status, fail]() {
                                                    if (!keep->alive_.load()) return;
                                                    try {
                                                        if (flush_status != AsyncStatus::Completed) {
                                                            fail("截图失败：图片编码未完成。");
                                                            return;
                                                        }
                                                        st->stream.Seek(0);
                                                        const uint32_t size = static_cast<uint32_t>(st->stream.Size());
                                                        st->png.resize(size);
                                                        if (size == 0) {
                                                            fail("截图失败：图片为空。");
                                                            return;
                                                        }
                                                        winrt::Windows::Storage::Streams::DataReader out_reader(
                                                            st->stream.GetInputStreamAt(0));
                                                        auto read_op = out_reader.LoadAsync(size);
                                                        read_op.Completed([keep, st, out_reader, size, fail](
                                                            IAsyncOperation<uint32_t> const&, AsyncStatus const& read_status) mutable {
                                                            ui_post([keep, st, out_reader, size, read_status, fail]() mutable {
                                                                if (!keep->alive_.load()) return;
                                                                try {
                                                                    if (read_status != AsyncStatus::Completed) {
                                                                        fail("截图失败：无法读取图片数据。");
                                                                        return;
                                                                    }
                                                                    out_reader.ReadBytes(st->png);
                                                                    const std::filesystem::path dir =
                                                                        std::filesystem::path(wstr(host().services().data_dir())) / L"screenshots";
                                                                    std::error_code ec;
                                                                    std::filesystem::create_directories(dir, ec);
                                                                    SYSTEMTIME now{};
                                                                    GetLocalTime(&now);
                                                                    wchar_t name[96]{};
                                                                    std::swprintf(name, 96,
                                                                                  L"hanime_%04u%02u%02u_%02u%02u%02u_%03u.png",
                                                                                  now.wYear, now.wMonth, now.wDay, now.wHour,
                                                                                  now.wMinute, now.wSecond, now.wMilliseconds);
                                                                    const std::filesystem::path file = dir / name;
                                                                    std::ofstream out(file, std::ios::binary);
                                                                    out.write(reinterpret_cast<const char*>(st->png.data()),
                                                                              static_cast<std::streamsize>(st->png.size()));
                                                                    out.close();
                                                                    if (!out) {
                                                                        keep->toast_("截图保存失败。");
                                                                        return;
                                                                    }
                                                                    keep->toast_("截图已保存：" + utf8(file.wstring()));
                                                                } catch (const std::exception& e) {
                                                                    keep->toast_(std::string("截图失败：") + e.what());
                                                                } catch (...) {
                                                                    keep->toast_("截图失败，请重试。");
                                                                }
                                                            });
                                                        });
                                                    } catch (const std::exception& e) {
                                                        fail(std::string("截图失败：") + e.what());
                                                    } catch (...) {
                                                        fail("截图失败，请重试。");
                                                    }
                                                });
                                            });
                                        } catch (const std::exception& e) {
                                            fail(std::string("截图失败：") + e.what());
                                        } catch (...) {
                                            fail("截图失败，请重试。");
                                        }
                                    });
                                });
                            } catch (const std::exception& e) {
                                fail(std::string("截图失败：") + e.what());
                            } catch (...) {
                                fail("截图失败，请重试。");
                            }
                        });
                    });
                } catch (const std::exception& e) {
                    fail(std::string("截图失败：") + e.what());
                } catch (...) {
                    fail("截图失败，请重试。");
                }
            });
        });
    } catch (const std::exception& e) {
        toast_(std::string("截图失败：") + e.what());
    } catch (...) {
        toast_("截图失败，请重试。");
    }
}

void VideoView::show_media_loading_() {
    if (!media_overlay_) return;
    media_overlay_.Visibility(Visibility::Visible);
    if (media_overlay_loading_) media_overlay_loading_.Visibility(Visibility::Visible);
    if (media_overlay_error_) media_overlay_error_.Visibility(Visibility::Collapsed);
}

void VideoView::show_media_error_(const std::string& message) {
    if (!media_overlay_) return;
    media_overlay_.Visibility(Visibility::Visible);
    if (media_overlay_loading_) media_overlay_loading_.Visibility(Visibility::Collapsed);
    if (media_overlay_error_) media_overlay_error_.Visibility(Visibility::Visible);
    if (media_error_text_) media_error_text_.Text(hs(message));
}

void VideoView::hide_media_overlay_() {
    if (media_overlay_) media_overlay_.Visibility(Visibility::Collapsed);
}

void VideoView::ensure_timer_() {
    if (timer_) return;
    timer_ = winrt::Microsoft::UI::Xaml::DispatcherTimer{};
    timer_.Interval(TimeSpan{10000000LL});  // one second
    std::weak_ptr<VideoView> weak = weak_from_this();
    timer_.Tick([weak](IInspectable const&, IInspectable const&) {
        if (auto self = weak.lock()) {
            if (!self->alive_.load() || !self->media_ready_) return;
            self->update_transport_ui_();
            if (++self->timer_ticks_ >= 4) {
                self->timer_ticks_ = 0;
                self->save_progress_now_(false);
            }
        }
    });
    timer_.Start();
}

// ---------------------------------------------------------------------------------------------
// Detail loading and local progress
// ---------------------------------------------------------------------------------------------

void VideoView::show_detail_loading_() {
    if (!page_panel_) return;
    page_panel_.Children().Clear();
    body_grid_ = nullptr;
    reset_sticky_side_();
    sticky_expr_ = nullptr;
    scroll_manip_ = nullptr;
    side_visual_ = nullptr;
    side_col_ = nullptr;
    side_list_ = nullptr;
    side_frame_ = nullptr;
    related_panel_ = nullptr;
    related_cards_.clear();
    main_col_ = nullptr;
    picker_host_ = nullptr;
    StackPanel box;
    box.HorizontalAlignment(HorizontalAlignment::Center);
    box.Spacing(14);
    box.Margin(Thickness{0, 140, 0, 0});
    ProgressRing ring = spinner(34.0);
    ring.HorizontalAlignment(HorizontalAlignment::Center);
    box.Children().Append(ring);
    TextBlock label = text("正在加载视频…", 14.0, false, true);
    label.HorizontalAlignment(HorizontalAlignment::Center);
    box.Children().Append(label);
    page_panel_.Children().Append(box);
}

void VideoView::show_detail_error_(const std::string& message) {
    if (!page_panel_) return;
    auto const pal = palette();
    page_panel_.Children().Clear();
    body_grid_ = nullptr;
    reset_sticky_side_();
    sticky_expr_ = nullptr;
    scroll_manip_ = nullptr;
    side_visual_ = nullptr;
    side_col_ = nullptr;
    side_list_ = nullptr;
    side_frame_ = nullptr;
    related_panel_ = nullptr;
    related_cards_.clear();
    main_col_ = nullptr;
    picker_host_ = nullptr;
    StackPanel box;
    box.HorizontalAlignment(HorizontalAlignment::Center);
    box.MaxWidth(560);
    box.Spacing(12);
    box.Margin(Thickness{0, 120, 0, 0});
    FontIcon ic = icon(L"\uE783", 38.0, true);
    ic.HorizontalAlignment(HorizontalAlignment::Center);
    box.Children().Append(ic);
    TextBlock title = text("无法加载这个视频", 20.0, true, false);
    title.HorizontalAlignment(HorizontalAlignment::Center);
    box.Children().Append(title);
    TextBlock detail = wrapped(message.empty() ? "加载失败，请稍后重试。" : message, 14.0, false, true);
    detail.TextAlignment(TextAlignment::Center);
    detail.HorizontalAlignment(HorizontalAlignment::Center);
    detail.MaxWidth(520);
    box.Children().Append(detail);
    Button retry = button("重试", true, 13.5);
    retry.HorizontalAlignment(HorizontalAlignment::Center);
    std::weak_ptr<VideoView> weak = weak_from_this();
    on_click(retry, [weak]() {
        if (auto self = weak.lock()) {
            if (!self->alive_.load()) return;
            self->load_detail_();
        }
    });
    box.Children().Append(retry);
    page_panel_.Children().Append(box);
}

void VideoView::load_detail_() {
    if (!page_panel_) return;
    ++detail_gen_;
    detail_loading_ = true;
    detail_error_.clear();
    show_detail_loading_();

    const uint64_t gen = detail_gen_;
    AppServices* svc = &host().services();
    std::string code = code_;
    std::weak_ptr<VideoView> weak = weak_from_this();
    std::thread([weak, svc, code, gen]() {
        try {
            Settings settings;
            try {
                settings = svc->get_settings();
            } catch (...) {
            }
            HanimeVideo video = svc->get_video(code);
            ui_post([weak, gen, video = std::move(video), settings]() mutable {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load() || self->detail_gen_ != gen) return;
                    self->on_detail_loaded_(std::move(video), settings);
                }
            });
        } catch (const AppError& e) {
            std::string message = e.message();
            ui_post([weak, gen, message]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load() || self->detail_gen_ != gen) return;
                    self->on_detail_error_(message);
                }
            });
        } catch (const std::exception& e) {
            std::string message = e.what();
            ui_post([weak, gen, message]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load() || self->detail_gen_ != gen) return;
                    self->on_detail_error_(message);
                }
            });
        } catch (...) {
            ui_post([weak, gen]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load() || self->detail_gen_ != gen) return;
                    self->on_detail_error_("加载失败，请稍后重试。");
                }
            });
        }
    }).detach();
}

void VideoView::on_detail_error_(const std::string& message) {
    detail_loading_ = false;
    detail_error_ = message.empty() ? "加载失败，请稍后重试。" : message;
    show_detail_error_(detail_error_);
}

void VideoView::on_detail_loaded_(HanimeVideo v, Settings st) {
    video_ = std::move(v);
    video_loaded_ = true;
    detail_loading_ = false;
    detail_error_.clear();
    preferred_quality_ = st.preferred_quality;
    remember_progress_ = st.remember_progress;
    comment_csrf_.clear();
    comment_user_id_.clear();
    resume_seconds_ = 0.0;
    resume_decided_ = false;
    comments_loaded_ = false;
    comments_loading_ = false;
    comments_.clear();
    comments_error_.clear();
    comments_more_error_.clear();
    comments_has_more_ = false;
    comments_next_offset_.reset();
    comments_total_.reset();
    reactions_.clear();
    replies_cache_.clear();
    replies_error_.clear();
    expanded_.clear();
    setup_versions_();
    render_content_();
    load_comments_(true);
    start_source_(false);
}

void VideoView::load_local_state_() {
    AppServices* svc = &host().services();
    std::string code = code_;
    std::weak_ptr<VideoView> weak = weak_from_this();
    std::thread([weak, svc, code]() {
        bool remember = true;
        double saved = 0.0;
        try {
            Settings st = svc->get_settings();
            remember = st.remember_progress;
        } catch (...) {
        }
        if (remember) {
            try {
                std::vector<HistoryEntry> entries = svc->get_history();
                for (const auto& entry : entries) {
                    if (entry.video_code == code) {
                        saved = entry.position_secs;
                        break;
                    }
                }
            } catch (...) {
            }
        }
        ui_post([weak, remember, saved]() {
            if (auto self = weak.lock()) {
                if (!self->alive_.load()) return;
                self->remember_progress_ = remember;
                self->resume_seconds_ = saved;
                self->consider_resume_prompt_();
            }
        });
    }).detach();
}

void VideoView::consider_resume_prompt_() {
    if (!resume_prompt_) return;
    const bool show = video_loaded_ && remember_progress_ && !resume_decided_ && resume_seconds_ >= 5.0;
    resume_prompt_.Visibility(show ? Visibility::Visible : Visibility::Collapsed);
    if (show && resume_text_) {
        resume_text_.Text(hs("上次看到 " + format_duration(static_cast<int64_t>(resume_seconds_)) + "，要从那里继续吗？"));
    }
}

void VideoView::resume_choice_(int mode) {
    if (!video_loaded_) return;
    resume_decided_ = true;
    if (mode == 1) {
        pending_seek_ = resume_seconds_;
        if (media_ready_) {
            seek_to_(resume_seconds_);
            pending_seek_.reset();
        }
        toast_("将从上次的进度继续播放。");
    } else {
        resume_seconds_ = 0.0;
        pending_seek_.reset();
        if (media_ready_) seek_to_(0.0);
    }
    consider_resume_prompt_();
}

void VideoView::save_progress_now_(bool force) {
    if (!remember_progress_ || !video_loaded_ || code_.empty()) return;
    if (!media_ready_ || !player_) {
        if (!force) return;
    }
    double pos = current_position_();
    double dur = current_duration_();
    if (dur <= 0.0) dur = media_duration_secs_;
    if (!force && pos < 2.0) return;
    if (pos < 0.0) pos = 0.0;
    if (dur > 0.0 && pos > dur) pos = dur;
    HistoryInput input;
    input.video_code = code_;
    input.title = (video_.chinese_title && !video_.chinese_title->empty()) ? *video_.chinese_title : video_.title;
    input.cover_url = video_.cover_url;
    if (video_.artist && !video_.artist->name.empty()) input.artist = video_.artist->name;
    if (dur > 0.0) input.duration = format_duration(static_cast<int64_t>(dur));
    input.position_secs = pos;
    input.duration_secs = dur;
    AppServices* svc = &host().services();
    std::thread([svc, input]() {
        try {
            svc->save_history(input);
        } catch (...) {
        }
    }).detach();
}

// ---------------------------------------------------------------------------------------------
// Versions, quality and the actual MediaPlayer
// ---------------------------------------------------------------------------------------------

void VideoView::setup_versions_() {
    versions_.clear();
    if (!video_.versions.empty()) {
        versions_ = video_.versions;
    } else {
        VideoVersion v;
        v.key = "default";
        v.title = video_.title;
        v.video_urls = video_.video_urls;
        versions_.push_back(std::move(v));
    }
    version_index_ = 0;
    if (versions_.size() > 1 && video_.current_version_key && !video_.current_version_key->empty()) {
        for (size_t i = 0; i < versions_.size(); ++i) {
            if (versions_[i].key == *video_.current_version_key) {
                version_index_ = static_cast<int>(i);
                break;
            }
        }
    }
    if (version_box_) {
        suppress_version_ = true;
        version_box_.Items().Clear();
        for (size_t i = 0; i < versions_.size(); ++i) {
            std::string label = versions_[i].title.empty() ? ("版本 " + std::to_string(i + 1)) : versions_[i].title;
            version_box_.Items().Append(winrt::box_value(hs(label)));
        }
        version_box_.SelectedIndex(version_index_);
        const bool has_version_choice = versions_.size() > 1;
        version_box_.IsEnabled(has_version_choice);
        // A single-version video has nothing to choose: hide both the caption and the box.
        version_box_.Visibility(has_version_choice ? Visibility::Visible : Visibility::Collapsed);
        if (version_label_) {
            version_label_.Visibility(has_version_choice ? Visibility::Visible : Visibility::Collapsed);
        }
        suppress_version_ = false;
    }
}

const std::vector<VideoSource>& VideoView::current_sources_() const {
    if (version_index_ >= 0 && static_cast<size_t>(version_index_) < versions_.size() &&
        !versions_[version_index_].video_urls.empty()) {
        return versions_[version_index_].video_urls;
    }
    return video_.video_urls;
}

int VideoView::choose_quality_(const std::vector<VideoSource>& sources) const {
    if (sources.empty()) return 0;
    const std::string want = ascii_lower(trim_copy(preferred_quality_));
    if (!want.empty() && want != "auto" && want != "自动") {
        for (size_t i = 0; i < sources.size(); ++i) {
            if (ascii_lower(sources[i].quality) == want) return static_cast<int>(i + 1);
        }
    }
    return 1;
}

void VideoView::populate_quality_box_() {
    if (!quality_box_) return;
    const auto& sources = current_sources_();
    suppress_quality_ = true;
    quality_box_.Items().Clear();
    quality_box_.Items().Append(winrt::box_value(hs("自动")));
    for (size_t i = 0; i < sources.size(); ++i) {
        std::string label = sources[i].quality.empty() ? ("线路 " + std::to_string(i + 1)) : sources[i].quality;
        quality_box_.Items().Append(winrt::box_value(hs(label)));
    }
    quality_index_ = choose_quality_(sources);
    if (quality_index_ >= static_cast<int>(sources.size()) + 1) quality_index_ = sources.empty() ? 0 : 1;
    quality_box_.SelectedIndex(quality_index_);
    quality_box_.IsEnabled(!sources.empty());
    suppress_quality_ = false;
}

void VideoView::ensure_player_() {
    if (player_) return;
    player_ = MediaPlayer{};
    player_.AutoPlay(true);
    player_element_.SetMediaPlayer(player_);
    try {
        player_.Volume(volume_);
        player_.IsMuted(muted_);
        player_.PlaybackSession().PlaybackRate(playback_rate_);
    } catch (...) {
    }
    std::weak_ptr<VideoView> weak = weak_from_this();
    player_.MediaOpened([weak](MediaPlayer const&, IInspectable const&) {
        ui_post([weak]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->on_media_opened_();
            }
        });
    });
    player_.MediaFailed([weak](MediaPlayer const&, MediaPlayerFailedEventArgs const& args) {
        std::string message;
        try {
            message = us(args.ErrorMessage());
        } catch (...) {
        }
        ui_post([weak, message]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->on_media_failed_(message);
            }
        });
    });
    player_.MediaEnded([weak](MediaPlayer const&, IInspectable const&) {
        ui_post([weak]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->on_media_ended_();
            }
        });
    });
    try {
        player_.PlaybackSession().PlaybackStateChanged([weak](auto const&, auto const&) {
            ui_post([weak]() {
                if (auto self = weak.lock()) {
                    if (self->alive_.load()) self->update_transport_ui_();
                }
            });
        });
    } catch (...) {
    }
}

void VideoView::start_source_(bool keep_position) {
    const auto& sources = current_sources_();
    if (sources.empty()) {
        media_ready_ = false;
        show_media_error_("没有可用的播放线路，请稍后重试。");
        return;
    }
    int idx = quality_index_ <= 0 ? 1 : quality_index_;
    if (idx > static_cast<int>(sources.size())) idx = static_cast<int>(sources.size());
    if (idx < 1) idx = 1;
    const VideoSource& source = sources[static_cast<size_t>(idx - 1)];
    if (source.link.empty()) {
        media_ready_ = false;
        show_media_error_("这个播放线路缺少地址，请切换清晰度后重试。");
        return;
    }

    double pos = keep_position ? current_position_() : 0.0;
    if (keep_position && pos > 0.0) pending_seek_ = pos;
    else pending_seek_.reset();
    slider_seek_target_.reset();

    try {
        ensure_player_();
    } catch (const std::exception& e) {
        show_media_error_(std::string("无法启动播放器：") + e.what());
        return;
    }
    media_ready_ = false;
    media_failed_ = false;
    media_duration_secs_ = 0.0;
    show_media_loading_();
    try {
        player_.Pause();
        player_.Source(nullptr);
    } catch (...) {
    }
    std::string url = source.link;
    try {
        url = host().media().proxify(source.link);
    } catch (...) {
    }
    try {
        player_.Source(MediaSource::CreateFromUri(Uri(hs(url))));
        player_.AutoPlay(true);
        player_.Play();
    } catch (const std::exception& e) {
        on_media_failed_(e.what());
    } catch (...) {
        on_media_failed_("MediaPlayer 无法创建播放源");
    }
}

void VideoView::retry_media_() {
    if (!video_loaded_) return;
    if (media_failed_ && failure_position_ > 0.0) pending_seek_ = failure_position_;
    start_source_(true);
}

void VideoView::on_media_opened_() {
    media_opened_once_ = true;
    media_ready_ = true;
    media_failed_ = false;
    try {
        media_duration_secs_ = ticks_to_seconds(player_.PlaybackSession().NaturalDuration());
    } catch (...) {
        media_duration_secs_ = 0.0;
    }
    if (pending_seek_ && *pending_seek_ > 0.0) {
        seek_to_(*pending_seek_);
        pending_seek_.reset();
    }
    try {
        player_.PlaybackSession().PlaybackRate(playback_rate_);
        player_.Volume(volume_);
        player_.IsMuted(muted_);
    } catch (...) {
    }
    hide_media_overlay_();
    ensure_timer_();
    update_transport_ui_();
    update_stats_text_();
    consider_resume_prompt_();
}

void VideoView::on_media_failed_(const std::string& technical) {
    media_ready_ = false;
    media_failed_ = true;
    try {
        failure_position_ = current_position_();
    } catch (...) {
        failure_position_ = 0.0;
    }
    std::string friendly = "视频加载失败，请检查网络后重试。";
    if (!technical.empty()) {
        friendly += "\n";
        friendly += technical.size() > 260 ? technical.substr(0, 260) + "…" : technical;
    }
    show_media_error_(friendly);
}

void VideoView::on_media_ended_() {
    save_progress_now_(true);
}

void VideoView::seek_to_(double seconds) {
    if (!player_ || !media_ready_) {
        pending_seek_ = seconds;
        return;
    }
    if (seconds < 0.0) seconds = 0.0;
    if (media_duration_secs_ > 0.0 && seconds > media_duration_secs_) seconds = media_duration_secs_;
    try {
        player_.PlaybackSession().Position(seconds_to_ticks(seconds));
    } catch (...) {
    }
}

double VideoView::current_position_() {
    if (!player_) return 0.0;
    try {
        return ticks_to_seconds(player_.PlaybackSession().Position());
    } catch (...) {
        return 0.0;
    }
}

double VideoView::current_duration_() {
    if (media_duration_secs_ > 0.0) return media_duration_secs_;
    if (!player_) return 0.0;
    try {
        double d = ticks_to_seconds(player_.PlaybackSession().NaturalDuration());
        if (d > 0.0) media_duration_secs_ = d;
        return media_duration_secs_;
    } catch (...) {
        return 0.0;
    }
}

void VideoView::on_version_changed_(int index) {
    if (suppress_version_) return;
    if (index < 0 || static_cast<size_t>(index) >= versions_.size() || index == version_index_) return;
    version_index_ = index;
    populate_quality_box_();
    if (download_picker_ && download_picker_.Visibility() == Visibility::Visible) {
        render_download_picker_();
    }
    start_source_(false);
}

void VideoView::on_quality_changed_(int index) {
    if (suppress_quality_) return;
    if (index < 0 || index == quality_index_) return;
    quality_index_ = index;
    start_source_(true);
}


// ---------------------------------------------------------------------------------------------
// Content rendering
// ---------------------------------------------------------------------------------------------

UIElement VideoView::build_controls_() {
    auto const pal = palette();
    StackPanel bar;
    bar.Orientation(Orientation::Horizontal);
    bar.Spacing(10);
    bar.VerticalAlignment(VerticalAlignment::Center);

    version_label_ = meta_text("版本", 12.5);
    bar.Children().Append(version_label_);
    version_box_ = ComboBox{};
    version_box_.MinWidth(170);
    version_box_.MaxWidth(300);
    version_box_.PlaceholderText(hs("选择版本"));
    std::weak_ptr<VideoView> weak = weak_from_this();
    version_box_.SelectionChanged([weak](IInspectable const& sender, SelectionChangedEventArgs const&) {
        if (auto self = weak.lock()) {
            if (!self->alive_.load()) return;
            self->on_version_changed_(sender.as<ComboBox>().SelectedIndex());
        }
    });
    bar.Children().Append(version_box_);

    Button reload = ghost_button("重新加载", 12.5);
    reload.Padding(Thickness{12, 6, 12, 6});
    on_click(reload, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->start_source_(true);
        }
    });
    bar.Children().Append(reload);

    TextBlock hint = meta_text("播放异常时可重新加载，或在视频设置中切换清晰度", 12.0);
    hint.VerticalAlignment(VerticalAlignment::Center);
    hint.Margin(Thickness{4, 0, 0, 0});
    bar.Children().Append(hint);
    return bar;
}

UIElement VideoView::build_actions_() {
    auto weak = weak_from_this();

    StackPanel actions;
    actions.Orientation(Orientation::Horizontal);
    actions.Spacing(6);
    actions.HorizontalAlignment(HorizontalAlignment::Right);
    actions.VerticalAlignment(VerticalAlignment::Center);

    subscribe_button_ = nullptr;
    subscribe_icon_ = nullptr;
    subscribe_label_ = nullptr;
    const bool can_subscribe = video_.artist && video_.artist->subscribe_user_id &&
                               !video_.artist->subscribe_user_id->empty() &&
                               video_.artist->subscribe_artist_id &&
                               !video_.artist->subscribe_artist_id->empty();
    if (can_subscribe) {
        subscribe_button_ = make_video_action_button(L"\uE716", "订阅", VideoActionTone::Primary,
                                                     subscribe_icon_, subscribe_label_);
        on_click(subscribe_button_, [weak]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->toggle_subscribe_();
            }
        });
        actions.Children().Append(subscribe_button_);
    }

    favorite_button_ = make_rating_half(true, favorite_icon_, favorite_label_);
    winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(favorite_button_, hs("点赞"));
    on_click(favorite_button_, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->toggle_favorite_();
        }
    });

    dislike_button_ = make_rating_half(false, dislike_icon_, dislike_label_);
    winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(dislike_button_, hs("不喜欢"));
    on_click(dislike_button_, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->toggle_dislike_();
        }
    });

    // The two rating actions read as a single pill: like half | hairline | dislike half.
    StackPanel rating;
    rating.Orientation(Orientation::Horizontal);
    rating.Height(32);
    rating.VerticalAlignment(VerticalAlignment::Center);
    rating.Children().Append(favorite_button_);
    Border rating_divider;
    rating_divider.Width(1);
    rating_divider.Height(32);
    rating_divider.Background(brush(palette().text_muted));
    rating_divider.Opacity(0.35);
    rating.Children().Append(rating_divider);
    rating.Children().Append(dislike_button_);
    actions.Children().Append(rating);

    watch_button_ = make_video_action_button(L"\uE823", "稍后观看", VideoActionTone::Neutral,
                                             watch_icon_, watch_label_);
    on_click(watch_button_, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->toggle_watch_later_();
        }
    });
    actions.Children().Append(watch_button_);

    playlist_button_ = make_video_action_button(L"\uE8FD", "加入播放列表", VideoActionTone::Neutral,
                                                playlist_icon_, playlist_label_);
    on_click(playlist_button_, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->toggle_playlist_picker_();
        }
    });
    actions.Children().Append(playlist_button_);

    download_button_ = make_video_action_button(L"\uE896", "下载", VideoActionTone::Neutral,
                                                download_icon_, download_label_);
    on_click(download_button_, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->toggle_download_picker_();
        }
    });
    actions.Children().Append(download_button_);

    return actions;
}

UIElement VideoView::build_title_() {
    auto weak = weak_from_this();

    StackPanel outer;
    outer.Spacing(12);

    // Web layout: the original (site) title comes first; the localized title and the
    // description live in the info box below.
    std::string original = video_.title;
    if (original.empty()) {
        original = (video_.chinese_title && !video_.chinese_title->empty()) ? *video_.chinese_title : code_;
    }
    TextBlock title = heading(original, 26.0);
    title.TextWrapping(TextWrapping::Wrap);
    title.IsTextSelectionEnabled(true);
    outer.Children().Append(title);

    // Author line: avatar / name open the uploader's homepage, the genre below opens its search,
    // and the account actions sit at the trailing edge of the same row (as on the web page).
    if (video_.artist && !video_.artist->name.empty()) {
        const Artist& artist = *video_.artist;
        const std::string uid = artist.user_id.value_or("");
        const std::string genre = artist.genre.value_or("");

        Grid author_row;
        author_row.ColumnSpacing(10);
        author_row.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
        author_row.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
        author_row.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));

        UIElement av = avatar_for(artist.avatar_url.value_or(""), artist.name, 38.0);
        if (!uid.empty()) {
            av.Tapped([weak, uid](IInspectable const&,
                                  winrt::Microsoft::UI::Xaml::Input::TappedRoutedEventArgs const&) {
                if (auto self = weak.lock()) {
                    if (self->alive_.load()) host().open_user(uid);
                }
            });
        }
        author_row.Children().Append(av);

        StackPanel names;
        names.Spacing(3);
        Button name_link = text_link_button(artist.name, 14.5, true, false);
        on_click(name_link, [weak, uid, name = artist.name, genre]() {
            if (auto self = weak.lock()) {
                if (!self->alive_.load()) return;
                if (!uid.empty()) host().open_user(uid);
                else host().open_search_filtered(name, genre, "");
            }
        });
        names.Children().Append(name_link);
        if (!genre.empty()) {
            Button genre_link = text_link_button(genre, 12.5, false, true);
            on_click(genre_link, [weak, genre]() {
                if (auto self = weak.lock()) {
                    if (self->alive_.load()) host().open_search_filtered("", genre, "");
                }
            });
            names.Children().Append(genre_link);
        }
        Grid::SetColumn(names, 1);
        author_row.Children().Append(names);
        FrameworkElement actions = build_actions_().as<FrameworkElement>();
        Grid::SetColumn(actions, 2);
        author_row.Children().Append(actions);
        outer.Children().Append(author_row);
    } else {
        // No uploader: keep the actions available rather than hiding them with the author line.
        outer.Children().Append(build_actions_());
    }
    return outer;
}

UIElement VideoView::build_playlist_picker_() {
    auto weak = weak_from_this();
    StackPanel inner;
    inner.Spacing(9);

    Grid head;
    head.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
    head.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
    TextBlock h = text("加入播放列表", 15.0, true, false);
    head.Children().Append(h);
    Button close = ghost_button("收起", 12.0);
    close.Padding(Thickness{8, 4, 8, 4});
    on_click(close, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->toggle_playlist_picker_();
        }
    });
    Grid::SetColumn(close, 1);
    head.Children().Append(close);
    inner.Children().Append(head);

    playlist_picker_body_ = StackPanel{};
    playlist_picker_body_.Spacing(6);
    playlist_picker_body_.Children().Append(meta_text("打开后会加载你的播放列表。", 12.5));
    inner.Children().Append(playlist_picker_body_);

    Grid create_row;
    create_row.ColumnSpacing(8);
    create_row.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
    create_row.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
    new_playlist_box_ = TextBox{};
    new_playlist_box_.PlaceholderText(hs("新播放列表名称"));
    new_playlist_box_.MaxWidth(320);
    Grid::SetColumn(new_playlist_box_, 0);
    create_row.Children().Append(new_playlist_box_);
    Button create = button("创建并加入", false, 12.5);
    create.Padding(Thickness{12, 6, 12, 6});
    on_click(create, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->create_playlist_and_add_();
        }
    });
    Grid::SetColumn(create, 1);
    create_row.Children().Append(create);
    inner.Children().Append(create_row);

    Border box = card(inner, 10.0, 14.0);
    return box;
}

UIElement VideoView::build_download_picker_() {
    auto weak = weak_from_this();
    StackPanel inner;
    inner.Spacing(9);

    Grid head;
    head.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
    head.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
    head.Children().Append(text("选择下载清晰度", 15.0, true, false));
    Button close = ghost_button("收起", 12.0);
    close.Padding(Thickness{8, 4, 8, 4});
    on_click(close, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->toggle_download_picker_();
        }
    });
    Grid::SetColumn(close, 1);
    head.Children().Append(close);
    inner.Children().Append(head);

    inner.Children().Append(meta_text("点击清晰度后立即开始下载，可在「下载」页查看进度。", 12.5));
    download_picker_body_ = StackPanel{};
    download_picker_body_.Spacing(8);
    inner.Children().Append(download_picker_body_);

    Border box = card(inner, 10.0, 14.0);
    return box;
}

void VideoView::toggle_download_picker_() {
    if (!download_picker_) return;
    const bool show = download_picker_.Visibility() != Visibility::Visible;
    download_picker_.Visibility(show ? Visibility::Visible : Visibility::Collapsed);
    update_picker_layout_();
    if (show) render_download_picker_();
}

void VideoView::render_download_picker_() {
    if (!download_picker_body_) return;
    download_picker_body_.Children().Clear();
    const auto& sources = current_sources_();
    if (sources.empty()) {
        download_picker_body_.Children().Append(meta_text("当前版本暂无可下载的清晰度。", 12.5));
        return;
    }
    std::weak_ptr<VideoView> weak = weak_from_this();
    StackPanel choices;
    choices.Orientation(Orientation::Horizontal);
    choices.Spacing(8);
    for (size_t i = 0; i < sources.size(); ++i) {
        const std::string label =
            sources[i].quality.empty() ? ("线路 " + std::to_string(i + 1)) : sources[i].quality;
        Button choice = button(label, false, 12.5);
        choice.MinWidth(88);
        const int index = static_cast<int>(i);
        on_click(choice, [weak, index]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->start_download_(index);
            }
        });
        choices.Children().Append(choice);
    }
    download_picker_body_.Children().Append(choices);
}

void VideoView::start_download_(int source_index) {
    if (!alive_.load() || !video_loaded_) return;
    if (version_index_ < 0 || static_cast<size_t>(version_index_) >= versions_.size()) {
        toast_("当前版本信息尚未准备好，请稍后重试。");
        return;
    }
    const auto& sources = current_sources_();
    if (source_index < 0 || static_cast<size_t>(source_index) >= sources.size()) {
        toast_("这个清晰度暂时不可用，请选择其他清晰度。");
        return;
    }
    const VideoSource& source = sources[static_cast<size_t>(source_index)];
    if (source.link.empty()) {
        toast_("这个清晰度缺少下载地址，请选择其他清晰度。");
        return;
    }

    const VideoVersion& version = versions_[static_cast<size_t>(version_index_)];
    const std::string version_key = version.key.empty() ? "default" : version.key;
    const std::string version_title = version.title;
    const std::string quality =
        source.quality.empty() ? "默认清晰度" : source.quality;
    const std::string display_title =
        (video_.chinese_title && !video_.chinese_title->empty()) ? *video_.chinese_title
                                                                : video_.title;

    AppServices& svc = host().services();
    try {
        // Downloads are keyed by video + version + quality: report an existing task rather than
        // restarting it. Finished / failed / paused tasks can be managed from the Downloads page.
        for (const auto& existing : svc.get_downloads()) {
            if (existing.video_code != code_ || existing.version_key != version_key ||
                existing.quality != quality) {
                continue;
            }
            if (existing.state == DownloadState::Completed) {
                toast_("这个清晰度已经下载完成，可在「下载」页打开。");
                return;
            }
            if (existing.state == DownloadState::Queued ||
                existing.state == DownloadState::Downloading) {
                toast_("这个清晰度已经在下载队列中，可在「下载」页查看进度。");
                return;
            }
            if (existing.state == DownloadState::Paused) {
                svc.resume_download(existing.id);
                toast_("已继续下载这个清晰度。");
                return;
            }
            // Failed downloads are restarted below by re-enqueueing the same request.
        }

        DownloadRequest request;
        request.video_code = code_;
        request.title = display_title.empty() ? code_ : display_title;
        request.cover_url = video_.cover_url;
        if (video_.artist && !video_.artist->name.empty()) request.artist = video_.artist->name;
        request.version_key = version_key;
        request.version_title = version_title;
        request.quality = quality;
        request.url = source.link;
        request.subtype = source.subtype;
        svc.enqueue_download(request);
        toast_("已开始下载：" + quality);
    } catch (const AppError& error) {
        toast_(error.message());
    } catch (const std::exception& error) {
        toast_(error.what());
    } catch (...) {
        toast_("无法开始下载，请稍后重试。");
    }
}

UIElement VideoView::build_side_() {
    auto weak = weak_from_this();
    side_col_ = Grid{};
    side_col_.HorizontalAlignment(HorizontalAlignment::Stretch);
    side_col_.VerticalAlignment(VerticalAlignment::Top);
    side_frame_ = nullptr;
    sticky_side_transform_ = TranslateTransform{};
    side_col_.RenderTransform(sticky_side_transform_);
    sticky_pin_offset_ = -1.0;
    side_list_ = nullptr;
    has_side_panel_ = false;

    // The side column only carries the series playlist: the author and work-info blocks moved
    // into the main column and related videos live in the "相关推荐" tab next to the comments.
    if (!video_.playlist || video_.playlist->video.empty()) {
        side_col_.Visibility(Visibility::Collapsed);
        return side_col_;
    }
    const Playlist& playlist = *video_.playlist;
    bool any_episode = false;
    for (const auto& item : playlist.video) {
        if (!item.video_code.empty()) {
            any_episode = true;
            break;
        }
    }
    if (!any_episode) {
        side_col_.Visibility(Visibility::Collapsed);
        return side_col_;
    }

    auto const pal = palette();
    Border frame;
    frame.Background(brush(pal.card));
    frame.BorderBrush(brush(pal.border));
    frame.BorderThickness(Thickness{1, 1, 1, 1});
    frame.CornerRadius(CornerRadius{12, 12, 12, 12});
    frame.Padding(Thickness{12, 14, 10, 12});
    frame.HorizontalAlignment(HorizontalAlignment::Stretch);
    frame.VerticalAlignment(VerticalAlignment::Top);
    side_frame_ = frame;

    Grid layout;
    layout.RowDefinitions().Append(row_def(GridLength{0, GridUnitType::Auto}));
    layout.RowDefinitions().Append(row_def(GridLength{1, GridUnitType::Star}));

    StackPanel header;
    header.Spacing(4);
    header.Margin(Thickness{0, 0, 2, 9});

    const std::string list_name =
        (playlist.playlist_name && !playlist.playlist_name->empty()) ? *playlist.playlist_name
                                                                     : std::string("播放列表");
    if (playlist.list_code && !playlist.list_code->empty()) {
        Button list_link = text_link_button(list_name, 15.0 ,true ,false);
        on_click(list_link, [weak, code = *playlist.list_code, name = list_name]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) host().open_playlist(code, name);
            }
        });
        header.Children().Append(list_link);
    } else {
        TextBlock list_label = wrapped(list_name, 15.0, true, false);
        list_label.MaxLines(2);
        list_label.TextTrimming(TextTrimming::CharacterEllipsis);
        header.Children().Append(list_label);
    }

    std::string artist_name;
    std::optional<std::string> artist_id;
    if (video_.artist) {
        artist_name = video_.artist->name;
        if (video_.artist->user_id && !video_.artist->user_id->empty()) artist_id = video_.artist->user_id;
    }
    if (artist_name.empty()) artist_name = "未知作者";
    StackPanel byline;
    byline.Orientation(Orientation::Horizontal);
    byline.Spacing(0);
    if (artist_id) {
        Button artist_link = text_link_button(artist_name, 13.0, false ,false);
        on_click(artist_link, [weak, id = *artist_id]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) host().open_user(id);
            }
        });
        byline.Children().Append(artist_link);
    } else {
        TextBlock artist_label = text(artist_name, 13.0, false, false);
        artist_label.VerticalAlignment(VerticalAlignment::Center);
        byline.Children().Append(artist_label);
    }
    TextBlock count_label =
        meta_text(" · " + std::to_string(playlist.video.size()) + " 部影片", 12.5);
    count_label.VerticalAlignment(VerticalAlignment::Center);
    byline.Children().Append(count_label);
    header.Children().Append(byline);
    layout.Children().Append(header);

    ScrollViewer list;
    list.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
    list.VerticalScrollMode(ScrollMode::Auto);
    list.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
    list.HorizontalScrollMode(ScrollMode::Disabled);
    list.HorizontalAlignment(HorizontalAlignment::Stretch);
    list.VerticalAlignment(VerticalAlignment::Stretch);
    ScrollViewer::SetIsVerticalScrollChainingEnabled(list, false);

    StackPanel episodes;
    episodes.Spacing(7.0);
    episodes.Margin(Thickness{0, 0, 2, 0});
    for (const auto& item : playlist.video) {
        if (item.video_code.empty()) continue;
        const bool current = item.video_code == code_;
        Button row = media_row_button(item, current);
        on_click(row, [weak, target = item.video_code]() {
            if (auto self = weak.lock()) {
                if (!self->alive_.load()) return;
                if (target != self->code_) host().open_video(target);
            }
        });
        episodes.Children().Append(row);
    }
    list.Content(episodes);
    Grid::SetRow(list, 1);
    layout.Children().Append(list);
    frame.Child(layout);
    side_col_.Children().Append(frame);
    side_list_ = list;
    side_col_.SizeChanged([weak](IInspectable const&, SizeChangedEventArgs const&) {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->update_sticky_side_();
        }
    });
    frame.SizeChanged([weak](IInspectable const&, SizeChangedEventArgs const&) {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->update_sticky_side_();
        }
    });
    has_side_panel_ = true;
    return side_col_;
}

UIElement VideoView::build_info_() {
    auto weak = weak_from_this();
    StackPanel inner;
    inner.Spacing(8.0);

    std::string meta;
    if (video_.views && !video_.views->empty()) meta += "观看次数：" + *video_.views;
    if (video_.upload_time && !video_.upload_time->empty()) {
        if (!meta.empty()) meta += "    ";
        meta += "发布日期：" + *video_.upload_time;
    }
    if (!meta.empty()) inner.Children().Append(meta_text(meta, 13.0));

    const std::string chinese =
        (video_.chinese_title && !video_.chinese_title->empty()) ? *video_.chinese_title : std::string();
    if (!chinese.empty() && chinese != video_.title) {
        TextBlock cn = wrapped(chinese, 17.0, true, false);
        cn.IsTextSelectionEnabled(true);
        inner.Children().Append(cn);
    }

    if (video_.introduction && !video_.introduction->empty()) {
        // Three naturally wrapped lines by default; clicking toggles the full, line-preserving text.
        intro_original_ = *video_.introduction;
        intro_body_ = wrapped(collapsed_introduction(intro_original_), 14.0, false, false);
        intro_body_.LineHeight(22.0);
        intro_body_.Foreground(brush(palette().text));
        intro_body_.TextWrapping(TextWrapping::Wrap);
        intro_body_.MaxLines(3);
        intro_body_.TextTrimming(TextTrimming::CharacterEllipsis);
        intro_expanded_ = false;
        ToolTipService::SetToolTip(intro_body_, winrt::box_value(hs("点击展开或收起简介")));
        intro_body_.Tapped([weak](IInspectable const&,
                                  winrt::Microsoft::UI::Xaml::Input::TappedRoutedEventArgs const&) {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->toggle_intro_();
            }
        });
        inner.Children().Append(intro_body_);
    }
    return card(inner, 12.0, 16.0);
}

UIElement VideoView::build_tags_() {
    auto const pal = palette();
    auto weak = weak_from_this();
    tags_grid_ = Grid{};
    tags_grid_.RowSpacing(8.0);
    tags_grid_.HorizontalAlignment(HorizontalAlignment::Left);
    tag_chips_.clear();
    for (const auto& tag : video_.tags) {
        if (tag.empty()) continue;
        const std::string label = "#" + tag;
        Button b;
        b.Content(winrt::box_value(hs(label)));
        b.FontSize(12.5);
        b.MinHeight(28);
        b.MinWidth(0);
        b.Padding(Thickness{10, 4, 10, 5});
        b.CornerRadius(CornerRadius{14, 14, 14, 14});
        b.Background(brush(pal.chip));
        b.Foreground(brush(pal.text));
        b.BorderBrush(brush(pal.border));
        b.BorderThickness(Thickness{1, 1, 1, 1});
        b.HorizontalAlignment(HorizontalAlignment::Left);
        b.VerticalAlignment(VerticalAlignment::Center);
        auto res = b.Resources();
        res.Insert(box_value(L"ButtonBackgroundPointerOver"), brush(pal.chip_hover));
        res.Insert(box_value(L"ButtonBackgroundPressed"), brush(pal.chip_pressed));
        res.Insert(box_value(L"ButtonBorderBrushPointerOver"), brush(pal.border));
        res.Insert(box_value(L"ButtonBorderBrushPressed"), brush(pal.border));
        // Tags shown on the site include game and character names that are not in the
        // tag-filter option list, so search them as a keyword instead of a tag filter.
        on_click(b, [weak, tag]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) host().open_search(tag);
            }
        });
        const double w = estimate_utf8_width(label, 12.5) + 24.0;
        tag_chips_.emplace_back(b, w);
    }
    return tags_grid_;
}

void VideoView::layout_tags_(double available) {
    if (!tags_grid_ || tag_chips_.empty()) return;
    available = std::max(160.0, available);
    std::vector<std::vector<size_t>> rows;
    std::vector<size_t> cur;
    double used = 0.0;
    for (size_t i = 0; i < tag_chips_.size(); ++i) {
        const double w = std::min(tag_chips_[i].second, available);
        if (!cur.empty() && used + 8.0 + w > available + 0.5) {
            rows.push_back(cur);
            cur.clear();
            used = 0.0;
        }
        used = cur.empty() ? w : used + 8.0 + w;
        cur.push_back(i);
    }
    if (!cur.empty()) rows.push_back(cur);
    if (rows.empty()) return;

    // Detach the chips from the previous row panels before placing them again.
    for (uint32_t i = 0; i < tags_grid_.Children().Size(); ++i) {
        if (auto old_row = tags_grid_.Children().GetAt(i).try_as<StackPanel>()) {
            old_row.Children().Clear();
        }
    }
    tags_grid_.Children().Clear();
    tags_grid_.ColumnDefinitions().Clear();
    tags_grid_.RowDefinitions().Clear();
    tags_grid_.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
    // One Auto-width horizontal panel per row: chips keep their measured content width and a
    // consistent 8px gap, while the row only takes the height it actually needs.
    for (size_t r = 0; r < rows.size(); ++r) {
        tags_grid_.RowDefinitions().Append(row_def(GridLength{0, GridUnitType::Auto}));
        StackPanel row;
        row.Orientation(Orientation::Horizontal);
        row.Spacing(8.0);
        row.HorizontalAlignment(HorizontalAlignment::Left);
        for (const size_t chip_index : rows[r]) {
            Button chip_button = tag_chips_[chip_index].first;
            chip_button.HorizontalAlignment(HorizontalAlignment::Left);
            row.Children().Append(chip_button);
        }
        Grid::SetRow(row, static_cast<int>(r));
        tags_grid_.Children().Append(row);
    }
}

void VideoView::toggle_intro_() {
    if (!intro_body_) return;
    intro_expanded_ = !intro_expanded_;
    try {
        intro_body_.Text(hs(intro_expanded_ ? intro_original_ : collapsed_introduction(intro_original_)));
        intro_body_.Foreground(brush(palette().text));
        intro_body_.TextWrapping(TextWrapping::Wrap);
        intro_body_.MaxLines(intro_expanded_ ? 0 : 3);
        intro_body_.TextTrimming(intro_expanded_ ? TextTrimming::None : TextTrimming::CharacterEllipsis);
    } catch (...) {
    }
}

Grid VideoView::build_related_() {
    auto weak = weak_from_this();
    related_panel_ = Grid{};
    related_panel_.RowSpacing(kVideoCardGap);
    related_panel_.ColumnSpacing(kVideoCardGap);
    related_panel_.HorizontalAlignment(HorizontalAlignment::Stretch);
    related_cards_.clear();
    related_simplified_ = false;
    bool has_group_style = false;
    double group_target_width = kVideoCardTargetWidth;
    int shown = 0;
    for (const auto& source : video_.related_hanimes) {
        if (source.video_code.empty()) continue;
        HanimeInfo item = source;
        item.is_playing = item.video_code == code_;
        if (!has_group_style) {
            related_simplified_ = is_simplified_video_card(item);
            group_target_width = video_card_target_width(related_simplified_);
            has_group_style = true;
        }
        Button card = build_video_card(item, true, group_target_width, true).card;
        on_click(card, [weak, target = item.video_code]() {
            if (auto self = weak.lock()) {
                if (!self->alive_.load()) return;
                if (target != self->code_) host().open_video(target);
            }
        });
        related_panel_.Children().Append(card);
        related_cards_.push_back(card);
        if (++shown >= 24) break;
    }
    if (shown == 0) {
        related_panel_.Children().Append(meta_text("暂无相关推荐。", 13.0));
    }
    return related_panel_;
}

void VideoView::layout_related_(double main_width) {
    if (!related_panel_) return;
    try {
        related_panel_.ColumnDefinitions().Clear();
        related_panel_.RowDefinitions().Clear();
        if (related_cards_.empty()) return;
        const double available = std::max(160.0, main_width);
        const double target_width = video_card_target_width(related_simplified_);
        const int cols = std::clamp(
            static_cast<int>(std::floor((available + kVideoCardGap) /
                                        (target_width + kVideoCardGap))),
            1, related_simplified_ ? 10 : 8);
        const int rows = (static_cast<int>(related_cards_.size()) + cols - 1) / cols;
        for (int c = 0; c < cols; ++c) {
            related_panel_.ColumnDefinitions().Append(
                col_def(GridLength{1.0, GridUnitType::Star}));
        }
        for (int r = 0; r < rows; ++r) {
            related_panel_.RowDefinitions().Append(row_def(GridLength{0.0, GridUnitType::Auto}));
        }
        for (size_t i = 0; i < related_cards_.size(); ++i) {
            const int index = static_cast<int>(i);
            Grid::SetColumn(related_cards_[i], index % cols);
            Grid::SetRow(related_cards_[i], index / cols);
        }
    } catch (...) {
    }
}

void VideoView::reset_sticky_side_() {
    sticky_pin_offset_ = -1.0;
    try {
        if (sticky_expr_) sticky_expr_.SetScalarParameter(L"StickyPinOffset", 10000000.0f);
        if (sticky_side_transform_) sticky_side_transform_.Y(0.0);
    } catch (...) {
    }
}

void VideoView::update_side_viewport_() {
    if (!side_col_) return;
    try {
        const bool constrain = has_side_panel_ && !narrow_mode_applied_ && !is_immersive_();
        double viewport = page_scroll_ ? page_scroll_.ViewportHeight() : 0.0;
        if (!(viewport > 0.0) && root_) viewport = root_.ActualHeight();
        // The sticky panel sits page_panel_'s top margin below the viewport top, so subtract
        // that inset: the panel never exceeds the window height and its bottom stays fully
        // visible (including the inner scrollbar) once pinned.
        const double top_inset = page_panel_ ? page_panel_.Margin().Top : 0.0;
        const double target = (constrain && viewport > top_inset)
                                  ? viewport - top_inset
                                  : std::numeric_limits<double>::quiet_NaN();
        // Cap the whole Grid (not the frame) at the visible viewport height: the Auto header
        // row keeps its size and the Star ScrollViewer row gets the remaining finite height,
        // so a long episode list scrolls inside the panel instead of growing past the window.
        // A short list still shrinks to its content height.
        const double current = side_col_.MaxHeight();
        if (std::isnan(target)) {
            if (!std::isnan(current)) side_col_.MaxHeight(target);
        } else if (std::isnan(current) || std::abs(current - target) > 0.5) {
            side_col_.MaxHeight(target);
        }
        if (!std::isnan(side_col_.Height())) side_col_.Height(std::numeric_limits<double>::quiet_NaN());
    } catch (...) {
    }
}

void VideoView::update_sticky_side_() {
    if (!side_col_ || !side_frame_ || !body_grid_ || !page_panel_ || !page_scroll_) return;
    const bool active = has_side_panel_ && !narrow_mode_applied_ && !is_immersive_() &&
                        page_scroll_.Visibility() == Visibility::Visible;
    if (!active) {
        reset_sticky_side_();
        return;
    }
    try {
        // Set up the compositor expression once per side panel. The panel stays in its normal
        // slot inside the page ScrollViewer; only while it is pinned does it receive a
        // Translation equal to (scroll offset - offset at which its top reaches the viewport
        // top). The expression reads the ScrollViewer's manipulation Translation, so the
        // translation is produced on the compositor in the same frame as the scroll.
        if (!sticky_expr_) {
            using winrt::Microsoft::UI::Xaml::Hosting::ElementCompositionPreview;
            ElementCompositionPreview::SetIsTranslationEnabled(side_col_, true);
            side_visual_ = ElementCompositionPreview::GetElementVisual(side_col_);
            auto compositor = side_visual_.Compositor();
            scroll_manip_ = ElementCompositionPreview::GetScrollViewerManipulationPropertySet(page_scroll_);
            auto expr = compositor.CreateExpressionAnimation(
                L"Max(0, 0 - ScrollManip.Translation.Y - StickyPinOffset)");
            expr.SetReferenceParameter(L"ScrollManip", scroll_manip_);
            expr.SetScalarParameter(L"StickyPinOffset", 10000000.0f);
            side_visual_.StartAnimation(L"Translation.Y", expr);
            sticky_expr_ = expr;
        }
        // Offset of the body row relative to the page content. Once the page has scrolled
        // this far the sidebar's natural viewport position has reached the page's top
        // inset, which is where the zero-strength Translation holds it.
        const double pin_offset = std::max(
            0.0,
            static_cast<double>(body_grid_.TransformToVisual(page_panel_)
                                    .TransformPoint(winrt::Windows::Foundation::Point{0.0f, 0.0f})
                                    .Y));
        if (sticky_expr_) {
            if (sticky_pin_offset_ < 0.0 || std::abs(sticky_pin_offset_ - pin_offset) > 0.25) {
                sticky_pin_offset_ = pin_offset;
                sticky_expr_.SetScalarParameter(L"StickyPinOffset", static_cast<float>(pin_offset));
            }
            if (sticky_side_transform_ && sticky_side_transform_.Y() != 0.0) {
                sticky_side_transform_.Y(0.0);
            }
        } else if (sticky_side_transform_) {
            sticky_pin_offset_ = pin_offset;
            sticky_side_transform_.Y(std::max(0.0, page_scroll_.VerticalOffset() - pin_offset));
        }
    } catch (...) {
        sticky_expr_ = nullptr;
        scroll_manip_ = nullptr;
        side_visual_ = nullptr;
    }
}

void VideoView::set_info_tab_(bool related) {
    related_tab_active_ = related;
    try {
        if (comments_panel_) comments_panel_.Visibility(related ? Visibility::Collapsed : Visibility::Visible);
        if (related_panel_) related_panel_.Visibility(related ? Visibility::Visible : Visibility::Collapsed);
        const auto pal = palette();
        // Only the colour changes on selection; the font weight must stay put or the CJK
        // label switches faces and its glyph height/stroke rendering jumps (see tab_text_button).
        auto paint = [&pal](Button b, bool active) {
            if (!b) return;
            b.Foreground(brush(active ? pal.accent : pal.text_muted));
        };
        paint(comments_tab_button_, !related);
        paint(related_tab_button_, related);
    } catch (...) {
    }
}

UIElement VideoView::build_body_() {
    auto weak = weak_from_this();
    body_grid_ = Grid{};
    body_grid_.RowSpacing(18.0);
    body_grid_.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
    body_side_col_ = col_def(GridLength{kVideoSideWidth, GridUnitType::Pixel});
    body_grid_.ColumnDefinitions().Append(body_side_col_);
    body_grid_.RowDefinitions().Append(row_def(GridLength{0, GridUnitType::Auto}));
    body_grid_.RowDefinitions().Append(row_def(GridLength{0, GridUnitType::Auto}));

    main_col_ = StackPanel{};
    main_col_.Spacing(16.0);

    // Keep the video full-width above the body. These controls stay in the main column
    // even when the side column stacks underneath on a narrow window.
    StackPanel header;
    header.Spacing(10.0);
    header.Children().Append(build_title_());
    main_col_.Children().Append(header);

    picker_host_ = StackPanel{};
    picker_host_.Spacing(10.0);
    playlist_picker_ = build_playlist_picker_().as<Border>();
    playlist_picker_.Visibility(Visibility::Collapsed);
    picker_host_.Children().Append(playlist_picker_);

    download_picker_ = build_download_picker_().as<Border>();
    download_picker_.Visibility(Visibility::Collapsed);
    picker_host_.Children().Append(download_picker_);
    main_col_.Children().Append(picker_host_);

    // Work info box in the main column (web layout): views + release date, localized title
    // and the description, with no "作品介绍" heading. Tags are clickable search chips.
    main_col_.Children().Append(build_info_());
    bool has_tags = false;
    for (const auto& tag : video_.tags) {
        if (!tag.empty()) {
            has_tags = true;
            break;
        }
    }
    if (has_tags) main_col_.Children().Append(build_tags_());

    // Main-column tabs: comments (default) and related recommendations.
    related_tab_active_ = false;
    comments_tab_button_ = tab_text_button("评论", true);
    related_tab_button_ = tab_text_button("相关推荐", false);
    on_click(comments_tab_button_, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->set_info_tab_(false);
        }
    });
    on_click(related_tab_button_, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->set_info_tab_(true);
        }
    });
    StackPanel tab_bar;
    tab_bar.Orientation(Orientation::Horizontal);
    tab_bar.Spacing(14.0);
    tab_bar.Children().Append(comments_tab_button_);
    tab_bar.Children().Append(related_tab_button_);

    comments_panel_ = build_comments_().as<StackPanel>();
    related_panel_ = build_related_();
    related_panel_.Visibility(Visibility::Collapsed);

    main_col_.Children().Append(tab_bar);
    main_col_.Children().Append(comments_panel_);
    main_col_.Children().Append(related_panel_);

    Grid::SetColumn(main_col_, 0);
    Grid::SetRow(main_col_, 0);
    body_grid_.Children().Append(main_col_);

    build_side_();
    // Without a playlist there is no side panel; collapse its column so the main column keeps
    // the full width instead of leaving a 320px empty gutter on the right.
    if (body_side_col_) {
        body_side_col_.Width(GridLength{has_side_panel_ ? kVideoSideWidth : 0.0, GridUnitType::Pixel});
    }
    // The series panel stays in the body grid next to the main column. apply_layout_ moves it
    // below the main column in the narrow layout; in the wide layout it is the in-flow sticky
    // element handled by update_sticky_side_.
    Grid::SetColumn(side_col_, 1);
    Grid::SetRow(side_col_, 0);
    body_grid_.Children().Append(side_col_);
    body_grid_.ColumnSpacing(has_side_panel_ ? 24.0 : 0.0);
    body_grid_.SizeChanged([weak](IInspectable const&, SizeChangedEventArgs const&) {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->update_sticky_side_();
        }
    });

    narrow_mode_applied_ = false;
    update_picker_layout_();
    return body_grid_;
}

void VideoView::render_content_() {
    if (!page_panel_) return;
    page_panel_.Children().Clear();
    body_grid_ = nullptr;
    reset_sticky_side_();
    sticky_expr_ = nullptr;
    scroll_manip_ = nullptr;
    side_visual_ = nullptr;
    side_col_ = nullptr;
    side_list_ = nullptr;
    sticky_side_transform_ = nullptr;
    side_frame_ = nullptr;
    main_col_ = nullptr;
    picker_host_ = nullptr;
    intro_body_ = nullptr;
    intro_original_.clear();
    intro_expanded_ = false;
    tags_grid_ = nullptr;
    tag_chips_.clear();
    subscribe_button_ = nullptr;
    subscribe_icon_ = nullptr;
    subscribe_label_ = nullptr;
    favorite_button_ = nullptr;
    favorite_icon_ = nullptr;
    favorite_label_ = nullptr;
    dislike_button_ = nullptr;
    dislike_icon_ = nullptr;
    dislike_label_ = nullptr;
    watch_button_ = nullptr;
    watch_icon_ = nullptr;
    watch_label_ = nullptr;
    playlist_button_ = nullptr;
    playlist_icon_ = nullptr;
    playlist_label_ = nullptr;
    download_button_ = nullptr;
    download_icon_ = nullptr;
    download_label_ = nullptr;
    comments_tab_button_ = nullptr;
    related_tab_button_ = nullptr;
    comments_panel_ = nullptr;
    related_panel_ = nullptr;
    related_cards_.clear();
    related_tab_active_ = false;
    has_side_panel_ = false;
    if (!video_loaded_) return;

    player_section_ = StackPanel{};
    player_section_.Spacing(10.0);
    resume_prompt_ = Border{};
    resume_prompt_.Background(brush(palette().surface_alt));
    resume_prompt_.BorderBrush(brush(palette().border));
    resume_prompt_.BorderThickness(Thickness{1, 1, 1, 1});
    resume_prompt_.CornerRadius(CornerRadius{10, 10, 10, 10});
    resume_prompt_.Padding(Thickness{14, 10, 14, 10});
    resume_prompt_.Visibility(Visibility::Collapsed);
    {
        Grid row;
        row.ColumnSpacing(10);
        row.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
        row.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
        row.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
        resume_text_ = wrapped("继续上次的播放进度？", 13.0, false, false);
        resume_text_.VerticalAlignment(VerticalAlignment::Center);
        row.Children().Append(resume_text_);
        auto weak = weak_from_this();
        Button cont = button("继续播放", true, 12.5);
        cont.Padding(Thickness{12, 6, 12, 6});
        on_click(cont, [weak]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->resume_choice_(1);
            }
        });
        Grid::SetColumn(cont, 1);
        row.Children().Append(cont);
        Button restart = ghost_button("从头播放", 12.5);
        restart.Padding(Thickness{12, 6, 12, 6});
        on_click(restart, [weak]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->resume_choice_(0);
            }
        });
        Grid::SetColumn(restart, 2);
        row.Children().Append(restart);
        resume_prompt_.Child(row);
    }
    player_section_.Children().Append(resume_prompt_);
    player_section_.Children().Append(player_border_);
    page_panel_.Children().Append(player_section_);

    populate_quality_box_();
    consider_resume_prompt_();
    page_panel_.Children().Append(build_body_());
    update_action_ui_();
    apply_layout_(root_.ActualWidth());
    consider_resume_prompt_();
}

// ---------------------------------------------------------------------------------------------
// Account actions
// ---------------------------------------------------------------------------------------------

// Keep the pickers just below the action row when stacked. In narrow mode they sit at the
// bottom of the main column instead of pushing the title and comments apart.
void VideoView::update_picker_layout_() {
    if (!picker_host_ || !playlist_picker_ || !download_picker_) return;
    const bool show_playlist = playlist_picker_.Visibility() == Visibility::Visible;
    const bool show_download = download_picker_.Visibility() == Visibility::Visible;
    try {
        if (narrow_mode_applied_) {
            picker_host_.Visibility((show_playlist || show_download) ? Visibility::Visible : Visibility::Collapsed);
            return;
        }
        if (picker_host_.Visibility() != Visibility::Visible) picker_host_.Visibility(Visibility::Visible);
        if (picker_host_.Children().Size() != 2) {
            picker_host_.Children().Clear();
            picker_host_.Children().Append(playlist_picker_);
            picker_host_.Children().Append(download_picker_);
        }
    } catch (...) {
    }
}

std::string VideoView::playlist_csrf_() const { return current_csrf_(); }

void VideoView::update_action_ui_() {
    try {
        if (subscribe_button_ && video_.artist) {
            const bool subscribed = video_.artist->is_subscribed;
            if (subscribe_label_) {
                subscribe_label_.Text(hs(subscribe_busy_ ? "处理中…" : (subscribed ? "已订阅" : "订阅")));
            }
            if (subscribe_icon_) subscribe_icon_.Glyph(subscribed ? L"\uE73E" : L"\uE716");
            paint_video_action(subscribe_button_, subscribe_icon_, subscribe_label_,
                               subscribed ? VideoActionTone::Tonal : VideoActionTone::Primary);
            subscribe_button_.IsEnabled(!subscribe_busy_);
        }
        if (favorite_button_) {
            std::string caption;
            if (favorite_busy_) {
                caption = "处理中…";
            } else if (video_.like_percent) {
                caption = std::to_string(*video_.like_percent) + "%";
                if (video_.like_total && *video_.like_total > 0) {
                    caption += " (" + std::to_string(*video_.like_total) + ")";
                }
            } else {
                caption = video_.is_fav ? "已点赞" : "点赞";
            }
            if (favorite_label_) favorite_label_.Text(hs(caption));
            if (favorite_icon_) favorite_icon_.Data(thumb_geometry(true, video_.is_fav));
            paint_rating_half(favorite_button_, favorite_icon_, favorite_label_, true, video_.is_fav);
            favorite_button_.IsEnabled(!favorite_busy_ && !dislike_busy_);
        }
        if (dislike_button_) {
            if (dislike_icon_) dislike_icon_.Data(thumb_geometry(false, video_.is_unlike));
            paint_rating_half(dislike_button_, dislike_icon_, dislike_label_, false, video_.is_unlike);
            dislike_button_.IsEnabled(!dislike_busy_ && !favorite_busy_);
        }
        if (watch_button_) {
            if (watch_label_) {
                watch_label_.Text(hs(watch_busy_ ? "处理中…" : (video_.my_list.is_watch_later ? "已稍后观看" : "稍后观看")));
            }
            if (watch_icon_) watch_icon_.Glyph(L"\uE823");
            paint_video_action(watch_button_, watch_icon_, watch_label_, VideoActionTone::Neutral);
            watch_button_.IsEnabled(!watch_busy_);
        }
        if (playlist_button_) {
            if (playlist_label_) playlist_label_.Text(hs(playlist_busy_ ? "处理中…" : "加入播放列表"));
            if (playlist_icon_) playlist_icon_.Glyph(L"\uE8FD");
            paint_video_action(playlist_button_, playlist_icon_, playlist_label_, VideoActionTone::Neutral);
            playlist_button_.IsEnabled(!playlist_busy_);
        }
        if (download_button_) {
            if (download_label_) download_label_.Text(hs("下载"));
            if (download_icon_) download_icon_.Glyph(L"\uE896");
            paint_video_action(download_button_, download_icon_, download_label_, VideoActionTone::Neutral);
        }
    } catch (...) {
    }
}

void VideoView::toggle_subscribe_() {
    if (subscribe_busy_ || !video_.artist) return;
    const std::string uid = video_.artist->subscribe_user_id.value_or("");
    const std::string aid = video_.artist->subscribe_artist_id.value_or("");
    if (uid.empty() || aid.empty()) return;
    const std::string csrf = playlist_csrf_();
    if (csrf.empty()) {
        login_prompt_("请先登录后再订阅作者。");
        return;
    }
    const bool target = !video_.artist->is_subscribed;
    subscribe_busy_ = true;
    update_action_ui_();
    AppServices* svc = &host().services();
    auto weak = weak_from_this();
    std::thread([weak, svc, uid, aid, csrf, target]() {
        try {
            // Matches Android's NetworkRepo.subscribeArtist: POST `subscribe` with the CSRF
            // token and the uploader's hidden subscribe-user-id / subscribe-artist-id fields.
            svc->subscribe_artist(uid, aid, target, csrf);
            ui_post([weak, target]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->subscribe_busy_ = false;
                    if (self->video_.artist) self->video_.artist->is_subscribed = target;
                    self->update_action_ui_();
                    self->toast_(target ? "已订阅该用户。" : "已取消订阅。");
                }
            });
        } catch (const AppError& e) {
            std::string msg = e.message();
            std::string errcode = e.code();
            ui_post([weak, msg, errcode]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->subscribe_busy_ = false;
                    self->update_action_ui_();
                    if (errcode == "auth") self->login_prompt_(msg); else self->toast_(msg);
                }
            });
        } catch (const std::exception& e) {
            std::string msg = e.what();
            ui_post([weak, msg]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->subscribe_busy_ = false;
                    self->update_action_ui_();
                    self->toast_(msg);
                }
            });
        } catch (...) {
            ui_post([weak]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->subscribe_busy_ = false;
                    self->update_action_ui_();
                    self->toast_("操作失败，请稍后重试。");
                }
            });
        }
    }).detach();
}

void VideoView::toggle_favorite_() {
    if (favorite_busy_ || dislike_busy_) return;
    const std::string csrf = playlist_csrf_();
    if (csrf.empty()) {
        login_prompt_("请先登录后再收藏作品。");
        return;
    }
    // set_favorite takes the desired state; AppServices turns it into the current-state
    // like-status value that the site's toggle endpoint expects (as Desktop does).
    const bool target = !video_.is_fav;
    std::optional<std::string> uid;
    { const std::string u = current_user_id_(); if (!u.empty()) uid = u; }
    favorite_busy_ = true;
    update_action_ui_();
    AppServices* svc = &host().services();
    std::string code = code_;
    auto weak = weak_from_this();
    std::thread([weak, svc, code, csrf, uid, target]() {
        try {
            // Use the same dedicated favorite-form request as the Android and Desktop clients.
            // The rating form (rate_video) can report success without creating a favorite entry.
            svc->set_favorite(code, target, csrf, uid);
            ui_post([weak, target]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->favorite_busy_ = false;
                    self->apply_rate_transition_(true);
                    self->update_action_ui_();
                    self->toast_(target ? "已点赞并收藏。" : "已取消点赞，已从我的收藏移除。");
                }
            });
        } catch (const AppError& e) {
            std::string msg = e.message();
            std::string errcode = e.code();
            ui_post([weak, msg, errcode]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->favorite_busy_ = false;
                    self->update_action_ui_();
                    if (errcode == "auth") self->login_prompt_(msg); else self->toast_(msg);
                }
            });
        } catch (const std::exception& e) {
            std::string msg = e.what();
            ui_post([weak, msg]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->favorite_busy_ = false;
                    self->update_action_ui_();
                    self->toast_(msg);
                }
            });
        } catch (...) {
            ui_post([weak]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->favorite_busy_ = false;
                    self->update_action_ui_();
                    self->toast_("操作失败，请稍后重试。");
                }
            });
        }
    }).detach();
}

void VideoView::toggle_dislike_() {
    if (dislike_busy_ || favorite_busy_) return;
    const std::string csrf = playlist_csrf_();
    if (csrf.empty()) {
        login_prompt_("请先登录后再标记不喜欢。");
        return;
    }
    const bool target = !video_.is_unlike;
    const bool liked = video_.is_fav;
    const bool unliked = video_.is_unlike;
    const int64_t likes = video_.fav_times.value_or(0);
    const int64_t unlikes = video_.unlikes_count.value_or(0);
    std::optional<std::string> uid;
    { const std::string u = current_user_id_(); if (!u.empty()) uid = u; }
    dislike_busy_ = true;
    update_action_ui_();
    AppServices* svc = &host().services();
    std::string code = code_;
    auto weak = weak_from_this();
    std::thread([weak, svc, code, csrf, uid, target, liked, unliked, likes, unlikes]() {
        try {
            svc->rate_video(code, false, liked, unliked, likes, unlikes, csrf, uid);
            ui_post([weak, target]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->dislike_busy_ = false;
                    self->apply_rate_transition_(false);
                    self->update_action_ui_();
                    self->toast_(target ? "已标记为不喜欢。" : "已取消不喜欢。");
                }
            });
        } catch (const AppError& e) {
            std::string msg = e.message();
            std::string errcode = e.code();
            ui_post([weak, msg, errcode]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->dislike_busy_ = false;
                    self->update_action_ui_();
                    if (errcode == "auth") self->login_prompt_(msg); else self->toast_(msg);
                }
            });
        } catch (const std::exception& e) {
            std::string msg = e.what();
            ui_post([weak, msg]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->dislike_busy_ = false;
                    self->update_action_ui_();
                    self->toast_(msg);
                }
            });
        } catch (...) {
            ui_post([weak]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->dislike_busy_ = false;
                    self->update_action_ui_();
                    self->toast_("操作失败，请稍后重试。");
                }
            });
        }
    }).detach();
}

// Applies the same optimistic reaction transition as Android's VideoIntroductionViewModel so the
// button state and stored counts stay consistent with what the server writes on rateVideo.
void VideoView::apply_rate_transition_(bool positive) {
    bool liked = video_.is_fav;
    bool unliked = video_.is_unlike;
    int64_t likes = video_.fav_times.value_or(0);
    int64_t unlikes = video_.unlikes_count.value_or(0);
    if (positive && liked) {
        likes = std::max<int64_t>(likes - 1, 0);
        liked = false;
    } else if (positive) {
        likes += 1;
        if (unliked) {
            unlikes = std::max<int64_t>(unlikes - 1, 0);
            unliked = false;
        }
        liked = true;
    } else if (unliked) {
        unlikes = std::max<int64_t>(unlikes - 1, 0);
        unliked = false;
    } else {
        if (liked) {
            likes = std::max<int64_t>(likes - 1, 0);
            liked = false;
        }
        unlikes += 1;
        unliked = true;
    }
    video_.is_fav = liked;
    video_.is_unlike = unliked;
    video_.fav_times = likes;
    video_.unlikes_count = unlikes;
    video_.like_total = likes + unlikes;
    video_.like_percent = video_.like_total && *video_.like_total > 0
                              ? static_cast<int>(likes * 100 / *video_.like_total)
                              : 0;
}

void VideoView::toggle_watch_later_() {
    if (watch_busy_) return;
    const std::string csrf = playlist_csrf_();
    if (csrf.empty()) {
        login_prompt_("请先登录后再添加稍后观看。");
        return;
    }
    const bool target = !video_.my_list.is_watch_later;
    watch_busy_ = true;
    update_action_ui_();
    AppServices* svc = &host().services();
    std::string code = code_;
    auto weak = weak_from_this();
    std::thread([weak, svc, code, csrf, target]() {
        try {
            svc->set_my_list("save", code, target, csrf);
            ui_post([weak, target]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->watch_busy_ = false;
                    self->video_.my_list.is_watch_later = target;
                    self->update_action_ui_();
                    self->toast_(target ? "已添加到稍后观看。" : "已从稍后观看移除。");
                }
            });
        } catch (const AppError& e) {
            std::string msg = e.message();
            std::string errcode = e.code();
            ui_post([weak, msg, errcode]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->watch_busy_ = false;
                    self->update_action_ui_();
                    if (errcode == "auth") self->login_prompt_(msg); else self->toast_(msg);
                }
            });
        } catch (const std::exception& e) {
            std::string msg = e.what();
            ui_post([weak, msg]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->watch_busy_ = false;
                    self->update_action_ui_();
                    self->toast_(msg);
                }
            });
        } catch (...) {
            ui_post([weak]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->watch_busy_ = false;
                    self->update_action_ui_();
                    self->toast_("操作失败，请稍后重试。");
                }
            });
        }
    }).detach();
}

void VideoView::toggle_playlist_picker_() {
    if (!playlist_picker_) return;
    const bool show = playlist_picker_.Visibility() != Visibility::Visible;
    if (!show) {
        playlist_picker_.Visibility(Visibility::Collapsed);
        update_picker_layout_();
        return;
    }
    if (!comments_logged_in_()) {
        login_prompt_("请先登录后管理播放列表。");
        return;
    }
    playlist_picker_.Visibility(Visibility::Visible);
    update_picker_layout_();
    if (!playlists_loaded_ && !playlists_loading_) load_playlists_();
    else render_playlist_picker_();
}

void VideoView::load_playlists_() {
    const std::string csrf = playlist_csrf_();
    if (csrf.empty()) {
        playlists_loading_ = false;
        playlists_error_ = "请先登录后再管理播放列表。";
        render_playlist_picker_();
        return;
    }
    playlists_loading_ = true;
    playlists_error_.clear();
    render_playlist_picker_();
    AppServices* svc = &host().services();
    auto weak = weak_from_this();
    std::thread([weak, svc, csrf]() {
        try {
            PlaylistsResult res = svc->get_playlists(std::nullopt);
            ui_post([weak, res = std::move(res)]() mutable {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->playlists_loading_ = false;
                    self->playlists_loaded_ = true;
                    self->playlists_ = std::move(res);
                    if (self->playlists_.csrf_token && !self->playlists_.csrf_token->empty()) {
                        self->comment_csrf_ = *self->playlists_.csrf_token;
                    }
                    if (!self->pending_created_title_.empty()) {
                        for (const auto& p : self->playlists_.playlists) {
                            if (p.title == self->pending_created_title_) {
                                bool found = false;
                                for (auto& m : self->video_.my_list.my_list_info) {
                                    if (m.code == p.list_code) { m.is_selected = true; found = true; break; }
                                }
                                if (!found) {
                                    MyListInfo m;
                                    m.code = p.list_code;
                                    m.title = p.title;
                                    m.is_selected = true;
                                    self->video_.my_list.my_list_info.push_back(m);
                                }
                                break;
                            }
                        }
                        self->pending_created_title_.clear();
                    }
                    self->render_playlist_picker_();
                }
            });
        } catch (const AppError& e) {
            std::string msg = e.message();
            ui_post([weak, msg]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->playlists_loading_ = false;
                    self->playlists_error_ = msg;
                    self->render_playlist_picker_();
                }
            });
        } catch (const std::exception& e) {
            std::string msg = e.what();
            ui_post([weak, msg]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->playlists_loading_ = false;
                    self->playlists_error_ = msg;
                    self->render_playlist_picker_();
                }
            });
        } catch (...) {
            ui_post([weak]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->playlists_loading_ = false;
                    self->playlists_error_ = "加载播放列表失败，请稍后重试。";
                    self->render_playlist_picker_();
                }
            });
        }
    }).detach();
}

void VideoView::render_playlist_picker_() {
    if (!playlist_picker_body_) return;
    playlist_picker_body_.Children().Clear();
    auto weak = weak_from_this();

    if (playlists_loading_) {
        StackPanel row;
        row.Orientation(Orientation::Horizontal);
        row.Spacing(8);
        ProgressRing ring = spinner(18.0);
        ring.VerticalAlignment(VerticalAlignment::Center);
        row.Children().Append(ring);
        row.Children().Append(meta_text("正在加载播放列表…", 12.5));
        playlist_picker_body_.Children().Append(row);
        return;
    }
    if (!playlists_error_.empty()) {
        playlist_picker_body_.Children().Append(wrapped(playlists_error_, 12.5, false, true));
        Button retry = ghost_button("重试", 12.5);
        on_click(retry, [weak]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->load_playlists_();
            }
        });
        playlist_picker_body_.Children().Append(retry);
        return;
    }
    if (playlists_.playlists.empty()) {
        playlist_picker_body_.Children().Append(meta_text("还没有播放列表，在下方新建一个。", 12.5));
        return;
    }

    std::unordered_set<std::string> selected;
    for (const auto& m : video_.my_list.my_list_info) {
        if (m.is_selected) selected.insert(m.code);
    }
    for (const auto& p : playlists_.playlists) {
        Grid row;
        row.ColumnSpacing(8);
        row.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
        row.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
        StackPanel names;
        names.Spacing(2);
        TextBlock title = wrapped(p.title.empty() ? p.list_code : p.title, 13.0, true, false);
        title.TextTrimming(TextTrimming::CharacterEllipsis);
        title.MaxLines(1);
        names.Children().Append(title);
        names.Children().Append(meta_text("共 " + std::to_string(p.total) + " 个视频", 11.5));
        row.Children().Append(names);
        const bool already = selected.count(p.list_code) > 0;
        Button add = ghost_button(already ? "已加入" : (playlist_busy_ ? "处理中…" : "加入"), 12.0);
        add.Padding(Thickness{12, 5, 12, 5});
        add.IsEnabled(!already && !playlist_busy_);
        add.VerticalAlignment(VerticalAlignment::Center);
        on_click(add, [weak, list_code = p.list_code, title_text = p.title]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->add_to_playlist_(list_code, title_text);
            }
        });
        Grid::SetColumn(add, 1);
        row.Children().Append(add);
        playlist_picker_body_.Children().Append(row);
    }
}

void VideoView::add_to_playlist_(const std::string& list_code, const std::string& title) {
    if (playlist_busy_) return;
    const std::string csrf = playlist_csrf_();
    if (csrf.empty()) {
        login_prompt_("请先登录后再管理播放列表。");
        return;
    }
    playlist_busy_ = true;
    update_action_ui_();
    render_playlist_picker_();
    AppServices* svc = &host().services();
    std::string code = code_;
    auto weak = weak_from_this();
    std::thread([weak, svc, list_code, title, code, csrf]() {
        try {
            svc->set_my_list(list_code, code, true, csrf);
            ui_post([weak, list_code, title]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->playlist_busy_ = false;
                    bool found = false;
                    for (auto& m : self->video_.my_list.my_list_info) {
                        if (m.code == list_code) { m.is_selected = true; found = true; break; }
                    }
                    if (!found) {
                        MyListInfo m;
                        m.code = list_code;
                        m.title = title;
                        m.is_selected = true;
                        self->video_.my_list.my_list_info.push_back(m);
                    }
                    self->update_action_ui_();
                    self->toast_("已加入「" + title + "」。");
                    self->render_playlist_picker_();
                }
            });
        } catch (const AppError& e) {
            std::string msg = e.message();
            std::string errcode = e.code();
            ui_post([weak, msg, errcode]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->playlist_busy_ = false;
                    self->update_action_ui_();
                    self->render_playlist_picker_();
                    if (errcode == "auth") self->login_prompt_(msg); else self->toast_(msg);
                }
            });
        } catch (const std::exception& e) {
            std::string msg = e.what();
            ui_post([weak, msg]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->playlist_busy_ = false;
                    self->update_action_ui_();
                    self->render_playlist_picker_();
                    self->toast_(msg);
                }
            });
        } catch (...) {
            ui_post([weak]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->playlist_busy_ = false;
                    self->update_action_ui_();
                    self->render_playlist_picker_();
                    self->toast_("操作失败，请稍后重试。");
                }
            });
        }
    }).detach();
}

void VideoView::create_playlist_and_add_() {
    if (playlist_busy_) return;
    const std::string csrf = playlist_csrf_();
    if (csrf.empty()) {
        login_prompt_("请先登录后再创建播放列表。");
        return;
    }
    const std::string title = trim_copy(new_playlist_box_ ? us(new_playlist_box_.Text()) : std::string());
    if (title.empty()) {
        toast_("请输入新播放列表的名称。");
        return;
    }
    playlist_busy_ = true;
    update_action_ui_();
    AppServices* svc = &host().services();
    std::string code = code_;
    auto weak = weak_from_this();
    std::thread([weak, svc, code, title, csrf]() {
        try {
            svc->create_playlist(code, title, "", csrf);
            ui_post([weak, title]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->playlist_busy_ = false;
                    self->pending_created_title_ = title;
                    if (self->new_playlist_box_) self->new_playlist_box_.Text(L"");
                    self->update_action_ui_();
                    self->toast_("已创建并加入「" + title + "」。");
                    self->playlists_loaded_ = false;
                    self->load_playlists_();
                }
            });
        } catch (const AppError& e) {
            std::string msg = e.message();
            std::string errcode = e.code();
            ui_post([weak, msg, errcode]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->playlist_busy_ = false;
                    self->update_action_ui_();
                    self->render_playlist_picker_();
                    if (errcode == "auth") self->login_prompt_(msg); else self->toast_(msg);
                }
            });
        } catch (const std::exception& e) {
            std::string msg = e.what();
            ui_post([weak, msg]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->playlist_busy_ = false;
                    self->update_action_ui_();
                    self->render_playlist_picker_();
                    self->toast_(msg);
                }
            });
        } catch (...) {
            ui_post([weak]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->playlist_busy_ = false;
                    self->update_action_ui_();
                    self->render_playlist_picker_();
                    self->toast_("创建失败，请稍后重试。");
                }
            });
        }
    }).detach();
}

// ---------------------------------------------------------------------------------------------
// Comments
// ---------------------------------------------------------------------------------------------

bool VideoView::comments_logged_in_() const {
    return !current_csrf_().empty() && !current_user_id_().empty();
}

std::string VideoView::current_csrf_() const {
    if (!comment_csrf_.empty()) return comment_csrf_;
    if (video_.csrf_token) return *video_.csrf_token;
    return {};
}

std::string VideoView::current_user_id_() const {
    if (!comment_user_id_.empty()) return comment_user_id_;
    if (video_.current_user_id) return *video_.current_user_id;
    return {};
}

void VideoView::toast_(const std::string& message) {
    try {
        host().show_toast(wstr(message));
    } catch (...) {
    }
}

void VideoView::login_prompt_(const std::string& message) {
    if (!message.empty()) toast_(message);
    try {
        host().open_login();
    } catch (...) {
    }
}

const VideoComment* VideoView::find_comment_(const std::string& key) const {
    for (const auto& c : comments_) {
        if (c.key == key) return &c;
    }
    for (const auto& kv : replies_cache_) {
        for (const auto& r : kv.second) {
            if (r.key == key) return &r;
        }
    }
    return nullptr;
}

std::string VideoView::reply_parent_of_(const VideoComment& c) const {
    if (c.reply_target_id && !c.reply_target_id->empty()) return *c.reply_target_id;
    if (c.id && !c.id->empty()) return *c.id;
    return c.key;
}

bool VideoView::is_expanded_(const std::string& key) const {
    return expanded_.count(key) > 0;
}

void VideoView::update_comment_counter_() {
    if (!comments_count_label_) return;
    int64_t count = comments_total_.value_or(video_.comment_count.value_or(static_cast<int64_t>(comments_.size())));
    comments_count_label_.Text(hs(format_count(count) + " 条评论"));
}

void VideoView::update_compose_state_() {
    update_comment_counter_();
    if (!comment_box_ || !comment_counter_ || !post_button_ || !compose_hint_ || !compose_login_button_) return;
    const std::string draft = us(comment_box_.Text());
    comment_counter_.Text(hs(std::to_string(utf8_codepoint_count(draft)) + " / 1000"));
    const bool logged = comments_logged_in_();
    try {
        comment_box_.IsEnabled(logged && !posting_comment_);
        post_button_.IsEnabled(!posting_comment_ && logged && !trim_copy(draft).empty());
        post_button_.Content(winrt::box_value(hs(posting_comment_ ? "发布中…" : "发表评论")));
        compose_login_button_.Visibility(logged ? Visibility::Collapsed : Visibility::Visible);
        compose_hint_.Text(hs(logged ? "最多 1000 个字符，请文明发言。" : "登录后即可发表评论、回复和点赞。"));
    } catch (...) {
    }
}

UIElement VideoView::build_comments_() {
    auto weak = weak_from_this();
    StackPanel sec;
    sec.Spacing(12.0);

    // The "评论" heading now lives in the tab bar above this panel; only the count stays here.
    comments_count_label_ = meta_text("评论", 12.5);
    comments_count_label_.HorizontalAlignment(HorizontalAlignment::Left);
    sec.Children().Append(comments_count_label_);

    StackPanel compose;
    compose.Spacing(7.0);
    comment_box_ = TextBox{};
    comment_box_.PlaceholderText(hs("说点什么…"));
    comment_box_.AcceptsReturn(true);
    comment_box_.TextWrapping(TextWrapping::Wrap);
    comment_box_.MinHeight(78.0);
    comment_box_.TextChanged([weak](IInspectable const& sender, TextChangedEventArgs const&) {
        if (auto self = weak.lock()) {
            if (!self->alive_.load()) return;
            self->update_compose_state_();
        }
    });
    compose.Children().Append(comment_box_);

    Grid bottom;
    bottom.ColumnSpacing(10);
    bottom.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
    bottom.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
    StackPanel left;
    left.Spacing(3.0);
    comment_counter_ = meta_text("0 / 1000", 11.5);
    left.Children().Append(comment_counter_);
    compose_hint_ = wrapped("登录后即可发表评论、回复和点赞。", 12.0, false, true);
    left.Children().Append(compose_hint_);
    compose_login_button_ = ghost_button("登录后发表评论", 12.5);
    compose_login_button_.HorizontalAlignment(HorizontalAlignment::Left);
    compose_login_button_.Padding(Thickness{0, 2, 0, 2});
    on_click(compose_login_button_, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->login_prompt_("请先登录后参与评论。");
        }
    });
    left.Children().Append(compose_login_button_);
    bottom.Children().Append(left);

    post_button_ = button("发表评论", true, 13.0);
    post_button_.VerticalAlignment(VerticalAlignment::Bottom);
    post_button_.MinWidth(96);
    on_click(post_button_, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->submit_comment_();
        }
    });
    Grid::SetColumn(post_button_, 1);
    bottom.Children().Append(post_button_);
    compose.Children().Append(bottom);
    sec.Children().Append(card(compose, 12.0, 14.0));

    comments_list_ = StackPanel{};
    comments_list_.Spacing(8.0);
    comments_list_.Children().Append(meta_text("正在加载评论…", 13.0));
    sec.Children().Append(comments_list_);

    update_compose_state_();
    return sec;
}

void VideoView::load_comments_(bool reset) {
    if (!comments_list_) return;
    if (!reset) {
        if (comments_loading_ || !comments_has_more_ || !comments_next_offset_ || *comments_next_offset_ == 0) return;
    }
    std::optional<uint32_t> offset;
    if (reset) {
        ++comments_gen_;
        comments_loading_ = true;
        comments_loaded_ = false;
        comments_error_.clear();
        comments_auth_code_.clear();
        comments_more_error_.clear();
        comments_.clear();
        comments_has_more_ = false;
        comments_next_offset_.reset();
        comments_total_.reset();
        reactions_.clear();
        reaction_busy_.clear();
        reaction_token_.clear();
        replies_cache_.clear();
        replies_error_.clear();
        expanded_.clear();
        replies_loading_.clear();
        reply_sending_.clear();
        posting_comment_ = false;
    } else {
        if (!comments_next_offset_) return;
        offset = *comments_next_offset_;
        comments_loading_ = true;
        comments_more_error_.clear();
    }
    render_comments_list_();
    update_compose_state_();

    const uint64_t gen = comments_gen_;
    const bool is_reset = reset;
    AppServices* svc = &host().services();
    std::string video_code = code_;
    auto weak = weak_from_this();
    std::thread([weak, svc, video_code, offset, is_reset, gen]() {
        try {
            CommentPage page = svc->get_comment_page(video_code, offset);
            ui_post([weak, is_reset, gen, page = std::move(page)]() mutable {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load() || self->comments_gen_ != gen) return;
                    self->on_comments_loaded_(is_reset, std::move(page));
                }
            });
        } catch (const AppError& e) {
            std::string msg = e.message();
            std::string errcode = e.code();
            ui_post([weak, is_reset, gen, msg, errcode]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load() || self->comments_gen_ != gen) return;
                    self->on_comments_error_(is_reset, errcode, msg);
                }
            });
        } catch (const std::exception& e) {
            std::string msg = e.what();
            ui_post([weak, is_reset, gen, msg]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load() || self->comments_gen_ != gen) return;
                    self->on_comments_error_(is_reset, "", msg);
                }
            });
        } catch (...) {
            ui_post([weak, is_reset, gen]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load() || self->comments_gen_ != gen) return;
                    self->on_comments_error_(is_reset, "", "评论加载失败，请稍后重试。");
                }
            });
        }
    }).detach();
}

void VideoView::on_comments_loaded_(bool reset, CommentPage page) {
    comments_loading_ = false;
    comments_error_.clear();
    comments_auth_code_.clear();
    comments_more_error_.clear();
    comments_loaded_ = true;

    if (page.csrf_token && !page.csrf_token->empty()) comment_csrf_ = *page.csrf_token;
    if (page.user_id && !page.user_id->empty()) comment_user_id_ = *page.user_id;

    if (reset) {
        comments_.clear();
        comments_next_offset_.reset();
    }
    std::unordered_set<std::string> seen;
    seen.reserve(comments_.size() + page.items.size() + 8);
    for (const auto& c : comments_) seen.insert(c.key);
    for (const auto& item : page.items) {
        if (seen.insert(item.key).second) comments_.push_back(item);
    }

    if (reset && page.total_count) comments_total_ = *page.total_count;
    else if (!reset && page.total_count) comments_total_ = *page.total_count;
    else if (reset) comments_total_ = static_cast<uint32_t>(comments_.size());

    const bool same_offset = !reset && comments_next_offset_ && page.next_offset &&
                             *comments_next_offset_ == *page.next_offset;
    comments_has_more_ = page.has_more && page.next_offset && *page.next_offset > 0 && !same_offset;
    if (page.next_offset && page.has_more) comments_next_offset_ = *page.next_offset;
    else if (!page.has_more) comments_next_offset_.reset();

    render_comments_list_();
    update_compose_state_();
}

void VideoView::on_comments_error_(bool reset, const std::string& code, const std::string& message) {
    comments_loading_ = false;
    const std::string msg = message.empty() ? "评论加载失败，请稍后重试。" : message;
    if (reset) {
        comments_loaded_ = true;
        comments_error_ = msg;
        comments_auth_code_ = code;
        comments_has_more_ = false;
        comments_next_offset_.reset();
    } else {
        comments_more_error_ = msg;
    }
    render_comments_list_();
    update_compose_state_();
}

void VideoView::render_comments_list_() {
    if (!comments_list_) return;
    comments_list_.Children().Clear();
    auto weak = weak_from_this();
    auto const pal = palette();

    auto error_panel = [&](const std::string& msg, bool auth) {
        StackPanel box;
        box.Spacing(8);
        box.HorizontalAlignment(HorizontalAlignment::Center);
        box.Margin(Thickness{0, 10, 0, 10});
        TextBlock t = wrapped(msg, 13.0, false, true);
        t.TextAlignment(TextAlignment::Center);
        t.HorizontalAlignment(HorizontalAlignment::Center);
        box.Children().Append(t);
        StackPanel btns;
        btns.Orientation(Orientation::Horizontal);
        btns.Spacing(8);
        btns.HorizontalAlignment(HorizontalAlignment::Center);
        Button retry = ghost_button("重试", 12.5);
        on_click(retry, [weak]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->load_comments_(true);
            }
        });
        btns.Children().Append(retry);
        if (auth || !comments_logged_in_()) {
            Button login = button("登录", true, 12.5);
            on_click(login, [weak]() {
                if (auto self = weak.lock()) {
                    if (self->alive_.load()) self->login_prompt_("");
                }
            });
            btns.Children().Append(login);
        }
        box.Children().Append(btns);
        return box;
    };

    if (comments_loading_ && comments_.empty()) {
        StackPanel row;
        row.Orientation(Orientation::Horizontal);
        row.Spacing(8);
        row.HorizontalAlignment(HorizontalAlignment::Center);
        row.Margin(Thickness{0, 12, 0, 12});
        ProgressRing ring = spinner(22.0);
        ring.VerticalAlignment(VerticalAlignment::Center);
        row.Children().Append(ring);
        row.Children().Append(meta_text("正在加载评论…", 13.0));
        comments_list_.Children().Append(row);
        return;
    }

    if (!comments_error_.empty()) {
        comments_list_.Children().Append(error_panel(comments_error_, comments_auth_code_ == "auth"));
        return;
    }

    if (comments_.empty()) {
        StackPanel empty;
        empty.HorizontalAlignment(HorizontalAlignment::Center);
        empty.Margin(Thickness{0, 12, 0, 12});
        empty.Spacing(4);
        TextBlock t = text("还没有评论，来写第一条吧。", 13.0, false, true);
        t.HorizontalAlignment(HorizontalAlignment::Center);
        empty.Children().Append(t);
        comments_list_.Children().Append(empty);
        return;
    }

    for (const auto& c : comments_) {
        comments_list_.Children().Append(make_comment_card_(c));
    }

    if (comments_loading_) {
        StackPanel row;
        row.Orientation(Orientation::Horizontal);
        row.Spacing(8);
        row.HorizontalAlignment(HorizontalAlignment::Center);
        row.Margin(Thickness{0, 8, 0, 8});
        ProgressRing ring = spinner(18.0);
        ring.VerticalAlignment(VerticalAlignment::Center);
        row.Children().Append(ring);
        row.Children().Append(meta_text("正在加载更多评论…", 12.5));
        comments_list_.Children().Append(row);
    } else if (!comments_more_error_.empty()) {
        StackPanel box;
        box.Spacing(6);
        box.HorizontalAlignment(HorizontalAlignment::Center);
        box.Margin(Thickness{0, 8, 0, 8});
        TextBlock t = wrapped(comments_more_error_, 12.5, false, true);
        t.HorizontalAlignment(HorizontalAlignment::Center);
        t.TextAlignment(TextAlignment::Center);
        box.Children().Append(t);
        Button retry = ghost_button("重试加载更多", 12.5);
        on_click(retry, [weak]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->load_comments_(false);
            }
        });
        box.Children().Append(retry);
        comments_list_.Children().Append(box);
    } else if (comments_has_more_ && comments_next_offset_ && *comments_next_offset_ > 0) {
        Button more = button("加载更多评论", false, 13.0);
        more.HorizontalAlignment(HorizontalAlignment::Center);
        more.Margin(Thickness{0, 6, 0, 6});
        on_click(more, [weak]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->load_comments_(false);
            }
        });
        comments_list_.Children().Append(more);
    }
    (void)pal;
}

UIElement VideoView::make_comment_card_(const VideoComment& comment) {
    return make_comment_card_impl_(comment, false);
}

UIElement VideoView::make_reply_row_(const VideoComment& reply) {
    return make_comment_card_impl_(reply, true);
}

UIElement VideoView::make_comment_card_impl_(const VideoComment& comment, bool nested) {
    auto weak = weak_from_this();
    auto const pal = palette();
    const std::string key = comment.key;
    StackPanel stack;
    stack.Spacing(8.0);

    Grid top;
    top.ColumnSpacing(10.0);
    top.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
    top.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));

    UIElement av = avatar_for(comment.avatar_url, comment.username, nested ? 28.0 : 36.0);
    Grid::SetColumn(av.as<FrameworkElement>(), 0);
    top.Children().Append(av);

    StackPanel body;
    body.Spacing(5.0);
    Grid::SetColumn(body, 1);
    top.Children().Append(body);

    StackPanel who;
    who.Orientation(Orientation::Horizontal);
    who.Spacing(8.0);
    TextBlock author = text(comment.username.empty() ? "匿名用户" : comment.username, nested ? 12.5 : 13.5, true, false);
    who.Children().Append(author);
    if (!comment.date.empty()) {
        TextBlock date = meta_text(comment.date, 11.5);
        date.VerticalAlignment(VerticalAlignment::Center);
        who.Children().Append(date);
    }
    body.Children().Append(who);

    TextBlock content = wrapped(comment.content, nested ? 13.0 : 14.0, false, false);
    content.IsTextSelectionEnabled(true);
    content.LineHeight(nested ? 20.0 : 21.0);
    body.Children().Append(content);

    CommentReaction reaction;
    bool has_reaction = false;
    auto rit = reactions_.find(key);
    if (rit != reactions_.end()) {
        reaction = rit->second;
        has_reaction = true;
    } else if (comment.action) {
        reaction = *comment.action;
        has_reaction = true;
    }

    StackPanel actions;
    actions.Orientation(Orientation::Horizontal);
    actions.Spacing(4.0);
    actions.Margin(Thickness{0, 1, 0, 0});

    if (has_reaction) {
        const bool busy = reaction_busy_.count(key) > 0;
        const bool positive_polarity = reaction.is_positive;
        std::string like_label = "赞";
        if (positive_polarity) {
            like_label = reaction.liked ? "已赞" : "赞";
            if (reaction.likes_count > 0) like_label += " · " + format_count(reaction.likes_count);
        }
        std::string dislike_label = (!positive_polarity && reaction.disliked) ? "已踩" : "踩";
        Button like = small_ghost(like_label, positive_polarity && reaction.liked);
        like.IsEnabled(!busy);
        like.Padding(Thickness{8, 4, 8, 4});
        on_click(like, [weak, key]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->toggle_reaction_(key, true);
            }
        });
        actions.Children().Append(like);
        Button dislike = small_ghost(dislike_label, !positive_polarity && reaction.disliked);
        dislike.IsEnabled(!busy);
        dislike.Padding(Thickness{8, 4, 8, 4});
        on_click(dislike, [weak, key]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->toggle_reaction_(key, false);
            }
        });
        actions.Children().Append(dislike);
    }

    if (!nested) {
        const bool expanded = is_expanded_(key);
        const bool loading = replies_loading_.count(key) > 0;
        std::string reply_label;
        if (loading) reply_label = "正在加载回复…";
        else if (expanded) reply_label = "收起回复";
        else if (comment.reply_count > 0) reply_label = "查看 " + std::to_string(comment.reply_count) + " 条回复";
        else {
            auto cit = replies_cache_.find(key);
            if (cit != replies_cache_.end() && !cit->second.empty()) reply_label = "查看 " + std::to_string(cit->second.size()) + " 条回复";
            else reply_label = "回复";
        }
        Button reply_btn = small_ghost(reply_label, false);
        reply_btn.IsEnabled(!loading);
        reply_btn.Padding(Thickness{8, 4, 8, 4});
        on_click(reply_btn, [weak, key]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->toggle_replies_(key);
            }
        });
        actions.Children().Append(reply_btn);
    }
    if (actions.Children().Size() > 0) body.Children().Append(actions);

    stack.Children().Append(top);

    if (!nested && is_expanded_(key)) {
        StackPanel replies;
        replies.Spacing(6.0);
        replies.Margin(Thickness{46, 2, 0, 0});

        if (replies_loading_.count(key) > 0) {
            StackPanel row;
            row.Orientation(Orientation::Horizontal);
            row.Spacing(8);
            ProgressRing ring = spinner(16.0);
            ring.VerticalAlignment(VerticalAlignment::Center);
            row.Children().Append(ring);
            row.Children().Append(meta_text("正在加载回复…", 12.0));
            replies.Children().Append(row);
        } else {
            auto eit = replies_error_.find(key);
            if (eit != replies_error_.end() && !eit->second.empty()) {
                TextBlock err = wrapped(eit->second, 12.5, false, true);
                replies.Children().Append(err);
                Button retry = small_ghost("重试加载回复", false);
                on_click(retry, [weak, key]() {
                    if (auto self = weak.lock()) {
                        if (self->alive_.load()) self->load_replies_(key);
                    }
                });
                replies.Children().Append(retry);
            }
            auto cit = replies_cache_.find(key);
            if (cit != replies_cache_.end()) {
                for (const auto& r : cit->second) replies.Children().Append(make_reply_row_(r));
            }
        }

        StackPanel composer;
        composer.Spacing(4.0);
        TextBox box = TextBox{};
        box.PlaceholderText(hs("写下你的回复…"));
        box.TextWrapping(TextWrapping::Wrap);
        auto dit = reply_drafts_.find(key);
        if (dit != reply_drafts_.end()) box.Text(hs(dit->second));
        box.TextChanged([weak, key](IInspectable const& sender, TextChangedEventArgs const&) {
            if (auto self = weak.lock()) {
                if (!self->alive_.load()) return;
                auto tb = sender.as<TextBox>();
                if (tb) self->reply_drafts_[key] = us(tb.Text());
            }
        });
        Grid crow;
        crow.ColumnSpacing(8.0);
        crow.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
        crow.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
        crow.Children().Append(box);
        Button send = button(reply_sending_.count(key) > 0 ? "发送中…" : "发送回复", false, 12.5);
        send.IsEnabled(reply_sending_.count(key) == 0);
        send.VerticalAlignment(VerticalAlignment::Bottom);
        on_click(send, [weak, key]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->submit_reply_(key);
            }
        });
        Grid::SetColumn(send, 1);
        crow.Children().Append(send);
        composer.Children().Append(crow);
        replies.Children().Append(composer);
        stack.Children().Append(replies);
    }

    Border box = card(stack, nested ? 10.0 : 12.0, nested ? 12.0 : 14.0);
    if (nested) {
        box.Background(brush(pal.surface_alt));
        box.BorderBrush(brush(pal.border));
    }
    return box;
}

void VideoView::load_replies_(const std::string& key) {
    if (replies_loading_.count(key) > 0) return;
    const VideoComment* c = find_comment_(key);
    if (!c) return;
    const std::string parent = reply_parent_of_(*c);
    if (parent.empty()) {
        replies_error_[key] = "无法确定要查看的回复目标。";
        expanded_.insert(key);
        render_comments_list_();
        return;
    }
    replies_loading_.insert(key);
    expanded_.insert(key);
    replies_error_.erase(key);
    render_comments_list_();

    const uint64_t gen = comments_gen_;
    AppServices* svc = &host().services();
    auto weak = weak_from_this();
    std::thread([weak, svc, key, parent, gen]() {
        try {
            std::vector<VideoComment> replies = svc->get_comment_replies(parent);
            ui_post([weak, key, gen, replies = std::move(replies)]() mutable {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load() || self->comments_gen_ != gen) return;
                    self->replies_loading_.erase(key);
                    self->replies_error_.erase(key);
                    self->replies_cache_[key] = std::move(replies);
                    self->render_comments_list_();
                }
            });
        } catch (const AppError& e) {
            std::string msg = e.message();
            ui_post([weak, key, gen, msg]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load() || self->comments_gen_ != gen) return;
                    self->replies_loading_.erase(key);
                    self->replies_error_[key] = msg;
                    self->render_comments_list_();
                }
            });
        } catch (const std::exception& e) {
            std::string msg = e.what();
            ui_post([weak, key, gen, msg]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load() || self->comments_gen_ != gen) return;
                    self->replies_loading_.erase(key);
                    self->replies_error_[key] = msg;
                    self->render_comments_list_();
                }
            });
        } catch (...) {
            ui_post([weak, key, gen]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load() || self->comments_gen_ != gen) return;
                    self->replies_loading_.erase(key);
                    self->replies_error_[key] = "加载回复失败，请稍后重试。";
                    self->render_comments_list_();
                }
            });
        }
    }).detach();
}

void VideoView::toggle_replies_(const std::string& key) {
    if (replies_loading_.count(key) > 0) return;
    if (expanded_.count(key) > 0) {
        expanded_.erase(key);
        render_comments_list_();
        return;
    }
    const VideoComment* c = find_comment_(key);
    if (!c) return;
    if (replies_cache_.count(key) > 0) {
        expanded_.insert(key);
        replies_error_.erase(key);
        render_comments_list_();
        return;
    }
    if (c->replies && !c->replies->empty()) {
        replies_cache_[key] = *c->replies;
        expanded_.insert(key);
        replies_error_.erase(key);
        render_comments_list_();
        return;
    }
    if (c->reply_count == 0 && !c->has_more_replies) {
        replies_cache_[key] = {};
        expanded_.insert(key);
        replies_error_.erase(key);
        render_comments_list_();
        return;
    }
    load_replies_(key);
}

void VideoView::toggle_reaction_(const std::string& key, bool positive) {
    if (reaction_busy_.count(key) > 0) return;
    const VideoComment* c = find_comment_(key);
    if (!c) return;
    CommentReaction base;
    bool has_base = false;
    auto rit = reactions_.find(key);
    if (rit != reactions_.end()) {
        base = rit->second;
        has_base = true;
    } else if (c->action) {
        base = *c->action;
        has_base = true;
    }
    if (!has_base) return;
    if (base.foreign_id.empty()) {
        toast_("无法操作这条评论，请刷新后重试。");
        return;
    }
    const std::string csrf = current_csrf_();
    if (csrf.empty()) {
        login_prompt_("请先登录后再为评论点赞。");
        return;
    }
    if (base.is_positive != positive) {
        toast_("请刷新评论后再试。");
        return;
    }
    const CommentReaction optimistic = optimistic_reaction(base, positive);
    if (optimistic == base) {
        toast_("请刷新评论后再试。");
        return;
    }
    reactions_[key] = optimistic;
    reaction_busy_.insert(key);
    const uint64_t token = ++reaction_seq_;
    reaction_token_[key] = token;
    const uint64_t gen = comments_gen_;
    render_comments_list_();

    AppServices* svc = &host().services();
    auto weak = weak_from_this();
    std::thread([weak, svc, key, csrf, base, positive, token, gen]() {
        try {
            CommentReaction result = svc->like_comment(csrf, base, positive);
            ui_post([weak, key, result, token, gen]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load() || self->comments_gen_ != gen) return;
                    auto t = self->reaction_token_.find(key);
                    if (t == self->reaction_token_.end() || t->second != token) return;
                    self->reaction_token_.erase(key);
                    self->reaction_busy_.erase(key);
                    self->reactions_[key] = result;
                    self->render_comments_list_();
                }
            });
        } catch (const AppError& e) {
            std::string msg = e.message();
            std::string errcode = e.code();
            ui_post([weak, key, base, token, gen, msg, errcode]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load() || self->comments_gen_ != gen) return;
                    auto t = self->reaction_token_.find(key);
                    if (t == self->reaction_token_.end() || t->second != token) return;
                    self->reaction_token_.erase(key);
                    self->reaction_busy_.erase(key);
                    self->reactions_[key] = base;
                    self->render_comments_list_();
                    if (errcode == "auth") self->login_prompt_(msg); else self->toast_(msg);
                }
            });
        } catch (const std::exception& e) {
            std::string msg = e.what();
            ui_post([weak, key, base, token, gen, msg]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load() || self->comments_gen_ != gen) return;
                    auto t = self->reaction_token_.find(key);
                    if (t == self->reaction_token_.end() || t->second != token) return;
                    self->reaction_token_.erase(key);
                    self->reaction_busy_.erase(key);
                    self->reactions_[key] = base;
                    self->render_comments_list_();
                    self->toast_(msg);
                }
            });
        } catch (...) {
            ui_post([weak, key, base, token, gen]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load() || self->comments_gen_ != gen) return;
                    auto t = self->reaction_token_.find(key);
                    if (t == self->reaction_token_.end() || t->second != token) return;
                    self->reaction_token_.erase(key);
                    self->reaction_busy_.erase(key);
                    self->reactions_[key] = base;
                    self->render_comments_list_();
                    self->toast_("评论操作失败，请稍后重试。");
                }
            });
        }
    }).detach();
}

void VideoView::submit_comment_() {
    if (posting_comment_) return;
    const std::string csrf = current_csrf_();
    const std::string uid = current_user_id_();
    if (csrf.empty() || uid.empty()) {
        login_prompt_("请先登录后再发表评论。");
        return;
    }
    const std::string text_value = trim_copy(us(comment_box_.Text()));
    if (text_value.empty()) {
        toast_("评论内容不能为空。");
        return;
    }
    if (utf8_codepoint_count(text_value) > 1000) {
        toast_("评论最多支持 1000 个字符。");
        return;
    }
    posting_comment_ = true;
    update_compose_state_();
    AppServices* svc = &host().services();
    std::string code = code_;
    auto weak = weak_from_this();
    std::thread([weak, svc, code, csrf, uid, text_value]() {
        try {
            CommentPosted posted = svc->post_comment(code, csrf, uid, text_value);
            ui_post([weak, posted = std::move(posted)]() mutable {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->on_comment_posted_(std::move(posted));
                }
            });
        } catch (const AppError& e) {
            std::string msg = e.message();
            std::string errcode = e.code();
            ui_post([weak, msg, errcode]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->posting_comment_ = false;
                    self->update_compose_state_();
                    if (errcode == "auth") self->login_prompt_(msg); else self->toast_(msg);
                }
            });
        } catch (const std::exception& e) {
            std::string msg = e.what();
            ui_post([weak, msg]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->posting_comment_ = false;
                    self->update_compose_state_();
                    self->toast_(msg);
                }
            });
        } catch (...) {
            ui_post([weak]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->posting_comment_ = false;
                    self->update_compose_state_();
                    self->toast_("发表评论失败，请稍后重试。");
                }
            });
        }
    }).detach();
}

void VideoView::on_comment_posted_(CommentPosted posted) {
    posting_comment_ = false;
    if (posted.csrf_token && !posted.csrf_token->empty()) comment_csrf_ = *posted.csrf_token;
    if (posted.user_id && !posted.user_id->empty()) comment_user_id_ = *posted.user_id;
    if (posted.comment_count) comments_total_ = *posted.comment_count;
    else if (comments_total_) comments_total_ = *comments_total_ + 1;
    if (comment_box_) comment_box_.Text(L"");
    update_compose_state_();
    std::string msg = "评论已发布。";
    if (posted.message && !posted.message->empty()) msg = *posted.message;
    else if (!posted.comment) msg = "评论已提交，正在刷新评论。";
    toast_(msg);
    load_comments_(true);
}

void VideoView::submit_reply_(const std::string& key) {
    if (reply_sending_.count(key) > 0) return;
    const std::string csrf = current_csrf_();
    if (csrf.empty()) {
        login_prompt_("请先登录后再回复评论。");
        return;
    }
    auto dit = reply_drafts_.find(key);
    const std::string draft = trim_copy(dit == reply_drafts_.end() ? std::string() : dit->second);
    if (draft.empty()) {
        toast_("回复内容不能为空。");
        return;
    }
    if (utf8_codepoint_count(draft) > 1000) {
        toast_("回复最多支持 1000 个字符。");
        return;
    }
    const VideoComment* c = find_comment_(key);
    if (!c) return;
    const std::string parent = reply_parent_of_(*c);
    if (parent.empty()) {
        toast_("无法确定回复目标，请刷新后重试。");
        return;
    }
    reply_sending_.insert(key);
    render_comments_list_();
    AppServices* svc = &host().services();
    auto weak = weak_from_this();
    std::thread([weak, svc, key, parent, csrf, draft]() {
        try {
            CommentPosted posted = svc->reply_comment(parent, csrf, draft);
            ui_post([weak, key, posted = std::move(posted)]() mutable {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->reply_sending_.erase(key);
                    self->reply_drafts_.erase(key);
                    if (posted.csrf_token && !posted.csrf_token->empty()) self->comment_csrf_ = *posted.csrf_token;
                    if (posted.user_id && !posted.user_id->empty()) self->comment_user_id_ = *posted.user_id;
                    VideoComment* target = nullptr;
                    for (auto& c2 : self->comments_) if (c2.key == key) { target = &c2; break; }
                    if (target) {
                        if (target->reply_count < 0xFFFFFFFFu) ++target->reply_count;
                        target->has_more_replies = false;
                    }
                    bool added = false;
                    if (posted.comment) {
                        auto& cache = self->replies_cache_[key];
                        bool dup = false;
                        for (const auto& r : cache) if (r.key == posted.comment->key) { dup = true; break; }
                        if (!dup) cache.push_back(*posted.comment);
                        added = true;
                    }
                    self->expanded_.insert(key);
                    self->replies_error_.erase(key);
                    std::string msg = "回复已发布。";
                    if (posted.message && !posted.message->empty()) msg = *posted.message;
                    self->toast_(msg);
                    if (added) {
                        self->render_comments_list_();
                    } else {
                        self->replies_cache_.erase(key);
                        self->render_comments_list_();
                        self->load_replies_(key);
                    }
                }
            });
        } catch (const AppError& e) {
            std::string msg = e.message();
            std::string errcode = e.code();
            ui_post([weak, key, msg, errcode]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->reply_sending_.erase(key);
                    self->render_comments_list_();
                    if (errcode == "auth") self->login_prompt_(msg); else self->toast_(msg);
                }
            });
        } catch (const std::exception& e) {
            std::string msg = e.what();
            ui_post([weak, key, msg]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->reply_sending_.erase(key);
                    self->render_comments_list_();
                    self->toast_(msg);
                }
            });
        } catch (...) {
            ui_post([weak, key]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->reply_sending_.erase(key);
                    self->render_comments_list_();
                    self->toast_("回复失败，请稍后重试。");
                }
            });
        }
    }).detach();
}

}  // namespace

std::shared_ptr<View> make_video_view(const std::string& video_code) {
    auto view = std::make_shared<VideoView>(video_code);
    view->Initialize();
    return view;
}

}  // namespace hanime::ui
