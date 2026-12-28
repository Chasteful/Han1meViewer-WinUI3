#include "pch.h"
#include "VideoView.h"
#include "VideoWidgets.h"
#include "VideoSupport.h"
#include "Views.h"
#include "Ui.h"
#include "VideoCard.h"
#include "AppContext.h"
#include "hanime/Error.h"
#include "hanime/Service.h"

#include <winrt/Windows.Media.Core.h>
#include <winrt/Windows.Media.Playback.h>
#include <winrt/Windows.ApplicationModel.DataTransfer.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using namespace winrt::Microsoft::UI::Xaml::Media;
using winrt::Windows::Foundation::IInspectable;
using winrt::Windows::Foundation::TimeSpan;
using winrt::Windows::Foundation::Uri;
using winrt::box_value;
using winrt::Windows::Media::Core::MediaSource;
using winrt::Windows::Media::Playback::MediaPlayer;
using winrt::Windows::Media::Playback::MediaPlayerFailedEventArgs;

namespace hanime::ui {

using namespace video;
bool VideoView::is_immersive_() const {
    return theater_mode_ || fullscreen_mode_ || compact_mode_;
}

bool VideoView::is_playing_() const {
    if (!player_) return false;
    try {
        return player_.PlaybackSession().PlaybackState() == winrt::Windows::Media::Playback::MediaPlaybackState::Playing;
    } catch (...) {
        return false;
    }
}

void VideoView::track_player_popup_(winrt::Microsoft::UI::Xaml::Controls::Primitives::FlyoutBase const& popup) {
    if (!popup) return;
    std::weak_ptr<VideoView> weak = weak_from_this();
    auto refresh = [weak](IInspectable const&, IInspectable const&) {
        if (auto self = weak.lock()) self->update_player_chrome_visibility_();
    };
    popup.Opened(refresh);
    popup.Closed(refresh);
}

void VideoView::update_player_chrome_visibility_() {
    if (!player_bottom_bar_) return;
    bool keep = true;
    try {
        if (is_playing_() && !pointer_in_player_ && !slider_dragging_) {
            auto is_open = [](auto const& flyout) {
                try {
                    return static_cast<bool>(flyout) && flyout.IsOpen();
                } catch (...) {
                    return false;
                }
            };
            keep = is_open(speed_flyout_) || is_open(volume_flyout_) || is_open(settings_flyout_) ||
                   is_open(settings_menu_) || is_open(context_menu_);
        }
    } catch (...) {
        keep = true;
    }
    try {
        player_bottom_bar_.Visibility(keep ? Visibility::Visible : Visibility::Collapsed);
    } catch (...) {
    }
}

void VideoView::update_responsive_controls_(double width) {
    if (!(width > 0.0) && root_) width = root_.ActualWidth();
    auto set_visible = [](auto const& element, bool visible) {
        if (element) {
            try {
                element.Visibility(visible ? Visibility::Visible : Visibility::Collapsed);
            } catch (...) {
            }
        }
    };
    if (compact_mode_) {
        // The compact window keeps only the transport toggle and the three window-mode
        // buttons; volume, settings and the other transport extras stay out of the way.
        set_visible(time_text_, false);
        set_visible(skip_back_button_, false);
        set_visible(skip_forward_button_, false);
        set_visible(speed_button_, false);
        set_visible(volume_button_, false);
        set_visible(settings_button_, false);
        set_visible(mini_button_, true);
        set_visible(theater_button_, true);
        set_visible(fullscreen_button_, true);
        return;
    }
    set_visible(time_text_, width >= 620.0);
    set_visible(skip_back_button_, width >= 560.0);
    set_visible(skip_forward_button_, width >= 560.0);
    set_visible(speed_button_, width >= 440.0);
    set_visible(mini_button_, width >= 330.0);
    set_visible(theater_button_, width >= 280.0);
    set_visible(volume_button_, width >= 240.0);
    set_visible(settings_button_, true);
}

void VideoView::update_immersive_ui_() {
    if (!root_ || !player_border_) return;
    const bool immersive = is_immersive_();
    try {
        if (immersive) {
            if (!player_in_root_ && player_section_) {
                if (player_section_.Children().Size() > 0) player_section_.Children().RemoveAtEnd();
                root_.Children().Append(player_border_);
                player_in_root_ = true;
            }
            if (page_scroll_) page_scroll_.Visibility(Visibility::Collapsed);
            if (page_side_host_) page_side_host_.Visibility(Visibility::Collapsed);
            player_border_.Height(std::numeric_limits<double>::quiet_NaN());
            player_border_.Margin(Thickness{0, 0, 0, 0});
            player_border_.CornerRadius(CornerRadius{0, 0, 0, 0});
            player_border_.HorizontalAlignment(HorizontalAlignment::Stretch);
            player_border_.VerticalAlignment(VerticalAlignment::Stretch);
            if (player_element_) {
                player_element_.Height(std::numeric_limits<double>::quiet_NaN());
                player_element_.HorizontalAlignment(HorizontalAlignment::Stretch);
                player_element_.VerticalAlignment(VerticalAlignment::Stretch);
            }
        } else {
            if (player_in_root_ && player_section_) {
                if (root_.Children().Size() > 0) root_.Children().RemoveAtEnd();
                player_section_.Children().Append(player_border_);
                player_in_root_ = false;
            }
            if (page_scroll_) page_scroll_.Visibility(Visibility::Visible);
            if (page_side_host_) {
                page_side_host_.Visibility(has_side_panel_ ? Visibility::Visible : Visibility::Collapsed);
            }
            player_border_.Height(player_height_);
            player_border_.Margin(Thickness{0, 2, 0, 0});
            player_border_.CornerRadius(CornerRadius{12, 12, 12, 12});
            player_border_.HorizontalAlignment(HorizontalAlignment::Stretch);
            player_border_.VerticalAlignment(VerticalAlignment::Stretch);
            if (player_element_) {
                player_element_.Height(player_height_);
                player_element_.HorizontalAlignment(HorizontalAlignment::Stretch);
                player_element_.VerticalAlignment(VerticalAlignment::Stretch);
            }
        }
        if (player_top_bar_) {
            player_top_bar_.Visibility(immersive ? Visibility::Visible : Visibility::Collapsed);
            // In the compact window the system caption buttons sit on top of the player's
            // top-right corner. Keep the title clear of the close button (we hide our own exit
            // button in compact mode so it does not stack on top of the window close button).
            player_top_bar_.Padding(compact_mode_ ? Thickness{10, 6, 56, 6} : Thickness{18, 8, 12, 8});
        }
        if (top_exit_button_) {
            if (compact_mode_) {
                top_exit_button_.Visibility(Visibility::Collapsed);
            } else {
                top_exit_button_.Visibility(Visibility::Visible);
                const char* label = fullscreen_mode_ ? "退出全屏" : "退出全窗口";
                top_exit_button_.Content(winrt::box_value(hs(label)));
            }
        }
        if (theater_button_) {
            ToolTipService::SetToolTip(theater_button_, winrt::box_value(hs(std::string(theater_mode_ ? "退出全窗口" : "全窗口"))));
        }
        if (mini_button_) {
            ToolTipService::SetToolTip(mini_button_, winrt::box_value(hs(std::string(compact_mode_ ? "退出小窗" : "小窗播放"))));
        }
        if (fullscreen_button_ && fullscreen_icon_) {
            fullscreen_icon_.Glyph(fullscreen_mode_ ? L"\uE73F" : L"\uE740");
        }
        if (settings_small_window_item_) {
            settings_small_window_item_.Text(hs(compact_mode_ ? "退出小窗" : "小窗播放"));
        }
        if (top_title_text_) {
            std::string display = (video_.chinese_title && !video_.chinese_title->empty()) ? *video_.chinese_title : video_.title;
            if (display.empty()) display = code_;
            top_title_text_.Text(hs(display.empty() ? "正在播放" : display));
        }
        update_responsive_controls_(root_.ActualWidth());
        update_player_chrome_visibility_();
    } catch (...) {
    }
}

void VideoView::enter_theater_() {
    if (theater_mode_) return;
    theater_mode_ = true;
    try {
        host().set_video_theater(true);
    } catch (...) {
        theater_mode_ = false;
        toast_("无法进入全窗口模式。");
        return;
    }
    if (fullscreen_mode_) {
        fullscreen_mode_ = false;
        theater_before_fullscreen_ = false;
        try {
            host().set_window_fullscreen(false);
        } catch (...) {
        }
    }
    if (compact_mode_) {
        compact_mode_ = false;
        fullscreen_before_compact_ = false;
        theater_before_compact_ = false;
        try {
            host().set_compact_overlay(false);
        } catch (...) {
        }
    }
    update_immersive_ui_();
    apply_layout_(root_.ActualWidth());
}

void VideoView::exit_theater_() {
    if (!theater_mode_) return;
    theater_mode_ = false;
    try {
        host().set_video_theater(false);
    } catch (...) {
    }
    update_immersive_ui_();
    apply_layout_(root_.ActualWidth());
}

void VideoView::enter_fullscreen_() {
    if (compact_mode_) exit_compact_();
    if (fullscreen_mode_) return;
    theater_before_fullscreen_ = theater_mode_;
    fullscreen_mode_ = true;
    try {
        host().set_window_fullscreen(true);
    } catch (...) {
        fullscreen_mode_ = false;
        toast_("无法进入全屏模式。");
        return;
    }
    if (theater_mode_) {
        theater_mode_ = false;
        try {
            host().set_video_theater(false);
        } catch (...) {
        }
    }
    update_immersive_ui_();
    apply_layout_(root_.ActualWidth());
}

void VideoView::exit_fullscreen_() {
    if (!fullscreen_mode_) return;
    const bool back_theater = theater_before_fullscreen_;
    theater_before_fullscreen_ = false;
    if (back_theater) {
        theater_mode_ = true;
        try {
            host().set_video_theater(true);
        } catch (...) {
            theater_mode_ = false;
        }
    }
    fullscreen_mode_ = false;
    try {
        host().set_window_fullscreen(false);
    } catch (...) {
    }
    update_immersive_ui_();
    apply_layout_(root_.ActualWidth());
}

void VideoView::enter_compact_() {
    if (compact_mode_) return;
    theater_before_compact_ = theater_mode_;
    fullscreen_before_compact_ = fullscreen_mode_;
    compact_mode_ = true;
    try {
        host().set_compact_overlay(true);
    } catch (...) {
        compact_mode_ = false;
        toast_("无法进入小窗模式。");
        return;
    }
    if (fullscreen_mode_) {
        fullscreen_mode_ = false;
        try {
            host().set_window_fullscreen(false);
        } catch (...) {
        }
    }
    if (theater_mode_) {
        theater_mode_ = false;
        try {
            host().set_video_theater(false);
        } catch (...) {
        }
    }
    update_immersive_ui_();
    apply_layout_(root_.ActualWidth());
}

void VideoView::exit_compact_() {
    if (!compact_mode_) return;
    const bool back_fullscreen = fullscreen_before_compact_;
    const bool back_theater = theater_before_compact_;
    fullscreen_before_compact_ = false;
    theater_before_compact_ = false;
    compact_mode_ = false;
    try {
        host().set_compact_overlay(false);
    } catch (...) {
    }
    if (back_fullscreen) {
        fullscreen_mode_ = true;
        try {
            host().set_window_fullscreen(true);
        } catch (...) {
            fullscreen_mode_ = false;
        }
    } else if (back_theater) {
        theater_mode_ = true;
        try {
            host().set_video_theater(true);
        } catch (...) {
            theater_mode_ = false;
        }
    }
    update_immersive_ui_();
    apply_layout_(root_.ActualWidth());
}

void VideoView::exit_current_mode_() {
    if (compact_mode_) {
        exit_compact_();
    } else if (fullscreen_mode_) {
        exit_fullscreen_();
    } else if (theater_mode_) {
        exit_theater_();
    }
}

// Begin a scrub gesture. Like Chromium, the video is paused for the duration of the drag and
// the new position is written to the player only once, on release; otherwise every thumb
// movement would issue another ranged request to the media server.
void VideoView::begin_progress_drag_() {
    if (slider_dragging_) return;
    slider_dragging_ = true;
    slider_seek_target_.reset();
    slider_resume_after_drag_ = false;
    // Only a player that is actually advancing is paused and resumed afterwards. A paused
    // video stays paused, and a source that is still opening/buffering is left alone so its
    // pending auto-play is not disturbed (there are no seeks during the drag either way).
    if (player_ && media_ready_ && is_playing_()) {
        try {
            player_.Pause();
            slider_resume_after_drag_ = true;
        } catch (...) {
            slider_resume_after_drag_ = false;
        }
    }
    update_transport_ui_();
}

// End a scrub gesture: seek once to the Slider's current value, then restore the play state
// that existed before the drag started (playing -> play from the new position, paused -> stay).
void VideoView::finish_progress_drag_(bool commit_seek) {
    if (!slider_dragging_) return;
    slider_dragging_ = false;
    const bool resume = slider_resume_after_drag_;
    slider_resume_after_drag_ = false;
    if (commit_seek && progress_slider_) {
        const double dur = current_duration_();
        if (dur > 0.0) {
            const double ratio = std::max(0.0, std::min(1.0, progress_slider_.Value()));
            const double target = ratio * dur;
            // PlaybackSession.Position is not applied synchronously. Remember the target so
            // the periodic refresh keeps showing it until the player's position catches up;
            // otherwise the thumb would fall back to the old progress during the seek.
            slider_seek_target_ = target;
            slider_seek_deadline_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(5000);
            seek_to_(target);
        }
    }
    if (resume) {
        try {
            if (player_) player_.Play();
        } catch (...) {
        }
    }
    update_transport_ui_();
}

void VideoView::update_transport_ui_() {
    if (!player_) return;
    try {
        bool playing = false;
        try {
            playing = player_.PlaybackSession().PlaybackState() == winrt::Windows::Media::Playback::MediaPlaybackState::Playing;
        } catch (...) {
        }
        if (play_icon_) play_icon_.Glyph(playing ? L"\uE769" : L"\uE768");
        const double pos = current_position_();
        const double dur = current_duration_();
        double display_pos = pos;
        if (slider_dragging_) {
            if (progress_slider_ && dur > 0.0) display_pos = progress_slider_.Value() * dur;
        } else if (slider_seek_target_ && dur > 0.0) {
            const double target = *slider_seek_target_;
            const double tolerance = std::max(0.75, std::min(2.0, dur * 0.002));
            if (std::abs(pos - target) <= tolerance ||
                std::chrono::steady_clock::now() >= slider_seek_deadline_) {
                slider_seek_target_.reset();
            } else {
                display_pos = std::max(0.0, std::min(dur, target));
            }
        }
        if (progress_slider_ && !slider_dragging_ && dur > 0.0) {
            const double ratio = std::max(0.0, std::min(1.0, display_pos / dur));
            suppress_progress_ = true;
            progress_slider_.Value(ratio);
            suppress_progress_ = false;
        }
        if (time_text_) {
            if (dur > 0.0) {
                time_text_.Text(hs(format_duration(static_cast<int64_t>(std::max(0.0, display_pos))) + " / " +
                                   format_duration(static_cast<int64_t>(dur))));
            } else {
                time_text_.Text(hs("00:00 / 00:00"));
            }
        }
        if (stats_visible_) update_stats_text_();
    } catch (...) {
    }
    update_player_chrome_visibility_();
}

void VideoView::toggle_play_pause_() {
    if (!player_) return;
    // The play state is owned by the scrub gesture until the pointer is released.
    if (slider_dragging_) return;
    try {
        const bool playing = player_.PlaybackSession().PlaybackState() == winrt::Windows::Media::Playback::MediaPlaybackState::Playing;
        if (playing) player_.Pause(); else player_.Play();
    } catch (...) {
    }
    update_transport_ui_();
}

void VideoView::set_playback_rate_(double rate) {
    if (!(rate > 0.0) || rate > 8.0) return;
    playback_rate_ = rate;
    try {
        if (player_) player_.PlaybackSession().PlaybackRate(rate);
    } catch (...) {
    }
    sync_speed_ui_();
    toast_("播放倍速 " + rate_label(rate));
}

void VideoView::set_volume_(double value) {
    value = std::max(0.0, std::min(1.0, value));
    volume_ = value;
    try {
        if (player_) player_.Volume(value);
    } catch (...) {
    }
    if (value > 0.0 && muted_) {
        muted_ = false;
        try {
            if (player_) player_.IsMuted(false);
        } catch (...) {
        }
    }
    update_context_state_();
}

void VideoView::toggle_mute_() {
    muted_ = !muted_;
    try {
        if (player_) player_.IsMuted(muted_);
    } catch (...) {
    }
    update_context_state_();
}

void VideoView::set_picture_mode_(int mode) {
    if (mode < 0 || mode > 2) return;
    picture_mode_ = mode;
    try {
        if (player_element_) {
            player_element_.Stretch(mode == 0 ? winrt::Microsoft::UI::Xaml::Media::Stretch::Uniform
                                              : (mode == 1 ? winrt::Microsoft::UI::Xaml::Media::Stretch::UniformToFill
                                                           : winrt::Microsoft::UI::Xaml::Media::Stretch::Fill));
        }
    } catch (...) {
    }
    sync_picture_ui_();
}

void VideoView::toggle_stats_() {
    stats_visible_ = !stats_visible_;
    try {
        if (stats_backdrop_) stats_backdrop_.Visibility(stats_visible_ ? Visibility::Visible : Visibility::Collapsed);
    } catch (...) {
    }
    update_stats_text_();
    update_context_state_();
}

void VideoView::start_media_probe_(const std::string& url) {
    if (media_probe_) media_probe_->cancel();
    media_probe_.reset();
    const uint64_t generation = ++media_probe_generation_;
    media_probe_loading_ = true;
    media_probe_report_ = {};
    media_probe_error_.clear();
    update_stats_text_();

    std::weak_ptr<VideoView> weak = weak_from_this();
    media_probe_ = MediaInfoProbe::start(url, [weak, generation](MediaInfoReport report) {
        ui_post([weak, generation, report = std::move(report)]() mutable {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->apply_media_probe_(generation, std::move(report));
            }
        });
    });
}

