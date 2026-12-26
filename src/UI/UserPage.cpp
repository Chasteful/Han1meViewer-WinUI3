// UserPage.cpp — uploader homepage ("用户主页"): profile header + the uploader's videos.
//
// Opened from the author name / avatar of a video page. The page loads
// https://hanime1.me/user/<id> (uploaded tab) through AppServices::get_user and paginates
// with the previous / next buttons below the grid.
#include "pch.h"
#include "Views.h"
#include "Ui.h"
#include "AppContext.h"

#include "hanime/Error.h"
#include "hanime/Models.h"
#include "hanime/Service.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace hanime::ui {
namespace {

using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using namespace winrt::Microsoft::UI::Xaml::Media;
using winrt::Windows::Foundation::IInspectable;
using winrt::box_value;

constexpr double kUserMaxWidth = 1360.0;
constexpr double kUserSideMargin = 28.0;

ColumnDefinition user_col_def(GridLength width) {
    ColumnDefinition c;
    c.Width(width);
    return c;
}

RowDefinition user_row_def(GridLength height) {
    RowDefinition r;
    r.Height(height);
    return r;
}

class UserView final : public View, public std::enable_shared_from_this<UserView> {
public:
    explicit UserView(std::string user_id) : user_id_(std::move(user_id)) {}
    void Initialize() { build(); }

    UIElement Root() override { return root_; }

    void OnNavigatedTo() override {
        if (started_) return;
        started_ = true;
        load_page_(1, true);
    }

    void OnNavigatedFrom() override {
        alive_ = false;
        ++gen_;
    }

private:
    void build() {
        auto const pal = palette();
        auto weak = weak_from_this();
        root_ = Grid{};
        root_.Background(brush(pal.bg));

        page_ = StackPanel{};
        page_.Spacing(18.0);
        page_.Margin(Thickness{0, 26, 0, 44});
        page_.MaxWidth(kUserMaxWidth);
        page_.HorizontalAlignment(HorizontalAlignment::Center);
        page_.Width(900.0);

        scroll_ = ScrollViewer{};
        scroll_.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
        scroll_.HorizontalScrollMode(ScrollMode::Disabled);
        scroll_.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
        scroll_.VerticalScrollMode(ScrollMode::Auto);
        scroll_.Content(page_);
        root_.Children().Append(scroll_);

        header_host_ = StackPanel{};
        page_.Children().Append(header_host_);

        grid_host_ = StackPanel{};
        page_.Children().Append(grid_host_);

        pager_ = StackPanel{};
        pager_.Orientation(Orientation::Horizontal);
        pager_.Spacing(12.0);
        pager_.HorizontalAlignment(HorizontalAlignment::Center);
        pager_.Visibility(Visibility::Collapsed);
        prev_button_ = ghost_button("上一页", 13.0);
        next_button_ = ghost_button("下一页", 13.0);
        page_label_ = text("", 13.0, false, true);
        page_label_.VerticalAlignment(VerticalAlignment::Center);
        on_click(prev_button_, [weak]() {
            if (auto self = weak.lock()) {
                if (!self->alive_.load() || self->loading_) return;
                if (self->current_page_ > 1) self->load_page_(self->current_page_ - 1, true);
            }
        });
        on_click(next_button_, [weak]() {
            if (auto self = weak.lock()) {
                if (!self->alive_.load() || self->loading_) return;
                self->load_page_(self->current_page_ + 1, true);
            }
        });
        pager_.Children().Append(prev_button_);
        pager_.Children().Append(page_label_);
        pager_.Children().Append(next_button_);
        page_.Children().Append(pager_);

        root_.SizeChanged([weak](IInspectable const&, SizeChangedEventArgs const& args) {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->apply_layout_(args.NewSize().Width);
            }
        });

        show_loading_();
    }

    void apply_layout_(double width) {
        if (!page_) return;
        const double w = std::min(std::max(width - 2.0 * kUserSideMargin, 300.0), kUserMaxWidth);
        try {
            if (std::abs(page_.Width() - w) > 1.0) page_.Width(w);
        } catch (...) {
        }
        if (std::abs(layout_width_ - w) > 1.5) {
            layout_width_ = w;
            rebuild_grid_();
        }
    }

