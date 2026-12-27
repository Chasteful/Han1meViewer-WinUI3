// SearchPage.cpp — WinUI 3 implementation of the Search ("搜索") page.
//
// Layout is built programmatically on the UI thread. Blocking service calls run on detached
// worker threads and post their results back through ui::ui_post. Every in-flight request is
// tagged with a generation number so stale responses can never overwrite newer UI state, and
// every post callback locks a std::weak_ptr to its page state so nothing runs after the page
// has gone away.

#include "pch.h"

#include <winrt/Windows.System.h>
#include <winrt/Microsoft.UI.Xaml.Hosting.h>
#include <winrt/Microsoft.UI.Xaml.Input.h>

#include "AppContext.h"
#include "ArtistSearchPage.h"
#include "PageSupport.h"
#include "Ui.h"
#include "VideoCard.h"

#include "hanime/Error.h"
#include "hanime/Models.h"
#include "hanime/Service.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <functional>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace hanime::ui {
namespace {

std::string pct_encode(const std::string& value) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size() * 3);
    for (unsigned char c : value) {
        const bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                                (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
        if (unreserved) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0x0F]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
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

struct SearchSeed {
    std::string query;
    std::string genre;
    std::string tag;
};

SearchSeed parse_search_seed(const std::string& param) {
    SearchSeed seed;
    if (param.empty() || param[0] != '?') return seed;
    size_t start = 1;
    while (start <= param.size()) {
        size_t end = param.find('&', start);
        if (end == std::string::npos) end = param.size();
        const std::string pair = param.substr(start, end - start);
        const size_t eq = pair.find('=');
        if (eq != std::string::npos) {
            const std::string key = pct_decode(pair.substr(0, eq));
            const std::string value = pct_decode(pair.substr(eq + 1));
            if (key == "query") seed.query = value;
            else if (key == "genre") seed.genre = value;
            else if (key == "tag") seed.tag = value;
        }
        if (end == param.size()) break;
        start = end + 1;
    }
    return seed;
}

}  // namespace

std::string search_param_for(const std::string& query, const std::string& genre, const std::string& tag) {
    std::string out = "?";
    bool first = true;
    auto add = [&](const char* key, const std::string& value) {
        if (value.empty()) return;
        if (!first) out += "&";
        first = false;
        out += key;
        out += "=";
        out += pct_encode(value);
    };
    add("query", query);
    add("genre", genre);
    add("tag", tag);
    return out;
}

namespace {

using namespace page_support;
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using namespace winrt::Microsoft::UI::Xaml::Controls::Primitives;
using namespace winrt::Microsoft::UI::Xaml::Input;
using namespace winrt::Microsoft::UI::Xaml::Media;
using namespace winrt::Microsoft::UI::Xaml::Media::Imaging;
using namespace winrt::Microsoft::UI::Xaml::Shapes;
using namespace winrt::Microsoft::UI::Composition;
using namespace winrt::Windows::Foundation::Numerics;
using winrt::box_value;

std::string trim_copy(const std::string& value) {
    size_t begin = 0;
    size_t end = value.size();
    while (begin < end && (value[begin] == ' ' || value[begin] == '\t' || value[begin] == '\r' ||
                           value[begin] == '\n' || value[begin] == '\f' || value[begin] == '\v')) {
        ++begin;
    }
    while (end > begin && (value[end - 1] == ' ' || value[end - 1] == '\t' || value[end - 1] == '\r' ||
                           value[end - 1] == '\n' || value[end - 1] == '\f' || value[end - 1] == '\v')) {
        --end;
    }
    return value.substr(begin, end - begin);
}

// Rough text-width estimate used only for chip/tag wrapping decisions.
double estimate_text_width(const std::string& value, double font_size) {
    double width = 0.0;
    for (size_t i = 0; i < value.size();) {
        const unsigned char c = static_cast<unsigned char>(value[i]);
        if (c < 0x80) {
            width += (c == ' ') ? font_size * 0.32 : font_size * 0.56;
            ++i;
        } else if ((c & 0xE0) == 0xC0) {
            width += font_size * 0.62;
            i += 2;
        } else if ((c & 0xF0) == 0xE0) {
            width += font_size * 1.0;
            i += 3;
        } else {
            width += font_size * 1.0;
            i += 4;
        }
    }
    return width;
}
int results_columns_for(double root_width, bool simplified = false) {
    const double content = page_content_width(root_width);
    const double target = simplified ? kVideoSimplifiedCardTargetWidth : kVideoCardTargetWidth;
    const int cols =
        static_cast<int>(std::floor((content + kGridGap) / (target + kGridGap)));
    return std::max(1, std::min(simplified ? 10 : 6, cols));
}

Border thin_divider(double top = 2.0, double bottom = 2.0) {
    Border line;
    line.Height(1);
    line.Background(brush(palette().border));
    line.HorizontalAlignment(HorizontalAlignment::Stretch);
    line.Margin(Thickness{0, top, 0, bottom});
    return line;
}

// ---------------------------------------------------------------------------------------------
// SEARCH
// ---------------------------------------------------------------------------------------------

struct SearchGuard {
    std::atomic<bool> alive{true};
    std::atomic<uint64_t> gen{0};
    std::atomic<uint64_t> options_gen{0};
};

struct FlowItem {
    UIElement element{nullptr};
    double width = 0.0;
};

struct FlowHost {
    StackPanel host{nullptr};
    std::vector<FlowItem> items;
};

struct ToggleSpec {
    ToggleButton button{nullptr};
    std::string label;
    std::string value;
};

struct SearchState {
    std::shared_ptr<SearchGuard> guard = std::make_shared<SearchGuard>();