void VideoView::stop_media_probe_() {
    if (media_probe_) media_probe_->cancel();
    media_probe_.reset();
    ++media_probe_generation_;
    media_probe_loading_ = false;
}

void VideoView::apply_media_probe_(uint64_t generation, MediaInfoReport report) {
    if (generation != media_probe_generation_) return;
    media_probe_loading_ = false;
    media_probe_report_ = {};
    media_probe_error_.clear();
    if (report.ok) {
        media_probe_report_ = std::move(report);
    } else {
        media_probe_error_ = report.error.empty() ? "未能解析该播放线路的媒体信息" : report.error;
    }
    update_stats_text_();
}

void VideoView::update_stats_text_() {
    if (!stats_text_) return;
    try {
        std::ostringstream os;
        bool playing = false;
        if (player_) {
            try {
                playing = player_.PlaybackSession().PlaybackState() == winrt::Windows::Media::Playback::MediaPlaybackState::Playing;
            } catch (...) {
            }
        }

        if (media_probe_loading_) {
            os << "\n正在后台解析当前播放线路的媒体信息…";
        } else if (!media_probe_error_.empty()) {
            os << "\n解析失败：" << media_probe_error_;
        } else if (!media_probe_report_.sections.empty()) {
            for (const auto& section : media_probe_report_.sections) {
                os << "\n";
                for (const auto& field : section.fields) {
                    os << "\n" << field.label << "：" << field.value;
                }
            }
        } else {
            os << "\n暂无媒体信息";
        }
        stats_text_.Text(hs(os.str()));
    } catch (...) {
    }
}