    void show_loading_() {
        if (!header_host_) return;
        header_host_.Children().Clear();
        StackPanel row;
        row.Orientation(Orientation::Horizontal);
        row.Spacing(10.0);
        row.HorizontalAlignment(HorizontalAlignment::Left);
        row.Children().Append(spinner(22.0));
        TextBlock label = text("正在加载用户主页…", 13.5, false, true);
        label.VerticalAlignment(VerticalAlignment::Center);
        row.Children().Append(label);
        header_host_.Children().Append(row);
    }

    void load_page_(uint32_t page, bool reset) {
        if (!alive_.load()) return;
        if (page == 0) page = 1;
        if (loading_ && !reset) return;
        if (!reset && data_.total_pages > 0 && page > data_.total_pages) return;
        ++gen_;
        const uint64_t gen = gen_;
        loading_ = true;
        error_.clear();
        if (reset) {
            data_ = UserPage{};
            current_page_ = page;
            show_loading_();
            grid_host_.Children().Clear();
            pager_.Visibility(Visibility::Collapsed);
        } else {
            pager_.Visibility(Visibility::Collapsed);
        }

        AppServices* svc = &host().services();
        const std::string id = user_id_;
        auto weak = weak_from_this();
        std::thread([weak, svc, id, page, gen]() {
            try {
                UserPage result = svc->get_user(id, page);
                ui_post([weak, gen, result = std::move(result)]() mutable {
                    if (auto self = weak.lock()) {
                        if (!self->alive_.load() || self->gen_ != gen) return;
                        self->on_loaded_(std::move(result));
                    }
                });
            } catch (const AppError& e) {
                std::string message = e.message();
                ui_post([weak, gen, message]() {
                    if (auto self = weak.lock()) {
                        if (!self->alive_.load() || self->gen_ != gen) return;
                        self->on_failed_(message);
                    }
                });
            } catch (const std::exception& e) {
                std::string message = e.what();
                ui_post([weak, gen, message]() {
                    if (auto self = weak.lock()) {
                        if (!self->alive_.load() || self->gen_ != gen) return;
                        self->on_failed_(message);
                    }
                });
            } catch (...) {
                ui_post([weak, gen]() {
                    if (auto self = weak.lock()) {
                        if (!self->alive_.load() || self->gen_ != gen) return;
                        self->on_failed_("加载失败，请稍后重试。");
                    }
                });
            }
        }).detach();
    }

    void on_loaded_(UserPage page) {
        loading_ = false;
        data_ = std::move(page);
        if (data_.user_id.empty()) data_.user_id = user_id_;
        current_page_ = data_.page > 0 ? data_.page : 1;
        render_header_();
        rebuild_grid_();
        try {
            scroll_.ScrollToVerticalOffset(0.0);
        } catch (...) {
        }
        if (data_.total_pages > 1) {
            prev_button_.IsEnabled(current_page_ > 1);
            next_button_.IsEnabled(data_.total_pages == 0 || current_page_ < data_.total_pages);
            page_label_.Text(hs("第 " + std::to_string(current_page_) + " / " +
                                std::to_string(std::max<uint32_t>(data_.total_pages, 1)) + " 页"));
            pager_.Visibility(Visibility::Visible);
        } else {
            pager_.Visibility(Visibility::Collapsed);
        }
    }

