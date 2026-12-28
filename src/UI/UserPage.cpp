// UserPage.cpp — uploader homepage ("用户主页"), modelled after hanime1.me/user/<id>.
//
// Layout:
//   - A persistent dark gradient profile header (avatar, name, stats, subscribe, share).
//   - A tab bar: 首页 / 视频 / 播放清单 + search. Switching tabs only replaces the
//     content area; the header is never rebuilt, so the avatar/cover does not reload.
//   - 首页 = 视频 section + 播放清单 section, each with a "查看更多" link.
//   - 视频 / 播放清单 = sortable, paginated card grids.
//   - Below 768 px the header, tabs, spacing and two-column grids follow the site's mobile CSS.
#include "pch.h"
#include "Views.h"
#include "Ui.h"
#include "VideoCard.h"
#include "VideoItems.h"
#include "AppContext.h"

#include "hanime/Error.h"
#include "hanime/Models.h"
#include "hanime/Service.h"

#include <winrt/Windows.ApplicationModel.DataTransfer.h>

#include <algorithm>
#include <array>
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
using namespace winrt::Microsoft::UI::Xaml::Media::Imaging;
using winrt::Windows::Foundation::IInspectable;
using winrt::Windows::UI::Text::FontWeights;
using winrt::box_value;

constexpr double kProfileContentMax = 1200.0;

// Font Awesome Free 5.15.4 magnifier (CC BY 4.0), the site's user-page search icon.
constexpr wchar_t kSearchPath[] =
    L"M505 442.7L405.3 343c-4.5-4.5-10.6-7-17-7H372c27.6-35.3 44-79.7 44-128C416 93.1 322.9 0 "
    L"208 0S0 93.1 0 208s93.1 208 208 208c48.3 0 92.7-16.4 128-44v16.3c0 6.4 2.5 12.5 7 17l99.7 "
    L"99.7c9.4 9.4 24.6 9.4 33.9 0l28.3-28.3c9.4-9.4 9.4-24.6.1-34zM208 336c-70.7 0-128-57.2-128-128 "
    L"0-70.7 57.2-128 128-128 70.7 0 128 57.2 128 128 0 70.7-57.2 128-128 128z";

Geometry search_geometry() {
    try {
        // Same markup conversion used by XAML Geometry Data attributes; the geometry must not be
        // taken from a temporary loaded control because that owner is destroyed.
        return winrt::Microsoft::UI::Xaml::Markup::XamlBindingHelper::ConvertValue(
                   winrt::xaml_typename<Geometry>(), box_value(winrt::hstring(kSearchPath)))
            .try_as<Geometry>();
    } catch (...) {
        return nullptr;
    }
}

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

// The public site formats profile counters with thousands separators (e.g. "4,797").
std::string comma_number(int64_t value) {
    std::string digits = std::to_string(std::max<int64_t>(0, value));
    std::string out;
    out.reserve(digits.size() + digits.size() / 3);
    const size_t first = digits.size() % 3;
    for (size_t i = 0; i < digits.size(); ++i) {
        if (i != 0 && (i - first) % 3 == 0) out.push_back(',');
        out.push_back(digits[i]);
    }
    return out;
}

struct TabState {
    UserPage data{};
    uint32_t page = 1;
    bool loaded = false;
    bool loading = false;
    std::string error;
    uint64_t request = 0;
    UserSort sort = UserSort::Latest;
    UserFilter filter = UserFilter::Video;
};

struct TabControl {
    Button button{nullptr};
    TextBlock label{nullptr};
    Border indicator{nullptr};
};

enum class UserTabKind { Home, Videos, Playlists, Histories, Favorites, Likes, Comments };

struct UserTabDef {
    UserTabKind kind;
    const char* label;
};

UserSection section_for(UserTabKind kind) {
    switch (kind) {
        case UserTabKind::Videos: return UserSection::Videos;
        case UserTabKind::Playlists: return UserSection::Playlists;
        case UserTabKind::Histories: return UserSection::Histories;
        case UserTabKind::Favorites: return UserSection::Favorites;
        case UserTabKind::Likes: return UserSection::Likes;
        case UserTabKind::Comments: return UserSection::Comments;
        default: return UserSection::Home;
    }
}

constexpr size_t kMaxTabs = 7;

class UserView final : public View, public std::enable_shared_from_this<UserView> {
public:
    explicit UserView(std::string user_id) : user_id_(std::move(user_id)) {}
    void Initialize() { build(); }

    UIElement Root() override { return root_; }

    void OnNavigatedTo() override {
        if (started_) return;
        started_ = true;
        load_tab_(0, 1, true);
    }

    void OnNavigatedFrom() override {
        alive_ = false;
        for (auto& tab : tabs_) ++tab.request;
        ++subscribe_request_;
    }

private:
    static constexpr int kHomeTab = 0;
    static constexpr size_t kHomePreviewLimit = 10;

    // ------------------------------------------------------------------ build
    void build() {
        auto const pal = palette();
        auto weak = weak_from_this();
        root_ = Grid{};
        root_.Background(brush(pal.bg));

        page_ = StackPanel{};
        page_.HorizontalAlignment(HorizontalAlignment::Stretch);

        scroll_ = ScrollViewer{};
        scroll_.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
        scroll_.HorizontalScrollMode(ScrollMode::Disabled);
        scroll_.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
        scroll_.VerticalScrollMode(ScrollMode::Auto);
        scroll_.Content(page_);
        root_.Children().Append(scroll_);

        // Header + nav share one cover backdrop, like the site's #playlist-headings-wrapper:
        // the avatar fills the wrapper blurred/darkened and fades into #141414 towards the
        // bottom (mask-image: linear-gradient(180deg, #000 0 50%, transparent)).
        header_area_ = Grid{};
        header_area_.Background(brush(0x141414));

        backdrop_ = Border{};
        backdrop_.HorizontalAlignment(HorizontalAlignment::Stretch);
        backdrop_.VerticalAlignment(VerticalAlignment::Stretch);
        backdrop_.IsHitTestVisible(false);
        header_area_.Children().Append(backdrop_);

        Border scrim;
        scrim.IsHitTestVisible(false);
        LinearGradientBrush fade;
        fade.StartPoint(winrt::Windows::Foundation::Point{0.0, 0.0});
        fade.EndPoint(winrt::Windows::Foundation::Point{0.0, 1.0});
        auto add_stop = [&fade](double offset, winrt::Windows::UI::Color c) {
            GradientStop stop;
            stop.Color(c);
            stop.Offset(offset);
            fade.GradientStops().Append(stop);
        };
        // brightness(.5) over the top half, then fade to the wrapper's #141414 background.
        add_stop(0.00, color(0x000000, 0.5));
        add_stop(0.50, color(0x000000, 0.5));
        add_stop(1.00, color(0x141414, 1.0));
        scrim.Background(fade);
        header_area_.Children().Append(scrim);

        auto top = StackPanel{};
        header_host_ = StackPanel{};
        nav_host_ = Border{};
        nav_host_.Visibility(Visibility::Collapsed);
        top.Children().Append(header_host_);
        top.Children().Append(nav_host_);
        header_area_.Children().Append(top);
        page_.Children().Append(header_area_);

        content_host_ = StackPanel{};
        content_host_.HorizontalAlignment(HorizontalAlignment::Center);
        content_host_.Visibility(Visibility::Collapsed);
        page_.Children().Append(content_host_);

        root_.SizeChanged([weak](IInspectable const&, auto const& args) {
            if (auto self = weak.lock()) {
                if (self->alive_.load()) self->apply_layout_(args.NewSize().Width);
            }
        });

        show_initial_loading_();
    }

