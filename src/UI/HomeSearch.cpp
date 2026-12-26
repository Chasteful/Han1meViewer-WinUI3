// HomeSearch.cpp — WinUI 3 implementation of the Home ("首页") and Search ("搜索") pages.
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
#include "Ui.h"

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

constexpr double kPagePadX = 36.0;
constexpr double kPagePadTop = 26.0;
constexpr double kPagePadBottom = 36.0;
constexpr double kGridGap = 16.0;
constexpr double kTargetCardWidth = 236.0;

std::wstring glyph(uint32_t code) { return std::wstring(1, static_cast<wchar_t>(code)); }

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

GridLength star_length() { return GridLength{1.0, GridUnitType::Star}; }
GridLength auto_length() { return GridLength{0.0, GridUnitType::Auto}; }

double page_content_width(double root_width) {
    return std::max(240.0, root_width - 2.0 * kPagePadX - 2.0);
}

int results_columns_for(double root_width) {
    const double content = page_content_width(root_width);
    const int cols = static_cast<int>(std::floor((content + kGridGap) / (kTargetCardWidth + kGridGap)));
    return std::max(1, std::min(6, cols));
}

StackPanel labeled_field(const std::string& label, const UIElement& control) {
    StackPanel p;
    p.Spacing(6);
    p.HorizontalAlignment(HorizontalAlignment::Stretch);
    TextBlock caption = text(label, 12.5, true, true);
    caption.TextWrapping(TextWrapping::NoWrap);
    p.Children().Append(caption);
    p.Children().Append(control);
    return p;
}

Border thin_divider(double top = 2.0, double bottom = 2.0) {
    Border line;
    line.Height(1);
    line.Background(brush(palette().border));
    line.HorizontalAlignment(HorizontalAlignment::Stretch);
    line.Margin(Thickness{0, top, 0, bottom});
    return line;
}

Button icon_label_button(const std::wstring& icon_glyph, const std::string& label, double font_size = 13.5) {
    Button b;
    StackPanel row;
    row.Orientation(Orientation::Horizontal);
    row.Spacing(8);
    FontIcon ic;
    ic.Glyph(icon_glyph);
    ic.FontSize(13);
    ic.Foreground(brush(palette().text));
    TextBlock t = text(label, font_size, false, false);
    row.Children().Append(ic);
    row.Children().Append(t);
    b.Content(row);
    b.FontSize(font_size);
    b.MinWidth(0);
    return b;
}

// ---------------------------------------------------------------------------------------------
// Shared video card
// ---------------------------------------------------------------------------------------------

struct VideoCardParts {
    Button card{nullptr};
    Border cover{nullptr};
};

VideoCardParts build_video_card(const HanimeInfo& item, bool show_duration_badge,
                                double card_width, bool fluid) {
    const double inner_width = std::max(80.0, card_width - 16.0);
    const double cover_height = std::max(104.0, std::min(196.0, std::round(inner_width * 0.5625)));

    StackPanel body;
    body.Spacing(7);
    body.Padding(Thickness{8, 8, 8, 10});

    Grid cover_host;
    Border cover = round_image(item.cover_url, inner_width, cover_height, 6.0);
    if (fluid) {
        cover.Width(std::numeric_limits<double>::quiet_NaN());
        cover.HorizontalAlignment(HorizontalAlignment::Stretch);
        if (Image image = cover.Child().try_as<Image>()) {
            image.Width(std::numeric_limits<double>::quiet_NaN());
            image.Height(std::numeric_limits<double>::quiet_NaN());
            image.HorizontalAlignment(HorizontalAlignment::Stretch);
            image.VerticalAlignment(VerticalAlignment::Stretch);
        }
        if (RectangleGeometry clip = cover.Clip().try_as<RectangleGeometry>()) {
            cover.SizeChanged([clip](winrt::Windows::Foundation::IInspectable const&,
                                     SizeChangedEventArgs const& args) {
                const double w = args.NewSize().Width;
                const double h = args.NewSize().Height;
                if (w > 0.0 && h > 0.0) {
                    clip.Rect(winrt::Windows::Foundation::Rect{0.0f, 0.0f, static_cast<float>(w),
                                                               static_cast<float>(h)});
                }
            });
        }
    }
    cover_host.Children().Append(cover);
    if (show_duration_badge) {
        const bool has_like_rate = item.like_rate && !item.like_rate->empty();
        const bool has_duration = item.duration && !item.duration->empty();
        if (has_like_rate || has_duration) {
            auto make_badge = [](const auto& content) {
                Border badge;
                badge.Background(brush(0x000000, 0.3));
                badge.CornerRadius(CornerRadius{4, 4, 4, 4});
                badge.Padding(Thickness{6, 2, 6, 3});
                badge.Child(content);
                return badge;
            };
            StackPanel badges;
            badges.Orientation(Orientation::Horizontal);
            badges.Spacing(4);
            badges.HorizontalAlignment(HorizontalAlignment::Right);
            badges.VerticalAlignment(VerticalAlignment::Bottom);
            badges.Margin(Thickness{0, 0, 6, 6});
            if (has_like_rate) {
                StackPanel row;
                row.Orientation(Orientation::Horizontal);
                row.Spacing(3);
                row.VerticalAlignment(VerticalAlignment::Center);
                FontIcon thumb;
                thumb.Glyph(glyph(0xE8E1));  // Like
                thumb.FontSize(10.5);
                thumb.Foreground(brush(0xFFFFFF));
                thumb.VerticalAlignment(VerticalAlignment::Center);
                TextBlock rate = text(*item.like_rate, 11, true, false);
                rate.Foreground(brush(0xFFFFFF));
                row.Children().Append(thumb);
                row.Children().Append(rate);
                badges.Children().Append(make_badge(row));
            }
            if (has_duration) {
                TextBlock dt;
                dt.Text(hs(*item.duration));
                dt.FontSize(11);
                dt.FontWeight(winrt::Windows::UI::Text::FontWeights::SemiBold());
                dt.Foreground(brush(0xFFFFFF));
                badges.Children().Append(make_badge(dt));
            }
            cover_host.Children().Append(badges);
        }
    }
    body.Children().Append(cover_host);

    TextBlock title;
    title.Text(hs(item.title.empty() ? std::string("未命名作品") : item.title));
    title.FontSize(14);
    title.FontWeight(winrt::Windows::UI::Text::FontWeights::SemiBold());
    title.Foreground(brush(palette().text));
    title.TextWrapping(TextWrapping::Wrap);
    title.MaxLines(2);
    title.TextTrimming(TextTrimming::CharacterEllipsis);
    title.LineHeight(20);
    title.Height(40);
    body.Children().Append(title);

    // Footer: artist + the site's own relative date on the left, view count pushed to the right.
    Grid meta;
    meta.MinHeight(18);
    meta.ColumnSpacing(8);
    meta.ColumnDefinitions().Append(ColumnDefinition());
    meta.ColumnDefinitions().GetAt(0).Width(star_length());
    meta.ColumnDefinitions().Append(ColumnDefinition());
    meta.ColumnDefinitions().GetAt(1).Width(auto_length());

    std::string credits;
    auto add_credit = [&credits](const std::optional<std::string>& value) {
        if (!value || value->empty()) return;
        if (!credits.empty()) credits += " \xC2\xB7 ";  // middle dot
        credits += *value;
    };
    add_credit(item.current_artist);
    add_credit(item.upload_time);
    TextBlock byline = text(credits, 12, false, true);
    byline.TextWrapping(TextWrapping::NoWrap);
    byline.TextTrimming(TextTrimming::CharacterEllipsis);
    byline.HorizontalAlignment(HorizontalAlignment::Left);
    byline.VerticalAlignment(VerticalAlignment::Center);
    meta.Children().Append(byline);

    if (item.views && !item.views->empty()) {
        StackPanel view_row;
        view_row.Orientation(Orientation::Horizontal);
        view_row.Spacing(5);
        view_row.HorizontalAlignment(HorizontalAlignment::Right);
        view_row.VerticalAlignment(VerticalAlignment::Center);
        FontIcon eye;
        eye.Glyph(glyph(0xE7B3));
        eye.FontSize(11);
        eye.Foreground(brush(palette().text_muted));
        TextBlock views = text(*item.views, 12, false, true);
        view_row.Children().Append(eye);
        view_row.Children().Append(views);
        Grid::SetColumn(view_row, 1);
        meta.Children().Append(view_row);
    }
    body.Children().Append(meta);

    Button card;
    card.Content(body);
    if (!fluid) card.Width(card_width);
    card.MinWidth(0);
    card.MinHeight(0);
    card.Padding(Thickness{0, 0, 0, 0});
    card.HorizontalAlignment(fluid ? HorizontalAlignment::Stretch : HorizontalAlignment::Left);
    card.VerticalAlignment(VerticalAlignment::Top);
    card.HorizontalContentAlignment(HorizontalAlignment::Stretch);
    card.VerticalContentAlignment(VerticalAlignment::Top);
    card.Background(brush(palette().card));
    card.BorderBrush(brush(palette().border));
    card.BorderThickness(Thickness{1, 1, 1, 1});
    card.CornerRadius(CornerRadius{8, 8, 8, 8});

    auto res = card.Resources();
    res.Insert(box_value(L"ButtonBackgroundPointerOver"), brush(palette().card_hover));
    res.Insert(box_value(L"ButtonBackgroundPressed"), brush(palette().card_pressed));
    res.Insert(box_value(L"ButtonBorderBrushPointerOver"), brush(palette().border));
    res.Insert(box_value(L"ButtonBorderBrushPressed"), brush(palette().border));

    if (!item.video_code.empty()) {
        const std::string code = item.video_code;
        on_click(card, [code]() { host().open_video(code); });
    }
    return VideoCardParts{card, cover};
}

