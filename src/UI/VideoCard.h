#pragma once
#include "hanime/Models.h"
#include <winrt/Microsoft.UI.Xaml.Controls.h>

namespace hanime::ui {

// Target width used by the responsive grids on Home / Search and on the video page.
// Cards still grow or shrink to fill each grid column; this value decides how many
// columns fit in the available width.
inline constexpr double kVideoCardTargetWidth = 204.0;
inline constexpr double kVideoSimplifiedCardTargetWidth = 160;
inline constexpr double kVideoCardGap = 16.0;

// Simplified cards (usually series / compilation entries) use the site's 268x394 poster
// (height / width ratio) and show only the cover, with the title overlaid at its bottom.
// Normal cards keep the 16:9 still, badges, and footer.
inline constexpr double kSimplifiedCoverAspect = 394.0 / 268.0;
inline bool is_simplified_video_card(const HanimeInfo& item) { return item.item_type == 1; }

inline double video_card_target_width(bool simplified) {
    return simplified ? kVideoSimplifiedCardTargetWidth : kVideoCardTargetWidth;
}

struct VideoCardParts {
    winrt::Microsoft::UI::Xaml::Controls::Button card{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Border cover{nullptr};
};

// Cover tile shared by grid cards and horizontal list rows: the rounded cover image, a
// translucent "正在播放" overlay when the item is marked is_playing, the duration at the top-left
// (plain light text with a soft shadow, like the site's .duration overlay) and the like rate /
// view count in translucent pills at the bottom-right (.ai-badge). `fluid` stretches the cover
// to the width chosen by a star-sized grid column.
struct VideoCoverParts {
    winrt::Microsoft::UI::Xaml::Controls::Grid host{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Border cover{nullptr};
};
VideoCoverParts build_video_cover(const HanimeInfo& item, double cover_width, double cover_height,
                                  double corner_radius, bool fluid, bool show_badges);

// The shared video tile. Normal cards have a 16:9 cover with duration and like-rate / view
// badges, a two-line title and the artist / relative date plus view count. Simplified cards have
// a 268:394 poster with the title in a dark gradient at the cover's bottom. `fluid` stretches the cover
// when the card width is chosen by a star-sized grid column. When the item is marked is_playing, a
// translucent "正在播放" overlay is placed in the middle of the cover.
VideoCardParts build_video_card(const HanimeInfo& item, bool show_duration_badge,
                                double card_width, bool fluid);

winrt::Microsoft::UI::Xaml::Controls::Button make_video_card(const HanimeInfo& item,
                                                             bool show_duration_badge,
                                                             double card_width);

// Horizontal row card for video lists (the series playlist): the shared cover tile on the left,
// then title / author / "category · relative upload time" on the right. The row stretches to the
// list width. The currently playing item is marked only by the cover overlay, never by a row
// highlight. The caller wires the click handler.
winrt::Microsoft::UI::Xaml::Controls::Button build_video_list_card(const HanimeInfo& item,
                                                                   double cover_width);

// Playlist ("播放清单") card used on uploader homepages. It shares the normal video card frame,
// but the cover shows the Material Symbols Outlined `playlist_play` glyph in a translucent
// circle and the bottom-right badge only reports how many videos the list contains. No duration,
// like rate or view count is shown.
winrt::Microsoft::UI::Xaml::Controls::Button build_playlist_card(
    const PlaylistSummary& playlist, double card_width, bool fluid);

// Full-cover centered "正在播放" label used by video cards and the series list.
winrt::Microsoft::UI::Xaml::Controls::Border video_playing_overlay(double corner_radius = 6.0);

}  // namespace hanime::ui