    // XAML has no CSS blur filter. Decoding the avatar at a tiny width and letting the
    // ImageBrush scale it up approximates the site's blur(50px) for a fraction of the cost.
    void apply_backdrop_() {
        if (!backdrop_) return;
        const std::string& url = profile_.avatar_url;
        if (url.empty()) {
            backdrop_.Background(nullptr);
            return;
        }
        try {
            const std::string local = host().media().proxify(url);
            if (local.empty()) {
                backdrop_.Background(nullptr);
                return;
            }
            BitmapImage bmp;
            bmp.DecodePixelWidth(24);
            bmp.UriSource(winrt::Windows::Foundation::Uri(hs(local)));
            ImageBrush fill;
            fill.ImageSource(bmp);
            fill.Stretch(Stretch::UniformToFill);
            backdrop_.Background(fill);
        } catch (...) {
            backdrop_.Background(nullptr);
        }
    }

    // ------------------------------------------------------------------ layout
    double desktop_padding_(double root_width) const {
        return std::max(24.0, root_width * 0.04);
    }

    double desktop_content_width_(double root_width) const {
        const double pad = desktop_padding_(root_width);
        return std::max(240.0, std::min(root_width - 2.0 * pad, kProfileContentMax));
    }

    double content_width_() const {
        if (mobile_) return std::max(240.0, layout_root_width_);
        return desktop_content_width_(layout_root_width_);
    }

    double grid_width_() const {
        if (mobile_) return std::max(180.0, layout_root_width_ - 14.0);
        return content_width_();
    }

    void apply_layout_(double width) {
        if (width <= 0.0) return;
        const bool new_mobile = width < 768.0;
        const bool changed = std::abs(layout_root_width_ - width) > 0.75 || mobile_ != new_mobile;
        if (!changed) return;
        layout_root_width_ = width;
        mobile_ = new_mobile;
        if (profile_loaded_) {
            render_header_();
            if (content_host_.Visibility() == Visibility::Visible) render_body_();
        } else if (!initial_failed_) {
            show_initial_loading_();
        } else {
            show_initial_error_(initial_error_);
        }
    }

    // ------------------------------------------------------------------ header
    void show_initial_loading_() {
        if (!header_host_) return;
        header_host_.Children().Clear();
        nav_host_.Visibility(Visibility::Collapsed);
        content_host_.Visibility(Visibility::Collapsed);
        header_host_.Padding(Thickness{24, 75, 24, 48});
        StackPanel row;
        row.Orientation(Orientation::Horizontal);
        row.Spacing(10.0);
        row.HorizontalAlignment(HorizontalAlignment::Center);
        row.Children().Append(spinner(22.0));
        TextBlock label = text("正在加载用户主页…", 13.5, false, false);
        label.Foreground(brush(0xFFFFFF, 0.78));
        label.VerticalAlignment(VerticalAlignment::Center);
        row.Children().Append(label);
        header_host_.Children().Append(row);
    }

    void show_initial_error_(const std::string& message) {
        if (!header_host_) return;
        header_host_.Children().Clear();
        nav_host_.Visibility(Visibility::Collapsed);
        content_host_.Visibility(Visibility::Collapsed);
        const double pad = mobile_ ? 15.0 : desktop_padding_(layout_root_width_);
        header_host_.Padding(Thickness{pad, mobile_ ? 50.0 : 95.0, pad, 32.0});
        StackPanel box;
        box.Spacing(10.0);
        box.HorizontalAlignment(HorizontalAlignment::Center);
        TextBlock title = text("用户主页加载失败", 17.0, true, false);
        title.Foreground(brush(0xFFFFFF));
        TextBlock detail = text(message, 13.0, false, false);
        detail.Foreground(brush(0xFFFFFF, 0.72));
        detail.TextWrapping(TextWrapping::Wrap);
        detail.TextAlignment(TextAlignment::Center);
        box.Children().Append(title);
        box.Children().Append(detail);
        auto weak = weak_from_this();
        Button retry = button("重试", true, 13.0);
        retry.HorizontalAlignment(HorizontalAlignment::Center);
        on_click(retry, [weak]() {
            if (auto self = weak.lock()) {
                if (!self->alive_.load()) return;
                self->initial_failed_ = false;
                self->initial_error_.clear();
                self->show_initial_loading_();
                self->load_tab_(0, 1, true);
            }
        });
        box.Children().Append(retry);
        header_host_.Children().Append(box);
    }

    void render_header_() {
        if (!header_host_ || !nav_host_) return;
        if (!profile_loaded_) return;
        if (backdrop_url_ != profile_.avatar_url) {
            backdrop_url_ = profile_.avatar_url;
            apply_backdrop_();
        }
        header_host_.Children().Clear();
        tab_controls_ = {};

        const double root_width = layout_root_width_;
        const double pad = mobile_ ? 15.0 : desktop_padding_(root_width);
        const double inner_width =
            mobile_ ? std::max(240.0, root_width - 30.0) : desktop_content_width_(root_width);
        header_host_.Padding(Thickness{pad, mobile_ ? 50.0 : 95.0, pad, mobile_ ? 8.0 : 20.0});

        std::string display_name = profile_.name.empty() ? ("用户 " + user_id_) : profile_.name;
        std::string display_id = profile_.user_id.empty() ? user_id_ : profile_.user_id;

        Grid avatar_info;
        avatar_info.Width(inner_width);
        avatar_info.HorizontalAlignment(HorizontalAlignment::Center);
        avatar_info.ColumnSpacing(mobile_ ? 12.0 : 16.0);
        avatar_info.ColumnDefinitions().Append(user_col_def(GridLength{0, GridUnitType::Auto}));
        avatar_info.ColumnDefinitions().Append(user_col_def(GridLength{1, GridUnitType::Star}));

        const double avatar_size = mobile_ ? 70.0 : 150.0;
        UIElement avatar = build_avatar_(profile_.avatar_url, display_name, avatar_size,
                                         mobile_ ? avatar_size / 2.0 : 10.0);
        avatar_info.Children().Append(avatar);

        StackPanel info;
        info.VerticalAlignment(VerticalAlignment::Center);
        info.Spacing(0.0);

        TextBlock name_text;
        name_text.Text(hs(display_name));
        name_text.TextWrapping(TextWrapping::Wrap);
        name_text.FontSize(mobile_ ? 25.0 : 36.0);
        name_text.FontWeight(FontWeights::Bold());
        name_text.Foreground(brush(0xFFFFFF));
        name_text.LineHeight(mobile_ ? 31.0 : 44.0);
        name_text.IsTextSelectionEnabled(true);
        info.Children().Append(name_text);

        if (mobile_) {
            TextBlock id_text;
            id_text.Text(hs("@" + display_id));
            id_text.FontSize(13.0);
            id_text.FontWeight(FontWeights::SemiBold());
            id_text.Foreground(brush(0xFFFFFF, 0.92));
            id_text.Margin(Thickness{0, 5, 0, 0});
            info.Children().Append(id_text);

            TextBlock stats_text;
            stats_text.Text(hs(comma_number(profile_.subscriber_count) + " 位订阅者 \xC2\xB7 " +
                               comma_number(profile_.video_count) + " 个视频"));
            stats_text.FontSize(12.0);
            stats_text.Foreground(brush(0xFFFFFF, 0.76));
            stats_text.Margin(Thickness{0, 2, 0, 0});
            info.Children().Append(stats_text);
        } else {
            TextBlock stats_text;
            stats_text.Text(hs("@" + display_id + " \xC2\xB7 " +
                               comma_number(profile_.subscriber_count) + " 位订阅者 \xC2\xB7 " +
                               comma_number(profile_.video_count) + " 个视频"));
            stats_text.FontSize(15.0);
            stats_text.Foreground(brush(0xFFFFFF, 0.82));
            stats_text.Margin(Thickness{0, 10, 0, 16});
            stats_text.TextWrapping(TextWrapping::Wrap);
            info.Children().Append(stats_text);

            StackPanel actions;
            actions.Orientation(Orientation::Horizontal);
            actions.Spacing(8.0);
            if (profile_.can_subscribe) append_subscribe_button_(actions, false);
            append_share_button_(actions, false);
            info.Children().Append(actions);
        }

        Grid::SetColumn(info, 1);
        avatar_info.Children().Append(info);
        header_host_.Children().Append(avatar_info);

        if (mobile_ && profile_.can_subscribe) {
            auto actions = Grid{};
            actions.Width(inner_width);
            actions.HorizontalAlignment(HorizontalAlignment::Center);
            actions.ColumnSpacing(8.0);
            actions.Margin(Thickness{0, 15, 0, 0});
            actions.ColumnDefinitions().Append(user_col_def(GridLength{1, GridUnitType::Star}));
            actions.ColumnDefinitions().Append(user_col_def(GridLength{1, GridUnitType::Star}));
            append_subscribe_button_(actions, true);
            append_share_button_(actions, true);
            header_host_.Children().Append(actions);
        } else if (mobile_) {
            auto actions = Grid{};
            actions.Width(inner_width);
            actions.HorizontalAlignment(HorizontalAlignment::Center);
            actions.Margin(Thickness{0, 15, 0, 0});
            actions.ColumnDefinitions().Append(user_col_def(GridLength{1, GridUnitType::Star}));
            append_share_button_(actions, true);
            header_host_.Children().Append(actions);
        }

        build_nav_();
        nav_host_.Visibility(Visibility::Visible);
        content_host_.Visibility(Visibility::Visible);
        update_tabs_();
    }

