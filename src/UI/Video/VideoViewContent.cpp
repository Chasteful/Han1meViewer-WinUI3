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
#include <winrt/Microsoft.UI.Xaml.Documents.h>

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
UIElement VideoView::build_controls_() {
    auto const pal = palette();
    StackPanel bar;
    bar.Orientation(Orientation::Horizontal);
    bar.Spacing(10);
    bar.VerticalAlignment(VerticalAlignment::Center);

    version_label_ = meta_text("版本", 12.5);
    bar.Children().Append(version_label_);
    version_box_ = ComboBox{};
    version_box_.MinWidth(170);
    version_box_.MaxWidth(300);
    version_box_.PlaceholderText(hs("选择版本"));
    std::weak_ptr<VideoView> weak = weak_from_this();
    version_box_.SelectionChanged([weak](IInspectable const& sender, SelectionChangedEventArgs const&) {
        if (auto self = weak.lock()) {
            if (!self->alive_.load()) return;
            self->on_version_changed_(sender.as<ComboBox>().SelectedIndex());
        }
    });
    bar.Children().Append(version_box_);

    Button reload = ghost_button("重新加载", 12.5);
    reload.Padding(Thickness{12, 6, 12, 6});
    on_click(reload, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->start_source_(true);
        }
    });
    bar.Children().Append(reload);

    TextBlock hint = meta_text("播放异常时可重新加载，或在视频设置中切换清晰度", 12.0);
    hint.VerticalAlignment(VerticalAlignment::Center);
    hint.Margin(Thickness{4, 0, 0, 0});
    bar.Children().Append(hint);
    return bar;
}

UIElement VideoView::build_actions_() {
    auto weak = weak_from_this();

    StackPanel actions;
    actions.Orientation(Orientation::Horizontal);
    actions.Spacing(6);
    actions.HorizontalAlignment(HorizontalAlignment::Right);
    actions.VerticalAlignment(VerticalAlignment::Center);

    favorite_button_ = make_rating_half(true, favorite_icon_, favorite_label_);
    winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(favorite_button_, hs("点赞"));
    on_click(favorite_button_, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->toggle_favorite_();
        }
    });

    dislike_button_ = make_rating_half(false, dislike_icon_, dislike_label_);
    winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(dislike_button_, hs("不喜欢"));
    on_click(dislike_button_, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->toggle_dislike_();
        }
    });

    // The two rating actions read as a single pill: like half | hairline | dislike half.
    StackPanel rating;
    rating.Orientation(Orientation::Horizontal);
    rating.Height(32);
    rating.VerticalAlignment(VerticalAlignment::Center);
    rating.Children().Append(favorite_button_);
    rating.Children().Append(make_rating_divider());
    rating.Children().Append(dislike_button_);
    actions.Children().Append(rating);

    watch_button_ = make_video_action_button(L"\uE823", "稍后观看", watch_icon_, watch_label_);
    on_click(watch_button_, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->toggle_watch_later_();
        }
    });
    actions.Children().Append(watch_button_);

    playlist_button_ = make_video_action_button(L"\uE8FD", "加入播放列表", playlist_icon_,
                                                playlist_label_);
    on_click(playlist_button_, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->toggle_playlist_picker_();
        }
    });
    actions.Children().Append(playlist_button_);

    download_button_ = make_video_action_button(L"\uE896", "下载", download_icon_, download_label_);
    on_click(download_button_, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->toggle_download_picker_();
        }
    });
    actions.Children().Append(download_button_);

    return actions;
}

