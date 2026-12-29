#pragma once
// Pure HTML / JSON parsers. No network or filesystem access; thread-safe.
// Ported one-for-one from the reference `parser.rs` and the pure helpers in `comments.rs`.
#include "hanime/Models.h"
#include <optional>
#include <string>
#include <vector>

namespace hanime::parser {

std::string absolute_url(const std::string& base, const std::string& raw);
std::optional<std::string> video_code_from(const std::string& raw);
std::optional<std::string> extract_token_from_login_page(const std::string& html);
std::optional<std::string> extract_error_message(const std::string& html);

HomePage parse_home(const std::string& html, const std::string& base);
SearchResult parse_search(const std::string& html, const std::string& base, uint32_t page);
// Artist search grid (`/search?type=artist`): one entry per `.search-artist-card`.
ArtistSearchResult parse_artist_search(const std::string& html, const std::string& base, uint32_t page);
MyListResult parse_my_list(const std::string& html, const std::string& base);
MyListResult parse_playlist_page(const std::string& html, const std::string& base);
PlaylistsResult parse_playlist_summaries(const std::string& html, const std::string& base);
UserAccount parse_user_account(const std::string& html, const std::string& base);
UserPage parse_user_page(const std::string& html, const std::string& base, uint32_t page);
HanimeVideo parse_video(const std::string& html, const std::string& base);

std::string comment_code(const std::string& raw);
CommentPage parse_comment_page(const std::string& body);
std::vector<VideoComment> parse_comment_replies(const std::string& body);
CommentPosted parse_posted_comment(const std::string& body, bool is_reply);
std::optional<std::string> extract_api_error(const std::string& body);
CommentReaction next_reaction(const CommentReaction& action, bool is_positive);

// --- notifications ----------------------------------------------------------------------------
NotificationPage parse_notifications(const std::string& html, const std::string& base,
                                     uint32_t requested_page);
NotificationDropdown parse_notification_dropdown(const std::string& body, const std::string& base);

}  // namespace hanime::parser