    UIElement build_avatar_(const std::string& url, const std::string& name, double size,
                            double radius) {
        if (!url.empty()) return round_image(url, size, size, radius);
        Border b;
        b.Width(size);
        b.Height(size);
        b.CornerRadius(CornerRadius{static_cast<float>(radius), static_cast<float>(radius),
                                    static_cast<float>(radius), static_cast<float>(radius)});
        b.Background(brush(0x3A2A39));
        b.VerticalAlignment(VerticalAlignment::Top);
        std::wstring w = wstr(name);
        std::wstring initial = w.empty() ? L"?" : w.substr(0, 1);
        TextBlock t = text(utf8(initial), std::max(14.0, size * 0.38), true, false);
        t.Foreground(brush(0xFFFFFF));
        t.HorizontalAlignment(HorizontalAlignment::Center);
        t.VerticalAlignment(VerticalAlignment::Center);
        t.TextAlignment(TextAlignment::Center);
        b.Child(t);
        return b;
    }

    void append_subscribe_button_(Panel parent, bool stretch) {
        auto weak = weak_from_this();
        Button subscribe = Button{};
        subscribe.Content(box_value(hs(subscribe_busy_ ? "处理中…"
                                                        : (profile_.is_subscribed ? "已订阅" : "订阅"))));
        subscribe.FontSize(14.0);
        subscribe.FontWeight(FontWeights::SemiBold());
        subscribe.Padding(Thickness{16, 7, 16, 7});
        subscribe.MinWidth(0);
        subscribe.MinHeight(0);
        subscribe.Height(36.0);
        subscribe.CornerRadius(CornerRadius{18, 18, 18, 18});
        subscribe.Background(brush(0xFFFFFF));
        subscribe.Foreground(brush(0x111111));
        subscribe.BorderThickness(Thickness{0, 0, 0, 0});
        subscribe.IsEnabled(!subscribe_busy_);
        subscribe.HorizontalAlignment(stretch ? HorizontalAlignment::Stretch : HorizontalAlignment::Left);
        if (!stretch) subscribe.MinWidth(84.0);
        auto res = subscribe.Resources();
        res.Insert(box_value(L"ButtonBackgroundPointerOver"), brush(0xF2F2F2));
        res.Insert(box_value(L"ButtonBackgroundPressed"), brush(0xDDDDDD));
        res.Insert(box_value(L"ButtonBackgroundDisabled"), brush(0xFFFFFF, 0.72));
        res.Insert(box_value(L"ButtonForegroundPointerOver"), brush(0x111111));
        res.Insert(box_value(L"ButtonForegroundPressed"), brush(0x111111));
        res.Insert(box_value(L"ButtonForegroundDisabled"), brush(0x111111, 0.65));
        res.Insert(box_value(L"ButtonBorderBrushPointerOver"), brush(0xFFFFFF, 0.0));
        res.Insert(box_value(L"ButtonBorderBrushPressed"), brush(0xFFFFFF, 0.0));
        on_click(subscribe, [weak]() {
            if (auto self = weak.lock()) self->toggle_subscribe_();
        });
        if (stretch) {
            Grid::SetColumn(subscribe, 0);
            if (auto grid = parent.try_as<Grid>()) grid.Children().Append(subscribe);
            else parent.Children().Append(subscribe);
        } else {
            parent.Children().Append(subscribe);
        }
    }

    void append_share_button_(Panel parent, bool stretch) {
        auto weak = weak_from_this();
        Button share = Button{};
        share.Content(box_value(hs("分享")));
        share.FontSize(14.0);
        share.FontWeight(FontWeights::SemiBold());
        share.Padding(Thickness{16, 7, 16, 7});
        share.MinWidth(0);
        share.MinHeight(0);
        share.Height(36.0);
        share.CornerRadius(CornerRadius{18, 18, 18, 18});
        share.Background(brush(0xFFFFFF, 0.15));
        share.Foreground(brush(0xFFFFFF));
        share.BorderThickness(Thickness{0, 0, 0, 0});
        share.HorizontalAlignment(stretch ? HorizontalAlignment::Stretch : HorizontalAlignment::Left);
        if (!stretch) share.MinWidth(84.0);
        auto res = share.Resources();
        res.Insert(box_value(L"ButtonBackgroundPointerOver"), brush(0xFFFFFF, 0.20));
        res.Insert(box_value(L"ButtonBackgroundPressed"), brush(0xFFFFFF, 0.25));
        res.Insert(box_value(L"ButtonForegroundPointerOver"), brush(0xFFFFFF));
        res.Insert(box_value(L"ButtonForegroundPressed"), brush(0xFFFFFF));
        res.Insert(box_value(L"ButtonBorderBrushPointerOver"), brush(0xFFFFFF, 0.0));
        res.Insert(box_value(L"ButtonBorderBrushPressed"), brush(0xFFFFFF, 0.0));
        on_click(share, [weak]() {
            if (auto self = weak.lock()) self->copy_share_link_();
        });
        if (stretch) {
            if (auto grid = parent.try_as<Grid>()) {
                if (grid.ColumnDefinitions().Size() > 1) Grid::SetColumn(share, 1);
                grid.Children().Append(share);
            } else {
                parent.Children().Append(share);
            }
        } else {
            parent.Children().Append(share);
        }
    }