Button make_video_card(const HanimeInfo& item, bool show_duration_badge, double card_width) {
    return build_video_card(item, show_duration_badge, card_width, false).card;
}

// ---------------------------------------------------------------------------------------------
// HOME
// ---------------------------------------------------------------------------------------------

struct HomeGuard {
    std::atomic<bool> alive{true};
    std::atomic<uint64_t> gen{0};
};

struct HomeSectionState {
    std::vector<HanimeInfo> items;
    StackPanel root{nullptr};
    Grid viewport{nullptr};
    StackPanel rail{nullptr};
    std::vector<Button> cards;
    std::vector<Border> covers;
    Button prev{nullptr};
    Button next{nullptr};
    ImplicitAnimationCollection implicit_animations{nullptr};
    int columns = 0;  // cards shown per page at the current width
    int page = 0;
    double card_width = 0.0;
};

struct HomeState {
    std::shared_ptr<HomeGuard> guard = std::make_shared<HomeGuard>();
    ScrollViewer root{nullptr};
    TextBlock greeting{nullptr};
    Button refresh{nullptr};
    ProgressRing busy{nullptr};
    StackPanel content{nullptr};
    std::vector<std::shared_ptr<HomeSectionState>> sections;
    int layout_columns = 0;
    double layout_content_width = -1.0;
    bool loading = false;
    bool has_content = false;
};

void add_stop(LinearGradientBrush& gradient, double offset, const winrt::Windows::UI::Color& c) {
    GradientStop stop;
    stop.Color(c);
    stop.Offset(offset);
    gradient.GradientStops().Append(stop);
}

LinearGradientBrush make_gradient(const winrt::Windows::Foundation::Point& start,
                                  const winrt::Windows::Foundation::Point& end,
                                  std::initializer_list<std::pair<double, winrt::Windows::UI::Color>> stops) {
    LinearGradientBrush g;
    g.StartPoint(start);
    g.EndPoint(end);
    for (const auto& s : stops) add_stop(g, s.first, s.second);
    return g;
}

double hero_height_for(double width) {
    // Keep the featured banner close to the site's 21:9 hero (instead of a short, letterbox-like
    // strip that crops most of the picture at full screen).  Clamp for tiny and very wide windows.
    return std::max(240.0, std::min(760.0, std::round(width * 9.0 / 21.0)));
}

