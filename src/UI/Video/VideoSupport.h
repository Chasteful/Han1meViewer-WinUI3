#pragma once

// Pure, UI-independent helpers used by the video page. Keeping them here makes the
// behaviour testable and keeps the XAML construction code free of string/time math.

#include "hanime/Models.h"

#include <cstddef>
#include <string>
#include <winrt/Windows.Foundation.h>

namespace hanime::ui::video {

// Page layout constants shared by the shell, content and player sections.
inline constexpr double kVideoMaxWidth = 1360.0;
inline constexpr double kVideoSideMargin = 28.0;
inline constexpr double kVideoSideWidth = 400.0;
inline constexpr double kVideoRailGap = 24.0;
// Gutter that keeps the episode cards clear of the playlist's vertical scrollbar. The list
// spans the whole panel width so the scrollbar sits on the panel's right edge; the cards
// reserve this much space on their right instead of running underneath it.
inline constexpr double kSideListScrollbarGutter = 16.0;
// Cover width of a series playlist row; the 16:9 cover sits on the left of the horizontal card.
inline constexpr double kSideRowCoverWidth = 176.0;
// Reserved inside the page content so the window-level vertical scrollbar never covers
// the video surface or the text below it.
inline constexpr double kVideoScrollGutter = 20.0;
inline constexpr double kVideoMainMinWidth = 360.0;
// The series rail stays docked on the right whenever both columns fit. Below this page width
// the rail is hidden so the player and comments keep a usable minimum width.
inline constexpr double kVideoSeriesMinPageWidth =
    kVideoSideWidth + kVideoRailGap + kVideoScrollGutter + kVideoMainMinWidth;

// Playback-rate options offered by the player wheels and settings menu.
inline constexpr double kSpeedOptions[] = {0.5, 0.75, 1.0, 1.25, 1.5, 1.75, 2.0};

std::string ascii_lower(std::string s);
std::string trim_copy(const std::string& s);
std::size_t utf8_codepoint_count(const std::string& s);

double ticks_to_seconds(const winrt::Windows::Foundation::TimeSpan& t);
winrt::Windows::Foundation::TimeSpan seconds_to_ticks(double seconds);

// Rough single-line width estimate used to arrange tag chips into rows.
double estimate_utf8_width(const std::string& value, double font_size);

// Joins source paragraphs into one naturally wrapped block for the collapsed description.
std::string collapsed_introduction(const std::string& raw);

// Mirrors the server-side reaction toggle so the UI can update optimistically.
CommentReaction optimistic_reaction(const CommentReaction& a, bool positive);

std::string rate_label(double rate);

}  // namespace hanime::ui::video
