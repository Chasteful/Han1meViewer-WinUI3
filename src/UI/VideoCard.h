#pragma once
#include "hanime/Models.h"
#include <winrt/Microsoft.UI.Xaml.Controls.h>

namespace hanime::ui {

// Target width used by the responsive grids on Home / Search and on the video page.
// Cards still grow or shrink to fill each grid column; this value decides how many
// columns fit in the available width.
inline constexpr double kVideoCardTargetWidth = 204.0;
inline constexpr double kVideoCardGap = 16.0;

struct VideoCardParts {
    winrt::Microsoft::UI::Xaml::Controls::Button card{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Border cover{nullptr};
};

// The shared video tile: 16:9 cover with like-rate and duration badges, a two-line title
// and the artist / relative date plus view count. `fluid` stretches the cover when the
// card width is chosen by a star-sized grid column. When the item is marked is_playing,
// a translucent "正在播放" overlay is placed in the middle of the cover.
VideoCardParts build_video_card(const HanimeInfo& item, bool show_duration_badge,
                                double card_width, bool fluid);

winrt::Microsoft::UI::Xaml::Controls::Button make_video_card(const HanimeInfo& item,
                                                             bool show_duration_badge,
                                                             double card_width);

// Full-cover centered "正在播放" label used by video cards and the series list.
winrt::Microsoft::UI::Xaml::Controls::Border video_playing_overlay(double corner_radius = 6.0);

}  // namespace hanime::ui
