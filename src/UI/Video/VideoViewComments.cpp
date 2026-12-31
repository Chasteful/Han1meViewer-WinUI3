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
bool VideoView::comments_logged_in_() const {
    return !current_csrf_().empty() && !current_user_id_().empty();
}

std::string VideoView::current_csrf_() const {
    if (!comment_csrf_.empty()) return comment_csrf_;
    if (video_.csrf_token) return *video_.csrf_token;
    return {};
}

std::string VideoView::current_user_id_() const {
    if (!comment_user_id_.empty()) return comment_user_id_;
    if (video_.current_user_id) return *video_.current_user_id;
    return {};
}

void VideoView::toast_(const std::string& message) {
    try {
        host().show_toast(wstr(message));
    } catch (...) {
    }
}

void VideoView::login_prompt_(const std::string& message) {
    if (!message.empty()) toast_(message);
    try {
        host().open_login();
    } catch (...) {
    }
}

const VideoComment* VideoView::find_comment_(const std::string& key) const {
    for (const auto& c : comments_) {
        if (c.key == key) return &c;
    }
    for (const auto& kv : replies_cache_) {
        for (const auto& r : kv.second) {
            if (r.key == key) return &r;
        }
    }
    return nullptr;
}

std::string VideoView::reply_parent_of_(const VideoComment& c) const {
    if (c.reply_target_id && !c.reply_target_id->empty()) return *c.reply_target_id;
    if (c.id && !c.id->empty()) return *c.id;
    return c.key;
}

bool VideoView::is_expanded_(const std::string& key) const {
    return expanded_.count(key) > 0;
}

void VideoView::update_comment_counter_() {
    if (!comments_count_label_) return;
    int64_t count = comments_total_.value_or(video_.comment_count.value_or(static_cast<int64_t>(comments_.size())));
    comments_count_label_.Text(hs(format_count(count) + " 条评论"));
}

void VideoView::update_compose_state_() {
    update_comment_counter_();
    if (!comment_box_ || !comment_counter_ || !post_button_ || !compose_hint_ || !compose_login_button_) return;
    const std::string draft = us(comment_box_.Text());
    comment_counter_.Text(hs(std::to_string(utf8_codepoint_count(draft)) + " / 1000"));
    const bool logged = comments_logged_in_();
    try {
        comment_box_.IsEnabled(logged && !posting_comment_);
        post_button_.IsEnabled(!posting_comment_ && logged && !trim_copy(draft).empty());
        post_button_.Content(winrt::box_value(hs(posting_comment_ ? "发布中…" : "发表评论")));
        compose_login_button_.Visibility(logged ? Visibility::Collapsed : Visibility::Visible);
        compose_hint_.Text(hs(logged ? "最多 1000 个字符，请文明发言。" : "登录后即可发表评论、回复和点赞。"));
    } catch (...) {
    }
}

UIElement VideoView::build_comments_() {
    auto weak = weak_from_this();
    StackPanel sec;
    sec.Spacing(12.0);

    // The "评论" heading now lives in the tab bar above this panel; only the count stays here.
    comments_count_label_ = meta_text("评论", 12.5);
    comments_count_label_.HorizontalAlignment(HorizontalAlignment::Left);
    sec.Children().Append(comments_count_label_);

    StackPanel compose;
    compose.Spacing(7.0);
    comment_box_ = TextBox{};
    comment_box_.PlaceholderText(hs("说点什么…"));
    comment_box_.AcceptsReturn(true);
    comment_box_.TextWrapping(TextWrapping::Wrap);
    comment_box_.MinHeight(78.0);
    comment_box_.TextChanged([weak](IInspectable const& sender, TextChangedEventArgs const&) {
        if (auto self = weak.lock()) {
            if (!self->alive_.load()) return;
            self->update_compose_state_();
        }
    });
    compose.Children().Append(comment_box_);

    Grid bottom;
    bottom.ColumnSpacing(10);
    bottom.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
    bottom.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
    StackPanel left;
    left.Spacing(3.0);
    comment_counter_ = meta_text("0 / 1000", 11.5);
    left.Children().Append(comment_counter_);
    compose_hint_ = wrapped("登录后即可发表评论、回复和点赞。", 12.0, false, true);
    left.Children().Append(compose_hint_);
    compose_login_button_ = ghost_button("登录后发表评论", 12.5);
    compose_login_button_.HorizontalAlignment(HorizontalAlignment::Left);
    compose_login_button_.Padding(Thickness{0, 2, 0, 2});
    on_click(compose_login_button_, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->login_prompt_("请先登录后参与评论。");
        }
    });
    left.Children().Append(compose_login_button_);
    bottom.Children().Append(left);

    post_button_ = button("发表评论", true, 13.0);
    post_button_.VerticalAlignment(VerticalAlignment::Bottom);
    post_button_.MinWidth(96);
    on_click(post_button_, [weak]() {
        if (auto self = weak.lock()) {
            if (self->alive_.load()) self->submit_comment_();
        }
    });
    Grid::SetColumn(post_button_, 1);
    bottom.Children().Append(post_button_);
    compose.Children().Append(bottom);
    sec.Children().Append(card(compose, 12.0, 14.0));

    comments_list_ = StackPanel{};
    comments_list_.Spacing(8.0);
    comments_list_.Children().Append(meta_text("正在加载评论…", 13.0));
    sec.Children().Append(comments_list_);

    update_compose_state_();
    return sec;
}

