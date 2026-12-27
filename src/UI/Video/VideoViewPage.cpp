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
VideoView::VideoView(const std::string& video_code) : code_(video_code) {
    alive_.store(true);
}

void VideoView::Initialize() {
    // build_shell_ registers callbacks that hold weak_from_this(). Those must be created
    // after make_shared has assigned ownership, otherwise they expire immediately.
    build_shell_();
}

void VideoView::OnNavigatedTo() {
    if (started_) return;
    started_ = true;
    load_detail_();
    load_local_state_();
}

void VideoView::OnNavigatedFrom() {
    bool was_alive = alive_.exchange(false);
    if (!was_alive) return;

    save_progress_now_(true);

    // Leave any presentation mode before the page goes away; the host would otherwise keep the
    // window in theater/fullscreen/compact state after navigating to another page.
    if (theater_mode_ || fullscreen_mode_ || compact_mode_ || player_in_root_) {
        theater_mode_ = false;
        fullscreen_mode_ = false;
        compact_mode_ = false;
        theater_before_fullscreen_ = false;
        fullscreen_before_compact_ = false;
        theater_before_compact_ = false;
        try {
            host().set_compact_overlay(false);
        } catch (...) {
        }
        try {
            host().set_window_fullscreen(false);
        } catch (...) {
        }
        try {
            host().set_video_theater(false);
        } catch (...) {
        }
        try {
            if (player_in_root_ && root_ && player_section_) {
                if (root_.Children().Size() > 0) root_.Children().RemoveAtEnd();
                player_section_.Children().Append(player_border_);
            }
            player_in_root_ = false;
            if (page_scroll_) page_scroll_.Visibility(Visibility::Visible);
            if (page_side_host_) {
                page_side_host_.Visibility(has_side_panel_ ? Visibility::Visible : Visibility::Collapsed);
            }
        } catch (...) {
        }
    }
    if (tap_timer_) {
        try {
            tap_timer_.Stop();
        } catch (...) {
        }
        tap_timer_ = nullptr;
    }

    if (timer_) {
        try {
            timer_.Stop();
        } catch (...) {
        }
        timer_ = nullptr;
    }
    slider_dragging_ = false;
    slider_resume_after_drag_ = false;
    slider_seek_target_.reset();
    ++detail_gen_;
    ++comments_gen_;
    ++reaction_seq_;
    pending_seek_.reset();

    try {
        if (player_) {
            player_.Pause();
            player_.Source(nullptr);
        }
    } catch (...) {
    }
    try {
        if (player_element_) player_element_.SetMediaPlayer(nullptr);
    } catch (...) {
    }
    player_ = nullptr;
    media_ready_ = false;
    try {
        if (resume_prompt_) resume_prompt_.Visibility(Visibility::Collapsed);
        if (media_overlay_) media_overlay_.Visibility(Visibility::Collapsed);
    } catch (...) {
    }
    reactions_.clear();
    reaction_busy_.clear();
    reaction_token_.clear();
    replies_loading_.clear();
    reply_sending_.clear();
}