UIElement VideoView::build_title_() {
    auto weak = weak_from_this();

    StackPanel outer;
    outer.Spacing(12);

    // Web layout: the original (site) title comes first; the localized title and the
    // description live in the info box below.
    std::string original = video_.title;
    if (original.empty()) {
        original = (video_.chinese_title && !video_.chinese_title->empty()) ? *video_.chinese_title : code_;
    }
    TextBlock title = heading(original, 26.0);
    title.TextWrapping(TextWrapping::Wrap);
    title.IsTextSelectionEnabled(true);
    outer.Children().Append(title);

    author_row_ = nullptr;
    author_names_ = nullptr;
    author_actions_ = nullptr;
    subscribe_button_ = nullptr;
    subscribe_label_ = nullptr;

    // Author line: avatar / name open the uploader's homepage, the genre below opens its search.
    // The uploader name comes first, followed by the subscribe pill; the remaining account
    // actions trail the row (and drop to a second row when narrow, where the subscribe pill
    // stays pinned to the right edge).
    if (video_.artist && !video_.artist->name.empty()) {
        const Artist& artist = *video_.artist;
        const std::string uid = artist.user_id.value_or("");
        const std::string genre = artist.genre.value_or("");

        Grid author_row;
        author_row.ColumnSpacing(10);
        author_row.RowSpacing(10);
        author_row.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
        author_row.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
        author_row.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
        author_row.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
        author_row.RowDefinitions().Append(row_def(GridLength{0, GridUnitType::Auto}));
        author_row.RowDefinitions().Append(row_def(GridLength{0, GridUnitType::Auto}));

        UIElement av = avatar_for(artist.avatar_url.value_or(""), artist.name, 38.0);
        if (!uid.empty()) {
            av.Tapped([weak, uid](IInspectable const&,
                                  winrt::Microsoft::UI::Xaml::Input::TappedRoutedEventArgs const&) {
                if (auto self = weak.lock()) {
                    if (self->alive_.load()) host().open_user(uid);
                }
            });
        }
        author_row.Children().Append(av);

        const bool can_subscribe = artist.subscribe_user_id && !artist.subscribe_user_id->empty() &&
                                   artist.subscribe_artist_id &&
                                   !artist.subscribe_artist_id->empty();
        if (can_subscribe) {
            Button subscribe{};
            subscribe.Background(brush(0xF1F1F1));
            subscribe.Foreground(brush(0x333333));
            subscribe.BorderThickness(Thickness{0, 0, 0, 0});
            subscribe.CornerRadius(CornerRadius{18, 18, 18, 18});
            subscribe.Padding(Thickness{16, 0, 16, 0});
            subscribe.MinWidth(0);
            subscribe.MinHeight(36);
            subscribe.HorizontalContentAlignment(HorizontalAlignment::Center);
            subscribe.VerticalContentAlignment(VerticalAlignment::Center);
            subscribe.HorizontalAlignment(HorizontalAlignment::Left);
            subscribe.VerticalAlignment(VerticalAlignment::Center);
            auto res = subscribe.Resources();
            res.Insert(box_value(L"ButtonBackgroundPointerOver"), brush(0xE4E4E4));
            res.Insert(box_value(L"ButtonBackgroundPressed"), brush(0xD8D8D8));
            res.Insert(box_value(L"ButtonBackgroundDisabled"), brush(0xF1F1F1));
            res.Insert(box_value(L"ButtonForegroundPointerOver"), brush(0x333333));
            res.Insert(box_value(L"ButtonForegroundPressed"), brush(0x333333));
            res.Insert(box_value(L"ButtonForegroundDisabled"), brush(0x999999));
            res.Insert(box_value(L"ButtonBorderBrushPointerOver"), brush(0xF1F1F1));
            res.Insert(box_value(L"ButtonBorderBrushPressed"), brush(0xF1F1F1));
            res.Insert(box_value(L"ButtonBorderBrushDisabled"), brush(0xF1F1F1));
            TextBlock label{};
            label.Text(hs("订阅"));
            label.FontSize(13.0);
            label.FontWeight(winrt::Windows::UI::Text::FontWeights::SemiBold());
            label.TextWrapping(TextWrapping::NoWrap);
            label.Foreground(brush(0x333333));
            label.VerticalAlignment(VerticalAlignment::Center);
            subscribe.Content(label);
            on_click(subscribe, [weak]() {
                if (auto self = weak.lock()) {
                    if (self->alive_.load()) self->toggle_subscribe_();
                }
            });
            Grid::SetColumn(subscribe, 2);
            author_row.Children().Append(subscribe);
            subscribe_button_ = subscribe;
            subscribe_label_ = label;
        }

        StackPanel names;
        names.Spacing(3);
        Button name_link = text_link_button(artist.name, 14.5, true, false);
        name_link.HorizontalAlignment(HorizontalAlignment::Stretch);
        if (TextBlock name_text = name_link.Content().try_as<TextBlock>()) {
            name_text.TextWrapping(TextWrapping::NoWrap);
            name_text.TextTrimming(TextTrimming::CharacterEllipsis);
        }
        on_click(name_link, [weak, uid, name = artist.name, genre]() {
            if (auto self = weak.lock()) {
                if (!self->alive_.load()) return;
                if (!uid.empty()) host().open_user(uid);
                else host().open_search_filtered(name, genre, "");
            }
        });
        names.Children().Append(name_link);
        if (!genre.empty()) {
            Button genre_link = text_link_button(genre, 12.5, false, true, true);
            on_click(genre_link, [weak, genre]() {
                if (auto self = weak.lock()) {
                    if (self->alive_.load()) host().open_search_filtered("", genre, "");
                }
            });
            names.Children().Append(genre_link);
        }
        Grid::SetColumn(names, 1);
        author_row.Children().Append(names);
        author_names_ = names;
        FrameworkElement actions = build_actions_().as<FrameworkElement>();
        Grid::SetColumn(actions, 3);
        author_row.Children().Append(actions);
        author_actions_ = actions;
        author_row_ = author_row;
        outer.Children().Append(author_row);
    } else {
        // No uploader: keep the actions available rather than hiding them with the author line.
        outer.Children().Append(build_actions_());
    }
    return outer;
}

namespace {

// TextBlock content is either a plain Text or a set of Runs (the rating caption uses Runs so
// the percentage and the count can be styled separately). Flatten both for width estimates.
std::string label_text(const TextBlock& label) {
    if (!label) return {};
    std::string text;
    auto inlines = label.Inlines();
    for (uint32_t i = 0; i < inlines.Size(); ++i) {
        if (auto run = inlines.GetAt(i).try_as<winrt::Microsoft::UI::Xaml::Documents::Run>()) {
            text += us(run.Text());
        }
    }
    if (text.empty()) text = us(label.Text());
    return text;
}

// Mirrors make_video_action_button: icon 14 + spacing 5 + horizontal padding 22. SemiBold
// glyphs run a little wider than the regular estimate, hence the extra margin.
double estimate_action_button_width(const TextBlock& label, double font_size) {
    return 14.0 + 5.0 + 22.0 + estimate_utf8_width(label_text(label), font_size) * 1.06 + 4.0;
}

}  // namespace

void VideoView::apply_title_layout_(bool narrow, double available_width) {
    if (!author_row_ || !author_actions_) return;
    try {
        // The action buttons stay on the author row while they fit; otherwise they drop to
        // their own line. The decision depends on the main column width, not just the page
        // breakpoint: with the series rail visible the column is narrower than the page.
        bool wrap_actions = narrow;
        if (!narrow) {
            const double rating_width =
                10.0 + 16.0 + 4.0 + estimate_utf8_width(label_text(favorite_label_), 12.0) * 1.06 +
                8.0 + 1.0 + 34.0;
            const double actions_width =
                rating_width + estimate_action_button_width(watch_label_, 12.5) +
                estimate_action_button_width(playlist_label_, 12.5) +
                estimate_action_button_width(download_label_, 12.5) + 6.0 * 3.0;

            double names_width = 0.0;
            double subscribe_width = 0.0;
            if (video_.artist) {
                const std::string& artist_name = video_.artist->name;
                const std::string genre = video_.artist->genre.value_or("");
                names_width = std::max(estimate_utf8_width(artist_name, 14.5),
                                       estimate_utf8_width(genre, 12.5));
                if (subscribe_button_) {
                    subscribe_width =
                        32.0 + estimate_utf8_width(label_text(subscribe_label_), 13.0) + 4.0;
                }
            }
            const double avatar_width = 38.0;
            const double row_spacing = 3.0 * 10.0;
            wrap_actions = avatar_width + row_spacing + names_width + subscribe_width +
                               actions_width + 12.0 >
                           available_width;
        }

        auto columns = author_row_.ColumnDefinitions();
        if (columns.Size() >= 4) {
            // Wide: the names size to their content so the subscribe pill sits directly beside
            // them; the star column (subscribe) absorbs the remaining space. Narrow: the names
            // take the star column and the subscribe pill (Auto) is pushed to the right edge.
            columns.GetAt(1).Width(GridLength{narrow ? 1.0 : 0.0,
                                              narrow ? GridUnitType::Star : GridUnitType::Auto});
            columns.GetAt(2).Width(GridLength{narrow ? 0.0 : 1.0,
                                              narrow ? GridUnitType::Auto : GridUnitType::Star});
        }
        if (subscribe_button_) {
            subscribe_button_.HorizontalAlignment(narrow ? HorizontalAlignment::Right
                                                         : HorizontalAlignment::Left);
        }
        if (wrap_actions) {
            Grid::SetRow(author_actions_, 1);
            Grid::SetColumn(author_actions_, 0);
            Grid::SetColumnSpan(author_actions_, 4);
            author_actions_.HorizontalAlignment(HorizontalAlignment::Left);
        } else {
            Grid::SetRow(author_actions_, 0);
            Grid::SetColumn(author_actions_, 3);
            Grid::SetColumnSpan(author_actions_, 1);
            author_actions_.HorizontalAlignment(HorizontalAlignment::Right);
        }
    } catch (...) {
    }
}

