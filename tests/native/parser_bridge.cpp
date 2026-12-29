// Native bridge for tests/python/test_parser.py. Each command below calls the real
// production parser and serializes the returned struct to JSON (snake_case field names,
// optionals become null). Parse failures throw AppError and are converted to error
// responses by bridge_main.cpp.
//
// Commands:
//   parser.absolute_url(base, raw)                      -> string
//   parser.video_code_from(raw)                         -> string|null
//   parser.extract_token_from_login_page(html)          -> string|null
//   parser.extract_error_message(html)                  -> string|null
//   parser.parse_home(html, base)                       -> HomePage
//   parser.parse_search(html, base, page)               -> SearchResult
//   parser.parse_artist_search(html, base, page)        -> ArtistSearchResult
//   parser.parse_my_list(html, base)                    -> MyListResult
//   parser.parse_playlist_page(html, base)              -> MyListResult
//   parser.parse_playlist_summaries(html, base)         -> PlaylistsResult
//   parser.parse_user_account(html, base)               -> UserAccount
//   parser.parse_user_page(html, base, page)            -> UserPage
//   parser.parse_video(html, base)                      -> HanimeVideo
//   parser.comment_code(raw)                            -> string
//   parser.parse_comment_page(body)                     -> CommentPage
//   parser.parse_comment_replies(body)                  -> [VideoComment]
//   parser.parse_posted_comment(body, is_reply)         -> CommentPosted
//   parser.extract_api_error(body)                      -> string|null
//   parser.next_reaction(action, is_positive)           -> CommentReaction
//   parser.parse_cookie_import(text)                    -> [CookieInput]
#include "bridge.h"