void VideoView::sync_speed_ui_() {
    try {
        if (speed_button_) speed_button_.Content(winrt::box_value(hs(rate_label(playback_rate_))));
        for (size_t i = 0; i < speed_menu_items_.size() && i < 7; ++i) {
            speed_menu_items_[i].IsChecked(std::abs(kSpeedOptions[i] - playback_rate_) < 0.001);
        }
        for (size_t i = 0; i < context_speed_items_.size() && i < 7; ++i) {
            context_speed_items_[i].IsChecked(std::abs(kSpeedOptions[i] - playback_rate_) < 0.001);
        }
        if (settings_speed_box_) {
            int nearest = 0;
            double best = 1.0e9;
            for (int i = 0; i < 7; ++i) {
                const double diff = std::abs(kSpeedOptions[i] - playback_rate_);
                if (diff < best) {
                    best = diff;
                    nearest = i;
                }
            }
            suppress_speed_ = true;
            settings_speed_box_.SelectedIndex(nearest);
            suppress_speed_ = false;
        }
    } catch (...) {
    }
}

void VideoView::sync_picture_ui_() {
    try {
        for (size_t i = 0; i < context_picture_items_.size() && i < 3; ++i) {
            context_picture_items_[i].IsChecked(static_cast<int>(i) == picture_mode_);
        }
        if (settings_picture_box_) {
            suppress_picture_ = true;
            settings_picture_box_.SelectedIndex(picture_mode_);
            suppress_picture_ = false;
        }
    } catch (...) {
    }
}

