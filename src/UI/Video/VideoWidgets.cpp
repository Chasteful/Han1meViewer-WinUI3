#include "pch.h"
#include "VideoWidgets.h"
#include "VideoSupport.h"

#include <winrt/Microsoft.UI.Xaml.Documents.h>

#include <algorithm>
#include <chrono>
#include <string>

using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using namespace winrt::Microsoft::UI::Xaml::Documents;
using namespace winrt::Microsoft::UI::Xaml::Media;
using winrt::Windows::Foundation::IInspectable;
using winrt::box_value;

namespace hanime::ui::video {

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

TextBlock wrapped(std::string value, double font_size, bool bold, bool muted) {
    TextBlock tb = text(std::move(value), font_size, bold, muted);
    tb.TextWrapping(TextWrapping::Wrap);
    return tb;
}

TextBlock meta_text(std::string value, double size) {
    return text(std::move(value), size, false, true);
}

Button small_ghost(std::string label, bool active) {
    Button b = ghost_button(std::move(label), 12.5);
    b.Padding(Thickness{8, 4, 8, 4});
    b.VerticalAlignment(VerticalAlignment::Center);
    if (active) {
        b.Foreground(brush(palette().accent));
        b.FontWeight(winrt::Windows::UI::Text::FontWeights::SemiBold());
    }
    return b;
}

// Header actions mirror the rounded pill buttons on the web page. Every action carries an icon
// and a caption so it stays recognisable even when its label changes with the account state.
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
    // The Material glyphs live on a 24x24 canvas and the outlined thumb-up reaches x=24.
    // PathIcon passes the geometry to a Path with Stretch=None, so without an explicit box the
    // Path is laid out at the glyph bounds' size and the rightmost unit is clipped. Give it a
    // 25x25 slot so the full canvas (plus a hair of slack) is inside the render bounds.
    ic.Width(25);
    ic.Height(25);
    ic.HorizontalAlignment(HorizontalAlignment::Center);
    ic.VerticalAlignment(VerticalAlignment::Center);
    return ic;
}

// PathIcon hands its geometry straight to a Path whose Stretch stays None, so the Material
// glyphs (drawn on a 24x24 canvas) would be cropped by a 16x16 PathIcon box. Keep the icon at
// its natural 25x25 size and let a 16x16 Viewbox fit the whole glyph.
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
    const PaletteColor icon_fg = selected ? accent : pal.text_muted;
    const PaletteColor label_fg = selected ? accent : pal.text;
    const PaletteColor count_fg = selected ? accent : pal.text_muted;
    if (icon_element) icon_element.Foreground(brush(icon_fg));
    if (label) {
        label.Foreground(brush(label_fg));
        label.FontWeight(winrt::Windows::UI::Text::FontWeights::Bold());
        // The percentage run is white Bold; the (count) run stays muted Regular like the web
        // version's #video-like-btn span. Both follow the accent while selected.
        auto inlines = label.Inlines();
        for (uint32_t i = 0; i < inlines.Size(); ++i) {
            const auto run = inlines.GetAt(i).try_as<Run>();
            if (!run) continue;
            run.Foreground(brush(i == 0 ? label_fg : count_fg));
            run.FontWeight(i == 0 ? winrt::Windows::UI::Text::FontWeights::Bold()
                                  : winrt::Windows::UI::Text::FontWeights::Normal());
        }
    }
    button.Background(brush(bg));
    button.Foreground(brush(icon_fg));
    // Same pill outline as make_video_action_button, trimmed where the two halves and the
    // divider meet so it reads as one shared border.
    button.BorderBrush(brush(pal.border));
    button.BorderThickness(like_side ? Thickness{1, 1, 0, 1} : Thickness{0, 1, 1, 1});
    auto res = button.Resources();
    res.Insert(box_value(L"ButtonBackgroundPointerOver"), brush(hover));
    res.Insert(box_value(L"ButtonBackgroundPressed"), brush(pressed));
    res.Insert(box_value(L"ButtonBackgroundDisabled"), brush(bg));
    res.Insert(box_value(L"ButtonForegroundPointerOver"), brush(icon_fg));
    res.Insert(box_value(L"ButtonForegroundPressed"), brush(icon_fg));
    res.Insert(box_value(L"ButtonForegroundDisabled"), brush(pal.text_muted));
    res.Insert(box_value(L"ButtonBorderBrushPointerOver"), brush(pal.border));
    res.Insert(box_value(L"ButtonBorderBrushPressed"), brush(pal.border));
    res.Insert(box_value(L"ButtonBorderBrushDisabled"), brush(pal.border));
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
        out_label.CharacterSpacing(42);
        out_label.VerticalAlignment(VerticalAlignment::Center);
        set_rating_caption(out_label, std::string{}, std::string{});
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