void VideoView::load_comments_(bool reset) {
    if (!comments_list_) return;
    if (!reset) {
        if (comments_loading_ || !comments_has_more_ || !comments_next_offset_ || *comments_next_offset_ == 0) return;
    }
    std::optional<uint32_t> offset;
    if (reset) {
        ++comments_gen_;
        comments_loading_ = true;
        comments_loaded_ = false;
        comments_error_.clear();
        comments_auth_code_.clear();
        comments_more_error_.clear();
        comments_.clear();
        comments_has_more_ = false;
        comments_next_offset_.reset();
        comments_total_.reset();
        reactions_.clear();
        reaction_busy_.clear();
        reaction_token_.clear();
        replies_cache_.clear();
        replies_error_.clear();
        expanded_.clear();
        replies_loading_.clear();
        reply_sending_.clear();
        posting_comment_ = false;
    } else {
        if (!comments_next_offset_) return;
        offset = *comments_next_offset_;
        comments_loading_ = true;
        comments_more_error_.clear();
    }
    render_comments_list_();
    update_compose_state_();

    const uint64_t gen = comments_gen_;
    const bool is_reset = reset;
    AppServices* svc = &host().services();
    std::string video_code = code_;
    auto weak = weak_from_this();
    std::thread([weak, svc, video_code, offset, is_reset, gen]() {
        try {
            CommentPage page = svc->get_comment_page(video_code, offset);
            ui_post([weak, is_reset, gen, page = std::move(page)]() mutable {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load() || self->comments_gen_ != gen) return;
                    self->on_comments_loaded_(is_reset, std::move(page));
                }
            });
        } catch (const AppError& e) {
            std::string msg = e.message();
            std::string errcode = e.code();
            ui_post([weak, is_reset, gen, msg, errcode]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load() || self->comments_gen_ != gen) return;
                    self->on_comments_error_(is_reset, errcode, msg);
                }
            });
        } catch (const std::exception& e) {
            std::string msg = e.what();
            ui_post([weak, is_reset, gen, msg]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load() || self->comments_gen_ != gen) return;
                    self->on_comments_error_(is_reset, "", msg);
                }
            });
        } catch (...) {
            ui_post([weak, is_reset, gen]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load() || self->comments_gen_ != gen) return;
                    self->on_comments_error_(is_reset, "", "评论加载失败，请稍后重试。");
                }
            });
        }
    }).detach();
}

void VideoView::on_comments_loaded_(bool reset, CommentPage page) {
    comments_loading_ = false;
    comments_error_.clear();
    comments_auth_code_.clear();
    comments_more_error_.clear();
    comments_loaded_ = true;

    if (page.csrf_token && !page.csrf_token->empty()) comment_csrf_ = *page.csrf_token;
    if (page.user_id && !page.user_id->empty()) comment_user_id_ = *page.user_id;

    if (reset) {
        comments_.clear();
        comments_next_offset_.reset();
    }
    std::unordered_set<std::string> seen;
    seen.reserve(comments_.size() + page.items.size() + 8);
    for (const auto& c : comments_) seen.insert(c.key);
    for (const auto& item : page.items) {
        if (seen.insert(item.key).second) comments_.push_back(item);
    }

    if (reset && page.total_count) comments_total_ = *page.total_count;
    else if (!reset && page.total_count) comments_total_ = *page.total_count;
    else if (reset) comments_total_ = static_cast<uint32_t>(comments_.size());

    const bool same_offset = !reset && comments_next_offset_ && page.next_offset &&
                             *comments_next_offset_ == *page.next_offset;
    comments_has_more_ = page.has_more && page.next_offset && *page.next_offset > 0 && !same_offset;
    if (page.next_offset && page.has_more) comments_next_offset_ = *page.next_offset;
    else if (!page.has_more) comments_next_offset_.reset();

    render_comments_list_();
    update_compose_state_();
}