    void build_nav_() {
        nav_host_.Child(nullptr);
        nav_host_.Background(brush(0x000000, 0.0));
        nav_host_.BorderBrush(brush(0xFFFFFF, 0.12));
        nav_host_.BorderThickness(Thickness{0, 0, 0, 1});

        const double root_width = layout_root_width_;
        const double inner_width =
            mobile_ ? std::max(240.0, root_width - 30.0) : desktop_content_width_(root_width);
        // The tab row starts at the avatar's left edge, including when the profile content is
        // capped at kProfileContentMax and centered in a wide window.
        const double content_left =
            mobile_ ? (root_width - inner_width) / 2.0
                    : std::max(0.0, (root_width - inner_width) / 2.0);

        ScrollViewer tab_scroll;
        tab_scroll.HorizontalScrollBarVisibility(ScrollBarVisibility::Hidden);
        tab_scroll.HorizontalScrollMode(ScrollMode::Auto);
        tab_scroll.VerticalScrollBarVisibility(ScrollBarVisibility::Disabled);
        tab_scroll.VerticalScrollMode(ScrollMode::Disabled);
        tab_scroll.Width(root_width);
        tab_scroll.HorizontalAlignment(HorizontalAlignment::Left);
        tab_scroll.HorizontalContentAlignment(HorizontalAlignment::Left);
        tab_scroll.VerticalContentAlignment(VerticalAlignment::Top);

        StackPanel tabs;
        tabs.Orientation(Orientation::Horizontal);
        tabs.Spacing(24.0);
        tabs.Padding(Thickness{content_left, 0, content_left, 0});
        tabs.HorizontalAlignment(HorizontalAlignment::Left);
        tabs.VerticalAlignment(VerticalAlignment::Top);

        for (int i = 0; i < static_cast<int>(tab_defs_.size()); ++i) {
            TextBlock label;
            label.Text(hs(tab_defs_[static_cast<size_t>(i)].label));
            label.FontSize(mobile_ ? 14.0 : 15.0);
            label.Foreground(brush(0xFFFFFF, 0.68));
            label.VerticalAlignment(VerticalAlignment::Bottom);

            Border indicator;
            indicator.Height(3.0);
            indicator.CornerRadius(CornerRadius{2, 2, 0, 0});
            indicator.Background(brush(0xFFFFFF));
            indicator.Margin(Thickness{0, 9, 0, 0});
            indicator.HorizontalAlignment(HorizontalAlignment::Stretch);
            // Keep the indicator in layout even when idle: its 12 px row is always reserved, so
            // inactive labels share the selected label's baseline instead of dropping lower.
            indicator.Visibility(Visibility::Visible);
            indicator.Opacity(0.0);

            StackPanel content;
            content.VerticalAlignment(VerticalAlignment::Bottom);
            content.Children().Append(label);
            content.Children().Append(indicator);

            Button tab;
            tab.Content(content);
            tab.Height(mobile_ ? 43.0 : 46.0);
            tab.MinWidth(0);
            tab.MinHeight(0);
            tab.Padding(Thickness{0, 0, 0, 0});
            tab.Background(brush(0x000000, 0.0));
            tab.BorderThickness(Thickness{0, 0, 0, 0});
            tab.CornerRadius(CornerRadius{0, 0, 0, 0});
            tab.HorizontalContentAlignment(HorizontalAlignment::Center);
            tab.VerticalContentAlignment(VerticalAlignment::Bottom);
            auto res = tab.Resources();
            res.Insert(box_value(L"ButtonBackgroundPointerOver"), brush(0xFFFFFF, 0.0));
            res.Insert(box_value(L"ButtonBackgroundPressed"), brush(0xFFFFFF, 0.0));
            res.Insert(box_value(L"ButtonBorderBrushPointerOver"), brush(0xFFFFFF, 0.0));
            res.Insert(box_value(L"ButtonBorderBrushPressed"), brush(0xFFFFFF, 0.0));
            auto weak = weak_from_this();
            on_click(tab, [weak, i]() {
                if (auto self = weak.lock()) self->switch_tab_(i);
            });
            tab.PointerEntered([weak, i, indicator](IInspectable const&, auto const&) {
                if (auto self = weak.lock(); self && i != self->active_tab_) {
                    indicator.Opacity(0.5);
                }
            });
            tab.PointerExited([weak, i, indicator](IInspectable const&, auto const&) {
                if (auto self = weak.lock(); self && i != self->active_tab_) {
                    indicator.Opacity(0.0);
                }
            });
            tabs.Children().Append(tab);
            tab_controls_[static_cast<size_t>(i)] = TabControl{tab, label, indicator};
        }

        Button search = Button{};
        winrt::Microsoft::UI::Xaml::Shapes::Path search_glyph;
        search_glyph.Data(search_geometry());
        search_glyph.Fill(brush(0xFFFFFF));
        search_glyph.Width(mobile_ ? 17.0 : 18.0);
        search_glyph.Height(mobile_ ? 17.0 : 18.0);
        search_glyph.Stretch(Stretch::Uniform);
        search_glyph.HorizontalAlignment(HorizontalAlignment::Center);
        search_glyph.VerticalAlignment(VerticalAlignment::Center);
        Border search_indicator;
        search_indicator.Height(3.0);
        search_indicator.CornerRadius(CornerRadius{2, 2, 0, 0});
        search_indicator.Background(brush(0xFFFFFF));
        search_indicator.Margin(Thickness{0, 9, 0, 0});
        search_indicator.Visibility(Visibility::Visible);
        search_indicator.Opacity(0.0);
        StackPanel search_content;
        search_content.VerticalAlignment(VerticalAlignment::Bottom);
        search_content.Children().Append(search_glyph);
        search_content.Children().Append(search_indicator);
        search.Content(search_content);
        search.Width(32.0);
        search.Height(mobile_ ? 43.0 : 46.0);
        search.MinWidth(0);
        search.MinHeight(0);
        search.Padding(Thickness{0, 0, 0, 0});
        search.Background(brush(0x000000, 0.0));
        search.BorderThickness(Thickness{0, 0, 0, 0});
        search.VerticalAlignment(VerticalAlignment::Bottom);
        search.VerticalContentAlignment(VerticalAlignment::Bottom);

        auto res = search.Resources();
        res.Insert(box_value(L"ButtonBackgroundPointerOver"), brush(0xFFFFFF, 0.0));
        res.Insert(box_value(L"ButtonBackgroundPressed"), brush(0xFFFFFF, 0.0));
        res.Insert(box_value(L"ButtonBorderBrushPointerOver"), brush(0xFFFFFF, 0.0));
        res.Insert(box_value(L"ButtonBorderBrushPressed"), brush(0xFFFFFF, 0.0));

        auto weak = weak_from_this();
        on_click(search, [weak]() {
            if (auto self = weak.lock()) {
                const std::string query = self->profile_.name.empty() ? self->user_id_ : self->profile_.name;
                host().open_search(query);
            }
        });
        search.PointerEntered([search_indicator](IInspectable const&, auto const&) {
            search_indicator.Opacity(0.5);
        });
        search.PointerExited([search_indicator](IInspectable const&, auto const&) {
            search_indicator.Opacity(0.0);
        });
        tabs.Children().Append(search);

        tab_scroll.Content(tabs);
        nav_host_.Child(tab_scroll);
    }

    void update_tabs_() {
        for (int i = 0; i < static_cast<int>(tab_defs_.size()); ++i) {
            auto& control = tab_controls_[static_cast<size_t>(i)];
            if (!control.label || !control.indicator) continue;
            const bool active = i == active_tab_;
            control.label.Foreground(brush(0xFFFFFF, active ? 1.0 : 0.68));
            control.label.FontWeight(active ? FontWeights::SemiBold() : FontWeights::Normal());
            control.indicator.Visibility(Visibility::Visible);
            control.indicator.Opacity(active ? 1.0 : 0.0);
            winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(
                control.button, hs(active ? "当前标签页" : "切换标签页"));
        }
    }

    // ------------------------------------------------------------------ actions
    void copy_share_link_() {
        try {
            std::string base = host().services().get_settings().base_url;
            while (!base.empty() && (base.back() == '/' || base.back() == '\\')) base.pop_back();
            if (base.empty()) base = "https://hanime1.me";
            const std::string id = profile_.user_id.empty() ? user_id_ : profile_.user_id;
            const std::string link = base + "/user/" + id;
            winrt::Windows::ApplicationModel::DataTransfer::DataPackage package;
            package.SetText(hs(link));
            winrt::Windows::ApplicationModel::DataTransfer::Clipboard::SetContent(package);
            try {
                winrt::Windows::ApplicationModel::DataTransfer::Clipboard::Flush();
            } catch (...) {
            }
            host().show_toast(L"已复制用户主页链接");
        } catch (...) {
            host().show_toast(L"复制失败，请重试");
        }
    }