UIElement VideoView::build_playlist_picker_() {
    auto weak = weak_from_this();
    StackPanel inner;
    inner.Spacing(9);

    Grid head;
    head.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
    head.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
    TextBlock h = text("加入播放列表", 15.0, true, false);
    head.Children().Append(h);
    Button close = ghost_button("收起", 12.0);
    close.Padding(Thickness{8, 4, 8, 4});
    on_click(close, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->toggle_playlist_picker_();
        }
    });
    Grid::SetColumn(close, 1);
    head.Children().Append(close);
    inner.Children().Append(head);

    playlist_picker_body_ = StackPanel{};
    playlist_picker_body_.Spacing(6);
    playlist_picker_body_.Children().Append(meta_text("打开后会加载你的播放列表。", 12.5));
    inner.Children().Append(playlist_picker_body_);

    Grid create_row;
    create_row.ColumnSpacing(8);
    create_row.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
    create_row.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
    new_playlist_box_ = TextBox{};
    new_playlist_box_.PlaceholderText(hs("新播放列表名称"));
    new_playlist_box_.MaxWidth(320);
    Grid::SetColumn(new_playlist_box_, 0);
    create_row.Children().Append(new_playlist_box_);
    Button create = button("创建并加入", false, 12.5);
    create.Padding(Thickness{12, 6, 12, 6});
    on_click(create, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->create_playlist_and_add_();
        }
    });
    Grid::SetColumn(create, 1);
    create_row.Children().Append(create);
    inner.Children().Append(create_row);

    Border box = card(inner, 10.0, 14.0);
    return box;
}

UIElement VideoView::build_download_picker_() {
    auto weak = weak_from_this();
    StackPanel inner;
    inner.Spacing(9);

    Grid head;
    head.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
    head.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
    head.Children().Append(text("选择下载清晰度", 15.0, true, false));
    Button close = ghost_button("收起", 12.0);
    close.Padding(Thickness{8, 4, 8, 4});
    on_click(close, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->toggle_download_picker_();
        }
    });
    Grid::SetColumn(close, 1);
    head.Children().Append(close);
    inner.Children().Append(head);

    inner.Children().Append(meta_text("点击清晰度后立即开始下载，可在「下载」页查看进度。", 12.5));
    download_picker_body_ = StackPanel{};
    download_picker_body_.Spacing(8);
    inner.Children().Append(download_picker_body_);

    Border box = card(inner, 10.0, 14.0);
    return box;
}

void VideoView::toggle_download_picker_() {
    if (!download_picker_) return;
    const bool show = download_picker_.Visibility() != Visibility::Visible;
    download_picker_.Visibility(show ? Visibility::Visible : Visibility::Collapsed);
    update_picker_layout_();
    if (show) render_download_picker_();
}

void VideoView::render_download_picker_() {
    if (!download_picker_body_) return;
    download_picker_body_.Children().Clear();
    const auto& sources = current_sources_();
    if (sources.empty()) {
        download_picker_body_.Children().Append(meta_text("当前版本暂无可下载的清晰度。", 12.5));
        return;
    }
    std::weak_ptr<VideoView> weak = weak_from_this();
    StackPanel choices;
    choices.Orientation(Orientation::Horizontal);
    choices.Spacing(8);
    for (size_t i = 0; i < sources.size(); ++i) {
        const std::string label =
            sources[i].quality.empty() ? ("线路 " + std::to_string(i + 1)) : sources[i].quality;
        Button choice = button(label, false, 12.5);
        choice.MinWidth(88);
        const int index = static_cast<int>(i);
        on_click(choice, [weak, index]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->start_download_(index);
            }
        });
        choices.Children().Append(choice);
    }
    download_picker_body_.Children().Append(choices);
}

void VideoView::start_download_(int source_index) {
    if (!alive_.load() || !video_loaded_) return;
    if (version_index_ < 0 || static_cast<size_t>(version_index_) >= versions_.size()) {
        toast_("当前版本信息尚未准备好，请稍后重试。");
        return;
    }
    const auto& sources = current_sources_();
    if (source_index < 0 || static_cast<size_t>(source_index) >= sources.size()) {
        toast_("这个清晰度暂时不可用，请选择其他清晰度。");
        return;
    }
    const VideoSource& source = sources[static_cast<size_t>(source_index)];
    if (source.link.empty()) {
        toast_("这个清晰度缺少下载地址，请选择其他清晰度。");
        return;
    }

    const VideoVersion& version = versions_[static_cast<size_t>(version_index_)];
    const std::string version_key = version.key.empty() ? "default" : version.key;
    const std::string version_title = version.title;
    const std::string quality =
        source.quality.empty() ? "默认清晰度" : source.quality;
    const std::string display_title =
        (video_.chinese_title && !video_.chinese_title->empty()) ? *video_.chinese_title
                                                                : video_.title;

    AppServices& svc = host().services();
    try {
        // Downloads are keyed by video + version + quality: report an existing task rather than
        // restarting it. Finished / failed / paused tasks can be managed from the Downloads page.
        for (const auto& existing : svc.get_downloads()) {
            if (existing.video_code != code_ || existing.version_key != version_key ||
                existing.quality != quality) {
                continue;
            }
            if (existing.state == DownloadState::Completed) {
                toast_("这个清晰度已经下载完成，可在「下载」页打开。");
                return;
            }
            if (existing.state == DownloadState::Queued ||
                existing.state == DownloadState::Downloading) {
                toast_("这个清晰度已经在下载队列中，可在「下载」页查看进度。");
                return;
            }
            if (existing.state == DownloadState::Paused) {
                svc.resume_download(existing.id);
                toast_("已继续下载这个清晰度。");
                return;
            }
            // Failed downloads are restarted below by re-enqueueing the same request.
        }

        DownloadRequest request;
        request.video_code = code_;
        request.title = display_title.empty() ? code_ : display_title;
        request.cover_url = video_.cover_url;
        if (video_.artist && !video_.artist->name.empty()) request.artist = video_.artist->name;
        request.version_key = version_key;
        request.version_title = version_title;
        request.quality = quality;
        request.url = source.link;
        request.subtype = source.subtype;
        svc.enqueue_download(request);
        toast_("已开始下载：" + quality);
    } catch (const AppError& error) {
        toast_(error.message());
    } catch (const std::exception& error) {
        toast_(error.what());
    } catch (...) {
        toast_("无法开始下载，请稍后重试。");
    }
}