void VideoView::build_shell_() {
    auto const pal = palette();
    root_ = Grid{};
    root_.Background(brush(pal.bg));

    page_layout_ = Grid{};
    page_layout_.HorizontalAlignment(HorizontalAlignment::Center);
    page_layout_.VerticalAlignment(VerticalAlignment::Top);
    page_layout_.MaxWidth(kVideoMaxWidth);
    page_layout_.Width(1100.0);
    page_layout_.Margin(Thickness{0, 22, 0, 22});
    page_layout_.Padding(Thickness{0, 0, kVideoScrollGutter, 0});
    page_layout_.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
    page_side_col_ = col_def(GridLength{0, GridUnitType::Pixel});
    page_layout_.ColumnDefinitions().Append(page_side_col_);

    page_panel_ = StackPanel{};
    page_panel_.Spacing(18.0);
    page_panel_.Margin(Thickness{0, 0, 0, 22});
    page_panel_.HorizontalAlignment(HorizontalAlignment::Stretch);

    page_scroll_ = ScrollViewer{};
    page_scroll_.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
    page_scroll_.HorizontalScrollMode(ScrollMode::Disabled);
    page_scroll_.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
    page_scroll_.VerticalScrollMode(ScrollMode::Auto);
    page_scroll_.HorizontalAlignment(HorizontalAlignment::Stretch);
    page_scroll_.VerticalAlignment(VerticalAlignment::Stretch);
    Grid::SetColumn(page_panel_, 0);
    page_layout_.Children().Append(page_panel_);
    page_scroll_.Content(page_layout_);

    // The docked rail is a sibling of the ScrollViewer, not part of its content. It mirrors
    // page_layout_'s centered width and right gutter so the rail lines up with the reserved
    // column while the page scrollbar stays at the window edge.
    page_side_host_ = Grid{};
    page_side_host_.HorizontalAlignment(HorizontalAlignment::Center);
    page_side_host_.VerticalAlignment(VerticalAlignment::Stretch);
    page_side_host_.Width(1100.0);
    page_side_host_.MaxWidth(kVideoMaxWidth);
    page_side_host_.Margin(Thickness{0, 22, 0, 22});
    page_side_host_.Padding(Thickness{0, 0, kVideoScrollGutter, 0});

    root_.Children().Append(page_scroll_);
    root_.Children().Append(page_side_host_);

    build_player_ui_();

    std::weak_ptr<VideoView> weak = weak_from_this();
    root_.SizeChanged([weak](IInspectable const&, SizeChangedEventArgs const& args) {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->apply_layout_(args.NewSize().Width);
        }
    });
    show_detail_loading_();
}

