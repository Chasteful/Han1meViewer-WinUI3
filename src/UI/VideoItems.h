#pragma once
#include "hanime/Models.h"
#include <winrt/Microsoft.UI.Xaml.Controls.h>

namespace hanime::ui {

// A comment / reply activity row: video cover on the left, target label, the comment or reply
// itself, and its like/time metadata on the right. Used by 点赞（评论/回复） and 评论与回复.
winrt::Microsoft::UI::Xaml::Controls::Button build_video_item(const UserActivityItem& item,
                                                              double cover_width);

}  // namespace hanime::ui
