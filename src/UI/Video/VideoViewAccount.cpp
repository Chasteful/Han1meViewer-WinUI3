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
void VideoView::update_picker_layout_() {
    if (!picker_host_ || !playlist_picker_ || !download_picker_) return;
    try {
        if (picker_host_.Children().Size() != 2) {
            picker_host_.Children().Clear();
            picker_host_.Children().Append(playlist_picker_);
            picker_host_.Children().Append(download_picker_);
        }
    } catch (...) {
    }
}

std::string VideoView::playlist_csrf_() const { return current_csrf_(); }

void VideoView::update_action_ui_() {
    try {
        if (subscribe_button_ && video_.artist) {
            const bool subscribed = video_.artist->is_subscribed;
            if (subscribe_label_) {
                subscribe_label_.Text(hs(subscribe_busy_ ? "处理中…" : (subscribed ? "已订阅" : "订阅")));
            }
            if (subscribe_icon_) subscribe_icon_.Glyph(subscribed ? L"\uE73E" : L"\uE716");
            paint_video_action(subscribe_button_, subscribe_icon_, subscribe_label_,
                               subscribed ? VideoActionTone::Tonal : VideoActionTone::Primary);
            subscribe_button_.IsEnabled(!subscribe_busy_);
        }
        if (favorite_button_) {
            std::string percent;
            std::string count;
            if (favorite_busy_) {
                percent = "处理中…";
            } else if (video_.like_percent) {
                percent = std::to_string(*video_.like_percent) + "%";
                if (video_.like_total && *video_.like_total > 0) {
                    count = "(" + std::to_string(*video_.like_total) + ")";
                }
            } else {
                percent = video_.is_fav ? "已点赞" : "点赞";
            }
            set_rating_caption(favorite_label_, percent, count);
            if (favorite_icon_) favorite_icon_.Data(thumb_geometry(true, video_.is_fav));
            paint_rating_half(favorite_button_, favorite_icon_, favorite_label_, true, video_.is_fav);
            favorite_button_.IsEnabled(!favorite_busy_ && !dislike_busy_);
        }
        if (dislike_button_) {
            if (dislike_icon_) dislike_icon_.Data(thumb_geometry(false, video_.is_unlike));
            paint_rating_half(dislike_button_, dislike_icon_, dislike_label_, false, video_.is_unlike);
            dislike_button_.IsEnabled(!dislike_busy_ && !favorite_busy_);
        }
        if (watch_button_) {
            if (watch_label_) {
                watch_label_.Text(hs(watch_busy_ ? "处理中…" : (video_.my_list.is_watch_later ? "已稍后观看" : "稍后观看")));
            }
            if (watch_icon_) watch_icon_.Glyph(L"\uE823");
            paint_video_action(watch_button_, watch_icon_, watch_label_, VideoActionTone::Neutral);
            watch_button_.IsEnabled(!watch_busy_);
        }
        if (playlist_button_) {
            if (playlist_label_) playlist_label_.Text(hs(playlist_busy_ ? "处理中…" : "加入播放列表"));
            if (playlist_icon_) playlist_icon_.Glyph(L"\uE8FD");
            paint_video_action(playlist_button_, playlist_icon_, playlist_label_, VideoActionTone::Neutral);
            playlist_button_.IsEnabled(!playlist_busy_);
        }
        if (download_button_) {
            if (download_label_) download_label_.Text(hs("下载"));
            if (download_icon_) download_icon_.Glyph(L"\uE896");
            paint_video_action(download_button_, download_icon_, download_label_, VideoActionTone::Neutral);
        }
    } catch (...) {
    }
}

