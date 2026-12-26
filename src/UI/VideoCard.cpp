#include "pch.h"
#include "VideoCard.h"
#include "Ui.h"
#include "AppContext.h"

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

VideoCardParts build_video_card(const HanimeInfo& item, bool show_duration_badge,
                                double card_width, bool fluid) {
    const double inner_width = std::max(80.0, card_width - 14.0);
    const bool simplified = is_simplified_video_card(item);
    const double cover_ratio = simplified ? 4.0 / 3.0 : 0.5625;
    const double cover_height =
        std::max(96.0, std::min(simplified ? 360.0 : 184.0, std::round(inner_width * cover_ratio)));

    StackPanel body;
    body.Spacing(6.0);
    body.Padding(Thickness{7, 7, 7, 9});

    Grid cover_host;
    Border cover = round_image(item.cover_url, inner_width, cover_height, 5.5);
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
        // Keep the playing shade below the badges so the like rate and duration stay legible.
        cover_host.Children().Append(video_playing_overlay(5.5));
    }
    if (show_duration_badge && !simplified) {
        const bool has_like_rate = item.like_rate && !item.like_rate->empty();
        const bool has_duration = item.duration && !item.duration->empty();
        if (has_like_rate || has_duration) {
            auto make_badge = [](const auto& content) {
                Border badge;
                badge.Background(brush(0x000000, 0.3));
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
                thumb.Foreground(brush(0xFFFFFF));
                thumb.VerticalAlignment(VerticalAlignment::Center);
                TextBlock rate = text(*item.like_rate, 10.5, true, false);
                rate.Foreground(brush(0xFFFFFF));
                row.Children().Append(thumb);
                row.Children().Append(rate);
                badges.Children().Append(make_badge(row));
            }
            if (has_duration) {
                TextBlock dt;
                dt.Text(hs(*item.duration));
                dt.FontSize(10.5);
                dt.FontWeight(winrt::Windows::UI::Text::FontWeights::SemiBold());
                dt.Foreground(brush(0xFFFFFF));
                badges.Children().Append(make_badge(dt));
            }
            cover_host.Children().Append(badges);
        }
    }
    body.Children().Append(cover_host);

    TextBlock title;
    title.Text(hs(item.title.empty() ? std::string("未命名作品") : item.title));
    title.FontSize(13.0);
    title.FontWeight(winrt::Windows::UI::Text::FontWeights::SemiBold());
    title.Foreground(brush(palette().text));
    title.TextWrapping(TextWrapping::Wrap);
    title.MaxLines(2);
    title.TextTrimming(TextTrimming::CharacterEllipsis);
    title.LineHeight(18.5);
    title.Height(37.0);
    body.Children().Append(title);

    if (!simplified) {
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

        if (item.views && !item.views->empty()) {
            StackPanel view_row;
            view_row.Orientation(Orientation::Horizontal);
            view_row.Spacing(4.0);
            view_row.HorizontalAlignment(HorizontalAlignment::Right);
            view_row.VerticalAlignment(VerticalAlignment::Center);
            FontIcon eye;
            eye.Glyph(glyph(0xE7B3));
            eye.FontSize(10.5);
            eye.Foreground(brush(palette().text_muted));
            TextBlock views = text(*item.views, 11.5, false, true);
            view_row.Children().Append(eye);
            view_row.Children().Append(views);
            Grid::SetColumn(view_row, 1);
            meta.Children().Append(view_row);
        }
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
    card.Background(brush(palette().card));
    card.BorderBrush(brush(palette().border));
    card.BorderThickness(Thickness{1, 1, 1, 1});
    card.CornerRadius(CornerRadius{8, 8, 8, 8});

    auto res = card.Resources();
    res.Insert(box_value(L"ButtonBackgroundPointerOver"), brush(palette().card_hover));
    res.Insert(box_value(L"ButtonBackgroundPressed"), brush(palette().card_pressed));
    res.Insert(box_value(L"ButtonBorderBrushPointerOver"), brush(palette().border));
    res.Insert(box_value(L"ButtonBorderBrushPressed"), brush(palette().border));

    if (!item.video_code.empty()) {
        const std::string code = item.video_code;
        on_click(card, [code]() { host().open_video(code); });
    }
    return VideoCardParts{card, cover};
}

Button make_video_card(const HanimeInfo& item, bool show_duration_badge, double card_width) {
    return build_video_card(item, show_duration_badge, card_width, false).card;
}

}  // namespace hanime::ui
