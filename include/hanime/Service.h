#pragma once
// Synchronous application-service facade. Every method performs blocking network/file I/O
// and must be called from a worker thread, never the WinUI UI thread.
// Failures throw hanime::AppError (stable code + user-facing Chinese message).
#include "hanime/Models.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace hanime {

// Cookie captured from WebView2 by the login/verification host.
struct CookieInput {
    std::string name;
    std::string value;
    std::string domain;
    std::string path = "/";
    bool secure = true;
    bool http_only = false;
    std::int64_t expires = 0;  // Unix seconds; 0 = session cookie
};

// Result of solving a Cloudflare challenge in the hidden WebView2 host.
struct CloudflareSolution {
    std::vector<CookieInput> cookies;  // fresh cf_clearance plus the remaining site cookies
    std::string user_agent;            // WebView2 runtime User-Agent that owns these cookies
};

class AppServices {
public:
    // `dataDir` empty -> %LOCALAPPDATA%\Han1meViewer; HANIME_DATA_DIR overrides. Loads settings,
    // cookie jar and local history/session state; does not perform network I/O.
    explicit AppServices(std::string dataDir = {});
    ~AppServices();
    AppServices(const AppServices&) = delete;
    AppServices& operator=(const AppServices&) = delete;

    std::string data_dir() const;
    std::string base_url() const;
    std::string origin() const;

    // --- session / settings -------------------------------------------------
    SessionInfo session() const;
    SessionInfo refresh_session();           // fetches home, updates cached session + cookies
    Settings get_settings() const;
    Settings save_settings(const Settings&);  // validates/normalises base URL; updates origin state
    SessionInfo login(const std::string& email, const std::string& password);
    SessionInfo login_with_cookies(const std::vector<CookieInput>& cookies);
    std::vector<CookieInput> export_cookies() const;
    // Cookie request-header value suitable for `url` (used by the loopback media/image proxy).
    // Thread-safe; never logs cookie values.
    std::string cookie_header_for_url(const std::string& url) const;
    SessionInfo logout();  // clears auth cookies, keeps Cloudflare clearance
    // Optional hook used when the HTTP client receives a Cloudflare challenge. It runs on the
    // calling worker thread while the client is blocked, so it must not call back into
    // AppServices/HttpClient. The returned cookies and User-Agent are applied and the original
    // request is retried once.
    using CloudflareSolver =
        std::function<CloudflareSolution(const std::string& url, const std::string& method)>;
    void set_cloudflare_solver(CloudflareSolver solver);

    // --- browse -------------------------------------------------------------
    HomePage get_home();
    SearchResult search(const SearchParams& params);
    // Creator search backed by `/search?query=<query>&type=artist`. `query` may be empty to list
    // every artist; each page holds up to 42 cards on the live site. `genre` and `sort` use the
    // site's own artist filter values and are omitted when empty.
    ArtistSearchResult search_artists(const std::string& query = {}, uint32_t page = 1,
                                      const std::string& genre = {},
                                      const std::string& sort = {});
    HanimeVideo get_video(const std::string& video_code);
    UserPage get_user(const std::string& user_id, uint32_t page = 1,
                      UserSection section = UserSection::Home,
                      UserSort sort = UserSort::Latest,
                      UserFilter filter = UserFilter::Video);
    SearchOptions get_search_options();

    // --- lists / account ----------------------------------------------------
    MyListResult get_my_list(const std::string& kind, std::optional<uint32_t> page);
    MyListResult get_online_history(std::optional<uint32_t> page, std::optional<std::string> sort);
    MyListResult get_playlist(const std::string& list_code, std::optional<uint32_t> page);
    PlaylistsResult get_playlists(std::optional<uint32_t> page);
    UserAccount get_user_account();

    // --- mutations (csrf tokens come from the matching parsed page) ----------
    // `favorite` is the target state (true = like/收藏, false = cancel). The /like endpoint
    // toggles, so the request itself carries the opposite (current) state.
    void set_favorite(const std::string& video_code, bool favorite, const std::string& csrf_token,
                      std::optional<std::string> user_id = std::nullopt);
    // Like (收藏) / dislike (不喜欢) toggle, mirroring the web like form.
    void rate_video(const std::string& video_code, bool is_positive, bool like_status,
                    bool unlike_status, int64_t likes_count, int64_t unlikes_count,
                    const std::string& csrf_token, std::optional<std::string> user_id = std::nullopt);
    void set_my_list(const std::string& list_code, const std::string& video_code, bool checked,
                     const std::string& csrf_token);
    // Subscribe / unsubscribe the uploader's artist account; `subscribe` is the target state.
    void subscribe_artist(const std::string& user_id, const std::string& artist_id, bool subscribe,
                          const std::string& csrf_token);
    void create_playlist(const std::string& video_code, const std::string& title,
                         const std::string& description, const std::string& csrf_token);
    void delete_playlist_item(const std::string& item_id, const std::string& csrf_token);
    void delete_online_history(const std::string& video_code, const std::string& csrf_token);

    // --- comments -----------------------------------------------------------
    CommentPage get_comment_page(const std::string& video_code, std::optional<uint32_t> offset = std::nullopt);
    std::vector<VideoComment> get_comment_replies(const std::string& parent_id);
    CommentPosted post_comment(const std::string& video_code, const std::string& csrf_token,
                               const std::string& user_id, const std::string& text);
    CommentPosted reply_comment(const std::string& parent_id, const std::string& csrf_token,
                                const std::string& text);
    // Validates and performs the like/dislike toggle; returns the optimistic updated reaction.
    CommentReaction like_comment(const std::string& csrf_token, const CommentReaction& action,
                                 bool is_positive);

    // --- local watch history (stored in data dir, newest first) --------------
    std::vector<HistoryEntry> get_history() const;
    std::vector<HistoryEntry> save_history(const HistoryInput& entry);
    std::vector<HistoryEntry> remove_history(const std::string& video_code);
    void clear_history();

    // --- offline downloads (local data dir, no login required) ---------------
    // Snapshots are cheap and may be called on the UI thread (e.g. for progress polling).
    // Enqueue/resume/remove only touch local state and wake the background downloader.
    std::vector<DownloadRecord> get_downloads() const;
    // Returns the deterministic record id. Downloading the same video/version/quality twice
    // returns the existing record instead of creating a duplicate.
    std::string enqueue_download(const DownloadRequest& request);
    void pause_download(const std::string& id);   // stop the transfer, keep the partial file
    void resume_download(const std::string& id);  // retry a paused or failed download
    void remove_download(const std::string& id);  // stop and delete the record and its files

    // --- notifications --------------------------------------------------------
    NotificationPage get_notifications(NotificationFilter filter,
                                       std::optional<uint32_t> page = std::nullopt);
    // JSON summary used for the unread badge and to refresh the CSRF token.
    NotificationDropdown get_notification_dropdown();
    // Returns true when the server accepted the mark-read request. A blank CSRF token fails.
    bool mark_notification_read(const std::string& id, const std::string& kind,
                                const std::string& csrf_token);

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

}  // namespace hanime