Border make_rating_divider() {
    // hanime1.me: .like-buttons-divider { color: hsla(0, 0%, 100%, .2); transform: scale(.5, 2); }
    // The site draws a "|" glyph and stretches it into a hairline about as tall as the pill's
    // content. A 1x20 Border reproduces that at this pill's 32px height; use the palette's text
    // so it is 20% white on the dark theme and still visible on the light one.
    Border divider;
    divider.Width(1);
    divider.Height(20);
    divider.Background(brush(palette().text));
    divider.Opacity(0.2);
    divider.VerticalAlignment(VerticalAlignment::Center);
    return divider;
}

void set_rating_caption(const TextBlock& label, const std::string& percent, const std::string& count) {
    if (!label) return;
    auto inlines = label.Inlines();
    inlines.Clear();
    Run percent_run;
    percent_run.Text(hs(percent));
    Run count_run;
    count_run.Text(hs(count.empty() ? std::string{} : " " + count));
    inlines.Append(percent_run);
    inlines.Append(count_run);
}

// Transparent text link: accent on hover, underlined while hovered unless `underline` is false.
Button text_link_button(std::string label, double font_size, bool bold, bool muted, bool underline) {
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
    if (underline) {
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
    }
    return b;
}

// Flat text tab: the active label is real Bold, and XAML cannot interpolate FontWeight, so a
// Regular and a Bold TextBlock are stacked in one grid and cross-faded over 300 ms. Both
// layers pin the same family: Noto Sans SC has a real CJK weight axis with matching vertical
// metrics, so switching weight does not change glyph height or mix Latin/CJK faces. Microsoft
// YaHei UI is only the fallback for systems that do not ship Noto Sans SC; its Bold face is a
// true face too, unlike the old SemiBold request that fell back from Latin to CJK Bold.
Button tab_text_button(std::string label, bool active) {
    auto const pal = palette();
    const FontFamily family{ L"Noto Sans SC, Microsoft YaHei UI" };

    TextBlock regular = text(label, 15.0, false, false);
    regular.FontFamily(family);
    regular.FontWeight(winrt::Windows::UI::Text::FontWeights::Normal());
    SolidColorBrush regular_brush = brush(pal.text_muted);
    regular.Foreground(regular_brush);
    regular.HorizontalAlignment(HorizontalAlignment::Center);

    TextBlock bold = text(label, 15.0, false, false);
    bold.FontFamily(family);
    bold.FontWeight(winrt::Windows::UI::Text::FontWeights::Bold());
    bold.Foreground(brush(pal.text));
    bold.HorizontalAlignment(HorizontalAlignment::Center);

    winrt::Microsoft::UI::Xaml::ScalarTransition fade;
    fade.Duration(std::chrono::milliseconds(300));
    regular.OpacityTransition(fade);
    bold.OpacityTransition(fade);
    regular.Opacity(active ? 0.0 : 1.0);
    bold.Opacity(active ? 1.0 : 0.0);

    Grid layers;
    layers.HorizontalAlignment(HorizontalAlignment::Center);
    layers.VerticalAlignment(VerticalAlignment::Center);
    layers.Children().Append(regular);
    layers.Children().Append(bold);

    Button b = ghost_button(std::move(label), 15.0);
    b.Content(layers);
    b.Padding(Thickness{4, 6, 4, 6});
    b.MinWidth(0);
    b.Background(brush(0x000000, 0.0));
    b.BorderThickness(Thickness{0, 0, 0, 0});
    b.Foreground(brush(active ? pal.text : pal.text_muted));
    b.FontWeight(winrt::Windows::UI::Text::FontWeights::Normal());
    auto res = b.Resources();
    res.Insert(box_value(L"ButtonForegroundPointerOver"), brush(pal.text));
    res.Insert(box_value(L"ButtonForegroundPressed"), brush(pal.text));
    res.Insert(box_value(L"ButtonBackgroundPointerOver"), brush(0x000000, 0.0));
    res.Insert(box_value(L"ButtonBackgroundPressed"), brush(0x000000, 0.0));

    // The TextBlocks carry their own brushes, so reproduce the template's hover recolouring
    // for the inactive (Regular) layer. The active layer is already pal.text.
    b.PointerEntered([regular_brush](IInspectable const&,
                                     winrt::Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const&) {
        try {
            regular_brush.Color(palette().text.value);
        } catch (...) {
        }
    });
    b.PointerExited([regular_brush](IInspectable const&,
                                    winrt::Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const&) {
        try {
            regular_brush.Color(palette().text_muted.value);
        } catch (...) {
        }
    });
    return b;
}

void set_tab_active(const Button& tab, bool active) {
    if (!tab) return;
    const auto layers = tab.Content().try_as<Grid>();
    if (!layers) return;
    const auto children = layers.Children();
    if (children.Size() < 2) return;
    const auto regular = children.GetAt(0).try_as<TextBlock>();
    const auto bold = children.GetAt(1).try_as<TextBlock>();
    if (!regular || !bold) return;
    regular.Opacity(active ? 0.0 : 1.0);
    bold.Opacity(active ? 1.0 : 0.0);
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
                           double glyph_size) {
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

Button overlay_text_button(std::wstring label, std::wstring tooltip, double font_size) {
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

}  // namespace hanime::ui::video