#include "hanime/CookieImport.h"
#include "hanime/Parser.h"

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace hanime::testbridge {
namespace {

using namespace hanime;
using namespace hanime::parser;

json opt_str(const std::optional<std::string>& v) {
    return v ? json(*v) : json(nullptr);
}
json opt_i64(const std::optional<int64_t>& v) {
    return v ? json(*v) : json(nullptr);
}
json opt_u32(const std::optional<uint32_t>& v) {
    return v ? json(*v) : json(nullptr);
}
json opt_int(const std::optional<int>& v) {
    return v ? json(*v) : json(nullptr);
}

json to_json(const MyListInfo& v) {
    return json{{"code", v.code}, {"title", v.title}, {"is_selected", v.is_selected}};
}

json to_json(const MyListState& v) {
    json lists = json::array();
    for (const auto& x : v.my_list_info) lists.push_back(to_json(x));
    return json{{"is_watch_later", v.is_watch_later}, {"my_list_info", lists}};
}

json to_json(const HanimeInfo& v) {
    return json{{"title", v.title},
                {"cover_url", v.cover_url},
                {"video_code", v.video_code},
                {"duration", opt_str(v.duration)},
                {"views", opt_str(v.views)},
                {"upload_time", opt_str(v.upload_time)},
                {"genre", opt_str(v.genre)},
                {"current_artist", opt_str(v.current_artist)},
                {"reviews", opt_str(v.reviews)},
                {"like_rate", opt_str(v.like_rate)},
                {"playlist_item_id", opt_str(v.playlist_item_id)},
                {"item_type", v.item_type},
                {"is_playing", v.is_playing}};
}

json to_json(const Banner& v) {
    return json{{"title", v.title},
                {"description", opt_str(v.description)},
                {"pic_url", v.pic_url},
                {"video_code", opt_str(v.video_code)}};
}

json to_json(const HomePage& v) {
    auto list = [](const std::vector<HanimeInfo>& items) {
        json arr = json::array();
        for (const auto& item : items) arr.push_back(to_json(item));
        return arr;
    };
    return json{{"csrf_token", opt_str(v.csrf_token)},
                {"username", opt_str(v.username)},
                {"avatar_url", opt_str(v.avatar_url)},
                {"user_id", opt_str(v.user_id)},
                {"banner", v.banner ? to_json(*v.banner) : json(nullptr)},
                {"latest_hanime", list(v.latest_hanime)},
                {"latest_release", list(v.latest_release)},
                {"ecchi_anime", list(v.ecchi_anime)},
                {"short_episode_anime", list(v.short_episode_anime)},
                {"two_point_five_d_anime", list(v.two_point_five_d_anime)},
                {"three_dcg", list(v.three_dcg)},
                {"motion_anime", list(v.motion_anime)},
                {"two_d_anime", list(v.two_d_anime)},
                {"ai_generated", list(v.ai_generated)},
                {"mmd", list(v.mmd)},
                {"cosplay", list(v.cosplay)},
                {"watching_now", list(v.watching_now)},
                {"new_anime_trailer", list(v.new_anime_trailer)}};
}

json to_json(const VideoSource& v) {
    return json{{"quality", v.quality}, {"link", v.link}, {"subtype", opt_str(v.subtype)}};
}

json to_json(const VideoVersion& v) {
    json urls = json::array();
    for (const auto& u : v.video_urls) urls.push_back(to_json(u));
    return json{{"key", v.key},
                {"title", v.title},
                {"duration_text", opt_str(v.duration_text)},
                {"video_urls", urls}};
}

json to_json(const Playlist& v) {
    json videos = json::array();
    for (const auto& x : v.video) videos.push_back(to_json(x));
    return json{{"playlist_name", opt_str(v.playlist_name)},
                {"title_label", opt_str(v.title_label)},
                {"list_code", opt_str(v.list_code)},
                {"video", videos}};
}

json to_json(const Artist& v) {
    return json{{"name", v.name},
                {"avatar_url", opt_str(v.avatar_url)},
                {"genre", opt_str(v.genre)},
                {"user_id", opt_str(v.user_id)},
                {"subscribe_user_id", opt_str(v.subscribe_user_id)},
                {"subscribe_artist_id", opt_str(v.subscribe_artist_id)},
                {"is_subscribed", v.is_subscribed}};
}

json to_json(const HanimeVideo& v) {
    json urls = json::array();
    for (const auto& u : v.video_urls) urls.push_back(to_json(u));
    json related = json::array();
    for (const auto& r : v.related_hanimes) related.push_back(to_json(r));
    json versions = json::array();
    for (const auto& x : v.versions) versions.push_back(to_json(x));
    return json{{"title", v.title},
                {"cover_url", v.cover_url},
                {"chinese_title", opt_str(v.chinese_title)},
                {"introduction", opt_str(v.introduction)},
                {"upload_time", opt_str(v.upload_time)},
                {"views", opt_str(v.views)},
                {"video_urls", urls},
                {"tags", v.tags},
                {"my_list", to_json(v.my_list)},
                {"playlist", v.playlist ? to_json(*v.playlist) : json(nullptr)},
                {"related_hanimes", related},
                {"artist", v.artist ? to_json(*v.artist) : json(nullptr)},
                {"fav_times", opt_i64(v.fav_times)},
                {"is_fav", v.is_fav},
                {"unlikes_count", opt_i64(v.unlikes_count)},
                {"is_unlike", v.is_unlike},
                {"like_percent", opt_int(v.like_percent)},
                {"like_total", opt_i64(v.like_total)},
                {"csrf_token", opt_str(v.csrf_token)},
                {"current_user_id", opt_str(v.current_user_id)},
                {"original_comic", opt_str(v.original_comic)},
                {"comment_count", opt_i64(v.comment_count)},
                {"versions", versions},
                {"current_version_key", opt_str(v.current_version_key)}};
}

json to_json(const SearchResult& v) {
    json items = json::array();
    for (const auto& x : v.items) items.push_back(to_json(x));
    return json{{"items", items}, {"total_pages", v.total_pages}, {"page", v.page}};
}

json to_json(const ArtistSearchItem& v) {
    return json{{"name", v.name},
                {"avatar_url", opt_str(v.avatar_url)},
                {"video_count", opt_str(v.video_count)},
                {"query", v.query}};
}

json to_json(const ArtistSearchResult& v) {
    json items = json::array();
    for (const auto& x : v.items) items.push_back(to_json(x));
    return json{{"items", items}, {"total_pages", v.total_pages}, {"page", v.page}};
}

json to_json(const MyListResult& v) {
    json items = json::array();
    for (const auto& x : v.items) items.push_back(to_json(x));
    return json{{"items", items},
                {"description", opt_str(v.description)},
                {"csrf_token", opt_str(v.csrf_token)},
                {"max_page", v.max_page}};
}

json to_json(const PlaylistSummary& v) {
    return json{{"list_code", v.list_code},
                {"title", v.title},
                {"total", v.total},
                {"cover_url", opt_str(v.cover_url)},
                {"current_artist", opt_str(v.current_artist)},
                {"upload_time", opt_str(v.upload_time)}};
}

json to_json(const PlaylistsResult& v) {
    json lists = json::array();
    for (const auto& x : v.playlists) lists.push_back(to_json(x));
    return json{{"playlists", lists},
                {"csrf_token", opt_str(v.csrf_token)},
                {"max_page", v.max_page}};
}

json to_json(const UserAccount& v) {
    return json{{"csrf_token", opt_str(v.csrf_token)},
                {"avatar_url", v.avatar_url},
                {"username", v.username},
                {"email", v.email},
                {"user_id", v.user_id},
                {"joined_label", opt_str(v.joined_label)},
                {"subscriber_count", v.subscriber_count},
                {"video_count", v.video_count},
                {"email_editable", v.email_editable}};
}

json to_json(const UserActivityItem& v) {
    return json{{"video_code", v.video_code},
                {"cover_url", v.cover_url},
                {"label", v.label},
                {"content", v.content},
                {"likes_text", v.likes_text},
                {"time_text", v.time_text},
                {"target_url", v.target_url},
                {"is_reply", v.is_reply}};
}

json to_json(const UserPage& v) {
    auto cards = [](const std::vector<HanimeInfo>& items) {
        json arr = json::array();
        for (const auto& x : items) arr.push_back(to_json(x));
        return arr;
    };
    json lists = json::array();
    for (const auto& x : v.playlists) lists.push_back(to_json(x));
    json activities = json::array();
    for (const auto& x : v.activities) activities.push_back(to_json(x));
    return json{{"user_id", v.user_id},
                {"name", v.name},
                {"avatar_url", v.avatar_url},
                {"subscriber_count", v.subscriber_count},
                {"video_count", v.video_count},
                {"videos", cards(v.videos)},
                {"playlists", lists},
                {"histories", cards(v.histories)},
                {"saves", cards(v.saves)},
                {"likes", cards(v.likes)},
                {"activities", activities},
                {"csrf_token", opt_str(v.csrf_token)},
                {"subscribe_artist_id", opt_str(v.subscribe_artist_id)},
                {"can_subscribe", v.can_subscribe},
                {"is_subscribed", v.is_subscribed},
                {"total_pages", v.total_pages},
                {"page", v.page}};
}

json to_json(const CommentOption& v) {
    return json{{"label", v.label}, {"value", v.value}, {"image", opt_str(v.image)}};
}

json to_json(const CommentReaction& v) {
    json options = json(nullptr);
    if (v.liked_options) {
        options = json::array();
        for (const auto& o : *v.liked_options) options.push_back(to_json(o));
    }
    return json{{"foreign_id", v.foreign_id},
                {"is_positive", v.is_positive},
                {"likes_count", v.likes_count},
                {"likes_sum", v.likes_sum},
                {"liked", v.liked},
                {"disliked", v.disliked},
                {"liked_options", options}};
}

json to_json(const VideoComment& v);

json to_json(const VideoComment& v) {
    json replies = json(nullptr);
    if (v.replies) {
        replies = json::array();
        for (const auto& r : *v.replies) replies.push_back(to_json(r));
    }
    return json{{"key", v.key},
                {"id", opt_str(v.id)},
                {"reply_target_id", opt_str(v.reply_target_id)},
                {"avatar_url", v.avatar_url},
                {"username", v.username},
                {"date", v.date},
                {"content", v.content},
                {"is_reply", v.is_reply},
                {"reply_count", v.reply_count},
                {"has_more_replies", v.has_more_replies},
                {"action", v.action ? to_json(*v.action) : json(nullptr)},
                {"replies", replies}};
}

json to_json(const CommentPage& v) {
    json items = json::array();
    for (const auto& x : v.items) items.push_back(to_json(x));
    return json{{"items", items},
                {"csrf_token", opt_str(v.csrf_token)},
                {"user_id", opt_str(v.user_id)},
                {"has_more", v.has_more},
                {"next_offset", opt_u32(v.next_offset)},
                {"total_count", opt_u32(v.total_count)}};
}

json to_json(const CommentPosted& v) {
    return json{{"comment", v.comment ? to_json(*v.comment) : json(nullptr)},
                {"parent_id", opt_str(v.parent_id)},
                {"comment_count", opt_u32(v.comment_count)},
                {"csrf_token", opt_str(v.csrf_token)},
                {"user_id", opt_str(v.user_id)},
                {"message", opt_str(v.message)}};
}

json to_json(const CookieInput& v) {
    return json{{"name", v.name},
                {"value", v.value},
                {"domain", v.domain},
                {"path", v.path},
                {"secure", v.secure},
                {"http_only", v.http_only},
                {"expires", v.expires}};
}

CommentReaction reaction_from_json(const json& j) {
    CommentReaction r;
    r.foreign_id = j.at("foreign_id").get<std::string>();
    r.is_positive = j.value("is_positive", false);
    r.likes_count = j.value("likes_count", int64_t(0));
    r.likes_sum = j.value("likes_sum", int64_t(0));
    r.liked = j.value("liked", false);
    r.disliked = j.value("disliked", false);
    if (j.contains("liked_options") && !j.at("liked_options").is_null()) {
        std::vector<CommentOption> options;
        for (const auto& o : j.at("liked_options")) {
            CommentOption c;
            c.label = o.value("label", std::string());
            c.value = o.value("value", std::string());
            if (o.contains("image") && !o.at("image").is_null()) {
                c.image = o.at("image").get<std::string>();
            }
            options.push_back(std::move(c));
        }
        r.liked_options = std::move(options);
    }
    return r;
}

std::string arg_str(const json& args, const char* key) {
    return args.at(key).get<std::string>();
}

}  // namespace

void register_parser_handlers() {
    register_handler("parser.absolute_url", [](const json& a) -> json {
        return absolute_url(arg_str(a, "base"), arg_str(a, "raw"));
    });
    register_handler("parser.video_code_from", [](const json& a) -> json {
        return opt_str(video_code_from(arg_str(a, "raw")));
    });
    register_handler("parser.extract_token_from_login_page", [](const json& a) -> json {
        return opt_str(extract_token_from_login_page(arg_str(a, "html")));
    });
    register_handler("parser.extract_error_message", [](const json& a) -> json {
        return opt_str(extract_error_message(arg_str(a, "html")));
    });
    register_handler("parser.parse_home", [](const json& a) -> json {
        return to_json(parse_home(arg_str(a, "html"), arg_str(a, "base")));
    });
    register_handler("parser.parse_search", [](const json& a) -> json {
        return to_json(parse_search(arg_str(a, "html"), arg_str(a, "base"),
                                    a.at("page").get<uint32_t>()));
    });
    register_handler("parser.parse_artist_search", [](const json& a) -> json {
        return to_json(parse_artist_search(arg_str(a, "html"), arg_str(a, "base"),
                                           a.at("page").get<uint32_t>()));
    });
    register_handler("parser.parse_my_list", [](const json& a) -> json {
        return to_json(parse_my_list(arg_str(a, "html"), arg_str(a, "base")));
    });
    register_handler("parser.parse_playlist_page", [](const json& a) -> json {
        return to_json(parse_playlist_page(arg_str(a, "html"), arg_str(a, "base")));
    });
    register_handler("parser.parse_playlist_summaries", [](const json& a) -> json {
        return to_json(parse_playlist_summaries(arg_str(a, "html"), arg_str(a, "base")));
    });
    register_handler("parser.parse_user_account", [](const json& a) -> json {
        return to_json(parse_user_account(arg_str(a, "html"), arg_str(a, "base")));
    });
    register_handler("parser.parse_user_page", [](const json& a) -> json {
        return to_json(parse_user_page(arg_str(a, "html"), arg_str(a, "base"),
                                       a.at("page").get<uint32_t>()));
    });
    register_handler("parser.parse_video", [](const json& a) -> json {
        return to_json(parse_video(arg_str(a, "html"), arg_str(a, "base")));
    });
    register_handler("parser.comment_code", [](const json& a) -> json {
        return comment_code(arg_str(a, "raw"));
    });
    register_handler("parser.parse_comment_page", [](const json& a) -> json {
        return to_json(parse_comment_page(arg_str(a, "body")));
    });
    register_handler("parser.parse_comment_replies", [](const json& a) -> json {
        json arr = json::array();
        for (const auto& c : parse_comment_replies(arg_str(a, "body"))) arr.push_back(to_json(c));
        return arr;
    });
    register_handler("parser.parse_posted_comment", [](const json& a) -> json {
        return to_json(parse_posted_comment(arg_str(a, "body"), a.at("is_reply").get<bool>()));
    });
    register_handler("parser.extract_api_error", [](const json& a) -> json {
        return opt_str(extract_api_error(arg_str(a, "body")));
    });
    register_handler("parser.next_reaction", [](const json& a) -> json {
        return to_json(next_reaction(reaction_from_json(a.at("action")),
                                     a.at("is_positive").get<bool>()));
    });
    register_handler("parser.parse_cookie_import", [](const json& a) -> json {
        json arr = json::array();
        for (const auto& c : parse_cookie_import(arg_str(a, "text"))) arr.push_back(to_json(c));
        return arr;
    });
}

}  // namespace hanime::testbridge