UIElement VideoView::build_side_() {
    auto weak = weak_from_this();
    side_col_ = Grid{};
    side_col_.Width(kVideoSideWidth);
    side_col_.HorizontalAlignment(HorizontalAlignment::Right);
    side_col_.VerticalAlignment(VerticalAlignment::Stretch);
    side_frame_ = nullptr;
    side_list_ = nullptr;
    has_side_panel_ = false;
    if (page_side_host_) {
        page_side_host_.Children().Clear();
        page_side_host_.Children().Append(side_col_);
    }

    // The side column only carries the series playlist: the author and work-info blocks moved
    // into the main column and related videos live in the "相关推荐" tab next to the comments.
    if (!video_.playlist || video_.playlist->video.empty()) {
        side_col_.Visibility(Visibility::Collapsed);
        return side_col_;
    }
    const Playlist& playlist = *video_.playlist;
    bool any_episode = false;
    for (const auto& item : playlist.video) {
        if (!item.video_code.empty()) {
            any_episode = true;
            break;
        }
    }
    if (!any_episode) {
        side_col_.Visibility(Visibility::Collapsed);
        return side_col_;
    }

    auto const pal = palette();
    Border frame;
    frame.Background(brush(pal.card));
    frame.BorderBrush(brush(pal.border));
    frame.BorderThickness(Thickness{1, 1, 1, 1});
    frame.CornerRadius(CornerRadius{12, 12, 12, 12});
    // No right padding: the ScrollViewer reaches the panel's right edge so its scrollbar is
    // docked to the panel, not to the edge of the episode cards. The header keeps its right
    // inset through its own margin below.
    frame.Padding(Thickness{12, 14, 0, 12});
    frame.HorizontalAlignment(HorizontalAlignment::Stretch);
    frame.VerticalAlignment(VerticalAlignment::Stretch);
    side_frame_ = frame;

    Grid layout;
    layout.RowDefinitions().Append(row_def(GridLength{0, GridUnitType::Auto}));
    layout.RowDefinitions().Append(row_def(GridLength{1, GridUnitType::Star}));

    StackPanel header;
    header.Spacing(4);
    header.Margin(Thickness{0, 0, 12, 9});

    const std::string list_name =
        (playlist.playlist_name && !playlist.playlist_name->empty()) ? *playlist.playlist_name
                                                                     : std::string("播放列表");
    std::string artist_name;
    std::optional<std::string> artist_id;
    if (video_.artist) {
        artist_name = video_.artist->name;
        if (video_.artist->user_id && !video_.artist->user_id->empty()) artist_id = video_.artist->user_id;
    }
    if (artist_name.empty()) artist_name = "未知作者";

    std::string title_label = playlist.title_label.value_or("");
    if (title_label == "社團") title_label = "社团";
    Grid title_row;
    title_row.ColumnSpacing(4.0);
    title_row.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
    title_row.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
    if (!title_label.empty()) {
        TextBlock label = text(title_label, 12.0, false, false);
        label.Foreground(brush(0xAAAAAA));
        label.VerticalAlignment(VerticalAlignment::Top);
        label.Margin(Thickness{0, 2, 0, 0});
        title_row.Children().Append(label);
    }
    Button title_link{nullptr};
    if (playlist.list_code && !playlist.list_code->empty()) {
        title_link = text_link_button(list_name, 15.0, true, false);
        on_click(title_link, [weak, code = *playlist.list_code, name = list_name]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) host().open_playlist(code, name);
            }
        });
    } else if (artist_id) {
        title_link = text_link_button(list_name, 15.0, true, false);
        on_click(title_link, [weak, id = *artist_id]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) host().open_user(id);
            }
        });
    }
    if (title_link) {
        title_link.HorizontalAlignment(HorizontalAlignment::Stretch);
        if (TextBlock title_text = title_link.Content().try_as<TextBlock>()) {
            title_text.MaxLines(2);
            title_text.TextTrimming(TextTrimming::CharacterEllipsis);
        }
        Grid::SetColumn(title_link, 1);
        title_row.Children().Append(title_link);
    } else {
        TextBlock list_label = wrapped(list_name, 15.0, true, false);
        list_label.MaxLines(2);
        list_label.TextTrimming(TextTrimming::CharacterEllipsis);
        Grid::SetColumn(list_label, 1);
        title_row.Children().Append(list_label);
    }
    header.Children().Append(title_row);

    StackPanel byline;
    byline.Orientation(Orientation::Horizontal);
    byline.Spacing(0);
    if (artist_id) {
        Button artist_link = text_link_button(artist_name, 13.0, false ,true , true);
        on_click(artist_link, [weak, id = *artist_id]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) host().open_user(id);
            }
        });
        byline.Children().Append(artist_link);
    } else {
        TextBlock artist_label = text(artist_name, 13.0, false, false);
        artist_label.VerticalAlignment(VerticalAlignment::Center);
        byline.Children().Append(artist_label);
    }
    TextBlock count_label =
        meta_text(" · " + std::to_string(playlist.video.size()) + " 部影片", 12.5);
    count_label.VerticalAlignment(VerticalAlignment::Center);
    byline.Children().Append(count_label);
    header.Children().Append(byline);
    layout.Children().Append(header);

    ScrollViewer list;
    list.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
    list.VerticalScrollMode(ScrollMode::Auto);
    list.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
    list.HorizontalScrollMode(ScrollMode::Disabled);
    list.HorizontalAlignment(HorizontalAlignment::Stretch);
    list.VerticalAlignment(VerticalAlignment::Stretch);
    ScrollViewer::SetIsVerticalScrollChainingEnabled(list, false);

    StackPanel episodes;
    episodes.Spacing(7.0);
    // The overlay scrollbar paints over the ScrollViewer's right edge; keep the cards out of
    // its way while the bar itself sits flush against the panel border.
    episodes.Margin(Thickness{0, 0, kSideListScrollbarGutter, 0});
    for (const auto& item : playlist.video) {
        if (item.video_code.empty()) continue;
        // The playing entry is marked only by the cover's "正在播放" overlay, not by a row
        // highlight.
        HanimeInfo entry = item;
        entry.is_playing = entry.video_code == code_;
        Button row = build_video_list_card(entry, kSideRowCoverWidth);
        on_click(row, [weak, target = item.video_code]() {
            if (auto self = weak.lock()) {
                if (!self->alive_.load()) return;
                if (target != self->code_) host().open_video(target);
            }
        });
        episodes.Children().Append(row);
    }
    list.Content(episodes);
    Grid::SetRow(list, 1);
    layout.Children().Append(list);
    frame.Child(layout);
    side_col_.Children().Append(frame);
    side_list_ = list;
    has_side_panel_ = true;
    return side_col_;
}