void VideoView::update_context_state_() {
    try {
        if (stats_menu_item_) {
            stats_menu_item_.IsChecked(stats_visible_);
            stats_menu_item_.Text(hs(stats_visible_ ? "隐藏统计信息" : "显示统计信息"));
        }
        if (mute_menu_item_) {
            mute_menu_item_.IsChecked(muted_);
            mute_menu_item_.Text(hs(muted_ ? "取消静音" : "静音"));
        }
        if (settings_stats_check_) settings_stats_check_.IsChecked(stats_visible_);
        if (settings_small_window_item_) {
            settings_small_window_item_.Text(hs(compact_mode_ ? "退出小窗" : "小窗播放"));
        }
        if (volume_icon_) volume_icon_.Glyph(muted_ ? L"\uE74F" : L"\uE767");
        if (volume_mute_button_) {
            volume_mute_button_.Content(winrt::box_value(hs(muted_ ? "取消静音" : "静音")));
        }
        if (volume_value_text_) {
            volume_value_text_.Text(hs(std::to_string(static_cast<int>(std::lround(volume_ * 100.0))) + "%"));
        }
        if (volume_slider_) {
            suppress_volume_ = true;
            volume_slider_.Value(volume_ * 100.0);
            suppress_volume_ = false;
        }
        if (settings_volume_slider_) {
            suppress_settings_volume_ = true;
            settings_volume_slider_.Value(volume_ * 100.0);
            suppress_settings_volume_ = false;
        }
        if (settings_volume_label_) {
            settings_volume_label_.Text(hs(std::to_string(static_cast<int>(std::lround(volume_ * 100.0))) + "%"));
        }
    } catch (...) {
    }
}

void VideoView::build_context_menu_() {
    context_menu_ = MenuFlyout{};
    auto weak = weak_from_this();
    {
        MenuFlyoutItem item;
        item.Text(hs("截图保存"));
        item.Click([weak](IInspectable const&, RoutedEventArgs const&) {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->take_screenshot_();
            }
        });
        context_menu_.Items().Append(item);
    }
    {
        stats_menu_item_ = ToggleMenuFlyoutItem{};
        stats_menu_item_.Text(hs("显示统计信息"));
        stats_menu_item_.Click([weak](IInspectable const&, RoutedEventArgs const&) {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->toggle_stats_();
            }
        });
        context_menu_.Items().Append(stats_menu_item_);
    }
    {
        mute_menu_item_ = ToggleMenuFlyoutItem{};
        mute_menu_item_.Text(hs("静音"));
        mute_menu_item_.Click([weak](IInspectable const&, RoutedEventArgs const&) {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->toggle_mute_();
            }
        });
        context_menu_.Items().Append(mute_menu_item_);
    }
    {
        MenuFlyoutItem item;
        item.Text(hs("重新加载"));
        item.Click([weak](IInspectable const&, RoutedEventArgs const&) {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->reload_video_();
            }
        });
        context_menu_.Items().Append(item);
    }
    context_menu_.Items().Append(MenuFlyoutSeparator{});
    {
        MenuFlyoutItem item;
        item.Text(hs("复制视频地址"));
        item.Click([weak](IInspectable const&, RoutedEventArgs const&) {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->copy_watch_url_();
            }
        });
        context_menu_.Items().Append(item);
    }
    {
        MenuFlyoutItem item;
        item.Text(hs("复制播放直链"));
        item.Click([weak](IInspectable const&, RoutedEventArgs const&) {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->copy_source_link_();
            }
        });
        context_menu_.Items().Append(item);
    }
    context_menu_.Items().Append(MenuFlyoutSeparator{});
    {
        MenuFlyoutSubItem sub;
        sub.Text(hs("画面模式"));
        const wchar_t* names[] = {L"适应画面", L"填充裁切", L"拉伸铺满"};
        for (int i = 0; i < 3; ++i) {
            ToggleMenuFlyoutItem item;
            item.Text(hs(utf8(names[i])));
            item.Click([weak, i](IInspectable const&, RoutedEventArgs const&) {
                if (auto self = weak.lock()) {
                    if (self->alive_.load()) self->set_picture_mode_(i);
                }
            });
            context_picture_items_.push_back(item);
            sub.Items().Append(item);
        }
        context_menu_.Items().Append(sub);
    }
    {
        MenuFlyoutSubItem sub;
        sub.Text(hs("播放倍速"));
        for (double rate : kSpeedOptions) {
            ToggleMenuFlyoutItem item;
            item.Text(hs(rate_label(rate)));
            item.Click([weak, rate](IInspectable const&, RoutedEventArgs const&) {
                if (auto self = weak.lock()) {
                    if (self->alive_.load()) self->set_playback_rate_(rate);
                }
            });
            context_speed_items_.push_back(item);
            sub.Items().Append(item);
        }
        context_menu_.Items().Append(sub);
    }
    context_menu_.Items().Append(MenuFlyoutSeparator{});
    {
        MenuFlyoutItem item;
        item.Text(hs("视频设置…"));
        item.Click([weak](IInspectable const&, RoutedEventArgs const&) {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->open_settings_flyout_();
            }
        });
        context_menu_.Items().Append(item);
    }
}

