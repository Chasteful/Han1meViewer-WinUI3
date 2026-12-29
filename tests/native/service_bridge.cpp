// Native bridge for tests/python/test_service.py and tests/python/test_store.py.
//
// Every command calls the real production service layer (AppServices, HttpClient, CookieJar,
// parser::next_reaction and the ServiceInternals validation/URL helpers). Returned structs use
// snake_case JSON keys; optionals become null. AppError propagates to bridge_main.cpp so the
// Python harness sees the stable error code and user-facing message.
//
// AppServices / CookieJar / HttpClient instances live in handle tables:
//   service.create(dataDir?) -> handle          service.destroy(handle)
//   cookie.new() -> handle                      cookie.destroy(handle)
//   cookie.from_json(json, now) -> handle
//   httpclient.create(cookieFile?) -> handle    httpclient.destroy(handle)
//
// Commands (args in parentheses, result after ->):
//   service.is_positive_id(value) -> bool
//   service.trim_utf8(value) -> string
//   service.utf8_char_count(value) -> int
//   service.comment_text(text, required) -> string
//   service.validate_csrf(token) -> string
//   service.normalize_base_url(raw) -> string
//   service.url_encode(value) -> string
//   service.append_query(url, key, value) -> string
//   service.url_host(url) -> string
//   service.url_path(url) -> string
//   service.url_scheme(url) -> string
//   service.is_login_url(url) -> bool
//   service.now_millis() / service.now_seconds() -> int
//   service.next_reaction(action, is_positive) -> CommentReaction
//   service.create(dataDir?) / service.destroy(handle)
//   service.data_dir(handle) / service.base_url(handle) / service.origin(handle)
//   service.session(handle) -> SessionInfo
//   service.get_settings(handle) -> Settings
//   service.save_settings(handle, settings) -> Settings
//   service.login_with_cookies(handle, cookies) -> SessionInfo
//   service.export_cookies(handle) -> [CookieInput]
//   service.cookie_header_for_url(handle, url) -> string
//   service.logout(handle) -> SessionInfo
//   service.get_video(handle, videoCode)
//   service.set_favorite(handle, videoCode, favorite, csrfToken, userId?)
//   service.set_my_list(handle, listCode, videoCode, checked, csrfToken)
//   service.create_playlist(handle, videoCode, title, description, csrfToken)
//   service.delete_playlist_item(handle, itemId, csrfToken)
//   service.delete_online_history(handle, videoCode, csrfToken)
//   service.get_comment_page(handle, videoCode, offset?) -> CommentPage
//   service.get_comment_replies(handle, parentId) -> [VideoComment]
//   service.post_comment(handle, videoCode, csrfToken, userId, text) -> CommentPosted
//   service.reply_comment(handle, parentId, csrfToken, text) -> CommentPosted
//   service.like_comment(handle, csrfToken, action, isPositive) -> CommentReaction
//   service.get_history(handle) -> [HistoryEntry]
//   service.save_history(handle, entry) -> [HistoryEntry]
//   service.remove_history(handle, videoCode) -> [HistoryEntry]
//   service.clear_history(handle)
//   service.get_home(handle) -> summary
//   service.get_search_options(handle) -> SearchOptions
//   service.search(handle, params?) -> summary
//   cookie.new() / cookie.destroy(handle) / cookie.from_json(json, now)
//   cookie.apply_set_cookie(handle, url, setCookie, now)
//   cookie.import_cookie_input(handle, cookie, siteHost, now)
//   cookie.cookie_header(handle, url, now) -> string
//   cookie.export_cookies(handle) -> [CookieInput]
//   cookie.purge_expired(handle, now) -> int
//   cookie.clear(handle) / cookie.clear_auth(handle)
//   cookie.empty(handle) -> bool / cookie.size(handle) -> int
//   cookie.cookies(handle) -> [StoredCookie]
//   cookie.to_json(handle) -> string
//   cookie.is_expired(cookie, now) -> bool
//   cookie.domain_matches(host, cookieDomain, hostOnly) -> bool
//   cookie.path_matches(requestPath, cookiePath) -> bool
//   httpclient.create(cookieFile?) / httpclient.destroy(handle)
//   httpclient.import_cookies(handle, cookies, siteHost)
//   httpclient.export_cookies(handle) -> [CookieInput]
//   httpclient.clear_auth_cookies(handle) / httpclient.clear_cookies(handle)
//   httpclient.cookie_file(handle) -> string
//   http.send(url, timeoutMs?, connectTimeoutMs?) -> HttpResponse summary (live smoke only)
//
// History doubles accept the strings "NaN", "Infinity", "-Infinity" for non-finite values
// because JSON cannot carry them (Python's json.dumps would otherwise emit a literal that
// nlohmann::json rejects).
#include "bridge.h"