void VideoView::toggle_subscribe_() {
    if (subscribe_busy_ || !video_.artist) return;
    const std::string uid = video_.artist->subscribe_user_id.value_or("");
    const std::string aid = video_.artist->subscribe_artist_id.value_or("");
    if (uid.empty() || aid.empty()) return;
    const std::string csrf = playlist_csrf_();
    if (csrf.empty()) {
        login_prompt_("请先登录后再订阅作者。");
        return;
    }
    const bool target = !video_.artist->is_subscribed;
    subscribe_busy_ = true;
    update_action_ui_();
    AppServices* svc = &host().services();
    auto weak = weak_from_this();
    std::thread([weak, svc, uid, aid, csrf, target]() {
        try {
            // Matches Android's NetworkRepo.subscribeArtist: POST `subscribe` with the CSRF
            // token and the uploader's hidden subscribe-user-id / subscribe-artist-id fields.
            svc->subscribe_artist(uid, aid, target, csrf);
            ui_post([weak, target]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->subscribe_busy_ = false;
                    if (self->video_.artist) self->video_.artist->is_subscribed = target;
                    self->update_action_ui_();
                    self->toast_(target ? "已订阅该用户。" : "已取消订阅。");
                }
            });
        } catch (const AppError& e) {
            std::string msg = e.message();
            std::string errcode = e.code();
            ui_post([weak, msg, errcode]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->subscribe_busy_ = false;
                    self->update_action_ui_();
                    if (errcode == "auth") self->login_prompt_(msg); else self->toast_(msg);
                }
            });
        } catch (const std::exception& e) {
            std::string msg = e.what();
            ui_post([weak, msg]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->subscribe_busy_ = false;
                    self->update_action_ui_();
                    self->toast_(msg);
                }
            });
        } catch (...) {
            ui_post([weak]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->subscribe_busy_ = false;
                    self->update_action_ui_();
                    self->toast_("操作失败，请稍后重试。");
                }
            });
        }
    }).detach();
}

void VideoView::toggle_favorite_() {
    if (favorite_busy_ || dislike_busy_) return;
    const std::string csrf = playlist_csrf_();
    if (csrf.empty()) {
        login_prompt_("请先登录后再收藏作品。");
        return;
    }
    // set_favorite takes the desired state; AppServices turns it into the current-state
    // like-status value that the site's toggle endpoint expects (as Desktop does).
    const bool target = !video_.is_fav;
    std::optional<std::string> uid;
    { const std::string u = current_user_id_(); if (!u.empty()) uid = u; }
    favorite_busy_ = true;
    update_action_ui_();
    AppServices* svc = &host().services();
    std::string code = code_;
    auto weak = weak_from_this();
    std::thread([weak, svc, code, csrf, uid, target]() {
        try {
            // Use the same dedicated favorite-form request as the Android and Desktop clients.
            // The rating form (rate_video) can report success without creating a favorite entry.
            svc->set_favorite(code, target, csrf, uid);
            ui_post([weak, target]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->favorite_busy_ = false;
                    self->apply_rate_transition_(true);
                    self->update_action_ui_();
                    self->toast_(target ? "已点赞并收藏。" : "已取消点赞，已从我的收藏移除。");
                }
            });
        } catch (const AppError& e) {
            std::string msg = e.message();
            std::string errcode = e.code();
            ui_post([weak, msg, errcode]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->favorite_busy_ = false;
                    self->update_action_ui_();
                    if (errcode == "auth") self->login_prompt_(msg); else self->toast_(msg);
                }
            });
        } catch (const std::exception& e) {
            std::string msg = e.what();
            ui_post([weak, msg]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->favorite_busy_ = false;
                    self->update_action_ui_();
                    self->toast_(msg);
                }
            });
        } catch (...) {
            ui_post([weak]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->favorite_busy_ = false;
                    self->update_action_ui_();
                    self->toast_("操作失败，请稍后重试。");
                }
            });
        }
    }).detach();
}

void VideoView::toggle_dislike_() {
    if (dislike_busy_ || favorite_busy_) return;
    const std::string csrf = playlist_csrf_();
    if (csrf.empty()) {
        login_prompt_("请先登录后再标记不喜欢。");
        return;
    }
    const bool target = !video_.is_unlike;
    const bool liked = video_.is_fav;
    const bool unliked = video_.is_unlike;
    const int64_t likes = video_.fav_times.value_or(0);
    const int64_t unlikes = video_.unlikes_count.value_or(0);
    std::optional<std::string> uid;
    { const std::string u = current_user_id_(); if (!u.empty()) uid = u; }
    dislike_busy_ = true;
    update_action_ui_();
    AppServices* svc = &host().services();
    std::string code = code_;
    auto weak = weak_from_this();
    std::thread([weak, svc, code, csrf, uid, target, liked, unliked, likes, unlikes]() {
        try {
            svc->rate_video(code, false, liked, unliked, likes, unlikes, csrf, uid);
            ui_post([weak, target]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->dislike_busy_ = false;
                    self->apply_rate_transition_(false);
                    self->update_action_ui_();
                    self->toast_(target ? "已标记为不喜欢。" : "已取消不喜欢。");
                }
            });
        } catch (const AppError& e) {
            std::string msg = e.message();
            std::string errcode = e.code();
            ui_post([weak, msg, errcode]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->dislike_busy_ = false;
                    self->update_action_ui_();
                    if (errcode == "auth") self->login_prompt_(msg); else self->toast_(msg);
                }
            });
        } catch (const std::exception& e) {
            std::string msg = e.what();
            ui_post([weak, msg]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->dislike_busy_ = false;
                    self->update_action_ui_();
                    self->toast_(msg);
                }
            });
        } catch (...) {
            ui_post([weak]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->dislike_busy_ = false;
                    self->update_action_ui_();
                    self->toast_("操作失败，请稍后重试。");
                }
            });
        }
    }).detach();
}

