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
void VideoView::show_detail_loading_() {
    if (!page_panel_) return;
    page_panel_.Children().Clear();
    if (page_side_host_) page_side_host_.Children().Clear();
    has_side_panel_ = false;
    if (page_side_host_) page_side_host_.Visibility(Visibility::Collapsed);
    if (page_side_col_) page_side_col_.Width(GridLength{0, GridUnitType::Pixel});
    if (page_layout_) page_layout_.ColumnSpacing(0.0);
    side_col_ = nullptr;
    side_list_ = nullptr;
    side_frame_ = nullptr;
    related_panel_ = nullptr;
    related_cards_.clear();
    picker_host_ = nullptr;
    StackPanel box;
    box.HorizontalAlignment(HorizontalAlignment::Center);
    box.Spacing(14);
    box.Margin(Thickness{0, 140, 0, 0});
    ProgressRing ring = spinner(34.0);
    ring.HorizontalAlignment(HorizontalAlignment::Center);
    box.Children().Append(ring);
    TextBlock label = text("正在加载视频…", 14.0, false, true);
    label.HorizontalAlignment(HorizontalAlignment::Center);
    box.Children().Append(label);
    page_panel_.Children().Append(box);
}

void VideoView::show_detail_error_(const std::string& message) {
    if (!page_panel_) return;
    auto const pal = palette();
    page_panel_.Children().Clear();
    if (page_side_host_) page_side_host_.Children().Clear();
    has_side_panel_ = false;
    if (page_side_host_) page_side_host_.Visibility(Visibility::Collapsed);
    if (page_side_col_) page_side_col_.Width(GridLength{0, GridUnitType::Pixel});
    if (page_layout_) page_layout_.ColumnSpacing(0.0);
    side_col_ = nullptr;
    side_list_ = nullptr;
    side_frame_ = nullptr;
    related_panel_ = nullptr;
    related_cards_.clear();
    picker_host_ = nullptr;
    StackPanel box;
    box.HorizontalAlignment(HorizontalAlignment::Center);
    box.MaxWidth(560);
    box.Spacing(12);
    box.Margin(Thickness{0, 120, 0, 0});
    FontIcon ic = icon(L"\uE783", 38.0, true);
    ic.HorizontalAlignment(HorizontalAlignment::Center);
    box.Children().Append(ic);
    TextBlock title = text("无法加载这个视频", 20.0, true, false);
    title.HorizontalAlignment(HorizontalAlignment::Center);
    box.Children().Append(title);
    TextBlock detail = wrapped(message.empty() ? "加载失败，请稍后重试。" : message, 14.0, false, true);
    detail.TextAlignment(TextAlignment::Center);
    detail.HorizontalAlignment(HorizontalAlignment::Center);
    detail.MaxWidth(520);
    box.Children().Append(detail);
    Button retry = button("重试", true, 13.5);
    retry.HorizontalAlignment(HorizontalAlignment::Center);
    std::weak_ptr<VideoView> weak = weak_from_this();
    on_click(retry, [weak]() {
        if (auto self = weak.lock()) {
            if (!self->alive_.load()) return;
            self->load_detail_();
        }
    });
    box.Children().Append(retry);
    page_panel_.Children().Append(box);
}

void VideoView::load_detail_() {
    if (!page_panel_) return;
    ++detail_gen_;
    detail_loading_ = true;
    detail_error_.clear();
    show_detail_loading_();

    const uint64_t gen = detail_gen_;
    AppServices* svc = &host().services();
    std::string code = code_;
    std::weak_ptr<VideoView> weak = weak_from_this();
    std::thread([weak, svc, code, gen]() {
        try {
            Settings settings;
            try {
                settings = svc->get_settings();
            } catch (...) {
            }
            HanimeVideo video = svc->get_video(code);
            ui_post([weak, gen, video = std::move(video), settings]() mutable {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load() || self->detail_gen_ != gen) return;
                    self->on_detail_loaded_(std::move(video), settings);
                }
            });
        } catch (const AppError& e) {
            std::string message = e.message();
            ui_post([weak, gen, message]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load() || self->detail_gen_ != gen) return;
                    self->on_detail_error_(message);
                }
            });
        } catch (const std::exception& e) {
            std::string message = e.what();
            ui_post([weak, gen, message]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load() || self->detail_gen_ != gen) return;
                    self->on_detail_error_(message);
                }
            });
        } catch (...) {
            ui_post([weak, gen]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load() || self->detail_gen_ != gen) return;
                    self->on_detail_error_("加载失败，请稍后重试。");
                }
            });
        }
    }).detach();
}