void VideoView::on_comments_error_(bool reset, const std::string& code, const std::string& message) {
    comments_loading_ = false;
    const std::string msg = message.empty() ? "评论加载失败，请稍后重试。" : message;
    if (reset) {
        comments_loaded_ = true;
        comments_error_ = msg;
        comments_auth_code_ = code;
        comments_has_more_ = false;
        comments_next_offset_.reset();
    } else {
        comments_more_error_ = msg;
    }
    render_comments_list_();
    update_compose_state_();
}

void VideoView::render_comments_list_() {
    if (!comments_list_) return;
    comments_list_.Children().Clear();
    reaction_buttons_.clear();
    auto weak = weak_from_this();
    auto const pal = palette();

    auto error_panel = [&](const std::string& msg, bool auth) {
        StackPanel box;
        box.Spacing(8);
        box.HorizontalAlignment(HorizontalAlignment::Center);
        box.Margin(Thickness{0, 10, 0, 10});
        TextBlock t = wrapped(msg, 13.0, false, true);
        t.TextAlignment(TextAlignment::Center);
        t.HorizontalAlignment(HorizontalAlignment::Center);
        box.Children().Append(t);
        StackPanel btns;
        btns.Orientation(Orientation::Horizontal);
        btns.Spacing(8);
        btns.HorizontalAlignment(HorizontalAlignment::Center);
        Button retry = ghost_button("重试", 12.5);
        on_click(retry, [weak]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->load_comments_(true);
            }
        });
        btns.Children().Append(retry);
        if (auth || !comments_logged_in_()) {
            Button login = button("登录", true, 12.5);
            on_click(login, [weak]() {
                if (auto self = weak.lock()) {
                    if (self->alive_.load()) self->login_prompt_("");
                }
            });
            btns.Children().Append(login);
        }
        box.Children().Append(btns);
        return box;
    };

    if (comments_loading_ && comments_.empty()) {
        StackPanel row;
        row.Orientation(Orientation::Horizontal);
        row.Spacing(8);
        row.HorizontalAlignment(HorizontalAlignment::Center);
        row.Margin(Thickness{0, 12, 0, 12});
        ProgressRing ring = spinner(22.0);
        ring.VerticalAlignment(VerticalAlignment::Center);
        row.Children().Append(ring);
        row.Children().Append(meta_text("正在加载评论…", 13.0));
        comments_list_.Children().Append(row);
        return;
    }

    if (!comments_error_.empty()) {
        comments_list_.Children().Append(error_panel(comments_error_, comments_auth_code_ == "auth"));
        return;
    }

    if (comments_.empty()) {
        StackPanel empty;
        empty.HorizontalAlignment(HorizontalAlignment::Center);
        empty.Margin(Thickness{0, 12, 0, 12});
        empty.Spacing(4);
        TextBlock t = text("还没有评论，来写第一条吧。", 13.0, false, true);
        t.HorizontalAlignment(HorizontalAlignment::Center);
        empty.Children().Append(t);
        comments_list_.Children().Append(empty);
        return;
    }

    for (const auto& c : comments_) {
        comments_list_.Children().Append(make_comment_card_(c));
    }

    if (comments_loading_) {
        StackPanel row;
        row.Orientation(Orientation::Horizontal);
        row.Spacing(8);
        row.HorizontalAlignment(HorizontalAlignment::Center);
        row.Margin(Thickness{0, 8, 0, 8});
        ProgressRing ring = spinner(18.0);
        ring.VerticalAlignment(VerticalAlignment::Center);
        row.Children().Append(ring);
        row.Children().Append(meta_text("正在加载更多评论…", 12.5));
        comments_list_.Children().Append(row);
    } else if (!comments_more_error_.empty()) {
        StackPanel box;
        box.Spacing(6);
        box.HorizontalAlignment(HorizontalAlignment::Center);
        box.Margin(Thickness{0, 8, 0, 8});
        TextBlock t = wrapped(comments_more_error_, 12.5, false, true);
        t.HorizontalAlignment(HorizontalAlignment::Center);
        t.TextAlignment(TextAlignment::Center);
        box.Children().Append(t);
        Button retry = ghost_button("重试加载更多", 12.5);
        on_click(retry, [weak]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->load_comments_(false);
            }
        });
        box.Children().Append(retry);
        comments_list_.Children().Append(box);
    } else if (comments_has_more_ && comments_next_offset_ && *comments_next_offset_ > 0) {
        Button more = button("加载更多评论", false, 13.0);
        more.HorizontalAlignment(HorizontalAlignment::Center);
        more.Margin(Thickness{0, 6, 0, 6});
        on_click(more, [weak]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->load_comments_(false);
            }
        });
        comments_list_.Children().Append(more);
    }
    (void)pal;
}

