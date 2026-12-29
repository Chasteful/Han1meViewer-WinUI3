#pragma once
// Data contracts ported from the reference Rust `models.rs`.
// Camel-case JSON names mirror the Tauri command payloads.
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace hanime {

inline constexpr const char* kDefaultBaseUrl = "https://hanime1.me";
inline constexpr const char* kDefaultUserAgent =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) "
    "Chrome/159.0.0.0 Safari/537.36 Edg/159.0.0.0";

// Process-wide User-Agent shared by the curl clients (business HTTP client, media proxy,
// media probe and downloader). It starts as kDefaultUserAgent and is updated to the WebView2
// runtime's User-Agent once a Cloudflare challenge is solved, so that cf_clearance is sent
// with the same UA that obtained it.
std::string user_agent_string();
void set_process_user_agent(std::string user_agent);

struct HanimeInfo {
    std::string title;
    std::string cover_url;
    std::string video_code;
    std::optional<std::string> duration;
    std::optional<std::string> views;
    std::optional<std::string> upload_time;
    std::optional<std::string> genre;
    std::optional<std::string> current_artist;
    std::optional<std::string> reviews;
    // Positive rating shared by the site's card overlay, e.g. "99%" (thumb_up stat).
    std::optional<std::string> like_rate;
    std::optional<std::string> playlist_item_id;
    int item_type = 0;  // 0 = normal card, 1 = simplified
    bool is_playing = false;
};

struct Banner {
    std::string title;
    std::optional<std::string> description;
    std::string pic_url;
    std::optional<std::string> video_code;
};

struct HomePage {
    std::optional<std::string> csrf_token;
    std::optional<std::string> username;
    std::optional<std::string> avatar_url;
    std::optional<std::string> user_id;
    std::optional<Banner> banner;
    std::vector<HanimeInfo> latest_hanime;
    std::vector<HanimeInfo> latest_release;
    std::vector<HanimeInfo> ecchi_anime;
    std::vector<HanimeInfo> short_episode_anime;
    std::vector<HanimeInfo> two_point_five_d_anime;
    std::vector<HanimeInfo> three_dcg;
    std::vector<HanimeInfo> motion_anime;
    std::vector<HanimeInfo> two_d_anime;
    std::vector<HanimeInfo> ai_generated;
    std::vector<HanimeInfo> mmd;
    std::vector<HanimeInfo> cosplay;
    std::vector<HanimeInfo> watching_now;
    std::vector<HanimeInfo> new_anime_trailer;
};

struct VideoSource {
    std::string quality;
    std::string link;
    std::optional<std::string> subtype;
};

struct VideoVersion {
    std::string key;
    std::string title;
    std::optional<std::string> duration_text;
    std::vector<VideoSource> video_urls;
};

struct MyListInfo {
    std::string code;
    std::string title;
    bool is_selected = false;
};

struct MyListState {
    bool is_watch_later = false;
    std::vector<MyListInfo> my_list_info;
};

struct Playlist {
    std::optional<std::string> playlist_name;
    // Label shown before the title link on the site, e.g. "系列" (a series) or "社团" (uploader).
    std::optional<std::string> title_label;
    // Code from the title link's `?list=...` query, used to open the playlist page.
    std::optional<std::string> list_code;
    std::vector<HanimeInfo> video;
};

struct Artist {
    std::string name;
    std::optional<std::string> avatar_url;
    std::optional<std::string> genre;
    // Numeric id of the uploader's homepage (`/user/<id>`), when the avatar links to one.
    std::optional<std::string> user_id;
    // Hidden fields of `#video-subscribe-form` (present only on signed-in uploader pages).
    std::optional<std::string> subscribe_user_id;
    std::optional<std::string> subscribe_artist_id;
    bool is_subscribed = false;
};

struct HanimeVideo {
    std::string title;
    std::string cover_url;
    std::optional<std::string> chinese_title;
    std::optional<std::string> introduction;
    std::optional<std::string> upload_time;
    std::optional<std::string> views;
    std::vector<VideoSource> video_urls;
    std::vector<std::string> tags;
    MyListState my_list;
    std::optional<Playlist> playlist;
    std::vector<HanimeInfo> related_hanimes;
    std::optional<Artist> artist;
    std::optional<int64_t> fav_times;
    bool is_fav = false;
    std::optional<int64_t> unlikes_count;
    bool is_unlike = false;
    // Rating summary read from the like button label (e.g. "98% (3627)"); shown in the pill.
    std::optional<int> like_percent;
    std::optional<int64_t> like_total;
    std::optional<std::string> csrf_token;
    std::optional<std::string> current_user_id;
    std::optional<std::string> original_comic;
    std::optional<int64_t> comment_count;
    std::vector<VideoVersion> versions;
    std::optional<std::string> current_version_key;
};