Button make_home_hero(const Banner& banner, double hero_width) {
    const double hero_height = hero_height_for(hero_width);
    const winrt::Windows::UI::Color on_image = color(0xFFFFFF);

    Grid layers;
    layers.HorizontalAlignment(HorizontalAlignment::Stretch);
    layers.VerticalAlignment(VerticalAlignment::Stretch);

    Image img;
    img.Stretch(Stretch::UniformToFill);
    img.HorizontalAlignment(HorizontalAlignment::Stretch);
    img.VerticalAlignment(VerticalAlignment::Stretch);
    try {
        const std::string local = host().media().proxify(banner.pic_url);
        if (!local.empty()) {
            BitmapImage bmp;
            bmp.DecodePixelWidth(1600);
            bmp.UriSource(winrt::Windows::Foundation::Uri(hs(local)));
            img.Source(bmp);
        }
    } catch (...) {
    }
    layers.Children().Append(img);

    Border left_scrim;
    left_scrim.IsHitTestVisible(false);
    left_scrim.Background(make_gradient(winrt::Windows::Foundation::Point{0.0f, 0.5f},
                                        winrt::Windows::Foundation::Point{0.82f, 0.5f},
                                        {{0.0, color(0x05070A, 0.76)}, {1.0, color(0x05070A, 0.0)}}));
    layers.Children().Append(left_scrim);

    Border bottom_scrim;
    bottom_scrim.IsHitTestVisible(false);
    bottom_scrim.Background(make_gradient(winrt::Windows::Foundation::Point{0.5f, 1.0f},
                                          winrt::Windows::Foundation::Point{0.5f, 0.0f},
                                          {{0.0, color(0x05070A, 0.72)},
                                           {0.55, color(0x05070A, 0.18)},
                                           {1.0, color(0x05070A, 0.0)}}));
    layers.Children().Append(bottom_scrim);

    StackPanel copy;
    copy.Orientation(Orientation::Vertical);
    copy.Spacing(10);
    copy.Padding(Thickness{32, 0, 32, 28});
    copy.VerticalAlignment(VerticalAlignment::Bottom);
    copy.HorizontalAlignment(HorizontalAlignment::Left);
    copy.MaxWidth(760);

    Border badge;
    badge.Background(brush(0x000000, 0.42));
    badge.BorderBrush(brush(0xFFFFFF, 0.22));
    badge.BorderThickness(Thickness{1, 1, 1, 1});
    badge.CornerRadius(CornerRadius{4, 4, 4, 4});
    badge.Padding(Thickness{10, 4, 10, 5});
    badge.HorizontalAlignment(HorizontalAlignment::Left);
    TextBlock badge_text;
    badge_text.Text(hs("今日推荐"));
    badge_text.FontSize(12);
    badge_text.FontWeight(winrt::Windows::UI::Text::FontWeights::SemiBold());
    badge_text.Foreground(brush(on_image));
    badge.Child(badge_text);
    copy.Children().Append(badge);

    TextBlock title;
    title.Text(hs(banner.title.empty() ? std::string("精选推荐") : banner.title));
    title.FontSize(28);
    title.FontWeight(winrt::Windows::UI::Text::FontWeights::SemiBold());
    title.Foreground(brush(on_image));
    title.TextWrapping(TextWrapping::Wrap);
    title.MaxLines(2);
    title.TextTrimming(TextTrimming::CharacterEllipsis);
    title.LineHeight(36);
    copy.Children().Append(title);

    if (banner.description && !banner.description->empty()) {
        TextBlock desc;
        desc.Text(hs(*banner.description));
        desc.FontSize(13.5);
        desc.Foreground(brush(0xFFFFFF, 0.86));
        desc.TextWrapping(TextWrapping::Wrap);
        desc.MaxLines(2);
        desc.TextTrimming(TextTrimming::CharacterEllipsis);
        copy.Children().Append(desc);
    }

    // A visual call-to-action inside the single hero hit target (the whole banner is clickable).
    Border cta;
    cta.Background(brush(palette().accent));
    cta.CornerRadius(CornerRadius{4, 4, 4, 4});
    cta.Padding(Thickness{14, 6, 16, 7});
    cta.HorizontalAlignment(HorizontalAlignment::Left);
    cta.Margin(Thickness{0, 4, 0, 0});
    StackPanel cta_row;
    cta_row.Orientation(Orientation::Horizontal);
    cta_row.Spacing(8);
    FontIcon play;
    play.Glyph(glyph(0xE768));
    play.FontSize(11);
    play.Foreground(brush(palette().on_accent));
    TextBlock cta_text;
    cta_text.Text(hs("立即观看"));
    cta_text.FontSize(13.5);
    cta_text.FontWeight(winrt::Windows::UI::Text::FontWeights::SemiBold());
    cta_text.Foreground(brush(palette().on_accent));
    cta_row.Children().Append(play);
    cta_row.Children().Append(cta_text);
    cta.Child(cta_row);
    copy.Children().Append(cta);

    layers.Children().Append(copy);

    Border frame;
    frame.Background(brush(palette().surface_alt));
    frame.BorderBrush(brush(palette().border));
    frame.BorderThickness(Thickness{1, 1, 1, 1});
    frame.CornerRadius(CornerRadius{8, 8, 8, 8});
    frame.Child(layers);
    frame.Height(hero_height);
    RectangleGeometry clip;
    clip.Rect(winrt::Windows::Foundation::Rect{0.0f, 0.0f, float(hero_width), float(hero_height)});
    frame.Clip(clip);
    frame.SizeChanged([clip](winrt::Windows::Foundation::IInspectable const& sender,
                             SizeChangedEventArgs const& args) {
        const double width = args.NewSize().Width;
        if (width < 10.0) return;
        const double height = hero_height_for(width);
        auto frame = sender.as<FrameworkElement>();
        if (std::abs(frame.Height() - height) > 0.5) frame.Height(height);
        clip.Rect(winrt::Windows::Foundation::Rect{0.0f, 0.0f, float(width), float(height)});
    });

    Button hit;
    hit.Content(frame);
    hit.Padding(Thickness{0, 0, 0, 0});
    hit.MinHeight(0);
    hit.MinWidth(0);
    hit.BorderThickness(Thickness{0, 0, 0, 0});
    hit.Background(brush(0x000000, 0.0));
    hit.HorizontalAlignment(HorizontalAlignment::Stretch);
    hit.HorizontalContentAlignment(HorizontalAlignment::Stretch);
    hit.VerticalContentAlignment(VerticalAlignment::Stretch);
    hit.CornerRadius(CornerRadius{8, 8, 8, 8});
    auto res = hit.Resources();
    res.Insert(box_value(L"ButtonBackgroundPointerOver"), brush(0x000000, 0.0));
    res.Insert(box_value(L"ButtonBackgroundPressed"), brush(0x000000, 0.0));
    res.Insert(box_value(L"ButtonBorderBrushPointerOver"), brush(0x000000, 0.0));
    res.Insert(box_value(L"ButtonBorderBrushPressed"), brush(0x000000, 0.0));

    const std::string code = banner.video_code ? *banner.video_code : std::string();
    const std::string search_title = banner.title;
    on_click(hit, [code, search_title]() {
        if (!code.empty()) host().open_video(code);
        else if (!search_title.empty()) host().open_search(search_title);
    });
    return hit;
}