UIElement VideoView::make_comment_card_(const VideoComment& comment) {
    return make_comment_card_impl_(comment, false);
}

UIElement VideoView::make_reply_row_(const VideoComment& reply) {
    return make_comment_card_impl_(reply, true);
}

UIElement VideoView::make_comment_card_impl_(const VideoComment& comment, bool nested) {
    auto weak = weak_from_this();
    auto const pal = palette();
    const std::string key = comment.key;
    StackPanel stack;
    stack.Spacing(8.0);

    Grid top;
    top.ColumnSpacing(10.0);
    top.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
    top.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));

    UIElement av = avatar_for(comment.avatar_url, comment.username, nested ? 28.0 : 36.0);
    Grid::SetColumn(av.as<FrameworkElement>(), 0);
    top.Children().Append(av);

    StackPanel body;
    body.Spacing(5.0);
    Grid::SetColumn(body, 1);
    top.Children().Append(body);

    StackPanel who;
    who.Orientation(Orientation::Horizontal);
    who.Spacing(8.0);
    TextBlock author = text(comment.username.empty() ? "匿名用户" : comment.username, nested ? 12.5 : 13.5, true, false);
    who.Children().Append(author);
    if (!comment.date.empty()) {
        TextBlock date = meta_text(comment.date, 11.5);
        date.VerticalAlignment(VerticalAlignment::Center);
        who.Children().Append(date);
    }
    body.Children().Append(who);

    TextBlock content = wrapped(comment.content, nested ? 13.0 : 14.0, false, false);
    content.IsTextSelectionEnabled(true);
    content.LineHeight(nested ? 20.0 : 21.0);
    body.Children().Append(content);

    CommentReaction reaction;
    bool has_reaction = false;
    auto rit = reactions_.find(key);
    if (rit != reactions_.end()) {
        reaction = rit->second;
        has_reaction = true;
    } else if (comment.action) {
        reaction = *comment.action;
        has_reaction = true;
    }

    StackPanel actions;
    actions.Orientation(Orientation::Horizontal);
    actions.Spacing(4.0);
    actions.Margin(Thickness{0, 1, 0, 0});

    if (has_reaction) {
        const bool busy = reaction_busy_.count(key) > 0;
        std::string like_label = reaction.liked ? "已赞" : "赞";
        // Show the net score (likes minus dislikes), which may be negative.
        if (reaction.likes_sum != 0) like_label += " · " + format_count(reaction.likes_sum);
        std::string dislike_label = reaction.disliked ? "已踩" : "踩";
        Button like = small_ghost(like_label, reaction.liked);
        like.IsEnabled(!busy);
        like.Padding(Thickness{8, 4, 8, 4});
        on_click(like, [weak, key]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->toggle_reaction_(key, true);
            }
        });
        actions.Children().Append(like);
        Button dislike = small_ghost(dislike_label, reaction.disliked);
        dislike.IsEnabled(!busy);
        dislike.Padding(Thickness{8, 4, 8, 4});
        on_click(dislike, [weak, key]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->toggle_reaction_(key, false);
            }
        });
        actions.Children().Append(dislike);
        reaction_buttons_[key] = {like, dislike};
    }

    if (!nested) {
        const bool expanded = is_expanded_(key);
        const bool loading = replies_loading_.count(key) > 0;
        std::string reply_label;
        if (loading) reply_label = "正在加载回复…";
        else if (expanded) reply_label = "收起回复";
        else if (comment.reply_count > 0) reply_label = "查看 " + std::to_string(comment.reply_count) + " 条回复";
        else {
            auto cit = replies_cache_.find(key);
            if (cit != replies_cache_.end() && !cit->second.empty()) reply_label = "查看 " + std::to_string(cit->second.size()) + " 条回复";
            else reply_label = "回复";
        }
        Button reply_btn = small_ghost(reply_label, false);
        reply_btn.IsEnabled(!loading);
        reply_btn.Padding(Thickness{8, 4, 8, 4});
        on_click(reply_btn, [weak, key]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->toggle_replies_(key);
            }
        });
        actions.Children().Append(reply_btn);
    }
    if (actions.Children().Size() > 0) body.Children().Append(actions);

    stack.Children().Append(top);

    if (!nested && is_expanded_(key)) {
        StackPanel replies;
        replies.Spacing(6.0);
        replies.Margin(Thickness{46, 2, 0, 0});

        if (replies_loading_.count(key) > 0) {
            StackPanel row;
            row.Orientation(Orientation::Horizontal);
            row.Spacing(8);
            ProgressRing ring = spinner(16.0);
            ring.VerticalAlignment(VerticalAlignment::Center);
            row.Children().Append(ring);
            row.Children().Append(meta_text("正在加载回复…", 12.0));
            replies.Children().Append(row);
        } else {
            auto eit = replies_error_.find(key);
            if (eit != replies_error_.end() && !eit->second.empty()) {
                TextBlock err = wrapped(eit->second, 12.5, false, true);
                replies.Children().Append(err);
                Button retry = small_ghost("重试加载回复", false);
                on_click(retry, [weak, key]() {
                    if (auto self = weak.lock()) {
                        if (self->alive_.load()) self->load_replies_(key);
                    }
                });
                replies.Children().Append(retry);
            }
            auto cit = replies_cache_.find(key);
            if (cit != replies_cache_.end()) {
                for (const auto& r : cit->second) replies.Children().Append(make_reply_row_(r));
            }
        }

        StackPanel composer;
        composer.Spacing(4.0);
        TextBox box = TextBox{};
        box.PlaceholderText(hs("写下你的回复…"));
        box.TextWrapping(TextWrapping::Wrap);
        auto dit = reply_drafts_.find(key);
        if (dit != reply_drafts_.end()) box.Text(hs(dit->second));
        box.TextChanged([weak, key](IInspectable const& sender, TextChangedEventArgs const&) {
            if (auto self = weak.lock()) {
                if (!self->alive_.load()) return;
                auto tb = sender.as<TextBox>();
                if (tb) self->reply_drafts_[key] = us(tb.Text());
            }
        });
        Grid crow;
        crow.ColumnSpacing(8.0);
        crow.ColumnDefinitions().Append(col_def(GridLength{1, GridUnitType::Star}));
        crow.ColumnDefinitions().Append(col_def(GridLength{0, GridUnitType::Auto}));
        crow.Children().Append(box);
        Button send = button(reply_sending_.count(key) > 0 ? "发送中…" : "发送回复", false, 12.5);
        send.IsEnabled(reply_sending_.count(key) == 0);
        send.VerticalAlignment(VerticalAlignment::Bottom);
        on_click(send, [weak, key]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->submit_reply_(key);
            }
        });
        Grid::SetColumn(send, 1);
        crow.Children().Append(send);
        composer.Children().Append(crow);
        replies.Children().Append(composer);
        stack.Children().Append(replies);
    }

    Border box = card(stack, nested ? 10.0 : 12.0, nested ? 12.0 : 14.0);
    if (nested) {
        box.Background(brush(pal.surface_alt));
        box.BorderBrush(brush(pal.border));
    }
    return box;
}