struct SearchParams {
    uint32_t page = 1;
    std::optional<std::string> query;
    std::optional<std::string> genre;
    std::optional<std::string> sort;
    bool broad = false;
    std::optional<std::string> date;
    std::optional<std::string> duration;
    std::vector<std::string> tags;
    std::vector<std::string> brands;
};

struct SearchResult {
    std::vector<HanimeInfo> items;
    uint32_t total_pages = 0;
    uint32_t page = 0;
};

// One creator in the site's artist search grid (`/search?type=artist`).
struct ArtistSearchItem {
    std::string name;
    // Square overlay artwork shown on top of the default card background.
    std::optional<std::string> avatar_url;
    // Display caption exactly as served by the site, e.g. "47890 部影片".
    std::optional<std::string> video_count;
    // Canonical value of the card's `query` link, used to open that artist's videos.
    std::string query;
};

struct ArtistSearchResult {
    std::vector<ArtistSearchItem> items;
    uint32_t total_pages = 0;
    uint32_t page = 0;
};

struct MyListResult {
    std::vector<HanimeInfo> items;
    std::optional<std::string> description;
    std::optional<std::string> csrf_token;
    uint32_t max_page = 0;
};

struct PlaylistSummary {
    std::string list_code;
    std::string title;
    int64_t total = 0;
    std::optional<std::string> cover_url;
    std::optional<std::string> current_artist;
    std::optional<std::string> upload_time;
};

struct PlaylistsResult {
    std::vector<PlaylistSummary> playlists;
    std::optional<std::string> csrf_token;
    uint32_t max_page = 0;
};

struct UserAccount {
    std::optional<std::string> csrf_token;
    std::string avatar_url;
    std::string username;
    std::string email;
    std::string user_id;
    std::optional<std::string> joined_label;
    int64_t subscriber_count = 0;
    int64_t video_count = 0;
    bool email_editable = false;
};

enum class UserSection { Home, Videos, Playlists, Histories, Favorites, Likes, Comments };
enum class UserSort { Latest, Popular, Oldest };
enum class UserFilter { Video, Comment, Reply, All };

// One entry in a user's 评论与回复 (or liked comments/replies) activity list.
struct UserActivityItem {
    std::string video_code;
    std::string cover_url;
    std::string label;       // "视频 • title" or "评论 • parent text"
    std::string content;     // the comment / reply itself
    std::string likes_text;
    std::string time_text;
    std::string target_url;
    bool is_reply = false;
};

// Public uploader homepage (`/user/<id>` and its 视频 / 播放清单 tabs).
struct UserPage {
    std::string user_id;
    std::string name;
    std::string avatar_url;
    int64_t subscriber_count = 0;
    int64_t video_count = 0;
    std::vector<HanimeInfo> videos;
    std::vector<PlaylistSummary> playlists;
    std::vector<HanimeInfo> histories;
    std::vector<HanimeInfo> saves;
    std::vector<HanimeInfo> likes;
    std::vector<UserActivityItem> activities;
    std::optional<std::string> csrf_token;
    // `#user-subscribe-form` is rendered on the public profile pages; the site writes the
    // subscription state back into this hidden field when the visitor is signed in.
    std::optional<std::string> subscribe_artist_id;
    bool can_subscribe = false;
    bool is_subscribed = false;
    uint32_t total_pages = 0;
    uint32_t page = 0;
};

struct SessionInfo {
    bool logged_in = false;
    std::optional<std::string> user_id;
    std::optional<std::string> username;
    std::optional<std::string> avatar_url;
    bool operator==(const SessionInfo&) const = default;
};

struct Settings {
    std::string base_url = kDefaultBaseUrl;
    std::string theme = "system";  // system | light | dark
    bool remember_progress = true;
    std::string preferred_quality = "auto";  // auto | 4K | 1080P | 720P | 480P
    bool nav_auto_hide = true;   // overlay pane that auto-closes; false keeps a docked pane
    bool nav_collapsed = false;  // icon-only pane state when nav_auto_hide is false
    bool operator==(const Settings&) const = default;
};