#include "hanime/HttpClient.h"
#include "hanime/Models.h"
#include "hanime/Parser.h"
#include "hanime/Service.h"

#include "../../src/Services/ServiceInternals.h"

#include <atomic>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace hanime::testbridge {
namespace {

using namespace hanime;

// ---------------------------------------------------------------------------------------------
// Handles
// ---------------------------------------------------------------------------------------------

std::atomic<unsigned long long> g_next_handle{1};
std::unordered_map<std::string, std::unique_ptr<AppServices>> g_services;
std::unordered_map<std::string, std::unique_ptr<CookieJar>> g_jars;
std::unordered_map<std::string, std::unique_ptr<HttpClient>> g_clients;

std::string make_handle(const char* prefix) {
    return std::string(prefix) + "_" + std::to_string(g_next_handle.fetch_add(1));
}

std::string arg_str(const json& args, const char* key) {
    return args.at(key).get<std::string>();
}

template <typename T>
T& lookup(std::unordered_map<std::string, std::unique_ptr<T>>& table, const json& args,
           const char* key = "handle") {
    const std::string id = arg_str(args, key);
    const auto it = table.find(id);
    if (it == table.end()) throw std::runtime_error("unknown handle: " + id);
    return *it->second;
}

template <typename T>
json destroy_handle(std::unordered_map<std::string, std::unique_ptr<T>>& table,
                    const json& args) {
    const std::string id = arg_str(args, "handle");
    const auto it = table.find(id);
    if (it != table.end()) table.erase(it);
    return true;
}

// ---------------------------------------------------------------------------------------------
// JSON conversion
// ---------------------------------------------------------------------------------------------

json to_json(const SessionInfo& value) {
    return json{{"logged_in", value.logged_in},
                {"user_id", value.user_id ? json(*value.user_id) : json(nullptr)},
                {"username", value.username ? json(*value.username) : json(nullptr)},
                {"avatar_url", value.avatar_url ? json(*value.avatar_url) : json(nullptr)}};
}

json to_json(const Settings& value) {
    return json{{"base_url", value.base_url},
                {"theme", value.theme},
                {"remember_progress", value.remember_progress},
                {"preferred_quality", value.preferred_quality},
                {"nav_auto_hide", value.nav_auto_hide},
                {"nav_collapsed", value.nav_collapsed}};
}

Settings settings_from_json(const json& value) {
    Settings settings;
    settings.base_url = value.value("base_url", std::string(kDefaultBaseUrl));
    settings.theme = value.value("theme", std::string("system"));
    settings.remember_progress = value.value("remember_progress", true);
    settings.preferred_quality = value.value("preferred_quality", std::string("auto"));
    settings.nav_auto_hide = value.value("nav_auto_hide", true);
    settings.nav_collapsed = value.value("nav_collapsed", false);
    return settings;
}

json to_json(const CookieInput& value) {
    return json{{"name", value.name},
                {"value", value.value},
                {"domain", value.domain},
                {"path", value.path},
                {"secure", value.secure},
                {"http_only", value.http_only},
                {"expires", value.expires}};
}

CookieInput cookie_from_json(const json& value) {
    CookieInput cookie;
    cookie.name = value.value("name", std::string());
    cookie.value = value.value("value", std::string());
    cookie.domain = value.value("domain", std::string());
    cookie.path = value.value("path", std::string("/"));
    cookie.secure = value.value("secure", true);
    cookie.http_only = value.value("http_only", false);
    cookie.expires = value.value("expires", static_cast<std::int64_t>(0));
    return cookie;
}

json to_json(const StoredCookie& value) {
    return json{{"name", value.name},
                {"value", value.value},
                {"domain", value.domain},
                {"path", value.path},
                {"host_only", value.host_only},
                {"secure", value.secure},
                {"http_only", value.http_only},
                {"expires", value.expires},
                {"creation", value.creation}};
}

StoredCookie stored_cookie_from_json(const json& value) {
    StoredCookie cookie;
    cookie.name = value.value("name", std::string());
    cookie.value = value.value("value", std::string());
    cookie.domain = value.value("domain", std::string());
    cookie.path = value.value("path", std::string("/"));
    cookie.host_only = value.value("host_only", true);
    cookie.secure = value.value("secure", false);
    cookie.http_only = value.value("http_only", false);
    cookie.expires = value.value("expires", static_cast<std::int64_t>(0));
    cookie.creation = value.value("creation", static_cast<std::uint64_t>(0));
    return cookie;
}

json cookie_inputs_to_json(const std::vector<CookieInput>& values) {
    json array = json::array();
    for (const auto& value : values) array.push_back(to_json(value));
    return array;
}

json to_json(const HistoryEntry& value) {
    return json{{"video_code", value.video_code},
                {"title", value.title},
                {"cover_url", value.cover_url},
                {"artist", value.artist ? json(*value.artist) : json(nullptr)},
                {"duration", value.duration ? json(*value.duration) : json(nullptr)},
                {"position_secs", value.position_secs},
                {"duration_secs", value.duration_secs},
                {"updated_at", value.updated_at}};
}

json history_to_json(const std::vector<HistoryEntry>& values) {
    json array = json::array();
    for (const auto& value : values) array.push_back(to_json(value));
    return array;
}

double history_double(const json& object, const char* key) {
    const auto it = object.find(key);
    if (it == object.end() || it->is_null()) return 0.0;
    if (it->is_number()) return it->get<double>();
    if (it->is_string()) {
        const std::string text = it->get<std::string>();
        if (text == "NaN" || text == "nan") return std::numeric_limits<double>::quiet_NaN();
        if (text == "Infinity" || text == "inf" || text == "+Infinity") {
            return std::numeric_limits<double>::infinity();
        }
        if (text == "-Infinity" || text == "-inf") {
            return -std::numeric_limits<double>::infinity();
        }
    }
    throw std::invalid_argument(std::string("expected a number for ") + key);
}

HistoryInput history_input_from_json(const json& value) {
    HistoryInput input;
    input.video_code = value.value("video_code", std::string());
    input.title = value.value("title", std::string());
    input.cover_url = value.value("cover_url", std::string());
    if (const auto it = value.find("artist"); it != value.end() && !it->is_null()) {
        input.artist = it->get<std::string>();
    }
    if (const auto it = value.find("duration"); it != value.end() && !it->is_null()) {
        input.duration = it->get<std::string>();
    }
    input.position_secs = history_double(value, "position_secs");
    input.duration_secs = history_double(value, "duration_secs");
    return input;
}

json to_json(const CommentOption& value) {
    return json{{"label", value.label},
                {"value", value.value},
                {"image", value.image ? json(*value.image) : json(nullptr)}};
}

json to_json(const CommentReaction& value) {
    json options = json(nullptr);
    if (value.liked_options) {
        options = json::array();
        for (const auto& option : *value.liked_options) options.push_back(to_json(option));
    }
    return json{{"foreign_id", value.foreign_id},
                {"is_positive", value.is_positive},
                {"likes_count", value.likes_count},
                {"likes_sum", value.likes_sum},
                {"liked", value.liked},
                {"disliked", value.disliked},
                {"liked_options", options}};
}

CommentReaction reaction_from_json(const json& value) {
    CommentReaction reaction;
    reaction.foreign_id = value.value("foreign_id", std::string());
    reaction.is_positive = value.value("is_positive", false);
    reaction.likes_count = value.value("likes_count", static_cast<std::int64_t>(0));
    reaction.likes_sum = value.value("likes_sum", static_cast<std::int64_t>(0));
    reaction.liked = value.value("liked", false);
    reaction.disliked = value.value("disliked", false);
    if (const auto it = value.find("liked_options"); it != value.end() && !it->is_null()) {
        std::vector<CommentOption> options;
        for (const auto& entry : *it) {
            CommentOption option;
            option.label = entry.value("label", std::string());
            option.value = entry.value("value", std::string());
            if (const auto image = entry.find("image"); image != entry.end() && !image->is_null()) {
                option.image = image->get<std::string>();
            }
            options.push_back(std::move(option));
        }
        reaction.liked_options = std::move(options);
    }
    return reaction;
}

json comment_to_json(const VideoComment& value);

json comment_to_json(const VideoComment& value) {
    json replies = json(nullptr);
    if (value.replies) {
        replies = json::array();
        for (const auto& reply : *value.replies) replies.push_back(comment_to_json(reply));
    }
    return json{{"key", value.key},
                {"id", value.id ? json(*value.id) : json(nullptr)},
                {"reply_target_id",
                 value.reply_target_id ? json(*value.reply_target_id) : json(nullptr)},
                {"avatar_url", value.avatar_url},
                {"username", value.username},
                {"date", value.date},
                {"content", value.content},
                {"is_reply", value.is_reply},
                {"reply_count", value.reply_count},
                {"has_more_replies", value.has_more_replies},
                {"action", value.action ? to_json(*value.action) : json(nullptr)},
                {"replies", replies}};
}

json comment_page_to_json(const CommentPage& value) {
    json items = json::array();
    for (const auto& item : value.items) items.push_back(comment_to_json(item));
    return json{{"items", items},
                {"csrf_token", value.csrf_token ? json(*value.csrf_token) : json(nullptr)},
                {"user_id", value.user_id ? json(*value.user_id) : json(nullptr)},
                {"has_more", value.has_more},
                {"next_offset", value.next_offset ? json(*value.next_offset) : json(nullptr)},
                {"total_count", value.total_count ? json(*value.total_count) : json(nullptr)}};
}

json comment_posted_to_json(const CommentPosted& value) {
    return json{{"comment", value.comment ? comment_to_json(*value.comment) : json(nullptr)},
                {"parent_id", value.parent_id ? json(*value.parent_id) : json(nullptr)},
                {"comment_count",
                 value.comment_count ? json(*value.comment_count) : json(nullptr)},
                {"csrf_token", value.csrf_token ? json(*value.csrf_token) : json(nullptr)},
                {"user_id", value.user_id ? json(*value.user_id) : json(nullptr)},
                {"message", value.message ? json(*value.message) : json(nullptr)}};
}

json to_json(const OptionItem& value) {
    return json{{"label", value.label}, {"value", value.value}};
}

json options_to_json(const std::vector<OptionItem>& values) {
    json array = json::array();
    for (const auto& value : values) array.push_back(to_json(value));
    return array;
}

json search_options_to_json(const SearchOptions& value) {
    json tags = json::array();
    for (const auto& group : value.tags) {
        tags.push_back(json{{"group", group.group}, {"items", options_to_json(group.items)}});
    }
    return json{{"genres", options_to_json(value.genres)},
                {"av_genres", options_to_json(value.av_genres)},
                {"sort", options_to_json(value.sort)},
                {"dates", options_to_json(value.dates)},
                {"durations", options_to_json(value.durations)},
                {"tags", tags},
                {"brands", options_to_json(value.brands)}};
}

// ---------------------------------------------------------------------------------------------
// Handlers
// ---------------------------------------------------------------------------------------------

void register_service_handlers_impl() {
    // ---- pure helpers ---------------------------------------------------------------------
    register_handler("service.is_positive_id", [](const json& a) -> json {
        return svc::is_positive_id(arg_str(a, "value"));
    });
    register_handler("service.trim_utf8", [](const json& a) -> json {
        return svc::trim_utf8(arg_str(a, "value"));
    });
    register_handler("service.utf8_char_count", [](const json& a) -> json {
        return static_cast<std::uint64_t>(svc::utf8_char_count(arg_str(a, "value")));
    });
    register_handler("service.comment_text", [](const json& a) -> json {
        return svc::comment_text(arg_str(a, "text"), a.at("required").get<bool>());
    });
    register_handler("service.validate_csrf", [](const json& a) -> json {
        return svc::validate_csrf(arg_str(a, "token"));
    });
    register_handler("service.normalize_base_url", [](const json& a) -> json {
        return svc::normalize_base_url(arg_str(a, "raw"));
    });
    register_handler("service.url_encode", [](const json& a) -> json {
        return svc::url_encode(arg_str(a, "value"));
    });
    register_handler("service.append_query", [](const json& a) -> json {
        return svc::append_query(arg_str(a, "url"), arg_str(a, "key"), arg_str(a, "value"));
    });
    register_handler("service.url_host", [](const json& a) -> json {
        return svc::url_host(arg_str(a, "url"));
    });
    register_handler("service.url_path", [](const json& a) -> json {
        return svc::url_path(arg_str(a, "url"));
    });
    register_handler("service.url_scheme", [](const json& a) -> json {
        return svc::url_scheme(arg_str(a, "url"));
    });
    register_handler("service.is_login_url", [](const json& a) -> json {
        return svc::is_login_url(arg_str(a, "url"));
    });
    register_handler("service.now_millis", [](const json&) -> json { return svc::now_millis(); });
    register_handler("service.now_seconds", [](const json&) -> json { return svc::now_seconds(); });
    register_handler("service.next_reaction", [](const json& a) -> json {
        return to_json(parser::next_reaction(reaction_from_json(a.at("action")),
                                             a.at("is_positive").get<bool>()));
    });

    // ---- AppServices lifecycle ------------------------------------------------------------
    register_handler("service.create", [](const json& a) -> json {
        std::string data_dir;
        if (const auto it = a.find("dataDir"); it != a.end() && !it->is_null()) {
            data_dir = it->get<std::string>();
        }
        auto service = std::make_unique<AppServices>(data_dir);
        const std::string handle = make_handle("svc");
        g_services.emplace(handle, std::move(service));
        return handle;
    });
    register_handler("service.destroy", [](const json& a) -> json {
        return destroy_handle(g_services, a);
    });

    register_handler("service.data_dir", [](const json& a) -> json {
        return lookup(g_services, a).data_dir();
    });
    register_handler("service.base_url", [](const json& a) -> json {
        return lookup(g_services, a).base_url();
    });
    register_handler("service.origin", [](const json& a) -> json {
        return lookup(g_services, a).origin();
    });
    register_handler("service.session", [](const json& a) -> json {
        return to_json(lookup(g_services, a).session());
    });
    register_handler("service.get_settings", [](const json& a) -> json {
        return to_json(lookup(g_services, a).get_settings());
    });
    register_handler("service.save_settings", [](const json& a) -> json {
        return to_json(lookup(g_services, a).save_settings(
            settings_from_json(a.at("settings"))));
    });
    register_handler("service.login_with_cookies", [](const json& a) -> json {
        std::vector<CookieInput> cookies;
        for (const auto& entry : a.at("cookies")) cookies.push_back(cookie_from_json(entry));
        return to_json(lookup(g_services, a).login_with_cookies(cookies));
    });
    register_handler("service.export_cookies", [](const json& a) -> json {
        return cookie_inputs_to_json(lookup(g_services, a).export_cookies());
    });
    register_handler("service.cookie_header_for_url", [](const json& a) -> json {
        return lookup(g_services, a).cookie_header_for_url(arg_str(a, "url"));
    });
    register_handler("service.logout", [](const json& a) -> json {
        return to_json(lookup(g_services, a).logout());
    });

    // ---- browse / mutations / comments used by the offline tests and live smoke ------------
    register_handler("service.get_video", [](const json& a) -> json {
        (void)lookup(g_services, a).get_video(arg_str(a, "videoCode"));
        return true;
    });
    register_handler("service.set_favorite", [](const json& a) -> json {
        std::optional<std::string> user_id;
        if (const auto it = a.find("userId"); it != a.end() && !it->is_null()) {
            user_id = it->get<std::string>();
        }
        lookup(g_services, a).set_favorite(arg_str(a, "videoCode"), a.at("favorite").get<bool>(),
                                           arg_str(a, "csrfToken"), user_id);
        return true;
    });
    register_handler("service.set_my_list", [](const json& a) -> json {
        lookup(g_services, a).set_my_list(arg_str(a, "listCode"), arg_str(a, "videoCode"),
                                          a.at("checked").get<bool>(), arg_str(a, "csrfToken"));
        return true;
    });
    register_handler("service.create_playlist", [](const json& a) -> json {
        lookup(g_services, a).create_playlist(arg_str(a, "videoCode"), arg_str(a, "title"),
                                              arg_str(a, "description"), arg_str(a, "csrfToken"));
        return true;
    });
    register_handler("service.delete_playlist_item", [](const json& a) -> json {
        lookup(g_services, a).delete_playlist_item(arg_str(a, "itemId"),
                                                   arg_str(a, "csrfToken"));
        return true;
    });
    register_handler("service.delete_online_history", [](const json& a) -> json {
        lookup(g_services, a).delete_online_history(arg_str(a, "videoCode"),
                                                    arg_str(a, "csrfToken"));
        return true;
    });
    register_handler("service.get_comment_page", [](const json& a) -> json {
        std::optional<std::uint32_t> offset;
        if (const auto it = a.find("offset"); it != a.end() && !it->is_null()) {
            offset = it->get<std::uint32_t>();
        }
        return comment_page_to_json(
            lookup(g_services, a).get_comment_page(arg_str(a, "videoCode"), offset));
    });
    register_handler("service.get_comment_replies", [](const json& a) -> json {
        json array = json::array();
        for (const auto& comment :
             lookup(g_services, a).get_comment_replies(arg_str(a, "parentId"))) {
            array.push_back(comment_to_json(comment));
        }
        return array;
    });
    register_handler("service.post_comment", [](const json& a) -> json {
        return comment_posted_to_json(lookup(g_services, a).post_comment(
            arg_str(a, "videoCode"), arg_str(a, "csrfToken"), arg_str(a, "userId"),
            arg_str(a, "text")));
    });
    register_handler("service.reply_comment", [](const json& a) -> json {
        return comment_posted_to_json(lookup(g_services, a).reply_comment(
            arg_str(a, "parentId"), arg_str(a, "csrfToken"), arg_str(a, "text")));
    });
    register_handler("service.like_comment", [](const json& a) -> json {
        return to_json(lookup(g_services, a).like_comment(
            arg_str(a, "csrfToken"), reaction_from_json(a.at("action")),
            a.at("isPositive").get<bool>()));
    });

    // ---- local history ---------------------------------------------------------------------
    register_handler("service.get_history", [](const json& a) -> json {
        return history_to_json(lookup(g_services, a).get_history());
    });
    register_handler("service.save_history", [](const json& a) -> json {
        return history_to_json(
            lookup(g_services, a).save_history(history_input_from_json(a.at("entry"))));
    });
    register_handler("service.remove_history", [](const json& a) -> json {
        return history_to_json(lookup(g_services, a).remove_history(arg_str(a, "videoCode")));
    });
    register_handler("service.clear_history", [](const json& a) -> json {
        lookup(g_services, a).clear_history();
        return true;
    });

    // ---- live smoke only -------------------------------------------------------------------
    register_handler("service.get_home", [](const json& a) -> json {
        const HomePage home = lookup(g_services, a).get_home();
        return json{
            {"latest_hanime", static_cast<std::uint64_t>(home.latest_hanime.size())},
            {"latest_release", static_cast<std::uint64_t>(home.latest_release.size())},
            {"ecchi_anime", static_cast<std::uint64_t>(home.ecchi_anime.size())},
            {"watching_now", static_cast<std::uint64_t>(home.watching_now.size())},
            {"banner", home.banner.has_value()}};
    });
    register_handler("service.get_search_options", [](const json& a) -> json {
        return search_options_to_json(lookup(g_services, a).get_search_options());
    });
    register_handler("service.search", [](const json& a) -> json {
        SearchParams params;
        if (const auto it = a.find("params"); it != a.end() && !it->is_null()) {
            const json& value = *it;
            params.page = value.value("page", std::uint32_t(1));
            if (const auto field = value.find("query"); field != value.end() && !field->is_null()) {
                params.query = field->get<std::string>();
            }
            if (const auto field = value.find("genre"); field != value.end() && !field->is_null()) {
                params.genre = field->get<std::string>();
            }
            if (const auto field = value.find("sort"); field != value.end() && !field->is_null()) {
                params.sort = field->get<std::string>();
            }
            params.broad = value.value("broad", false);
            if (const auto field = value.find("date"); field != value.end() && !field->is_null()) {
                params.date = field->get<std::string>();
            }
            if (const auto field = value.find("duration");
                field != value.end() && !field->is_null()) {
                params.duration = field->get<std::string>();
            }
            if (const auto field = value.find("tags"); field != value.end() && !field->is_null()) {
                params.tags = field->get<std::vector<std::string>>();
            }
            if (const auto field = value.find("brands");
                field != value.end() && !field->is_null()) {
                params.brands = field->get<std::vector<std::string>>();
            }
        }
        const SearchResult result = lookup(g_services, a).search(params);
        return json{{"items", static_cast<std::uint64_t>(result.items.size())},
                    {"page", result.page},
                    {"total_pages", result.total_pages}};
    });

    // ---- CookieJar -------------------------------------------------------------------------
    register_handler("cookie.new", [](const json&) -> json {
        const std::string handle = make_handle("jar");
        g_jars.emplace(handle, std::make_unique<CookieJar>());
        return handle;
    });
    register_handler("cookie.destroy", [](const json& a) -> json {
        return destroy_handle(g_jars, a);
    });
    register_handler("cookie.from_json", [](const json& a) -> json {
        auto jar = std::make_unique<CookieJar>(
            CookieJar::from_json(arg_str(a, "json"), a.at("now").get<std::int64_t>()));
        const std::string handle = make_handle("jar");
        g_jars.emplace(handle, std::move(jar));
        return handle;
    });
    register_handler("cookie.apply_set_cookie", [](const json& a) -> json {
        lookup(g_jars, a).apply_set_cookie(arg_str(a, "url"), arg_str(a, "setCookie"),
                                           a.at("now").get<std::int64_t>());
        return true;
    });
    register_handler("cookie.import_cookie_input", [](const json& a) -> json {
        lookup(g_jars, a).import_cookie_input(cookie_from_json(a.at("cookie")),
                                              arg_str(a, "siteHost"),
                                              a.at("now").get<std::int64_t>());
        return true;
    });
    register_handler("cookie.cookie_header", [](const json& a) -> json {
        return lookup(g_jars, a).cookie_header(arg_str(a, "url"),
                                               a.at("now").get<std::int64_t>());
    });
    register_handler("cookie.export_cookies", [](const json& a) -> json {
        return cookie_inputs_to_json(lookup(g_jars, a).export_cookies());
    });
    register_handler("cookie.purge_expired", [](const json& a) -> json {
        return static_cast<std::uint64_t>(
            lookup(g_jars, a).purge_expired(a.at("now").get<std::int64_t>()));
    });
    register_handler("cookie.clear", [](const json& a) -> json {
        lookup(g_jars, a).clear();
        return true;
    });
    register_handler("cookie.clear_auth", [](const json& a) -> json {
        lookup(g_jars, a).clear_auth();
        return true;
    });
    register_handler("cookie.empty", [](const json& a) -> json {
        return lookup(g_jars, a).empty();
    });
    register_handler("cookie.size", [](const json& a) -> json {
        return static_cast<std::uint64_t>(lookup(g_jars, a).size());
    });
    register_handler("cookie.cookies", [](const json& a) -> json {
        json array = json::array();
        for (const auto& cookie : lookup(g_jars, a).cookies()) array.push_back(to_json(cookie));
        return array;
    });
    register_handler("cookie.to_json", [](const json& a) -> json {
        return lookup(g_jars, a).to_json();
    });
    register_handler("cookie.is_expired", [](const json& a) -> json {
        return CookieJar::is_expired(stored_cookie_from_json(a.at("cookie")),
                                     a.at("now").get<std::int64_t>());
    });
    register_handler("cookie.domain_matches", [](const json& a) -> json {
        return CookieJar::domain_matches(arg_str(a, "host"), arg_str(a, "cookieDomain"),
                                         a.at("hostOnly").get<bool>());
    });
    register_handler("cookie.path_matches", [](const json& a) -> json {
        return CookieJar::path_matches(arg_str(a, "requestPath"), arg_str(a, "cookiePath"));
    });

    // ---- HttpClient cookie persistence -----------------------------------------------------
    register_handler("httpclient.create", [](const json& a) -> json {
        std::string cookie_file;
        if (const auto it = a.find("cookieFile"); it != a.end() && !it->is_null()) {
            cookie_file = it->get<std::string>();
        }
        auto client = std::make_unique<HttpClient>(cookie_file);
        const std::string handle = make_handle("http");
        g_clients.emplace(handle, std::move(client));
        return handle;
    });
    register_handler("httpclient.destroy", [](const json& a) -> json {
        return destroy_handle(g_clients, a);
    });
    register_handler("httpclient.import_cookies", [](const json& a) -> json {
        std::vector<CookieInput> cookies;
        for (const auto& entry : a.at("cookies")) cookies.push_back(cookie_from_json(entry));
        lookup(g_clients, a).import_cookies(cookies, arg_str(a, "siteHost"));
        return true;
    });
    register_handler("httpclient.export_cookies", [](const json& a) -> json {
        return cookie_inputs_to_json(lookup(g_clients, a).export_cookies());
    });
    register_handler("httpclient.clear_auth_cookies", [](const json& a) -> json {
        lookup(g_clients, a).clear_auth_cookies();
        return true;
    });
    register_handler("httpclient.clear_cookies", [](const json& a) -> json {
        lookup(g_clients, a).clear_cookies();
        return true;
    });
    register_handler("httpclient.cookie_file", [](const json& a) -> json {
        return lookup(g_clients, a).cookie_file();
    });

    // ---- raw HTTP (live smoke only) --------------------------------------------------------
    register_handler("http.send", [](const json& a) -> json {
        HttpRequest request;
        request.url = arg_str(a, "url");
        request.timeout_ms = a.value("timeoutMs", 30000);
        request.connect_timeout_ms = a.value("connectTimeoutMs", 15000);
        HttpClient client;
        const HttpResponse response = client.send(request);
        return json{{"status", response.status},
                    {"final_url", response.final_url},
                    {"body", response.body},
                    {"body_size", static_cast<std::uint64_t>(response.body.size())},
                    {"cf_challenge", response.cf_challenge},
                    {"content_type", response.content_type}};
    });
}

}  // namespace

void register_service_handlers() {
    static const bool once = [] {
        register_service_handlers_impl();
        return true;
    }();
    (void)once;
}

}  // namespace hanime::testbridge