    void toggle_subscribe_() {
        if (subscribe_busy_ || !profile_.can_subscribe) return;
        if (!host().services().session().logged_in) {
            host().open_login();
            return;
        }
        const std::string artist_id = profile_.subscribe_artist_id.value_or(std::string{});
        const std::string csrf = profile_.csrf_token.value_or(std::string{});
        const std::string uid = profile_.user_id.empty() ? user_id_ : profile_.user_id;
        if (artist_id.empty() || csrf.empty()) {
            host().show_toast(L"当前无法订阅该用户，请重新加载后再试");
            return;
        }
        const bool target = !profile_.is_subscribed;
        subscribe_busy_ = true;
        ++subscribe_request_;
        const uint64_t req = subscribe_request_;
        render_header_();

        AppServices* svc = &host().services();
        auto weak = weak_from_this();
        std::thread([weak, svc, uid, artist_id, csrf, target, req]() {
            try {
                svc->subscribe_artist(uid, artist_id, target, csrf);
                ui_post([weak, target, req]() {
                    if (auto self = weak.lock()) {
                        if (!self->alive_.load() || self->subscribe_request_ != req) return;
                        self->subscribe_busy_ = false;
                        if (self->profile_.is_subscribed != target) {
                            self->profile_.is_subscribed = target;
                            if (target) {
                                ++self->profile_.subscriber_count;
                            } else if (self->profile_.subscriber_count > 0) {
                                --self->profile_.subscriber_count;
                            }
                        }
                        self->render_header_();
                        host().show_toast(target ? L"已订阅该用户" : L"已取消订阅");
                    }
                });
            } catch (const AppError& e) {
                std::string msg = e.message();
                std::string code = e.code();
                ui_post([weak, msg = std::move(msg), code = std::move(code), req]() {
                    if (auto self = weak.lock()) {
                        if (!self->alive_.load() || self->subscribe_request_ != req) return;
                        self->subscribe_busy_ = false;
                        self->render_header_();
                        host().show_toast(wstr(msg.empty() ? "操作失败，请稍后重试" : msg));
                        if (code == "auth") host().open_login();
                    }
                });
            } catch (const std::exception& e) {
                std::string msg = e.what();
                ui_post([weak, msg = std::move(msg), req]() {
                    if (auto self = weak.lock()) {
                        if (!self->alive_.load() || self->subscribe_request_ != req) return;
                        self->subscribe_busy_ = false;
                        self->render_header_();
                        host().show_toast(wstr(msg.empty() ? "操作失败，请稍后重试" : msg));
                    }
                });
            } catch (...) {
                ui_post([weak, req]() {
                    if (auto self = weak.lock()) {
                        if (!self->alive_.load() || self->subscribe_request_ != req) return;
                        self->subscribe_busy_ = false;
                        self->render_header_();
                        host().show_toast(L"操作失败，请稍后重试");
                    }
                });
            }
        }).detach();
    }

    // ------------------------------------------------------------------ loading
    void load_tab_(int tab, uint32_t page, bool reset) {
        if (!alive_ || tab < 0 || tab >= static_cast<int>(tab_defs_.size())) return;
        auto& state = tabs_[static_cast<size_t>(tab)];
        if (page == 0) page = 1;
        ++state.request;
        const uint64_t req = state.request;
        state.loading = true;
        state.error.clear();
        if (reset) {
            state.data = UserPage{};
            state.loaded = false;
        }
        state.page = page;

        if (active_tab_ == tab) render_body_();
        else if (!profile_loaded_) {
            header_host_.Children().Clear();
            header_host_.Padding(Thickness{24, 75, 24, 48});
            StackPanel row;
            row.Orientation(Orientation::Horizontal);
            row.Spacing(10.0);
            row.HorizontalAlignment(HorizontalAlignment::Center);
            row.Children().Append(spinner(22.0));
            TextBlock label = text("正在加载用户主页…", 13.5, false, false);
            label.Foreground(brush(0xFFFFFF, 0.78));
            label.VerticalAlignment(VerticalAlignment::Center);
            row.Children().Append(label);
            header_host_.Children().Append(row);
        }

        const UserSection section = section_for(tab_defs_[static_cast<size_t>(tab)].kind);
        const UserSort sort = state.sort;
        const UserFilter filter = state.filter;
        const std::string id = user_id_;
        AppServices* svc = &host().services();
        auto weak = weak_from_this();
        std::thread([weak, svc, id, page, tab, section, sort, filter, req]() {
            try {
                UserPage result = svc->get_user(id, page, section, sort, filter);
                ui_post([weak, tab, req, result = std::move(result)]() mutable {
                    if (auto self = weak.lock()) {
                        if (!self->alive_.load()) return;
                        auto& state = self->tabs_[static_cast<size_t>(tab)];
                        if (state.request != req) return;
                        self->on_tab_loaded_(tab, std::move(result));
                    }
                });
            } catch (const AppError& e) {
                std::string message = e.message();
                ui_post([weak, tab, req, message = std::move(message)]() {
                    if (auto self = weak.lock()) {
                        if (!self->alive_.load()) return;
                        auto& state = self->tabs_[static_cast<size_t>(tab)];
                        if (state.request != req) return;
                        self->on_tab_failed_(tab, message);
                    }
                });
            } catch (const std::exception& e) {
                std::string message = e.what();
                ui_post([weak, tab, req, message = std::move(message)]() {
                    if (auto self = weak.lock()) {
                        if (!self->alive_.load()) return;
                        auto& state = self->tabs_[static_cast<size_t>(tab)];
                        if (state.request != req) return;
                        self->on_tab_failed_(tab, message);
                    }
                });
            } catch (...) {
                ui_post([weak, tab, req]() {
                    if (auto self = weak.lock()) {
                        if (!self->alive_.load()) return;
                        auto& state = self->tabs_[static_cast<size_t>(tab)];
                        if (state.request != req) return;
                        self->on_tab_failed_(tab, "加载失败，请稍后重试。");
                    }
                });
            }
        }).detach();
    }

    void take_profile_(const UserPage& page) {
        profile_.user_id = page.user_id.empty() ? user_id_ : page.user_id;
        profile_.name = page.name;
        profile_.avatar_url = page.avatar_url;
        profile_.subscriber_count = page.subscriber_count;
        profile_.video_count = page.video_count;
        profile_.csrf_token = page.csrf_token;
        profile_.subscribe_artist_id = page.subscribe_artist_id;
        profile_.can_subscribe = page.can_subscribe;
        profile_.is_subscribed = page.is_subscribed;
    }

    void on_tab_loaded_(int tab, UserPage result) {
        auto& state = tabs_[static_cast<size_t>(tab)];
        state.loading = false;
        state.error.clear();
        state.loaded = true;
        state.page = result.page > 0 ? result.page : state.page;
        if (result.user_id.empty()) result.user_id = user_id_;
        if (!profile_loaded_) {
            take_profile_(result);
            profile_loaded_ = true;
            initial_failed_ = false;
            initial_error_.clear();
            build_tab_defs_(result);
            render_header_();
        }
        state.data = std::move(result);
        if (active_tab_ == tab) {
            render_body_();
            try {
                scroll_.ScrollToVerticalOffset(0.0);
            } catch (...) {
            }
        }
    }

    void on_tab_failed_(int tab, const std::string& message) {
        auto& state = tabs_[static_cast<size_t>(tab)];
        state.loading = false;
        state.error = message.empty() ? "加载失败，请稍后重试。" : message;
        if (!profile_loaded_) {
            initial_failed_ = true;
            initial_error_ = state.error;
            show_initial_error_(state.error);
            return;
        }
        if (active_tab_ == tab) render_body_();
    }

