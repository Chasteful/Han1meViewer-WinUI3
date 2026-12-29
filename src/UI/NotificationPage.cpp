// Notifications page, ported from Han1meViewer's NotificationRouteScreen / NotificationViewModel.
// All blocking service calls run on detached workers and report back through ui_post + weak_ptr.
#include "pch.h"
#include "Views.h"
#include "AppContext.h"
#include "NotificationCenter.h"
#include "Ui.h"
#include "hanime/Error.h"
#include "hanime/Service.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using winrt::Windows::Foundation::IInspectable;

namespace hanime::ui {
namespace {

constexpr double kPageSideMargin = 32.0;
constexpr double kContentMaxWidth = 920.0;
constexpr uint32_t kLoadMoreThreshold = 220;

Button make_filter_button(const std::string& label) {
    Button b;
    b.Content(winrt::box_value(hs(label)));
    b.FontSize(13.0);
    b.Padding(Thickness{14, 6, 14, 7});
    b.CornerRadius(CornerRadius{16, 16, 16, 16});
    b.BorderThickness(Thickness{0, 0, 0, 0});
    b.MinWidth(0);
    b.MinHeight(0);
    return b;
}

void style_filter_button(const Button& b, bool selected) {
    const Palette pal = palette();
    const PaletteColor bg = selected ? pal.accent : pal.chip;
    const PaletteColor hover = selected ? pal.primary_hover : pal.chip_hover;
    const PaletteColor pressed = selected ? pal.primary_pressed : pal.chip_pressed;
    const PaletteColor fg = selected ? pal.on_accent : pal.text;
    b.Background(brush(bg));
    b.Foreground(brush(fg));
    auto res = b.Resources();
    res.Insert(winrt::box_value(L"ButtonBackground"), brush(bg));
    res.Insert(winrt::box_value(L"ButtonBackgroundPointerOver"), brush(hover));
    res.Insert(winrt::box_value(L"ButtonBackgroundPressed"), brush(pressed));
    res.Insert(winrt::box_value(L"ButtonForeground"), brush(fg));
    res.Insert(winrt::box_value(L"ButtonForegroundPointerOver"), brush(fg));
    res.Insert(winrt::box_value(L"ButtonForegroundPressed"), brush(fg));
    res.Insert(winrt::box_value(L"ButtonBorderBrush"), brush(0x000000, 0.0));
    res.Insert(winrt::box_value(L"ButtonBorderBrushPointerOver"), brush(0x000000, 0.0));
    res.Insert(winrt::box_value(L"ButtonBorderBrushPressed"), brush(0x000000, 0.0));
}

std::wstring type_glyph(NotificationType type) {
    switch (type) {
        case NotificationType::Like: return L"\uE8E1";
        case NotificationType::Reply: return L"\uE90A";
        default: return L"\uEA8F";
    }
}

Border make_type_pill(NotificationType type) {
    if (type == NotificationType::Other) return nullptr;
    const Palette pal = palette();
    Border pill;
    pill.CornerRadius(CornerRadius{10, 10, 10, 10});
    pill.Padding(Thickness{8, 2, 8, 3});
    pill.Background(brush(pal.accent_soft));
    pill.VerticalAlignment(VerticalAlignment::Center);
    StackPanel row;
    row.Orientation(Orientation::Horizontal);
    row.Spacing(4);
    FontIcon ic;
    ic.Glyph(type_glyph(type));
    ic.FontSize(11);
    ic.Foreground(brush(pal.accent));
    ic.VerticalAlignment(VerticalAlignment::Center);
    TextBlock label = text(type == NotificationType::Like ? "喜欢" : "回复", 11.5, false, false);
    label.Foreground(brush(pal.accent));
    label.VerticalAlignment(VerticalAlignment::Center);
    row.Children().Append(ic);
    row.Children().Append(label);
    pill.Child(row);
    return pill;
}

Grid make_avatar(const HanimeNotification& item) {
    const Palette pal = palette();
    Grid wrap;
    wrap.Width(48);
    wrap.Height(48);
    wrap.VerticalAlignment(VerticalAlignment::Center);
    if (item.avatar_url && !item.avatar_url->empty()) {
        Border image = round_image(*item.avatar_url, 44, 44, 22);
        image.HorizontalAlignment(HorizontalAlignment::Center);
        image.VerticalAlignment(VerticalAlignment::Center);
        wrap.Children().Append(image);
    } else {
        Border circle;
        circle.Width(44);
        circle.Height(44);
        circle.CornerRadius(CornerRadius{22, 22, 22, 22});
        circle.Background(brush(pal.accent_soft));
        circle.HorizontalAlignment(HorizontalAlignment::Center);
        circle.VerticalAlignment(VerticalAlignment::Center);
        FontIcon glyph;
        glyph.Glyph(type_glyph(item.type));
        glyph.FontSize(19);
        glyph.Foreground(brush(pal.accent));
        glyph.HorizontalAlignment(HorizontalAlignment::Center);
        glyph.VerticalAlignment(VerticalAlignment::Center);
        circle.Child(glyph);
        wrap.Children().Append(circle);
    }
    if (item.is_unread) {
        Border dot;
        dot.Width(10);
        dot.Height(10);
        dot.CornerRadius(CornerRadius{5, 5, 5, 5});
        dot.Background(brush(0xFFCC0000));
        dot.BorderBrush(brush(pal.card));
        dot.BorderThickness(Thickness{2, 2, 2, 2});
        dot.HorizontalAlignment(HorizontalAlignment::Right);
        dot.VerticalAlignment(VerticalAlignment::Top);
        dot.Margin(Thickness{0, 1, 1, 0});
        wrap.Children().Append(dot);
    }
    return wrap;
}

Button make_notification_card(const HanimeNotification& item) {
    const Palette pal = palette();
    Grid body;
    body.ColumnSpacing(12);
    ColumnDefinition avatar_col;
    avatar_col.Width(GridLength{0, GridUnitType::Auto});
    ColumnDefinition text_col;
    text_col.Width(GridLength{1, GridUnitType::Star});
    ColumnDefinition thumb_col;
    thumb_col.Width(GridLength{0, GridUnitType::Auto});
    body.ColumnDefinitions().Append(avatar_col);
    body.ColumnDefinitions().Append(text_col);
    body.ColumnDefinitions().Append(thumb_col);

    Grid avatar = make_avatar(item);
    Grid::SetColumn(avatar, 0);
    body.Children().Append(avatar);

    StackPanel texts;
    texts.Spacing(4);
    texts.VerticalAlignment(VerticalAlignment::Center);
    texts.HorizontalAlignment(HorizontalAlignment::Stretch);

    StackPanel title_row;
    title_row.Orientation(Orientation::Horizontal);
    title_row.Spacing(6);
    const std::string actor = item.actor.empty() ? "系统通知" : item.actor;
    TextBlock actor_block = text(actor, 14.0, true, false);
    actor_block.VerticalAlignment(VerticalAlignment::Center);
    actor_block.TextTrimming(TextTrimming::CharacterEllipsis);
    title_row.Children().Append(actor_block);
    if (item.type != NotificationType::Other) {
        Border pill = make_type_pill(item.type);
        if (pill) title_row.Children().Append(pill);
    }
    texts.Children().Append(title_row);

    TextBlock message = text(item.message, 13.5, false, false);
    message.TextWrapping(TextWrapping::Wrap);
    message.MaxLines(3);
    message.TextTrimming(TextTrimming::CharacterEllipsis);
    texts.Children().Append(message);

    if (!item.time.empty()) {
        TextBlock time_block = text(item.time, 12.0, false, true);
        texts.Children().Append(time_block);
    }
    Grid::SetColumn(texts, 1);
    body.Children().Append(texts);

    if (item.thumbnail_url && !item.thumbnail_url->empty()) {
        Border thumb = round_image(*item.thumbnail_url, 84, 60, 10);
        thumb.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(thumb, 2);
        body.Children().Append(thumb);
    }

    Button card;
    card.Content(body);
    card.HorizontalAlignment(HorizontalAlignment::Stretch);
    card.HorizontalContentAlignment(HorizontalAlignment::Stretch);
    card.VerticalContentAlignment(VerticalAlignment::Center);
    card.MinWidth(0);
    card.MinHeight(0);
    card.Padding(Thickness{14, 12, 14, 12});
    card.CornerRadius(CornerRadius{10, 10, 10, 10});
    card.BorderThickness(Thickness{1, 1, 1, 1});
    if (item.is_unread) {
        card.Background(brush(pal.accent_soft));
        card.BorderBrush(brush(pal.accent));
    } else {
        card.Background(brush(pal.card));
        card.BorderBrush(brush(pal.border));
    }
    auto res = card.Resources();
    const PaletteColor bg = item.is_unread ? pal.accent_soft : pal.card;
    const PaletteColor hover = item.is_unread ? pal.accent_soft_hover : pal.card_hover;
    const PaletteColor pressed = item.is_unread ? pal.accent_soft_hover : pal.card_pressed;
    const PaletteColor border = item.is_unread ? pal.accent : pal.border;
    res.Insert(winrt::box_value(L"ButtonBackground"), brush(bg));
    res.Insert(winrt::box_value(L"ButtonBackgroundPointerOver"), brush(hover));
    res.Insert(winrt::box_value(L"ButtonBackgroundPressed"), brush(pressed));
    res.Insert(winrt::box_value(L"ButtonBorderBrush"), brush(border));
    res.Insert(winrt::box_value(L"ButtonBorderBrushPointerOver"), brush(border));
    res.Insert(winrt::box_value(L"ButtonBorderBrushPressed"), brush(border));
    return card;
}

}  // namespace

class NotificationsView final : public View, public std::enable_shared_from_this<NotificationsView> {
public:
    NotificationsView();
    UIElement Root() override { return root_; }
    void OnNavigatedTo() override;
    void OnNavigatedFrom() override;

private:
    struct FilterEntry {
        NotificationFilter filter;
        std::string label;
        Button button{nullptr};
    };