void VideoView::update_reaction_ui_(const std::string& key) {
    auto bit = reaction_buttons_.find(key);
    if (bit == reaction_buttons_.end()) return;
    const Button like = bit->second.first;
    const Button dislike = bit->second.second;
    if (!like || !dislike) return;
    CommentReaction reaction;
    bool has_reaction = false;
    auto rit = reactions_.find(key);
    if (rit != reactions_.end()) {
        reaction = rit->second;
        has_reaction = true;
    } else if (const VideoComment* c = find_comment_(key); c && c->action) {
        reaction = *c->action;
        has_reaction = true;
    }
    if (!has_reaction) return;
    const bool busy = reaction_busy_.count(key) > 0;
    const auto pal = palette();
    std::string like_label = reaction.liked ? "已赞" : "赞";
    if (reaction.likes_sum != 0) like_label += " · " + format_count(reaction.likes_sum);
    std::string dislike_label = reaction.disliked ? "已踩" : "踩";
    like.Content(box_value(hs(like_label)));
    like.Foreground(brush(reaction.liked ? pal.accent : pal.text_muted));
    like.FontWeight(reaction.liked ? winrt::Windows::UI::Text::FontWeights::SemiBold()
                                   : winrt::Windows::UI::Text::FontWeights::Normal());
    like.IsEnabled(!busy);
    dislike.Content(box_value(hs(dislike_label)));
    dislike.Foreground(brush(reaction.disliked ? pal.accent : pal.text_muted));
    dislike.FontWeight(reaction.disliked ? winrt::Windows::UI::Text::FontWeights::SemiBold()
                                         : winrt::Windows::UI::Text::FontWeights::Normal());
    dislike.IsEnabled(!busy);
}

