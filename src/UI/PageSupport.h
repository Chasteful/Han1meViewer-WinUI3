#pragma once

#include "Ui.h"
#include "VideoCard.h"

#include <algorithm>
#include <string>

namespace hanime::ui::page_support {

inline constexpr double kPagePadX = 36.0;
inline constexpr double kPagePadTop = 26.0;
inline constexpr double kPagePadBottom = 36.0;
inline constexpr double kGridGap = kVideoCardGap;

inline std::wstring glyph(uint32_t code) {
    return std::wstring(1, static_cast<wchar_t>(code));
}

inline winrt::Microsoft::UI::Xaml::GridLength star_length() {
    return winrt::Microsoft::UI::Xaml::GridLength{1.0,
                                                  winrt::Microsoft::UI::Xaml::GridUnitType::Star};
}

inline winrt::Microsoft::UI::Xaml::GridLength auto_length() {
    return winrt::Microsoft::UI::Xaml::GridLength{0.0,
                                                  winrt::Microsoft::UI::Xaml::GridUnitType::Auto};
}

inline double page_content_width(double root_width) {
    return std::max(240.0, root_width - 2.0 * kPagePadX - 2.0);
}

}  // namespace hanime::ui::page_support
