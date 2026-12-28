// VideoItems.cpp — comment / reply activity cards (cover + target + comment + metadata).
#include "pch.h"
#include "VideoItems.h"
#include "VideoCard.h"
#include "Ui.h"
#include "AppContext.h"

#include <cmath>

namespace hanime::ui {
namespace {

using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using namespace winrt::Microsoft::UI::Xaml::Media;
using winrt::Windows::UI::Text::FontWeights;
using winrt::box_value;

ColumnDefinition item_col_def() {
    ColumnDefinition c;
    c.Width(GridLength{0, GridUnitType::Auto});
    return c;
}

}  // namespace

Button build_video_item(const UserActivityItem& item, double cover_width) {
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
    g.ColumnDefinitions().Append(item_col_def());
    g.ColumnDefinitions().Append([] {
        ColumnDefinition c;
        c.Width(GridLength{1, GridUnitType::Star});
        return c;
    }());
    g.IsHitTestVisible(false);

    HanimeInfo cover_info;
    cover_info.video_code = item.video_code;
    cover_info.cover_url = item.cover_url;
    cover_info.title = item.label;
    VideoCoverParts cover_parts =
        build_video_cover(cover_info, cover_width, cover_height, 6.0, false, false);
    cover_parts.host.VerticalAlignment(VerticalAlignment::Center);
    g.Children().Append(cover_parts.host);

    StackPanel info;
    info.Spacing(3.0);
    info.VerticalAlignment(VerticalAlignment::Center);
    info.HorizontalAlignment(HorizontalAlignment::Stretch);

    if (!item.label.empty()) {
        TextBlock label = text(item.label, 12.0, false, true);
        label.TextWrapping(TextWrapping::NoWrap);
        label.TextTrimming(TextTrimming::CharacterEllipsis);
        label.MaxLines(1);
        info.Children().Append(label);
    }

    if (!item.content.empty()) {
        TextBlock content = text(item.content, 13.5, true, false);
        content.TextWrapping(TextWrapping::Wrap);
        content.TextTrimming(TextTrimming::CharacterEllipsis);
        content.MaxLines(3);
        content.LineHeight(19.0);
        info.Children().Append(content);
    }

    std::string meta;
    if (!item.likes_text.empty()) meta = item.likes_text;
    if (!item.time_text.empty()) {
        if (!meta.empty()) meta += " \xC2\xB7 ";
        meta += item.time_text;
    }
    if (!meta.empty()) {
        TextBlock stats = text(meta, 12.0, false, true);
        stats.TextTrimming(TextTrimming::CharacterEllipsis);
        info.Children().Append(stats);
    }

    Grid::SetColumn(info, 1);
    g.Children().Append(info);
    row_button.Content(g);

    const std::string code = item.video_code;
    on_click(row_button, [code]() {
        if (!code.empty()) host().open_video(code);
    });
    return row_button;
}

}  // namespace hanime::ui