// Applies the same optimistic reaction transition as Android's VideoIntroductionViewModel so the
// button state and stored counts stay consistent with what the server writes on rateVideo.
void VideoView::apply_rate_transition_(bool positive) {
    bool liked = video_.is_fav;
    bool unliked = video_.is_unlike;
    int64_t likes = video_.fav_times.value_or(0);
    int64_t unlikes = video_.unlikes_count.value_or(0);
    if (positive && liked) {
        likes = std::max<int64_t>(likes - 1, 0);
        liked = false;
    } else if (positive) {
        likes += 1;
        if (unliked) {
            unlikes = std::max<int64_t>(unlikes - 1, 0);
            unliked = false;
        }
        liked = true;
    } else if (unliked) {
        unlikes = std::max<int64_t>(unlikes - 1, 0);
        unliked = false;
    } else {
        if (liked) {
            likes = std::max<int64_t>(likes - 1, 0);
            liked = false;
        }
        unlikes += 1;
        unliked = true;
    }
    video_.is_fav = liked;
    video_.is_unlike = unliked;
    video_.fav_times = likes;
    video_.unlikes_count = unlikes;
    video_.like_total = likes + unlikes;
    video_.like_percent = video_.like_total && *video_.like_total > 0
                              ? static_cast<int>(likes * 100 / *video_.like_total)
                              : 0;
}

void VideoView::toggle_watch_later_() {
    if (watch_busy_) return;
    const std::string csrf = playlist_csrf_();
    if (csrf.empty()) {
        login_prompt_("请先登录后再添加稍后观看。");
        return;
    }
    const bool target = !video_.my_list.is_watch_later;
    watch_busy_ = true;
    update_action_ui_();
    AppServices* svc = &host().services();
    std::string code = code_;
    auto weak = weak_from_this();
    std::thread([weak, svc, code, csrf, target]() {
        try {
            svc->set_my_list("save", code, target, csrf);
            ui_post([weak, target]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->watch_busy_ = false;
                    self->video_.my_list.is_watch_later = target;
                    self->update_action_ui_();
                    self->toast_(target ? "已添加到稍后观看。" : "已从稍后观看移除。");
                }
            });
        } catch (const AppError& e) {
            std::string msg = e.message();
            std::string errcode = e.code();
            ui_post([weak, msg, errcode]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->watch_busy_ = false;
                    self->update_action_ui_();
                    if (errcode == "auth") self->login_prompt_(msg); else self->toast_(msg);
                }
            });
        } catch (const std::exception& e) {
            std::string msg = e.what();
            ui_post([weak, msg]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->watch_busy_ = false;
                    self->update_action_ui_();
                    self->toast_(msg);
                }
            });
        } catch (...) {
            ui_post([weak]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->watch_busy_ = false;
                    self->update_action_ui_();
                    self->toast_("操作失败，请稍后重试。");
                }
            });
        }
    }).detach();
}

void VideoView::toggle_playlist_picker_() {
    if (!playlist_picker_) return;
    const bool show = playlist_picker_.Visibility() != Visibility::Visible;
    if (!show) {
        playlist_picker_.Visibility(Visibility::Collapsed);
        update_picker_layout_();
        return;
    }
    if (!comments_logged_in_()) {
        login_prompt_("请先登录后管理播放列表。");
        return;
    }
    playlist_picker_.Visibility(Visibility::Visible);
    update_picker_layout_();
    if (!playlists_loaded_ && !playlists_loading_) load_playlists_();
    else render_playlist_picker_();
}