void VideoView::build_settings_flyout_() {
    settings_flyout_ = Flyout{};
    StackPanel body;
    body.Width(330);
    body.Spacing(10.0);
    body.RequestedTheme(host().is_dark() ? ElementTheme::Dark : ElementTheme::Light);
    auto weak = weak_from_this();

    {
        Grid header;
        header.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
        header.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
        TextBlock title = text("视频设置", 17.0, true, false);
        header.Children().Append(title);
        TextBlock hint = meta_text("清晰度、画面与播放", 11.5);
        hint.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(hint, 1);
        header.Children().Append(hint);
        body.Children().Append(header);
    }
    auto make_row = [](const char* label, FrameworkElement const& control) {
        Grid row;
        row.ColumnSpacing(10.0);
        row.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
        row.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
        TextBlock l = text(label, 13.0, false, false);
        l.VerticalAlignment(VerticalAlignment::Center);
        row.Children().Append(l);
        control.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(control, 1);
        row.Children().Append(control);
        return row;
    };

    quality_box_ = ComboBox{};
    quality_box_.Width(165);
    quality_box_.HorizontalAlignment(HorizontalAlignment::Right);
    quality_box_.PlaceholderText(hs("清晰度"));
    quality_box_.SelectionChanged([weak](IInspectable const&, SelectionChangedEventArgs const&) {
        if (auto self = weak.lock()) {
            if (!self->alive_.load() || self->suppress_quality_ || !self->quality_box_) return;
            self->on_quality_changed_(self->quality_box_.SelectedIndex());
        }
    });
    body.Children().Append(make_row("清晰度", quality_box_));

    settings_picture_box_ = ComboBox{};
    settings_picture_box_.Width(165);
    settings_picture_box_.HorizontalAlignment(HorizontalAlignment::Right);
    settings_picture_box_.Items().Append(winrt::box_value(hs("适应画面")));
    settings_picture_box_.Items().Append(winrt::box_value(hs("填充裁切")));
    settings_picture_box_.Items().Append(winrt::box_value(hs("拉伸铺满")));
    settings_picture_box_.SelectedIndex(picture_mode_);
    settings_picture_box_.SelectionChanged([weak](IInspectable const&, SelectionChangedEventArgs const&) {
        if (auto self = weak.lock()) {
            if (!self->alive_.load() || self->suppress_picture_ || !self->settings_picture_box_) return;
            self->set_picture_mode_(self->settings_picture_box_.SelectedIndex());
        }
    });
    body.Children().Append(make_row("画面模式", settings_picture_box_));

    settings_speed_box_ = ComboBox{};
    settings_speed_box_.Width(165);
    settings_speed_box_.HorizontalAlignment(HorizontalAlignment::Right);
    for (double rate : kSpeedOptions) {
        settings_speed_box_.Items().Append(winrt::box_value(hs(rate_label(rate))));
    }
    settings_speed_box_.SelectedIndex(2);
    settings_speed_box_.SelectionChanged([weak](IInspectable const&, SelectionChangedEventArgs const&) {
        if (auto self = weak.lock()) {
            if (!self->alive_.load() || self->suppress_speed_ || !self->settings_speed_box_) return;
            const int idx = self->settings_speed_box_.SelectedIndex();
            if (idx >= 0 && idx < 7) self->set_playback_rate_(kSpeedOptions[idx]);
        }
    });
    body.Children().Append(make_row("播放倍速", settings_speed_box_));

    {
        StackPanel volume_row;
        volume_row.Orientation(Orientation::Horizontal);
        volume_row.Spacing(8.0);
        volume_row.VerticalAlignment(VerticalAlignment::Center);
        settings_volume_slider_ = Slider{};
        settings_volume_slider_.Minimum(0.0);
        settings_volume_slider_.Maximum(100.0);
        settings_volume_slider_.StepFrequency(1.0);
        settings_volume_slider_.Value(volume_ * 100.0);
        settings_volume_slider_.Width(140);
        settings_volume_slider_.IsThumbToolTipEnabled(false);
        settings_volume_slider_.ValueChanged([weak](IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::Primitives::RangeBaseValueChangedEventArgs const& args) {
            if (auto self = weak.lock()) {
                if (!self->alive_.load() || self->suppress_settings_volume_) return;
                self->set_volume_(args.NewValue() / 100.0);
            }
        });
        volume_row.Children().Append(settings_volume_slider_);
        settings_volume_label_ = text("80%", 12.5, false, false);
        settings_volume_label_.VerticalAlignment(VerticalAlignment::Center);
        settings_volume_label_.Width(38);
        settings_volume_label_.TextAlignment(TextAlignment::Right);
        volume_row.Children().Append(settings_volume_label_);
        body.Children().Append(make_row("音量", volume_row));
    }

    {
        settings_stats_check_ = CheckBox{};
        settings_stats_check_.Content(winrt::box_value(hs("显示统计信息")));
        settings_stats_check_.IsChecked(stats_visible_);
        settings_stats_check_.Click([weak](IInspectable const&, RoutedEventArgs const&) {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->toggle_stats_();
            }
        });
        body.Children().Append(settings_stats_check_);
    }

    {
        Grid actions;
        actions.ColumnSpacing(8.0);
        actions.RowSpacing(8.0);
        actions.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
        actions.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
        actions.RowDefinitions().Append(row_def(GridLength{0, GridUnitType::Auto}));
        actions.RowDefinitions().Append(row_def(GridLength{0, GridUnitType::Auto}));
        auto add_action = [&](std::string label, int row, int column, std::function<void(VideoView&)> fn) {
            Button b = button(std::move(label), false, 12.5);
            b.HorizontalAlignment(HorizontalAlignment::Stretch);
            on_click(b, [weak, fn = std::move(fn)]() {
                if (auto self = weak.lock()) {
                    if (self->alive_.load()) fn(*self);
                }
            });
            Grid::SetRow(b, row);
            Grid::SetColumn(b, column);
            actions.Children().Append(b);
        };
        add_action("截图保存", 0, 0, [](VideoView& v) { v.take_screenshot_(); });
        add_action("重新加载", 0, 1, [](VideoView& v) { v.reload_video_(); });
        add_action("复制视频地址", 1, 0, [](VideoView& v) { v.copy_watch_url_(); });
        add_action("复制播放直链", 1, 1, [](VideoView& v) { v.copy_source_link_(); });
        body.Children().Append(actions);
    }

    {
        Button done = button("完成", true, 12.5);
        done.HorizontalAlignment(HorizontalAlignment::Right);
        on_click(done, [weak]() {
            if (auto self = weak.lock()) {
                try {
                    if (self->settings_flyout_) self->settings_flyout_.Hide();
                } catch (...) {
                }
            }
        });
        body.Children().Append(done);
    }

    settings_flyout_.Content(body);
}

void VideoView::build_settings_menu_() {
    settings_menu_ = MenuFlyout{};
    auto weak = weak_from_this();

    {
        MenuFlyoutItem item;
        item.Text(hs("视频设置"));
        item.Click([weak](IInspectable const&, RoutedEventArgs const&) {
            // Defer opening the flyout until the menu has finished closing.
            ui_post([weak]() {
                if (auto self = weak.lock()) {
                    if (self->alive_.load()) self->open_settings_flyout_();
                }
            });
        });
        settings_menu_.Items().Append(item);
    }
    settings_menu_.Items().Append(MenuFlyoutSeparator{});

    settings_small_window_item_ = MenuFlyoutItem{};
    settings_small_window_item_.Text(hs(compact_mode_ ? "退出小窗" : "小窗播放"));
    settings_small_window_item_.Click([weak](IInspectable const&, RoutedEventArgs const&) {
        if (auto self = weak.lock()) {
            if (!self->alive_.load()) return;
            if (self->compact_mode_) self->exit_compact_(); else self->enter_compact_();
        }
    });
    settings_menu_.Items().Append(settings_small_window_item_);

    if (settings_button_) settings_button_.Flyout(settings_menu_);
}