    void bind_handlers_();
    void set_filter_(NotificationFilter filter);
    void load_page_(uint32_t page, bool append);
    void load_more_();
    void maybe_load_more_();
    void refresh_unread_async_();
    void render_filters_();
    void render_();
    void render_footer_();
    void ensure_scroll_();
    void show_loading_();
    void show_error_(const std::string& message);
    void show_logged_out_();
    void on_loaded_(uint32_t page, bool append, NotificationPage payload, std::string error);
    void on_item_click_(const HanimeNotification& item);
    void mark_read_async_(const HanimeNotification& item);
    void mark_all_read_();
    void on_mark_all_done_(bool ok);
    bool has_unread_() const;
    void update_all_read_button_();
    void attach_empty_action_(StackPanel& panel, std::function<void()> fn);

    Grid root_{nullptr};
    StackPanel filter_panel_{nullptr};
    Button all_read_button_{nullptr};
    TextBlock all_read_label_{nullptr};
    Grid body_host_{nullptr};
    ScrollViewer scroll_{nullptr};
    StackPanel content_panel_{nullptr};
    StackPanel list_panel_{nullptr};
    StackPanel footer_panel_{nullptr};

    std::vector<FilterEntry> filters_;
    NotificationFilter filter_ = NotificationFilter::All;
    std::vector<HanimeNotification> items_;
    uint32_t current_page_ = 1;
    uint32_t total_pages_ = 1;
    bool has_more_ = false;
    bool loading_ = false;
    bool loading_more_ = false;
    bool marking_all_ = false;
    bool showing_list_ = false;
    bool handlers_bound_ = false;
    uint64_t seq_ = 0;
    std::atomic<bool> alive_{false};
};

NotificationsView::NotificationsView() {
    root_ = Grid{};
    RowDefinition header_row;
    header_row.Height(GridLength{0, GridUnitType::Auto});
    RowDefinition filter_row;
    filter_row.Height(GridLength{0, GridUnitType::Auto});
    RowDefinition body_row;
    body_row.Height(GridLength{1, GridUnitType::Star});
    root_.RowDefinitions().Append(header_row);
    root_.RowDefinitions().Append(filter_row);
    root_.RowDefinitions().Append(body_row);

    Grid header_frame;
    header_frame.Margin(Thickness{kPageSideMargin, 28, kPageSideMargin, 12});
    header_frame.MaxWidth(kContentMaxWidth);
    header_frame.HorizontalAlignment(HorizontalAlignment::Stretch);
    ColumnDefinition title_col;
    title_col.Width(GridLength{1, GridUnitType::Star});
    ColumnDefinition action_col;
    action_col.Width(GridLength{0, GridUnitType::Auto});
    header_frame.ColumnDefinitions().Append(title_col);
    header_frame.ColumnDefinitions().Append(action_col);

    StackPanel titles;
    titles.Spacing(4);
    titles.VerticalAlignment(VerticalAlignment::Center);
    titles.Children().Append(heading("通知", 30.0));
    TextBlock subtitle = text("查看回复、喜欢和系统通知。", 13.0, false, true);
    subtitle.TextWrapping(TextWrapping::Wrap);
    titles.Children().Append(subtitle);
    header_frame.Children().Append(titles);

    all_read_button_ = button("全部已读", false, 13.5);
    all_read_button_.Padding(Thickness{12, 6, 12, 7});
    all_read_button_.CornerRadius(CornerRadius{6, 6, 6, 6});
    all_read_button_.VerticalAlignment(VerticalAlignment::Center);
    all_read_button_.Margin(Thickness{12, 0, 0, 0});
    StackPanel all_read_content;
    all_read_content.Orientation(Orientation::Horizontal);
    all_read_content.Spacing(6);
    FontIcon done_icon;
    done_icon.Glyph(L"\uE8FB");
    done_icon.FontSize(14);
    done_icon.Foreground(brush(palette().accent));
    done_icon.VerticalAlignment(VerticalAlignment::Center);
    all_read_label_ = text("全部已读", 13.5, false, false);
    all_read_label_.Foreground(brush(palette().accent));
    all_read_label_.VerticalAlignment(VerticalAlignment::Center);
    all_read_content.Children().Append(done_icon);
    all_read_content.Children().Append(all_read_label_);
    all_read_button_.Content(all_read_content);
    Grid::SetColumn(all_read_button_, 1);
    header_frame.Children().Append(all_read_button_);
    root_.Children().Append(header_frame);

    filter_panel_ = StackPanel{};
    filter_panel_.Orientation(Orientation::Horizontal);
    filter_panel_.Spacing(8);
    filter_panel_.Margin(Thickness{kPageSideMargin, 0, kPageSideMargin, 14});
    filter_panel_.MaxWidth(kContentMaxWidth);
    filter_panel_.HorizontalAlignment(HorizontalAlignment::Stretch);
    filters_.push_back(FilterEntry{NotificationFilter::All, "全部", make_filter_button("全部")});
    filters_.push_back(FilterEntry{NotificationFilter::Unread, "未读", make_filter_button("未读")});
    filters_.push_back(FilterEntry{NotificationFilter::Replies, "回复", make_filter_button("回复")});
    filters_.push_back(FilterEntry{NotificationFilter::Likes, "喜欢", make_filter_button("喜欢")});
    filters_.push_back(FilterEntry{NotificationFilter::System, "系统", make_filter_button("系统")});
    for (auto& entry : filters_) filter_panel_.Children().Append(entry.button);
    Grid::SetRow(filter_panel_, 1);
    root_.Children().Append(filter_panel_);

    body_host_ = Grid{};
    body_host_.HorizontalAlignment(HorizontalAlignment::Stretch);
    body_host_.VerticalAlignment(VerticalAlignment::Stretch);
    Grid::SetRow(body_host_, 2);
    root_.Children().Append(body_host_);

    scroll_ = ScrollViewer{};
    scroll_.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
    scroll_.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
    scroll_.HorizontalScrollMode(ScrollMode::Disabled);
    scroll_.VerticalScrollMode(ScrollMode::Enabled);
    scroll_.Padding(Thickness{kPageSideMargin, 4, kPageSideMargin, 24});
    content_panel_ = StackPanel{};
    content_panel_.Spacing(8);
    list_panel_ = StackPanel{};
    list_panel_.Spacing(8);
    footer_panel_ = StackPanel{};
    footer_panel_.Spacing(8);
    footer_panel_.Margin(Thickness{0, 8, 0, 0});
    content_panel_.Children().Append(list_panel_);
    content_panel_.Children().Append(footer_panel_);
    scroll_.Content(content_panel_);
}

void NotificationsView::attach_empty_action_(StackPanel& panel, std::function<void()> fn) {
    const auto children = panel.Children();
    if (children.Size() == 0) return;
    if (auto action = children.GetAt(children.Size() - 1).try_as<Button>()) {
        on_click(action, std::move(fn));
    }
}

void NotificationsView::bind_handlers_() {
    if (handlers_bound_) return;
    handlers_bound_ = true;
    const std::weak_ptr<NotificationsView> weak = shared_from_this();

    on_click(all_read_button_, [weak]() {
        if (auto self = weak.lock()) self->mark_all_read_();
    });
    for (const auto& entry : filters_) {
        const NotificationFilter filter = entry.filter;
        on_click(entry.button, [weak, filter]() {
            if (auto self = weak.lock()) self->set_filter_(filter);
        });
    }
    scroll_.ViewChanged(
        [weak](winrt::Windows::Foundation::IInspectable const&, ScrollViewerViewChangedEventArgs const&) {
            if (auto self = weak.lock()) self->maybe_load_more_();
        });
}

void NotificationsView::OnNavigatedTo() {
    alive_.store(true);
    loading_ = false;
    loading_more_ = false;
    marking_all_ = false;
    bind_handlers_();
    render_filters_();
    load_page_(1, false);
    refresh_unread_async_();
}

void NotificationsView::OnNavigatedFrom() {
    alive_.store(false);
    ++seq_;
    loading_ = false;
    loading_more_ = false;
    marking_all_ = false;
}

void NotificationsView::render_filters_() {
    for (const auto& entry : filters_) {
        style_filter_button(entry.button, entry.filter == filter_);
    }
}

void NotificationsView::set_filter_(NotificationFilter filter) {
    if (filter_ == filter) return;
    filter_ = filter;
    items_.clear();
    has_more_ = false;
    current_page_ = 1;
    total_pages_ = 1;
    render_filters_();
    load_page_(1, false);
}

void NotificationsView::ensure_scroll_() {
    if (showing_list_) return;
    body_host_.Children().Clear();
    body_host_.Children().Append(scroll_);
    showing_list_ = true;
}

void NotificationsView::show_loading_() {
    showing_list_ = false;
    body_host_.Children().Clear();
    StackPanel panel;
    panel.HorizontalAlignment(HorizontalAlignment::Center);
    panel.VerticalAlignment(VerticalAlignment::Center);
    panel.Spacing(12);
    ProgressRing ring = spinner(32.0);
    ring.HorizontalAlignment(HorizontalAlignment::Center);
    panel.Children().Append(ring);
    TextBlock label = text("正在加载通知…", 13.5, false, true);
    label.HorizontalAlignment(HorizontalAlignment::Center);
    panel.Children().Append(label);
    body_host_.Children().Append(panel);
}

void NotificationsView::show_error_(const std::string& message) {
    showing_list_ = false;
    body_host_.Children().Clear();
    StackPanel panel = empty_state(L"\uE783", "加载通知失败", message, "重试");
    const std::weak_ptr<NotificationsView> weak = shared_from_this();
    attach_empty_action_(panel, [weak]() {
        if (auto self = weak.lock()) self->load_page_(1, false);
    });
    body_host_.Children().Append(panel);
}

void NotificationsView::show_logged_out_() {
    showing_list_ = false;
    loading_ = false;
    loading_more_ = false;
    body_host_.Children().Clear();
    StackPanel panel =
        empty_state(L"\uE72E", "未登录", "登录后即可查看回复、喜欢和系统通知。", "去登录");
    attach_empty_action_(panel, []() { host().open_login(); });
    body_host_.Children().Append(panel);
    update_all_read_button_();
}

void NotificationsView::refresh_unread_async_() {
    NotificationCenter* center = host().notification_center();
    if (!center) return;
    const std::weak_ptr<NotificationsView> weak = shared_from_this();
    std::thread([weak, center]() {
        center->refresh_unread_count();
        ui_post([weak]() {
            if (auto self = weak.lock(); self && self->alive_.load()) {
                self->update_all_read_button_();
            }
        });
    }).detach();
}

void NotificationsView::load_page_(uint32_t page, bool append) {
    if (page == 0) page = 1;
    if (!append) {
        loading_ = true;
        loading_more_ = false;
        show_loading_();
    } else {
        loading_more_ = true;
        render_footer_();
    }
    const uint64_t seq = ++seq_;
    const NotificationFilter filter = filter_;
    const std::weak_ptr<NotificationsView> weak = shared_from_this();
    std::thread([weak, seq, filter, page, append]() {
        bool logged_in = false;
        try {
            logged_in = host().services().session().logged_in;
        } catch (...) {
        }
        if (!logged_in) {
            ui_post([weak, seq]() {
                if (auto self = weak.lock(); self && self->alive_.load() && self->seq_ == seq) {
                    self->show_logged_out_();
                }
            });
            return;
        }
        NotificationPage payload;
        std::string error;
        try {
            payload = host().services().get_notifications(filter, page);
        } catch (const AppError& e) {
            error = e.message();
        } catch (const std::exception& e) {
            error = e.what();
        } catch (...) {
            error = "加载通知失败";
        }
        ui_post([weak, seq, page, append, payload = std::move(payload),
                 error = std::move(error)]() mutable {
            if (auto self = weak.lock(); self && self->alive_.load() && self->seq_ == seq) {
                self->on_loaded_(page, append, std::move(payload), std::move(error));
            }
        });
    }).detach();
}

void NotificationsView::on_loaded_(uint32_t page, bool append, NotificationPage payload,
                                  std::string error) {
    loading_ = false;
    loading_more_ = false;
    if (!error.empty()) {
        if (append) {
            render_footer_();
            host().show_toast(wstr("加载更多失败：" + error));
        } else {
            show_error_(error);
        }
        update_all_read_button_();
        return;
    }
    if (append) {
        std::unordered_set<std::string> seen;
        seen.reserve(items_.size());
        for (const auto& item : items_) seen.insert(item.id);
        for (const auto& item : payload.items) {
            if (seen.insert(item.id).second) items_.push_back(item);
        }
    } else {
        items_ = std::move(payload.items);
    }
    current_page_ = std::max(page, payload.current_page);
    total_pages_ = std::max(current_page_, payload.total_pages);
    has_more_ = payload.has_more;
    render_();
    update_all_read_button_();
}

void NotificationsView::render_() {
    if (items_.empty()) {
        showing_list_ = false;
        body_host_.Children().Clear();
        StackPanel panel;
        if (filter_ == NotificationFilter::Unread) {
            panel = empty_state(L"\uE8FB", "暂无未读通知", "所有通知都已读完了。");
        } else if (filter_ == NotificationFilter::System) {
            panel = empty_state(L"\uEA8F", "暂无系统通知", "这里会显示系统相关通知。");
        } else {
            panel = empty_state(L"\uEA8F", "暂无通知", "这里会显示你的回复、喜欢和系统通知。");
        }
        body_host_.Children().Append(panel);
        return;
    }
    ensure_scroll_();
    list_panel_.Children().Clear();
    const std::weak_ptr<NotificationsView> weak = shared_from_this();
    for (const auto& item : items_) {
        Button card = make_notification_card(item);
        const HanimeNotification captured = item;
        on_click(card, [weak, captured]() {
            if (auto self = weak.lock(); self && self->alive_.load()) {
                self->on_item_click_(captured);
            }
        });
        list_panel_.Children().Append(card);
    }
    render_footer_();
}

void NotificationsView::render_footer_() {
    footer_panel_.Children().Clear();
    if (items_.empty()) return;
    if (loading_more_) {
        StackPanel more;
        more.Orientation(Orientation::Horizontal);
        more.Spacing(8);
        more.HorizontalAlignment(HorizontalAlignment::Center);
        ProgressRing ring = spinner(16.0);
        ring.VerticalAlignment(VerticalAlignment::Center);
        more.Children().Append(ring);
        TextBlock label = text("正在加载…", 12.5, false, true);
        label.VerticalAlignment(VerticalAlignment::Center);
        more.Children().Append(label);
        footer_panel_.Children().Append(more);
    } else if (has_more_) {
        Button more = button("加载更多", false, 13.0);
        more.HorizontalAlignment(HorizontalAlignment::Center);
        more.Padding(Thickness{16, 6, 16, 7});
        const std::weak_ptr<NotificationsView> weak = shared_from_this();
        on_click(more, [weak]() {
            if (auto self = weak.lock()) self->load_more_();
        });
        footer_panel_.Children().Append(more);
    } else {
        TextBlock end = text("没有更多了", 12.0, false, true);
        end.HorizontalAlignment(HorizontalAlignment::Center);
        footer_panel_.Children().Append(end);
    }
}

void NotificationsView::load_more_() {
    if (!alive_.load() || loading_ || loading_more_ || !has_more_) return;
    load_page_(current_page_ + 1, true);
}

void NotificationsView::maybe_load_more_() {
    if (!alive_.load() || loading_ || loading_more_ || !has_more_ || !showing_list_) return;
    try {
        const double scrollable = scroll_.ScrollableHeight();
        if (scrollable <= 0.0) return;
        const double remaining = scrollable - scroll_.VerticalOffset();
        if (remaining <= static_cast<double>(kLoadMoreThreshold)) load_more_();
    } catch (...) {
    }
}

void NotificationsView::on_item_click_(const HanimeNotification& item) {
    if (item.is_unread) {
        for (auto& loaded : items_) {
            if (loaded.id == item.id) loaded.is_unread = false;
        }
        if (filter_ == NotificationFilter::Unread) {
            items_.erase(std::remove_if(items_.begin(), items_.end(),
                                        [&](const HanimeNotification& n) { return n.id == item.id; }),
                         items_.end());
        }
        render_();
        update_all_read_button_();
        mark_read_async_(item);
    }
    if (item.target && item.target->video_code && !item.target->video_code->empty()) {
        host().open_video(*item.target->video_code);
    }
}

void NotificationsView::mark_read_async_(const HanimeNotification& item) {
    NotificationCenter* center = host().notification_center();
    if (!center) return;
    const std::weak_ptr<NotificationsView> weak = shared_from_this();
    const std::string id = item.id;
    const std::string kind = item.kind;
    std::thread([weak, center, id, kind]() {
        const bool ok = center->mark_read(id, kind);
        ui_post([weak, ok]() {
            if (auto self = weak.lock(); self && self->alive_.load()) {
                if (!ok) host().show_toast(L"标记已读失败");
                self->update_all_read_button_();
            }
        });
    }).detach();
}

bool NotificationsView::has_unread_() const {
    if (NotificationCenter* center = host().notification_center(); center && center->unread_count() > 0) {
        return true;
    }
    for (const auto& item : items_) {
        if (item.is_unread) return true;
    }
    return false;
}

void NotificationsView::update_all_read_button_() {
    if (!all_read_button_) return;
    const bool enabled = !marking_all_ && has_unread_();
    all_read_button_.IsEnabled(enabled);
    all_read_button_.Opacity(enabled ? 1.0 : 0.5);
    if (all_read_label_) {
        all_read_label_.Text(hs(marking_all_ ? "正在全部已读…" : "全部已读"));
    }
}

void NotificationsView::mark_all_read_() {
    if (marking_all_ || !has_unread_()) return;
    NotificationCenter* center = host().notification_center();
    if (!center) return;
    marking_all_ = true;
    update_all_read_button_();
    const std::weak_ptr<NotificationsView> weak = shared_from_this();
    std::thread([weak, center]() {
        std::optional<std::vector<HanimeNotification>> unread = center->load_all_unread();
        bool ok = false;
        if (unread) ok = center->mark_all_read(*unread);
        ui_post([weak, ok]() {
            if (auto self = weak.lock(); self && self->alive_.load()) {
                self->on_mark_all_done_(ok);
            }
        });
    }).detach();
}

void NotificationsView::on_mark_all_done_(bool ok) {
    marking_all_ = false;
    if (!ok) {
        host().show_toast(L"全部标记已读失败");
        update_all_read_button_();
        load_page_(1, false);
        return;
    }
    host().show_toast(L"全部通知已标记为已读");
    for (auto& item : items_) item.is_unread = false;
    if (filter_ == NotificationFilter::Unread) {
        items_.clear();
        has_more_ = false;
        render_();
        update_all_read_button_();
    } else {
        render_();
        update_all_read_button_();
    }
}

std::shared_ptr<View> make_notifications_view() {
    return std::make_shared<NotificationsView>();
}

}  // namespace hanime::ui