    void switch_tab_(int tab) {
        if (tab < 0 || tab >= static_cast<int>(tab_defs_.size()) || tab == active_tab_) return;
        active_tab_ = tab;
        update_tabs_();
        render_body_();
        auto& state = tabs_[static_cast<size_t>(tab)];
        if (!state.loaded && !state.loading) load_tab_(tab, 1, true);
        try {
            scroll_.ScrollToVerticalOffset(0.0);
        } catch (...) {
        }
    }

    // ------------------------------------------------------------------ content
    void build_tab_defs_(const UserPage& page) {
        const SessionInfo session = host().services().session();
        const std::string id = page.user_id.empty() ? user_id_ : page.user_id;
        const bool own = session.logged_in && session.user_id && *session.user_id == id;
        if (own) {
            tab_defs_ = {
                {UserTabKind::Home, "首页"},       {UserTabKind::Histories, "观看记录"},
                {UserTabKind::Favorites, "稍后观看"},  {UserTabKind::Likes, "点赞"},
                {UserTabKind::Comments, "评论与回复"}, {UserTabKind::Playlists, "播放清单"},
            };
        } else {
            tab_defs_ = {
                {UserTabKind::Home, "首页"},
                {UserTabKind::Videos, "视频"},
                {UserTabKind::Playlists, "播放清单"},
            };
        }
        for (size_t i = 0; i < tab_defs_.size(); ++i) {
            if (tab_defs_[i].kind == UserTabKind::Comments) tabs_[i].filter = UserFilter::All;
        }
    }

    void render_body_() {
        if (!content_host_ || !profile_loaded_) return;
        content_host_.Children().Clear();
        content_host_.Visibility(Visibility::Visible);
        content_host_.Width(content_width_());
        content_host_.HorizontalAlignment(HorizontalAlignment::Center);

        auto& state = tabs_[static_cast<size_t>(active_tab_)];
        if (state.loading && !state.loaded) {
            append_loading_(content_host_);
            return;
        }
        if (!state.error.empty() && !state.loaded) {
            append_tab_error_(content_host_, active_tab_, state.error);
            return;
        }
        if (!state.loaded) return;

        const UserTabKind kind = tab_defs_[static_cast<size_t>(active_tab_)].kind;
        switch (kind) {
            case UserTabKind::Home: render_home_(state); break;
            case UserTabKind::Playlists: render_playlist_tab_(state, active_tab_); break;
            case UserTabKind::Comments: render_activity_tab_(state, active_tab_, kind); break;
            case UserTabKind::Likes:
                if (state.filter == UserFilter::Video) render_video_tab_(state, active_tab_, false);
                else render_activity_tab_(state, active_tab_, kind);
                break;
            case UserTabKind::Histories:
            case UserTabKind::Favorites:
            case UserTabKind::Videos:
                render_video_tab_(state, active_tab_, true);
                break;
        }
    }

    void append_loading_(StackPanel& parent) {
        const double top = mobile_ ? 28.0 : 64.0;
        StackPanel row;
        row.Orientation(Orientation::Horizontal);
        row.Spacing(10.0);
        row.HorizontalAlignment(HorizontalAlignment::Center);
        row.Margin(Thickness{0, top, 0, 48});
        row.Children().Append(spinner(24.0));
        TextBlock label = text("正在加载…", 13.0, false, true);
        label.VerticalAlignment(VerticalAlignment::Center);
        row.Children().Append(label);
        parent.Children().Append(row);
    }

    void append_tab_error_(StackPanel& parent, int tab, const std::string& message) {
        const double top = mobile_ ? 24.0 : 48.0;
        StackPanel box;
        box.Spacing(10.0);
        box.HorizontalAlignment(HorizontalAlignment::Center);
        box.Margin(Thickness{0, top, 0, 48});
        TextBlock detail = text(message, 13.5, false, true);
        detail.TextWrapping(TextWrapping::Wrap);
        detail.TextAlignment(TextAlignment::Center);
        box.Children().Append(detail);
        auto weak = weak_from_this();
        Button retry = ghost_button("重试", 13.5);
        retry.HorizontalAlignment(HorizontalAlignment::Center);
        on_click(retry, [weak, tab]() {
            if (auto self = weak.lock()) {
                if (!self->alive_.load()) return;
                self->load_tab_(tab, self->tabs_[static_cast<size_t>(tab)].page, true);
            }
        });
        box.Children().Append(retry);
        parent.Children().Append(box);
    }

    void append_empty_(StackPanel& parent, const std::string& message) {
        TextBlock empty = text(message, 14.0, false, true);
        empty.HorizontalAlignment(HorizontalAlignment::Center);
        empty.Margin(Thickness{0, mobile_ ? 34.0 : 60.0, 0, 52.0});
        parent.Children().Append(empty);
    }

    void render_home_(const TabState& state) {
        StackPanel body;
        body.Margin(Thickness{0, mobile_ ? 5.0 : 40.0, 0, mobile_ ? 10.0 : 40.0});
        const auto tab_for = [this](UserTabKind kind) {
            for (size_t i = 0; i < tab_defs_.size(); ++i) {
                if (tab_defs_[i].kind == kind) return static_cast<int>(i);
            }
            return -1;
        };
        const auto carousel = [this, &body](const std::string& title,
                                            const std::vector<HanimeInfo>& source,
                                            int more_tab) {
            if (source.empty() || more_tab < 0) return;
            const size_t count = std::min(source.size(), kHomePreviewLimit);
            const std::vector<HanimeInfo> preview(source.begin(), source.begin() + count);
            append_section_(body, title, preview, {}, false, more_tab);
        };
        const UserTabKind kind = tab_defs_[static_cast<size_t>(active_tab_)].kind;
        const bool own = kind == UserTabKind::Home && tab_defs_.size() > 3;
        if (own) {
            carousel("观看记录", state.data.histories, tab_for(UserTabKind::Histories));
            carousel("稍后观看", state.data.saves, tab_for(UserTabKind::Favorites));
            carousel("点赞的视频", state.data.likes, tab_for(UserTabKind::Likes));
            if (!state.data.playlists.empty()) {
                const size_t count = std::min(state.data.playlists.size(), kHomePreviewLimit);
                std::vector<PlaylistSummary> playlists(
                    state.data.playlists.begin(), state.data.playlists.begin() + count);
                append_section_(body, "播放清单", {}, playlists, true,
                                tab_for(UserTabKind::Playlists));
            }
            if (state.data.histories.empty() && state.data.saves.empty() &&
                state.data.likes.empty() && state.data.playlists.empty()) {
                append_empty_(body, "这里还没有内容。");
            }
        } else {
            const size_t count = std::min(state.data.videos.size(), kHomePreviewLimit);
            const std::vector<HanimeInfo> videos(state.data.videos.begin(),
                                                  state.data.videos.begin() + count);
            const size_t playlist_count = std::min(state.data.playlists.size(), kHomePreviewLimit);
            const std::vector<PlaylistSummary> playlists(
                state.data.playlists.begin(), state.data.playlists.begin() + playlist_count);
            if (!videos.empty()) {
                append_section_(body, "视频", videos, {}, false, tab_for(UserTabKind::Videos));
            }
            if (!playlists.empty()) {
                append_section_(body, "播放清单", {}, playlists, true,
                                tab_for(UserTabKind::Playlists));
            }
            if (videos.empty() && playlists.empty()) {
                append_empty_(body, "这个用户还没有投稿作品或播放清单。");
            }
        }
        content_host_.Children().Append(body);
    }

