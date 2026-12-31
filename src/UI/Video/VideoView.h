#pragma once

// VideoView state + behaviour declaration. The implementation is split across several
// translation units (page/shell, player, detail, content, account, comments) so a change to
// one concern only recompiles that unit.

#include "Ui.h"
#include "AppContext.h"
#include "hanime/Models.h"
#include "hanime/Error.h"
#include "hanime/Service.h"
#include "MediaInfoProbe.h"

#include <winrt/Windows.Media.Core.h>
#include <winrt/Windows.Media.Playback.h>
#include <winrt/Windows.ApplicationModel.DataTransfer.h>
#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.Controls.Primitives.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>
#include <winrt/Microsoft.UI.Xaml.Media.Imaging.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace hanime::ui {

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

class VideoView final : public View, public std::enable_shared_from_this<VideoView> {
public:
    explicit VideoView(const std::string& video_code);
    void Initialize();
    UIElement Root() override { return root_; }
    void OnNavigatedTo() override;
    void OnNavigatedFrom() override;

private:
    void build_shell_();
    void build_player_ui_();
    void ensure_timer_();
    void apply_layout_(double width);
    void apply_title_layout_(bool narrow, double available_width);
    void layout_related_(double main_width);
    void load_detail_();
    void on_detail_loaded_(HanimeVideo v, Settings st);
    void on_detail_error_(const std::string& message);
    void show_detail_loading_();
    void show_detail_error_(const std::string& message);
    void load_local_state_();
    void consider_resume_prompt_();
    void resume_choice_(int mode);
    void save_progress_now_(bool force);

    void setup_versions_();
    void populate_quality_box_();
    int choose_quality_(const std::vector<VideoSource>& sources) const;
    const std::vector<VideoSource>& current_sources_() const;
    void render_content_();

    void ensure_player_();
    void start_source_(bool keep_position);
    void retry_media_();
    void on_media_opened_();
    void on_media_failed_(const std::string& technical);
    void on_media_ended_();
    void show_media_loading_();
    void show_media_error_(const std::string& message);
    void hide_media_overlay_();
    void seek_to_(double seconds);
    double current_position_();
    double current_duration_();
    void on_version_changed_(int index);
    void on_quality_changed_(int index);

    // In-video chrome: presentation modes, transport, settings and context actions.
    bool is_immersive_() const;
    bool is_playing_() const;
    void update_player_chrome_visibility_();
    void track_player_popup_(winrt::Microsoft::UI::Xaml::Controls::Primitives::FlyoutBase const& popup);
    void update_immersive_ui_();
    void enter_theater_();
    void exit_theater_();
    void enter_fullscreen_();
    void exit_fullscreen_();
    void enter_compact_();
    void exit_compact_();
    void exit_current_mode_();
    void update_responsive_controls_(double width);
    void update_transport_ui_();
    void begin_progress_drag_();
    void finish_progress_drag_(bool commit_seek);
    void toggle_play_pause_();
    void toggle_mute_();
    void set_playback_rate_(double rate);
    void set_volume_(double value);
    void set_picture_mode_(int mode);
    void toggle_stats_();
    void update_stats_text_();
    void start_media_probe_(const std::string& url);
    void stop_media_probe_();
    void apply_media_probe_(uint64_t generation, video::MediaInfoReport report);
    void sync_speed_ui_();
    void sync_picture_ui_();
    void update_context_state_();
    void build_context_menu_();
    void build_settings_flyout_();
    void build_settings_menu_();
    void reload_video_();
    void copy_watch_url_();
    void copy_source_link_();
    std::string current_source_url_() const;
    void copy_to_clipboard_(const std::string& value, const std::string& done);
    void open_settings_flyout_();
    void take_screenshot_();

    UIElement build_actions_();
    UIElement build_controls_();
    UIElement build_title_();
    UIElement build_playlist_picker_();
    UIElement build_download_picker_();
    UIElement build_body_();
    UIElement build_side_();
    UIElement build_narrow_playlist_();
    void toggle_narrow_playlist_();
    UIElement build_info_();
    UIElement build_tags_();
    Grid build_related_();
    UIElement build_comments_();