    // Page chrome.
    ScrollViewer root{nullptr};
    TextBox keyword_box{nullptr};
    Button filter_toggle{nullptr};
    TextBlock filter_toggle_label{nullptr};
    FontIcon filter_toggle_chevron{nullptr};
    Border filters_card{nullptr};
    StackPanel filters_body{nullptr};
    FrameworkElement toolbar{nullptr};
    bool filters_open = false;

    // Filter options.
    SearchOptions options;
    bool options_loaded = false;
    bool options_loading = false;
    bool filters_built = false;
    std::string options_error;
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
    ToggleSwitch broad_switch{nullptr};
    bool broad = false;
    std::vector<ToggleSpec> tag_specs;
    std::vector<ToggleSpec> brand_specs;
    std::vector<FlowHost> tag_flows;
    FlowHost brand_flow;
    std::vector<std::string> selected_tags;
    std::vector<std::string> selected_brands;
    // Initial filter values carried by a structured search link (artist / genre / tag).
    std::string seed_genre;
    std::string seed_tag;
    bool seed_genre_applied = false;
    bool seed_tag_applied = false;
    std::string seed_tag_value;   // canonical search key resolved from the option list
    bool seed_tag_checked = false;

    // Active filter chips.
    Grid active_container{nullptr};
    FlowHost active_flow;

    // Results.
    StackPanel results_header{nullptr};
    TextBlock results_summary{nullptr};
    ProgressRing results_spinner{nullptr};
    StackPanel results_content{nullptr};
    StackPanel pagination{nullptr};
    Button prev_button{nullptr};
    Button next_button{nullptr};
    ComboBox page_box{nullptr};
    TextBlock page_label{nullptr};
    std::vector<HanimeInfo> items;
    uint32_t page = 1;
    uint32_t total_pages = 1;
    bool loading = false;
    bool has_results = false;
    int grid_columns = 0;
    bool rebuilding = false;
};

double current_root_width(const SearchState& st) {
    try {
        const double w = st.root ? st.root.ActualWidth() : 0.0;
        return w > 100.0 ? w : 900.0;
    } catch (...) {
        return 900.0;
    }
}

void arrange_flow(FlowHost& flow, double available) {
    if (!flow.host) return;
    flow.host.Children().Clear();
    available = std::max(140.0, available);
    StackPanel row{nullptr};
    double used = 0.0;
    int in_row = 0;
    for (auto& item : flow.items) {
        if (!item.element) continue;
        const double w = std::min(item.width, available);
        if (auto fe = item.element.try_as<FrameworkElement>()) {
            fe.Width(w);
        }
        if (in_row > 0 && used + w > available + 0.5) {
            row = nullptr;
            in_row = 0;
            used = 0.0;
        }
        if (!row) {
            row = StackPanel();
            row.Orientation(Orientation::Horizontal);
            row.Spacing(8);
            flow.host.Children().Append(row);
            in_row = 0;
            used = 0.0;
        }
        row.Children().Append(item.element);
        used += w + 8.0;
        ++in_row;
    }
}

double active_flow_width_for(double root_width) {
    const double content = page_content_width(root_width);
    return std::max(120.0, content - 96.0);
}

void reflow_active(SearchState& st, double root_width) {
    arrange_flow(st.active_flow, active_flow_width_for(root_width));
}

void reflow_all(SearchState& st, double root_width) {
    const double content = page_content_width(root_width);
    const double filter_width = std::max(160.0, content - 44.0);
    for (auto& flow : st.tag_flows) arrange_flow(flow, filter_width);
    arrange_flow(st.brand_flow, filter_width);
    reflow_active(st, root_width);
}

bool option_selected(const std::vector<OptionItem>& choices, int index) {
    return index >= 0 && index < static_cast<int>(choices.size());
}

const OptionItem* option_at(const std::vector<OptionItem>& choices, int index) {
    if (index < 0 || index >= static_cast<int>(choices.size())) return nullptr;
    return &choices[static_cast<size_t>(index)];
}

void set_selected(std::vector<std::string>& values, const std::string& value, bool on) {
    const auto it = std::find(values.begin(), values.end(), value);
    if (on) {
        if (it == values.end()) values.push_back(value);
    } else if (it != values.end()) {
        values.erase(it);
    }
}

ToggleButton make_filter_toggle(const std::string& label) {
    ToggleButton t;
    t.Content(box_value(hs(label)));
    t.FontSize(12.5);
    t.MinHeight(32);
    t.MinWidth(0);
    t.Padding(Thickness{12, 4, 12, 6});
    t.CornerRadius(CornerRadius{16, 16, 16, 16});
    t.HorizontalAlignment(HorizontalAlignment::Left);
    t.VerticalAlignment(VerticalAlignment::Center);
    return t;
}

Button make_active_chip(const std::string& caption) {
    Button b;
    b.Content(box_value(hs(caption)));
    b.FontSize(12);
    b.MinHeight(30);
    b.MinWidth(0);
    b.Padding(Thickness{11, 4, 11, 5});
    b.CornerRadius(CornerRadius{14, 14, 14, 14});
    b.HorizontalAlignment(HorizontalAlignment::Left);
    b.VerticalAlignment(VerticalAlignment::Center);
    b.Background(brush(palette().chip));
    b.Foreground(brush(palette().text));
    b.BorderBrush(brush(palette().border));
    b.BorderThickness(Thickness{1, 1, 1, 1});
    auto res = b.Resources();
    res.Insert(box_value(L"ButtonBackgroundPointerOver"), brush(palette().chip_hover));
    res.Insert(box_value(L"ButtonBackgroundPressed"), brush(palette().chip_pressed));
    res.Insert(box_value(L"ButtonBorderBrushPointerOver"), brush(palette().border));
    res.Insert(box_value(L"ButtonBorderBrushPressed"), brush(palette().border));
    return b;
}

// The website renders the top-level filter categories as compact dark bordered buttons
// (label + chevron). Their flyouts hold the actual choices; unlike a ComboBox the button
// keeps a short category caption, matching the website's "排序方式 / 发布日期 / 时长" bar.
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

class SearchView final : public View {
public:
    explicit SearchView(const std::string& initial_query) {
        if (!initial_query.empty() && initial_query[0] == '?') {
            seed_ = parse_search_seed(initial_query);
            initial_query_ = seed_.query;
        } else {
            initial_query_ = initial_query;
        }
        build();
    }