    void render_video_tab_(const TabState& state, int tab, bool sortable) {
        StackPanel body;
        body.Margin(Thickness{0, mobile_ ? 5.0 : 40.0, 0, mobile_ ? 12.0 : 40.0});
        if (sortable) append_sort_filters_(body, tab, state.sort);
        const UserTabKind kind = tab_defs_[static_cast<size_t>(tab)].kind;
        const char* empty = "这个用户还没有投稿作品。";
        if (kind == UserTabKind::Histories) {
            empty = "还没有观看记录。";
        } else if (kind == UserTabKind::Favorites) {
            empty = "稍后观看列表为空。";
        } else if (kind == UserTabKind::Likes) {
            empty = "还没有点赞的视频。";
        }
        // Home previews are split into histories/saves/likes by section title, while every
        // standalone list tab is parsed from `.horizontal-row` into `videos`.
        if (state.data.videos.empty()) {
            append_empty_(body, empty);
        } else {
            body.Children().Append(build_grid_(state.data.videos, {}, false));
        }
        append_pager_(body, tab, state);
        content_host_.Children().Append(body);
    }

    void render_playlist_tab_(const TabState& state, int tab) {
        StackPanel body;
        body.Margin(Thickness{0, mobile_ ? 5.0 : 40.0, 0, mobile_ ? 12.0 : 40.0});
        append_sort_filters_(body, tab, state.sort);
        if (state.data.playlists.empty()) {
            append_empty_(body, "这个用户还没有创建播放清单。");
        } else {
            body.Children().Append(build_grid_(state.data.videos, state.data.playlists, true));
        }
        append_pager_(body, tab, state);
        content_host_.Children().Append(body);
    }

    void render_activity_tab_(const TabState& state, int tab, UserTabKind kind) {
        StackPanel body;
        body.Margin(Thickness{0, mobile_ ? 5.0 : 40.0, 0, mobile_ ? 12.0 : 40.0});
        append_activity_filters_(body, tab, kind, state.filter);
        if (state.data.activities.empty()) {
            const char* empty = kind == UserTabKind::Likes ? "没有符合条件的点赞记录。" : "还没有评论或回复。";
            append_empty_(body, empty);
        } else {
            StackPanel list;
            list.Spacing(10.0);
            list.HorizontalAlignment(HorizontalAlignment::Stretch);
            const double cover_width = mobile_ ? 112.0 : 190.0;
            for (const auto& item : state.data.activities) {
                list.Children().Append(build_video_item(item, cover_width));
            }
            body.Children().Append(list);
        }
        append_pager_(body, tab, state);
        content_host_.Children().Append(body);
    }