void VideoView::load_replies_(const std::string& key) {
    if (replies_loading_.count(key) > 0) return;
    const VideoComment* c = find_comment_(key);
    if (!c) return;
    const std::string parent = reply_parent_of_(*c);
    if (parent.empty()) {
        replies_error_[key] = "无法确定要查看的回复目标。";
        expanded_.insert(key);
        render_comments_list_();
        return;
    }
    replies_loading_.insert(key);
    expanded_.insert(key);
    replies_error_.erase(key);
    render_comments_list_();

    const uint64_t gen = comments_gen_;
    AppServices* svc = &host().services();
    auto weak = weak_from_this();
    std::thread([weak, svc, key, parent, gen]() {
        try {
            std::vector<VideoComment> replies = svc->get_comment_replies(parent);
            ui_post([weak, key, gen, replies = std::move(replies)]() mutable {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load() || self->comments_gen_ != gen) return;
                    self->replies_loading_.erase(key);
                    self->replies_error_.erase(key);
                    self->replies_cache_[key] = std::move(replies);
                    self->render_comments_list_();
                }
            });
        } catch (const AppError& e) {
            std::string msg = e.message();
            ui_post([weak, key, gen, msg]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load() || self->comments_gen_ != gen) return;
                    self->replies_loading_.erase(key);
                    self->replies_error_[key] = msg;
                    self->render_comments_list_();
                }
            });
        } catch (const std::exception& e) {
            std::string msg = e.what();
            ui_post([weak, key, gen, msg]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load() || self->comments_gen_ != gen) return;
                    self->replies_loading_.erase(key);
                    self->replies_error_[key] = msg;
                    self->render_comments_list_();
                }
            });
        } catch (...) {
            ui_post([weak, key, gen]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load() || self->comments_gen_ != gen) return;
                    self->replies_loading_.erase(key);
                    self->replies_error_[key] = "加载回复失败，请稍后重试。";
                    self->render_comments_list_();
                }
            });
        }
    }).detach();
}

void VideoView::toggle_replies_(const std::string& key) {
    if (replies_loading_.count(key) > 0) return;
    if (expanded_.count(key) > 0) {
        expanded_.erase(key);
        render_comments_list_();
        return;
    }
    const VideoComment* c = find_comment_(key);
    if (!c) return;
    if (replies_cache_.count(key) > 0) {
        expanded_.insert(key);
        replies_error_.erase(key);
        render_comments_list_();
        return;
    }
    if (c->replies && !c->replies->empty()) {
        replies_cache_[key] = *c->replies;
        expanded_.insert(key);
        replies_error_.erase(key);
        render_comments_list_();
        return;
    }
    if (c->reply_count == 0 && !c->has_more_replies) {
        replies_cache_[key] = {};
        expanded_.insert(key);
        replies_error_.erase(key);
        render_comments_list_();
        return;
    }
    load_replies_(key);
}