    void toggle_subscribe_();
    void toggle_favorite_();
    void toggle_dislike_();
    void apply_rate_transition_(bool positive);
    void toggle_watch_later_();
    void update_action_ui_();
    void set_info_tab_(bool related);
    void layout_tags_(double available);
    void toggle_intro_();
    void update_picker_layout_();
    void toggle_playlist_picker_();
    void load_playlists_();
    void render_playlist_picker_();
    void toggle_download_picker_();
    void render_download_picker_();
    void start_download_(int source_index);
    void add_to_playlist_(const std::string& list_code, const std::string& title);
    void create_playlist_and_add_();
    std::string playlist_csrf_() const;

    void load_comments_(bool reset);
    void on_comments_loaded_(bool reset, CommentPage page);
    void on_comments_error_(bool reset, const std::string& code, const std::string& message);
    void render_comments_list_();
    UIElement make_comment_card_(const VideoComment& comment);
    UIElement make_reply_row_(const VideoComment& reply);
    UIElement make_comment_card_impl_(const VideoComment& comment, bool nested);
    void load_replies_(const std::string& key);
    void toggle_replies_(const std::string& key);
    void submit_comment_();
    void submit_reply_(const std::string& key);
    void toggle_reaction_(const std::string& key, bool positive);
    void update_reaction_ui_(const std::string& key);
    void on_comment_posted_(CommentPosted posted);
    void update_comment_counter_();
    void update_compose_state_();
    bool comments_logged_in_() const;
    std::string current_csrf_() const;
    std::string current_user_id_() const;
    const VideoComment* find_comment_(const std::string& key) const;
    std::string reply_parent_of_(const VideoComment& c) const;
    bool is_expanded_(const std::string& key) const;
    void toast_(const std::string& message);
    void login_prompt_(const std::string& message);

    std::string code_;
    HanimeVideo video_;
    bool video_loaded_ = false;
    bool detail_loading_ = false;
    std::string detail_error_;
    bool started_ = false;
    uint64_t detail_gen_ = 0;
    std::atomic<bool> alive_{true};

    bool remember_progress_ = true;
    std::string preferred_quality_ = "auto";
    double resume_seconds_ = 0.0;
    bool resume_decided_ = false;

    std::vector<VideoVersion> versions_;
    int version_index_ = 0;
    int quality_index_ = 0;
    bool suppress_version_ = false;
    bool suppress_quality_ = false;

    MediaPlayerElement player_element_{nullptr};
    MediaPlayer player_{nullptr};
    bool media_opened_once_ = false;
    bool media_ready_ = false;
    bool media_failed_ = false;
    double media_duration_secs_ = 0.0;
    double failure_position_ = 0.0;
    std::optional<double> pending_seek_;
    winrt::Microsoft::UI::Xaml::DispatcherTimer timer_{nullptr};
    int timer_ticks_ = 0;

    Border resume_prompt_{nullptr};
    TextBlock resume_text_{nullptr};

    Grid root_{nullptr};
    // page_layout_ is the scrolling content: its left column holds the player and comments,
    // while its right column only reserves the space for the docked series rail. The rail
    // itself lives in page_side_host_, a sibling of page_scroll_ overlaid on the right.
    // page_scroll_ therefore still spans the whole window and keeps its scrollbar at the far
    // right edge instead of running alongside the video title at the end of the left column.
    Grid page_layout_{nullptr};
    ColumnDefinition page_side_col_{nullptr};
    Grid page_side_host_{nullptr};
    ScrollViewer page_scroll_{nullptr};
    StackPanel page_panel_{nullptr};
    Border player_border_{nullptr};
    Grid media_overlay_{nullptr};
    StackPanel media_overlay_loading_{nullptr};
    StackPanel media_overlay_error_{nullptr};
    TextBlock media_error_text_{nullptr};
    Button media_retry_button_{nullptr};
    // The series rail fills the fixed right column: the header takes an Auto row and the episode
    // ScrollViewer a Star row, so a long list scrolls inside the rail, not with the page.
    Grid side_col_{nullptr};
    Border side_frame_{nullptr};
    ScrollViewer side_list_{nullptr};
    TextBlock version_label_{nullptr};
    ComboBox version_box_{nullptr};
    ComboBox quality_box_{nullptr};
    double player_height_ = 460.0;