void VideoView::open_settings_flyout_() {
    if (!settings_flyout_ || !settings_button_) return;
    try {
        if (settings_menu_) settings_menu_.Hide();
    } catch (...) {
    }
    try {
        settings_flyout_.ShowAt(settings_button_);
    } catch (...) {
    }
}

void VideoView::reload_video_() {
    if (!video_loaded_) return;
    toast_("正在重新加载视频…");
    retry_media_();
}

std::string VideoView::current_source_url_() const {
    const auto& sources = current_sources_();
    if (sources.empty()) return {};
    int idx = quality_index_ <= 0 ? 1 : quality_index_;
    if (idx > static_cast<int>(sources.size())) idx = static_cast<int>(sources.size());
    if (idx < 1) idx = 1;
    return sources[static_cast<size_t>(idx - 1)].link;
}

void VideoView::copy_to_clipboard_(const std::string& value, const std::string& done) {
    try {
        winrt::Windows::ApplicationModel::DataTransfer::DataPackage package;
        package.SetText(hs(value));
        winrt::Windows::ApplicationModel::DataTransfer::Clipboard::SetContent(package);
        try {
            winrt::Windows::ApplicationModel::DataTransfer::Clipboard::Flush();
        } catch (...) {
        }
        toast_(done);
    } catch (...) {
        toast_("复制失败，请重试。");
    }
}

void VideoView::copy_watch_url_() {
    std::string base = host().services().base_url();
    while (!base.empty() && base.back() == '/') base.pop_back();
    if (base.empty() || code_.empty()) {
        toast_("暂无可复制的视频地址。");
        return;
    }
    copy_to_clipboard_(base + "/watch?v=" + code_, "已复制视频地址。");
}

void VideoView::copy_source_link_() {
    std::string link = current_source_url_();
    if (link.empty()) {
        toast_("当前没有可复制的播放直链。");
        return;
    }
    copy_to_clipboard_(link, "已复制播放直链。");
}

void VideoView::take_screenshot_() {
    auto keep = weak_from_this().lock();
    if (!keep) return;
    if (!player_stage_ || !root_ || !root_.XamlRoot()) {
        toast_("截图失败：播放器尚未准备好。");
        return;
    }

    struct ShotState {
        winrt::Microsoft::UI::Xaml::Media::Imaging::RenderTargetBitmap rtb{nullptr};
        uint32_t width{0};
        uint32_t height{0};
        std::vector<uint8_t> pixels;
        winrt::Windows::Storage::Streams::InMemoryRandomAccessStream stream{nullptr};
        winrt::Windows::Graphics::Imaging::BitmapEncoder encoder{nullptr};
        std::vector<uint8_t> png;
    };
    auto st = std::make_shared<ShotState>();
    using winrt::Windows::Foundation::AsyncStatus;
    using winrt::Windows::Foundation::IAsyncAction;
    using winrt::Windows::Foundation::IAsyncOperation;
    using winrt::Windows::Storage::Streams::IBuffer;

    auto fail = [keep](const std::string& message) {
        ui_post([keep, message]() {
            if (keep->alive_.load()) keep->toast_(message);
        });
    };

    try {
        st->rtb = winrt::Microsoft::UI::Xaml::Media::Imaging::RenderTargetBitmap{};
        auto render = st->rtb.RenderAsync(player_stage_);
        render.Completed([keep, st, fail](IAsyncAction const&, AsyncStatus const& status) {
            ui_post([keep, st, status, fail]() {
                if (!keep->alive_.load()) return;
                try {
                    if (status != AsyncStatus::Completed) {
                        fail("截图失败：画面渲染未完成。");
                        return;
                    }
                    st->width = st->rtb.PixelWidth();
                    st->height = st->rtb.PixelHeight();
                    if (st->width == 0 || st->height == 0) {
                        fail("截图失败：画面尺寸为空。");
                        return;
                    }
                    auto pixels_op = st->rtb.GetPixelsAsync();
                    pixels_op.Completed([keep, st, fail](IAsyncOperation<IBuffer> const& op, AsyncStatus const& pixel_status) {
                        ui_post([keep, st, op, pixel_status, fail]() {
                            if (!keep->alive_.load()) return;
                            try {
                                if (pixel_status != AsyncStatus::Completed) {
                                    fail("截图失败：无法读取画面像素。");
                                    return;
                                }
                                auto buffer = op.GetResults();
                                st->pixels.resize(buffer.Length());
                                if (!st->pixels.empty()) {
                                    winrt::Windows::Storage::Streams::DataReader reader =
                                        winrt::Windows::Storage::Streams::DataReader::FromBuffer(buffer);
                                    reader.ReadBytes(st->pixels);
                                }
                                st->stream = winrt::Windows::Storage::Streams::InMemoryRandomAccessStream{};
                                auto enc_op = winrt::Windows::Graphics::Imaging::BitmapEncoder::CreateAsync(
                                    winrt::Windows::Graphics::Imaging::BitmapEncoder::PngEncoderId(), st->stream);
                                enc_op.Completed([keep, st, fail](IAsyncOperation<winrt::Windows::Graphics::Imaging::BitmapEncoder> const& eop, AsyncStatus const& enc_status) {
                                    ui_post([keep, st, eop, enc_status, fail]() {
                                        if (!keep->alive_.load()) return;
                                        try {
                                            if (enc_status != AsyncStatus::Completed) {
                                                fail("截图失败：无法创建图片编码器。");
                                                return;
                                            }
                                            st->encoder = eop.GetResults();
                                            st->encoder.SetPixelData(
                                                winrt::Windows::Graphics::Imaging::BitmapPixelFormat::Bgra8,
                                                winrt::Windows::Graphics::Imaging::BitmapAlphaMode::Premultiplied,
                                                st->width, st->height, 96.0, 96.0, st->pixels);
                                            auto flush = st->encoder.FlushAsync();
                                            flush.Completed([keep, st, fail](IAsyncAction const&, AsyncStatus const& flush_status) {
                                                ui_post([keep, st, flush_status, fail]() {
                                                    if (!keep->alive_.load()) return;
                                                    try {
                                                        if (flush_status != AsyncStatus::Completed) {
                                                            fail("截图失败：图片编码未完成。");
                                                            return;
                                                        }
                                                        st->stream.Seek(0);
                                                        const uint32_t size = static_cast<uint32_t>(st->stream.Size());
                                                        st->png.resize(size);
                                                        if (size == 0) {
                                                            fail("截图失败：图片为空。");
                                                            return;
                                                        }
                                                        winrt::Windows::Storage::Streams::DataReader out_reader(
                                                            st->stream.GetInputStreamAt(0));
                                                        auto read_op = out_reader.LoadAsync(size);
                                                        read_op.Completed([keep, st, out_reader, size, fail](
                                                            IAsyncOperation<uint32_t> const&, AsyncStatus const& read_status) mutable {
                                                            ui_post([keep, st, out_reader, size, read_status, fail]() mutable {
                                                                if (!keep->alive_.load()) return;
                                                                try {
                                                                    if (read_status != AsyncStatus::Completed) {
                                                                        fail("截图失败：无法读取图片数据。");
                                                                        return;
                                                                    }
                                                                    out_reader.ReadBytes(st->png);
                                                                    const std::filesystem::path dir =
                                                                        std::filesystem::path(wstr(host().services().data_dir())) / L"screenshots";
                                                                    std::error_code ec;
                                                                    std::filesystem::create_directories(dir, ec);
                                                                    SYSTEMTIME now{};
                                                                    GetLocalTime(&now);
                                                                    wchar_t name[96]{};
                                                                    std::swprintf(name, 96,
                                                                                  L"hanime_%04u%02u%02u_%02u%02u%02u_%03u.png",
                                                                                  now.wYear, now.wMonth, now.wDay, now.wHour,
                                                                                  now.wMinute, now.wSecond, now.wMilliseconds);
                                                                    const std::filesystem::path file = dir / name;
                                                                    std::ofstream out(file, std::ios::binary);
                                                                    out.write(reinterpret_cast<const char*>(st->png.data()),
                                                                              static_cast<std::streamsize>(st->png.size()));
                                                                    out.close();
                                                                    if (!out) {
                                                                        keep->toast_("截图保存失败。");
                                                                        return;
                                                                    }
                                                                    keep->toast_("截图已保存：" + utf8(file.wstring()));
                                                                } catch (const std::exception& e) {
                                                                    keep->toast_(std::string("截图失败：") + e.what());
                                                                } catch (...) {
                                                                    keep->toast_("截图失败，请重试。");
                                                                }
                                                            });
                                                        });
                                                    } catch (const std::exception& e) {
                                                        fail(std::string("截图失败：") + e.what());
                                                    } catch (...) {
                                                        fail("截图失败，请重试。");
                                                    }
                                                });
                                            });
                                        } catch (const std::exception& e) {
                                            fail(std::string("截图失败：") + e.what());
                                        } catch (...) {
                                            fail("截图失败，请重试。");
                                        }
                                    });
                                });
                            } catch (const std::exception& e) {
                                fail(std::string("截图失败：") + e.what());
                            } catch (...) {
                                fail("截图失败，请重试。");
                            }
                        });
                    });
                } catch (const std::exception& e) {
                    fail(std::string("截图失败：") + e.what());
                } catch (...) {
                    fail("截图失败，请重试。");
                }
            });
        });
    } catch (const std::exception& e) {
        toast_(std::string("截图失败：") + e.what());
    } catch (...) {
        toast_("截图失败，请重试。");
    }
}