struct HistoryEntry {
    std::string video_code;
    std::string title;
    std::string cover_url;
    std::optional<std::string> artist;
    std::optional<std::string> duration;
    double position_secs = 0;
    double duration_secs = 0;
    int64_t updated_at = 0;  // Unix epoch milliseconds
};

struct HistoryInput {
    std::string video_code;
    std::string title;
    std::string cover_url;
    std::optional<std::string> artist;
    std::optional<std::string> duration;
    double position_secs = 0;
    double duration_secs = 0;
};

// Local offline downloads. Records live in the app data directory and survive restarts.
enum class DownloadState { Queued, Downloading, Paused, Completed, Failed };

struct DownloadRequest {
    std::string video_code;
    std::string title;
    std::string cover_url;
    std::optional<std::string> artist;
    std::string version_key;
    std::string version_title;
    std::string quality;
    std::string url;
    std::optional<std::string> subtype;
};

struct DownloadRecord {
    std::string id;
    std::string video_code;
    std::string title;
    std::string cover_url;
    std::optional<std::string> artist;
    std::string version_key;
    std::string version_title;
    std::string quality;
    std::optional<std::string> subtype;
    std::string url;
    std::string file_path;  // absolute path of the completed file
    int64_t total_bytes = 0;
    int64_t downloaded_bytes = 0;
    DownloadState state = DownloadState::Queued;
    std::string error;
    int64_t created_at = 0;  // Unix epoch milliseconds
    int64_t updated_at = 0;
};

struct CommentOption {
    std::string label;
    std::string value;
    std::optional<std::string> image;
    bool operator==(const CommentOption&) const = default;
};

struct CommentReaction {
    // Identifier posted back to /commentLike (not the top-level comment ID).
    std::string foreign_id;
    bool is_positive = false;
    int64_t likes_count = 0;
    int64_t likes_sum = 0;
    bool liked = false;
    bool disliked = false;
    std::optional<std::vector<CommentOption>> liked_options;
    bool operator==(const CommentReaction&) const = default;
};

struct VideoComment {
    std::string key;
    std::optional<std::string> id;
    // ID accepted by the reply/replies endpoints. Prefer the action ID, falling back to the explicit card ID.
    std::optional<std::string> reply_target_id;
    std::string avatar_url;
    std::string username;
    std::string date;
    std::string content;
    bool is_reply = false;
    uint32_t reply_count = 0;
    bool has_more_replies = false;
    std::optional<CommentReaction> action;
    std::optional<std::vector<VideoComment>> replies;
};

struct CommentPage {
    std::vector<VideoComment> items;
    std::optional<std::string> csrf_token;
    std::optional<std::string> user_id;
    bool has_more = false;
    std::optional<uint32_t> next_offset;
    std::optional<uint32_t> total_count;
};

struct CommentPosted {
    std::optional<VideoComment> comment;
    std::optional<std::string> parent_id;
    std::optional<uint32_t> comment_count;
    std::optional<std::string> csrf_token;
    std::optional<std::string> user_id;
    std::optional<std::string> message;
};

struct OptionItem {
    std::string label;
    std::string value;
};

struct TagGroup {
    std::string group;
    std::vector<OptionItem> items;
};

struct SearchOptions {
    std::vector<OptionItem> genres;
    std::vector<OptionItem> av_genres;
    std::vector<OptionItem> sort;
    std::vector<OptionItem> dates;
    std::vector<OptionItem> durations;
    std::vector<TagGroup> tags;
    std::vector<OptionItem> brands;
};

// --- notifications (ported from the Android NotificationParser / NotificationCenter) ----------

enum class NotificationFilter { All, Unread, Replies, Likes, System };

enum class NotificationType { Like, Reply, Other };

struct NotificationTarget {
    std::optional<std::string> video_code;
    std::optional<std::string> comment_id;
    std::optional<std::string> reply_id;
};

struct HanimeNotification {
    std::string id;
    std::string kind;
    std::string actor;
    std::string message;
    std::string time;
    std::optional<std::string> avatar_url;
    std::optional<std::string> thumbnail_url;
    bool is_unread = false;
    NotificationType type = NotificationType::Other;
    std::optional<NotificationTarget> target;
    std::optional<std::string> raw_href;
};

struct NotificationPage {
    std::vector<HanimeNotification> items;
    uint32_t current_page = 1;
    uint32_t total_pages = 1;
    bool has_more = false;
};

struct NotificationDropdown {
    std::vector<HanimeNotification> items;
    int reported_unread_count = 0;
    std::optional<std::string> csrf_token;
};

}  // namespace hanime