    // Custom player chrome (kept as members so state survives retries and mode changes).
    Grid player_stage_{nullptr};
    Border video_click_catcher_{nullptr};
    Grid player_top_bar_{nullptr};
    TextBlock top_title_text_{nullptr};
    Button top_exit_button_{nullptr};
    Border player_bottom_bar_{nullptr};
    TextBlock time_text_{nullptr};
    Slider progress_slider_{nullptr};
    Button play_button_{nullptr};
    FontIcon play_icon_{nullptr};
    Button skip_back_button_{nullptr};
    Button skip_forward_button_{nullptr};
    Button speed_button_{nullptr};
    Button volume_button_{nullptr};
    FontIcon volume_icon_{nullptr};
    Slider volume_slider_{nullptr};
    Button settings_button_{nullptr};
    Button mini_button_{nullptr};
    Button theater_button_{nullptr};
    Button fullscreen_button_{nullptr};
    FontIcon fullscreen_icon_{nullptr};
    Flyout settings_flyout_{nullptr};
    Flyout volume_flyout_{nullptr};
    MenuFlyout settings_menu_{nullptr};
    MenuFlyoutItem settings_small_window_item_{nullptr};
    HyperlinkButton volume_mute_button_{nullptr};
    TextBlock volume_value_text_{nullptr};
    MenuFlyout speed_flyout_{nullptr};
    MenuFlyout context_menu_{nullptr};
    Border stats_backdrop_{nullptr};
    TextBlock stats_text_{nullptr};
    ToggleMenuFlyoutItem stats_menu_item_{nullptr};
    ToggleMenuFlyoutItem mute_menu_item_{nullptr};
    ComboBox settings_speed_box_{nullptr};
    ComboBox settings_picture_box_{nullptr};
    Slider settings_volume_slider_{nullptr};
    TextBlock settings_volume_label_{nullptr};
    CheckBox settings_stats_check_{nullptr};
    std::vector<ToggleMenuFlyoutItem> speed_menu_items_;
    std::vector<ToggleMenuFlyoutItem> context_speed_items_;
    std::vector<ToggleMenuFlyoutItem> context_picture_items_;
    bool suppress_volume_ = false;
    bool suppress_settings_volume_ = false;
    bool suppress_speed_ = false;
    bool suppress_picture_ = false;
    bool stats_visible_ = false;
    std::shared_ptr<video::MediaInfoProbe> media_probe_;
    uint64_t media_probe_generation_ = 0;
    bool media_probe_loading_ = false;
    video::MediaInfoReport media_probe_report_;
    std::string media_probe_error_;
    bool slider_dragging_ = false;
    bool suppress_progress_ = false;
    bool slider_resume_after_drag_ = false;
    std::optional<double> slider_seek_target_;
    std::chrono::steady_clock::time_point slider_seek_deadline_{};
    bool pointer_in_player_ = false;
    double playback_rate_ = 1.0;
    double volume_ = 0.8;
    bool muted_ = false;
    int picture_mode_ = 0;
    winrt::Microsoft::UI::Xaml::DispatcherTimer tap_timer_{nullptr};
    bool player_in_root_ = false;
    bool theater_mode_ = false;
    bool fullscreen_mode_ = false;
    bool compact_mode_ = false;
    bool theater_before_fullscreen_ = false;
    bool fullscreen_before_compact_ = false;
    bool theater_before_compact_ = false;
    StackPanel player_section_{nullptr};