int home_columns_for(double root_width) {
    const double content = page_content_width(root_width);
    const int cols =
        static_cast<int>(std::floor((content + kGridGap) / (kTargetCardWidth + kGridGap)));
    return std::max(1, std::min(8, cols));
}

double home_card_width_for(double content_width, int columns) {
    columns = std::max(1, columns);
    return std::max(160.0, std::floor((content_width - kGridGap * (columns - 1)) / columns));
}

struct HomePageMetrics {
    int slots = 1;
    int pages = 1;
};

HomePageMetrics home_page_metrics(const HomeSectionState& sec) {
    HomePageMetrics m;
    const int n = static_cast<int>(sec.items.size());
    if (n <= 0) return m;
    m.slots = std::min(std::max(1, sec.columns), n);
    m.pages = (n + m.slots - 1) / m.slots;
    return m;
}

// Left edge of the rail for a page. A page is one full viewport of cards; the last page is
// clamped to the end so it always stays full (overlapping the previous page a little, exactly
// like the desktop rail scrolled to its end) instead of stranding e.g. 2 leftover cards.
double home_page_rail_x(const HomeSectionState& sec, int page) {
    const int n = static_cast<int>(sec.items.size());
    if (n <= 0) return 0.0;
    const HomePageMetrics m = home_page_metrics(sec);
    const int p = std::clamp(page, 0, m.pages - 1);
    const int start = std::min(p * m.slots, std::max(0, n - m.slots));
    return -static_cast<double>(start) * (sec.card_width + kGridGap);
}

void sync_home_page_controls(HomeSectionState& sec) {
    const HomePageMetrics m = home_page_metrics(sec);
    if (sec.prev) {
        const bool enabled = sec.page > 0;
        sec.prev.IsEnabled(enabled);
        sec.prev.Opacity(enabled ? 1.0 : 0.35);
    }
    if (sec.next) {
        const bool enabled = sec.page + 1 < m.pages;
        sec.next.IsEnabled(enabled);
        sec.next.Opacity(enabled ? 1.0 : 0.35);
    }
}

// Puts the rail on the requested page immediately (no easing). Used by layout passes: when the
// window is resized / the navigation pane collapses, the strip should follow the new card width
// right away. Detaching the implicit animation around the jump keeps the resize crisp.
void position_home_rail(HomeSectionState& sec, int page) {
    if (!sec.rail) return;
    const HomePageMetrics m = home_page_metrics(sec);
    sec.page = std::clamp(page, 0, m.pages - 1);
    sync_home_page_controls(sec);
    const Visual visual = winrt::Microsoft::UI::Xaml::Hosting::ElementCompositionPreview::GetElementVisual(sec.rail);
    if (sec.implicit_animations) {
        visual.ImplicitAnimations(ImplicitAnimationCollection{nullptr});
    }
    visual.StopAnimation(L"Offset");
    visual.Offset(float3{static_cast<float>(home_page_rail_x(sec, sec.page)), 0.0f, 0.0f});
    if (sec.implicit_animations) visual.ImplicitAnimations(sec.implicit_animations);
}

// Flips a section by one page. The rail stays a plain horizontal StackPanel inside a clipped
// viewport: cards keep their place on the strip and only the Visual.Offset of the strip moves.
// An implicit composition animation makes every offset change ease on the GPU from wherever the
// strip currently is, so repeated clicks retarget smoothly mid-flight and wheel input stays with
// the outer vertical ScrollViewer (there is no nested ScrollViewer at all).
void flip_home_page(HomeSectionState& sec, int delta) {
    if (!sec.rail || sec.items.empty()) return;
    const HomePageMetrics m = home_page_metrics(sec);
    const int target = std::clamp(sec.page + delta, 0, m.pages - 1);
    if (target == sec.page) return;
    sec.page = target;
    sync_home_page_controls(sec);
    const Visual visual = winrt::Microsoft::UI::Xaml::Hosting::ElementCompositionPreview::GetElementVisual(sec.rail);
    if (!sec.implicit_animations) {
        const Compositor compositor = visual.Compositor();
        ImplicitAnimationCollection collection = compositor.CreateImplicitAnimationCollection();
        Vector3KeyFrameAnimation animation = compositor.CreateVector3KeyFrameAnimation();
        animation.Target(L"Offset");
        animation.Duration(winrt::Windows::Foundation::TimeSpan{3600000});  // 360 ms
        const CompositionEasingFunction easing = compositor.CreateCubicBezierEasingFunction(
            float2{0.22f, 1.0f}, float2{0.36f, 1.0f});  // fast start, soft landing
        animation.InsertExpressionKeyFrame(1.0f, L"this.FinalValue", easing);
        collection.Insert(L"Offset", animation);
        sec.implicit_animations = collection;
        visual.ImplicitAnimations(collection);
    }
    visual.Offset(float3{static_cast<float>(home_page_rail_x(sec, sec.page)), 0.0f, 0.0f});
}