void VideoView::load_playlists_() {
    const std::string csrf = playlist_csrf_();
    if (csrf.empty()) {
        playlists_loading_ = false;
        playlists_error_ = "请先登录后再管理播放列表。";
        render_playlist_picker_();
        return;
    }
    playlists_loading_ = true;
    playlists_error_.clear();
    render_playlist_picker_();
    AppServices* svc = &host().services();
    auto weak = weak_from_this();
    std::thread([weak, svc, csrf]() {
        try {
            PlaylistsResult res = svc->get_playlists(std::nullopt);
            ui_post([weak, res = std::move(res)]() mutable {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->playlists_loading_ = false;
                    self->playlists_loaded_ = true;
                    self->playlists_ = std::move(res);
                    if (self->playlists_.csrf_token && !self->playlists_.csrf_token->empty()) {
                        self->comment_csrf_ = *self->playlists_.csrf_token;
                    }
                    if (!self->pending_created_title_.empty()) {
                        for (const auto& p : self->playlists_.playlists) {
                            if (p.title == self->pending_created_title_) {
                                bool found = false;
                                for (auto& m : self->video_.my_list.my_list_info) {
                                    if (m.code == p.list_code) { m.is_selected = true; found = true; break; }
                                }
                                if (!found) {
                                    MyListInfo m;
                                    m.code = p.list_code;
                                    m.title = p.title;
                                    m.is_selected = true;
                                    self->video_.my_list.my_list_info.push_back(m);
                                }
                                break;
                            }
                        }
                        self->pending_created_title_.clear();
                    }
                    self->render_playlist_picker_();
                }
            });
        } catch (const AppError& e) {
            std::string msg = e.message();
            ui_post([weak, msg]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->playlists_loading_ = false;
                    self->playlists_error_ = msg;
                    self->render_playlist_picker_();
                }
            });
        } catch (const std::exception& e) {
            std::string msg = e.what();
            ui_post([weak, msg]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->playlists_loading_ = false;
                    self->playlists_error_ = msg;
                    self->render_playlist_picker_();
                }
            });
        } catch (...) {
            ui_post([weak]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->playlists_loading_ = false;
                    self->playlists_error_ = "加载播放列表失败，请稍后重试。";
                    self->render_playlist_picker_();
                }
            });
        }
    }).detach();
}

void VideoView::render_playlist_picker_() {
    if (!playlist_picker_body_) return;
    playlist_picker_body_.Children().Clear();
    auto weak = weak_from_this();

    if (playlists_loading_) {
        StackPanel row;
        row.Orientation(Orientation::Horizontal);
        row.Spacing(8);
        ProgressRing ring = spinner(18.0);
        ring.VerticalAlignment(VerticalAlignment::Center);
        row.Children().Append(ring);
        row.Children().Append(meta_text("正在加载播放列表…", 12.5));
        playlist_picker_body_.Children().Append(row);
        return;
    }
    if (!playlists_error_.empty()) {
        playlist_picker_body_.Children().Append(wrapped(playlists_error_, 12.5, false, true));
        Button retry = ghost_button("重试", 12.5);
        on_click(retry, [weak]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->load_playlists_();
            }
        });
        playlist_picker_body_.Children().Append(retry);
        return;
    }
    if (playlists_.playlists.empty()) {
        playlist_picker_body_.Children().Append(meta_text("还没有播放列表，在下方新建一个。", 12.5));
        return;
    }

    std::unordered_set<std::string> selected;
    for (const auto& m : video_.my_list.my_list_info) {
        if (m.is_selected) selected.insert(m.code);
    }
    for (const auto& p : playlists_.playlists) {
        Grid row;
        row.ColumnSpacing(8);
        row.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
        row.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
        StackPanel names;
        names.Spacing(2);
        TextBlock title = wrapped(p.title.empty() ? p.list_code : p.title, 13.0, true, false);
        title.TextTrimming(TextTrimming::CharacterEllipsis);
        title.MaxLines(1);
        names.Children().Append(title);
        names.Children().Append(meta_text("共 " + std::to_string(p.total) + " 个视频", 11.5));
        row.Children().Append(names);
        const bool already = selected.count(p.list_code) > 0;
        Button add = ghost_button(already ? "已加入" : (playlist_busy_ ? "处理中…" : "加入"), 12.0);
        add.Padding(Thickness{12, 5, 12, 5});
        add.IsEnabled(!already && !playlist_busy_);
        add.VerticalAlignment(VerticalAlignment::Center);
        on_click(add, [weak, list_code = p.list_code, title_text = p.title]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->add_to_playlist_(list_code, title_text);
            }
        });
        Grid::SetColumn(add, 1);
        row.Children().Append(add);
        playlist_picker_body_.Children().Append(row);
    }
}