void VideoView::build_player_ui_() {
    media_overlay_ = Grid{};
    media_overlay_.Background(brush(0x000000, 0.68));
    media_overlay_.Visibility(Visibility::Collapsed);

    media_overlay_loading_ = StackPanel{};
    media_overlay_loading_.HorizontalAlignment(HorizontalAlignment::Center);
    media_overlay_loading_.VerticalAlignment(VerticalAlignment::Center);
    media_overlay_loading_.Spacing(12);
    {
        ProgressRing ring = spinner(32.0);
        ring.HorizontalAlignment(HorizontalAlignment::Center);
        media_overlay_loading_.Children().Append(ring);
        TextBlock label = text("正在准备播放…", 14.0, false, false);
        label.Foreground(brush(0xFFFFFF, 0.92));
        label.HorizontalAlignment(HorizontalAlignment::Center);
        media_overlay_loading_.Children().Append(label);
    }
    media_overlay_.Children().Append(media_overlay_loading_);

    media_overlay_error_ = StackPanel{};
    media_overlay_error_.HorizontalAlignment(HorizontalAlignment::Center);
    media_overlay_error_.VerticalAlignment(VerticalAlignment::Center);
    media_overlay_error_.Spacing(10);
    media_overlay_error_.MaxWidth(560);
    media_overlay_error_.Visibility(Visibility::Collapsed);
    {
        TextBlock title = text("播放遇到问题", 16.0, true, false);
        title.Foreground(brush(0xFFFFFF, 0.96));
        title.HorizontalAlignment(HorizontalAlignment::Center);
        media_overlay_error_.Children().Append(title);

        media_error_text_ = wrapped("视频加载失败，请检查网络后重试。", 13.5);
        media_error_text_.Foreground(brush(0xFFFFFF, 0.86));
        media_error_text_.TextAlignment(TextAlignment::Center);
        media_error_text_.HorizontalAlignment(HorizontalAlignment::Center);
        media_error_text_.MaxWidth(520);
        media_overlay_error_.Children().Append(media_error_text_);

        media_retry_button_ = button("重试播放", true, 13.5);
        media_retry_button_.HorizontalAlignment(HorizontalAlignment::Center);
        std::weak_ptr<VideoView> weak = weak_from_this();
        on_click(media_retry_button_, [weak]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->retry_media_();
            }
        });
        media_overlay_error_.Children().Append(media_retry_button_);
    }
    media_overlay_.Children().Append(media_overlay_error_);

    player_element_ = MediaPlayerElement{};
    player_element_.AreTransportControlsEnabled(false);
    player_element_.AutoPlay(true);
    player_element_.Stretch(winrt::Microsoft::UI::Xaml::Media::Stretch::Uniform);
    player_element_.HorizontalAlignment(HorizontalAlignment::Stretch);
    player_element_.VerticalAlignment(VerticalAlignment::Stretch);

    player_stage_ = Grid{};
    player_stage_.Background(brush(0x000000));
    player_stage_.Children().Append(player_element_);

    std::weak_ptr<VideoView> weak = weak_from_this();

    // Transparent click layer over the video surface: single click (after a short delay so a
    // double click can cancel it) toggles playback; double click enters full screen.
    video_click_catcher_ = Border{};
    video_click_catcher_.Background(brush(0x000000, 0.01));
    video_click_catcher_.HorizontalAlignment(HorizontalAlignment::Stretch);
    video_click_catcher_.VerticalAlignment(VerticalAlignment::Stretch);
    video_click_catcher_.Tapped([weak](IInspectable const&, winrt::Microsoft::UI::Xaml::Input::TappedRoutedEventArgs const&) {
        if (auto self = weak.lock()) {
            if (!self->alive_.load()) return;
            if (!self->tap_timer_) {
                self->tap_timer_ = winrt::Microsoft::UI::Xaml::DispatcherTimer{};
                self->tap_timer_.Interval(TimeSpan{2200000LL});
                self->tap_timer_.Tick([weak](IInspectable const&, IInspectable const&) {
                    if (auto s = weak.lock()) {
                        if (s->tap_timer_) s->tap_timer_.Stop();
                        if (s->alive_.load()) s->toggle_play_pause_();
                    }
                });
            }
            self->tap_timer_.Stop();
            self->tap_timer_.Start();
        }
    });
    video_click_catcher_.DoubleTapped([weak](IInspectable const&, winrt::Microsoft::UI::Xaml::Input::DoubleTappedRoutedEventArgs const&) {
        if (auto self = weak.lock()) {
            if (!self->alive_.load()) return;
            if (self->tap_timer_) self->tap_timer_.Stop();
            self->enter_fullscreen_();
        }
    });
    player_stage_.Children().Append(video_click_catcher_);

    // Loading/error overlay sits above the click layer so its buttons stay clickable.
    player_stage_.Children().Append(media_overlay_);

    // Playback statistics (top-left, opt-in from settings or the context menu).
    stats_backdrop_ = Border{};
    stats_backdrop_.Background(brush(0x000000, 0.72));
    stats_backdrop_.CornerRadius(CornerRadius{6, 6, 6, 6});
    stats_backdrop_.Padding(Thickness{10, 8, 10, 8});
    stats_backdrop_.HorizontalAlignment(HorizontalAlignment::Left);
    stats_backdrop_.VerticalAlignment(VerticalAlignment::Top);
    stats_backdrop_.Margin(Thickness{14, 56, 0, 0});
    stats_backdrop_.Visibility(Visibility::Collapsed);
    stats_text_ = text("", 11.5, false, false);
    stats_text_.Foreground(brush(0xFFFFFF, 0.94));
    stats_text_.FontFamily(winrt::Microsoft::UI::Xaml::Media::FontFamily(L"Consolas"));
    stats_backdrop_.Child(stats_text_);
    player_stage_.Children().Append(stats_backdrop_);

    // Top bar shown in theater / fullscreen / compact mode.
    player_top_bar_ = Grid{};
    player_top_bar_.VerticalAlignment(VerticalAlignment::Top);
    player_top_bar_.Padding(Thickness{18, 8, 12, 8});
    player_top_bar_.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
    player_top_bar_.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
    {
        winrt::Microsoft::UI::Xaml::Media::LinearGradientBrush fade;
        fade.StartPoint(winrt::Windows::Foundation::Point{0.0f, 0.0f});
        fade.EndPoint(winrt::Windows::Foundation::Point{0.0f, 1.0f});
        GradientStop a;
        a.Color(color(0x000000, 0.66));
        a.Offset(0.0);
        GradientStop b;
        b.Color(color(0x000000, 0.0));
        b.Offset(1.0);
        fade.GradientStops().Append(a);
        fade.GradientStops().Append(b);
        player_top_bar_.Background(fade);
    }
    top_title_text_ = text("正在播放", 14.0, true, false);
    top_title_text_.Foreground(brush(0xFFFFFF));
    top_title_text_.VerticalAlignment(VerticalAlignment::Center);
    top_title_text_.TextTrimming(TextTrimming::CharacterEllipsis);
    top_title_text_.MaxLines(1);
    top_title_text_.Margin(Thickness{2, 0, 12, 0});
    player_top_bar_.Children().Append(top_title_text_);
    top_exit_button_ = overlay_text_button(L"退出全屏", L"退出全屏 / 全窗口");
    on_click(top_exit_button_, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->exit_current_mode_();
        }
    });
    Grid::SetColumn(top_exit_button_, 1);
    player_top_bar_.Children().Append(top_exit_button_);
    player_top_bar_.Visibility(Visibility::Collapsed);
    player_stage_.Children().Append(player_top_bar_);

    // Bottom transport bar.
    player_bottom_bar_ = Border{};
    player_bottom_bar_.VerticalAlignment(VerticalAlignment::Bottom);
    player_bottom_bar_.HorizontalAlignment(HorizontalAlignment::Stretch);
    player_bottom_bar_.Padding(Thickness{14, 26, 14, 8});
    {
        winrt::Microsoft::UI::Xaml::Media::LinearGradientBrush fade;
        fade.StartPoint(winrt::Windows::Foundation::Point{0.0f, 0.0f});
        fade.EndPoint(winrt::Windows::Foundation::Point{0.0f, 1.0f});
        GradientStop a;
        a.Color(color(0x000000, 0.0));
        a.Offset(0.0);
        GradientStop b;
        b.Color(color(0x000000, 0.88));
        b.Offset(1.0);
        fade.GradientStops().Append(a);
        fade.GradientStops().Append(b);
        player_bottom_bar_.Background(fade);
    }

    progress_slider_ = Slider{};
    progress_slider_.Minimum(0.0);
    progress_slider_.Maximum(1.0);
    progress_slider_.StepFrequency(0.001);
    progress_slider_.IsThumbToolTipEnabled(false);
    progress_slider_.Margin(Thickness{2, 0, 2, 0});
    progress_slider_.Height(24);
    progress_slider_.Loaded([slider = progress_slider_](IInspectable const&, RoutedEventArgs const&) {
        using winrt::Microsoft::UI::Xaml::Controls::Primitives::Thumb;
        auto find_thumb = [](auto&& self, winrt::Microsoft::UI::Xaml::DependencyObject const& node) -> Thumb {
            try {
                const int count = winrt::Microsoft::UI::Xaml::Media::VisualTreeHelper::GetChildrenCount(node);
                for (int i = 0; i < count; ++i) {
                    auto child = winrt::Microsoft::UI::Xaml::Media::VisualTreeHelper::GetChild(node, i);
                    if (auto thumb = child.try_as<Thumb>()) return thumb;
                    if (auto found = self(self, child)) return found;
                }
            } catch (...) {
            }
            return nullptr;
        };
        auto thumb = find_thumb(find_thumb, slider);
        if (!thumb) return;
        try {
            static const wchar_t kThumbTemplate[] = LR"XAML(
<ControlTemplate xmlns="http://schemas.microsoft.com/winfx/2006/xaml/presentation"
                 xmlns:x="http://schemas.microsoft.com/winfx/2006/xaml"
                 TargetType="Thumb">
    <Grid Background="Transparent">
        <VisualStateManager.VisualStateGroups>
            <VisualStateGroup x:Name="CommonStates">
                <VisualState x:Name="Normal">
                    <Storyboard>
                        <DoubleAnimation Storyboard.TargetName="SliderInnerThumb" Storyboard.TargetProperty="(UIElement.RenderTransform).(CompositeTransform.ScaleX)" To="0.86" Duration="0:0:0.1" />
                        <DoubleAnimation Storyboard.TargetName="SliderInnerThumb" Storyboard.TargetProperty="(UIElement.RenderTransform).(CompositeTransform.ScaleY)" To="0.86" Duration="0:0:0.1" />
                    </Storyboard>
                </VisualState>
                <VisualState x:Name="PointerOver">
                    <Storyboard>
                        <DoubleAnimation Storyboard.TargetName="SliderInnerThumb" Storyboard.TargetProperty="(UIElement.RenderTransform).(CompositeTransform.ScaleX)" To="1.167" Duration="0:0:0.1" />
                        <DoubleAnimation Storyboard.TargetName="SliderInnerThumb" Storyboard.TargetProperty="(UIElement.RenderTransform).(CompositeTransform.ScaleY)" To="1.167" Duration="0:0:0.1" />
                    </Storyboard>
                </VisualState>
                <VisualState x:Name="Pressed">
                    <Storyboard>
                        <DoubleAnimation Storyboard.TargetName="SliderInnerThumb" Storyboard.TargetProperty="(UIElement.RenderTransform).(CompositeTransform.ScaleX)" To="0.71" Duration="0:0:0.1" />
                        <DoubleAnimation Storyboard.TargetName="SliderInnerThumb" Storyboard.TargetProperty="(UIElement.RenderTransform).(CompositeTransform.ScaleY)" To="0.71" Duration="0:0:0.1" />
                    </Storyboard>
                </VisualState>
            </VisualStateGroup>
        </VisualStateManager.VisualStateGroups>
        <Border Background="{ThemeResource SliderOuterThumbBackground}" CornerRadius="11" />
        <Ellipse x:Name="SliderInnerThumb" Width="12" Height="12"
                 Fill="{TemplateBinding Background}" RenderTransformOrigin="0.5,0.5">
            <Ellipse.RenderTransform>
                <CompositeTransform />
            </Ellipse.RenderTransform>
        </Ellipse>
    </Grid>
</ControlTemplate>)XAML";
            thumb.Template(winrt::Microsoft::UI::Xaml::Markup::XamlReader::Load(winrt::hstring(kThumbTemplate)).as<ControlTemplate>());
            thumb.Width(22.0);
            thumb.Height(22.0);
        } catch (...) {
        }
    });
    progress_slider_.ValueChanged([weak](IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::Primitives::RangeBaseValueChangedEventArgs const& args) {
        if (auto self = weak.lock()) {
            if (!self->alive_.load() || self->suppress_progress_) return;
            const double dur = self->current_duration_();
            if (dur > 0.0) {
                const double ratio = std::max(0.0, std::min(1.0, args.NewValue()));
                if (self->time_text_) {
                    self->time_text_.Text(hs(format_duration(static_cast<int64_t>(ratio * dur)) + " / " +
                                             format_duration(static_cast<int64_t>(dur))));
                }
            }
        }
    });
    // The Slider's template is a Thumb that marks PointerPressed / PointerReleased as Handled
    // and captures the pointer, so handlers attached with += never see them (slider_dragging_
    // therefore stayed false: releasing never seeked, and the one-second refresh snapped the
    // thumb back to the old position). AddHandler(..., handledEventsToo = true) receives the
    // events even after the Slider's own class handling.
    progress_slider_.AddHandler(
        winrt::Microsoft::UI::Xaml::UIElement::PointerPressedEvent(),
        winrt::box_value(winrt::Microsoft::UI::Xaml::Input::PointerEventHandler{
            [weak](IInspectable const&, winrt::Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const&) {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->begin_progress_drag_();
                }
            }}),
        true);
    progress_slider_.AddHandler(
        winrt::Microsoft::UI::Xaml::UIElement::PointerReleasedEvent(),
        winrt::box_value(winrt::Microsoft::UI::Xaml::Input::PointerEventHandler{
            [weak](IInspectable const&, winrt::Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const&) {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load() || !self->slider_dragging_) return;
                    self->finish_progress_drag_(true);
                }
            }}),
        true);
    auto on_progress_drag_lost = [weak](IInspectable const&, winrt::Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const&) {
        if (auto self = weak.lock()) {
            if (!self->alive_.load() || !self->slider_dragging_) return;
            self->finish_progress_drag_(true);
        }
    };
    progress_slider_.AddHandler(winrt::Microsoft::UI::Xaml::UIElement::PointerCaptureLostEvent(),
                                winrt::box_value(winrt::Microsoft::UI::Xaml::Input::PointerEventHandler{on_progress_drag_lost}), true);
    progress_slider_.AddHandler(winrt::Microsoft::UI::Xaml::UIElement::PointerCanceledEvent(),
                                winrt::box_value(winrt::Microsoft::UI::Xaml::Input::PointerEventHandler{on_progress_drag_lost}), true);

    Grid bottom_root;
    // Leave a little air between the progress thumb and the transport buttons so the
    // thumb is never visually cut off by the row underneath.
    bottom_root.RowSpacing(4.0);
    bottom_root.RowDefinitions().Append(row_def(GridLength{0, GridUnitType::Auto}));
    bottom_root.RowDefinitions().Append(row_def(GridLength{0, GridUnitType::Auto}));
    bottom_root.Children().Append(progress_slider_);

    Grid control_row;
    control_row.ColumnSpacing(6.0);
    control_row.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
    control_row.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));

    StackPanel left;
    left.Orientation(Orientation::Horizontal);
    left.Spacing(2.0);
    left.VerticalAlignment(VerticalAlignment::Center);

    play_button_ = overlay_icon_button(L"\uE768", L"播放 / 暂停", &play_icon_, 19.0);
    on_click(play_button_, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->toggle_play_pause_();
        }
    });
    left.Children().Append(play_button_);

    skip_back_button_ = overlay_icon_button(L"\uE892", L"后退 10 秒", nullptr, 15.0);
    on_click(skip_back_button_, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->seek_to_(self->current_position_() - 10.0);
        }
    });
    left.Children().Append(skip_back_button_);

    skip_forward_button_ = overlay_icon_button(L"\uE893", L"前进 10 秒", nullptr, 15.0);
    on_click(skip_forward_button_, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->seek_to_(self->current_position_() + 10.0);
        }
    });
    left.Children().Append(skip_forward_button_);

    time_text_ = text("00:00 / 00:00", 12.0, false, false);
    time_text_.Foreground(brush(0xFFFFFF, 0.9));
    time_text_.VerticalAlignment(VerticalAlignment::Center);
    time_text_.Margin(Thickness{8, 0, 0, 0});
    left.Children().Append(time_text_);
    Grid::SetColumn(left, 0);
    control_row.Children().Append(left);

    StackPanel right;
    right.Orientation(Orientation::Horizontal);
    right.Spacing(2.0);
    right.VerticalAlignment(VerticalAlignment::Center);

    speed_button_ = overlay_text_button(wstr(rate_label(playback_rate_)), L"播放倍速");
    speed_button_.MinWidth(54);
    speed_flyout_ = MenuFlyout{};
    for (double rate : kSpeedOptions) {
        ToggleMenuFlyoutItem item;
        item.Text(hs(rate_label(rate)));
        item.Click([weak, rate](IInspectable const&, RoutedEventArgs const&) {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->set_playback_rate_(rate);
            }
        });
        speed_flyout_.Items().Append(item);
        speed_menu_items_.push_back(item);
    }
    speed_button_.Flyout(speed_flyout_);
    right.Children().Append(speed_button_);

    volume_button_ = overlay_icon_button(L"\uE767", L"音量", &volume_icon_, 17.0);
    right.Children().Append(volume_button_);

    // The volume control is a popup rather than an always-visible slider: clicking the
    // speaker icon opens a small panel with the slider and the mute toggle.
    volume_flyout_ = Flyout{};
    volume_flyout_.Placement(winrt::Microsoft::UI::Xaml::Controls::Primitives::FlyoutPlacementMode::Top);
    {
        StackPanel panel;
        panel.Width(228);
        panel.Spacing(6.0);
        panel.RequestedTheme(host().is_dark() ? ElementTheme::Dark : ElementTheme::Light);

        Grid caption_row;
        caption_row.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
        caption_row.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
        TextBlock caption = text("音量", 12.5, false, true);
        caption.VerticalAlignment(VerticalAlignment::Center);
        caption_row.Children().Append(caption);

        volume_mute_button_ = HyperlinkButton{};
        volume_mute_button_.Content(winrt::box_value(hs(muted_ ? "取消静音" : "静音")));
        volume_mute_button_.Padding(Thickness{4, 2, 4, 2});
        volume_mute_button_.MinWidth(0);
        volume_mute_button_.MinHeight(0);
        volume_mute_button_.FontSize(12.5);
        volume_mute_button_.Click([weak](IInspectable const&, RoutedEventArgs const&) {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->toggle_mute_();
            }
        });
        Grid::SetColumn(volume_mute_button_, 1);
        caption_row.Children().Append(volume_mute_button_);
        panel.Children().Append(caption_row);

        Grid volume_row;
        volume_row.ColumnSpacing(8.0);
        volume_row.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
        volume_row.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
        volume_slider_ = Slider{};
        volume_slider_.Minimum(0.0);
        volume_slider_.Maximum(100.0);
        volume_slider_.StepFrequency(1.0);
        volume_slider_.Value(volume_ * 100.0);
        volume_slider_.IsThumbToolTipEnabled(false);
        volume_slider_.HorizontalAlignment(HorizontalAlignment::Stretch);
        volume_slider_.ValueChanged([weak](IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::Primitives::RangeBaseValueChangedEventArgs const& args) {
            if (auto self = weak.lock()) {
                if (!self->alive_.load() || self->suppress_volume_) return;
                self->set_volume_(args.NewValue() / 100.0);
            }
        });
        volume_row.Children().Append(volume_slider_);
        volume_value_text_ = text("80%", 12.0, false, false);
        volume_value_text_.VerticalAlignment(VerticalAlignment::Center);
        volume_value_text_.Width(38);
        volume_value_text_.TextAlignment(TextAlignment::Right);
        Grid::SetColumn(volume_value_text_, 1);
        volume_row.Children().Append(volume_value_text_);
        panel.Children().Append(volume_row);

        volume_flyout_.Content(panel);
        volume_button_.Flyout(volume_flyout_);
    }

    settings_button_ = overlay_icon_button(L"\uE713", L"更多设置", nullptr, 17.0);
    right.Children().Append(settings_button_);

    mini_button_ = overlay_icon_button(L"\uE7C4", L"小窗播放", nullptr, 17.0);
    on_click(mini_button_, [weak]() {
        if (auto self = weak.lock()) {
            if (!self->alive_.load()) return;
            if (self->compact_mode_) self->exit_compact_(); else self->enter_compact_();
        }
    });
    right.Children().Append(mini_button_);

    theater_button_ = overlay_icon_button(L"\uE7F4", L"全窗口", nullptr, 17.0);
    on_click(theater_button_, [weak]() {
        if (auto self = weak.lock()) {
            if (!self->alive_.load()) return;
            if (self->theater_mode_) self->exit_theater_(); else self->enter_theater_();
        }
    });
    right.Children().Append(theater_button_);

    fullscreen_button_ = overlay_icon_button(L"\uE740", L"全屏", &fullscreen_icon_, 17.0);
    on_click(fullscreen_button_, [weak]() {
        if (auto self = weak.lock()) {
            if (!self->alive_.load()) return;
            if (self->fullscreen_mode_) self->exit_fullscreen_(); else self->enter_fullscreen_();
        }
    });
    right.Children().Append(fullscreen_button_);
    Grid::SetColumn(right, 1);
    control_row.Children().Append(right);

    Grid::SetRow(control_row, 1);
    bottom_root.Children().Append(control_row);
    player_bottom_bar_.Child(bottom_root);
    player_stage_.Children().Append(player_bottom_bar_);

    player_border_ = Border{};
    player_border_.Background(brush(0x000000));
    player_border_.CornerRadius(CornerRadius{12, 12, 12, 12});
    player_border_.HorizontalAlignment(HorizontalAlignment::Stretch);
    player_border_.Height(player_height_);
    player_border_.Child(player_stage_);
    player_border_.Margin(Thickness{0, 2, 0, 0});

    build_context_menu_();
    build_settings_flyout_();
    build_settings_menu_();
    if (context_menu_) player_stage_.ContextFlyout(context_menu_);
    // Auto-hide the transport/options bar while playing unless the pointer is over the video
    // (or one of the flyouts/menus opened from the bar is still open).
    player_stage_.PointerEntered([weak](IInspectable const&, winrt::Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const&) {
        if (auto self = weak.lock()) {
            if (!self->pointer_in_player_) {
                self->pointer_in_player_ = true;
                self->update_player_chrome_visibility_();
            }
        }
    });
    player_stage_.PointerMoved([weak](IInspectable const&, winrt::Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const&) {
        if (auto self = weak.lock()) {
            if (!self->pointer_in_player_) {
                self->pointer_in_player_ = true;
                self->update_player_chrome_visibility_();
            }
        }
    });
    player_stage_.PointerExited([weak](IInspectable const&, winrt::Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const&) {
        if (auto self = weak.lock()) {
            self->pointer_in_player_ = false;
            self->update_player_chrome_visibility_();
        }
    });
    track_player_popup_(speed_flyout_);
    track_player_popup_(volume_flyout_);
    track_player_popup_(settings_flyout_);
    track_player_popup_(settings_menu_);
    track_player_popup_(context_menu_);
    sync_speed_ui_();
    sync_picture_ui_();
    update_context_state_();
    update_player_chrome_visibility_();
    ensure_timer_();
}

