// Settings page. Built programmatically with C++/WinRT; every blocking service call runs on a
// detached worker thread and its result is delivered back through ui_post + a weak_ptr guard.
#include "pch.h"
#include "Views.h"
#include "AppContext.h"
#include "Ui.h"
#include "hanime/Error.h"
#include "hanime/Service.h"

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
TextBlock paragraph(std::string value, double size = 13.0, bool muted = true, bool bold = false) {
    TextBlock block = text(std::move(value), size, bold, muted);
    block.TextWrapping(TextWrapping::Wrap);
    block.VerticalAlignment(VerticalAlignment::Center);
    return block;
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
// Shared Fluent-ish metrics for the Settings page.
constexpr double kSettingsMaxWidth = 920.0;
constexpr double kPageSideMargin = 32.0;
// Settings group heading: a small accent glyph followed by a 15 SemiBold label.
StackPanel group_heading(const std::wstring& glyph, const std::string& title) {
    auto const pal = palette();
    StackPanel row;
    row.Orientation(Orientation::Horizontal);
    row.Spacing(8);
    row.Margin(Thickness{2, 20, 0, 8});
    FontIcon ic = icon(glyph, 14.0, false);
    ic.Foreground(brush(pal.accent));
    ic.VerticalAlignment(VerticalAlignment::Center);
    row.Children().Append(ic);
    row.Children().Append(text(title, 15.0, true, false));
    return row;
}
// Leading icon tile + title/description column. The text column is Star so long descriptions
// wrap instead of pushing a trailing control out of the window.
Grid setting_title_row(const std::wstring& glyph, const std::string& title,
                       const std::string& description) {
    auto const pal = palette();
    Grid row;
    StackPanel texts;
    texts.Spacing(3);
    texts.VerticalAlignment(VerticalAlignment::Center);
    texts.Margin(Thickness{0, 0, 0, 0});
    texts.Children().Append(text(title, 14.5, true, false));

    TextBlock hint = paragraph(description, 12.5, true);
    hint.TextAlignment(TextAlignment::Left);
    hint.HorizontalAlignment(HorizontalAlignment::Stretch);
    hint.Margin(Thickness{0});


    texts.Children().Append(hint);
    Grid::SetColumn(texts, 1);
    row.Children().Append(texts);
    return row;
}
// Fluent SettingsCard-style surface row: title + description on the left, control on the right.
Border settings_row(const std::wstring& glyph, const std::string& title,
                    const std::string& description, FrameworkElement control) {
    Grid row;
    ColumnDefinition text_col;
    text_col.Width(GridLength{1, GridUnitType::Star});
    ColumnDefinition control_col;
    control_col.Width(GridLength{0, GridUnitType::Auto});
    row.ColumnDefinitions().Append(text_col);
    row.ColumnDefinitions().Append(control_col);
    row.Children().Append(setting_title_row(glyph, title, description));

    control.VerticalAlignment(VerticalAlignment::Center);
    control.Margin(Thickness{16, 0, 0, 0});
    Grid::SetColumn(control, 1);
    row.Children().Append(control);
    return card(row, 10, 16);
}
// ---------------------------------------------------------------------------------------------
// Settings view
// ---------------------------------------------------------------------------------------------

class SettingPage final : public View, public std::enable_shared_from_this<SettingPage> {
public:
    SettingPage();
    UIElement Root() override { return root_; }
    void OnNavigatedTo() override;
    void OnNavigatedFrom() override;

private:
    enum class StatusKind { Neutral, Success, Error };

    void load_();
    void show_loading_();
    void show_error_(const std::string& message);
    void build_form_();
    void save_();
    void on_saved_(const Settings& saved);
    void on_save_failed_(const std::string& code, const std::string& message);
    void apply_defaults_();
    void set_status_(const std::string& message, StatusKind kind);
    int theme_index_(const std::string& theme) const;
    int quality_index_(const std::string& quality) const;
    AppServices& services_() { return host().services(); }

    Grid root_{nullptr};
    Grid body_host_{nullptr};
    TextBox base_url_box_{nullptr};
    ComboBox theme_box_{nullptr};
    ToggleSwitch nav_auto_hide_switch_{nullptr};
    ToggleSwitch remember_switch_{nullptr};
    ComboBox quality_box_{nullptr};
    Button save_button_{nullptr};
    TextBlock status_text_{nullptr};

    std::vector<std::string> quality_values_;
    Settings loaded_{};
    std::string data_dir_;
    std::string current_base_;

    uint64_t load_seq_ = 0;
    uint64_t save_seq_ = 0;
    bool form_ready_ = false;
    bool saving_ = false;
    std::atomic<bool> alive_{true};
};

SettingPage::SettingPage() {
    // The root stays transparent so the window's Mica backdrop shows through, matching the
    // Home and Search pages; only the cards and controls paint their own surfaces.
    root_ = Grid{};
    RowDefinition header_row;
    header_row.Height(GridLength{0, GridUnitType::Auto});
    RowDefinition body_row;
    body_row.Height(GridLength{1, GridUnitType::Star});
    root_.RowDefinitions().Append(header_row);
    root_.RowDefinitions().Append(body_row);

    Grid frame;
    frame.Margin(Thickness{kPageSideMargin, 28, kPageSideMargin, 14});
    frame.MaxWidth(kSettingsMaxWidth);
    frame.HorizontalAlignment(HorizontalAlignment::Stretch);

    StackPanel header;
    header.Spacing(4);
    header.VerticalAlignment(VerticalAlignment::Center);
    header.Margin(Thickness{0, 0, 0, 0});
    header.Children().Append(heading("设置", 30.0));
    header.Children().Append(paragraph("站点、主题与播放偏好。修改后点击「保存设置」生效。", 13.0, true));
    Grid::SetColumn(header, 0);
    frame.Children().Append(header);
    root_.Children().Append(frame);

    body_host_ = Grid{};
    body_host_.HorizontalAlignment(HorizontalAlignment::Stretch);
    body_host_.VerticalAlignment(VerticalAlignment::Stretch);
    Grid::SetRow(body_host_, 1);
    root_.Children().Append(body_host_);
}

void SettingPage::OnNavigatedTo() {
    alive_.store(true);
    load_();
}

void SettingPage::OnNavigatedFrom() {
    alive_.store(false);
    ++load_seq_;
    ++save_seq_;
}

void SettingPage::show_loading_() {
    body_host_.Children().Clear();
    StackPanel panel;
    panel.HorizontalAlignment(HorizontalAlignment::Center);
    panel.VerticalAlignment(VerticalAlignment::Center);
    panel.Spacing(12);
    ProgressRing ring = spinner(32.0);
    ring.HorizontalAlignment(HorizontalAlignment::Center);
    panel.Children().Append(ring);
    TextBlock label = text("正在读取设置…", 13.5, false, true);
    label.HorizontalAlignment(HorizontalAlignment::Center);
    panel.Children().Append(label);
    body_host_.Children().Append(panel);
}

void SettingPage::show_error_(const std::string& message) {
    body_host_.Children().Clear();
    StackPanel panel = empty_state(L"\uE783", "无法读取设置",
                                   message.empty() ? "读取设置时出错，请稍后重试。" : message);
    panel.Margin(Thickness{24, 24, 24, 24});
    std::weak_ptr<SettingPage> weak = weak_from_this();
    Button retry = button("重试", true, 13.5);
    on_click(retry, [weak]() {
        if (auto self = weak.lock(); self && self->alive_.load()) self->load_();
    });
    panel.Children().Append(buttons_row({retry}));
    body_host_.Children().Append(panel);
}

void SettingPage::load_() {
    if (!alive_.load()) return;
    const uint64_t seq = ++load_seq_;
    form_ready_ = false;
    saving_ = false;
    show_loading_();

    std::weak_ptr<SettingPage> weak = weak_from_this();
    AppServices* svc = &services_();
    std::thread([weak, seq, svc]() {
        std::optional<Settings> value;
        std::string data_dir, base_url, code, message;
        try {
            value = svc->get_settings();
            data_dir = svc->data_dir();
            base_url = svc->base_url();
        } catch (const AppError& error) {
            code = error.code();
            message = error.message();
        } catch (const std::exception& error) {
            code = "internal";
            message = error.what();
        } catch (...) {
            code = "internal";
            message = "读取设置时发生未知错误。";
        }
        ui_post([weak, seq, value = std::move(value), data_dir = std::move(data_dir),
                 base_url = std::move(base_url), code = std::move(code),
                 message = std::move(message)]() mutable {
            auto self = weak.lock();
            if (!self || !self->alive_.load() || seq != self->load_seq_) return;
            if (!value) {
                self->show_error_(message);
                return;
            }
            self->loaded_ = std::move(*value);
            self->data_dir_ = std::move(data_dir);
            self->current_base_ = std::move(base_url);
            self->build_form_();
        });
    }).detach();
}

int SettingPage::theme_index_(const std::string& theme) const {
    if (theme == "light") return 1;
    if (theme == "dark") return 2;
    return 0;
}

int SettingPage::quality_index_(const std::string& quality) const {
    for (size_t i = 0; i < quality_values_.size(); ++i) {
        if (quality_values_[i] == quality) return static_cast<int>(i);
    }
    return -1;
}

void SettingPage::set_status_(const std::string& message, StatusKind kind) {
    if (!status_text_) return;
    status_text_.Text(hs(message));
    const auto pal = palette();
    status_text_.Foreground(brush(kind == StatusKind::Error
                                      ? pal.danger
                                      : kind == StatusKind::Success ? pal.success : pal.text_muted));
    status_text_.Visibility(Visibility::Visible);
}

void SettingPage::build_form_() {
    if (!body_host_) return;
    body_host_.Children().Clear();
    auto const pal = palette();
    std::weak_ptr<SettingPage> weak = weak_from_this();

    StackPanel content;
    content.Spacing(0);
    content.Margin(Thickness{kPageSideMargin, 8, kPageSideMargin, 36});
    content.HorizontalAlignment(HorizontalAlignment::Stretch);
    content.MaxWidth(kSettingsMaxWidth);

    // --- site address ---------------------------------------------------------------------
    content.Children().Append(group_heading(L"\uE774", "站点"));
    StackPanel site;
    base_url_box_ = TextBox{};
    base_url_box_.FontSize(14);
    base_url_box_.PlaceholderText(hs("https://hanime1.me"));
    base_url_box_.Text(hs(loaded_.base_url));
    base_url_box_.HorizontalAlignment(HorizontalAlignment::Stretch);
    base_url_box_.Margin(Thickness{0, 14, 0, 0});
    site.Children().Append(setting_title_row(
        L"\uE774", "站点地址",
        "可填写域名或完整网址，保存时会自动补全 https:// 并去除末尾的斜杠。切换站点后会退出当前登录状态，需要重新登录。"));
    site.Children().Append(base_url_box_);
    content.Children().Append(card(site, 10, 16));

    // --- theme / remember progress --------------------------------------------------------
    theme_box_ = ComboBox{};
    theme_box_.Width(170);
    theme_box_.FontSize(14);
    theme_box_.Items().Append(winrt::box_value(hs("跟随系统")));
    theme_box_.Items().Append(winrt::box_value(hs("浅色")));
    theme_box_.Items().Append(winrt::box_value(hs("深色")));
    theme_box_.SelectedIndex(theme_index_(loaded_.theme));

    remember_switch_ = ToggleSwitch{};
    remember_switch_.OnContent(winrt::box_value(hs("开启")));
    remember_switch_.OffContent(winrt::box_value(hs("关闭")));
    remember_switch_.IsOn(loaded_.remember_progress);

    nav_auto_hide_switch_ = ToggleSwitch{};
    nav_auto_hide_switch_.OnContent(winrt::box_value(hs("开启")));
    nav_auto_hide_switch_.OffContent(winrt::box_value(hs("关闭")));
    nav_auto_hide_switch_.IsOn(loaded_.nav_auto_hide);

    // --- preferred quality ----------------------------------------------------------------
    quality_values_ = {"auto", "4K", "1080P", "720P", "480P"};
    std::vector<std::string> quality_labels = {"自动（推荐）", "4K", "1080P", "720P", "480P"};
    if (quality_index_(loaded_.preferred_quality) < 0 && !loaded_.preferred_quality.empty()) {
        // Preserve a value written by an older/newer build instead of silently replacing it.
        quality_values_.push_back(loaded_.preferred_quality);
        quality_labels.push_back(loaded_.preferred_quality + "（当前）");
    }
    quality_box_ = ComboBox{};
    quality_box_.Width(170);
    quality_box_.FontSize(14);
    for (const auto& label : quality_labels)
        quality_box_.Items().Append(winrt::box_value(hs(label)));
    {
        const int index = quality_index_(loaded_.preferred_quality);
        quality_box_.SelectedIndex(index >= 0 ? index : 0);
    }

    // --- appearance -----------------------------------------------------------------------
    content.Children().Append(group_heading(L"\uE790", "外观"));
    StackPanel appearance;
    appearance.Spacing(8);
    appearance.Children().Append(settings_row(
        L"\uE790", "主题",
        "切换应用配色。选择「跟随系统」时，将跟随 Windows 的浅色 / 深色设置。",
        theme_box_));
    appearance.Children().Append(settings_row(
        L"\uE700", "导航栏自动隐藏",
        "开启后，导航栏默认收起，点击标题栏按钮时以浮层展开，选择页面后自动收起。关闭后，导航栏固定在左侧；"
        "点击标题栏按钮可在展开与仅显示图标的折叠状态之间切换，并记住该状态。",
        nav_auto_hide_switch_));

    content.Children().Append(appearance);

    // --- playback -------------------------------------------------------------------------
    content.Children().Append(group_heading(L"\uE714", "播放"));
    StackPanel playback;
    playback.Spacing(8);
        appearance.Children().Append(settings_row(
        L"\uE81C", "记住播放进度",
        "开启后，播放器会自动从上次观看的位置继续播放；关闭后每次都从头开始。",
        remember_switch_));
    playback.Children().Append(settings_row(
        L"\uE714", "默认清晰度",
        "播放时优先选择的清晰度，实际可选清晰度取决于影片提供的版本。",
        quality_box_));
    content.Children().Append(playback);

    // --- actions --------------------------------------------------------------------------
    StackPanel actions;
    actions.Orientation(Orientation::Horizontal);
    actions.Spacing(10);
    actions.Margin(Thickness{0, 22, 0, 0});
    save_button_ = button("保存设置", true, 14.0);
    save_button_.MinWidth(120);
    on_click(save_button_, [weak]() {
        if (auto self = weak.lock(); self && self->alive_.load()) self->save_();
    });
    actions.Children().Append(save_button_);

    Button reset = button("恢复默认", false, 14.0);
    on_click(reset, [weak]() {
        if (auto self = weak.lock(); self && self->alive_.load()) self->apply_defaults_();
    });
    actions.Children().Append(reset);
    content.Children().Append(actions);

    status_text_ = paragraph("", 13.0, true);
    status_text_.Margin(Thickness{2, 10, 0, 0});
    status_text_.Visibility(Visibility::Visible);
    content.Children().Append(status_text_);

    // --- about / data location ------------------------------------------------------------
    content.Children().Append(group_heading(L"\uE946", "关于与数据"));
    StackPanel about;
    about.Spacing(8);

    auto info_row = [&](const std::string& label, const std::string& value,
                        bool selectable) -> Grid {
        Grid row;
        ColumnDefinition label_col;
        label_col.Width(GridLength{84, GridUnitType::Pixel});
        ColumnDefinition value_col;
        value_col.Width(GridLength{1, GridUnitType::Star});
        row.ColumnDefinitions().Append(label_col);
        row.ColumnDefinitions().Append(value_col);
        TextBlock label_block = text(label, 12.5, false, true);
        label_block.VerticalAlignment(VerticalAlignment::Top);
        label_block.Margin(Thickness{0, 1, 0, 0});
        row.Children().Append(label_block);
        TextBlock value_block = text(value, 12.5, false, false);
        value_block.TextWrapping(TextWrapping::Wrap);
        value_block.VerticalAlignment(VerticalAlignment::Top);
        value_block.IsTextSelectionEnabled(selectable);
        Grid::SetColumn(value_block, 1);
        row.Children().Append(value_block);
        return row;
    };

    about.Children().Append(info_row("数据目录", data_dir_, true));
    about.Children().Append(info_row("当前站点", current_base_, true));
    about.Children().Append(info_row("应用版本", "Han1me Viewer · WinUI 3（C++/WinRT 原生版）", false));
    TextBlock footnote = paragraph(
        "设置、Cookie、本地观看记录均保存在数据目录中。删除数据目录可重置全部本地数据；应用运行期间请勿手动修改这些文件。",
        12.5, true);
    footnote.Margin(Thickness{0, 6, 0, 0});
    about.Children().Append(footnote);
    content.Children().Append(card(about, 10, 16));

    // Keep the status text below the action row visually attached to the buttons.
    body_host_.Children().Append(scroll_for(content));
    form_ready_ = true;
}

void SettingPage::save_() {
    if (!alive_.load() || saving_ || !form_ready_ || !base_url_box_ || !theme_box_ ||
        !remember_switch_ || !quality_box_ || !nav_auto_hide_switch_)
        return;

    int theme_index = theme_box_.SelectedIndex();
    if (theme_index < 0 || theme_index > 2) theme_index = 0;
    const int q_index = quality_box_.SelectedIndex();

    Settings next;
    next.base_url = us(base_url_box_.Text());
    next.theme = theme_index == 1 ? "light" : theme_index == 2 ? "dark" : "system";
    next.remember_progress = remember_switch_.IsOn();
    next.nav_auto_hide = nav_auto_hide_switch_.IsOn();
    next.nav_collapsed = loaded_.nav_collapsed;
    next.preferred_quality =
        (q_index >= 0 && q_index < static_cast<int>(quality_values_.size()))
            ? quality_values_[static_cast<size_t>(q_index)]
            : "auto";

    saving_ = true;
    const uint64_t seq = ++save_seq_;
    save_button_.IsEnabled(false);
    save_button_.Content(winrt::box_value(hs("保存中…")));
    set_status_("正在保存设置…", StatusKind::Neutral);

    std::weak_ptr<SettingPage> weak = weak_from_this();
    AppServices* svc = &services_();
    std::thread([weak, seq, svc, next]() {
        std::optional<Settings> saved;
        std::string code, message;
        try {
            saved = svc->save_settings(next);
        } catch (const AppError& error) {
            code = error.code();
            message = error.message();
        } catch (const std::exception& error) {
            code = "internal";
            message = error.what();
        } catch (...) {
            code = "internal";
            message = "保存设置时发生未知错误。";
        }
        ui_post([weak, seq, saved = std::move(saved), code = std::move(code),
                 message = std::move(message)]() mutable {
            auto self = weak.lock();
            if (!self || !self->alive_.load() || seq != self->save_seq_) return;
            if (saved) {
                self->on_saved_(*saved);
            } else {
                self->on_save_failed_(code, message);
            }
        });
    }).detach();
}

void SettingPage::on_saved_(const Settings& saved) {
    saving_ = false;
    loaded_ = saved;
    current_base_ = saved.base_url;

    // Reflect normalized values (e.g. the base URL gained https:// and lost its trailing slash).
    if (base_url_box_) base_url_box_.Text(hs(saved.base_url));
    if (theme_box_) theme_box_.SelectedIndex(theme_index_(saved.theme));
    if (nav_auto_hide_switch_) nav_auto_hide_switch_.IsOn(saved.nav_auto_hide);
    if (remember_switch_) remember_switch_.IsOn(saved.remember_progress);
    if (quality_box_) {
        const int index = quality_index_(saved.preferred_quality);
        if (index >= 0) quality_box_.SelectedIndex(index);
    }
    if (save_button_) {
        save_button_.IsEnabled(true);
        save_button_.Content(winrt::box_value(hs("保存设置")));
    }
    set_status_("设置已保存。", StatusKind::Success);

    // The service already persisted the settings. Apply the new theme preference in place
    // (persist=false avoids a second write); this view stays mounted, so nothing is reloaded.
    const std::string theme = saved.theme;
    host().set_theme(theme, false);
    host().apply_navigation_settings(saved.nav_auto_hide, saved.nav_collapsed);
    host().show_toast(L"设置已保存");
}

void SettingPage::on_save_failed_(const std::string& code, const std::string& message) {
    saving_ = false;
    const std::string detail =
        message.empty() ? std::string("保存设置时发生未知错误。") : message;
    if (save_button_) {
        save_button_.IsEnabled(true);
        save_button_.Content(winrt::box_value(hs("保存设置")));
    }
    set_status_("保存失败：" + detail, StatusKind::Error);
    if (code == "invalid" && base_url_box_ && detail.find("站点地址") != std::string::npos) {
        try {
            base_url_box_.Focus(FocusState::Programmatic);
        } catch (...) {
        }
    }
    try {
        host().show_toast(wstr("保存失败：" + detail));
    } catch (...) {
    }
}

void SettingPage::apply_defaults_() {
    if (!alive_.load() || !form_ready_ || saving_) return;
    if (base_url_box_) base_url_box_.Text(hs(kDefaultBaseUrl));
    if (theme_box_) theme_box_.SelectedIndex(0);
    if (nav_auto_hide_switch_) nav_auto_hide_switch_.IsOn(true);
    if (remember_switch_) remember_switch_.IsOn(true);
    if (quality_box_) {
        const int index = quality_index_("auto");
        quality_box_.SelectedIndex(index >= 0 ? index : 0);
    }
    set_status_("已填入默认设置，点击「保存设置」后生效。", StatusKind::Neutral);
}

}  // namespace

std::shared_ptr<View> make_settings_view() { return std::make_shared<SettingPage>(); }

}  // namespace hanime::ui