    void on_failed_(const std::string& message) {
        loading_ = false;
        error_ = message.empty() ? "加载失败，请稍后重试。" : message;
        header_host_.Children().Clear();
        grid_host_.Children().Clear();
        pager_.Visibility(Visibility::Collapsed);
        StackPanel box;
        box.Spacing(10.0);
        box.HorizontalAlignment(HorizontalAlignment::Left);
        box.Children().Append(text("用户主页加载失败", 16.0, true, false));
        box.Children().Append(text(error_, 13.0, false, true));
        auto weak = weak_from_this();
        Button retry = ghost_button("重试", 13.0);
        retry.HorizontalAlignment(HorizontalAlignment::Left);
        on_click(retry, [weak]() {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->load_page_(self->current_page_ ? self->current_page_ : 1, true);
            }
        });
        box.Children().Append(retry);
        header_host_.Children().Append(card(box, 12.0, 16.0));
    }

    UIElement build_avatar_(const std::string& url, const std::string& name, double size) {
        if (!url.empty()) return round_image(url, size, size, size / 2.0);
        auto const pal = palette();
        Border b;
        b.Width(size);
        b.Height(size);
        b.CornerRadius(CornerRadius{static_cast<float>(size / 2.0), static_cast<float>(size / 2.0),
                                    static_cast<float>(size / 2.0), static_cast<float>(size / 2.0)});
        b.Background(brush(pal.accent_soft));
        b.VerticalAlignment(VerticalAlignment::Top);
        std::wstring w = wstr(name);
        std::wstring initial = w.empty() ? L"?" : w.substr(0, 1);
        TextBlock t = text(utf8(initial), std::max(14.0, size * 0.38), true, false);
        t.Foreground(brush(pal.accent));
        t.HorizontalAlignment(HorizontalAlignment::Center);
        t.VerticalAlignment(VerticalAlignment::Center);
        t.TextAlignment(TextAlignment::Center);
        b.Child(t);
        return b;
    }

    void render_header_() {
        if (!header_host_) return;
        header_host_.Children().Clear();
        StackPanel inner;
        inner.Spacing(2.0);

        Grid row;
        row.ColumnSpacing(18.0);
        row.ColumnDefinitions().Append(user_col_def(GridLength{0, GridUnitType::Auto}));
        row.ColumnDefinitions().Append(user_col_def(GridLength{1, GridUnitType::Star}));

        row.Children().Append(build_avatar_(data_.avatar_url, data_.name, 84.0));

        StackPanel info;
        info.Spacing(6.0);
        info.VerticalAlignment(VerticalAlignment::Center);
        std::string name = data_.name.empty() ? ("用户 " + user_id_) : data_.name;
        TextBlock heading_text = heading(name, 24.0);
        heading_text.TextWrapping(TextWrapping::Wrap);
        heading_text.IsTextSelectionEnabled(true);
        info.Children().Append(heading_text);

        TextBlock id_line = text("@" + (data_.user_id.empty() ? user_id_ : data_.user_id), 13.0, false, true);
        info.Children().Append(id_line);

        std::string stats = format_count(data_.subscriber_count) + " 位订阅者";
        if (data_.video_count > 0) stats += "  ·  " + format_count(data_.video_count) + " 部影片";
        info.Children().Append(text(stats, 13.0, false, true));

        Grid::SetColumn(info, 1);
        row.Children().Append(info);
        inner.Children().Append(row);
        header_host_.Children().Append(card(inner, 14.0, 18.0));
    }

    Button make_video_card_(const HanimeInfo& item, double width) {
        auto const pal = palette();
        auto weak = weak_from_this();
        const double cover_w = std::max(120.0, width - 16.0);
        const double cover_h = std::round(cover_w * 9.0 / 16.0);

        StackPanel body;
        body.Spacing(6.0);
        body.Children().Append(round_image(item.cover_url, cover_w, cover_h, 8.0));

        TextBlock title = text(item.title.empty() ? std::string("未命名作品") : item.title, 14.0, true, false);
        title.TextWrapping(TextWrapping::Wrap);
        title.MaxLines(2);
        title.TextTrimming(TextTrimming::CharacterEllipsis);
        title.LineHeight(20.0);
        title.Height(40.0);
        body.Children().Append(title);

        std::string meta;
        if (item.duration && !item.duration->empty()) meta += *item.duration;
        if (item.views && !item.views->empty()) {
            if (!meta.empty()) meta += "  ·  ";
            meta += *item.views;
        }
        if (item.upload_time && !item.upload_time->empty()) {
            if (!meta.empty()) meta += "  ·  ";
            meta += *item.upload_time;
        }
        if (!meta.empty()) body.Children().Append(text(meta, 12.0, false, true));

        Button card_button;
        card_button.Content(body);
        card_button.Width(width);
        card_button.MinWidth(0);
        card_button.MinHeight(0);
        card_button.Padding(Thickness{8, 8, 8, 10});
        card_button.HorizontalAlignment(HorizontalAlignment::Stretch);
        card_button.VerticalAlignment(VerticalAlignment::Top);
        card_button.HorizontalContentAlignment(HorizontalAlignment::Stretch);
        card_button.VerticalContentAlignment(VerticalAlignment::Top);
        card_button.Background(brush(pal.card));
        card_button.BorderBrush(brush(pal.border));
        card_button.BorderThickness(Thickness{1, 1, 1, 1});
        card_button.CornerRadius(CornerRadius{8, 8, 8, 8});
        auto res = card_button.Resources();
        res.Insert(box_value(L"ButtonBackgroundPointerOver"), brush(pal.card_hover));
        res.Insert(box_value(L"ButtonBackgroundPressed"), brush(pal.card_pressed));
        res.Insert(box_value(L"ButtonBorderBrushPointerOver"), brush(pal.border));
        res.Insert(box_value(L"ButtonBorderBrushPressed"), brush(pal.border));
        if (!item.video_code.empty()) {
            const std::string target = item.video_code;
            on_click(card_button, [weak, target]() {
                if (auto self = weak.lock()) {
                    if (self->alive_.load()) host().open_video(target);
                }
            });
        }
        return card_button;
    }

    void rebuild_grid_() {
        if (!grid_host_) return;
        grid_host_.Children().Clear();
        if (data_.videos.empty()) {
            if (!loading_ && error_.empty()) {
                grid_host_.Children().Append(text("这个用户还没有投稿作品。", 14.0, false, true));
            }
            return;
        }
        const double w = page_ && page_.Width() > 100.0 ? page_.Width() : 900.0;
        const double gap = 16.0;
        int cols = static_cast<int>((w + gap) / (236.0 + gap));
        cols = std::max(1, std::min(6, cols));
        const double cw = std::max(160.0, std::floor((w - gap * (cols - 1)) / cols));

        Grid grid;
        grid.ColumnSpacing(gap);
        grid.RowSpacing(gap);
        for (int c = 0; c < cols; ++c) {
            grid.ColumnDefinitions().Append(user_col_def(GridLength{1, GridUnitType::Star}));
        }
        const size_t rows = (data_.videos.size() + static_cast<size_t>(cols) - 1) / static_cast<size_t>(cols);
        for (size_t r = 0; r < rows; ++r) {
            grid.RowDefinitions().Append(user_row_def(GridLength{0, GridUnitType::Auto}));
        }
        for (size_t i = 0; i < data_.videos.size(); ++i) {
            Button card_button = make_video_card_(data_.videos[i], cw);
            Grid::SetColumn(card_button, static_cast<int>(i % static_cast<size_t>(cols)));
            Grid::SetRow(card_button, static_cast<int>(i / static_cast<size_t>(cols)));
            grid.Children().Append(card_button);
        }
        grid_host_.Children().Append(grid);
    }

    std::string user_id_;
    StackPanel page_{nullptr};
    ScrollViewer scroll_{nullptr};
    StackPanel header_host_{nullptr};
    StackPanel grid_host_{nullptr};
    StackPanel pager_{nullptr};
    Button prev_button_{nullptr};
    Button next_button_{nullptr};
    TextBlock page_label_{nullptr};
    Grid root_{nullptr};

    std::atomic<bool> alive_{true};
    bool started_ = false;
    bool loading_ = false;
    uint64_t gen_ = 0;
    std::string error_;
    UserPage data_{};
    uint32_t current_page_ = 0;
    double layout_width_ = -1.0;
};

}  // namespace

std::shared_ptr<View> make_user_view(const std::string& user_id) {
    auto view = std::make_shared<UserView>(user_id);
    view->Initialize();
    return view;
}

}  // namespace hanime::ui