void VideoView::apply_layout_(double width) {
    if (!root_) return;
    if (is_immersive_()) {
        update_responsive_controls_(width > 0.0 ? width : root_.ActualWidth());
        return;
    }
    const double root_width = root_.ActualWidth() > 0.0 ? root_.ActualWidth() : width;
    const double page_width =
        std::min(std::max(root_width - 2.0 * kVideoSideMargin, 300.0), kVideoMaxWidth);
    try {
        if (std::abs(page_layout_.Width() - page_width) > 1.0) page_layout_.Width(page_width);
        if (page_side_host_ && std::abs(page_side_host_.Width() - page_width) > 1.0) {
            page_side_host_.Width(page_width);
        }
    } catch (...) {
    }

    const bool show_side = has_side_panel_ && page_width >= kVideoSeriesMinPageWidth;
    try {
        if (page_side_col_) {
            page_side_col_.Width(GridLength{show_side ? kVideoSideWidth : 0.0, GridUnitType::Pixel});
        }
        if (page_layout_) page_layout_.ColumnSpacing(show_side ? kVideoRailGap : 0.0);
        if (side_col_) side_col_.Visibility(show_side ? Visibility::Visible : Visibility::Collapsed);
        if (page_side_host_) page_side_host_.Visibility(show_side ? Visibility::Visible : Visibility::Collapsed);
    } catch (...) {
    }
    const double main_width = std::max(
        200.0, page_width - kVideoScrollGutter -
                   (show_side ? kVideoSideWidth + kVideoRailGap : 0.0));

    double h = main_width * 9.0 / 16.0;
    h = std::max(220.0, std::min(640.0, h));
    if (std::abs(h - player_height_) > 1.0) {
        player_height_ = h;
        try {
            if (player_element_) player_element_.Height(h);
            if (player_border_) player_border_.Height(h);
        } catch (...) {
        }
    }
    if (tags_grid_ && !tag_chips_.empty()) layout_tags_(std::max(160.0, main_width - 2.0));
    layout_related_(main_width);
    update_picker_layout_();
    update_responsive_controls_(main_width);
}

// ---------------------------------------------------------------------------------------------
// ---------------------------------------------------------------------------------------------
// Factory
// ---------------------------------------------------------------------------------------------

std::shared_ptr<View> make_video_view(const std::string& video_code) {
    auto view = std::make_shared<VideoView>(video_code);
    view->Initialize();
    return view;
}
}  // namespace hanime::ui