void VideoView::show_media_loading_() {
    if (!media_overlay_) return;
    media_overlay_.Visibility(Visibility::Visible);
    if (media_overlay_loading_) media_overlay_loading_.Visibility(Visibility::Visible);
    if (media_overlay_error_) media_overlay_error_.Visibility(Visibility::Collapsed);
}

void VideoView::show_media_error_(const std::string& message) {
    if (!media_overlay_) return;
    media_overlay_.Visibility(Visibility::Visible);
    if (media_overlay_loading_) media_overlay_loading_.Visibility(Visibility::Collapsed);
    if (media_overlay_error_) media_overlay_error_.Visibility(Visibility::Visible);
    if (media_error_text_) media_error_text_.Text(hs(message));
}

void VideoView::hide_media_overlay_() {
    if (media_overlay_) media_overlay_.Visibility(Visibility::Collapsed);
}

void VideoView::ensure_timer_() {
    if (timer_) return;
    timer_ = winrt::Microsoft::UI::Xaml::DispatcherTimer{};
    timer_.Interval(TimeSpan{10000000LL});  // one second
    std::weak_ptr<VideoView> weak = weak_from_this();
    timer_.Tick([weak](IInspectable const&, IInspectable const&) {
        if (auto self = weak.lock()) {
            if (!self->alive_.load() || !self->media_ready_) return;
            self->update_transport_ui_();
            if (++self->timer_ticks_ >= 4) {
                self->timer_ticks_ = 0;
                self->save_progress_now_(false);
            }
        }
    });
    timer_.Start();
}

// ---------------------------------------------------------------------------------------------

void VideoView::setup_versions_() {
    versions_.clear();
    if (!video_.versions.empty()) {
        versions_ = video_.versions;
    } else {
        VideoVersion v;
        v.key = "default";
        v.title = video_.title;
        v.video_urls = video_.video_urls;
        versions_.push_back(std::move(v));
    }
    version_index_ = 0;
    if (versions_.size() > 1 && video_.current_version_key && !video_.current_version_key->empty()) {
        for (size_t i = 0; i < versions_.size(); ++i) {
            if (versions_[i].key == *video_.current_version_key) {
                version_index_ = static_cast<int>(i);
                break;
            }
        }
    }
    if (version_box_) {
        suppress_version_ = true;
        version_box_.Items().Clear();
        for (size_t i = 0; i < versions_.size(); ++i) {
            std::string label = versions_[i].title.empty() ? ("版本 " + std::to_string(i + 1)) : versions_[i].title;
            version_box_.Items().Append(winrt::box_value(hs(label)));
        }
        version_box_.SelectedIndex(version_index_);
        const bool has_version_choice = versions_.size() > 1;
        version_box_.IsEnabled(has_version_choice);
        // A single-version video has nothing to choose: hide both the caption and the box.
        version_box_.Visibility(has_version_choice ? Visibility::Visible : Visibility::Collapsed);
        if (version_label_) {
            version_label_.Visibility(has_version_choice ? Visibility::Visible : Visibility::Collapsed);
        }
        suppress_version_ = false;
    }
}

const std::vector<VideoSource>& VideoView::current_sources_() const {
    if (version_index_ >= 0 && static_cast<size_t>(version_index_) < versions_.size() &&
        !versions_[version_index_].video_urls.empty()) {
        return versions_[version_index_].video_urls;
    }
    return video_.video_urls;
}

int VideoView::choose_quality_(const std::vector<VideoSource>& sources) const {
    if (sources.empty()) return 0;
    const std::string want = ascii_lower(trim_copy(preferred_quality_));
    if (!want.empty() && want != "auto" && want != "自动") {
        for (size_t i = 0; i < sources.size(); ++i) {
            if (ascii_lower(sources[i].quality) == want) return static_cast<int>(i + 1);
        }
    }
    return 1;
}