UIElement VideoView::build_narrow_playlist_() {
    narrow_playlist_panel_ = nullptr;
    narrow_playlist_body_ = nullptr;
    narrow_playlist_chevron_ = nullptr;
    narrow_playlist_expanded_ = true;
    if (!video_.playlist) return nullptr;
    const Playlist& playlist = *video_.playlist;
    bool any_episode = false;
    for (const auto& item : playlist.video) {
        if (!item.video_code.empty()) {
            any_episode = true;
            break;
        }
    }
    if (!any_episode) return nullptr;

    auto weak = weak_from_this();
    auto const pal = palette();
    const std::string list_name =
        (playlist.playlist_name && !playlist.playlist_name->empty()) ? *playlist.playlist_name
                                                                     : std::string("播放列表");
    std::string artist_name;
    std::optional<std::string> artist_id;
    if (video_.artist) {
        artist_name = video_.artist->name;
        if (video_.artist->user_id && !video_.artist->user_id->empty()) {
            artist_id = video_.artist->user_id;
        }
    }
    if (artist_name.empty()) artist_name = "未知作者";

    std::string title_label = playlist.title_label.value_or("");
    if (title_label == "社團") title_label = "社团";

    Border frame;
    frame.Background(brush(pal.card));
    frame.BorderBrush(brush(pal.border));
    frame.BorderThickness(Thickness{1, 1, 1, 1});
    frame.CornerRadius(CornerRadius{12, 12, 12, 12});
    frame.Padding(Thickness{14, 12, 14, 12});
    frame.HorizontalAlignment(HorizontalAlignment::Stretch);

    StackPanel body;
    body.Spacing(10.0);

    Grid header;
    header.ColumnSpacing(10.0);
    header.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
    header.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));

    StackPanel heading;
    heading.Spacing(4.0);

    Grid title_row;
    title_row.ColumnSpacing(4.0);
    title_row.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
    title_row.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
    if (!title_label.empty()) {
        TextBlock label = text(title_label, 12.0, false, false);
        label.Foreground(brush(0xAAAAAA));
        label.VerticalAlignment(VerticalAlignment::Top);
        label.Margin(Thickness{0, 2, 0, 0});
        title_row.Children().Append(label);
    }
    if (playlist.list_code && !playlist.list_code->empty()) {
        Button title_link = text_link_button(list_name, 15.0, true, false);
        on_click(title_link, [weak, code = *playlist.list_code, name = list_name]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) host().open_playlist(code, name);
            }
        });
        title_link.HorizontalAlignment(HorizontalAlignment::Stretch);
        if (TextBlock title_text = title_link.Content().try_as<TextBlock>()) {
            title_text.MaxLines(2);
            title_text.TextTrimming(TextTrimming::CharacterEllipsis);
        }
        Grid::SetColumn(title_link, 1);
        title_row.Children().Append(title_link);
    } else {
        TextBlock list_label = wrapped(list_name, 15.0, true, false);
        list_label.MaxLines(2);
        list_label.TextTrimming(TextTrimming::CharacterEllipsis);
        Grid::SetColumn(list_label, 1);
        title_row.Children().Append(list_label);
    }
    heading.Children().Append(title_row);

    StackPanel byline;
    byline.Orientation(Orientation::Horizontal);
    byline.Spacing(0);
    if (artist_id) {
        Button artist_link = text_link_button(artist_name, 13.0, false, true, true);
        on_click(artist_link, [weak, id = *artist_id]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) host().open_user(id);
            }
        });
        byline.Children().Append(artist_link);
    } else {
        TextBlock artist_label = text(artist_name, 13.0, false, false);
        artist_label.VerticalAlignment(VerticalAlignment::Center);
        byline.Children().Append(artist_label);
    }
    TextBlock count_label =
        meta_text(" · " + std::to_string(playlist.video.size()) + " 部影片", 12.5);
    count_label.VerticalAlignment(VerticalAlignment::Center);
    byline.Children().Append(count_label);
    heading.Children().Append(byline);
    Grid::SetColumn(heading, 0);
    header.Children().Append(heading);

    Button toggle = ghost_button("", 12.5);
    toggle.Padding(Thickness{8, 6, 8, 6});
    toggle.MinWidth(0);
    toggle.MinHeight(0);
    toggle.HorizontalAlignment(HorizontalAlignment::Right);
    toggle.VerticalAlignment(VerticalAlignment::Top);
    FontIcon chevron = icon(L"\uE70E", 12.0, true);
    toggle.Content(chevron);
    on_click(toggle, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->toggle_narrow_playlist_();
        }
    });
    Grid::SetColumn(toggle, 1);
    header.Children().Append(toggle);
    body.Children().Append(header);

    StackPanel episodes;
    episodes.Spacing(7.0);
    for (const auto& item : playlist.video) {
        if (item.video_code.empty()) continue;
        HanimeInfo entry = item;
        entry.is_playing = entry.video_code == code_;
        Button row = build_video_list_card(entry, kSideRowCoverWidth);
        on_click(row, [weak, target = item.video_code]() {
            if (auto self = weak.lock()) {
                if (!self->alive_.load()) return;
                if (target != self->code_) host().open_video(target);
            }
        });
        episodes.Children().Append(row);
    }
    narrow_playlist_body_ = episodes;
    body.Children().Append(episodes);
    
    frame.Child(body);
    narrow_playlist_panel_ = frame;
    narrow_playlist_chevron_ = chevron;
    return frame;
}