void VideoView::toggle_reaction_(const std::string& key, bool positive) {
    if (reaction_busy_.count(key) > 0) return;
    const VideoComment* c = find_comment_(key);
    if (!c) return;
    CommentReaction base;
    bool has_base = false;
    auto rit = reactions_.find(key);
    if (rit != reactions_.end()) {
        base = rit->second;
        has_base = true;
    } else if (c->action) {
        base = *c->action;
        has_base = true;
    }
    if (!has_base) return;
    if (base.foreign_id.empty()) {
        toast_("无法操作这条评论，请刷新后重试。");
        return;
    }
    const std::string csrf = current_csrf_();
    if (csrf.empty()) {
        login_prompt_("请先登录后再为评论点赞。");
        return;
    }
    const CommentReaction optimistic = optimistic_reaction(base, positive);
    reactions_[key] = optimistic;
    reaction_busy_.insert(key);
    const uint64_t token = ++reaction_seq_;
    reaction_token_[key] = token;
    const uint64_t gen = comments_gen_;
    update_reaction_ui_(key);

    AppServices* svc = &host().services();
    auto weak = weak_from_this();
    std::thread([weak, svc, key, csrf, base, positive, token, gen]() {
        try {
            CommentReaction result = svc->like_comment(csrf, base, positive);
            ui_post([weak, key, result, token, gen]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load() || self->comments_gen_ != gen) return;
                    auto t = self->reaction_token_.find(key);
                    if (t == self->reaction_token_.end() || t->second != token) return;
                    self->reaction_token_.erase(key);
                    self->reaction_busy_.erase(key);
                    self->reactions_[key] = result;
                    self->update_reaction_ui_(key);
                }
            });
        } catch (const AppError& e) {
            std::string msg = e.message();
            std::string errcode = e.code();
            ui_post([weak, key, base, token, gen, msg, errcode]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load() || self->comments_gen_ != gen) return;
                    auto t = self->reaction_token_.find(key);
                    if (t == self->reaction_token_.end() || t->second != token) return;
                    self->reaction_token_.erase(key);
                    self->reaction_busy_.erase(key);
                    self->reactions_[key] = base;
                    self->update_reaction_ui_(key);
                    if (errcode == "auth") self->login_prompt_(msg); else self->toast_(msg);
                }
            });
        } catch (const std::exception& e) {
            std::string msg = e.what();
            ui_post([weak, key, base, token, gen, msg]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load() || self->comments_gen_ != gen) return;
                    auto t = self->reaction_token_.find(key);
                    if (t == self->reaction_token_.end() || t->second != token) return;
                    self->reaction_token_.erase(key);
                    self->reaction_busy_.erase(key);
                    self->reactions_[key] = base;
                    self->update_reaction_ui_(key);
                    self->toast_(msg);
                }
            });
        } catch (...) {
            ui_post([weak, key, base, token, gen]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load() || self->comments_gen_ != gen) return;
                    auto t = self->reaction_token_.find(key);
                    if (t == self->reaction_token_.end() || t->second != token) return;
                    self->reaction_token_.erase(key);
                    self->reaction_busy_.erase(key);
                    self->reactions_[key] = base;
                    self->update_reaction_ui_(key);
                    self->toast_("评论操作失败，请稍后重试。");
                }
            });
        }
    }).detach();
}

void VideoView::submit_comment_() {
    if (posting_comment_) return;
    const std::string csrf = current_csrf_();
    const std::string uid = current_user_id_();
    if (csrf.empty() || uid.empty()) {
        login_prompt_("请先登录后再发表评论。");
        return;
    }
    const std::string text_value = trim_copy(us(comment_box_.Text()));
    if (text_value.empty()) {
        toast_("评论内容不能为空。");
        return;
    }
    if (utf8_codepoint_count(text_value) > 1000) {
        toast_("评论最多支持 1000 个字符。");
        return;
    }
    posting_comment_ = true;
    update_compose_state_();
    AppServices* svc = &host().services();
    std::string code = code_;
    auto weak = weak_from_this();
    std::thread([weak, svc, code, csrf, uid, text_value]() {
        try {
            CommentPosted posted = svc->post_comment(code, csrf, uid, text_value);
            ui_post([weak, posted = std::move(posted)]() mutable {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->on_comment_posted_(std::move(posted));
                }
            });
        } catch (const AppError& e) {
            std::string msg = e.message();
            std::string errcode = e.code();
            ui_post([weak, msg, errcode]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->posting_comment_ = false;
                    self->update_compose_state_();
                    if (errcode == "auth") self->login_prompt_(msg); else self->toast_(msg);
                }
            });
        } catch (const std::exception& e) {
            std::string msg = e.what();
            ui_post([weak, msg]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->posting_comment_ = false;
                    self->update_compose_state_();
                    self->toast_(msg);
                }
            });
        } catch (...) {
            ui_post([weak]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->posting_comment_ = false;
                    self->update_compose_state_();
                    self->toast_("发表评论失败，请稍后重试。");
                }
            });
        }
    }).detach();
}