    Button subscribe_button_{nullptr};
    TextBlock subscribe_label_{nullptr};
    bool subscribe_busy_ = false;
    Button favorite_button_{nullptr};
    PathIcon favorite_icon_{nullptr};
    TextBlock favorite_label_{nullptr};
    Button dislike_button_{nullptr};
    PathIcon dislike_icon_{nullptr};
    TextBlock dislike_label_{nullptr};
    Button watch_button_{nullptr};
    FontIcon watch_icon_{nullptr};
    TextBlock watch_label_{nullptr};
    Button playlist_button_{nullptr};
    FontIcon playlist_icon_{nullptr};
    TextBlock playlist_label_{nullptr};
    Button download_button_{nullptr};
    FontIcon download_icon_{nullptr};
    TextBlock download_label_{nullptr};
    bool favorite_busy_ = false;
    bool dislike_busy_ = false;
    bool watch_busy_ = false;
    bool playlist_busy_ = false;
    StackPanel picker_host_{nullptr};
    Border playlist_picker_{nullptr};
    StackPanel playlist_picker_body_{nullptr};
    Border download_picker_{nullptr};
    StackPanel download_picker_body_{nullptr};
    TextBox new_playlist_box_{nullptr};
    bool playlists_loaded_ = false;
    bool playlists_loading_ = false;
    std::string playlists_error_;
    PlaylistsResult playlists_{};
    std::string pending_created_title_;

    // Work-info block (formerly split between the title header, the side "作品信息" card and
    // the separate "作品介绍" section).
    TextBlock intro_body_{nullptr};
    std::string intro_original_;
    bool intro_expanded_ = false;
    Grid tags_grid_{nullptr};
    std::vector<std::pair<Button, double>> tag_chips_;

    // Title/author header. On the wide layout the avatar, uploader names, subscribe button and
    // the remaining actions share one row; in the narrow layout the subscribe button stays on
    // the right edge of the first row and the remaining actions drop to a second row.
    Grid author_row_{nullptr};
    StackPanel author_names_{nullptr};
    FrameworkElement author_actions_{nullptr};

    // Collapsible series list shown below the tags while the docked rail is hidden.
    Border narrow_playlist_panel_{nullptr};
    StackPanel narrow_playlist_body_{nullptr};
    FontIcon narrow_playlist_chevron_{nullptr};
    bool narrow_playlist_expanded_ = true;

    // Main-column tabs: comments (default) and related recommendations.
    Button comments_tab_button_{nullptr};
    Button related_tab_button_{nullptr};
    StackPanel comments_panel_{nullptr};
    Grid related_panel_{nullptr};
    std::vector<Button> related_cards_;
    bool related_simplified_ = false;
    bool related_tab_active_ = false;
    bool has_side_panel_ = false;

    StackPanel comments_list_{nullptr};
    TextBlock comments_count_label_{nullptr};
    TextBox comment_box_{nullptr};
    TextBlock comment_counter_{nullptr};
    Button post_button_{nullptr};
    TextBlock compose_hint_{nullptr};
    Button compose_login_button_{nullptr};
    std::vector<VideoComment> comments_;
    bool comments_loaded_ = false;
    bool comments_loading_ = false;
    bool comments_has_more_ = false;
    std::optional<uint32_t> comments_next_offset_;
    std::optional<uint32_t> comments_total_;
    std::string comments_error_;
    std::string comments_auth_code_;
    std::string comments_more_error_;
    uint64_t comments_gen_ = 0;
    std::string comment_csrf_;
    std::string comment_user_id_;
    std::unordered_map<std::string, CommentReaction> reactions_;
    std::unordered_map<std::string, uint64_t> reaction_token_;
    std::unordered_set<std::string> reaction_busy_;
    // Like/dislike buttons of the currently rendered comment cards, keyed by comment key.
    // Lets a reaction update only the affected card instead of rebuilding the whole list.
    std::unordered_map<std::string,
                       std::pair<winrt::Microsoft::UI::Xaml::Controls::Button,
                                 winrt::Microsoft::UI::Xaml::Controls::Button>>
        reaction_buttons_;
    uint64_t reaction_seq_ = 0;
    std::unordered_map<std::string, std::vector<VideoComment>> replies_cache_;
    std::unordered_map<std::string, std::string> replies_error_;
    std::unordered_set<std::string> expanded_;
    std::unordered_set<std::string> replies_loading_;
    std::unordered_map<std::string, std::string> reply_drafts_;
    std::unordered_set<std::string> reply_sending_;
    bool posting_comment_ = false;
};

}  // namespace hanime::ui
