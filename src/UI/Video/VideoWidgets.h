#pragma once

// Reusable XAML widget factories for the video page (rating pill, video action pills,
// overlay transport buttons, tabs, links and avatars). They are pure builders: behaviour
// and state stay in the page/logic classes, so the same widgets can be reused elsewhere.

#include "Ui.h"

#include <string>
#include <winrt/Windows.Foundation.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>

namespace hanime::ui::video {

using winrt::Microsoft::UI::Xaml::GridLength;
using winrt::Microsoft::UI::Xaml::UIElement;
using winrt::Microsoft::UI::Xaml::Controls::Border;
using winrt::Microsoft::UI::Xaml::Controls::Button;
using winrt::Microsoft::UI::Xaml::Controls::ColumnDefinition;
using winrt::Microsoft::UI::Xaml::Controls::FontIcon;
using winrt::Microsoft::UI::Xaml::Controls::PathIcon;
using winrt::Microsoft::UI::Xaml::Controls::RowDefinition;
using winrt::Microsoft::UI::Xaml::Controls::TextBlock;
using winrt::Microsoft::UI::Xaml::Media::Geometry;

ColumnDefinition col_def(GridLength width);
RowDefinition row_def(GridLength height);

TextBlock wrapped(std::string value, double font_size = 14.0, bool bold = false, bool muted = false);
TextBlock meta_text(std::string value, double size = 12.5);
Button small_ghost(std::string label, bool active = false);

// Header actions mirror the rounded pill buttons on the web page. Every action carries an icon
// and a caption so it stays recognisable even when its label changes with the account state.
enum class VideoActionTone { Neutral, Primary, Tonal, Danger };

void paint_video_action(const Button& button, const FontIcon& icon_element, const TextBlock& label,
                        VideoActionTone tone);
Button make_video_action_button(std::wstring glyph, std::string caption, VideoActionTone tone,
                                FontIcon& out_icon, TextBlock& out_label);

// Material Design thumb vectors for the like/dislike halves of the rating pill.
Geometry thumb_geometry(bool thumbs_up, bool filled);
void paint_rating_half(const Button& button, const PathIcon& icon_element, const TextBlock& label,
                       bool like_side, bool selected);
Button make_rating_half(bool like_side, PathIcon& out_icon, TextBlock& out_label);
// Hairline between the like and dislike halves, ported from hanime1's .like-buttons-divider.
Border make_rating_divider();
// Like caption split into the white Bold percentage and the muted regular count.
void set_rating_caption(const TextBlock& label, const std::string& percent, const std::string& count);

// Transparent text link: accent on hover, underlined while hovered unless `underline` is false.
Button text_link_button(std::string label, double font_size = 13.0, bool bold = false,
                        bool muted = false, bool underline = false);

// Flat text tab; the active one is bold. The weight change is done by cross-fading a Regular
// and a Bold TextBlock over 300 ms (FontWeight itself is not animatable).
Button tab_text_button(std::string label, bool active);
void set_tab_active(const Button& tab, bool active);

// ---- Overlay chrome helpers -------------------------------------------------------------

void style_overlay_button(Button const& b);
Button overlay_icon_button(std::wstring glyph, std::wstring tooltip, FontIcon* out_icon,
                           double glyph_size = 18.0);
Button overlay_text_button(std::wstring label, std::wstring tooltip, double font_size = 12.0);

// Circular avatar: real proxied image when available, otherwise the bundled default avatar.
UIElement avatar_for(const std::string& url, const std::string& name, double size);

}  // namespace hanime::ui::video