std::shared_ptr<HomeSectionState> make_home_section(const std::string& title,
                                                    const std::vector<HanimeInfo>& items,
                                                    double card_width) {
    StackPanel section;
    section.Spacing(10);

    Grid header;
    header.ColumnDefinitions().Append(ColumnDefinition());
    header.ColumnDefinitions().GetAt(0).Width(star_length());
    header.ColumnDefinitions().Append(ColumnDefinition());
    header.ColumnDefinitions().GetAt(1).Width(auto_length());

    TextBlock title_text = text(title, 20, true, false);
    title_text.TextWrapping(TextWrapping::Wrap);
    title_text.VerticalAlignment(VerticalAlignment::Bottom);
    header.Children().Append(title_text);

    // Follow the desktop HomePage rail: one row per section, flipped by two arrow buttons
    // instead of a nested horizontal ScrollViewer (which would take the vertical mouse wheel
    // away from the page while the pointer is over the cards).
    StackPanel controls;
    controls.Orientation(Orientation::Horizontal);
    controls.Spacing(6);
    controls.VerticalAlignment(VerticalAlignment::Bottom);

    Button prev = icon_button(glyph(0xE76B), L"上一页");
    Button next = icon_button(glyph(0xE76C), L"下一页");
    controls.Children().Append(prev);
    controls.Children().Append(next);

    Grid::SetColumn(controls, 1);
    header.Children().Append(controls);
    section.Children().Append(header);

    // The rail: every card sits on one horizontal strip, clipped to the viewport. All cards
    // stay in the tree (never recreated), while the clipped strip slides by whole pages. The
    // wheel still belongs to the outer vertical ScrollViewer because nothing here scrolls.
    Grid viewport;
    viewport.HorizontalAlignment(HorizontalAlignment::Left);
    viewport.VerticalAlignment(VerticalAlignment::Top);
    RectangleGeometry clip;
    clip.Rect(winrt::Windows::Foundation::Rect{0.0f, 0.0f, 0.0f, 0.0f});
    viewport.Clip(clip);
    viewport.SizeChanged([clip](winrt::Windows::Foundation::IInspectable const&,
                                SizeChangedEventArgs const& args) {
        const double w = args.NewSize().Width;
        const double h = args.NewSize().Height;
        if (w > 0.0 && h > 0.0) {
            clip.Rect(winrt::Windows::Foundation::Rect{0.0f, 0.0f, static_cast<float>(w),
                                                       static_cast<float>(h)});
        }
    });

    StackPanel rail;
    rail.Orientation(Orientation::Horizontal);
    rail.Spacing(kGridGap);
    rail.HorizontalAlignment(HorizontalAlignment::Left);
    rail.VerticalAlignment(VerticalAlignment::Top);
    viewport.Children().Append(rail);
    section.Children().Append(viewport);

    auto state = std::make_shared<HomeSectionState>();
    state->items = items;
    state->root = section;
    state->viewport = viewport;
    state->rail = rail;
    state->prev = prev;
    state->next = next;
    state->card_width = card_width;

    state->cards.reserve(items.size());
    state->covers.reserve(items.size());
    for (size_t i = 0; i < items.size(); ++i) {
        VideoCardParts parts = build_video_card(items[i], true, card_width, true);
        state->cards.push_back(parts.card);
        state->covers.push_back(parts.cover);
        rail.Children().Append(parts.card);
    }

    std::weak_ptr<HomeSectionState> weak = state;
    on_click(prev, [weak]() {
        if (auto s = weak.lock()) flip_home_page(*s, -1);
    });
    on_click(next, [weak]() {
        if (auto s = weak.lock()) flip_home_page(*s, 1);
    });
    return state;
}

void layout_home_section(HomeSectionState& sec, double content_width, int columns) {
    if (!sec.viewport || !sec.rail) return;
    columns = std::max(1, columns);
    sec.columns = columns;
    sec.viewport.Width(content_width);
    // Cards, pictures and bitmaps stay alive: only their width and the cover height follow the
    // new column count, which keeps a nav-pane collapse / window resize cheap and flicker-free.
    const double card_width = home_card_width_for(content_width, columns);
    sec.card_width = card_width;
    const double inner_width = std::max(80.0, card_width - 18.0);
    const double cover_height = std::max(104.0, std::min(196.0, std::round(inner_width * 0.5625)));
    for (size_t i = 0; i < sec.cards.size(); ++i) {
        sec.cards[i].Width(card_width);
        sec.cards[i].HorizontalAlignment(HorizontalAlignment::Left);
        sec.covers[i].Height(cover_height);
    }
    position_home_rail(sec, sec.page);
}

void relayout_home_sections(HomeState& st, double root_width) {
    if (root_width < 80.0) return;
    const double content_width = page_content_width(root_width);
    const int columns = home_columns_for(root_width);
    if (columns == st.layout_columns &&
        std::abs(content_width - st.layout_content_width) < 0.5) {
        return;
    }
    st.layout_columns = columns;
    st.layout_content_width = content_width;
    for (auto& sec : st.sections) layout_home_section(*sec, content_width, columns);
}

void show_loading_placeholder(HomeState& st) {
    st.content.Children().Clear();
    st.sections.clear();
    st.layout_columns = 0;
    st.layout_content_width = -1.0;
    StackPanel holder;
    holder.HorizontalAlignment(HorizontalAlignment::Center);
    holder.VerticalAlignment(VerticalAlignment::Center);
    holder.Spacing(14);
    holder.Padding(Thickness{0, 76, 0, 76});
    ProgressRing ring = spinner(32);
    ring.HorizontalAlignment(HorizontalAlignment::Center);
    TextBlock t = text("正在加载首页内容…", 13.5, false, true);
    t.HorizontalAlignment(HorizontalAlignment::Center);
    holder.Children().Append(ring);
    holder.Children().Append(t);
    st.content.Children().Append(holder);
}

void render_home(HomeState& st, const HomePage& page) {
    st.content.Children().Clear();
    st.sections.clear();
    st.layout_columns = 0;
    st.layout_content_width = -1.0;
    const double root_width = st.root && st.root.ActualWidth() > 100.0 ? st.root.ActualWidth() : 1100.0;
    const double content_width = page_content_width(root_width);
    const double initial_card_width =
        home_card_width_for(content_width, home_columns_for(root_width));
    if (page.username && !page.username->empty()) {
        st.greeting.Text(hs("欢迎回来，" + *page.username + "。今天想看点什么？"));
    } else {
        st.greeting.Text(hs("发现最新、最热与精选作品"));
    }
    if (page.banner && !page.banner->pic_url.empty()) {
        st.content.Children().Append(make_home_hero(*page.banner, content_width));
    }
    struct Section {
        const char* title;
        const std::vector<HanimeInfo>* items;
    };
    const Section sections[] = {
        {"最新上市", &page.latest_hanime},
        {"最新发布", &page.latest_release},
        {"情色动画", &page.ecchi_anime},
        {"短篇动画", &page.short_episode_anime},
        {"2.5D 动画", &page.two_point_five_d_anime},
        {"3DCG", &page.three_dcg},
        {"动态动画", &page.motion_anime},
        {"2D 动画", &page.two_d_anime},
        {"AI 生成", &page.ai_generated},
        {"MMD", &page.mmd},
        {"Cosplay", &page.cosplay},
        {"正在观看", &page.watching_now},
        {"新番预告", &page.new_anime_trailer},
    };
    bool any = false;
    for (const auto& section : sections) {
        if (section.items->empty()) continue;
        any = true;
        auto sec = make_home_section(section.title, *section.items, initial_card_width);
        st.sections.push_back(sec);
        st.content.Children().Append(sec->root);
    }
    if (any) relayout_home_sections(st, root_width);
    if (!any) {
        StackPanel holder = empty_state(glyph(0xE7B3), "暂时没有内容",
                                        "稍后再来看看，或点击右上角「刷新」重新加载。", "");
        holder.Padding(Thickness{0, 64, 0, 64});
        st.content.Children().Append(holder);
    }
}