void VideoView::on_detail_error_(const std::string& message) {
    detail_loading_ = false;
    detail_error_ = message.empty() ? "加载失败，请稍后重试。" : message;
    show_detail_error_(detail_error_);
}

void VideoView::on_detail_loaded_(HanimeVideo v, Settings st) {
    video_ = std::move(v);
    video_loaded_ = true;
    detail_loading_ = false;
    detail_error_.clear();
    preferred_quality_ = st.preferred_quality;
    remember_progress_ = st.remember_progress;
    comment_csrf_.clear();
    comment_user_id_.clear();
    resume_seconds_ = 0.0;
    resume_decided_ = false;
    comments_loaded_ = false;
    comments_loading_ = false;
    comments_.clear();
    comments_error_.clear();
    comments_more_error_.clear();
    comments_has_more_ = false;
    comments_next_offset_.reset();
    comments_total_.reset();
    reactions_.clear();
    replies_cache_.clear();
    replies_error_.clear();
    expanded_.clear();
    setup_versions_();
    render_content_();
    load_comments_(true);
    start_source_(false);
}

void VideoView::load_local_state_() {
    AppServices* svc = &host().services();
    std::string code = code_;
    std::weak_ptr<VideoView> weak = weak_from_this();
    std::thread([weak, svc, code]() {
        bool remember = true;
        double saved = 0.0;
        try {
            Settings st = svc->get_settings();
            remember = st.remember_progress;
        } catch (...) {
        }
        if (remember) {
            try {
                std::vector<HistoryEntry> entries = svc->get_history();
                for (const auto& entry : entries) {
                    if (entry.video_code == code) {
                        saved = entry.position_secs;
                        break;
                    }
                }
            } catch (...) {
            }
        }
        ui_post([weak, remember, saved]() {
            if (auto self = weak.lock()) {
                if (!self->alive_.load()) return;
                self->remember_progress_ = remember;
                self->resume_seconds_ = saved;
                self->consider_resume_prompt_();
            }
        });
    }).detach();
}

void VideoView::consider_resume_prompt_() {
    if (!resume_prompt_) return;
    const bool show = video_loaded_ && remember_progress_ && !resume_decided_ && resume_seconds_ >= 5.0;
    resume_prompt_.Visibility(show ? Visibility::Visible : Visibility::Collapsed);
    if (show && resume_text_) {
        resume_text_.Text(hs("上次看到 " + format_duration(static_cast<int64_t>(resume_seconds_)) + "，要从那里继续吗？"));
    }
}

void VideoView::resume_choice_(int mode) {
    if (!video_loaded_) return;
    resume_decided_ = true;
    if (mode == 1) {
        pending_seek_ = resume_seconds_;
        if (media_ready_) {
            seek_to_(resume_seconds_);
            pending_seek_.reset();
        }
        toast_("将从上次的进度继续播放。");
    } else {
        resume_seconds_ = 0.0;
        pending_seek_.reset();
        if (media_ready_) seek_to_(0.0);
    }
    consider_resume_prompt_();
}

void VideoView::save_progress_now_(bool force) {
    if (!remember_progress_ || !video_loaded_ || code_.empty()) return;
    if (!media_ready_ || !player_) {
        if (!force) return;
    }
    double pos = current_position_();
    double dur = current_duration_();
    if (dur <= 0.0) dur = media_duration_secs_;
    if (!force && pos < 2.0) return;
    if (pos < 0.0) pos = 0.0;
    if (dur > 0.0 && pos > dur) pos = dur;
    HistoryInput input;
    input.video_code = code_;
    input.title = (video_.chinese_title && !video_.chinese_title->empty()) ? *video_.chinese_title : video_.title;
    input.cover_url = video_.cover_url;
    if (video_.artist && !video_.artist->name.empty()) input.artist = video_.artist->name;
    if (dur > 0.0) input.duration = format_duration(static_cast<int64_t>(dur));
    input.position_secs = pos;
    input.duration_secs = dur;
    AppServices* svc = &host().services();
    std::thread([svc, input]() {
        try {
            svc->save_history(input);
        } catch (...) {
        }
    }).detach();
}

// ---------------------------------------------------------------------------------------------
}  // namespace hanime::ui