void VideoView::toggle_narrow_playlist_() {
    if (!narrow_playlist_body_) return;
    narrow_playlist_expanded_ = !narrow_playlist_expanded_;
    try {
        narrow_playlist_body_.Visibility(narrow_playlist_expanded_ ? Visibility::Visible
                                                                   : Visibility::Collapsed);
        if (narrow_playlist_chevron_) {
            narrow_playlist_chevron_.Glyph(narrow_playlist_expanded_ ? L"\uE70E" : L"\uE70D");
        }
    } catch (...) {
    }
}

UIElement VideoView::build_info_() {
    auto weak = weak_from_this();
    StackPanel inner;
    inner.Spacing(8.0);

    std::string meta;
    if (video_.views && !video_.views->empty()) meta += "观看次数：" + *video_.views;
    if (video_.upload_time && !video_.upload_time->empty()) {
        if (!meta.empty()) meta += "    ";
        meta += "发布日期：" + *video_.upload_time;
    }
    if (!meta.empty()) inner.Children().Append(meta_text(meta, 13.0));

    const std::string chinese =
        (video_.chinese_title && !video_.chinese_title->empty()) ? *video_.chinese_title : std::string();
    if (!chinese.empty() && chinese != video_.title) {
        TextBlock cn = wrapped(chinese, 17.0, true, false);
        cn.IsTextSelectionEnabled(true);
        inner.Children().Append(cn);
    }

    if (video_.introduction && !video_.introduction->empty()) {
        // Three naturally wrapped lines by default; clicking toggles the full, line-preserving text.
        intro_original_ = *video_.introduction;
        intro_body_ = wrapped(collapsed_introduction(intro_original_), 14.0, false, false);
        intro_body_.LineHeight(22.0);
        intro_body_.Foreground(brush(palette().text));
        intro_body_.TextWrapping(TextWrapping::Wrap);
        intro_body_.MaxLines(3);
        intro_body_.TextTrimming(TextTrimming::CharacterEllipsis);
        intro_expanded_ = false;
        ToolTipService::SetToolTip(intro_body_, winrt::box_value(hs("点击展开或收起简介")));
        intro_body_.Tapped([weak](IInspectable const&,
                                  winrt::Microsoft::UI::Xaml::Input::TappedRoutedEventArgs const&) {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->toggle_intro_();
            }
        });
        inner.Children().Append(intro_body_);
    }
    return card(inner, 12.0, 16.0);
}

UIElement VideoView::build_tags_() {
    auto const pal = palette();
    auto weak = weak_from_this();
    tags_grid_ = Grid{};
    tags_grid_.RowSpacing(8.0);
    tags_grid_.HorizontalAlignment(HorizontalAlignment::Left);
    tag_chips_.clear();
    for (const auto& tag : video_.tags) {
        if (tag.empty()) continue;
        const std::string label = "#" + tag;
        Button b;
        b.Content(winrt::box_value(hs(label)));
        b.FontSize(12.5);
        b.MinHeight(28);
        b.MinWidth(0);
        b.Padding(Thickness{10, 4, 10, 5});
        b.CornerRadius(CornerRadius{14, 14, 14, 14});
        b.BorderThickness(Thickness{1, 1, 1, 1});
        b.HorizontalAlignment(HorizontalAlignment::Left);
        b.VerticalAlignment(VerticalAlignment::Center);
        auto res = b.Resources();
        res.Insert(box_value(L"ButtonBackground"), brush(pal.chip));
        res.Insert(box_value(L"ButtonBackgroundPointerOver"), brush(pal.chip_hover));
        res.Insert(box_value(L"ButtonBackgroundPressed"), brush(pal.chip_pressed));
        res.Insert(box_value(L"ButtonBackgroundDisabled"), brush(pal.chip));
        res.Insert(box_value(L"ButtonForeground"), brush(pal.text));
        res.Insert(box_value(L"ButtonForegroundPointerOver"), brush(pal.text));
        res.Insert(box_value(L"ButtonForegroundPressed"), brush(pal.text));
        res.Insert(box_value(L"ButtonForegroundDisabled"), brush(pal.text_muted));
        res.Insert(box_value(L"ButtonBorderBrush"), brush(pal.border));
        res.Insert(box_value(L"ButtonBorderBrushPointerOver"), brush(pal.border));
        res.Insert(box_value(L"ButtonBorderBrushPressed"), brush(pal.border));
        res.Insert(box_value(L"ButtonBorderBrushDisabled"), brush(pal.border));
        // The default Button template cross-fades ContentPresenter.Background. Animating the
        // translucent chip colour to the opaque hover colour and back flashes the chip white,
        // so drop just this transition and let the state brushes change instantly.
        b.Loaded([](IInspectable const& sender, RoutedEventArgs const&) {
            const Button button = sender.as<Button>();
            if (VisualTreeHelper::GetChildrenCount(button) == 0) return;
            if (auto presenter =
                    VisualTreeHelper::GetChild(button, 0).try_as<ContentPresenter>()) {
                presenter.BackgroundTransition(nullptr);
            }
        });
        // Tags shown on the site include game and character names that are not in the
        // tag-filter option list, so search them as a keyword instead of a tag filter.
        on_click(b, [weak, tag]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) host().open_search(tag);
            }
        });
        const double w = estimate_utf8_width(label, 12.5) + 24.0;
        tag_chips_.emplace_back(b, w);
    }
    return tags_grid_;
}