void start_home_load(std::weak_ptr<HomeState> weak) {
    auto st = weak.lock();
    if (!st) return;
    auto guard = st->guard;
    if (!guard->alive.load() || st->loading) return;
    const uint64_t gen = ++guard->gen;
    st->loading = true;
    st->refresh.IsEnabled(false);
    st->busy.IsActive(true);
    st->busy.Visibility(Visibility::Visible);
    if (!st->has_content) show_loading_placeholder(*st);

    AppServices* services = &host().services();
    std::thread([guard, weak, gen, services]() {
        bool ok = true;
        HomePage page;
        std::string error;
        try {
            page = services->get_home();
        } catch (const AppError& e) {
            ok = false;
            error = e.what();
        } catch (const std::exception& e) {
            ok = false;
            error = e.what();
        } catch (...) {
            ok = false;
            error = "加载首页时发生未知错误。";
        }
        if (!guard->alive.load() || guard->gen.load() != gen) return;
        ui_post([guard, weak, gen, ok, page, error]() mutable {
            if (!guard->alive.load() || guard->gen.load() != gen) return;
            auto st = weak.lock();
            if (!st) return;
            st->loading = false;
            st->refresh.IsEnabled(true);
            st->busy.IsActive(false);
            st->busy.Visibility(Visibility::Collapsed);
            if (ok) {
                st->has_content = true;
                render_home(*st, page);
            } else if (st->has_content) {
                host().show_toast(wstr("首页刷新失败：" +
                                       (error.empty() ? std::string("请稍后重试。") : error)));
            } else {
                // Build the error state and wire its retry button with a weak reference.
                st->content.Children().Clear();
                st->sections.clear();
                st->layout_columns = 0;
                st->layout_content_width = -1.0;
                StackPanel holder = empty_state(glyph(0xE783), "首页加载失败",
                                                error.empty() ? "请检查网络连接后重试。" : error, "");
                holder.Padding(Thickness{0, 64, 0, 64});
                Button retry = button("重试", true, 13.5);
                retry.HorizontalAlignment(HorizontalAlignment::Center);
                retry.MinWidth(96);
                std::weak_ptr<HomeState> weak2 = weak;
                on_click(retry, [weak2]() { start_home_load(weak2); });
                holder.Children().Append(retry);
                st->content.Children().Append(holder);
            }
        });
    }).detach();
}

class HomeView final : public View {
public:
    HomeView() { build(); }

    UIElement Root() override { return state_->root; }

    void OnNavigatedTo() override {
        auto st = state_;
        st->guard->alive.store(true);
        st->loading = false;
        start_home_load(st);
    }

    void OnNavigatedFrom() override {
        auto st = state_;
        st->guard->alive.store(false);
        st->guard->gen.fetch_add(1);
        st->loading = false;
    }

private:
    std::shared_ptr<HomeState> state_;

    void build() {
        auto st = std::make_shared<HomeState>();
        state_ = st;

        ScrollViewer root;
        root.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
        root.HorizontalScrollMode(ScrollMode::Disabled);
        root.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
        root.VerticalScrollMode(ScrollMode::Auto);

        StackPanel page;
        page.Padding(Thickness{kPagePadX, kPagePadTop, kPagePadX, kPagePadBottom});
        page.Spacing(22);

        Grid header;
        header.ColumnDefinitions().Append(ColumnDefinition());
        header.ColumnDefinitions().GetAt(0).Width(star_length());
        header.ColumnDefinitions().Append(ColumnDefinition());
        header.ColumnDefinitions().GetAt(1).Width(auto_length());

        StackPanel titles;
        titles.Spacing(2);

        TextBlock eyebrow = text("首页", 12.5, true, false);
        eyebrow.Foreground(brush(palette().accent));
        titles.Children().Append(eyebrow);

        TextBlock heading_text = text("发现作品", 28, true, false);
        heading_text.FontWeight(winrt::Windows::UI::Text::FontWeights::SemiBold());
        heading_text.TextWrapping(TextWrapping::Wrap);
        titles.Children().Append(heading_text);

        TextBlock greeting = text("发现最新、最热与精选作品", 13.5, false, true);
        greeting.TextWrapping(TextWrapping::Wrap);
        titles.Children().Append(greeting);
        header.Children().Append(titles);

        StackPanel actions;
        actions.Orientation(Orientation::Horizontal);
        actions.Spacing(10);
        actions.VerticalAlignment(VerticalAlignment::Center);

        ProgressRing busy = spinner(20);
        busy.IsActive(false);
        busy.Visibility(Visibility::Collapsed);
        actions.Children().Append(busy);

        Button refresh = icon_label_button(glyph(0xE72C), "刷新", 13.5);
        refresh.MinWidth(0);
        actions.Children().Append(refresh);

        Grid::SetColumn(actions, 1);
        header.Children().Append(actions);

        page.Children().Append(header);

        StackPanel content;
        content.Spacing(26);
        page.Children().Append(content);

        root.Content(page);

        st->root = root;
        st->greeting = greeting;
        st->refresh = refresh;
        st->busy = busy;
        st->content = content;

        std::weak_ptr<HomeState> weak = st;
        on_click(refresh, [weak]() { start_home_load(weak); });

        // Re-flow the rails in the same turn as the size change, the way Bili.Copilot's
        // ItemsRepeater/UniformGridLayout reacts to a new available width. Waiting for a
        // debounce timer left the old card widths on screen during the whole drag and only
        // snapped to the new layout after the window stopped moving.
        root.SizeChanged([weak](winrt::Windows::Foundation::IInspectable const&,
                                SizeChangedEventArgs const& args) {
            auto s = weak.lock();
            if (!s) return;
            relayout_home_sections(*s, args.NewSize().Width);
        });

        show_loading_placeholder(*st);
    }
};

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
    Button search_button{nullptr};
    Button filter_toggle{nullptr};
    TextBlock filter_toggle_label{nullptr};
    FontIcon filter_toggle_chevron{nullptr};
    Border filters_card{nullptr};
    StackPanel filters_body{nullptr};
    FrameworkElement toolbar{nullptr};
    Grid quick_grid{nullptr};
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
    ComboBox genre_box{nullptr};
    ComboBox sort_box{nullptr};
    ComboBox date_box{nullptr};
    ComboBox duration_box{nullptr};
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
    Button clear_chips_button{nullptr};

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
    if (st.quick_grid) {
        try {
            st.quick_grid.Width(std::min(920.0, filter_width));
        } catch (...) {
        }
    }
    if (st.toolbar) {
        try {
            st.toolbar.Width(std::min(1040.0, content));
        } catch (...) {
        }
    }
}

bool option_selected(const std::vector<OptionItem>& choices, int index) {
    return index >= 0 && index < static_cast<int>(choices.size());
}