void VideoView::on_comment_posted_(CommentPosted posted) {
    posting_comment_ = false;
    if (posted.csrf_token && !posted.csrf_token->empty()) comment_csrf_ = *posted.csrf_token;
    if (posted.user_id && !posted.user_id->empty()) comment_user_id_ = *posted.user_id;
    if (posted.comment_count) comments_total_ = *posted.comment_count;
    else if (comments_total_) comments_total_ = *comments_total_ + 1;
    if (comment_box_) comment_box_.Text(L"");
    update_compose_state_();
    std::string msg = "评论已发布。";
    if (posted.message && !posted.message->empty()) msg = *posted.message;
    else if (!posted.comment) msg = "评论已提交，正在刷新评论。";
    toast_(msg);
    load_comments_(true);
}

void VideoView::submit_reply_(const std::string& key) {
    if (reply_sending_.count(key) > 0) return;
    const std::string csrf = current_csrf_();
    if (csrf.empty()) {
        login_prompt_("请先登录后再回复评论。");
        return;
    }
    auto dit = reply_drafts_.find(key);
    const std::string draft = trim_copy(dit == reply_drafts_.end() ? std::string() : dit->second);
    if (draft.empty()) {
        toast_("回复内容不能为空。");
        return;
    }
    if (utf8_codepoint_count(draft) > 1000) {
        toast_("回复最多支持 1000 个字符。");
        return;
    }
    const VideoComment* c = find_comment_(key);
    if (!c) return;
    const std::string parent = reply_parent_of_(*c);
    if (parent.empty()) {
        toast_("无法确定回复目标，请刷新后重试。");
        return;
    }
    reply_sending_.insert(key);
    render_comments_list_();
    AppServices* svc = &host().services();
    auto weak = weak_from_this();
    std::thread([weak, svc, key, parent, csrf, draft]() {
        try {
            CommentPosted posted = svc->reply_comment(parent, csrf, draft);
            ui_post([weak, key, posted = std::move(posted)]() mutable {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->reply_sending_.erase(key);
                    self->reply_drafts_.erase(key);
                    if (posted.csrf_token && !posted.csrf_token->empty()) self->comment_csrf_ = *posted.csrf_token;
                    if (posted.user_id && !posted.user_id->empty()) self->comment_user_id_ = *posted.user_id;
                    VideoComment* target = nullptr;
                    for (auto& c2 : self->comments_) if (c2.key == key) { target = &c2; break; }
                    if (target) {
                        if (target->reply_count < 0xFFFFFFFFu) ++target->reply_count;
                        target->has_more_replies = false;
                    }
                    bool added = false;
                    if (posted.comment) {
                        auto& cache = self->replies_cache_[key];
                        bool dup = false;
                        for (const auto& r : cache) if (r.key == posted.comment->key) { dup = true; break; }
                        if (!dup) cache.push_back(*posted.comment);
                        added = true;
                    }
                    self->expanded_.insert(key);
                    self->replies_error_.erase(key);
                    std::string msg = "回复已发布。";
                    if (posted.message && !posted.message->empty()) msg = *posted.message;
                    self->toast_(msg);
                    if (added) {
                        self->render_comments_list_();
                    } else {
                        self->replies_cache_.erase(key);
                        self->render_comments_list_();
                        self->load_replies_(key);
                    }
                }
            });
        } catch (const AppError& e) {
            std::string msg = e.message();
            std::string errcode = e.code();
            ui_post([weak, key, msg, errcode]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->reply_sending_.erase(key);
                    self->render_comments_list_();
                    if (errcode == "auth") self->login_prompt_(msg); else self->toast_(msg);
                }
            });
        } catch (const std::exception& e) {
            std::string msg = e.what();
            ui_post([weak, key, msg]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->reply_sending_.erase(key);
                    self->render_comments_list_();
                    self->toast_(msg);
                }
            });
        } catch (...) {
            ui_post([weak, key]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    self->reply_sending_.erase(key);
                    self->render_comments_list_();
                    self->toast_("回复失败，请稍后重试。");
                }
            });
        }
    }).detach();
}
}  // namespace hanime::ui
