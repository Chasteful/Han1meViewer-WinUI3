#include "pch.h"
#include "VideoCard.h"
#include "Ui.h"
#include "AppContext.h"

#include <winrt/Microsoft.UI.Xaml.Hosting.h>

#include <algorithm>
#include <cmath>
#include <limits>

using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using namespace winrt::Microsoft::UI::Xaml::Media;
using winrt::box_value;

namespace hanime::ui {
namespace {

std::wstring glyph(uint32_t code) { return std::wstring(1, static_cast<wchar_t>(code)); }

GridLength star_length() { return GridLength{1.0, GridUnitType::Star}; }
GridLength auto_length() { return GridLength{0.0, GridUnitType::Auto}; }

// Approximates the site's text-shadow: #000 1px 0px 10px on the duration text. XAML's TextBlock
// has no shadow property, so a SpriteVisual carrying a Composition DropShadow is placed on a
// dedicated host layer *behind* the TextBlock; the shadow uses the text's alpha mask as its
// shape. The host must be an empty sibling below the text in z-order, not an ancestor of it,
// because ElementCompositionPreview child visuals draw above their host's XAML content.
void apply_text_shadow(const Grid& host_element, const TextBlock& mask_source) {
    auto attach = [host_element, mask_source]() {
        try {
            using winrt::Microsoft::UI::Composition::DropShadow;
            using winrt::Microsoft::UI::Composition::SpriteVisual;
            using winrt::Microsoft::UI::Xaml::Hosting::ElementCompositionPreview;
            const auto host_visual = ElementCompositionPreview::GetElementVisual(host_element);
            const auto compositor = host_visual.Compositor();
            DropShadow shadow = compositor.CreateDropShadow();
            shadow.BlurRadius(10.0f);
            shadow.Offset(winrt::Windows::Foundation::Numerics::float3{1.0f, 0.0f, 0.0f});
            shadow.Color(winrt::Windows::UI::Color{0xFF, 0x00, 0x00, 0x00});
            shadow.Opacity(1.0f);
            shadow.Mask(mask_source.GetAlphaMask());

            SpriteVisual sprite = compositor.CreateSpriteVisual();
            sprite.Shadow(shadow);
            // Keep the shadow surface the same size as the XAML host.
            auto size_expression = compositor.CreateExpressionAnimation(L"hostVisual.Size");
            size_expression.SetReferenceParameter(L"hostVisual", host_visual);
            sprite.StartAnimation(L"Size", size_expression);
            ElementCompositionPreview::SetElementChildVisual(host_element, sprite);
        } catch (...) {
            // Text still renders normally if the composition shadow cannot be created.
        }
    };
    // The alpha mask is only valid once the TextBlock has been laid out.
    if (mask_source.IsLoaded()) {
        attach();
    } else {
        mask_source.Loaded([attach](winrt::Windows::Foundation::IInspectable const&,
                                    RoutedEventArgs const&) { attach(); });
    }
}

LinearGradientBrush series_title_gradient() {
    LinearGradientBrush gradient;
    gradient.StartPoint(winrt::Windows::Foundation::Point{0.5, 1.0});
    gradient.EndPoint(winrt::Windows::Foundation::Point{0.5, 0.0});
    auto add_stop = [&gradient](double offset, const winrt::Windows::UI::Color& c) {
        GradientStop stop;
        stop.Color(c);
        stop.Offset(offset);
        gradient.GradientStops().Append(stop);
    };
    // linear-gradient(0deg, rgba(45,45,45,.95) 0, rgba(45,45,45,.4) 70%, transparent)
    add_stop(0.0, color(0x2D2D2D, 0.95));
    add_stop(0.70, color(0x2D2D2D, 0.40));
    add_stop(1.0, color(0x2D2D2D, 0.0));
    return gradient;
}

}  // namespace

Border video_playing_overlay(double corner_radius) {
    Border shade;
    shade.Background(brush(0x000000, 0.46));
    shade.CornerRadius(CornerRadius{float(corner_radius), float(corner_radius), float(corner_radius),
                                    float(corner_radius)});
    shade.HorizontalAlignment(HorizontalAlignment::Stretch);
    shade.VerticalAlignment(VerticalAlignment::Stretch);
    shade.IsHitTestVisible(false);

    StackPanel label;
    label.Orientation(Orientation::Horizontal);
    label.Spacing(5.0);
    label.HorizontalAlignment(HorizontalAlignment::Center);
    label.VerticalAlignment(VerticalAlignment::Center);
    FontIcon play;
    play.Glyph(glyph(0xE768));
    play.FontSize(12.0);
    play.Foreground(brush(0xFFFFFF));
    play.VerticalAlignment(VerticalAlignment::Center);
    TextBlock words = text("正在播放", 13.0, true, false);
    words.Foreground(brush(0xFFFFFF));
    words.TextWrapping(TextWrapping::NoWrap);
    words.VerticalAlignment(VerticalAlignment::Center);
    label.Children().Append(play);
    label.Children().Append(words);
    shade.Child(label);
    return shade;
}

VideoCoverParts build_video_cover(const HanimeInfo& item, double cover_width, double cover_height,
                                  double corner_radius, bool fluid, bool show_badges) {
    Grid cover_host;
    Border cover = round_image(item.cover_url, cover_width, cover_height, corner_radius);
    if (fluid) {
        cover.Width(std::numeric_limits<double>::quiet_NaN());
        cover.HorizontalAlignment(HorizontalAlignment::Stretch);
        if (Image image = cover.Child().try_as<Image>()) {
            image.Width(std::numeric_limits<double>::quiet_NaN());
            image.Height(std::numeric_limits<double>::quiet_NaN());
            image.HorizontalAlignment(HorizontalAlignment::Stretch);
            image.VerticalAlignment(VerticalAlignment::Stretch);
        }
        if (RectangleGeometry clip = cover.Clip().try_as<RectangleGeometry>()) {
            cover.SizeChanged([clip](winrt::Windows::Foundation::IInspectable const&,
                                     SizeChangedEventArgs const& args) {
                const double w = args.NewSize().Width;
                const double h = args.NewSize().Height;
                if (w > 0.0 && h > 0.0) {
                    clip.Rect(winrt::Windows::Foundation::Rect{0.0f, 0.0f, static_cast<float>(w),
                                                               static_cast<float>(h)});
                }
            });
        }
    }
    cover_host.Children().Append(cover);
    if (item.is_playing) {
        // Keep the playing shade below the badges so the duration and badges stay legible.
        cover_host.Children().Append(video_playing_overlay(corner_radius));
    }
    if (show_badges) {
        // Duration at the top-left: plain light text with a soft dark shadow, like the site's
        // .duration overlay (no pill background).
        if (item.duration && !item.duration->empty()) {
            Grid duration_root;
            duration_root.HorizontalAlignment(HorizontalAlignment::Left);
            duration_root.VerticalAlignment(VerticalAlignment::Top);
            duration_root.Margin(Thickness{6, 4, 0, 0});

            // Shadow layer first, text second: the text stays crisp on top of its shadow.
            Grid shadow_host;
            shadow_host.IsHitTestVisible(false);
            duration_root.Children().Append(shadow_host);

            TextBlock duration = text(*item.duration, 10.5, true, false);
            duration.Foreground(brush(0xE8E6E3));
            duration_root.Children().Append(duration);
            duration_root.IsHitTestVisible(false);
            apply_text_shadow(shadow_host, duration);
            cover_host.Children().Append(duration_root);
        }

        // Bottom-right: like rate and view count in translucent pills. The duration no longer
        // occupies this corner.
        const bool has_like_rate = item.like_rate && !item.like_rate->empty();
        const bool has_views = item.views && !item.views->empty();
        if (has_like_rate || has_views) {
            auto make_badge = [](const auto& content) {
                Border badge;
                badge.Background(brush(0x000000, 0.45));
                badge.CornerRadius(CornerRadius{4, 4, 4, 4});
                badge.Padding(Thickness{5, 1.5, 5, 2.5});
                badge.Child(content);
                return badge;
            };
            StackPanel badges;
            badges.Orientation(Orientation::Horizontal);
            badges.Spacing(3.5);
            badges.HorizontalAlignment(HorizontalAlignment::Right);
            badges.VerticalAlignment(VerticalAlignment::Bottom);
            badges.Margin(Thickness{0, 0, 5, 5});
            if (has_like_rate) {
                StackPanel row;
                row.Orientation(Orientation::Horizontal);
                row.Spacing(3);
                row.VerticalAlignment(VerticalAlignment::Center);
                FontIcon thumb;
                thumb.Glyph(glyph(0xE8E1));  // Like
                thumb.FontSize(10.0);
                thumb.Foreground(brush(0xE8E6E3));
                thumb.VerticalAlignment(VerticalAlignment::Center);
                TextBlock rate = text(*item.like_rate, 10.5, true, false);
                rate.Foreground(brush(0xE8E6E3));
                row.Children().Append(thumb);
                row.Children().Append(rate);
                badges.Children().Append(make_badge(row));
            }
            if (has_views) {
                TextBlock views = text(*item.views, 10.5, true, false);
                views.Foreground(brush(0xE8E6E3));
                badges.Children().Append(make_badge(views));
            }
            cover_host.Children().Append(badges);
        }
    }
    return VideoCoverParts{cover_host, cover};
}

VideoCardParts build_video_card(const HanimeInfo& item, bool show_duration_badge,double card_width, bool fluid) {
    const bool simplified = is_simplified_video_card(item);
    // Simplified cards have no horizontal padding, so their cover spans the full card width.
    // Derive the poster height from that exact width and the site's 268x394 ratio: clamping the
    // height independently (or inflating the width) would change the aspect and make
    // UniformToFill crop the poster.
    const double inner_width = simplified ? card_width : std::max(80.0, card_width - 14.0);
    const double cover_height = simplified
        ? std::round(inner_width * kSimplifiedCoverAspect)
        : std::max(96.0, std::min(184.0, std::round(inner_width * 0.5625)));

    StackPanel body;
    body.Spacing(simplified ? 0.0 : 6.0);
    body.Padding(simplified
    ? Thickness{0, 0, 0, 0}
    : Thickness{7, 7, 7, 9});

    VideoCoverParts cover_parts =
        build_video_cover(item, inner_width, cover_height, 5.5, fluid,
                          show_duration_badge && !simplified);
    if (simplified && fluid) {
        // A fluid cover stretches to the grid column, which can differ from the width estimated
        // above; keep its height locked to the poster ratio whenever the actual width changes.
        cover_parts.cover.SizeChanged(
            [](winrt::Windows::Foundation::IInspectable const& sender,
               SizeChangedEventArgs const& args) {
                const double w = args.NewSize().Width;
                if (w <= 0.0) return;
                Border cover = sender.try_as<Border>();
                if (!cover) return;
                const double target = std::round(w * kSimplifiedCoverAspect);
                if (std::abs(cover.Height() - target) > 0.5) cover.Height(target);
            });
    }
    body.Children().Append(cover_parts.host);

    TextBlock title;
    title.Text(hs(item.title.empty() ? std::string("未命名作品") : item.title));
    title.TextWrapping(TextWrapping::Wrap);
    title.MaxLines(2);
    title.TextTrimming(TextTrimming::CharacterEllipsis);
    if (simplified) {
        // Series cover: the poster is the whole card, with the title overlaid along its bottom
        // edge on a transparent-to-dark gradient like the site's .home-rows-videos-title.
        title.FontSize(12.0);
        title.FontWeight(winrt::Windows::UI::Text::FontWeights::Normal());
        title.Foreground(brush(0xFFFFFF));
        title.LineHeight(16.0);

        Border title_backdrop;
        title_backdrop.Background(series_title_gradient());
        title_backdrop.Padding(Thickness{4, 2, 4, 2});
        title_backdrop.CornerRadius(CornerRadius{0, 0, 3, 3});
        title_backdrop.HorizontalAlignment(HorizontalAlignment::Stretch);
        title_backdrop.VerticalAlignment(VerticalAlignment::Bottom);
        title_backdrop.IsHitTestVisible(false);
        title_backdrop.Child(title);
        cover_parts.host.Children().Append(title_backdrop);
    } else {
        title.FontSize(13.0);
        title.FontWeight(winrt::Windows::UI::Text::FontWeights::SemiBold());
        title.Foreground(brush(palette().text));
        title.LineHeight(18.5);
        title.Height(37.0);
        body.Children().Append(title);

        // Footer: artist + the site's own relative date on the left, view count pushed to the right.
        Grid meta;
        meta.MinHeight(17.0);
        meta.ColumnSpacing(6.0);
        meta.ColumnDefinitions().Append(ColumnDefinition());
        meta.ColumnDefinitions().GetAt(0).Width(star_length());
        meta.ColumnDefinitions().Append(ColumnDefinition());
        meta.ColumnDefinitions().GetAt(1).Width(auto_length());

        std::string credits;
        auto add_credit = [&credits](const std::optional<std::string>& value) {
            if (!value || value->empty()) return;
            if (!credits.empty()) credits += " \xC2\xB7 ";  // middle dot
            credits += *value;
        };
        add_credit(item.current_artist);
        add_credit(item.upload_time);
        TextBlock byline = text(credits, 11.5, false, true);
        byline.TextWrapping(TextWrapping::NoWrap);
        byline.TextTrimming(TextTrimming::CharacterEllipsis);
        byline.HorizontalAlignment(HorizontalAlignment::Left);
        byline.VerticalAlignment(VerticalAlignment::Center);
        meta.Children().Append(byline);

        body.Children().Append(meta);
    }

    Button card;
    card.Content(body);
    if (!fluid) card.Width(card_width);
    card.MinWidth(0);
    card.MinHeight(0);
    card.Padding(Thickness{0, 0, 0, 0});
    card.HorizontalAlignment(fluid ? HorizontalAlignment::Stretch : HorizontalAlignment::Left);
    card.VerticalAlignment(VerticalAlignment::Top);
    card.HorizontalContentAlignment(HorizontalAlignment::Stretch);
    card.VerticalContentAlignment(VerticalAlignment::Top);
    if (simplified) {
    card.Background(brush(0x000000, 0.0));
    card.BorderBrush(brush(0x000000, 0.0));
    card.BorderThickness(Thickness{0, 0, 0, 0});
    card.CornerRadius(CornerRadius{8, 8, 8, 8});
} else {
    card.Background(brush(palette().card));
    card.BorderBrush(brush(palette().border));
    card.BorderThickness(Thickness{1, 1, 1, 1});
    card.CornerRadius(CornerRadius{8, 8, 8, 8});
}

    auto res = card.Resources();
    if (simplified) {
        res.Insert(box_value(L"ButtonBackground"), brush(0x000000, 0.0));
        res.Insert(box_value(L"ButtonBackgroundPointerOver"), brush(0x000000, 0.0));
        res.Insert(box_value(L"ButtonBackgroundPressed"), brush(0x000000, 0.0));
        res.Insert(box_value(L"ButtonBorderBrush"), brush(0x000000, 0.0));
        res.Insert(box_value(L"ButtonBorderBrushPointerOver"), brush(0x000000, 0.0));
        res.Insert(box_value(L"ButtonBorderBrushPressed"), brush(0x000000, 0.0));
    } else {

        res.Insert(box_value(L"ButtonBackgroundPointerOver"), brush(palette().card_hover));
        res.Insert(box_value(L"ButtonBackgroundPressed"), brush(palette().card_pressed));
        res.Insert(box_value(L"ButtonBorderBrushPointerOver"), brush(palette().border));
        res.Insert(box_value(L"ButtonBorderBrushPressed"), brush(palette().border));
    }
    
 
    if (!item.video_code.empty()) {
        const std::string code = item.video_code;
        on_click(card, [code]() { host().open_video(code); });
    }
    return VideoCardParts{card, cover_parts.cover};
}

Button make_video_card(const HanimeInfo& item, bool show_duration_badge, double card_width) {
    return build_video_card(item, show_duration_badge, card_width, false).card;
}

Button build_playlist_card(const PlaylistSummary& playlist, double card_width, bool fluid) {
    const auto pal = palette();
    const double inner_width = std::max(80.0, card_width - 14.0);
    const double cover_height = std::max(96.0, std::min(184.0, std::round(inner_width * 0.5625)));

    StackPanel body;
    body.Spacing(6.0);
    body.Padding(Thickness{7, 7, 7, 9});

    Grid cover_host;
    Border cover = round_image(playlist.cover_url.value_or(std::string{}), inner_width, cover_height, 5.5);
    if (fluid) {
        cover.Width(std::numeric_limits<double>::quiet_NaN());
        cover.HorizontalAlignment(HorizontalAlignment::Stretch);
        if (Image image = cover.Child().try_as<Image>()) {
            image.Width(std::numeric_limits<double>::quiet_NaN());
            image.Height(std::numeric_limits<double>::quiet_NaN());
            image.HorizontalAlignment(HorizontalAlignment::Stretch);
            image.VerticalAlignment(VerticalAlignment::Stretch);
        }
        if (RectangleGeometry clip = cover.Clip().try_as<RectangleGeometry>()) {
            cover.SizeChanged([clip](winrt::Windows::Foundation::IInspectable const&,
                                     SizeChangedEventArgs const& args) {
                const double w = args.NewSize().Width;
                const double h = args.NewSize().Height;
                if (w > 0.0 && h > 0.0) {
                    clip.Rect(winrt::Windows::Foundation::Rect{0.0f, 0.0f, static_cast<float>(w),
                                                               static_cast<float>(h)});
                }
            });
        }
    }
    cover_host.Children().Append(cover);

    Border play_circle;
    play_circle.Width(46.0);
    play_circle.Height(46.0);
    play_circle.CornerRadius(CornerRadius{23, 23, 23, 23});
    play_circle.Background(brush(0x000000, 0.50));
    play_circle.HorizontalAlignment(HorizontalAlignment::Center);
    play_circle.VerticalAlignment(VerticalAlignment::Center);
    play_circle.IsHitTestVisible(false);
    FontIcon play_glyph;
    play_glyph.Glyph(glyph(0xE05F));  // Material Symbols Outlined: playlist_play
    play_glyph.FontFamily(FontFamily{
        L"ms-appx:///assets/fonts/MaterialSymbolsOutlined.ttf#Material Symbols Outlined"});
    play_glyph.FontSize(27.0);
    play_glyph.Foreground(brush(0xFFFFFF));
    play_glyph.HorizontalAlignment(HorizontalAlignment::Center);
    play_glyph.VerticalAlignment(VerticalAlignment::Center);
    play_circle.Child(play_glyph);
    cover_host.Children().Append(play_circle);

    Border count_badge;
    count_badge.Background(brush(0x000000, 0.50));
    count_badge.CornerRadius(CornerRadius{4, 4, 4, 4});
    count_badge.Padding(Thickness{5, 1.5, 5, 2.5});
    count_badge.HorizontalAlignment(HorizontalAlignment::Right);
    count_badge.VerticalAlignment(VerticalAlignment::Bottom);
    count_badge.Margin(Thickness{0, 0, 5, 5});
    count_badge.IsHitTestVisible(false);
    const std::string count_label =
        (playlist.total >= 0 ? format_count(playlist.total) : std::string("0")) + " 个视频";
    TextBlock count_text = text(count_label, 10.5, true, false);
    count_text.Foreground(brush(0xFFFFFF));
    count_badge.Child(count_text);
    cover_host.Children().Append(count_badge);
    body.Children().Append(cover_host);

    TextBlock title;
    title.Text(hs(playlist.title.empty() ? std::string("未命名播放清单") : playlist.title));
    title.TextWrapping(TextWrapping::Wrap);
    title.MaxLines(2);
    title.TextTrimming(TextTrimming::CharacterEllipsis);
    title.FontSize(13.0);
    title.FontWeight(winrt::Windows::UI::Text::FontWeights::SemiBold());
    title.Foreground(brush(pal.text));
    title.LineHeight(18.5);
    title.Height(37.0);
    body.Children().Append(title);

    std::string credits;
    auto add_credit = [&credits](const std::optional<std::string>& value) {
        if (!value || value->empty()) return;
        if (!credits.empty()) credits += " \xC2\xB7 ";
        credits += *value;
    };
    add_credit(playlist.current_artist);
    add_credit(playlist.upload_time);
    TextBlock byline = text(credits, 11.5, false, true);
    byline.TextWrapping(TextWrapping::NoWrap);
    byline.TextTrimming(TextTrimming::CharacterEllipsis);
    body.Children().Append(byline);

    Button card_button;
    card_button.Content(body);
    if (!fluid) card_button.Width(card_width);
    card_button.MinWidth(0);
    card_button.MinHeight(0);
    card_button.Padding(Thickness{0, 0, 0, 0});
    card_button.HorizontalAlignment(fluid ? HorizontalAlignment::Stretch : HorizontalAlignment::Left);
    card_button.VerticalAlignment(VerticalAlignment::Top);
    card_button.HorizontalContentAlignment(HorizontalAlignment::Stretch);
    card_button.VerticalContentAlignment(VerticalAlignment::Top);
    card_button.Background(brush(pal.card));
    card_button.BorderBrush(brush(pal.border));
    card_button.BorderThickness(Thickness{1, 1, 1, 1});
    card_button.CornerRadius(CornerRadius{8, 8, 8, 8});
    auto res = card_button.Resources();
    res.Insert(box_value(L"ButtonBackgroundPointerOver"), brush(pal.card_hover));
    res.Insert(box_value(L"ButtonBackgroundPressed"), brush(pal.card_pressed));
    res.Insert(box_value(L"ButtonBorderBrushPointerOver"), brush(pal.border));
    res.Insert(box_value(L"ButtonBorderBrushPressed"), brush(pal.border));
    const std::string code = playlist.list_code;
    const std::string title_text = playlist.title;
    on_click(card_button, [code, title_text]() { host().open_playlist(code, title_text); });
    return card_button;
}

Button build_video_list_card(const HanimeInfo& item, double cover_width) {
    auto const pal = palette();
    const double cover_height = std::round(cover_width * 0.5625);

    Button row_button;
    row_button.HorizontalAlignment(HorizontalAlignment::Stretch);
    row_button.HorizontalContentAlignment(HorizontalAlignment::Stretch);
    row_button.VerticalContentAlignment(VerticalAlignment::Center);
    row_button.Padding(Thickness{7, 7, 7, 7});
    row_button.MinWidth(0);
    row_button.MinHeight(cover_height + 14.0);
    row_button.CornerRadius(CornerRadius{8, 8, 8, 8});
    row_button.BorderThickness(Thickness{1, 1, 1, 1});

    // Let the default Button template drive every visual state from these theme resources; a
    // local Background/BorderBrush would shadow the PointerOver / Pressed state changes.
    auto res = row_button.Resources();
    res.Insert(box_value(L"ButtonBackground"), brush(pal.surface_alt));
    res.Insert(box_value(L"ButtonBackgroundPointerOver"), brush(pal.chip_hover));
    res.Insert(box_value(L"ButtonBackgroundPressed"), brush(pal.chip_pressed));
    res.Insert(box_value(L"ButtonBackgroundDisabled"), brush(pal.surface_alt));
    res.Insert(box_value(L"ButtonBorderBrush"), brush(pal.border));
    res.Insert(box_value(L"ButtonBorderBrushPointerOver"), brush(pal.border));
    res.Insert(box_value(L"ButtonBorderBrushPressed"), brush(pal.border));
    res.Insert(box_value(L"ButtonBorderBrushDisabled"), brush(pal.border));
    res.Insert(box_value(L"ButtonForeground"), brush(pal.text));
    res.Insert(box_value(L"ButtonForegroundPointerOver"), brush(pal.text));
    res.Insert(box_value(L"ButtonForegroundPressed"), brush(pal.text));
    res.Insert(box_value(L"ButtonForegroundDisabled"), brush(pal.text_muted));

    Grid g;
    g.ColumnSpacing(12.0);
    g.ColumnDefinitions().Append(ColumnDefinition());
    g.ColumnDefinitions().GetAt(0).Width(auto_length());
    g.ColumnDefinitions().Append(ColumnDefinition());
    g.ColumnDefinitions().GetAt(1).Width(star_length());
    // Presentational children must not become pointer targets, otherwise crossing from one child
    // to another raises PointerExited / PointerEntered on the Button and flips it out of
    // PointerOver while the cursor never left the row.
    g.IsHitTestVisible(false);

    VideoCoverParts cover_parts =
        build_video_cover(item, cover_width, cover_height, 6.0, false, true);
    cover_parts.host.VerticalAlignment(VerticalAlignment::Center);
    g.Children().Append(cover_parts.host);

    StackPanel info;
    info.Spacing(3.0);
    info.VerticalAlignment(VerticalAlignment::Center);
    info.HorizontalAlignment(HorizontalAlignment::Stretch);

    TextBlock title = text(item.title.empty() ? item.video_code : item.title, 13.5, true, false);
    title.TextWrapping(TextWrapping::Wrap);
    title.TextTrimming(TextTrimming::CharacterEllipsis);
    title.MaxLines(2);
    title.LineHeight(18.0);
    info.Children().Append(title);

    if (item.current_artist && !item.current_artist->empty()) {
        TextBlock author = text(*item.current_artist, 12.0, false, true);
        author.TextTrimming(TextTrimming::CharacterEllipsis);
        info.Children().Append(author);
    }

    // Category and relative upload time, e.g. "2D动画 · 3天前".
    std::string meta;
    auto add_meta = [&meta](const std::optional<std::string>& value) {
        if (!value || value->empty()) return;
        if (!meta.empty()) meta += " \xC2\xB7 ";
        meta += *value;
    };
    add_meta(item.genre);
    add_meta(item.upload_time);
    if (!meta.empty()) {
        TextBlock meta_block = text(meta, 12.0, false, true);
        meta_block.TextTrimming(TextTrimming::CharacterEllipsis);
        info.Children().Append(meta_block);
    }

    Grid::SetColumn(info, 1);
    g.Children().Append(info);
    row_button.Content(g);
    return row_button;
}

}  // namespace hanime::ui