void VideoView::add_to_playlist_(const std::string& list_code, const std::string& title) {
    if (playlist_busy_) return;
    const std::string csrf = playlist_csrf_();
    if (csrf.empty()) {
        login_prompt_("请先登录后再管理播放列表。");
        return;
    }
    playlist_busy_ = true;
    update_action_ui_();
    render_playlist_picker_();
    AppServices* svc = &host().services();
    std::string code = code_;
    auto weak = weak_from_this();
    std::thread([weak, svc, list_code, title, code, csrf]() {
        try {
            svc->set_my_list(list_code, code, true, csrf);
            ui_post([weak, list_code, title]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->playlist_busy_ = false;
                    bool found = false;
                    for (auto& m : self->video_.my_list.my_list_info) {
                        if (m.code == list_code) { m.is_selected = true; found = true; break; }
                    }
                    if (!found) {
                        MyListInfo m;
                        m.code = list_code;
                        m.title = title;
                        m.is_selected = true;
                        self->video_.my_list.my_list_info.push_back(m);
                    }
                    self->update_action_ui_();
                    self->toast_("已加入「" + title + "」。");
                    self->render_playlist_picker_();
                }
            });
        } catch (const AppError& e) {
            std::string msg = e.message();
            std::string errcode = e.code();
            ui_post([weak, msg, errcode]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->playlist_busy_ = false;
                    self->update_action_ui_();
                    self->render_playlist_picker_();
                    if (errcode == "auth") self->login_prompt_(msg); else self->toast_(msg);
                }
            });
        } catch (const std::exception& e) {
            std::string msg = e.what();
            ui_post([weak, msg]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->playlist_busy_ = false;
                    self->update_action_ui_();
                    self->render_playlist_picker_();
                    self->toast_(msg);
                }
            });
        } catch (...) {
            ui_post([weak]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->playlist_busy_ = false;
                    self->update_action_ui_();
                    self->render_playlist_picker_();
                    self->toast_("操作失败，请稍后重试。");
                }
            });
        }
    }).detach();
}

void VideoView::create_playlist_and_add_() {
    if (playlist_busy_) return;
    const std::string csrf = playlist_csrf_();
    if (csrf.empty()) {
        login_prompt_("请先登录后再创建播放列表。");
        return;
    }
    const std::string title = trim_copy(new_playlist_box_ ? us(new_playlist_box_.Text()) : std::string());
    if (title.empty()) {
        toast_("请输入新播放列表的名称。");
        return;
    }
    playlist_busy_ = true;
    update_action_ui_();
    AppServices* svc = &host().services();
    std::string code = code_;
    auto weak = weak_from_this();
    std::thread([weak, svc, code, title, csrf]() {
        try {
            svc->create_playlist(code, title, "", csrf);
            ui_post([weak, title]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->playlist_busy_ = false;
                    self->pending_created_title_ = title;
                    if (self->new_playlist_box_) self->new_playlist_box_.Text(L"");
                    self->update_action_ui_();
                    self->toast_("已创建并加入「" + title + "」。");
                    self->playlists_loaded_ = false;
                    self->load_playlists_();
                }
            });
        } catch (const AppError& e) {
            std::string msg = e.message();
            std::string errcode = e.code();
            ui_post([weak, msg, errcode]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->playlist_busy_ = false;
                    self->update_action_ui_();
                    self->render_playlist_picker_();
                    if (errcode == "auth") self->login_prompt_(msg); else self->toast_(msg);
                }
            });
        } catch (const std::exception& e) {
            std::string msg = e.what();
            ui_post([weak, msg]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->playlist_busy_ = false;
                    self->update_action_ui_();
                    self->render_playlist_picker_();
                    self->toast_(msg);
                }
            });
        } catch (...) {
            ui_post([weak]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->playlist_busy_ = false;
                    self->update_action_ui_();
                    self->render_playlist_picker_();
                    self->toast_("创建失败，请稍后重试。");
                }
            });
        }
    }).detach();
}

// ---------------------------------------------------------------------------------------------
}  // namespace hanime::ui