    void append_activity_filters_(StackPanel& parent, int tab, UserTabKind kind,
                                  UserFilter current) {
        StackPanel row;
        row.Orientation(Orientation::Horizontal);
        row.Spacing(8.0);
        row.Margin(Thickness{mobile_ ? 7.0 : 0.0, 0, mobile_ ? 7.0 : 0.0,
                             mobile_ ? 16.0 : 22.0});
        struct Option {
            const char* label;
            UserFilter value;
        };
        static constexpr Option kLikeOptions[] = {
            {"视频", UserFilter::Video}, {"评论", UserFilter::Comment}, {"回复", UserFilter::Reply}};
        static constexpr Option kCommentOptions[] = {
            {"全部", UserFilter::All}, {"评论", UserFilter::Comment}, {"回复", UserFilter::Reply}};
        const bool likes = kind == UserTabKind::Likes;
        auto weak = weak_from_this();
        for (int i = 0; i < 3; ++i) {
            const Option& option = likes ? kLikeOptions[i] : kCommentOptions[i];
            const bool active = option.value == current;
            Button filter;
            filter.Content(box_value(hs(option.label)));
            filter.FontSize(mobile_ ? 12.0 : 13.0);
            filter.FontWeight(active ? FontWeights::SemiBold() : FontWeights::Normal());
            filter.Padding(Thickness{mobile_ ? 13.0 : 16.0, 6.0, mobile_ ? 13.0 : 16.0, 6.0});
            filter.MinWidth(0);
            filter.MinHeight(0);
            filter.CornerRadius(CornerRadius{18, 18, 18, 18});
            filter.Background(brush(active ? 0x3A3A3A : 0x1F1F1F));
            filter.Foreground(brush(active ? 0xFFFFFF : 0xCFCFCF));
            filter.BorderThickness(Thickness{0, 0, 0, 0});
            auto res = filter.Resources();
            res.Insert(box_value(L"ButtonBackgroundPointerOver"), brush(active ? 0x454545 : 0x2C2C2C));
            res.Insert(box_value(L"ButtonBackgroundPressed"), brush(0x303030));
            res.Insert(box_value(L"ButtonBorderBrushPointerOver"), brush(0xFFFFFF, 0.0));
            res.Insert(box_value(L"ButtonBorderBrushPressed"), brush(0xFFFFFF, 0.0));
            const UserFilter value = option.value;
            on_click(filter, [weak, tab, value]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    auto& state = self->tabs_[static_cast<size_t>(tab)];
                    if (state.filter == value) return;
                    state.filter = value;
                    self->load_tab_(tab, 1, true);
                }
            });
            row.Children().Append(filter);
        }
        parent.Children().Append(row);
    }

    void append_section_(StackPanel& parent, const std::string& title,
                         const std::vector<HanimeInfo>& videos,
                         const std::vector<PlaylistSummary>& playlists, bool playlist_section,
                         int more_tab) {
        StackPanel section;
        section.Spacing(0.0);

        Grid heading;
        // Same outer margin as the site's `.horizontal-row-title h3`.
        heading.Margin(Thickness{0.0, mobile_ ? 29.0 : 15.0, 0.0, mobile_ ? 15.0 : 20.0});
        heading.ColumnDefinitions().Append(user_col_def(GridLength{1, GridUnitType::Star}));
        heading.ColumnDefinitions().Append(user_col_def(GridLength{0, GridUnitType::Auto}));
        TextBlock title_text;
        title_text.Text(hs(title));
        title_text.FontSize(mobile_ ? 19.0 : 25.0);
        title_text.FontWeight(mobile_ ? FontWeights::Bold() : FontWeights::Medium());
        title_text.Foreground(brush(palette().text));
        if (mobile_) title_text.Padding(Thickness{10.0, 0, 10.0, 0});
        title_text.VerticalAlignment(VerticalAlignment::Center);
        heading.Children().Append(title_text);

        Button more;
        more.Content(box_value(hs(mobile_ ? "更多＞" : "查看更多＞")));
        more.FontSize(mobile_ ? 11.0 : 15.0);
        more.Padding(Thickness{mobile_ ? 4.0 : 6.0, 0, mobile_ ? 4.0 : 6.0, 0});
        more.MinWidth(0);
        more.MinHeight(0);
        more.CornerRadius(CornerRadius{0, 0, 0, 0});
        more.Background(brush(0x000000, 0.0));
        more.Foreground(brush(palette().text_muted));
        more.BorderBrush(brush(0xFFFFFF, 0.0));
        more.BorderThickness(Thickness{0, 0, 0, 0});
        more.VerticalAlignment(VerticalAlignment::Center);
        auto res = more.Resources();
        res.Insert(box_value(L"ButtonBackgroundPointerOver"), brush(0x000000, 0.0));
        res.Insert(box_value(L"ButtonBackgroundPressed"), brush(0x000000, 0.0));
        res.Insert(box_value(L"ButtonBorderBrushPointerOver"), brush(0xFFFFFF, 0.0));
        res.Insert(box_value(L"ButtonBorderBrushPressed"), brush(0xFFFFFF, 0.0));
        res.Insert(box_value(L"ButtonForegroundPointerOver"), brush(palette().text));
        res.Insert(box_value(L"ButtonForegroundPressed"), brush(palette().text));
        auto weak = weak_from_this();
        on_click(more, [weak, more_tab]() {
            if (auto self = weak.lock()) self->switch_tab_(more_tab);
        });
        Grid::SetColumn(more, 1);
        heading.Children().Append(more);
        section.Children().Append(heading);

        section.Children().Append(build_grid_(videos, playlists, playlist_section));
        parent.Children().Append(section);
    }

    Grid build_grid_(const std::vector<HanimeInfo>& videos,
                     const std::vector<PlaylistSummary>& playlists, bool playlist_section) {
        const int cols = mobile_ ? 2 : 5;
        const double gap = mobile_ ? 7.0 : 20.0;
        const double row_gap = mobile_ ? 17.0 : 20.0;
        const double total = grid_width_();
        const double column_width = std::max(80.0, (total - gap * (cols - 1)) / cols);

        Grid grid;
        grid.Width(total);
        grid.HorizontalAlignment(HorizontalAlignment::Left);
        grid.Margin(Thickness{mobile_ ? 7.0 : 0.0, 0, 0, 0});
        grid.ColumnSpacing(gap);
        grid.RowSpacing(row_gap);
        for (int c = 0; c < cols; ++c) {
            grid.ColumnDefinitions().Append(user_col_def(GridLength{1, GridUnitType::Star}));
        }

        if (!playlist_section) {
            const size_t rows = (videos.size() + static_cast<size_t>(cols) - 1) /
                                static_cast<size_t>(cols);
            for (size_t r = 0; r < rows; ++r) {
                grid.RowDefinitions().Append(user_row_def(GridLength{0, GridUnitType::Auto}));
            }
            for (size_t i = 0; i < videos.size(); ++i) {
                Button card_button = build_video_card(videos[i], true, column_width, true).card;
                Grid::SetColumn(card_button, static_cast<int>(i % static_cast<size_t>(cols)));
                Grid::SetRow(card_button, static_cast<int>(i / static_cast<size_t>(cols)));
                grid.Children().Append(card_button);
            }
        } else {
            const size_t rows = (playlists.size() + static_cast<size_t>(cols) - 1) /
                                static_cast<size_t>(cols);
            for (size_t r = 0; r < rows; ++r) {
                grid.RowDefinitions().Append(user_row_def(GridLength{0, GridUnitType::Auto}));
            }
            for (size_t i = 0; i < playlists.size(); ++i) {
                Button card_button = build_playlist_card(playlists[i], column_width, true);
                Grid::SetColumn(card_button, static_cast<int>(i % static_cast<size_t>(cols)));
                Grid::SetRow(card_button, static_cast<int>(i / static_cast<size_t>(cols)));
                grid.Children().Append(card_button);
            }
        }
        return grid;
    }

    void append_sort_filters_(StackPanel& parent, int tab, UserSort current) {
        StackPanel row;
        row.Orientation(Orientation::Horizontal);
        row.Spacing(8.0);
        row.Margin(Thickness{mobile_ ? 7.0 : 0.0, 0, mobile_ ? 7.0 : 0.0,
                             mobile_ ? 16.0 : 22.0});
        struct Option {
            const char* label;
            UserSort value;
        };
        static constexpr Option kOptions[] = {
            {"最新", UserSort::Latest}, {"热门", UserSort::Popular}, {"最早", UserSort::Oldest}};
        auto weak = weak_from_this();
        for (const auto& option : kOptions) {
            const bool active = option.value == current;
            Button filter;
            filter.Content(box_value(hs(option.label)));
            filter.FontSize(mobile_ ? 12.0 : 13.0);
            filter.FontWeight(active ? FontWeights::SemiBold() : FontWeights::Normal());
            filter.Padding(Thickness{mobile_ ? 13.0 : 16.0, 6.0, mobile_ ? 13.0 : 16.0, 6.0});
            filter.MinWidth(0);
            filter.MinHeight(0);
            filter.CornerRadius(CornerRadius{18, 18, 18, 18});
            filter.Background(brush(active ? 0x3A3A3A : 0x1F1F1F));
            filter.Foreground(brush(active ? 0xFFFFFF : 0xCFCFCF));
            filter.BorderThickness(Thickness{0, 0, 0, 0});
            auto res = filter.Resources();
            res.Insert(box_value(L"ButtonBackgroundPointerOver"), brush(active ? 0x454545 : 0x2C2C2C));
            res.Insert(box_value(L"ButtonBackgroundPressed"), brush(0x303030));
            res.Insert(box_value(L"ButtonBorderBrushPointerOver"), brush(0xFFFFFF, 0.0));
            res.Insert(box_value(L"ButtonBorderBrushPressed"), brush(0xFFFFFF, 0.0));
            const UserSort sort = option.value;
            on_click(filter, [weak, tab, sort]() {
                if (auto self = weak.lock()) {
                    if (!self->alive_.load()) return;
                    auto& state = self->tabs_[static_cast<size_t>(tab)];
                    if (state.sort == sort) return;
                    state.sort = sort;
                    self->load_tab_(tab, 1, true);
                }
            });
            row.Children().Append(filter);
        }
        parent.Children().Append(row);
    }

    void append_pager_(StackPanel& parent, int tab, const TabState& state) {
        const uint32_t total = std::max<uint32_t>(1, state.data.total_pages);
        if (total <= 1) return;
        StackPanel pager;
        pager.Orientation(Orientation::Horizontal);
        pager.HorizontalAlignment(HorizontalAlignment::Center);
        pager.Spacing(12.0);
        pager.Margin(Thickness{0, 18, 0, 0});
        auto weak = weak_from_this();
        Button prev = ghost_button("上一页", 13.0);
        prev.IsEnabled(state.page > 1);
        on_click(prev, [weak, tab]() {
            if (auto self = weak.lock()) {
                if (!self->alive_.load()) return;
                auto& s = self->tabs_[static_cast<size_t>(tab)];
                if (s.loading || s.page <= 1) return;
                self->load_tab_(tab, s.page - 1, false);
            }
        });
        Button next = ghost_button("下一页", 13.0);
        next.IsEnabled(state.page < total);
        on_click(next, [weak, tab]() {
            if (auto self = weak.lock()) {
                if (!self->alive_.load()) return;
                auto& s = self->tabs_[static_cast<size_t>(tab)];
                if (s.loading || s.page >= std::max<uint32_t>(1, s.data.total_pages)) return;
                self->load_tab_(tab, s.page + 1, false);
            }
        });
        TextBlock label = text("第 " + std::to_string(state.page) + " / " + std::to_string(total) + " 页",
                               13.0, false, true);
        label.VerticalAlignment(VerticalAlignment::Center);
        pager.Children().Append(prev);
        pager.Children().Append(label);
        pager.Children().Append(next);
        parent.Children().Append(pager);
    }

    std::string user_id_;
    Grid root_{nullptr};
    ScrollViewer scroll_{nullptr};
    StackPanel page_{nullptr};
    Grid header_area_{nullptr};
    Border backdrop_{nullptr};
    StackPanel header_host_{nullptr};
    Border nav_host_{nullptr};
    StackPanel content_host_{nullptr};
    std::vector<UserTabDef> tab_defs_ = {
        {UserTabKind::Home, "首页"}, {UserTabKind::Videos, "视频"}, {UserTabKind::Playlists, "播放清单"}};
    std::array<TabControl, kMaxTabs> tab_controls_{};
    std::array<TabState, kMaxTabs> tabs_{};

    std::atomic<bool> alive_{true};
    bool started_ = false;
    bool profile_loaded_ = false;
    bool initial_failed_ = false;
    std::string initial_error_;
    bool subscribe_busy_ = false;
    uint64_t subscribe_request_ = 0;
    int active_tab_ = 0;
    bool mobile_ = false;
    double layout_root_width_ = 0.0;
    std::string backdrop_url_;

    UserPage profile_{};
};

}  // namespace

std::shared_ptr<View> make_user_view(const std::string& user_id) {
    auto view = std::make_shared<UserView>(user_id);
    view->Initialize();
    return view;
}

}  // namespace hanime::ui