void VideoView::layout_tags_(double available) {
    if (!tags_grid_ || tag_chips_.empty()) return;
    available = std::max(160.0, available);
    std::vector<std::vector<size_t>> rows;
    std::vector<size_t> cur;
    double used = 0.0;
    for (size_t i = 0; i < tag_chips_.size(); ++i) {
        const double w = std::min(tag_chips_[i].second, available);
        if (!cur.empty() && used + 8.0 + w > available + 0.5) {
            rows.push_back(cur);
            cur.clear();
            used = 0.0;
        }
        used = cur.empty() ? w : used + 8.0 + w;
        cur.push_back(i);
    }
    if (!cur.empty()) rows.push_back(cur);
    if (rows.empty()) return;

    // Detach the chips from the previous row panels before placing them again.
    for (uint32_t i = 0; i < tags_grid_.Children().Size(); ++i) {
        if (auto old_row = tags_grid_.Children().GetAt(i).try_as<StackPanel>()) {
            old_row.Children().Clear();
        }
    }
    tags_grid_.Children().Clear();
    tags_grid_.ColumnDefinitions().Clear();
    tags_grid_.RowDefinitions().Clear();
    tags_grid_.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
    // One Auto-width horizontal panel per row: chips keep their measured content width and a
    // consistent 8px gap, while the row only takes the height it actually needs.
    for (size_t r = 0; r < rows.size(); ++r) {
        tags_grid_.RowDefinitions().Append(row_def(GridLength{0, GridUnitType::Auto}));
        StackPanel row;
        row.Orientation(Orientation::Horizontal);
        row.Spacing(8.0);
        row.HorizontalAlignment(HorizontalAlignment::Left);
        for (const size_t chip_index : rows[r]) {
            Button chip_button = tag_chips_[chip_index].first;
            chip_button.HorizontalAlignment(HorizontalAlignment::Left);
            row.Children().Append(chip_button);
        }
        Grid::SetRow(row, static_cast<int>(r));
        tags_grid_.Children().Append(row);
    }
}

void VideoView::toggle_intro_() {
    if (!intro_body_) return;
    intro_expanded_ = !intro_expanded_;
    try {
        intro_body_.Text(hs(intro_expanded_ ? intro_original_ : collapsed_introduction(intro_original_)));
        intro_body_.Foreground(brush(palette().text));
        intro_body_.TextWrapping(TextWrapping::Wrap);
        intro_body_.MaxLines(intro_expanded_ ? 0 : 3);
        intro_body_.TextTrimming(intro_expanded_ ? TextTrimming::None : TextTrimming::CharacterEllipsis);
    } catch (...) {
    }
}

Grid VideoView::build_related_() {
    auto weak = weak_from_this();
    related_panel_ = Grid{};
    related_panel_.RowSpacing(kVideoCardGap);
    related_panel_.ColumnSpacing(kVideoCardGap);
    related_panel_.HorizontalAlignment(HorizontalAlignment::Stretch);
    related_cards_.clear();
    related_simplified_ = false;
    bool has_group_style = false;
    double group_target_width = kVideoCardTargetWidth;
    int shown = 0;
    for (const auto& source : video_.related_hanimes) {
        if (source.video_code.empty()) continue;
        HanimeInfo item = source;
        item.is_playing = item.video_code == code_;
        if (!has_group_style) {
            related_simplified_ = is_simplified_video_card(item);
            group_target_width = video_card_target_width(related_simplified_);
            has_group_style = true;
        }
        Button card = build_video_card(item, true, group_target_width, true).card;
        on_click(card, [weak, target = item.video_code]() {
            if (auto self = weak.lock()) {
                if (!self->alive_.load()) return;
                if (target != self->code_) host().open_video(target);
            }
        });
        related_panel_.Children().Append(card);
        related_cards_.push_back(card);
        if (++shown >= 24) break;
    }
    if (shown == 0) {
        related_panel_.Children().Append(meta_text("暂无相关推荐。", 13.0));
    }
    return related_panel_;
}

void VideoView::layout_related_(double main_width) {
    if (!related_panel_) return;
    try {
        related_panel_.ColumnDefinitions().Clear();
        related_panel_.RowDefinitions().Clear();
        if (related_cards_.empty()) return;
        const double available = std::max(160.0, main_width);
        const double target_width = video_card_target_width(related_simplified_);
        const int cols = std::clamp(
            static_cast<int>(std::floor((available + kVideoCardGap) /
                                        (target_width + kVideoCardGap))),
            1, related_simplified_ ? 10 : 8);
        const int rows = (static_cast<int>(related_cards_.size()) + cols - 1) / cols;
        for (int c = 0; c < cols; ++c) {
            related_panel_.ColumnDefinitions().Append(
                col_def(GridLength{1.0, GridUnitType::Star}));
        }
        for (int r = 0; r < rows; ++r) {
            related_panel_.RowDefinitions().Append(row_def(GridLength{0.0, GridUnitType::Auto}));
        }
        for (size_t i = 0; i < related_cards_.size(); ++i) {
            const int index = static_cast<int>(i);
            Grid::SetColumn(related_cards_[i], index % cols);
            Grid::SetRow(related_cards_[i], index / cols);
        }
    } catch (...) {
    }
}

void VideoView::set_info_tab_(bool related) {
    related_tab_active_ = related;
    try {
        if (comments_panel_) comments_panel_.Visibility(related ? Visibility::Collapsed : Visibility::Visible);
        if (related_panel_) related_panel_.Visibility(related ? Visibility::Visible : Visibility::Collapsed);
        // The tab widget owns its two text layers; flipping active cross-fades Regular to Bold
        // over 300 ms (see tab_text_button).
        set_tab_active(comments_tab_button_, !related);
        set_tab_active(related_tab_button_, related);
    } catch (...) {
    }
}

