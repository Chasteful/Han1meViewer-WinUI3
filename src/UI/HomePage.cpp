// HomePage.cpp — WinUI 3 implementation of the Home ("首页") page.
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
#include <future>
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
        static_cast<int>(std::floor((content + kGridGap) / (kVideoCardTargetWidth + kGridGap)));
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

    const double cover_height = std::max(104.0, std::min(196.0, std::round(std::max(80.0, card_width - 18.0) * 0.5625)));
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

void start_home_load(std::weak_ptr<HomeState> weak, std::shared_future<HomePage> prefetched = {}) {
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
    std::thread([guard, weak, gen, services, prefetched = std::move(prefetched)]() {
        bool ok = true;
        HomePage page;
        std::string error;
        try {
            // The very first load reuses the request that was already started at startup; all
            // later refreshes and navigations fetch fresh data.
            page = prefetched.valid() ? prefetched.get() : services->get_home();
        } catch (const AppError& e) {
            ok = false;
            error = e.what();
        } catch (const std::future_error&) {
            ok = false;
            error = "加载首页时发生未知错误。";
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
        std::shared_future<HomePage> prefetched;
        if (!prefetch_consumed_) {
            prefetch_consumed_ = true;
            prefetched = host().take_home_prefetch();
        }
        start_home_load(st, std::move(prefetched));
    }

    void OnNavigatedFrom() override {
        auto st = state_;
        st->guard->alive.store(false);
        st->guard->gen.fetch_add(1);
        st->loading = false;
    }

private:
    std::shared_ptr<HomeState> state_;
    bool prefetch_consumed_ = false;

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

}  // namespace

std::shared_ptr<View> make_home_view() { return std::make_shared<HomeView>(); }

}  // namespace hanime::ui