const OptionItem* selected_option(const ComboBox& box, const std::vector<OptionItem>& choices) {
    if (!box) return nullptr;
    const int index = box.SelectedIndex();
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
            if (st->genre_box.SelectedIndex() > 0) ++count;
            if (st->sort_box.SelectedIndex() > 0) ++count;
            if (st->date_box.SelectedIndex() > 0) ++count;
            if (st->duration_box.SelectedIndex() > 0) ++count;
            if (st->broad) ++count;
        }
        count += static_cast<int>(st->selected_tags.size());
        count += static_cast<int>(st->selected_brands.size());
        return count;
    }

    void update_filter_toggle() {
        auto st = state_;
        if (!st->filter_toggle_label) return;
        const int count = active_filter_count();
        st->filter_toggle_label.Text(hs(count > 0 ? ("高级筛选 · " + std::to_string(count)) : "高级筛选"));
        if (!st->filter_toggle_chevron) return;
        st->filter_toggle_chevron.Glyph(glyph(st->filters_open ? 0xE70E : 0xE70D));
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
        if (st->filters_built) {
            st->genre_box.SelectedIndex(st->genre_choices.empty() ? -1 : 0);
            st->sort_box.SelectedIndex(st->sort_choices.empty() ? -1 : 0);
            st->date_box.SelectedIndex(st->date_choices.empty() ? -1 : 0);
            st->duration_box.SelectedIndex(st->duration_choices.empty() ? -1 : 0);
            st->broad = false;
            if (st->broad_switch) st->broad_switch.IsOn(false);
            for (auto& spec : st->tag_specs) spec.button.IsChecked(false);
            for (auto& spec : st->brand_specs) spec.button.IsChecked(false);
        }
        st->selected_tags.clear();
        st->selected_brands.clear();
        st->rebuilding = false;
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
            if (st->genre_box.SelectedIndex() > 0) {
                const OptionItem* opt = selected_option(st->genre_box, st->genre_choices);
                if (opt) {
                    add_chip("类型：" + opt->label, [st]() {
                        st->rebuilding = true;
                        st->genre_box.SelectedIndex(0);
                        st->rebuilding = false;
                    });
                }
            }
            if (st->sort_box.SelectedIndex() > 0) {
                const OptionItem* opt = selected_option(st->sort_box, st->sort_choices);
                if (opt) {
                    add_chip("排序：" + opt->label, [st]() {
                        st->rebuilding = true;
                        st->sort_box.SelectedIndex(0);
                        st->rebuilding = false;
                    });
                }
            }
            if (st->date_box.SelectedIndex() > 0) {
                const OptionItem* opt = selected_option(st->date_box, st->date_choices);
                if (opt) {
                    add_chip("上映日期：" + opt->label, [st]() {
                        st->rebuilding = true;
                        st->date_box.SelectedIndex(0);
                        st->rebuilding = false;
                    });
                }
            }
            if (st->duration_box.SelectedIndex() > 0) {
                const OptionItem* opt = selected_option(st->duration_box, st->duration_choices);
                if (opt) {
                    add_chip("时长：" + opt->label, [st]() {
                        st->rebuilding = true;
                        st->duration_box.SelectedIndex(0);
                        st->rebuilding = false;
                    });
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

    ComboBox make_combo(std::vector<OptionItem>& choices) {
        ComboBox box;
        box.FontSize(13.5);
        box.MinWidth(0);
        box.HorizontalAlignment(HorizontalAlignment::Stretch);
        for (const auto& c : choices) {
            box.Items().Append(box_value(hs(c.label)));
        }
        box.SelectedIndex(choices.empty() ? -1 : 0);
        box.SelectionChanged([this](winrt::Windows::Foundation::IInspectable const&,
                                    SelectionChangedEventArgs const&) {
            auto st = state_;
            if (st->rebuilding) return;
            on_filter_changed();
        });
        return box;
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

        st->genre_box = make_combo(st->genre_choices);
        st->sort_box = make_combo(st->sort_choices);
        st->date_box = make_combo(st->date_choices);
        st->duration_box = make_combo(st->duration_choices);
        // A structured link carries display text (a genre label or tag name), while the search
        // request needs the site's canonical keys. Resolve both from the loaded option lists.
        bool seed_changed = false;
        if (!st->seed_genre_applied && !st->seed_genre.empty()) {
            st->seed_genre_applied = true;
            for (size_t i = 0; i < st->genre_choices.size(); ++i) {
                if (st->genre_choices[i].value == st->seed_genre ||
                    st->genre_choices[i].label == st->seed_genre) {
                    st->genre_box.SelectedIndex(static_cast<int32_t>(i));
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

        Grid quick;
        quick.ColumnDefinitions().Append(ColumnDefinition());
        quick.ColumnDefinitions().GetAt(0).Width(star_length());
        quick.ColumnDefinitions().Append(ColumnDefinition());
        quick.ColumnDefinitions().GetAt(1).Width(star_length());
        RowDefinition r0;
        r0.Height(auto_length());
        quick.RowDefinitions().Append(r0);
        RowDefinition r1;
        r1.Height(auto_length());
        quick.RowDefinitions().Append(r1);
        quick.ColumnSpacing(24);
        quick.RowSpacing(12);
        quick.MaxWidth(920);
        quick.HorizontalAlignment(HorizontalAlignment::Left);
        auto put = [&quick](int row, int col, const std::string& label, const UIElement& control) {
            StackPanel field = labeled_field(label, control);
            Grid::SetRow(field, row);
            Grid::SetColumn(field, col);
            quick.Children().Append(field);
        };
        put(0, 0, "类型", st->genre_box);
        put(0, 1, "排序", st->sort_box);
        put(1, 0, "上映日期", st->date_box);
        put(1, 1, "时长", st->duration_box);
        body.Children().Append(quick);
        st->quick_grid = quick;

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
            TextBlock brand_hint = text("可同时选择多个品牌。", 12, false, true);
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
        reflow_all(*st, current_root_width(*st));
        update_filter_toggle();
        if (seed_changed) on_filter_changed();
    }

    Grid build_results_grid(SearchState& st, double root_width) {
        const double content = page_content_width(root_width);
        const int columns = results_columns_for(root_width);
        const double column_width = (content - kGridGap * (columns - 1)) / columns;
        const double card_width = std::max(200.0, std::min(360.0, column_width));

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
            Button card = make_video_card(st.items[i], true, card_width);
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
            if (const OptionItem* o = selected_option(st->genre_box, st->genre_choices);
                o && !o->value.empty()) {
                params.genre = o->value;
            }
            if (const OptionItem* o = selected_option(st->sort_box, st->sort_choices);
                o && !o->value.empty()) {
                params.sort = o->value;
            }
            if (const OptionItem* o = selected_option(st->date_box, st->date_choices);
                o && !o->value.empty()) {
                params.date = o->value;
            }
            if (const OptionItem* o = selected_option(st->duration_box, st->duration_choices);
                o && !o->value.empty()) {
                params.duration = o->value;
            }
            params.broad = st->broad;
        }
        params.tags = st->selected_tags;
        params.brands = st->selected_brands;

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

        StackPanel titles;
        titles.Spacing(2);
        TextBlock eyebrow = text("搜索", 12.5, true, false);
        eyebrow.Foreground(brush(palette().accent));
        titles.Children().Append(eyebrow);
        TextBlock heading_text = text("搜索作品", 28, true, false);
        heading_text.FontWeight(winrt::Windows::UI::Text::FontWeights::SemiBold());
        heading_text.TextWrapping(TextWrapping::Wrap);
        titles.Children().Append(heading_text);
        TextBlock subtitle = text("按关键词、类型、标签与品牌筛选作品", 13.5, false, true);
        subtitle.TextWrapping(TextWrapping::Wrap);
        titles.Children().Append(subtitle);
        page.Children().Append(titles);

        // Search toolbar.
        Grid bar;
        bar.HorizontalAlignment(HorizontalAlignment::Left);
        bar.Width(1040.0);
        bar.ColumnSpacing(10);
        for (int i = 0; i < 3; ++i) bar.ColumnDefinitions().Append(ColumnDefinition());
        bar.ColumnDefinitions().GetAt(0).Width(star_length());
        bar.ColumnDefinitions().GetAt(1).Width(auto_length());
        bar.ColumnDefinitions().GetAt(2).Width(auto_length());

        TextBox keyword;
        keyword.PlaceholderText(hs("搜索作品、演员或关键词…"));
        keyword.FontSize(14.5);
        keyword.Height(40);
        keyword.Padding(Thickness{12, 8, 12, 8});
        keyword.CornerRadius(CornerRadius{6, 6, 6, 6});
        keyword.VerticalAlignment(VerticalAlignment::Center);
        keyword.Text(hs(initial_query_));
        auto submit_search = [this]() {
            rebuild_active_chips();
            update_filter_toggle();
            start_search(1, true);
        };
        keyword.KeyDown([this](winrt::Windows::Foundation::IInspectable const&,
                               KeyRoutedEventArgs const& args) {
            if (args.Key() == winrt::Windows::System::VirtualKey::Enter) {
                args.Handled(true);
                rebuild_active_chips();
                update_filter_toggle();
                start_search(1, true);
            }
        });
        bar.Children().Append(keyword);

        Button search = button("搜索", true, 14);
        search.Height(40);
        search.MinWidth(84);
        search.Padding(Thickness{22, 8, 22, 8});
        search.VerticalAlignment(VerticalAlignment::Center);
        on_click(search, submit_search);
        Grid::SetColumn(search, 1);
        bar.Children().Append(search);

        Button filter_toggle;
        filter_toggle.Height(40);
        filter_toggle.MinWidth(0);
        filter_toggle.Padding(Thickness{14, 8, 12, 8});
        filter_toggle.VerticalAlignment(VerticalAlignment::Center);
        StackPanel filter_content;
        filter_content.Orientation(Orientation::Horizontal);
        filter_content.Spacing(8);
        FontIcon filter_icon;
        filter_icon.Glyph(glyph(0xE71C));
        filter_icon.FontSize(14);
        filter_icon.Foreground(brush(palette().text));
        filter_content.Children().Append(filter_icon);
        TextBlock filter_label = text("高级筛选", 13.5, false, false);
        filter_content.Children().Append(filter_label);
        FontIcon filter_chevron;
        filter_chevron.Glyph(glyph(0xE70D));
        filter_chevron.FontSize(10);
        filter_chevron.Foreground(brush(palette().text_muted));
        filter_content.Children().Append(filter_chevron);
        filter_toggle.Content(filter_content);
        filter_toggle.FontSize(13.5);
        on_click(filter_toggle, [this]() {
            auto st = state_;
            st->filters_open = !st->filters_open;
            st->filters_card.Visibility(st->filters_open ? Visibility::Visible
                                                          : Visibility::Collapsed);
            update_filter_toggle();
            if (st->filters_open && !st->options_loaded && !st->options_loading) load_options();
        });
        Grid::SetColumn(filter_toggle, 2);
        bar.Children().Append(filter_toggle);
        page.Children().Append(bar);
        st->toolbar = bar;

        // Active filter chips.
        Grid active;
        active.ColumnSpacing(12);
        active.ColumnDefinitions().Append(ColumnDefinition());
        active.ColumnDefinitions().GetAt(0).Width(star_length());
        active.ColumnDefinitions().Append(ColumnDefinition());
        active.ColumnDefinitions().GetAt(1).Width(auto_length());
        active.Visibility(Visibility::Collapsed);

        FlowHost active_flow;
        active_flow.host = StackPanel();
        active_flow.host.Spacing(8);
        active_flow.host.VerticalAlignment(VerticalAlignment::Center);
        active.Children().Append(active_flow.host);

        Button clear_chips = ghost_button("清除全部", 12.5);
        clear_chips.Padding(Thickness{12, 5, 12, 6});
        clear_chips.Foreground(brush(palette().accent));
        clear_chips.VerticalAlignment(VerticalAlignment::Top);
        on_click(clear_chips, [this]() { reset_all_filters(true); });
        Grid::SetColumn(clear_chips, 1);
        active.Children().Append(clear_chips);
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
        st->search_button = search;
        st->filter_toggle = filter_toggle;
        st->filter_toggle_label = filter_label;
        st->filter_toggle_chevron = filter_chevron;
        st->filters_card = filters_card;
        st->filters_body = filters_body;
        st->active_container = active;
        st->active_flow = active_flow;
        st->clear_chips_button = clear_chips;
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
                if (results_columns_for(width) != st->grid_columns) rebuild_results_grid(*st);
            }
        });

        update_filter_toggle();
    }
};

}  // namespace

std::shared_ptr<View> make_home_view() { return std::make_shared<HomeView>(); }

std::shared_ptr<View> make_search_view(const std::string& initial_query) {
    return std::make_shared<SearchView>(initial_query);
}

}  // namespace hanime::ui