UIElement VideoView::build_body_() {
    auto weak = weak_from_this();
    // Everything here scrolls with page_scroll_. The series rail is a sibling of the
    // ScrollViewer in page_layout_, so it never shares this scrolling content.
    StackPanel main;
    main.Spacing(16.0);
    main.HorizontalAlignment(HorizontalAlignment::Stretch);

    // Keep the video full-width above the body. These controls stay in the main column
    // and keep their natural width whenever the docked series rail is hidden.
    StackPanel header;
    header.Spacing(10.0);
    header.Children().Append(build_title_());
    main.Children().Append(header);

    picker_host_ = StackPanel{};
    picker_host_.Spacing(10.0);
    playlist_picker_ = build_playlist_picker_().as<Border>();
    playlist_picker_.Visibility(Visibility::Collapsed);
    picker_host_.Children().Append(playlist_picker_);

    download_picker_ = build_download_picker_().as<Border>();
    download_picker_.Visibility(Visibility::Collapsed);
    picker_host_.Children().Append(download_picker_);
    main.Children().Append(picker_host_);

    // Work info box in the main column (web layout): views + release date, localized title
    // and the description, with no "作品介绍" heading. Tags are clickable search chips.
    main.Children().Append(build_info_());
    bool has_tags = false;
    for (const auto& tag : video_.tags) {
        if (!tag.empty()) {
            has_tags = true;
            break;
        }
    }
    if (has_tags) main.Children().Append(build_tags_());
    // Narrow layout replaces the right-hand series rail with a collapsible list below the tags.
    if (UIElement narrow = build_narrow_playlist_()) {
        narrow_playlist_panel_ = narrow.try_as<Border>();
        if (narrow_playlist_panel_) {
            narrow_playlist_panel_.Visibility(Visibility::Collapsed);
            main.Children().Append(narrow_playlist_panel_);
        }
    }

    // Main-column tabs: comments (default) and related recommendations.
    related_tab_active_ = false;
    comments_tab_button_ = tab_text_button("评论", true);
    related_tab_button_ = tab_text_button("相关推荐", false);
    on_click(comments_tab_button_, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->set_info_tab_(false);
        }
    });
    on_click(related_tab_button_, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->set_info_tab_(true);
        }
    });
    StackPanel tab_bar;
    tab_bar.Orientation(Orientation::Horizontal);
    tab_bar.Spacing(14.0);
    tab_bar.Children().Append(comments_tab_button_);
    tab_bar.Children().Append(related_tab_button_);

    comments_panel_ = build_comments_().as<StackPanel>();
    related_panel_ = build_related_();
    related_panel_.Visibility(Visibility::Collapsed);

    main.Children().Append(tab_bar);
    main.Children().Append(comments_panel_);
    main.Children().Append(related_panel_);

    return main;
}

void VideoView::render_content_() {
    if (!page_panel_) return;
    page_panel_.Children().Clear();
    if (page_side_host_) page_side_host_.Children().Clear();
    if (page_side_host_) page_side_host_.Visibility(Visibility::Collapsed);
    side_col_ = nullptr;
    side_list_ = nullptr;
    side_frame_ = nullptr;
    picker_host_ = nullptr;
    intro_body_ = nullptr;
    intro_original_.clear();
    intro_expanded_ = false;
    tags_grid_ = nullptr;
    tag_chips_.clear();
    subscribe_button_ = nullptr;
    subscribe_label_ = nullptr;
    author_row_ = nullptr;
    author_names_ = nullptr;
    author_actions_ = nullptr;
    narrow_playlist_panel_ = nullptr;
    narrow_playlist_body_ = nullptr;
    narrow_playlist_chevron_ = nullptr;
    narrow_playlist_expanded_ = true;
    favorite_button_ = nullptr;
    favorite_icon_ = nullptr;
    favorite_label_ = nullptr;
    dislike_button_ = nullptr;
    dislike_icon_ = nullptr;
    dislike_label_ = nullptr;
    watch_button_ = nullptr;
    watch_icon_ = nullptr;
    watch_label_ = nullptr;
    playlist_button_ = nullptr;
    playlist_icon_ = nullptr;
    playlist_label_ = nullptr;
    download_button_ = nullptr;
    download_icon_ = nullptr;
    download_label_ = nullptr;
    comments_tab_button_ = nullptr;
    related_tab_button_ = nullptr;
    comments_panel_ = nullptr;
    related_panel_ = nullptr;
    related_cards_.clear();
    related_tab_active_ = false;
    has_side_panel_ = false;
    if (page_side_col_) page_side_col_.Width(GridLength{0, GridUnitType::Pixel});
    if (page_layout_) page_layout_.ColumnSpacing(0.0);
    if (!video_loaded_) return;

    player_section_ = StackPanel{};
    player_section_.Spacing(10.0);
    resume_prompt_ = Border{};
    resume_prompt_.Background(brush(palette().surface_alt));
    resume_prompt_.BorderBrush(brush(palette().border));
    resume_prompt_.BorderThickness(Thickness{1, 1, 1, 1});
    resume_prompt_.CornerRadius(CornerRadius{10, 10, 10, 10});
    resume_prompt_.Padding(Thickness{14, 10, 14, 10});
    resume_prompt_.Visibility(Visibility::Collapsed);
    {
        Grid row;
        row.ColumnSpacing(10);
        row.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
        row.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
        row.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
        resume_text_ = wrapped("继续上次的播放进度？", 13.0, false, false);
        resume_text_.VerticalAlignment(VerticalAlignment::Center);
        row.Children().Append(resume_text_);
        auto weak = weak_from_this();
        Button cont = button("继续播放", true, 12.5);
        cont.Padding(Thickness{12, 6, 12, 6});
        on_click(cont, [weak]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->resume_choice_(1);
            }
        });
        Grid::SetColumn(cont, 1);
        row.Children().Append(cont);
        Button restart = ghost_button("从头播放", 12.5);
        restart.Padding(Thickness{12, 6, 12, 6});
        on_click(restart, [weak]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->resume_choice_(0);
            }
        });
        Grid::SetColumn(restart, 2);
        row.Children().Append(restart);
        resume_prompt_.Child(row);
    }
    player_section_.Children().Append(resume_prompt_);
    player_section_.Children().Append(player_border_);
    page_panel_.Children().Append(player_section_);

    populate_quality_box_();
    consider_resume_prompt_();
    page_panel_.Children().Append(build_body_());
    // Build the playlist into the page-level rail, outside the page ScrollViewer.
    build_side_();
    update_action_ui_();
    apply_layout_(root_.ActualWidth());
    consider_resume_prompt_();
}

// ---------------------------------------------------------------------------------------------
}  // namespace hanime::ui
