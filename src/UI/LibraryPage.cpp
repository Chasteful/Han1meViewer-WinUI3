// Library page (downloads / watch later / favorites / playlists / online history / local history).
// Built programmatically with C++/WinRT; every blocking service call runs on a detached worker
// thread and its result is delivered back through ui_post + a weak_ptr guard.
#include "pch.h"
#include "Views.h"
#include "AppContext.h"
#include "Ui.h"
#include "hanime/Error.h"
#include "hanime/Service.h"

#include <shellapi.h>

#include <algorithm>
#include <cmath>
#include <ctime>
#include <initializer_list>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using winrt::Windows::Foundation::IInspectable;

namespace hanime::ui {
namespace {
// ---------------------------------------------------------------------------------------------
// Small formatting / widget helpers used by the Library page.
// ---------------------------------------------------------------------------------------------

std::string join_meta(std::initializer_list<std::string> parts) {
    std::string out;
    for (const auto& part : parts) {
        if (part.empty()) continue;
        if (!out.empty()) out += "  ·  ";
        out += part;
    }
    return out;
}

TextBlock paragraph(std::string value, double size = 13.0, bool muted = true, bool bold = false) {
    TextBlock block = text(std::move(value), size, bold, muted);
    block.TextWrapping(TextWrapping::Wrap);
    block.VerticalAlignment(VerticalAlignment::Center);
    return block;
}
// Transparent, borderless button that fills its cell; used to make a card's cover + text
// clickable without nesting buttons inside buttons.
Button flat_button(UIElement content) {
    Button b;
    b.Content(content);
    b.Background(brush(0x000000, 0.0));
    b.Foreground(brush(palette().text));
    b.BorderThickness(Thickness{0, 0, 0, 0});
    b.Padding(Thickness{0, 0, 0, 0});
    b.MinHeight(0);
    b.HorizontalAlignment(HorizontalAlignment::Stretch);
    b.VerticalAlignment(VerticalAlignment::Center);
    b.HorizontalContentAlignment(HorizontalAlignment::Stretch);
    b.VerticalContentAlignment(VerticalAlignment::Center);
    b.CornerRadius(CornerRadius{8, 8, 8, 8});
    return b;
}

ScrollViewer scroll_for(FrameworkElement content) {
    ScrollViewer sv;
    sv.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
    sv.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
    sv.HorizontalScrollMode(ScrollMode::Disabled);
    sv.VerticalScrollMode(ScrollMode::Enabled);

    // A capped-width page body (MaxWidth 1040) is laid out by the ScrollContentPresenter at
    // its desired width and, when narrower than the viewport, ends up against the right edge.
    // The header above the ScrollViewer is not affected, so at maximized widths the body
    // appeared shifted right and its trailing buttons were clipped. Give the presenter a
    // canvas that is explicitly as wide as the viewport; inside that canvas the body can be
    // stretched and capped/centered exactly like the header frame.
    Grid canvas;
    canvas.HorizontalAlignment(HorizontalAlignment::Stretch);
    canvas.VerticalAlignment(VerticalAlignment::Stretch);
    canvas.Children().Append(content);
    content.HorizontalAlignment(HorizontalAlignment::Stretch);
    sv.Content(canvas);
    sv.SizeChanged([canvas](winrt::Windows::Foundation::IInspectable const&,
                            SizeChangedEventArgs const& args) {
        if (args.NewSize().Width > 0) canvas.Width(args.NewSize().Width);
    });
    return sv;
}
StackPanel buttons_row(std::vector<Button> buttons) {
    StackPanel row;
    row.Orientation(Orientation::Horizontal);
    row.Spacing(10);
    row.HorizontalAlignment(HorizontalAlignment::Center);
    row.VerticalAlignment(VerticalAlignment::Center);
    for (const auto& b : buttons) row.Children().Append(b);
    return row;
}
// Shared Fluent-ish metrics for the Library page.
constexpr double kContentMaxWidth = 1040.0;
constexpr double kPageSideMargin = 32.0;
// Section heading for content groups: 18 SemiBold title plus an optional quiet count chip.
StackPanel section_heading(const std::string& title, const std::string& badge = {}) {
    StackPanel row;
    row.Orientation(Orientation::Horizontal);
    row.Spacing(10);
    row.VerticalAlignment(VerticalAlignment::Center);
    TextBlock label = text(title, 18.0, true, false);
    label.VerticalAlignment(VerticalAlignment::Center);
    row.Children().Append(label);
    if (!badge.empty()) {
        Border pill = chip(badge, false);
        pill.VerticalAlignment(VerticalAlignment::Center);
        row.Children().Append(pill);
    }
    return row;
}
std::string format_timestamp(int64_t millis) {
    if (millis <= 0) return {};
    const std::time_t seconds = static_cast<std::time_t>(millis / 1000);
    std::tm local{};
    if (localtime_s(&local, &seconds) != 0) return {};
    char buffer[48] = {};
    if (std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M", &local) == 0) return {};
    return std::string(buffer);
}

double history_percent(const HistoryEntry& entry) {
    if (entry.duration_secs <= 0.0) return 0.0;
    return std::clamp(entry.position_secs / entry.duration_secs * 100.0, 0.0, 100.0);
}

std::string history_progress_text(const HistoryEntry& entry) {
    const double position = entry.position_secs > 0.0 ? entry.position_secs : 0.0;
    const std::string watched =
        format_duration(static_cast<int64_t>(std::llround(position)));
    if (entry.duration_secs > 0.0) {
        const std::string total =
            format_duration(static_cast<int64_t>(std::llround(entry.duration_secs)));
        return "已观看 " + watched + " / " + total + "  ·  " +
               std::to_string(static_cast<int>(history_percent(entry) + 0.5)) + "%";
    }
    return "已观看 " + watched;
}
struct DownloadRowUi {
    std::string id;
    TextBlock status{nullptr};
    ProgressBar bar{nullptr};
};

std::string download_percent_text(const DownloadRecord& record) {
    if (record.total_bytes <= 0) return {};
    const double ratio = std::clamp(
        static_cast<double>(record.downloaded_bytes) / static_cast<double>(record.total_bytes),
        0.0, 1.0);
    return "  (" + std::to_string(static_cast<int>(ratio * 100.0 + 0.5)) + "%)";
}

std::string download_status_text(const DownloadRecord& record) {
    switch (record.state) {
        case DownloadState::Queued:
            return "排队中，等待开始…";
        case DownloadState::Downloading:
            if (record.total_bytes > 0) {
                return "下载中  " + format_size(record.downloaded_bytes) + " / " +
                       format_size(record.total_bytes) + download_percent_text(record);
            }
            return "下载中  " + format_size(record.downloaded_bytes);
        case DownloadState::Paused:
            if (record.downloaded_bytes > 0) {
                std::string text = "已暂停  ·  已下载 " + format_size(record.downloaded_bytes);
                if (record.total_bytes > 0) text += " / " + format_size(record.total_bytes);
                return text;
            }
            return "已暂停";
        case DownloadState::Completed:
            return "已完成  ·  " + format_size(record.downloaded_bytes);
        case DownloadState::Failed:
            return "下载失败：" +
                   (record.error.empty() ? std::string("请稍后重试。") : record.error);
    }
    return {};
}

bool download_lists_differ(const std::vector<DownloadRecord>& a,
                           const std::vector<DownloadRecord>& b) {
    if (a.size() != b.size()) return true;
    for (size_t i = 0; i < a.size(); ++i) {
        const DownloadRecord& x = a[i];
        const DownloadRecord& y = b[i];
        if (x.id != y.id || x.state != y.state || x.error != y.error || x.title != y.title ||
            x.quality != y.quality || x.version_title != y.version_title || x.url != y.url ||
            x.video_code != y.video_code || x.cover_url != y.cover_url) {
            return true;
        }
    }
    return false;
}

bool open_local_file(const std::string& path) {
    if (path.empty()) return false;
    const std::wstring wide = wstr(path);
    const HINSTANCE result = ShellExecuteW(nullptr, L"open", wide.c_str(), nullptr, nullptr,
                                           SW_SHOWNORMAL);
    return reinterpret_cast<INT_PTR>(result) > 32;
}
// ---------------------------------------------------------------------------------------------
// Library view
// ---------------------------------------------------------------------------------------------

enum class LibraryTab { Download, WatchLater, Favorites, Playlists, Online, LocalHistory };
enum class LoadPhase { Loading, Error, AuthRequired, Ready };

std::string route_query_value(const std::string& param, const std::string& wanted) {
    const size_t question = param.find('?');
    if (question == std::string::npos) return {};
    size_t start = question + 1;
    while (start <= param.size()) {
        size_t end = param.find('&', start);
        if (end == std::string::npos) end = param.size();
        const std::string pair = param.substr(start, end - start);
        const size_t eq = pair.find('=');
        const std::string key = pair.substr(0, eq);
        if (key == wanted) {
            const std::string raw = eq == std::string::npos ? std::string() : pair.substr(eq + 1);
            auto hex = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            std::string out;
            out.reserve(raw.size());
            for (size_t i = 0; i < raw.size(); ++i) {
                if (raw[i] == '%' && i + 2 < raw.size()) {
                    const int hi = hex(raw[i + 1]);
                    const int lo = hex(raw[i + 2]);
                    if (hi >= 0 && lo >= 0) {
                        out.push_back(static_cast<char>((hi << 4) | lo));
                        i += 2;
                        continue;
                    }
                }
                out.push_back(raw[i] == '+' ? ' ' : raw[i]);
            }
            return out;
        }
        if (end == param.size()) break;
        start = end + 1;
    }
    return {};
}

LibraryTab library_tab_from_param(const std::string& param) {
    if (param == "downloads" || param == "download") return LibraryTab::Download;
    if (param == "favorites") return LibraryTab::Favorites;
    if (param == "playlists" || param.rfind("playlists?", 0) == 0) return LibraryTab::Playlists;
    if (param == "online") return LibraryTab::Online;
    if (param == "history" || param == "local_history") return LibraryTab::LocalHistory;
    return LibraryTab::WatchLater;
}

const char* library_tab_param(LibraryTab tab) {
    switch (tab) {
        case LibraryTab::Download: return "downloads";
        case LibraryTab::WatchLater: return "watch_later";
        case LibraryTab::Favorites: return "favorites";
        case LibraryTab::Playlists: return "playlists";
        case LibraryTab::Online: return "online";
        case LibraryTab::LocalHistory: return "history";
    }
    return "watch_later";
}

const char* library_tab_label(LibraryTab tab) {
    switch (tab) {
        case LibraryTab::Download: return "下载";
        case LibraryTab::WatchLater: return "稍后观看";
        case LibraryTab::Favorites: return "我的收藏";
        case LibraryTab::Playlists: return "播放列表";
        case LibraryTab::Online: return "在线观看记录";
        case LibraryTab::LocalHistory: return "本地观看记录";
    }
    return "稍后观看";
}

const char* library_tab_title(LibraryTab tab) {
    switch (tab) {
        case LibraryTab::Download: return "下载";
        case LibraryTab::WatchLater: return "稍后观看";
        case LibraryTab::Favorites: return "我的收藏";
        case LibraryTab::Playlists: return "播放列表";
        case LibraryTab::Online: return "在线观看记录";
        case LibraryTab::LocalHistory: return "本地观看记录";
    }
    return "稍后观看";
}

const char* library_tab_subtitle(LibraryTab tab) {
    switch (tab) {
        case LibraryTab::Download: return "保存在本机的离线影片；下载、暂停与进度都会自动记住。";
        case LibraryTab::WatchLater: return "保存在账号「稍后观看」列表中的影片。";
        case LibraryTab::Favorites: return "你收藏的影片会显示在这里。";
        case LibraryTab::Playlists: return "你创建的播放列表，点击列表可查看其中的影片。";
        case LibraryTab::Online: return "站点记录的观看历史，可按最新、最热或最早排序，并删除单条记录。";
        case LibraryTab::LocalHistory: return "保存在本机的观看记录与播放进度；继续播放会从上次的位置开始。";
    }
    return {};
}

std::wstring library_tab_glyph(LibraryTab tab) {
    switch (tab) {
        case LibraryTab::Download: return L"\uE896";        // Download
        case LibraryTab::WatchLater: return L"\uE823";      // Recent (clock)
        case LibraryTab::Favorites: return L"\uE734";           // FavoritesStar
        case LibraryTab::Playlists: return L"\uE8FD";       // List
        case LibraryTab::Online: return L"\uE774";          // Globe
        case LibraryTab::LocalHistory: return L"\uE81C";    // History
    }
    return L"\uE823";
}

class LibraryPage final : public View, public std::enable_shared_from_this<LibraryPage> {
public:
    explicit LibraryPage(const std::string& tab);
    UIElement Root() override { return root_; }
    void OnNavigatedTo() override;
    void OnNavigatedFrom() override;

private:
    void build_header_();
    void load_();
    void render_();

    UIElement loading_panel_() const;
    UIElement error_panel_();
    UIElement auth_panel_();
    Border empty_panel_(std::wstring glyph, std::string title, std::string subtitle,
                        std::vector<Button> actions);
    void add_pagination_(StackPanel& content, int page, uint32_t max_page, bool detail);

    void render_video_list_();
    void render_online_();
    void render_playlists_();
    void render_playlist_detail_();
    void render_history_();
    void render_downloads_();
    void sync_downloads_();
    void poll_downloads_();
    void ensure_downloads_timer_();
    void update_download_row_(const DownloadRecord& record);
    UIElement download_card_(const DownloadRecord& record);

    UIElement video_card_(const HanimeInfo& item, bool removable);
    UIElement playlist_card_(const PlaylistSummary& summary);
    UIElement history_card_(const HistoryEntry& entry);

    void open_playlist_(const PlaylistSummary& summary);
    void go_back_to_playlists_();
    void delete_online_(const std::string& video_code);
    void delete_history_(const std::string& video_code);
    void clear_local_history_();
    void on_mutation_error_(const std::string& code, const std::string& message);
    void toast_(const std::string& message);
    AppServices& services_() { return host().services(); }

    LibraryTab tab_ = LibraryTab::WatchLater;
    LoadPhase phase_ = LoadPhase::Loading;
    bool header_built_ = false;
    bool detail_open_ = false;
    bool clear_armed_ = false;
    bool mutating_ = false;

    int page_ = 1;
    uint32_t max_page_ = 0;
    int sort_index_ = 0;  // 0 = latest, 1 = popular, 2 = oldest

    MyListResult list_;
    std::string csrf_;

    PlaylistsResult playlists_;
    std::string detail_code_;
    std::string detail_title_;
    int detail_page_ = 1;
    uint32_t detail_max_page_ = 0;
    MyListResult detail_;

    std::vector<HistoryEntry> history_;
    std::vector<DownloadRecord> downloads_;
    std::vector<DownloadRowUi> download_rows_;
    winrt::Microsoft::UI::Xaml::DispatcherTimer downloads_timer_{nullptr};
    std::string pending_delete_id_;

    std::string error_code_;
    std::string error_message_;

    uint64_t request_id_ = 0;
    std::atomic<bool> alive_{true};

    Grid root_{nullptr};
    Grid header_host_{nullptr};
    Grid content_host_{nullptr};
};

LibraryPage::LibraryPage(const std::string& tab) : tab_(library_tab_from_param(tab)) {
    if (tab.rfind("playlists?", 0) == 0) {
        const std::string list_code = route_query_value(tab, "list");
        if (!list_code.empty()) {
            detail_open_ = true;
            detail_code_ = list_code;
            detail_title_ = route_query_value(tab, "title");
        }
    }
    // The root stays transparent so the window's Mica backdrop shows through, matching the
    // Home and Search pages; only the cards and controls paint their own surfaces.
    root_ = Grid{};
    RowDefinition header_row;
    header_row.Height(GridLength{0, GridUnitType::Auto});
    RowDefinition body_row;
    body_row.Height(GridLength{1, GridUnitType::Star});
    root_.RowDefinitions().Append(header_row);
    root_.RowDefinitions().Append(body_row);

    header_host_ = Grid{};
    header_host_.HorizontalAlignment(HorizontalAlignment::Stretch);
    root_.Children().Append(header_host_);

    content_host_ = Grid{};
    content_host_.HorizontalAlignment(HorizontalAlignment::Stretch);
    content_host_.VerticalAlignment(VerticalAlignment::Stretch);
    Grid::SetRow(content_host_, 1);
    root_.Children().Append(content_host_);
}

void LibraryPage::OnNavigatedTo() {
    alive_.store(true);
    if (!header_built_) {
        build_header_();
        header_built_ = true;
    }
    if (tab_ == LibraryTab::Download) {
        ensure_downloads_timer_();
        if (downloads_timer_) downloads_timer_.Start();
    }
    load_();
}

void LibraryPage::OnNavigatedFrom() {
    alive_.store(false);
    ++request_id_;
    if (downloads_timer_) downloads_timer_.Stop();
    download_rows_.clear();
}

void LibraryPage::build_header_() {
    if (!header_host_) return;
    header_host_.Children().Clear();
    auto const pal = palette();

    // The frame mirrors the content column (side margin + max width) so the header stays aligned
    // with the list cards on wide windows.
    Grid frame;
    frame.Margin(Thickness{kPageSideMargin, 28, kPageSideMargin, 14});
    frame.MaxWidth(kContentMaxWidth);
    frame.HorizontalAlignment(HorizontalAlignment::Stretch);
    StackPanel header;
    header.Spacing(0);

    Grid top;

    StackPanel titles;
    titles.Spacing(2);
    titles.Margin(Thickness{0, 0, 0, 0});
    titles.Children().Append(heading(library_tab_title(tab_), 30.0));
    titles.Children().Append(paragraph(library_tab_subtitle(tab_), 13.0, true));
    top.Children().Append(titles);
    header.Children().Append(top);

    // Segmented pill selector: the active tab is accent-soft with an accent glyph/label, inactive
    // tabs are quiet muted text on the shared track.
    Border track;
    track.Background(brush(pal.surface_alt));
    track.BorderBrush(brush(pal.border));
    track.BorderThickness(Thickness{1, 1, 1, 1});
    track.CornerRadius(CornerRadius{12, 12, 12, 12});
    track.Padding(Thickness{4, 4, 4, 4});
    track.HorizontalAlignment(HorizontalAlignment::Left);
    StackPanel strip;
    strip.Orientation(Orientation::Horizontal);
    strip.Spacing(2);
    std::weak_ptr<LibraryPage> weak = weak_from_this();
    const LibraryTab all_tabs[] = {LibraryTab::Download, LibraryTab::WatchLater, LibraryTab::Favorites,
                                   LibraryTab::Playlists,  LibraryTab::Online,
                                   LibraryTab::LocalHistory};
    for (LibraryTab t : all_tabs) {
        const bool active = t == tab_;
        Button tab_button;
        tab_button.FontSize(13.5);
        tab_button.Padding(Thickness{14, 7, 14, 7});
        tab_button.MinHeight(34);
        tab_button.CornerRadius(CornerRadius{8, 8, 8, 8});
        tab_button.BorderThickness(Thickness{0, 0, 0, 0});
        tab_button.Background(active ? brush(pal.accent_soft) : brush(0x000000, 0.0));
        tab_button.Foreground(brush(active ? pal.accent : pal.text_muted));

        StackPanel tab_content;
        tab_content.Orientation(Orientation::Horizontal);
        tab_content.Spacing(6);
        tab_content.VerticalAlignment(VerticalAlignment::Center);
        FontIcon tab_icon = icon(library_tab_glyph(t), 13.0, false);
        tab_icon.Foreground(brush(active ? pal.accent : pal.text_muted));
        tab_icon.VerticalAlignment(VerticalAlignment::Center);
        tab_content.Children().Append(tab_icon);
        TextBlock tab_label = text(library_tab_label(t), 13.5, active, !active);
        tab_label.Foreground(brush(active ? pal.accent : pal.text_muted));
        tab_content.Children().Append(tab_label);
        tab_button.Content(tab_content);
        tab_button.HorizontalAlignment(HorizontalAlignment::Left);
        if (!active) {
            on_click(tab_button, [weak, t]() {
                auto self = weak.lock();
                if (!self || !self->alive_.load() || self->tab_ == t) return;
                host().navigate(Route::Library, library_tab_param(t));
            });
        }
        strip.Children().Append(tab_button);
    }
    track.Child(strip);

    // Scroll horizontally instead of clipping when the window is too narrow for all tabs.
    ScrollViewer tab_scroller;
    tab_scroller.HorizontalScrollBarVisibility(ScrollBarVisibility::Auto);
    tab_scroller.HorizontalScrollMode(ScrollMode::Auto);
    tab_scroller.VerticalScrollBarVisibility(ScrollBarVisibility::Disabled);
    tab_scroller.VerticalScrollMode(ScrollMode::Disabled);
    tab_scroller.Margin(Thickness{0, 20, 0, 0});
    tab_scroller.HorizontalAlignment(HorizontalAlignment::Stretch);
    tab_scroller.Content(track);
    header.Children().Append(tab_scroller);
    frame.Children().Append(header);
    header_host_.Children().Append(frame);
}

void LibraryPage::toast_(const std::string& message) {
    try {
        host().show_toast(wstr(message));
    } catch (...) {
    }
}

void LibraryPage::load_() {
    if (!alive_.load()) return;
    const uint64_t id = ++request_id_;
    phase_ = LoadPhase::Loading;
    error_code_.clear();
    error_message_.clear();
    clear_armed_ = false;
    render_();

    const LibraryTab tab = tab_;
    if (tab == LibraryTab::Download) {
        // Downloads live in a local store kept by the download manager; read it synchronously so
        // the tab is responsive and needs no login or network round-trip.
        try {
            downloads_ = services_().get_downloads();
            pending_delete_id_.clear();
            phase_ = LoadPhase::Ready;
        } catch (const AppError& error) {
            error_code_ = error.code();
            error_message_ = error.message();
            phase_ = LoadPhase::Error;
        } catch (const std::exception& error) {
            error_code_ = "internal";
            error_message_ = error.what();
            phase_ = LoadPhase::Error;
        } catch (...) {
            error_code_ = "internal";
            error_message_ = "读取下载列表时发生未知错误，请稍后重试。";
            phase_ = LoadPhase::Error;
        }
        render_();
        return;
    }
    const bool detail = detail_open_ && tab == LibraryTab::Playlists;
    const std::string detail_code = detail_code_;
    const uint32_t page = static_cast<uint32_t>(
        std::max(1, detail ? detail_page_ : page_));
    const int sort = std::clamp(sort_index_, 0, 2);
    std::weak_ptr<LibraryPage> weak = weak_from_this();
    AppServices* svc = &services_();

    std::thread([weak, id, tab, detail, detail_code, page, sort, svc]() {
        auto post_error = [weak, id](std::string code, std::string message) {
            ui_post([weak, id, code = std::move(code), message = std::move(message)]() {
                auto self = weak.lock();
                if (!self || !self->alive_.load() || self->request_id_ != id) return;
                self->error_code_ = code;
                self->error_message_ = message;
                self->phase_ = code == "auth" ? LoadPhase::AuthRequired : LoadPhase::Error;
                self->render_();
            });
        };

        try {
            if (tab == LibraryTab::WatchLater || tab == LibraryTab::Favorites) {
                MyListResult result = svc->get_my_list(
                    tab == LibraryTab::WatchLater ? "watch_later" : "likes", page);
                ui_post([weak, id, result = std::move(result)]() mutable {
                    auto self = weak.lock();
                    if (!self || !self->alive_.load() || self->request_id_ != id) return;
                    self->list_ = std::move(result);
                    self->max_page_ = self->list_.max_page;
                    self->csrf_ = self->list_.csrf_token.value_or("");
                    self->phase_ = LoadPhase::Ready;
                    self->render_();
                });
            } else if (tab == LibraryTab::Online) {
                static const char* const kSorts[] = {"latest", "popular", "oldest"};
                MyListResult result =
                    svc->get_online_history(page, std::string(kSorts[sort]));
                ui_post([weak, id, result = std::move(result)]() mutable {
                    auto self = weak.lock();
                    if (!self || !self->alive_.load() || self->request_id_ != id) return;
                    self->list_ = std::move(result);
                    self->max_page_ = self->list_.max_page;
                    self->csrf_ = self->list_.csrf_token.value_or("");
                    self->phase_ = LoadPhase::Ready;
                    self->render_();
                });
            } else if (tab == LibraryTab::Playlists) {
                if (detail) {
                    MyListResult result = svc->get_playlist(detail_code, page);
                    ui_post([weak, id, result = std::move(result)]() mutable {
                        auto self = weak.lock();
                        if (!self || !self->alive_.load() || self->request_id_ != id) return;
                        self->detail_ = std::move(result);
                        self->detail_max_page_ = self->detail_.max_page;
                        self->phase_ = LoadPhase::Ready;
                        self->render_();
                    });
                } else {
                    PlaylistsResult result = svc->get_playlists(page);
                    ui_post([weak, id, result = std::move(result)]() mutable {
                        auto self = weak.lock();
                        if (!self || !self->alive_.load() || self->request_id_ != id) return;
                        self->playlists_ = std::move(result);
                        self->max_page_ = self->playlists_.max_page;
                        self->phase_ = LoadPhase::Ready;
                        self->render_();
                    });
                }
            } else {  // LocalHistory — lives in the local data directory, no login required.
                std::vector<HistoryEntry> result = svc->get_history();
                ui_post([weak, id, result = std::move(result)]() mutable {
                    auto self = weak.lock();
                    if (!self || !self->alive_.load() || self->request_id_ != id) return;
                    self->history_ = std::move(result);
                    self->phase_ = LoadPhase::Ready;
                    self->render_();
                });
            }
        } catch (const AppError& error) {
            post_error(error.code(), error.message());
        } catch (const std::exception& error) {
            post_error("internal", error.what());
        } catch (...) {
            post_error("internal", "加载数据时发生未知错误，请稍后重试。");
        }
    }).detach();
}

void LibraryPage::render_() {
    if (!content_host_) return;
    content_host_.Children().Clear();
    switch (phase_) {
        case LoadPhase::Loading:
            content_host_.Children().Append(loading_panel_());
            break;
        case LoadPhase::Error:
            content_host_.Children().Append(error_panel_());
            break;
        case LoadPhase::AuthRequired:
            content_host_.Children().Append(auth_panel_());
            break;
        case LoadPhase::Ready:
            if (tab_ == LibraryTab::Download) {
                render_downloads_();
            } else if (tab_ == LibraryTab::LocalHistory) {
                render_history_();
            } else if (tab_ == LibraryTab::Playlists) {
                if (detail_open_) {
                    render_playlist_detail_();
                } else {
                    render_playlists_();
                }
            } else if (tab_ == LibraryTab::Online) {
                render_online_();
            } else {
                render_video_list_();
            }
            break;
    }
}

UIElement LibraryPage::loading_panel_() const {
    StackPanel panel;
    panel.HorizontalAlignment(HorizontalAlignment::Center);
    panel.VerticalAlignment(VerticalAlignment::Center);
    panel.Spacing(12);
    ProgressRing ring = spinner(32.0);
    ring.HorizontalAlignment(HorizontalAlignment::Center);
    panel.Children().Append(ring);
    TextBlock label = text("正在加载…", 13.5, false, true);
    label.HorizontalAlignment(HorizontalAlignment::Center);
    panel.Children().Append(label);
    return panel;
}

UIElement LibraryPage::error_panel_() {
    const std::wstring glyph = error_code_ == "blocked" ? L"\uE7BA" : L"\uE783";
    StackPanel panel = empty_state(
        glyph, "加载失败",
        error_message_.empty() ? "加载数据时出错，请稍后重试。" : error_message_);

    std::weak_ptr<LibraryPage> weak = weak_from_this();
    Button retry = button("重试", true, 13.5);
    on_click(retry, [weak]() {
        if (auto self = weak.lock(); self && self->alive_.load()) self->load_();
    });
    std::vector<Button> actions{retry};
    if (error_code_ == "blocked") {
        Button verify = button("打开验证", false, 13.5);
        on_click(verify, []() { host().open_verify(); });
        actions.push_back(verify);
    }
    Button home = ghost_button("返回首页", 13.5);
    on_click(home, []() { host().navigate(Route::Home); });
    actions.push_back(home);
    panel.Children().Append(buttons_row(std::move(actions)));
    Border box = card(panel, 12, 24);
    box.MaxWidth(720);
    box.HorizontalAlignment(HorizontalAlignment::Center);
    box.VerticalAlignment(VerticalAlignment::Center);
    box.Margin(Thickness{24, 24, 24, 24});
    return box;
}

UIElement LibraryPage::auth_panel_() {
    std::string subtitle = error_message_.empty() ? std::string("登录后即可查看此内容。")
                                                  : error_message_ + " 登录后即可查看此内容。";
    StackPanel panel = empty_state(L"\uE72E", "需要登录", subtitle);

    std::weak_ptr<LibraryPage> weak = weak_from_this();
    Button login = button("登录 / 注册", true, 13.5);
    on_click(login, []() { host().open_login(); });
    Button web = button("网页登录", false, 13.5);
    on_click(web, []() { host().open_web_login(); });
    Button retry = ghost_button("重试", 13.5);
    on_click(retry, [weak]() {
        if (auto self = weak.lock(); self && self->alive_.load()) self->load_();
    });
    Button home = ghost_button("返回首页", 13.5);
    on_click(home, []() { host().navigate(Route::Home); });
    panel.Children().Append(buttons_row({login, web, retry, home}));
    Border box = card(panel, 12, 24);
    box.MaxWidth(720);
    box.HorizontalAlignment(HorizontalAlignment::Center);
    box.VerticalAlignment(VerticalAlignment::Center);
    box.Margin(Thickness{24, 24, 24, 24});
    return box;
}

Border LibraryPage::empty_panel_(std::wstring glyph, std::string title,
                                 std::string subtitle, std::vector<Button> actions) {
    StackPanel panel = empty_state(std::move(glyph), std::move(title), std::move(subtitle));
    panel.Margin(Thickness{16, 36, 16, 36});
    if (!actions.empty()) panel.Children().Append(buttons_row(std::move(actions)));
    return card(panel, 12, 20);
}

void LibraryPage::add_pagination_(StackPanel& content, int page, uint32_t max_page, bool detail) {
    if (max_page <= 1) return;
    StackPanel row;
    row.Orientation(Orientation::Horizontal);
    row.Spacing(12);
    row.HorizontalAlignment(HorizontalAlignment::Center);
    row.Margin(Thickness{0, 8, 0, 4});

    std::weak_ptr<LibraryPage> weak = weak_from_this();
    Button prev = button("上一页", false, 13.0);
    prev.MinWidth(88);
    prev.IsEnabled(page > 1);
    on_click(prev, [weak, detail]() {
        auto self = weak.lock();
        if (!self || !self->alive_.load()) return;
        int& current = detail ? self->detail_page_ : self->page_;
        if (current > 1) {
            --current;
            self->load_();
        }
    });

    Border page_pill = chip("第 " + std::to_string(page) + " / " + std::to_string(max_page) + " 页",
                            false);
    page_pill.VerticalAlignment(VerticalAlignment::Center);

    Button next = button("下一页", false, 13.0);
    next.MinWidth(88);
    next.IsEnabled(page > 0 && static_cast<uint32_t>(page) < max_page);
    on_click(next, [weak, detail]() {
        auto self = weak.lock();
        if (!self || !self->alive_.load()) return;
        int& current = detail ? self->detail_page_ : self->page_;
        const uint32_t limit = detail ? self->detail_max_page_ : self->max_page_;
        if (current > 0 && static_cast<uint32_t>(current) < limit) {
            ++current;
            self->load_();
        }
    });

    row.Children().Append(prev);
    row.Children().Append(page_pill);
    row.Children().Append(next);
    content.Children().Append(row);
}

// --- cards ------------------------------------------------------------------------------------

UIElement LibraryPage::video_card_(const HanimeInfo& item, bool removable) {
    auto const pal = palette();
    Grid main;
    ColumnDefinition cover_col;
    cover_col.Width(GridLength{168, GridUnitType::Pixel});
    ColumnDefinition info_col;
    info_col.Width(GridLength{1, GridUnitType::Star});
    main.ColumnDefinitions().Append(cover_col);
    main.ColumnDefinitions().Append(info_col);

    Border cover = round_image(item.cover_url, 168, 94, 10);
    cover.VerticalAlignment(VerticalAlignment::Top);
    Grid::SetColumn(cover, 0);
    main.Children().Append(cover);

    StackPanel info;
    info.Spacing(6);
    info.VerticalAlignment(VerticalAlignment::Center);
    info.Margin(Thickness{14, 0, 8, 0});
    Grid::SetColumn(info, 1);

    TextBlock title = text(item.title.empty() ? "未命名影片" : item.title, 15.5, true, false);
    title.TextWrapping(TextWrapping::Wrap);
    title.MaxLines(2);
    title.TextTrimming(TextTrimming::CharacterEllipsis);
    title.VerticalAlignment(VerticalAlignment::Top);
    info.Children().Append(title);

    const std::string meta = join_meta(
        {item.duration ? ("时长 " + *item.duration) : std::string(),
         item.views ? ("播放 " + *item.views) : std::string(), item.upload_time.value_or(""),
         item.genre.value_or(""), item.current_artist.value_or("")});
    if (!meta.empty()) {
        TextBlock meta_block = text(meta, 12.0, false, true);
        meta_block.TextWrapping(TextWrapping::Wrap);
        info.Children().Append(meta_block);
    }
    main.Children().Append(info);

    const std::string code = item.video_code;
    Button open = flat_button(main);
    open.VerticalAlignment(VerticalAlignment::Center);
    open.IsEnabled(!code.empty());
    on_click(open, [code]() {
        if (!code.empty()) host().open_video(code);
    });

    Grid layout;
    ColumnDefinition left_col;
    left_col.Width(GridLength{1, GridUnitType::Star});
    ColumnDefinition right_col;
    right_col.Width(GridLength{0, GridUnitType::Auto});
    layout.ColumnDefinitions().Append(left_col);
    layout.ColumnDefinitions().Append(right_col);
    Grid::SetColumn(open, 0);
    layout.Children().Append(open);

    if (removable) {
        StackPanel actions;
        actions.Orientation(Orientation::Vertical);
        actions.Spacing(4);
        actions.VerticalAlignment(VerticalAlignment::Center);
        actions.Margin(Thickness{10, 0, 0, 0});
        Button remove = ghost_button("删除", 12.5);
        remove.Foreground(brush(pal.danger));
        remove.HorizontalAlignment(HorizontalAlignment::Stretch);
        remove.HorizontalContentAlignment(HorizontalAlignment::Center);
        remove.IsEnabled(!code.empty());
        std::weak_ptr<LibraryPage> weak = weak_from_this();
        on_click(remove, [weak, code]() {
            auto self = weak.lock();
            if (self && self->alive_.load()) self->delete_online_(code);
        });
        actions.Children().Append(remove);
        Grid::SetColumn(actions, 1);
        layout.Children().Append(actions);
    }
    return card(layout, 12, 12);
}

UIElement LibraryPage::playlist_card_(const PlaylistSummary& summary) {
    Grid main;
    ColumnDefinition cover_col;
    cover_col.Width(GridLength{144, GridUnitType::Pixel});
    ColumnDefinition info_col;
    info_col.Width(GridLength{1, GridUnitType::Star});
    ColumnDefinition chevron_col;
    chevron_col.Width(GridLength{0, GridUnitType::Auto});
    main.ColumnDefinitions().Append(cover_col);
    main.ColumnDefinitions().Append(info_col);
    main.ColumnDefinitions().Append(chevron_col);

    Border cover = round_image(summary.cover_url.value_or(""), 144, 82, 10);
    cover.VerticalAlignment(VerticalAlignment::Center);
    Grid::SetColumn(cover, 0);
    main.Children().Append(cover);

    StackPanel info;
    info.Spacing(6);
    info.VerticalAlignment(VerticalAlignment::Center);
    info.Margin(Thickness{14, 0, 8, 0});
    Grid::SetColumn(info, 1);

    TextBlock title = text(summary.title.empty() ? "未命名播放列表" : summary.title, 15.5, true, false);
    title.TextWrapping(TextWrapping::Wrap);
    title.MaxLines(2);
    title.TextTrimming(TextTrimming::CharacterEllipsis);
    info.Children().Append(title);

    TextBlock meta = text("共 " + format_count(summary.total) + " 个视频", 12.5, true, false);
    info.Children().Append(meta);
    info.Children().Append(text("列表代码  " + summary.list_code, 11.5, false, true));
    main.Children().Append(info);

    FontIcon chevron = icon(L"\uE76C", 14.0, true);
    chevron.VerticalAlignment(VerticalAlignment::Center);
    chevron.Margin(Thickness{8, 0, 4, 0});
    Grid::SetColumn(chevron, 2);
    main.Children().Append(chevron);

    Button open = flat_button(main);
    open.VerticalAlignment(VerticalAlignment::Center);
    std::weak_ptr<LibraryPage> weak = weak_from_this();
    const PlaylistSummary captured = summary;
    on_click(open, [weak, captured]() {
        auto self = weak.lock();
        if (self && self->alive_.load()) self->open_playlist_(captured);
    });
    return card(open, 12, 12);
}

UIElement LibraryPage::history_card_(const HistoryEntry& entry) {
    auto const pal = palette();
    Grid main;
    ColumnDefinition cover_col;
    cover_col.Width(GridLength{168, GridUnitType::Pixel});
    ColumnDefinition info_col;
    info_col.Width(GridLength{1, GridUnitType::Star});
    main.ColumnDefinitions().Append(cover_col);
    main.ColumnDefinitions().Append(info_col);

    Border cover = round_image(entry.cover_url, 168, 94, 10);
    cover.VerticalAlignment(VerticalAlignment::Top);
    Grid::SetColumn(cover, 0);
    main.Children().Append(cover);

    StackPanel info;
    info.Spacing(5);
    info.VerticalAlignment(VerticalAlignment::Center);
    info.Margin(Thickness{14, 0, 8, 0});
    Grid::SetColumn(info, 1);

    TextBlock title = text(entry.title.empty() ? "未命名影片" : entry.title, 15.5, true, false);
    title.TextWrapping(TextWrapping::Wrap);
    title.MaxLines(2);
    title.TextTrimming(TextTrimming::CharacterEllipsis);
    info.Children().Append(title);

    const std::string meta = join_meta(
        {entry.artist.value_or(""), entry.duration ? ("时长 " + *entry.duration) : std::string(),
         entry.updated_at > 0 ? ("上次观看 " + format_timestamp(entry.updated_at)) : std::string()});
    if (!meta.empty()) {
        TextBlock meta_block = text(meta, 12.0, false, true);
        meta_block.TextWrapping(TextWrapping::Wrap);
        info.Children().Append(meta_block);
    }

    TextBlock progress = text(history_progress_text(entry), 12.5, true, false);
    progress.TextWrapping(TextWrapping::Wrap);
    info.Children().Append(progress);

    ProgressBar bar;
    bar.Minimum(0.0);
    bar.Maximum(100.0);
    bar.Value(history_percent(entry));
    bar.Height(4);
    bar.Foreground(brush(pal.accent));
    bar.Background(brush(pal.chip));
    bar.Margin(Thickness{0, 3, 0, 0});
    info.Children().Append(bar);
    main.Children().Append(info);

    const std::string code = entry.video_code;
    Button open = flat_button(main);
    open.VerticalAlignment(VerticalAlignment::Center);
    open.IsEnabled(!code.empty());
    on_click(open, [code]() {
        if (!code.empty()) host().open_video(code);
    });

    Grid layout;
    ColumnDefinition left_col;
    left_col.Width(GridLength{1, GridUnitType::Star});
    ColumnDefinition right_col;
    right_col.Width(GridLength{0, GridUnitType::Auto});
    layout.ColumnDefinitions().Append(left_col);
    layout.ColumnDefinitions().Append(right_col);
    Grid::SetColumn(open, 0);
    layout.Children().Append(open);

    StackPanel actions;
    actions.Orientation(Orientation::Vertical);
    actions.Spacing(8);
    actions.VerticalAlignment(VerticalAlignment::Center);
    actions.Margin(Thickness{10, 0, 0, 0});
    Button resume = ghost_button("继续播放", 12.5);
    resume.HorizontalAlignment(HorizontalAlignment::Stretch);
    resume.HorizontalContentAlignment(HorizontalAlignment::Center);
    resume.MinWidth(96);
    resume.IsEnabled(!code.empty());
    on_click(resume, [code]() {
        if (!code.empty()) host().open_video(code);
    });
    actions.Children().Append(resume);

    Button remove = ghost_button("删除", 12.5);
    remove.Foreground(brush(pal.danger));
    remove.HorizontalAlignment(HorizontalAlignment::Stretch);
    remove.HorizontalContentAlignment(HorizontalAlignment::Center);
    remove.IsEnabled(!code.empty());
    std::weak_ptr<LibraryPage> weak = weak_from_this();
    on_click(remove, [weak, code]() {
        auto self = weak.lock();
        if (self && self->alive_.load()) self->delete_history_(code);
    });
    actions.Children().Append(remove);
    Grid::SetColumn(actions, 1);
    layout.Children().Append(actions);

    return card(layout, 12, 12);
}

void LibraryPage::update_download_row_(const DownloadRecord& record) {
    auto const pal = palette();
    for (auto& row : download_rows_) {
        if (row.id != record.id) continue;
        if (row.status) {
            row.status.Text(hs(download_status_text(record)));
            row.status.Foreground(brush(record.state == DownloadState::Completed
                                            ? pal.success
                                            : record.state == DownloadState::Failed
                                                  ? pal.danger
                                                  : record.state == DownloadState::Paused ||
                                                            record.state == DownloadState::Queued
                                                        ? pal.text_muted
                                                        : pal.accent));
        }
        if (row.bar) {
            const double total = static_cast<double>(std::max<int64_t>(0, record.total_bytes));
            const double downloaded =
                static_cast<double>(std::max<int64_t>(0, record.downloaded_bytes));
            if (record.state == DownloadState::Completed) {
                row.bar.IsIndeterminate(false);
                row.bar.Maximum(1.0);
                row.bar.Value(1.0);
            } else if (record.state == DownloadState::Downloading && total <= 0.0) {
                row.bar.IsIndeterminate(true);
            } else {
                row.bar.IsIndeterminate(false);
                if (total > 0.0) {
                    row.bar.Maximum(total);
                    row.bar.Value(std::clamp(downloaded, 0.0, total));
                } else {
                    row.bar.Maximum(1.0);
                    row.bar.Value(0.0);
                }
            }
        }
        return;
    }
}

UIElement LibraryPage::download_card_(const DownloadRecord& record) {
    auto const pal = palette();
    std::weak_ptr<LibraryPage> weak = weak_from_this();
    Border card_ui{nullptr};
    {
        Grid main;
        ColumnDefinition cover_col;
        cover_col.Width(GridLength{168, GridUnitType::Pixel});
        ColumnDefinition info_col;
        info_col.Width(GridLength{1, GridUnitType::Star});
        main.ColumnDefinitions().Append(cover_col);
        main.ColumnDefinitions().Append(info_col);

        Border cover = round_image(record.cover_url, 168, 94, 10);
        cover.VerticalAlignment(VerticalAlignment::Top);
        Grid::SetColumn(cover, 0);
        main.Children().Append(cover);

        StackPanel info;
        info.Spacing(5);
        info.VerticalAlignment(VerticalAlignment::Center);
        info.Margin(Thickness{14, 0, 8, 0});
        Grid::SetColumn(info, 1);

        TextBlock title =
            text(record.title.empty() ? "未命名影片" : record.title, 15.5, true, false);
        title.TextWrapping(TextWrapping::Wrap);
        title.MaxLines(2);
        title.TextTrimming(TextTrimming::CharacterEllipsis);
        info.Children().Append(title);

        const std::string meta = join_meta(
            {record.quality.empty() ? std::string("默认清晰度") : record.quality,
             record.version_title, record.artist.value_or("")});
        if (!meta.empty()) {
            TextBlock meta_block = text(meta, 12.0, false, true);
            meta_block.TextWrapping(TextWrapping::Wrap);
            info.Children().Append(meta_block);
        }

        TextBlock status = text(download_status_text(record), 12.5, true, false);
        status.TextWrapping(TextWrapping::Wrap);
        info.Children().Append(status);

        ProgressBar bar;
        bar.Minimum(0.0);
        bar.Height(4);
        bar.Foreground(brush(pal.accent));
        bar.Background(brush(pal.chip));
        bar.Margin(Thickness{0, 3, 0, 0});
        info.Children().Append(bar);
        main.Children().Append(info);

        DownloadRowUi row;
        row.id = record.id;
        row.status = status;
        row.bar = bar;
        download_rows_.push_back(row);
        update_download_row_(record);

        const std::string code = record.video_code;
        const std::string path = record.file_path;
        const bool completed = record.state == DownloadState::Completed;
        Button open = flat_button(main);
        open.VerticalAlignment(VerticalAlignment::Center);
        on_click(open, [weak, code, path, completed]() {
            auto self = weak.lock();
            if (!self || !self->alive_.load()) return;
            if (completed) {
                if (!open_local_file(path)) {
                    self->toast_("无法打开文件，它可能已被移动或删除。");
                    self->load_();
                }
            } else if (!code.empty()) {
                host().open_video(code);
            }
        });

        Grid layout;
        ColumnDefinition left_col;
        left_col.Width(GridLength{1, GridUnitType::Star});
        ColumnDefinition right_col;
        right_col.Width(GridLength{0, GridUnitType::Auto});
        layout.ColumnDefinitions().Append(left_col);
        layout.ColumnDefinitions().Append(right_col);
        Grid::SetColumn(open, 0);
        layout.Children().Append(open);

        StackPanel actions;
        actions.Orientation(Orientation::Vertical);
        actions.Spacing(6);
        actions.VerticalAlignment(VerticalAlignment::Center);
        actions.Margin(Thickness{10, 0, 0, 0});
        const std::string id = record.id;
        DownloadState state = record.state;

        if (state == DownloadState::Queued || state == DownloadState::Downloading) {
            Button pause_btn = ghost_button("暂停", 12.5);
            pause_btn.HorizontalAlignment(HorizontalAlignment::Stretch);
            pause_btn.HorizontalContentAlignment(HorizontalAlignment::Center);
            on_click(pause_btn, [weak, id]() {
                auto self = weak.lock();
                if (!self || !self->alive_.load()) return;
                try {
                    self->services_().pause_download(id);
                } catch (...) {
                }
                self->sync_downloads_();
            });
            actions.Children().Append(pause_btn);
        } else if (state == DownloadState::Paused || state == DownloadState::Failed) {
            Button resume_btn = button(state == DownloadState::Paused ? "继续" : "重试", true, 12.5);
            resume_btn.MinWidth(96);
            on_click(resume_btn, [weak, id]() {
                auto self = weak.lock();
                if (!self || !self->alive_.load()) return;
                try {
                    self->services_().resume_download(id);
                } catch (...) {
                }
                self->sync_downloads_();
            });
            actions.Children().Append(resume_btn);
        } else if (state == DownloadState::Completed) {
            Button open_btn = ghost_button("打开文件", 12.5);
            open_btn.HorizontalAlignment(HorizontalAlignment::Stretch);
            open_btn.HorizontalContentAlignment(HorizontalAlignment::Center);
            on_click(open_btn, [weak, path]() {
                auto self = weak.lock();
                if (!self || !self->alive_.load()) return;
                if (!open_local_file(path)) {
                    self->toast_("无法打开文件，它可能已被移动或删除。");
                    self->load_();
                }
            });
            actions.Children().Append(open_btn);
        }

        Button remove_btn = ghost_button(pending_delete_id_ == id ? "确认删除" : "删除", 12.5);
        remove_btn.Foreground(brush(pal.danger));
        remove_btn.HorizontalAlignment(HorizontalAlignment::Stretch);
        remove_btn.HorizontalContentAlignment(HorizontalAlignment::Center);
        on_click(remove_btn, [weak, id]() {
            auto self = weak.lock();
            if (!self || !self->alive_.load()) return;
            if (self->pending_delete_id_ != id) {
                self->pending_delete_id_ = id;
                self->render_();
                return;
            }
            self->pending_delete_id_.clear();
            try {
                self->services_().remove_download(id);
            } catch (...) {
            }
            self->sync_downloads_();
        });
        actions.Children().Append(remove_btn);
        Grid::SetColumn(actions, 1);
        layout.Children().Append(actions);
        card_ui = card(layout, 12, 12);
    }
    return card_ui;
}

void LibraryPage::render_downloads_() {
    std::weak_ptr<LibraryPage> weak = weak_from_this();
    download_rows_.clear();
    StackPanel content;
    content.Spacing(10);
    content.Margin(Thickness{kPageSideMargin, 8, kPageSideMargin, 36});
    content.MaxWidth(kContentMaxWidth);
    content.HorizontalAlignment(HorizontalAlignment::Stretch);

    // Drop a delete confirmation that refers to a record which has just disappeared.
    if (!pending_delete_id_.empty()) {
        const bool still_present = std::any_of(
            downloads_.begin(), downloads_.end(),
            [this](const DownloadRecord& item) { return item.id == pending_delete_id_; });
        if (!still_present) pending_delete_id_.clear();
    }

    Grid toolbar;
    ColumnDefinition left_col;
    left_col.Width(GridLength{1, GridUnitType::Star});
    ColumnDefinition right_col;
    right_col.Width(GridLength{0, GridUnitType::Auto});
    toolbar.ColumnDefinitions().Append(left_col);
    toolbar.ColumnDefinitions().Append(right_col);
    toolbar.Margin(Thickness{0, 6, 0, 0});
    toolbar.Children().Append(section_heading(
        "下载的影片", downloads_.empty()
                           ? std::string()
                           : "共 " + std::to_string(downloads_.size()) + " 个任务"));
    Button refresh = icon_button(L"\uE72C", L"刷新");
    on_click(refresh, [weak]() {
        if (auto self = weak.lock(); self && self->alive_.load()) self->load_();
    });
    Grid::SetColumn(refresh, 1);
    toolbar.Children().Append(refresh);
    content.Children().Append(toolbar);

    if (downloads_.empty()) {
        content.Children().Append(empty_panel_(
            L"\uE896", "还没有下载任务",
            "在影片详情页点击「下载」并选择清晰度，即可把影片保存到本地。", {}));
    } else {
        for (const auto& record : downloads_) content.Children().Append(download_card_(record));
    }
    content_host_.Children().Append(scroll_for(content));
}

void LibraryPage::ensure_downloads_timer_() {
    if (downloads_timer_) return;
    downloads_timer_ = winrt::Microsoft::UI::Xaml::DispatcherTimer{};
    downloads_timer_.Interval(winrt::Windows::Foundation::TimeSpan{5000000LL});  // 500 ms
    std::weak_ptr<LibraryPage> weak = weak_from_this();
    downloads_timer_.Tick([weak](IInspectable const&, IInspectable const&) {
        if (auto self = weak.lock()) self->poll_downloads_();
    });
}

void LibraryPage::poll_downloads_() {
    if (!alive_.load() || tab_ != LibraryTab::Download || phase_ != LoadPhase::Ready) return;
    try {
        std::vector<DownloadRecord> snapshot = services_().get_downloads();
        if (download_lists_differ(snapshot, downloads_)) {
            downloads_ = std::move(snapshot);
            render_();
        } else {
            for (const auto& record : snapshot) update_download_row_(record);
        }
    } catch (...) {
    }
}

void LibraryPage::sync_downloads_() {
    if (!alive_.load()) return;
    try {
        std::vector<DownloadRecord> snapshot = services_().get_downloads();
        if (download_lists_differ(snapshot, downloads_)) {
            downloads_ = std::move(snapshot);
            render_();
        } else {
            for (const auto& record : snapshot) update_download_row_(record);
        }
    } catch (...) {
    }
}

// --- renderers --------------------------------------------------------------------------------

void LibraryPage::render_video_list_() {
    std::weak_ptr<LibraryPage> weak = weak_from_this();
    const bool saves = tab_ == LibraryTab::Favorites;
    StackPanel content;
    content.Spacing(10);
    content.Margin(Thickness{kPageSideMargin, 8, kPageSideMargin, 36});
    content.MaxWidth(kContentMaxWidth);
    content.HorizontalAlignment(HorizontalAlignment::Stretch);

    if (list_.description && !list_.description->empty()) {
        content.Children().Append(paragraph(*list_.description, 13.0, true));
    }

    Grid toolbar;
    ColumnDefinition left_col;
    left_col.Width(GridLength{1, GridUnitType::Star});
    ColumnDefinition right_col;
    right_col.Width(GridLength{0, GridUnitType::Auto});
    toolbar.ColumnDefinitions().Append(left_col);
    toolbar.ColumnDefinitions().Append(right_col);
    toolbar.Margin(Thickness{0, 6, 0, 0});
    toolbar.Children().Append(section_heading(
        saves ? "收藏的影片" : "稍后观看的影片",
        list_.items.empty() ? std::string()
                            : "本页 " + std::to_string(list_.items.size()) + " 个"));
    Button refresh = icon_button(L"\uE72C", L"刷新");
    on_click(refresh, [weak]() {
        if (auto self = weak.lock(); self && self->alive_.load()) self->load_();
    });
    Grid::SetColumn(refresh, 1);
    toolbar.Children().Append(refresh);
    content.Children().Append(toolbar);

    if (list_.items.empty()) {
        Button browse = button("去逛逛", true, 13.0);
        on_click(browse, []() { host().navigate(Route::Home); });
        Button again = button("重新加载", false, 13.0);
        on_click(again, [weak]() {
            if (auto self = weak.lock(); self && self->alive_.load()) self->load_();
        });
        content.Children().Append(empty_panel_(
            saves ? L"\uE734" : L"\uE728", saves ? "还没有收藏的影片" : "还没有稍后观看的影片",
            saves ? "在影片详情页点击「收藏」后，影片会出现在这里。"
                  : "在影片详情页点击「稍后观看」后，影片会出现在这里。",
            {browse, again}));
    } else {
        for (const auto& item : list_.items) content.Children().Append(video_card_(item, false));
        add_pagination_(content, page_, max_page_, false);
    }

    content_host_.Children().Append(scroll_for(content));
}

void LibraryPage::render_online_() {
    std::weak_ptr<LibraryPage> weak = weak_from_this();
    StackPanel content;
    content.Spacing(10);
    content.Margin(Thickness{kPageSideMargin, 8, kPageSideMargin, 36});
    content.MaxWidth(kContentMaxWidth);
    content.HorizontalAlignment(HorizontalAlignment::Stretch);

    Grid toolbar;
    ColumnDefinition title_col;
    title_col.Width(GridLength{1, GridUnitType::Star});
    ColumnDefinition sort_col;
    sort_col.Width(GridLength{0, GridUnitType::Auto});
    ColumnDefinition refresh_col;
    refresh_col.Width(GridLength{0, GridUnitType::Auto});
    toolbar.ColumnDefinitions().Append(title_col);
    toolbar.ColumnDefinitions().Append(sort_col);
    toolbar.ColumnDefinitions().Append(refresh_col);
    toolbar.Margin(Thickness{0, 6, 0, 0});

    toolbar.Children().Append(section_heading(
        "观看记录",
        list_.items.empty() ? std::string()
                            : "本页 " + std::to_string(list_.items.size()) + " 条"));

    StackPanel sort_group;
    sort_group.Orientation(Orientation::Horizontal);
    sort_group.Spacing(8);
    sort_group.VerticalAlignment(VerticalAlignment::Center);
    TextBlock sort_label = text("排序方式", 12.5, true, true);
    sort_label.VerticalAlignment(VerticalAlignment::Center);
    sort_group.Children().Append(sort_label);

    ComboBox sort_box;
    sort_box.Width(132);
    sort_box.FontSize(13.5);
    const char* const sort_labels[] = {"最新", "最热", "最早"};
    for (const char* sort_label_text : sort_labels)
        sort_box.Items().Append(winrt::box_value(hs(sort_label_text)));
    sort_box.SelectedIndex(std::clamp(sort_index_, 0, 2));
    sort_group.Children().Append(sort_box);
    Grid::SetColumn(sort_group, 1);
    toolbar.Children().Append(sort_group);

    Button refresh = icon_button(L"\uE72C", L"刷新");
    on_click(refresh, [weak]() {
        if (auto self = weak.lock(); self && self->alive_.load()) self->load_();
    });
    refresh.Margin(Thickness{6, 0, 0, 0});
    Grid::SetColumn(refresh, 2);
    toolbar.Children().Append(refresh);

    // Attached only after the initial SelectedIndex is set, so rebuilding the page never loops.
    sort_box.SelectionChanged([weak](IInspectable const& sender,
                                     SelectionChangedEventArgs const&) {
        auto self = weak.lock();
        if (!self || !self->alive_.load()) return;
        ComboBox box = sender.try_as<ComboBox>();
        if (!box) return;
        const int index = box.SelectedIndex();
        if (index < 0 || index == self->sort_index_) return;
        self->sort_index_ = std::clamp(index, 0, 2);
        self->page_ = 1;
        ui_post([weak]() {
            auto s = weak.lock();
            if (!s || !s->alive_.load() || s->phase_ == LoadPhase::Loading) return;
            s->load_();
        });
    });
    content.Children().Append(toolbar);

    if (!list_.items.empty()) {
        content.Children().Append(paragraph(
            "在线观看记录保存在站点账号中；删除后无法恢复，仅影响此处的在线记录。", 12.0, true));
    }

    if (list_.items.empty()) {
        Button again = button("重新加载", true, 13.0);
        on_click(again, [weak]() {
            if (auto self = weak.lock(); self && self->alive_.load()) self->load_();
        });
        Button browse = ghost_button("去首页看看", 13.0);
        on_click(browse, []() { host().navigate(Route::Home); });
        content.Children().Append(empty_panel_(
            L"\uE81C", "暂无在线观看记录",
            "在 Hanime1 观看过的影片会出现在这里，可按最新、最热或最早排序。", {again, browse}));
    } else {
        for (const auto& item : list_.items) content.Children().Append(video_card_(item, true));
        add_pagination_(content, page_, max_page_, false);
    }

    content_host_.Children().Append(scroll_for(content));
}

void LibraryPage::render_playlists_() {
    std::weak_ptr<LibraryPage> weak = weak_from_this();
    StackPanel content;
    content.Spacing(10);
    content.Margin(Thickness{kPageSideMargin, 8, kPageSideMargin, 36});
    content.MaxWidth(kContentMaxWidth);
    content.HorizontalAlignment(HorizontalAlignment::Stretch);

    Grid toolbar;
    ColumnDefinition left_col;
    left_col.Width(GridLength{1, GridUnitType::Star});
    ColumnDefinition right_col;
    right_col.Width(GridLength{0, GridUnitType::Auto});
    toolbar.ColumnDefinitions().Append(left_col);
    toolbar.ColumnDefinitions().Append(right_col);
    toolbar.Margin(Thickness{0, 6, 0, 0});
    toolbar.Children().Append(section_heading(
        "我的播放列表",
        playlists_.playlists.empty()
            ? std::string()
            : "本页 " + std::to_string(playlists_.playlists.size()) + " 个"));
    Button refresh = icon_button(L"\uE72C", L"刷新");
    on_click(refresh, [weak]() {
        if (auto self = weak.lock(); self && self->alive_.load()) self->load_();
    });
    Grid::SetColumn(refresh, 1);
    toolbar.Children().Append(refresh);
    content.Children().Append(toolbar);

    if (playlists_.playlists.empty()) {
        Button browse = button("去逛逛", true, 13.0);
        on_click(browse, []() { host().navigate(Route::Home); });
        Button again = button("重新加载", false, 13.0);
        on_click(again, [weak]() {
            if (auto self = weak.lock(); self && self->alive_.load()) self->load_();
        });
        content.Children().Append(empty_panel_(
            L"\uE8FD", "还没有播放列表",
            "在影片详情页把影片加入播放列表，或新建一个播放列表；创建后会显示在这里。",
            {browse, again}));
    } else {
        for (const auto& summary : playlists_.playlists)
            content.Children().Append(playlist_card_(summary));
        add_pagination_(content, page_, max_page_, false);
    }

    content_host_.Children().Append(scroll_for(content));
}

void LibraryPage::render_playlist_detail_() {
    std::weak_ptr<LibraryPage> weak = weak_from_this();
    StackPanel content;
    content.Spacing(10);
    content.Margin(Thickness{kPageSideMargin, 8, kPageSideMargin, 36});
    content.MaxWidth(kContentMaxWidth);
    content.HorizontalAlignment(HorizontalAlignment::Stretch);

    Grid top;
    ColumnDefinition back_col;
    back_col.Width(GridLength{0, GridUnitType::Auto});
    ColumnDefinition fill_col;
    fill_col.Width(GridLength{1, GridUnitType::Star});
    ColumnDefinition refresh_col;
    refresh_col.Width(GridLength{0, GridUnitType::Auto});
    top.ColumnDefinitions().Append(back_col);
    top.ColumnDefinitions().Append(fill_col);
    top.ColumnDefinitions().Append(refresh_col);
    top.Margin(Thickness{0, 2, 0, 0});
    Button back = button("← 返回播放列表", false, 13.0);
    back.Padding(Thickness{12, 6, 12, 6});
    on_click(back, [weak]() {
        auto self = weak.lock();
        if (!self || !self->alive_.load()) return;
        self->go_back_to_playlists_();
    });
    top.Children().Append(back);
    Button refresh = icon_button(L"\uE72C", L"刷新");
    on_click(refresh, [weak]() {
        if (auto self = weak.lock(); self && self->alive_.load()) self->load_();
    });
    Grid::SetColumn(refresh, 2);
    top.Children().Append(refresh);
    content.Children().Append(top);

    TextBlock detail_heading =
        heading(detail_title_.empty() ? "播放列表" : detail_title_, 24.0);
    detail_heading.Margin(Thickness{0, 4, 0, 0});
    content.Children().Append(detail_heading);
    if (detail_.description && !detail_.description->empty()) {
        content.Children().Append(paragraph(*detail_.description, 13.0, true));
    }
    content.Children().Append(section_heading(
        "列表中的视频",
        detail_.items.empty() ? std::string()
                              : "本页 " + std::to_string(detail_.items.size()) + " 个视频"));

    if (detail_.items.empty()) {
        Button browse = button("去逛逛", true, 13.0);
        on_click(browse, []() { host().navigate(Route::Home); });
        Button back_again = button("返回播放列表", false, 13.0);
        on_click(back_again, [weak]() {
            auto self = weak.lock();
            if (!self || !self->alive_.load()) return;
            self->go_back_to_playlists_();
        });
        content.Children().Append(empty_panel_(
            L"\uE8FD", "这个播放列表还是空的",
            "在影片详情页把影片加入该播放列表后再来看看。", {browse, back_again}));
    } else {
        for (const auto& item : detail_.items) content.Children().Append(video_card_(item, false));
        add_pagination_(content, detail_page_, detail_max_page_, true);
    }

    content_host_.Children().Append(scroll_for(content));
}

void LibraryPage::render_history_() {
    auto const pal = palette();
    std::weak_ptr<LibraryPage> weak = weak_from_this();
    StackPanel content;
    content.Spacing(10);
    content.Margin(Thickness{kPageSideMargin, 8, kPageSideMargin, 36});
    content.MaxWidth(kContentMaxWidth);
    content.HorizontalAlignment(HorizontalAlignment::Stretch);

    Grid toolbar;
    ColumnDefinition left_col;
    left_col.Width(GridLength{1, GridUnitType::Star});
    ColumnDefinition right_col;
    right_col.Width(GridLength{0, GridUnitType::Auto});
    toolbar.ColumnDefinitions().Append(left_col);
    toolbar.ColumnDefinitions().Append(right_col);

    toolbar.Margin(Thickness{0, 6, 0, 0});
    toolbar.Children().Append(section_heading(
        "本地观看记录",
        history_.empty() ? std::string() : "共 " + std::to_string(history_.size()) + " 条"));

    StackPanel tools;
    tools.Orientation(Orientation::Horizontal);
    tools.Spacing(6);
    tools.VerticalAlignment(VerticalAlignment::Center);

    Button refresh = icon_button(L"\uE72C", L"刷新");
    on_click(refresh, [weak]() {
        if (auto self = weak.lock(); self && self->alive_.load()) self->load_();
    });
    tools.Children().Append(refresh);

    if (!history_.empty()) {
        if (clear_armed_) {
            Button cancel = ghost_button("取消", 12.5);
            on_click(cancel, [weak]() {
                auto self = weak.lock();
                if (!self || !self->alive_.load()) return;
                self->clear_armed_ = false;
                self->render_();
            });
            tools.Children().Append(cancel);
            Button confirm = ghost_button("确认清空?", 12.5);
            confirm.Foreground(brush(pal.danger));
            confirm.BorderBrush(brush(pal.danger));
            on_click(confirm, [weak]() {
                auto self = weak.lock();
                if (self && self->alive_.load()) self->clear_local_history_();
            });
            tools.Children().Append(confirm);
        } else {
            Button clear = ghost_button("清空全部", 12.5);
            clear.Foreground(brush(pal.danger));
            on_click(clear, [weak]() {
                auto self = weak.lock();
                if (!self || !self->alive_.load() || self->mutating_) return;
                self->clear_armed_ = true;
                self->render_();
            });
            tools.Children().Append(clear);
        }
    }
    Grid::SetColumn(tools, 1);
    toolbar.Children().Append(tools);
    content.Children().Append(toolbar);

    if (history_.empty()) {
        Button browse = button("去首页看看", true, 13.0);
        on_click(browse, []() { host().navigate(Route::Home); });
        content.Children().Append(empty_panel_(
            L"\uE81C", "还没有本地观看记录",
            "开始播放影片后，观看进度会保存在这台电脑上，方便下次继续播放。", {browse}));
    } else {
        for (const auto& entry : history_) content.Children().Append(history_card_(entry));
        content.Children().Append(text("本地观看记录只保存在这台电脑上，不会同步到站点账号。", 12.0, false, true));
    }

    content_host_.Children().Append(scroll_for(content));
}

void LibraryPage::open_playlist_(const PlaylistSummary& summary) {
    if (!alive_.load()) return;
    detail_open_ = true;
    detail_code_ = summary.list_code;
    detail_title_ = summary.title;
    detail_page_ = 1;
    detail_max_page_ = 0;
    detail_ = MyListResult{};
    load_();
}

void LibraryPage::go_back_to_playlists_() {
    if (!alive_.load()) return;
    detail_open_ = false;
    clear_armed_ = false;
    load_();
}

void LibraryPage::delete_online_(const std::string& video_code) {
    if (!alive_.load() || mutating_) return;
    if (csrf_.empty()) {
        toast_("未找到登录令牌（CSRF），登录状态可能已过期，请重新登录后再删除在线观看记录");
        return;
    }
    if (video_code.empty()) {
        toast_("无法识别这条记录的视频代码，删除失败");
        return;
    }
    mutating_ = true;
    std::weak_ptr<LibraryPage> weak = weak_from_this();
    AppServices* svc = &services_();
    const std::string csrf = csrf_;
    std::thread([weak, svc, video_code, csrf]() {
        bool ok = false;
        std::string code, message;
        try {
            svc->delete_online_history(video_code, csrf);
            ok = true;
        } catch (const AppError& error) {
            code = error.code();
            message = error.message();
        } catch (const std::exception& error) {
            code = "internal";
            message = error.what();
        } catch (...) {
            code = "internal";
            message = "删除在线观看记录时发生未知错误。";
        }
        ui_post([weak, ok, code, message]() {
            auto self = weak.lock();
            if (!self || !self->alive_.load()) return;
            self->mutating_ = false;
            if (!ok) {
                self->on_mutation_error_(code, "删除失败：" + message);
                return;
            }
            self->load_();
            self->toast_("已删除这条在线观看记录");
        });
    }).detach();
}

void LibraryPage::delete_history_(const std::string& video_code) {
    if (!alive_.load() || mutating_ || video_code.empty()) return;
    mutating_ = true;
    std::weak_ptr<LibraryPage> weak = weak_from_this();
    AppServices* svc = &services_();
    std::thread([weak, svc, video_code]() {
        std::optional<std::vector<HistoryEntry>> entries;
        std::string code, message;
        try {
            entries = svc->remove_history(video_code);
        } catch (const AppError& error) {
            code = error.code();
            message = error.message();
        } catch (const std::exception& error) {
            code = "internal";
            message = error.what();
        } catch (...) {
            code = "internal";
            message = "删除本地观看记录时发生未知错误。";
        }
        ui_post([weak, entries = std::move(entries), code, message]() mutable {
            auto self = weak.lock();
            if (!self || !self->alive_.load()) return;
            self->mutating_ = false;
            if (!entries) {
                self->on_mutation_error_(code, "删除失败：" + message);
                return;
            }
            self->history_ = std::move(*entries);
            self->clear_armed_ = false;
            self->render_();
            self->toast_("已删除这条本地观看记录");
        });
    }).detach();
}

void LibraryPage::clear_local_history_() {
    if (!alive_.load() || mutating_) return;
    mutating_ = true;
    std::weak_ptr<LibraryPage> weak = weak_from_this();
    AppServices* svc = &services_();
    std::thread([weak, svc]() {
        std::optional<std::vector<HistoryEntry>> entries;
        std::string code, message;
        try {
            svc->clear_history();
            entries = svc->get_history();
        } catch (const AppError& error) {
            code = error.code();
            message = error.message();
        } catch (const std::exception& error) {
            code = "internal";
            message = error.what();
        } catch (...) {
            code = "internal";
            message = "清空本地观看记录时发生未知错误。";
        }
        ui_post([weak, entries = std::move(entries), code, message]() mutable {
            auto self = weak.lock();
            if (!self || !self->alive_.load()) return;
            self->mutating_ = false;
            if (!entries) {
                self->on_mutation_error_(code, "清空失败：" + message);
                return;
            }
            self->history_ = std::move(*entries);
            self->clear_armed_ = false;
            self->render_();
            self->toast_("本地观看记录已清空");
        });
    }).detach();
}

void LibraryPage::on_mutation_error_(const std::string& code, const std::string& message) {
    if (code == "auth") {
        error_code_ = code;
        error_message_ = message;
        phase_ = LoadPhase::AuthRequired;
        render_();
        toast_(message);
        return;
    }
    toast_(message.empty() ? std::string("操作失败，请稍后重试。") : message);
}

}  // namespace

std::shared_ptr<View> make_library_view(const std::string& tab) {
    return std::make_shared<LibraryPage>(tab);
}

}  // namespace hanime::ui
