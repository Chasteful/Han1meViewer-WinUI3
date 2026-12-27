// ArtistSearchPage.cpp — WinUI 3 implementation of the site's artist search
// (`/search?query=&type=artist`).
//
// Mirrors the web layout: a keyword box above a six-column grid of square artist cards (cover,
// creator name and the "N 部影片" caption), followed by the shared pagination bar. The page is
// reached from the video search page through its "搜索作者" button; clicking a card opens that
// artist's video list through the normal search page.
//
// Blocking service calls run on detached worker threads and post their results back through
// ui::ui_post. Every request carries a generation number so stale answers can never overwrite
// newer UI state, and every callback holds a weak_ptr to the page state.

#include "pch.h"

#include <winrt/Windows.System.h>
#include <winrt/Microsoft.UI.Xaml.Input.h>

#include "ArtistSearchPage.h"
#include "AppContext.h"
#include "PageSupport.h"
#include "Ui.h"

#include "hanime/Error.h"
#include "hanime/Models.h"
#include "hanime/Service.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace hanime::ui {
namespace {

using namespace page_support;
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using namespace winrt::Microsoft::UI::Xaml::Input;
using namespace winrt::Microsoft::UI::Xaml::Media;
using winrt::box_value;

std::string trim_copy(const std::string& value) {
    size_t begin = 0;
    size_t end = value.size();
    while (begin < end && (value[begin] == ' ' || value[begin] == '\t' || value[begin] == '\r' ||
                           value[begin] == '\n' || value[begin] == '\f' || value[begin] == '\v')) {
        ++begin;
    }
    while (end > begin && (value[end - 1] == ' ' || value[end - 1] == '\t' ||
                           value[end - 1] == '\r' || value[end - 1] == '\n' ||
                           value[end - 1] == '\f' || value[end - 1] == '\v')) {
        --end;
    }
    return value.substr(begin, end - begin);
}

std::string pct_decode(const std::string& value) {
    auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::string out;
    out.reserve(value.size());
    for (size_t i = 0; i < value.size(); ++i) {
        const char c = value[i];
        if (c == '%' && i + 2 < value.size()) {
            const int hi = hex(value[i + 1]);
            const int lo = hex(value[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(c == '+' ? ' ' : c);
    }
    return out;
}

const OptionItem* option_at(const std::vector<OptionItem>& choices, int index) {
    if (index < 0 || index >= static_cast<int>(choices.size())) return nullptr;
    return &choices[static_cast<size_t>(index)];
}

// Same compact category button used by the video search toolbar: a caption plus a chevron,
// opening a MenuFlyout with the available choices.
Button make_category_button(const std::string& label, TextBlock* label_out = nullptr,
                            FontIcon* chevron_out = nullptr) {
    Button b;
    b.Height(40);
    b.MinWidth(0);
    b.MinHeight(0);
    b.Padding(Thickness{14, 0, 12, 0});
    b.CornerRadius(CornerRadius{6, 6, 6, 6});
    b.VerticalAlignment(VerticalAlignment::Center);
    b.HorizontalAlignment(HorizontalAlignment::Left);
    b.Background(brush(palette().surface));
    b.BorderBrush(brush(palette().border));
    b.BorderThickness(Thickness{1, 1, 1, 1});
    auto res = b.Resources();
    res.Insert(box_value(L"ButtonBackgroundPointerOver"), brush(palette().surface_alt));
    res.Insert(box_value(L"ButtonBackgroundPressed"), brush(palette().chip_pressed));
    res.Insert(box_value(L"ButtonBorderBrushPointerOver"), brush(palette().border));
    res.Insert(box_value(L"ButtonBorderBrushPressed"), brush(palette().border));

    StackPanel content;
    content.Orientation(Orientation::Horizontal);
    content.Spacing(8);
    content.VerticalAlignment(VerticalAlignment::Center);
    TextBlock caption = text(label, 13.5, false, false);
    caption.Foreground(brush(palette().text));
    caption.VerticalAlignment(VerticalAlignment::Center);
    caption.TextWrapping(TextWrapping::NoWrap);
    FontIcon chevron;
    chevron.Glyph(glyph(0xE70D));
    chevron.FontSize(10);
    chevron.Foreground(brush(palette().text));
    chevron.VerticalAlignment(VerticalAlignment::Center);
    content.Children().Append(caption);
    content.Children().Append(chevron);
    b.Content(content);
    if (label_out) *label_out = caption;
    if (chevron_out) *chevron_out = chevron;
    return b;
}

// The Search route carries artist mode as "?type=artist[&query=...]". A raw string is treated as
// the keyword directly, which keeps make_artist_search_view convenient to call on its own.
std::string artist_query_from_param(const std::string& param) {
    if (param.empty()) return {};
    if (param[0] != '?') return trim_copy(param);
    size_t start = 1;
    while (start <= param.size()) {
        size_t end = param.find('&', start);
        if (end == std::string::npos) end = param.size();
        const std::string pair = param.substr(start, end - start);
        const size_t eq = pair.find('=');
        if (eq != std::string::npos && pct_decode(pair.substr(0, eq)) == "query") {
            return trim_copy(pct_decode(pair.substr(eq + 1)));
        }
        if (end == param.size()) break;
        start = end + 1;
    }
    return {};
}

// The website uses Bootstrap's `col-md-1` (six columns) for its square artist cards.
int artist_columns_for(double root_width) {
    const double content = page_content_width(root_width);
    const double target = 168.0;
    const int cols =
        static_cast<int>(std::floor((content + kGridGap) / (target + kGridGap)));
    return std::max(1, std::min(6, cols));
}

struct ArtistSearchGuard {
    std::atomic<bool> alive{true};
    std::atomic<uint64_t> gen{0};
    std::atomic<uint64_t> options_gen{0};
};

struct ArtistSearchState {
    std::shared_ptr<ArtistSearchGuard> guard = std::make_shared<ArtistSearchGuard>();

    // Page chrome.
    ScrollViewer root{nullptr};
    TextBox keyword_box{nullptr};
    StackPanel results_content{nullptr};
    StackPanel pagination{nullptr};
    Button prev_button{nullptr};
    Button next_button{nullptr};
    ComboBox page_box{nullptr};
    TextBlock page_label{nullptr};

    // Top-level filter controls. The artist result itself is driven by the keyword box, but
    // the page keeps the same filter row as the website's search header.
    SearchOptions options;
    bool options_loaded = false;
    bool options_loading = false;
    std::vector<OptionItem> genre_choices;
    std::vector<OptionItem> sort_choices;
    std::vector<OptionItem> date_choices;
    std::vector<OptionItem> duration_choices;
    int genre_index = 0;
    int sort_index = 0;
    int date_index = 0;
    int duration_index = 0;
    Button genre_button{nullptr};
    TextBlock genre_label{nullptr};
    Button sort_button{nullptr};
    Button date_button{nullptr};
    Button duration_button{nullptr};
    std::vector<ToggleMenuFlyoutItem> genre_menu_items;
    std::vector<ToggleMenuFlyoutItem> sort_menu_items;
    std::vector<ToggleMenuFlyoutItem> date_menu_items;
    std::vector<ToggleMenuFlyoutItem> duration_menu_items;

    // Results.
    std::vector<ArtistSearchItem> items;
    uint32_t page = 1;
    uint32_t total_pages = 1;
    bool loading = false;
    bool has_results = false;
    bool rebuilding = false;
    int grid_columns = 0;
};

double current_root_width(const ArtistSearchState& st) {
    try {
        const double w = st.root ? st.root.ActualWidth() : 0.0;
        return w > 100.0 ? w : 900.0;
    } catch (...) {
        return 900.0;
    }
}

// Square cover + creator name + "N 部影片" caption. Each grid cell is one transparent card;
// hover/pressed feedback is painted behind the content so the web-like layout stays intact.
Button make_artist_card(const ArtistSearchItem& item, double card_width) {
    const double side = std::max(80.0, card_width - 12.0);

    StackPanel body;
    body.Spacing(4.0);

    std::string avatar = item.avatar_url ? *item.avatar_url : std::string();
    Border cover = round_image(avatar, side, side, 6.0);
    if (avatar.empty()) {
        // No custom artwork: keep the square footprint with a neutral person glyph.
        FontIcon placeholder;
        placeholder.Glyph(glyph(0xE77B));
        placeholder.FontSize(std::min(42.0, side * 0.32));
        placeholder.Foreground(brush(palette().text_muted));
        placeholder.HorizontalAlignment(HorizontalAlignment::Center);
        placeholder.VerticalAlignment(VerticalAlignment::Center);
        cover.Child(placeholder);
    }
    body.Children().Append(cover);

    TextBlock name;
    name.Text(hs(item.name));
    name.FontSize(15.0);
    name.FontWeight(winrt::Windows::UI::Text::FontWeights::SemiBold());
    name.Foreground(brush(palette().text));
    name.TextWrapping(TextWrapping::NoWrap);
    name.TextTrimming(TextTrimming::CharacterEllipsis);
    name.HorizontalAlignment(HorizontalAlignment::Stretch);
    name.TextAlignment(TextAlignment::Left);
    name.Margin(Thickness{0, 2, 0, 0});
    body.Children().Append(name);

    if (item.video_count && !item.video_count->empty()) {
        TextBlock count = text(*item.video_count, 12.0, false, true);
        count.HorizontalAlignment(HorizontalAlignment::Stretch);
        count.TextAlignment(TextAlignment::Left);
        count.TextWrapping(TextWrapping::NoWrap);
        count.TextTrimming(TextTrimming::CharacterEllipsis);
        body.Children().Append(count);
    }

    Button card;
    card.Content(body);
    card.Width(card_width);
    card.MinWidth(0);
    card.MinHeight(0);
    card.Padding(Thickness{6, 6, 6, 8});
    card.HorizontalAlignment(HorizontalAlignment::Stretch);
    card.VerticalAlignment(VerticalAlignment::Top);
    card.HorizontalContentAlignment(HorizontalAlignment::Stretch);
    card.VerticalContentAlignment(VerticalAlignment::Top);
    card.BorderThickness(Thickness{0, 0, 0, 0});
    card.Background(brush(0x000000, 0.0));
    card.CornerRadius(CornerRadius{8, 8, 8, 8});

    auto res = card.Resources();
    res.Insert(box_value(L"ButtonBackground"), brush(0x000000, 0.0));
    res.Insert(box_value(L"ButtonBackgroundPointerOver"), brush(palette().subtle_hover));
    res.Insert(box_value(L"ButtonBackgroundPressed"), brush(palette().subtle_pressed));
    res.Insert(box_value(L"ButtonBorderBrush"), brush(0x000000, 0.0));
    res.Insert(box_value(L"ButtonBorderBrushPointerOver"), brush(0x000000, 0.0));
    res.Insert(box_value(L"ButtonBorderBrushPressed"), brush(0x000000, 0.0));

    const std::string query = item.query.empty() ? item.name : item.query;
    on_click(card, [query]() { host().open_search_filtered(query, "", ""); });
    return card;
}

// ---------------------------------------------------------------------------------------------
// ARTIST SEARCH
// ---------------------------------------------------------------------------------------------

class ArtistSearchView final : public View {
public:
    explicit ArtistSearchView(const std::string& initial_query)
        : initial_query_(artist_query_from_param(initial_query)) {
        build();
    }

    UIElement Root() override { return state_->root; }

    void OnNavigatedTo() override {
        auto st = state_;
        st->guard->alive.store(true);
        st->loading = false;
        if (!st->options_loaded) load_options();
        start_search(st->has_results ? st->page : 1, false);
    }

    void OnNavigatedFrom() override {
        auto st = state_;
        st->guard->alive.store(false);
        st->guard->gen.fetch_add(1);
        st->guard->options_gen.fetch_add(1);
        st->loading = false;
        st->options_loading = false;
    }

private:
    std::shared_ptr<ArtistSearchState> state_;
    std::string initial_query_;

    void refresh_choice_controls() {
        auto st = state_;
        auto sync = [](std::vector<ToggleMenuFlyoutItem>& items, int selected) {
            for (int i = 0; i < static_cast<int>(items.size()); ++i) {
                items[static_cast<size_t>(i)].IsChecked(i == selected);
            }
        };
        sync(st->genre_menu_items, st->genre_index);
        sync(st->sort_menu_items, st->sort_index);
        sync(st->date_menu_items, st->date_index);
        sync(st->duration_menu_items, st->duration_index);
        if (st->genre_label) {
            const OptionItem* genre = option_at(st->genre_choices, st->genre_index);
            st->genre_label.Text(hs(genre ? genre->label : "全部类型"));
        }
    }

    void bind_choice_menus() {
        auto st = state_;
        auto bind = [this, st](Button button, std::vector<OptionItem>& choices, int& selected,
                               std::vector<ToggleMenuFlyoutItem>& items) {
            if (!button) return;
            items.clear();
            MenuFlyout flyout;
            int* selected_ptr = &selected;
            for (size_t i = 0; i < choices.size(); ++i) {
                ToggleMenuFlyoutItem item;
                item.Text(hs(choices[i].label));
                item.IsChecked(static_cast<int>(i) == selected);
                const int index = static_cast<int>(i);
                item.Click([this, st, selected_ptr, index](
                               winrt::Windows::Foundation::IInspectable const&,
                               RoutedEventArgs const&) {
                    if (st->rebuilding) return;
                    *selected_ptr = index;
                    refresh_choice_controls();
                    start_search(1, false);
                });
                flyout.Items().Append(item);
                items.push_back(item);
            }
            button.Flyout(flyout);
        };
        bind(st->genre_button, st->genre_choices, st->genre_index, st->genre_menu_items);
        bind(st->sort_button, st->sort_choices, st->sort_index, st->sort_menu_items);
        bind(st->date_button, st->date_choices, st->date_index, st->date_menu_items);
        bind(st->duration_button, st->duration_choices, st->duration_index,
             st->duration_menu_items);
    }

    void apply_options() {
        auto st = state_;
        st->genre_choices = st->options.genres;
        for (const auto& av : st->options.av_genres) {
            const bool exists = std::any_of(
                st->genre_choices.begin(), st->genre_choices.end(),
                [&av](const OptionItem& o) { return o.label == av.label && o.value == av.value; });
            if (!exists) st->genre_choices.push_back(av);
        }
        if (st->genre_choices.empty()) st->genre_choices.push_back(OptionItem{"全部类型", ""});
        st->sort_choices = st->options.sort;
        if (st->sort_choices.empty()) st->sort_choices.push_back(OptionItem{"最新上市", "最新上市"});
        st->date_choices = st->options.dates;
        if (st->date_choices.empty()) st->date_choices.push_back(OptionItem{"全部", ""});
        st->duration_choices = st->options.durations;
        if (st->duration_choices.empty()) st->duration_choices.push_back(OptionItem{"全部", ""});
        bind_choice_menus();
        refresh_choice_controls();
    }

    void load_options() {
        auto st = state_;
        auto guard = st->guard;
        if (!guard->alive.load() || st->options_loading || st->options_loaded) return;
        st->options_loading = true;
        const uint64_t ogen = ++guard->options_gen;
        AppServices* services = &host().services();
        std::weak_ptr<ArtistSearchState> weak = st;
        std::thread([this, guard, weak, ogen, services]() {
            bool ok = true;
            SearchOptions options;
            try {
                options = services->get_search_options();
            } catch (...) {
                ok = false;
            }
            if (!guard->alive.load() || guard->options_gen.load() != ogen) return;
            ui_post([this, guard, weak, ogen, ok, options]() mutable {
                if (!guard->alive.load() || guard->options_gen.load() != ogen) return;
                auto st = weak.lock();
                if (!st) return;
                st->options_loading = false;
                if (!ok) return;
                st->options = std::move(options);
                st->options_loaded = true;
                apply_options();
            });
        }).detach();
    }

    Grid build_results_grid(ArtistSearchState& st, double root_width) {
        const double content = page_content_width(root_width);
        const int columns = artist_columns_for(root_width);
        const double column_width = (content - kGridGap * (columns - 1)) / columns;
        const double card_width = std::max(96.0, column_width);

        Grid grid;
        grid.ColumnSpacing(kGridGap);
        grid.RowSpacing(kGridGap);
        for (int c = 0; c < columns; ++c) {
            ColumnDefinition cd;
            cd.Width(star_length());
            grid.ColumnDefinitions().Append(cd);
        }
        const size_t rows =
            (st.items.size() + static_cast<size_t>(columns) - 1) / static_cast<size_t>(columns);
        for (size_t r = 0; r < rows; ++r) {
            RowDefinition rd;
            rd.Height(auto_length());
            grid.RowDefinitions().Append(rd);
        }
        for (size_t i = 0; i < st.items.size(); ++i) {
            Button card = make_artist_card(st.items[i], card_width);
            Grid::SetColumn(card, static_cast<int>(i % static_cast<size_t>(columns)));
            Grid::SetRow(card, static_cast<int>(i / static_cast<size_t>(columns)));
            grid.Children().Append(card);
        }
        st.grid_columns = columns;
        return grid;
    }

    void rebuild_results_grid(ArtistSearchState& st) {
        if (!st.has_results || st.items.empty()) return;
        Grid grid = build_results_grid(st, current_root_width(st));
        st.results_content.Children().Clear();
        st.results_content.Children().Append(grid);
    }

    void show_search_loading() {
        auto st = state_;
        if (!st->has_results) {
            st->results_content.Children().Clear();
            StackPanel holder;
            holder.HorizontalAlignment(HorizontalAlignment::Center);
            holder.VerticalAlignment(VerticalAlignment::Center);
            holder.Spacing(12);
            holder.Padding(Thickness{0, 60, 0, 60});
            ProgressRing ring = spinner(30);
            ring.HorizontalAlignment(HorizontalAlignment::Center);
            TextBlock tip = text("正在搜索作者，请稍候…", 13.5, false, true);
            tip.HorizontalAlignment(HorizontalAlignment::Center);
            holder.Children().Append(ring);
            holder.Children().Append(tip);
            st->results_content.Children().Append(holder);
            st->pagination.Visibility(Visibility::Collapsed);
        }
        st->prev_button.IsEnabled(false);
        st->next_button.IsEnabled(false);
        st->page_box.IsEnabled(false);
    }

    void render_results(ArtistSearchState& st, const ArtistSearchResult& result,
                        uint32_t requested_page) {
        const uint32_t page = std::max<uint32_t>(1, result.page >= 1 ? result.page : requested_page);
        const uint32_t total_pages = std::max(result.total_pages, page);
        st.page = page;
        st.total_pages = total_pages;
        st.items = result.items;
        st.has_results = true;
        st.results_content.Children().Clear();

        if (st.items.empty()) {
            StackPanel holder = empty_state(glyph(0xE721), "没有找到相关作者",
                                            "试试更换关键词，或改用更短的作者名搜索。", "");
            holder.Padding(Thickness{0, 56, 0, 56});
            st.results_content.Children().Append(holder);
            st.pagination.Visibility(Visibility::Collapsed);
            return;
        }

        st.grid_columns = 0;
        Grid grid = build_results_grid(st, current_root_width(st));
        st.results_content.Children().Append(grid);
        st.pagination.Visibility(Visibility::Visible);
        st.prev_button.IsEnabled(page > 1);
        st.next_button.IsEnabled(page < total_pages);
        st.rebuilding = true;
        st.page_box.Items().Clear();
        for (uint32_t i = 1; i <= total_pages; ++i) {
            st.page_box.Items().Append(box_value(hs(std::to_string(i))));
        }
        st.page_box.SelectedIndex(static_cast<int>(page) - 1);
        st.page_box.IsEnabled(true);
        st.rebuilding = false;
        st.page_label.Text(hs("/ " + std::to_string(total_pages) + " 页"));
    }

    void render_error(ArtistSearchState& st, const std::string& error, uint32_t target_page) {
        st.has_results = false;
        st.items.clear();
        st.page = std::max<uint32_t>(1, target_page);
        st.grid_columns = 0;
        st.results_content.Children().Clear();
        StackPanel holder = empty_state(glyph(0xE783), "搜索失败",
                                        error.empty() ? "请检查网络连接后重试。" : error, "");
        holder.Padding(Thickness{0, 56, 0, 56});
        Button retry = button("重试", true, 13.5);
        retry.HorizontalAlignment(HorizontalAlignment::Center);
        retry.MinWidth(96);
        on_click(retry, [this]() { start_search(state_->page, false); });
        holder.Children().Append(retry);
        st.results_content.Children().Append(holder);
        st.pagination.Visibility(Visibility::Collapsed);
    }

    void start_search(uint32_t target_page, bool scroll_top) {
        auto st = state_;
        auto guard = st->guard;
        if (!guard->alive.load()) return;

        const uint32_t requested = std::max<uint32_t>(1, target_page);
        const std::string query = trim_copy(us(st->keyword_box.Text()));
        const uint64_t gen = ++guard->gen;
        st->loading = true;
        st->page = requested;
        show_search_loading();
        if (scroll_top) {
            try {
                st->root.ScrollToVerticalOffset(0.0);
            } catch (...) {
            }
        }
        AppServices* services = &host().services();
        std::weak_ptr<ArtistSearchState> weak = st;
        std::thread([this, guard, weak, gen, services, query, requested]() mutable {
            bool ok = true;
            ArtistSearchResult result;
            std::string error;
            try {
                result = services->search_artists(query, requested);
            } catch (const AppError& e) {
                ok = false;
                error = e.what();
            } catch (const std::exception& e) {
                ok = false;
                error = e.what();
            } catch (...) {
                ok = false;
                error = "搜索作者时发生未知错误。";
            }
            if (!guard->alive.load() || guard->gen.load() != gen) return;
            ui_post([this, guard, weak, gen, ok, requested, result, error]() mutable {
                if (!guard->alive.load() || guard->gen.load() != gen) return;
                auto st = weak.lock();
                if (!st) return;
                st->loading = false;
                if (ok) render_results(*st, result, requested);
                else render_error(*st, error, requested);
            });
        }).detach();
    }

    void build() {
        auto st = std::make_shared<ArtistSearchState>();
        state_ = st;

        ScrollViewer root;
        root.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
        root.HorizontalScrollMode(ScrollMode::Disabled);
        root.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
        root.VerticalScrollMode(ScrollMode::Auto);

        StackPanel page;
        page.Padding(Thickness{kPagePadX, kPagePadTop, kPagePadX, kPagePadBottom});
        page.Spacing(18);

        // Search toolbar. Mirrors the website's top filter row: current genre caption,
        // tag, sort, release date, duration, search field with an inline magnifier and the
        // switch back to the video search page at the far right.
        Grid bar;
        bar.HorizontalAlignment(HorizontalAlignment::Stretch);
        bar.ColumnSpacing(8);
        for (int i = 0; i < 7; ++i) bar.ColumnDefinitions().Append(ColumnDefinition());
        for (int i = 0; i < 5; ++i) bar.ColumnDefinitions().GetAt(i).Width(auto_length());
        bar.ColumnDefinitions().GetAt(5).Width(star_length());
        bar.ColumnDefinitions().GetAt(6).Width(auto_length());

        Button genre_button;
        genre_button.Height(40);
        genre_button.MinWidth(0);
        genre_button.MinHeight(0);
        genre_button.Padding(Thickness{2, 0, 6, 0});
        genre_button.CornerRadius(CornerRadius{6, 6, 6, 6});
        genre_button.Background(brush(0x000000, 0.0));
        genre_button.BorderBrush(brush(0x000000, 0.0));
        genre_button.BorderThickness(Thickness{0, 0, 0, 0});
        genre_button.VerticalAlignment(VerticalAlignment::Center);
        genre_button.HorizontalAlignment(HorizontalAlignment::Left);
        {
            auto res = genre_button.Resources();
            res.Insert(box_value(L"ButtonBackgroundPointerOver"), brush(palette().subtle_hover));
            res.Insert(box_value(L"ButtonBackgroundPressed"), brush(palette().subtle_pressed));
            res.Insert(box_value(L"ButtonBorderBrush"), brush(0x000000, 0.0));
            res.Insert(box_value(L"ButtonBorderBrushPointerOver"), brush(0x000000, 0.0));
            res.Insert(box_value(L"ButtonBorderBrushPressed"), brush(0x000000, 0.0));
        }
        StackPanel genre_content;
        genre_content.Orientation(Orientation::Horizontal);
        genre_content.Spacing(10);
        genre_content.VerticalAlignment(VerticalAlignment::Center);
        TextBlock genre_label = text("全部类型", 26, true, false);
        genre_label.FontWeight(winrt::Windows::UI::Text::FontWeights::SemiBold());
        genre_label.TextWrapping(TextWrapping::NoWrap);
        genre_label.VerticalAlignment(VerticalAlignment::Center);
        genre_label.Foreground(brush(palette().text));
        FontIcon genre_chevron;
        genre_chevron.Glyph(glyph(0xE70D));
        genre_chevron.FontSize(12);
        genre_chevron.Foreground(brush(palette().text));
        genre_chevron.VerticalAlignment(VerticalAlignment::Center);
        genre_content.Children().Append(genre_label);
        genre_content.Children().Append(genre_chevron);
        genre_button.Content(genre_content);
        bar.Children().Append(genre_button);

        Button filter_toggle = make_category_button("标签");
        on_click(filter_toggle, [this]() {
            // The tag filter lives in the video-search panel; jump there with the keyword.
            const std::string keyword_text = trim_copy(us(state_->keyword_box.Text()));
            if (keyword_text.empty()) host().navigate(Route::Search, "");
            else host().open_search(keyword_text);
        });
        Grid::SetColumn(filter_toggle, 1);
        bar.Children().Append(filter_toggle);

        Button sort_button = make_category_button("排序方式");
        Grid::SetColumn(sort_button, 2);
        bar.Children().Append(sort_button);

        Button date_button = make_category_button("发布日期");
        Grid::SetColumn(date_button, 3);
        bar.Children().Append(date_button);

        Button duration_button = make_category_button("时长");
        Grid::SetColumn(duration_button, 4);
        bar.Children().Append(duration_button);

        TextBox keyword;
        keyword.PlaceholderText(hs("搜索"));
        keyword.FontSize(14.5);
        keyword.Height(40);
        keyword.Padding(Thickness{12, 8, 38, 8});
        keyword.CornerRadius(CornerRadius{6, 6, 6, 6});
        keyword.VerticalAlignment(VerticalAlignment::Center);
        keyword.Text(hs(initial_query_));
        keyword.KeyDown([this](winrt::Windows::Foundation::IInspectable const&,
                               KeyRoutedEventArgs const& args) {
            if (args.Key() == winrt::Windows::System::VirtualKey::Enter) {
                args.Handled(true);
                start_search(1, true);
            }
        });

        Grid search_host;
        search_host.HorizontalAlignment(HorizontalAlignment::Stretch);
        search_host.MaxWidth(360.0);
        search_host.VerticalAlignment(VerticalAlignment::Center);
        search_host.Children().Append(keyword);
        FontIcon search_icon;
        search_icon.Glyph(glyph(0xE721));
        search_icon.FontSize(16);
        search_icon.Foreground(brush(palette().text_muted));
        search_icon.HorizontalAlignment(HorizontalAlignment::Right);
        search_icon.VerticalAlignment(VerticalAlignment::Center);
        search_icon.Margin(Thickness{0, 0, 12, 0});
        search_icon.IsHitTestVisible(false);
        search_host.Children().Append(search_icon);
        Grid::SetColumn(search_host, 5);
        bar.Children().Append(search_host);

        Button to_videos = ghost_button("搜索作品", 13.5);
        to_videos.Height(40);
        to_videos.MinWidth(0);
        to_videos.Padding(Thickness{10, 0, 10, 0});
        to_videos.Foreground(brush(palette().text));
        to_videos.VerticalAlignment(VerticalAlignment::Center);
        to_videos.HorizontalAlignment(HorizontalAlignment::Right);
        StackPanel video_label;
        video_label.Orientation(Orientation::Horizontal);
        video_label.Spacing(7);
        FontIcon video_icon;
        video_icon.Glyph(glyph(0xE714));
        video_icon.FontSize(15);
        video_icon.Foreground(brush(palette().text));
        video_icon.VerticalAlignment(VerticalAlignment::Center);
        video_label.Children().Append(video_icon);
        TextBlock video_text = text("搜索作品", 13.5, false, false);
        video_text.Foreground(brush(palette().text));
        video_text.VerticalAlignment(VerticalAlignment::Center);
        video_label.Children().Append(video_text);
        to_videos.Content(video_label);
        on_click(to_videos, [this]() {
            // The search-type switch keeps the typed keyword when moving back to videos.
            const std::string keyword_text = trim_copy(us(state_->keyword_box.Text()));
            if (keyword_text.empty()) {
                host().navigate(Route::Search, "");
            } else {
                host().open_search(keyword_text);
            }
        });
        Grid::SetColumn(to_videos, 6);
        bar.Children().Append(to_videos);
        page.Children().Append(bar);
        st->genre_button = genre_button;
        st->genre_label = genre_label;
        st->sort_button = sort_button;
        st->date_button = date_button;
        st->duration_button = duration_button;

        StackPanel results_content;
        page.Children().Append(results_content);

        // Pagination, identical to the video search page.
        StackPanel pagination;
        pagination.Orientation(Orientation::Horizontal);
        pagination.Spacing(8);
        pagination.HorizontalAlignment(HorizontalAlignment::Center);
        pagination.Padding(Thickness{0, 10, 0, 4});
        pagination.Visibility(Visibility::Collapsed);

        Button prev = button("上一页", false, 13.5);
        prev.MinWidth(0);
        on_click(prev, [this]() {
            auto st = state_;
            if (!st->loading && st->page > 1) start_search(st->page - 1, true);
        });
        pagination.Children().Append(prev);

        ComboBox page_box;
        page_box.Width(78);
        page_box.FontSize(13.5);
        page_box.VerticalAlignment(VerticalAlignment::Center);
        page_box.SelectionChanged([this](winrt::Windows::Foundation::IInspectable const&,
                                         SelectionChangedEventArgs const&) {
            auto st = state_;
            if (st->rebuilding || st->loading) return;
            const int index = st->page_box.SelectedIndex();
            if (index < 0) return;
            const uint32_t target = static_cast<uint32_t>(index + 1);
            if (target == st->page || target > st->total_pages) return;
            start_search(target, true);
        });
        pagination.Children().Append(page_box);

        TextBlock page_label = text("", 13, false, true);
        pagination.Children().Append(page_label);

        Button next = button("下一页", false, 13.5);
        next.MinWidth(0);
        on_click(next, [this]() {
            auto st = state_;
            if (!st->loading && st->page < st->total_pages) start_search(st->page + 1, true);
        });
        pagination.Children().Append(next);
        page.Children().Append(pagination);

        root.Content(page);

        st->root = root;
        st->keyword_box = keyword;
        st->results_content = results_content;
        st->pagination = pagination;
        st->prev_button = prev;
        st->next_button = next;
        st->page_box = page_box;
        st->page_label = page_label;

        root.SizeChanged([this](winrt::Windows::Foundation::IInspectable const&,
                                SizeChangedEventArgs const& args) {
            auto st = state_;
            const double width = args.NewSize().Width;
            if (width < 80.0) return;
            if (st->has_results && !st->loading && !st->items.empty() &&
                artist_columns_for(width) != st->grid_columns) {
                rebuild_results_grid(*st);
            }
        });
    }
};

}  // namespace

std::shared_ptr<View> make_artist_search_view(const std::string& initial_query) {
    return std::make_shared<ArtistSearchView>(initial_query);
}

}  // namespace hanime::ui