void VideoView::populate_quality_box_() {
    if (!quality_box_) return;
    const auto& sources = current_sources_();
    suppress_quality_ = true;
    quality_box_.Items().Clear();
    quality_box_.Items().Append(winrt::box_value(hs("自动")));
    for (size_t i = 0; i < sources.size(); ++i) {
        std::string label = sources[i].quality.empty() ? ("线路 " + std::to_string(i + 1)) : sources[i].quality;
        quality_box_.Items().Append(winrt::box_value(hs(label)));
    }
    quality_index_ = choose_quality_(sources);
    if (quality_index_ >= static_cast<int>(sources.size()) + 1) quality_index_ = sources.empty() ? 0 : 1;
    quality_box_.SelectedIndex(quality_index_);
    quality_box_.IsEnabled(!sources.empty());
    suppress_quality_ = false;
}

void VideoView::ensure_player_() {
    if (player_) return;
    player_ = MediaPlayer{};
    player_.AutoPlay(true);
    player_element_.SetMediaPlayer(player_);
    try {
        player_.Volume(volume_);
        player_.IsMuted(muted_);
        player_.PlaybackSession().PlaybackRate(playback_rate_);
    } catch (...) {
    }
    std::weak_ptr<VideoView> weak = weak_from_this();
    player_.MediaOpened([weak](MediaPlayer const&, IInspectable const&) {
        ui_post([weak]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->on_media_opened_();
            }
        });
    });
    player_.MediaFailed([weak](MediaPlayer const&, MediaPlayerFailedEventArgs const& args) {
        std::string message;
        try {
            message = us(args.ErrorMessage());
        } catch (...) {
        }
        ui_post([weak, message]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->on_media_failed_(message);
            }
        });
    });
    player_.MediaEnded([weak](MediaPlayer const&, IInspectable const&) {
        ui_post([weak]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->on_media_ended_();
            }
        });
    });
    try {
        player_.PlaybackSession().PlaybackStateChanged([weak](auto const&, auto const&) {
            ui_post([weak]() {
                if (auto self = weak.lock()) {
                    if (self->alive_.load()) self->update_transport_ui_();
                }
            });
        });
    } catch (...) {
    }
}

void VideoView::start_source_(bool keep_position) {
    const auto& sources = current_sources_();
    if (sources.empty()) {
        stop_media_probe_();
        media_probe_report_ = {};
        media_probe_error_.clear();
        media_ready_ = false;
        show_media_error_("没有可用的播放线路，请稍后重试。");
        return;
    }
    int idx = quality_index_ <= 0 ? 1 : quality_index_;
    if (idx > static_cast<int>(sources.size())) idx = static_cast<int>(sources.size());
    if (idx < 1) idx = 1;
    const VideoSource& source = sources[static_cast<size_t>(idx - 1)];
    if (source.link.empty()) {
        stop_media_probe_();
        media_probe_report_ = {};
        media_probe_error_.clear();
        media_ready_ = false;
        show_media_error_("这个播放线路缺少地址，请切换清晰度后重试。");
        return;
    }

    double pos = keep_position ? current_position_() : 0.0;
    if (keep_position && pos > 0.0) pending_seek_ = pos;
    else pending_seek_.reset();
    slider_seek_target_.reset();

    try {
        ensure_player_();
    } catch (const std::exception& e) {
        show_media_error_(std::string("无法启动播放器：") + e.what());
        return;
    }
    media_ready_ = false;
    media_failed_ = false;
    media_duration_secs_ = 0.0;
    show_media_loading_();
    try {
        player_.Pause();
        player_.Source(nullptr);
    } catch (...) {
    }
    std::string url = source.link;
    try {
        url = host().media().proxify(source.link);
    } catch (...) {
    }
    start_media_probe_(url);
    try {
        player_.Source(MediaSource::CreateFromUri(Uri(hs(url))));
        player_.AutoPlay(true);
        player_.Play();
    } catch (const std::exception& e) {
        on_media_failed_(e.what());
    } catch (...) {
        on_media_failed_("MediaPlayer 无法创建播放源");
    }
}

void VideoView::retry_media_() {
    if (!video_loaded_) return;
    if (media_failed_ && failure_position_ > 0.0) pending_seek_ = failure_position_;
    start_source_(true);
}

void VideoView::on_media_opened_() {
    media_opened_once_ = true;
    media_ready_ = true;
    media_failed_ = false;
    try {
        media_duration_secs_ = ticks_to_seconds(player_.PlaybackSession().NaturalDuration());
    } catch (...) {
        media_duration_secs_ = 0.0;
    }
    if (pending_seek_ && *pending_seek_ > 0.0) {
        seek_to_(*pending_seek_);
        pending_seek_.reset();
    }
    try {
        player_.PlaybackSession().PlaybackRate(playback_rate_);
        player_.Volume(volume_);
        player_.IsMuted(muted_);
    } catch (...) {
    }
    hide_media_overlay_();
    ensure_timer_();
    update_transport_ui_();
    update_stats_text_();
    consider_resume_prompt_();
}

void VideoView::on_media_failed_(const std::string& technical) {
    media_ready_ = false;
    media_failed_ = true;
    try {
        failure_position_ = current_position_();
    } catch (...) {
        failure_position_ = 0.0;
    }
    std::string friendly = "视频加载失败，请检查网络后重试。";
    if (!technical.empty()) {
        friendly += "\n";
        friendly += technical.size() > 260 ? technical.substr(0, 260) + "…" : technical;
    }
    show_media_error_(friendly);
}

void VideoView::on_media_ended_() {
    save_progress_now_(true);
}

void VideoView::seek_to_(double seconds) {
    if (!player_ || !media_ready_) {
        pending_seek_ = seconds;
        return;
    }
    if (seconds < 0.0) seconds = 0.0;
    if (media_duration_secs_ > 0.0 && seconds > media_duration_secs_) seconds = media_duration_secs_;
    try {
        player_.PlaybackSession().Position(seconds_to_ticks(seconds));
    } catch (...) {
    }
}

double VideoView::current_position_() {
    if (!player_) return 0.0;
    try {
        return ticks_to_seconds(player_.PlaybackSession().Position());
    } catch (...) {
        return 0.0;
    }
}

double VideoView::current_duration_() {
    if (media_duration_secs_ > 0.0) return media_duration_secs_;
    if (!player_) return 0.0;
    try {
        double d = ticks_to_seconds(player_.PlaybackSession().NaturalDuration());
        if (d > 0.0) media_duration_secs_ = d;
        return media_duration_secs_;
    } catch (...) {
        return 0.0;
    }
}

void VideoView::on_version_changed_(int index) {
    if (suppress_version_) return;
    if (index < 0 || static_cast<size_t>(index) >= versions_.size() || index == version_index_) return;
    version_index_ = index;
    populate_quality_box_();
    if (download_picker_ && download_picker_.Visibility() == Visibility::Visible) {
        render_download_picker_();
    }
    start_source_(false);
}

void VideoView::on_quality_changed_(int index) {
    if (suppress_quality_) return;
    if (index < 0 || index == quality_index_) return;
    quality_index_ = index;
    start_source_(true);
}


}  // namespace hanime::ui