    UIElement Root() override { return state_->root; }

    void OnNavigatedTo() override {
        auto st = state_;
        st->guard->alive.store(true);
        st->loading = false;
        if (!st->options_loaded) load_options();
        rebuild_active_chips();
        update_filter_toggle();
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
    std::shared_ptr<SearchState> state_;
    std::string initial_query_;
    SearchSeed seed_;

    int active_filter_count() const {
        auto st = state_;
        int count = 0;
        if (!trim_copy(us(st->keyword_box.Text())).empty()) ++count;
        if (st->filters_built) {
            if (st->genre_index > 0) ++count;
            if (st->sort_index > 0) ++count;
            if (st->date_index > 0) ++count;
            if (st->duration_index > 0) ++count;
            if (st->broad) ++count;
        }
        count += static_cast<int>(st->selected_tags.size());
        count += static_cast<int>(st->selected_brands.size());
        return count;
    }

    // The advanced panel now only hosts tags/brands/broad matching, so its badge must not
    // count the category controls shown beside it in the top toolbar.
    int advanced_filter_count() const {
        auto st = state_;
        if (!st->filters_built) return 0;
        int count = st->broad ? 1 : 0;
        count += static_cast<int>(st->selected_tags.size());
        count += static_cast<int>(st->selected_brands.size());
        return count;
    }

    void update_filter_toggle() {
        auto st = state_;
        if (!st->filter_toggle_label) return;
        const int count = advanced_filter_count();
        st->filter_toggle_label.Text(hs(count > 0 ? ("标签 · " + std::to_string(count)) : "标签"));
        if (!st->filter_toggle_chevron) return;
        st->filter_toggle_chevron.Glyph(glyph(st->filters_open ? 0xE70E : 0xE70D));
    }

    // Mirror the selected option indices onto the flyout check marks and the large genre
    // title. The website's category caption is the current genre (for example "2.5D").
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

    // Attach the loaded option lists to the four top-level dropdown buttons. The buttons
    // themselves are created in build() so their captions can be measured while options
    // load; only their flyouts depend on the option data.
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
                    on_filter_changed();
                });
                flyout.Items().Append(item);
                items.push_back(item);
            }
            button.Flyout(flyout);
        };
        bind(st->genre_button, st->genre_choices, st->genre_index, st->genre_menu_items);
        bind(st->sort_button, st->sort_choices, st->sort_index, st->sort_menu_items);
        bind(st->date_button, st->date_choices, st->date_index, st->date_menu_items);
        bind(st->duration_button, st->duration_choices, st->duration_index, st->duration_menu_items);
    }

    void on_filter_changed() {
        rebuild_active_chips();
        update_filter_toggle();
        start_search(1, false);
    }

    void reset_all_filters(bool do_search) {
        auto st = state_;
        st->rebuilding = true;
        st->keyword_box.Text(hs(""));
        st->genre_index = 0;
        st->sort_index = 0;
        st->date_index = 0;
        st->duration_index = 0;
        if (st->filters_built) {
            st->broad = false;
            if (st->broad_switch) st->broad_switch.IsOn(false);
            for (auto& spec : st->tag_specs) spec.button.IsChecked(false);
            for (auto& spec : st->brand_specs) spec.button.IsChecked(false);
        }
        st->selected_tags.clear();
        st->selected_brands.clear();
        st->rebuilding = false;
        refresh_choice_controls();
        rebuild_active_chips();
        update_filter_toggle();
        if (do_search) start_search(1, true);
    }

    void rebuild_active_chips() {
        auto st = state_;
        st->active_flow.host.Children().Clear();
        st->active_flow.items.clear();

        auto add_chip = [this, st](const std::string& label, std::function<void()> remove) {
            const std::string caption = label + "  ×";
            Button chip_button = make_active_chip(caption);
            on_click(chip_button, [this, remove = std::move(remove)]() {
                remove();
                refresh_choice_controls();
                rebuild_active_chips();
                update_filter_toggle();
                start_search(1, false);
            });
            const double width =
                std::min(estimate_text_width(caption, 12.0) + 34.0, 340.0);
            st->active_flow.items.push_back(FlowItem{chip_button, width});
            st->active_flow.host.Children().Append(chip_button);
        };

        const std::string keyword = trim_copy(us(st->keyword_box.Text()));
        if (!keyword.empty()) {
            add_chip("关键词：" + keyword, [this, st]() {
                st->rebuilding = true;
                st->keyword_box.Text(hs(""));
                st->rebuilding = false;
            });
        }
        if (st->filters_built) {
            if (st->genre_index > 0) {
                const OptionItem* opt = option_at(st->genre_choices, st->genre_index);
                if (opt) {
                    add_chip("类型：" + opt->label, [st]() { st->genre_index = 0; });
                }
            }
            if (st->sort_index > 0) {
                const OptionItem* opt = option_at(st->sort_choices, st->sort_index);
                if (opt) {
                    add_chip("排序：" + opt->label, [st]() { st->sort_index = 0; });
                }
            }
            if (st->date_index > 0) {
                const OptionItem* opt = option_at(st->date_choices, st->date_index);
                if (opt) {
                    add_chip("发布日期：" + opt->label, [st]() { st->date_index = 0; });
                }
            }
            if (st->duration_index > 0) {
                const OptionItem* opt = option_at(st->duration_choices, st->duration_index);
                if (opt) {
                    add_chip("时长：" + opt->label, [st]() { st->duration_index = 0; });
                }
            }
            if (st->broad) {
                add_chip("宽松匹配", [st]() {
                    st->rebuilding = true;
                    st->broad = false;
                    if (st->broad_switch) st->broad_switch.IsOn(false);
                    st->rebuilding = false;
                });
            }
        }
        for (const std::string& value : st->selected_tags) {
            std::string label;
            for (const auto& spec : st->tag_specs) {
                if (spec.value == value) {
                    label = spec.label;
                    break;
                }
            }
            add_chip("标签：" + (label.empty() ? value : label), [this, st, value]() {
                set_selected(st->selected_tags, value, false);
                st->rebuilding = true;
                for (auto& spec : st->tag_specs) {
                    if (spec.value == value) spec.button.IsChecked(false);
                }
                st->rebuilding = false;
            });
        }
        for (const std::string& value : st->selected_brands) {
            std::string label;
            for (const auto& spec : st->brand_specs) {
                if (spec.value == value) {
                    label = spec.label;
                    break;
                }
            }
            add_chip("品牌：" + (label.empty() ? value : label), [this, st, value]() {
                set_selected(st->selected_brands, value, false);
                st->rebuilding = true;
                for (auto& spec : st->brand_specs) {
                    if (spec.value == value) spec.button.IsChecked(false);
                }
                st->rebuilding = false;
            });
        }
        st->active_container.Visibility(st->active_flow.items.empty() ? Visibility::Collapsed
                                                                      : Visibility::Visible);
        reflow_active(*st, current_root_width(*st));
    }

    void show_options_state() {
        auto st = state_;
        st->filters_body.Children().Clear();
        if (st->options_loading) {
            StackPanel row;
            row.Orientation(Orientation::Horizontal);
            row.Spacing(10);
            row.Padding(Thickness{0, 8, 0, 8});
            ProgressRing ring = spinner(18);
            TextBlock t = text("正在加载筛选项…", 13, false, true);
            row.Children().Append(ring);
            row.Children().Append(t);
            st->filters_body.Children().Append(row);
            return;
        }
        StackPanel holder = empty_state(glyph(0xE783), "筛选项加载失败",
                                        st->options_error.empty() ? "请检查网络后重试。" : st->options_error,
                                        "");
        holder.Padding(Thickness{0, 14, 0, 14});
        Button retry = button("重新加载", true, 13.5);
        retry.HorizontalAlignment(HorizontalAlignment::Center);
        retry.MinWidth(104);
        on_click(retry, [this]() {
            auto st = state_;
            if (!st->options_loading && !st->options_loaded) load_options();
        });
        holder.Children().Append(retry);
        st->filters_body.Children().Append(holder);
    }

    void load_options() {
        auto st = state_;
        auto guard = st->guard;
        if (!guard->alive.load() || st->options_loading || st->options_loaded) return;
        st->options_loading = true;
        st->options_error.clear();
        show_options_state();
        const uint64_t ogen = ++guard->options_gen;
        AppServices* services = &host().services();
        std::weak_ptr<SearchState> weak = st;
        std::thread([this, guard, weak, ogen, services]() {
            bool ok = true;
            SearchOptions options;
            std::string error;
            try {
                options = services->get_search_options();
            } catch (const AppError& e) {
                ok = false;
                error = e.what();
            } catch (const std::exception& e) {
                ok = false;
                error = e.what();
            } catch (...) {
                ok = false;
                error = "加载筛选项时发生未知错误。";
            }
            if (!guard->alive.load() || guard->options_gen.load() != ogen) return;
            ui_post([this, guard, weak, ogen, ok, options, error]() mutable {
                if (!guard->alive.load() || guard->options_gen.load() != ogen) return;
                auto st = weak.lock();
                if (!st) return;
                st->options_loading = false;
                if (!ok) {
                    st->options_error = error;
                    show_options_state();
                    return;
                }
                st->options = std::move(options);
                st->options_loaded = true;
                st->options_error.clear();
                rebuild_filter_panel();
                update_filter_toggle();
            });
        }).detach();
    }

    void rebuild_filter_panel() {
        auto st = state_;
        st->rebuilding = true;

        st->genre_choices = st->options.genres;
        for (const auto& av : st->options.av_genres) {
            const bool exists = std::any_of(st->genre_choices.begin(), st->genre_choices.end(),
                                            [&av](const OptionItem& o) {
                                                return o.label == av.label && o.value == av.value;
                                            });
            if (!exists) st->genre_choices.push_back(av);
        }
        if (st->genre_choices.empty()) st->genre_choices.push_back(OptionItem{"全部", ""});
        st->sort_choices = st->options.sort;
        if (st->sort_choices.empty()) st->sort_choices.push_back(OptionItem{"最新上市", "最新上市"});
        st->date_choices = st->options.dates;
        if (st->date_choices.empty()) st->date_choices.push_back(OptionItem{"全部", ""});
        st->duration_choices = st->options.durations;
        if (st->duration_choices.empty()) st->duration_choices.push_back(OptionItem{"全部", ""});

        // A structured link carries display text (a genre label or tag name), while the search
        // request needs the site's canonical keys. Resolve both from the loaded option lists.
        bool seed_changed = false;
        if (!st->seed_genre_applied && !st->seed_genre.empty()) {
            st->seed_genre_applied = true;
            for (size_t i = 0; i < st->genre_choices.size(); ++i) {
                if (st->genre_choices[i].value == st->seed_genre ||
                    st->genre_choices[i].label == st->seed_genre) {
                    st->genre_index = static_cast<int>(i);
                    seed_changed = true;
                    break;
                }
            }
        }
        if (!st->seed_tag_applied && !st->seed_tag.empty()) {
            st->seed_tag_applied = true;
            std::string canonical;
            for (const auto& group : st->options.tags) {
                for (const auto& item : group.items) {
                    if (item.label == st->seed_tag) {
                        canonical = item.value;
                        break;
                    }
                }
                if (!canonical.empty()) break;
            }
            if (canonical.empty()) {
                for (const auto& group : st->options.tags) {
                    for (const auto& item : group.items) {
                        if (item.value == st->seed_tag) {
                            canonical = item.value;
                            break;
                        }
                    }
                    if (!canonical.empty()) break;
                }
            }
            st->seed_tag_value = canonical.empty() ? st->seed_tag : canonical;
            if (std::find(st->selected_tags.begin(), st->selected_tags.end(), st->seed_tag_value) ==
                st->selected_tags.end()) {
                st->selected_tags.push_back(st->seed_tag_value);
            }
            seed_changed = true;
        }

        st->tag_specs.clear();
        st->brand_specs.clear();
        st->tag_flows.clear();
        st->brand_flow = FlowHost{};

        StackPanel body;
        body.Spacing(14);

        ToggleSwitch sw;
        sw.Header(box_value(hs("关键词匹配")));
        sw.OnContent(box_value(hs("宽松")));
        sw.OffContent(box_value(hs("精确")));
        sw.FontSize(13.5);
        sw.MinWidth(0);
        sw.HorizontalAlignment(HorizontalAlignment::Left);
        sw.IsOn(st->broad);
        sw.Toggled([this](winrt::Windows::Foundation::IInspectable const&,
                          RoutedEventArgs const&) {
            auto st = state_;
            if (st->rebuilding) return;
            const bool now = st->broad_switch.IsOn();
            if (now == st->broad) return;
            st->broad = now;
            on_filter_changed();
        });
        st->broad_switch = sw;
        StackPanel broad_block;
        broad_block.Spacing(2);
        broad_block.Children().Append(sw);
        TextBlock broad_hint = text("宽松匹配会包含更多相关结果，精确匹配只返回高度相关的内容。", 12, false, true);
        broad_hint.TextWrapping(TextWrapping::Wrap);
        broad_block.Children().Append(broad_hint);
        body.Children().Append(broad_block);

        body.Children().Append(thin_divider(4, 4));

        StackPanel tag_head;
        tag_head.Spacing(3);
        tag_head.Children().Append(text("标签", 14, true, false));
        TextBlock tag_hint = text("点击标签即可切换选中状态，可同时选择多个标签。", 12, false, true);
        tag_hint.TextWrapping(TextWrapping::Wrap);
        tag_head.Children().Append(tag_hint);
        body.Children().Append(tag_head);

        if (st->options.tags.empty()) {
            body.Children().Append(text("暂无可用标签。", 12.5, false, true));
        }
        for (const auto& group : st->options.tags) {
            StackPanel block;
            block.Spacing(8);
            block.Margin(Thickness{0, 4, 0, 4});
            block.Children().Append(text(group.group, 12, true, true));

            FlowHost flow;
            flow.host = StackPanel();
            flow.host.Spacing(8);
            for (const auto& item : group.items) {
                ToggleButton toggle = make_filter_toggle(item.label);
                const double w = std::max(48.0, std::min(280.0, estimate_text_width(item.label, 12.5) + 32.0));
                toggle.Width(w);
                const std::string value = item.value;
                ToggleButton captured = toggle;
                auto on_toggled = [this, captured, value](winrt::Windows::Foundation::IInspectable const&,
                                                          RoutedEventArgs const&) {
                    auto st = state_;
                    if (st->rebuilding) return;
                    const auto checked = captured.IsChecked();
                    const bool on = checked != nullptr && checked.Value();
                    set_selected(st->selected_tags, value, on);
                    on_filter_changed();
                };
                toggle.Checked(on_toggled);
                toggle.Unchecked(on_toggled);
                if (!st->seed_tag_checked && !st->seed_tag_value.empty() && value == st->seed_tag_value) {
                    st->seed_tag_checked = true;
                    toggle.IsChecked(true);
                }
                flow.items.push_back(FlowItem{toggle, w});
                st->tag_specs.push_back(ToggleSpec{toggle, item.label, value});
                flow.host.Children().Append(toggle);
            }
            st->tag_flows.push_back(flow);
            block.Children().Append(flow.host);
            body.Children().Append(block);
        }

        if (!st->options.brands.empty()) {
            body.Children().Append(thin_divider(4, 4));
            StackPanel brand_head;
            brand_head.Spacing(3);
            brand_head.Children().Append(text("品牌", 14, true, false));
            TextBlock brand_hint = text("可同时选择多个品牌，选中的品牌会作为关键词参与搜索。", 12, false, true);
            brand_hint.TextWrapping(TextWrapping::Wrap);
            brand_head.Children().Append(brand_hint);
            body.Children().Append(brand_head);

            st->brand_flow = FlowHost{};
            st->brand_flow.host = StackPanel();
            st->brand_flow.host.Spacing(8);
            for (const auto& item : st->options.brands) {
                ToggleButton toggle = make_filter_toggle(item.label);
                const double w = std::max(48.0, std::min(280.0, estimate_text_width(item.label, 12.5) + 32.0));
                toggle.Width(w);
                const std::string value = item.value;
                ToggleButton captured = toggle;
                auto on_toggled = [this, captured, value](winrt::Windows::Foundation::IInspectable const&,
                                                          RoutedEventArgs const&) {
                    auto st = state_;
                    if (st->rebuilding) return;
                    const auto checked = captured.IsChecked();
                    const bool on = checked != nullptr && checked.Value();
                    set_selected(st->selected_brands, value, on);
                    on_filter_changed();
                };
                toggle.Checked(on_toggled);
                toggle.Unchecked(on_toggled);
                st->brand_flow.items.push_back(FlowItem{toggle, w});
                st->brand_specs.push_back(ToggleSpec{toggle, item.label, value});
                st->brand_flow.host.Children().Append(toggle);
            }
            body.Children().Append(st->brand_flow.host);
        }

        body.Children().Append(thin_divider(4, 2));

        Grid footer;
        footer.ColumnDefinitions().Append(ColumnDefinition());
        footer.ColumnDefinitions().GetAt(0).Width(star_length());
        footer.ColumnDefinitions().Append(ColumnDefinition());
        footer.ColumnDefinitions().GetAt(1).Width(auto_length());
        TextBlock note = text("更改筛选条件后会自动刷新结果", 12, false, true);
        note.TextWrapping(TextWrapping::Wrap);
        note.VerticalAlignment(VerticalAlignment::Center);
        footer.Children().Append(note);
        Button reset = ghost_button("重置筛选", 12.5);
        reset.Padding(Thickness{12, 6, 12, 7});
        reset.Foreground(brush(palette().accent));
        on_click(reset, [this]() { reset_all_filters(true); });
        Grid::SetColumn(reset, 1);
        footer.Children().Append(reset);
        body.Children().Append(footer);

        st->filters_body.Children().Clear();
        st->filters_body.Children().Append(body);
        st->filters_built = true;
        st->rebuilding = false;
        bind_choice_menus();
        refresh_choice_controls();
        reflow_all(*st, current_root_width(*st));
        update_filter_toggle();
        if (seed_changed) on_filter_changed();
    }

    Grid build_results_grid(SearchState& st, double root_width) {
        const double content = page_content_width(root_width);
        const bool simplified = !st.items.empty() && is_simplified_video_card(st.items.front());
        const int columns = results_columns_for(root_width, simplified);
        const double column_width = (content - kGridGap * (columns - 1)) / columns;
        const double card_width =
            std::max(simplified ? 96.0 : 200.0, std::min(360.0, column_width));

        Grid grid;
        grid.ColumnSpacing(kGridGap);
        grid.RowSpacing(kGridGap);
        for (int c = 0; c < columns; ++c) {
            ColumnDefinition cd;
            cd.Width(star_length());
            grid.ColumnDefinitions().Append(cd);
        }
        const size_t rows = (st.items.size() + static_cast<size_t>(columns) - 1) / static_cast<size_t>(columns);
        for (size_t r = 0; r < rows; ++r) {
            RowDefinition rd;
            rd.Height(auto_length());
            grid.RowDefinitions().Append(rd);
        }
        for (size_t i = 0; i < st.items.size(); ++i) {
            Button card = make_video_card(st.items[i], !simplified, card_width);
            Grid::SetColumn(card, static_cast<int>(i % static_cast<size_t>(columns)));
            Grid::SetRow(card, static_cast<int>(i / static_cast<size_t>(columns)));
            grid.Children().Append(card);
        }
        st.grid_columns = columns;
        return grid;
    }

    void rebuild_results_grid(SearchState& st) {
        if (!st.has_results || st.items.empty()) return;
        Grid grid = build_results_grid(st, current_root_width(st));
        st.results_content.Children().Clear();
        st.results_content.Children().Append(grid);
    }

    void show_search_loading() {
        auto st = state_;
        st->results_header.Visibility(Visibility::Visible);
        st->results_spinner.IsActive(true);
        st->results_spinner.Visibility(Visibility::Visible);
        if (!st->has_results) {
            st->results_summary.Text(hs("正在加载搜索结果…"));
            st->results_content.Children().Clear();
            StackPanel holder;
            holder.HorizontalAlignment(HorizontalAlignment::Center);
            holder.VerticalAlignment(VerticalAlignment::Center);
            holder.Spacing(12);
            holder.Padding(Thickness{0, 60, 0, 60});
            ProgressRing ring = spinner(30);
            ring.HorizontalAlignment(HorizontalAlignment::Center);
            TextBlock t = text("正在搜索作品，请稍候…", 13.5, false, true);
            t.HorizontalAlignment(HorizontalAlignment::Center);
            holder.Children().Append(ring);
            holder.Children().Append(t);
            st->results_content.Children().Append(holder);
            st->pagination.Visibility(Visibility::Collapsed);
        }
        st->prev_button.IsEnabled(false);
        st->next_button.IsEnabled(false);
        st->page_box.IsEnabled(false);
    }

    void render_results(SearchState& st, const SearchResult& result, uint32_t requested_page) {
        const uint32_t page = std::max<uint32_t>(1, result.page >= 1 ? result.page : requested_page);
        const uint32_t total_pages = std::max(result.total_pages, page);
        st.page = page;
        st.total_pages = total_pages;
        st.items = result.items;
        st.has_results = true;
        st.results_header.Visibility(Visibility::Visible);
        st.results_spinner.IsActive(false);
        st.results_spinner.Visibility(Visibility::Collapsed);
        st.results_content.Children().Clear();

        if (st.items.empty()) {
            st.results_summary.Text(hs("搜索结果"));
            StackPanel holder = empty_state(glyph(0xE721), "没有找到相关作品",
                                            "试试更换关键词、减少筛选条件，或换个排序方式。", "");
            holder.Padding(Thickness{0, 56, 0, 56});
            if (active_filter_count() > 0) {
                Button clear = button("清除筛选条件", false, 13.5);
                clear.HorizontalAlignment(HorizontalAlignment::Center);
                clear.MinWidth(132);
                on_click(clear, [this]() { reset_all_filters(true); });
                holder.Children().Append(clear);
            }
            st.results_content.Children().Append(holder);
            st.pagination.Visibility(Visibility::Collapsed);
            return;
        }

        st.results_summary.Text(hs("搜索结果 · 本页 " + std::to_string(st.items.size()) + " 部作品"));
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

    void render_error(SearchState& st, const std::string& error, uint32_t target_page) {
        st.has_results = false;
        st.items.clear();
        st.page = std::max<uint32_t>(1, target_page);
        st.grid_columns = 0;
        st.results_header.Visibility(Visibility::Visible);
        st.results_spinner.IsActive(false);
        st.results_spinner.Visibility(Visibility::Collapsed);
        st.results_summary.Text(hs("搜索失败"));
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

        SearchParams params;
        params.page = std::max<uint32_t>(1, target_page);
        const std::string query = trim_copy(us(st->keyword_box.Text()));
        if (!query.empty()) params.query = query;
        if (st->filters_built) {
            if (const OptionItem* o = option_at(st->genre_choices, st->genre_index);
                o && !o->value.empty()) {
                params.genre = o->value;
            }
            if (const OptionItem* o = option_at(st->sort_choices, st->sort_index);
                o && !o->value.empty()) {
                params.sort = o->value;
            }
            if (const OptionItem* o = option_at(st->date_choices, st->date_index);
                o && !o->value.empty()) {
                params.date = o->value;
            }
            if (const OptionItem* o = option_at(st->duration_choices, st->duration_index);
                o && !o->value.empty()) {
                params.duration = o->value;
            }
            params.broad = st->broad;
        }
        params.tags = st->selected_tags;
        // Brands are searched by keyword rather than the site's brands[] filter. Merge
        // them with the typed keyword so both remain part of the same query.
        std::string keyword_query = query;
        for (const std::string& brand : st->selected_brands) {
            const std::string keyword = trim_copy(brand);
            if (keyword.empty()) continue;
            if (!keyword_query.empty()) keyword_query += ' ';
            keyword_query += keyword;
        }
        if (!keyword_query.empty()) params.query = keyword_query;

        const uint64_t gen = ++guard->gen;
        st->loading = true;
        st->page = params.page;
        show_search_loading();
        if (scroll_top) {
            try {
                st->root.ScrollToVerticalOffset(0.0);
            } catch (...) {
            }
        }
        AppServices* services = &host().services();
        const uint32_t requested = params.page;
        std::weak_ptr<SearchState> weak = st;
        std::thread([this, guard, weak, gen, services, params = std::move(params), requested]() mutable {
            bool ok = true;
            SearchResult result;
            std::string error;
            try {
                result = services->search(params);
            } catch (const AppError& e) {
                ok = false;
                error = e.what();
            } catch (const std::exception& e) {
                ok = false;
                error = e.what();
            } catch (...) {
                ok = false;
                error = "搜索时发生未知错误。";
            }
            if (!guard->alive.load() || guard->gen.load() != gen) return;
            ui_post([this, guard, weak, gen, ok, requested, result, error]() mutable {
                if (!guard->alive.load() || guard->gen.load() != gen) return;
                auto st = weak.lock();
                if (!st) return;
                st->loading = false;
                st->results_spinner.IsActive(false);
                st->results_spinner.Visibility(Visibility::Collapsed);
                if (ok) render_results(*st, result, requested);
                else render_error(*st, error, requested);
            });
        }).detach();
    }

    void build() {
        auto st = std::make_shared<SearchState>();
        state_ = st;
        st->seed_genre = seed_.genre;
        st->seed_tag = seed_.tag;

        ScrollViewer root;
        root.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
        root.HorizontalScrollMode(ScrollMode::Disabled);
        root.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
        root.VerticalScrollMode(ScrollMode::Auto);

        StackPanel page;
        page.Padding(Thickness{kPagePadX, kPagePadTop, kPagePadX, kPagePadBottom});
        page.Spacing(18);

        // Search toolbar. Reading left to right this mirrors the website's filter row:
        // current genre title, advanced filters, sort, release date, duration, the search
        // field (with the magnifier on its left) and the artist-search switch at the far right.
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

        TextBlock filter_label{nullptr};
        FontIcon filter_chevron{nullptr};
        Button filter_toggle = make_category_button("高级筛选", &filter_label, &filter_chevron);
        filter_toggle.FontSize(13.5);
        on_click(filter_toggle, [this]() {
            auto st = state_;
            st->filters_open = !st->filters_open;
            st->filters_card.Visibility(st->filters_open ? Visibility::Visible
                                                          : Visibility::Collapsed);
            update_filter_toggle();
            if (st->filters_open && !st->options_loaded && !st->options_loading) load_options();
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
        keyword.Padding(Thickness{38, 8, 38, 8});
        keyword.CornerRadius(CornerRadius{6, 6, 6, 6});
        keyword.VerticalAlignment(VerticalAlignment::Center);
        keyword.Text(hs(initial_query_));
        keyword.KeyDown([this](winrt::Windows::Foundation::IInspectable const&,
                               KeyRoutedEventArgs const& args) {
            if (args.Key() == winrt::Windows::System::VirtualKey::Enter) {
                args.Handled(true);
                rebuild_active_chips();
                update_filter_toggle();
                start_search(1, true);
            }
        });

        Grid search_host;
        // Left aligned so the field sits right after the last category button with the same
        // 8px gap as the buttons have between them.
        search_host.HorizontalAlignment(HorizontalAlignment::Left);
        search_host.Width(360.0);
        search_host.VerticalAlignment(VerticalAlignment::Center);
        search_host.Children().Append(keyword);
        Button search_button = icon_button(L"\uE721", L"搜索");
        search_button.Width(38);
        search_button.Height(40);
        search_button.CornerRadius(CornerRadius{6, 0, 0, 6});
        search_button.HorizontalAlignment(HorizontalAlignment::Left);
        search_button.VerticalAlignment(VerticalAlignment::Center);
        on_click(search_button, [this]() {
            rebuild_active_chips();
            update_filter_toggle();
            start_search(1, true);
        });
        search_host.Children().Append(search_button);
        Grid::SetColumn(search_host, 5);
        bar.Children().Append(search_host);

        Button to_artists = ghost_button("搜索作者", 13.5);
        to_artists.Height(40);
        to_artists.MinWidth(0);
        to_artists.Padding(Thickness{10, 0, 10, 0});
        to_artists.Foreground(brush(palette().text));
        to_artists.VerticalAlignment(VerticalAlignment::Center);
        to_artists.HorizontalAlignment(HorizontalAlignment::Right);
        StackPanel artist_label;
        artist_label.Orientation(Orientation::Horizontal);
        artist_label.Spacing(7);
        FontIcon artist_icon;
        artist_icon.Glyph(glyph(0xE77B));  // Contact: person silhouette
        artist_icon.FontSize(15);
        artist_icon.Foreground(brush(palette().text));
        artist_icon.VerticalAlignment(VerticalAlignment::Center);
        artist_label.Children().Append(artist_icon);
        TextBlock artist_text = text("搜索作者", 13.5, false, false);
        artist_text.Foreground(brush(palette().text));
        artist_text.VerticalAlignment(VerticalAlignment::Center);
        artist_label.Children().Append(artist_text);
        to_artists.Content(artist_label);
        on_click(to_artists, [this]() {
            // The website's search-type switch keeps the typed keyword when moving to artists.
            const std::string keyword_text = trim_copy(us(state_->keyword_box.Text()));
            std::string param = "?type=artist";
            if (!keyword_text.empty()) param += "&query=" + pct_encode(keyword_text);
            host().navigate(Route::Search, param);
        });
        Grid::SetColumn(to_artists, 6);
        bar.Children().Append(to_artists);

        page.Children().Append(bar);
        st->toolbar = bar;
        st->genre_button = genre_button;
        st->genre_label = genre_label;
        st->sort_button = sort_button;
        st->date_button = date_button;
        st->duration_button = duration_button;

        // Active filter chips.
        Grid active;
        active.ColumnDefinitions().Append(ColumnDefinition());
        active.ColumnDefinitions().GetAt(0).Width(star_length());
        active.Visibility(Visibility::Collapsed);

        FlowHost active_flow;
        active_flow.host = StackPanel();
        active_flow.host.Spacing(8);
        active_flow.host.VerticalAlignment(VerticalAlignment::Center);
        active.Children().Append(active_flow.host);
        page.Children().Append(active);

        // Filters card.
        StackPanel filters_body;
        Border filters_card;
        filters_card.Background(brush(palette().card));
        filters_card.BorderBrush(brush(palette().border));
        filters_card.BorderThickness(Thickness{1, 1, 1, 1});
        filters_card.CornerRadius(CornerRadius{8, 8, 8, 8});
        filters_card.Padding(Thickness{22, 18, 22, 18});
        filters_card.Child(filters_body);
        filters_card.Visibility(Visibility::Collapsed);
        page.Children().Append(filters_card);

        // Results header.
        StackPanel results_header;
        results_header.Orientation(Orientation::Horizontal);
        results_header.Spacing(10);
        results_header.Visibility(Visibility::Collapsed);
        TextBlock results_summary = text("", 15, true, false);
        results_summary.VerticalAlignment(VerticalAlignment::Center);
        ProgressRing results_spinner = spinner(18);
        results_spinner.IsActive(false);
        results_spinner.Visibility(Visibility::Collapsed);
        results_spinner.VerticalAlignment(VerticalAlignment::Center);
        results_header.Children().Append(results_summary);
        results_header.Children().Append(results_spinner);
        page.Children().Append(results_header);

        StackPanel results_content;
        page.Children().Append(results_content);

        // Pagination.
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
        st->filter_toggle = filter_toggle;
        st->filter_toggle_label = filter_label;
        st->filter_toggle_chevron = filter_chevron;
        st->filters_card = filters_card;
        st->filters_body = filters_body;
        st->active_container = active;
        st->active_flow = active_flow;
        st->results_header = results_header;
        st->results_summary = results_summary;
        st->results_spinner = results_spinner;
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
            reflow_all(*st, width);
            if (st->has_results && !st->loading && !st->items.empty()) {
                const bool simplified = is_simplified_video_card(st->items.front());
                if (results_columns_for(width, simplified) != st->grid_columns) {
                    rebuild_results_grid(*st);
                }
            }
        });

        update_filter_toggle();
    }
};

}  // namespace

namespace {

bool search_param_is_artist(const std::string& param) {
    if (param.size() < 2 || param[0] != '?') return false;
    size_t start = 1;
    while (start <= param.size()) {
        size_t end = param.find('&', start);
        if (end == std::string::npos) end = param.size();
        const std::string pair = param.substr(start, end - start);
        const size_t eq = pair.find('=');
        if (eq != std::string::npos && pct_decode(pair.substr(0, eq)) == "type" &&
            pct_decode(pair.substr(eq + 1)) == "artist") {
            return true;
        }
        if (end == param.size()) break;
        start = end + 1;
    }
    return false;
}

}  // namespace

std::shared_ptr<View> make_search_view(const std::string& initial_query) {
    if (search_param_is_artist(initial_query)) return make_artist_search_view(initial_query);
    return std::make_shared<SearchView>(initial_query);
}

}  // namespace hanime::ui
