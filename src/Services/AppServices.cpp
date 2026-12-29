#include "hanime/Service.h"

#include "hanime/Error.h"
#include "hanime/HttpClient.h"
#include "hanime/Models.h"
#include "hanime/Parser.h"

#include "DownloadManager.h"
#include "ServiceInternals.h"
#include "SearchOptionsData.inc"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace hanime {
namespace {

using nlohmann::json;
namespace fs = std::filesystem;

constexpr const char* kCloudflareMessage = "站点要求完成 Cloudflare 人机验证，请在验证窗口中完成验证。";

// ---------------------------------------------------------------------------------------------
// Small utilities
// ---------------------------------------------------------------------------------------------

std::wstring env_wide(const wchar_t* name) {
    const DWORD need = GetEnvironmentVariableW(name, nullptr, 0);
    if (need == 0) return {};
    std::wstring value(need, L'\0');
    const DWORD got = GetEnvironmentVariableW(name, value.data(), need);
    value.resize(got);
    return value;
}

std::string resolve_data_dir(const std::string& argument) {
    if (!argument.empty()) return argument;
    const std::wstring env_dir = env_wide(L"HANIME_DATA_DIR");
    if (!env_dir.empty()) return svc::wide_to_utf8(env_dir);

    fs::path dir;
    const std::wstring local = env_wide(L"LOCALAPPDATA");
    if (!local.empty()) {
        dir = fs::path(local) / L"Han1meViewer";
    } else {
        const std::wstring profile = env_wide(L"USERPROFILE");
        if (!profile.empty()) {
            dir = fs::path(profile) / L"AppData" / L"Local" / L"Han1meViewer";
        } else {
            std::error_code ec;
            const fs::path cwd = fs::current_path(ec);
            dir = (ec ? fs::path(L".") : cwd) / L"Han1meViewer";
        }
    }
    return svc::wide_to_utf8(dir.wstring());
}

std::string path_in(const std::string& dir, const wchar_t* leaf) {
    return svc::wide_to_utf8((fs::path(svc::utf8_to_wide(dir)) / leaf).wstring());
}

std::string join_url(const std::string& base, std::string_view relative) {
    std::string out = base;
    while (!out.empty() && out.back() == '/') out.pop_back();
    if (!relative.empty() && relative.front() == '/') relative.remove_prefix(1);
    if (!relative.empty()) {
        out += '/';
        out += relative;
    }
    return out;
}

void write_or_throw(const std::string& path, const std::string& content) {
    std::string error;
    if (!svc::write_file_atomic(path, content, &error)) {
        throw AppError::internal("写入配置失败：" + error);
    }
}

void throw_cf() { throw AppError("cloudflare", kCloudflareMessage); }

// lib.rs check_http_status. `login` selects the login-specific blocked wording.
void check_http_status(const HttpResponse& response, bool login = false) {
    if (response.cf_challenge) throw_cf();
    const long status = response.status;
    if (status == 403 || status == 429) {
        const std::string code = std::to_string(status);
        if (login) {
            throw AppError::blocked("站点返回了 HTTP " + code +
                                    "，可能触发了访问限制（Cloudflare / IP 限制）。请稍后再试，或使用网页登录。");
        }
        throw AppError::blocked("站点返回了 HTTP " + code +
                                "，可能触发了访问限制（Cloudflare / IP 限制）。请稍后再试，或在设置中更换站点地址。");
    }
    if (status >= 500 && status <= 599) {
        throw AppError::network("站点服务器暂时不可用（HTTP " + std::to_string(status) + "），请稍后再试。");
    }
    if (status < 200 || status >= 300) {
        throw AppError::network("请求失败（HTTP " + std::to_string(status) + "）。");
    }
}

bool json_falsey_success(const json& value) {
    if (value.is_boolean()) return !value.get<bool>();
    if (value.is_number_unsigned()) return value.get<std::uint64_t>() == 0;
    if (value.is_number_integer()) return value.get<std::int64_t>() == 0;
    return false;
}

std::optional<std::string> json_string(const json& object, const char* key) {
    if (!object.is_object()) return std::nullopt;
    const auto it = object.find(key);
    if (it == object.end() || !it->is_string()) return std::nullopt;
    return it->get<std::string>();
}

std::int64_t json_i64_or(const json& object, const char* key, std::int64_t fallback) {
    if (!object.is_object()) return fallback;
    const auto it = object.find(key);
    if (it == object.end()) return fallback;
    try {
        if (it->is_number_unsigned()) {
            const auto v = it->get<std::uint64_t>();
            return v > static_cast<std::uint64_t>(INT64_MAX) ? INT64_MAX : static_cast<std::int64_t>(v);
        }
        if (it->is_number_integer()) return it->get<std::int64_t>();
        if (it->is_number_float()) {
            const double d = it->get<double>();
            return std::isfinite(d) ? static_cast<std::int64_t>(d) : fallback;
        }
    } catch (...) {
    }
    return fallback;
}

double json_double_or(const json& object, const char* key, double fallback) {
    if (!object.is_object()) return fallback;
    const auto it = object.find(key);
    if (it == object.end() || !it->is_number()) return fallback;
    try {
        const double d = it->get<double>();
        return std::isfinite(d) ? d : fallback;
    } catch (...) {
        return fallback;
    }
}

// ---------------------------------------------------------------------------------------------
// Settings / history (store.rs)
// ---------------------------------------------------------------------------------------------

Settings load_settings_file(const std::string& path) {
    Settings settings;
    const auto text = svc::read_text_file(path);
    if (!text) return settings;
    json root;
    try {
        root = json::parse(*text);
    } catch (...) {
        return settings;
    }
    if (!root.is_object()) return settings;
    try {
        if (const auto base = json_string(root, "baseUrl")) {
            try {
                settings.base_url = svc::normalize_base_url(*base);
            } catch (const AppError&) {
                settings.base_url = kDefaultBaseUrl;
            }
        }
        if (const auto theme = json_string(root, "theme")) {
            settings.theme = (*theme == "light" || *theme == "dark") ? *theme : "system";
        }
        if (const auto it = root.find("rememberProgress"); it != root.end() && it->is_boolean()) {
            settings.remember_progress = it->get<bool>();
        }
        if (const auto quality = json_string(root, "preferredQuality")) {
            const std::string trimmed = svc::trim_utf8(*quality);
            settings.preferred_quality = trimmed.empty() ? "auto" : trimmed;
        }
        if (const auto it = root.find("navAutoHide"); it != root.end() && it->is_boolean()) {
            settings.nav_auto_hide = it->get<bool>();
        }
        if (const auto it = root.find("navCollapsed"); it != root.end() && it->is_boolean()) {
            settings.nav_collapsed = it->get<bool>();
        }
    } catch (...) {
        return Settings{};
    }
    return settings;
}

std::string settings_to_json(const Settings& settings) {
    const json root = {
        {"baseUrl", settings.base_url},
        {"theme", settings.theme},
        {"rememberProgress", settings.remember_progress},
        {"preferredQuality", settings.preferred_quality},
        {"navAutoHide", settings.nav_auto_hide},
        {"navCollapsed", settings.nav_collapsed},
    };
    return root.dump(2);
}

std::string history_to_json(const std::vector<HistoryEntry>& history) {
    json array = json::array();
    for (const auto& entry : history) {
        json item = json::object();
        item["videoCode"] = entry.video_code;
        item["title"] = entry.title;
        item["coverUrl"] = entry.cover_url;
        if (entry.artist) item["artist"] = *entry.artist;
        if (entry.duration) item["duration"] = *entry.duration;
        item["positionSecs"] = entry.position_secs;
        item["durationSecs"] = entry.duration_secs;
        item["updatedAt"] = entry.updated_at;
        array.push_back(std::move(item));
    }
    return array.dump(2);
}

std::vector<HistoryEntry> load_history_file(const std::string& path) {
    std::vector<HistoryEntry> history;
    const auto text = svc::read_text_file(path);
    if (!text) return history;
    json root;
    try {
        root = json::parse(*text);
    } catch (...) {
        return history;
    }
    if (!root.is_array()) return history;

    for (const auto& item : root) {
        if (!item.is_object()) continue;
        try {
            const auto raw_code = json_string(item, "videoCode");
            if (!raw_code) continue;
            const std::string code = svc::trim_utf8(*raw_code);
            if (code.empty()) continue;
            HistoryEntry entry;
            entry.video_code = code;
            entry.title = json_string(item, "title").value_or("");
            entry.cover_url = json_string(item, "coverUrl").value_or("");
            if (const auto artist = json_string(item, "artist"); artist && !svc::trim_utf8(*artist).empty()) {
                entry.artist = *artist;
            }
            if (const auto duration = json_string(item, "duration"); duration && !svc::trim_utf8(*duration).empty()) {
                entry.duration = *duration;
            }
            entry.position_secs = json_double_or(item, "positionSecs", 0.0);
            if (!std::isfinite(entry.position_secs)) entry.position_secs = 0.0;
            entry.duration_secs = json_double_or(item, "durationSecs", 0.0);
            if (!std::isfinite(entry.duration_secs)) entry.duration_secs = 0.0;
            entry.updated_at = json_i64_or(item, "updatedAt", 0);
            history.push_back(std::move(entry));
        } catch (...) {
            // Skip malformed entries, keep the rest.
        }
    }
    std::stable_sort(history.begin(), history.end(),
                     [](const HistoryEntry& a, const HistoryEntry& b) { return a.updated_at > b.updated_at; });
    if (history.size() > svc::kMaxHistoryEntries) history.resize(svc::kMaxHistoryEntries);
    return history;
}

// ---------------------------------------------------------------------------------------------
// Search options assets (commands.rs::get_search_options)
// ---------------------------------------------------------------------------------------------

std::string embedded_search_asset(const std::string& file) {
    if (file == "genre.json") return std::string(svc::embedded::k_genres);
    if (file == "sort_option.json") return std::string(svc::embedded::k_sort);
    if (file == "release_date.json") return std::string(svc::embedded::k_dates);
    if (file == "duration.json") return std::string(svc::embedded::k_durations);
    if (file == "brands.json") return std::string(svc::embedded::k_brands);
    if (file == "tags.json") return std::string(svc::embedded::k_tags);
    return {};
}

std::optional<fs::path> locate_search_options_dir() {
    std::vector<fs::path> candidates;
    wchar_t buffer[32768];
    const DWORD length = GetModuleFileNameW(nullptr, buffer, 32768);
    if (length > 0 && length < 32768) {
        const fs::path exe_dir = fs::path(std::wstring(buffer, length)).parent_path();
        candidates.push_back(exe_dir / L"assets" / L"search_options");
        candidates.push_back(exe_dir.parent_path() / L"assets" / L"search_options");
        candidates.push_back(exe_dir.parent_path().parent_path() / L"assets" / L"search_options");
    }
    std::error_code ec;
    fs::path source = fs::path(svc::utf8_to_wide(__FILE__));
    if (source.is_relative()) source = fs::absolute(source, ec);
    if (!source.empty()) {
        candidates.push_back(source.parent_path().parent_path().parent_path() / L"assets" / L"search_options");
    }
    for (const auto& dir : candidates) {
        std::error_code probe;
        if (fs::is_regular_file(dir / L"tags.json", probe) && fs::is_regular_file(dir / L"genre.json", probe)) {
            return dir;
        }
    }
    return std::nullopt;
}

std::vector<OptionItem> parse_option_items(const json& value) {
    std::vector<OptionItem> items;
    if (!value.is_array()) return items;
    for (const auto& item : value) {
        if (!item.is_object()) continue;
        std::optional<std::string> label;
        if (const auto lang = item.find("lang"); lang != item.end() && lang->is_object()) {
            if (const auto zh = lang->find("zh-rCN"); zh != lang->end() && zh->is_string()) {
                label = zh->get<std::string>();
            }
        }
        if (!label) {
            if (const auto name = item.find("name"); name != item.end() && name->is_string()) {
                label = name->get<std::string>();
            }
        }
        if (!label) continue;
        std::string raw_key;
        if (const auto key = item.find("search_key"); key != item.end() && key->is_string()) {
            raw_key = key->get<std::string>();
        }
        const std::string option_value = raw_key == "全部" ? std::string() : raw_key;
        items.push_back(OptionItem{*label, option_value});
    }
    return items;
}

std::vector<OptionItem> parse_option_array(const json& root) {
    if (!root.is_array()) return {};
    return parse_option_items(root);
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// AppServices::Impl
// ---------------------------------------------------------------------------------------------

struct AppServices::Impl {
    std::string data_dir;
    std::string base_url = kDefaultBaseUrl;
    Settings settings;
    std::vector<HistoryEntry> history;
    SessionInfo session;
    std::optional<std::string> cf_clearance;
    // Declared before the downloader so it (and the HTTP client above) outlive its worker,
    // which may call cookie_header_for_url() while shutting down.
    mutable std::recursive_mutex mu;
    std::unique_ptr<HttpClient> http;
    std::unique_ptr<DownloadManager> downloads;

    // ---- paths / persistence ----
    std::string settings_path() const { return path_in(data_dir, L"settings.json"); }
    std::string history_path() const { return path_in(data_dir, L"history.json"); }
    std::string cookies_path() const { return path_in(data_dir, L"cookies.json"); }

    void persist_settings() { write_or_throw(settings_path(), settings_to_json(settings)); }
    void persist_history() { write_or_throw(history_path(), history_to_json(history)); }

    // ---- HTTP helpers ----
    struct Page {
        std::string html;
        std::string final_url;
    };

    static SessionInfo session_from_home(const HomePage& home) {
        SessionInfo info;
        if (home.user_id) {
            info.logged_in = true;
            info.user_id = home.user_id;
            info.username = home.username;
            info.avatar_url = home.avatar_url;
        }
        return info;
    }

    Page fetch_html(const std::string& url) {
        HttpRequest request;
        request.method = "GET";
        request.url = url;
        request.headers = {
            {"Accept", "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8"},
            {"Accept-Language", "zh-CN,zh;q=0.9,zh-TW;q=0.8"},
        };
        HttpResponse response = http->send(request);
        check_http_status(response);
        Page page;
        page.html = std::move(response.body);
        page.final_url = response.final_url;
        return page;
    }

    SessionInfo refresh_session_impl() {
        const Page page = fetch_html(base_url + "/");
        HomePage home = parser::parse_home(page.html, page.final_url);
        session = session_from_home(home);
        return session;
    }

    SessionInfo current_session() {
        if (session.logged_in && session.user_id) return session;
        const SessionInfo fresh = refresh_session_impl();
        if (!fresh.logged_in || !fresh.user_id) throw AppError::auth("请先登录 Hanime1 账号。");
        return fresh;
    }

    std::string submit_form(const std::string& path, const std::string& csrf_token,
                            const std::vector<std::pair<std::string, std::string>>& fields, bool allow_500) {
        const std::string csrf = svc::trim_utf8(csrf_token);
        if (csrf.empty()) throw AppError::auth("登录状态已过期，请重新登录。");

        HttpRequest request;
        request.method = "POST";
        request.url = join_url(base_url, path);
        request.headers = {
            {"X-CSRF-TOKEN", csrf},
            {"Accept", "text/html,application/xhtml+xml,application/json;q=0.9,*/*;q=0.8"},
            {"Referer", base_url + "/"},
        };
        request.form = fields;

        HttpResponse response;
        try {
            response = http->send(request);
        } catch (const AppError& error) {
            throw AppError::network("操作请求失败：" + error.message());
        }
        if (response.cf_challenge) throw_cf();
        if (svc::is_login_url(response.final_url) || response.status == 401 || response.status == 419) {
            throw AppError::auth("登录状态已过期，请重新登录。");
        }
        if (response.status == 403) {
            throw AppError::blocked("站点拒绝了本次操作（HTTP 403），可能触发了访问限制，请稍后再试。");
        }
        const bool success = response.status >= 200 && response.status < 300;
        if (!success && !(allow_500 && response.status == 500)) {
            throw AppError::network("操作失败（HTTP " + std::to_string(response.status) + "）。");
        }
        if (const auto message = parser::extract_error_message(response.body)) {
            throw AppError::invalid(*message);
        }
        return response.body;
    }

    void submit_delete(const std::string& path, const std::string& csrf_token,
                       const std::optional<std::vector<std::pair<std::string, std::string>>>& fields,
                       bool accept_json) {
        const std::string csrf = svc::trim_utf8(csrf_token);
        if (csrf.empty()) throw AppError::auth("登录状态已过期，请重新登录。");

        HttpRequest request;
        request.method = "DELETE";
        request.url = join_url(base_url, path);
        request.headers = {
            {"X-CSRF-TOKEN", csrf},
            {"Referer", base_url + "/"},
            {"Accept", accept_json ? "application/json" : "*/*"},
        };
        if (fields) request.form = *fields;

        HttpResponse response;
        try {
            response = http->send(request);
        } catch (const AppError& error) {
            throw AppError::network("操作请求失败：" + error.message());
        }
        if (response.cf_challenge) throw_cf();
        if (svc::is_login_url(response.final_url) || response.status == 401 || response.status == 419) {
            throw AppError::auth("登录状态已过期，请重新登录。");
        }
        if (response.status < 200 || response.status >= 300) {
            throw AppError::network("操作失败（HTTP " + std::to_string(response.status) + "）。");
        }
        if (accept_json) {
            bool confirmed = false;
            try {
                const json payload = json::parse(response.body);
                if (payload.is_object()) {
                    if (const auto it = payload.find("success"); it != payload.end() && it->is_boolean()) {
                        confirmed = it->get<bool>();
                    }
                }
            } catch (...) {
                confirmed = false;
            }
            if (!confirmed) throw AppError::network("服务器未确认删除操作，请稍后重试。");
        }
    }

    // ---- comment helpers (comments.rs) ----
    std::string ensure_page_session(const std::string& csrf_token, const std::optional<std::string>& expected_user) {
        const SessionInfo cached = session;
        const std::string token = svc::validate_csrf(csrf_token);
        if (!cached.logged_in || !cached.user_id) throw AppError::auth("登录状态已过期，请重新登录。");
        if (expected_user && (!cached.user_id || *cached.user_id != *expected_user)) {
            throw AppError::auth("账号或评论会话已变化，请刷新评论后重试。");
        }
        return token;
    }

    json post_comment_action(const std::string& path, const std::string& csrf_token,
                             const std::vector<std::pair<std::string, std::string>>& fields) {
        const std::string token = ensure_page_session(csrf_token, std::nullopt);
        HttpRequest request;
        request.method = "POST";
        request.url = join_url(base_url, path);
        request.headers = {
            {"Content-Type", "application/x-www-form-urlencoded; charset=UTF-8"},
            {"X-CSRF-TOKEN", token},
            {"Accept", "application/json"},
            {"Referer", base_url + "/"},
            {"Origin", base_url},
        };
        request.form = fields;

        HttpResponse response;
        try {
            response = http->send(request);
        } catch (const AppError& error) {
            throw AppError::network(error.message());
        }
        if (response.status == 401 || response.status == 419 || svc::is_login_url(response.final_url)) {
            throw AppError::auth("登录状态已过期，请重新登录。");
        }
        if (response.status == 404 || response.status == 405) {
            throw AppError::parse("评论接口已变化，请稍后重试。");
        }
        if (response.status == 422) {
            const auto reason = parser::extract_api_error(response.body);
            throw AppError::invalid(reason.value_or("站点未能完成这次评论操作，请稍后重试。"));
        }
        check_http_status(response);

        const std::string& text = response.body;
        json payload;
        bool parsed = true;
        try {
            payload = json::parse(text);
        } catch (...) {
            parsed = false;
        }
        if (!parsed) {
            const bool success = response.status >= 200 && response.status < 300;
            if (success) {
                if (const auto reason = parser::extract_api_error(text)) throw AppError::invalid(*reason);
            }
            throw AppError::parse("评论服务没有返回可确认的结果，请刷新后重试。");
        }
        if (payload.is_object()) {
            const auto success_it = payload.find("success");
            if (success_it != payload.end()) {
                if (json_falsey_success(*success_it)) {
                    throw AppError::invalid("站点未能完成这次评论操作，请稍后重试。");
                }
            } else if (payload.find("error") != payload.end()) {
                throw AppError::invalid("站点未能完成这次评论操作，请稍后重试。");
            }
        }
        return payload;
    }

    static CommentPosted parse_created(const json& payload, bool reply) {
        const char* fail_message = reply ? "站点未能确认回复已发送，请刷新评论后重试。"
                                         : "站点未能确认评论已发送，请刷新评论后重试。";
        if (!payload.is_object()) throw AppError::parse("评论服务没有返回可确认的结果，请刷新评论后重试。");
        if (const auto error_it = payload.find("error"); error_it != payload.end() && !error_it->is_null()) {
            throw AppError::invalid(fail_message);
        }
        if (const auto success_it = payload.find("success");
            success_it != payload.end() && json_falsey_success(*success_it)) {
            throw AppError::invalid(fail_message);
        }

        CommentPosted result = parser::parse_posted_comment(payload.dump(), reply);
        if (reply && result.comment && !result.comment->id && !result.comment->reply_target_id) {
            result.comment.reset();
        }
        if (!result.comment) {
            const char* key = reply ? "replies" : "single_video_comment";
            static const char* kFields[] = {"html", "comment_html", "single_video_comment", "reply", "comment"};
            for (const char* field : kFields) {
                const auto field_it = payload.find(field);
                if (field_it == payload.end() || !field_it->is_string()) continue;
                json object = payload;
                object[key] = field_it->get<std::string>();
                CommentPosted parsed = parser::parse_posted_comment(object.dump(), reply);
                const bool identified =
                    parsed.comment && (!reply || parsed.comment->id || parsed.comment->reply_target_id);
                if (identified) {
                    result = std::move(parsed);
                    break;
                }
            }
        }
        if (!result.comment && !result.comment_count) {
            const auto success_it = payload.find("success");
            const bool confirmed = success_it != payload.end() && success_it->is_boolean() && success_it->get<bool>();
            if (!confirmed) throw AppError::invalid(fail_message);
        }
        return result;
    }
};

// ---------------------------------------------------------------------------------------------
// AppServices
// ---------------------------------------------------------------------------------------------

AppServices::AppServices(std::string dataDir) : impl_(std::make_unique<Impl>()) {
    Impl& d = *impl_;
    d.data_dir = resolve_data_dir(dataDir);

    {
        std::error_code ec;
        const fs::path dir(svc::utf8_to_wide(d.data_dir));
        fs::create_directories(dir, ec);
        std::error_code check;
        if (!fs::is_directory(dir, check)) throw AppError::internal("无法创建应用数据目录。");
    }

    d.settings = load_settings_file(d.settings_path());
    d.base_url = d.settings.base_url;
    d.history = load_history_file(d.history_path());
    d.http = std::make_unique<HttpClient>(d.cookies_path());

    for (const auto& cookie : d.http->export_cookies()) {
        if (cookie.name == "cf_clearance" && !cookie.value.empty()) d.cf_clearance = cookie.value;
    }
    d.downloads = std::make_unique<DownloadManager>(
        d.data_dir,
        [this](const std::string& url) { return cookie_header_for_url(url); },
        [this]() { return base_url() + "/"; });
}

AppServices::~AppServices() = default;

std::string AppServices::data_dir() const {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    return impl_->data_dir;
}

std::string AppServices::base_url() const {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    return impl_->base_url;
}

std::string AppServices::origin() const {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    return impl_->base_url;
}

SessionInfo AppServices::session() const {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    return impl_->session;
}

SessionInfo AppServices::refresh_session() {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    return impl_->refresh_session_impl();
}

Settings AppServices::get_settings() const {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    return impl_->settings;
}

Settings AppServices::save_settings(const Settings& next) {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    Impl& d = *impl_;

    Settings saved;
    saved.base_url = svc::normalize_base_url(next.base_url);
    saved.theme = (next.theme == "light" || next.theme == "dark") ? next.theme : "system";
    const std::string quality = svc::trim_utf8(next.preferred_quality);
    saved.preferred_quality = quality.empty() ? "auto" : quality;
    saved.remember_progress = next.remember_progress;
    saved.nav_auto_hide = next.nav_auto_hide;
    saved.nav_collapsed = next.nav_collapsed;

    const std::string previous_base = d.base_url;
    // Persist first: a failed write leaves the in-memory state untouched.
    write_or_throw(d.settings_path(), settings_to_json(saved));
    d.settings = saved;
    d.base_url = saved.base_url;

    if (saved.base_url != previous_base) {
        d.session = SessionInfo{};
        try {
            d.refresh_session_impl();
        } catch (const AppError&) {
            // Reference logs and ignores refresh failures after switching the base URL.
        }
    }
    return saved;
}

SessionInfo AppServices::login(const std::string& email, const std::string& password) {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    Impl& d = *impl_;

    const std::string email_trimmed = svc::trim_utf8(email);
    if (email_trimmed.empty()) throw AppError::invalid("请输入邮箱地址。");
    if (password.empty()) throw AppError::invalid("请输入密码。");

    const std::string login_url = join_url(d.base_url, "login");
    const Impl::Page page = d.fetch_html(login_url);
    if (!svc::is_login_url(page.final_url)) {
        const SessionInfo existing = d.refresh_session_impl();
        if (existing.logged_in) return existing;
        throw AppError::auth("当前会话已失效，请重试或使用网页登录。");
    }

    const auto token = parser::extract_token_from_login_page(page.html);
    if (!token) throw AppError::parse("未能从登录页面获取安全令牌，请稍后重试。");

    HttpRequest request;
    request.method = "POST";
    request.url = login_url;
    request.headers = {
        {"Referer", login_url},
        {"Origin", d.base_url},
        {"X-CSRF-TOKEN", *token},
    };
    request.form = {
        {"_token", *token},
        {"email", email_trimmed},
        {"password", password},
    };

    HttpResponse response;
    try {
        response = d.http->send(request);
    } catch (const AppError& error) {
        if (error.message() == "请求超时，请检查网络连接后重试。") {
            throw AppError::network("登录请求超时，请检查网络连接后重试。");
        }
        if (error.message() == "无法连接到站点，请检查网络连接或设置中的站点地址。") {
            throw AppError::network(error.message());
        }
        throw AppError::network("登录请求失败：" + error.message());
    }

    if (response.cf_challenge) throw_cf();
    if (response.status == 403 || response.status == 429) {
        throw AppError::blocked("站点返回了 HTTP " + std::to_string(response.status) +
                                "，可能触发了访问限制（Cloudflare / IP 限制）。请稍后再试，或使用网页登录。");
    }
    if (response.status == 419) throw AppError::auth("登录表单已过期，请重试。");
    if (response.status < 200 || response.status >= 300) {
        throw AppError::network("登录请求失败（HTTP " + std::to_string(response.status) + "）。");
    }
    if (svc::is_login_url(response.final_url)) throw AppError::auth("邮箱或密码不正确，请检查后重试。");

    const SessionInfo refreshed = d.refresh_session_impl();
    if (!refreshed.logged_in) throw AppError::auth("登录未成功，请检查邮箱和密码后重试。");
    return refreshed;
}

SessionInfo AppServices::login_with_cookies(const std::vector<CookieInput>& cookies) {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    Impl& d = *impl_;
    const std::string host = svc::url_host(d.base_url);

    for (const auto& cookie : cookies) {
        if (cookie.name != "cf_clearance" || cookie.value.empty()) continue;
        std::string domain;
        for (const char ch : cookie.domain) {
            if (ch == '.' && domain.empty()) continue;
            domain += (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
        }
        while (!domain.empty() && domain.back() == '.') domain.pop_back();
        if (domain.empty() || CookieJar::domain_matches(host, domain, false)) {
            d.cf_clearance = cookie.value;
        }
    }

    d.http->import_cookies(cookies, host);
    try {
        return d.refresh_session_impl();
    } catch (const AppError&) {
        // Reference finalize_login: import failures to refresh fall back to the cached session.
        return d.session;
    }
}

std::vector<CookieInput> AppServices::export_cookies() const {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    return impl_->http->export_cookies();
}

std::string AppServices::cookie_header_for_url(const std::string& url) const {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    const std::string host = svc::url_host(url);
    if (host.empty()) return {};
    std::string lower_url = url;
    for (char& ch : lower_url) {
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    }
    const bool https = lower_url.rfind("https://", 0) == 0;
    std::string path = "/";
    const size_t scheme = url.find("://");
    if (scheme != std::string::npos) {
        const size_t slash = url.find('/', scheme + 3);
        if (slash != std::string::npos) {
            const size_t q = url.find_first_of("?#", slash);
            path = url.substr(slash, q == std::string::npos ? std::string::npos : q - slash);
            if (path.empty()) path = "/";
        }
    }
    const std::int64_t now = svc::now_seconds();
    std::string header;
    for (const auto& cookie : impl_->http->export_cookies()) {
        if (cookie.value.empty()) continue;
        if (cookie.expires != 0 && cookie.expires <= now) continue;
        if (cookie.secure && !https) continue;
        if (!CookieJar::domain_matches(host, cookie.domain, false)) continue;
        if (!CookieJar::path_matches(path, cookie.path)) continue;
        if (!header.empty()) header += "; ";
        header += cookie.name;
        header += '=';
        header += cookie.value;
    }
    return header;
}

SessionInfo AppServices::logout() {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    Impl& d = *impl_;
    d.http->clear_auth_cookies();
    d.session = SessionInfo{};

    if (d.cf_clearance && !d.cf_clearance->empty()) {
        bool present = false;
        for (const auto& cookie : d.http->export_cookies()) {
            if (cookie.name == "cf_clearance") {
                present = true;
                break;
            }
        }
        if (!present) {
            CookieInput clearance;
            clearance.name = "cf_clearance";
            clearance.value = *d.cf_clearance;
            clearance.path = "/";
            clearance.secure = true;
            clearance.http_only = true;
            clearance.expires = 0;
            d.http->import_cookies({clearance}, svc::url_host(d.base_url));
        }
    }
    return d.session;
}

void AppServices::set_cloudflare_solver(CloudflareSolver solver) {
    if (!impl_ || !impl_->http) return;
    if (!solver) {
        impl_->http->set_cloudflare_handler(nullptr);
        return;
    }
    impl_->http->set_cloudflare_handler(
        [solver = std::move(solver)](const std::string& url, const std::string& method) {
            return solver(url, method);
        });
}

HomePage AppServices::get_home() {
    Impl& d = *impl_;
    // Fetch outside the service mutex: the homepage request runs concurrently with window
    // construction, and UI callers such as session()/get_settings() must not block behind a
    // slow network transfer. The HTTP client serialises transfers internally.
    std::string base;
    {
        std::lock_guard<std::recursive_mutex> lock(d.mu);
        base = d.base_url;
    }
    const Impl::Page page = d.fetch_html(base + "/");
    HomePage home = parser::parse_home(page.html, page.final_url);
    {
        std::lock_guard<std::recursive_mutex> lock(d.mu);
        // A concurrent base-URL change must not have its session overwritten by this stale fetch.
        if (d.base_url == base) d.session = Impl::session_from_home(home);
    }
    return home;
}

SearchResult AppServices::search(const SearchParams& params) {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    Impl& d = *impl_;

    const uint32_t page_number = std::max<uint32_t>(1, params.page);
    std::string url = join_url(d.base_url, "search");
    url = svc::append_query(std::move(url), "page", std::to_string(page_number));
    const auto add_optional = [&url](const char* key, const std::optional<std::string>& value) {
        if (!value) return;
        const std::string trimmed = svc::trim_utf8(*value);
        if (!trimmed.empty()) url = svc::append_query(std::move(url), key, trimmed);
    };
    add_optional("query", params.query);
    add_optional("genre", params.genre);
    add_optional("sort", params.sort);
    if (params.broad) url = svc::append_query(std::move(url), "broad", "on");
    add_optional("date", params.date);
    add_optional("duration", params.duration);
    for (const auto& tag : params.tags) {
        const std::string trimmed = svc::trim_utf8(tag);
        if (!trimmed.empty()) url = svc::append_query(std::move(url), "tags[]", trimmed);
    }
    for (const auto& brand : params.brands) {
        const std::string trimmed = svc::trim_utf8(brand);
        if (!trimmed.empty()) url = svc::append_query(std::move(url), "brands[]", trimmed);
    }

    const Impl::Page page = d.fetch_html(url);
    return parser::parse_search(page.html, page.final_url, page_number);
}

ArtistSearchResult AppServices::search_artists(const std::string& query, uint32_t page,
                                               const std::string& genre, const std::string& sort) {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    Impl& d = *impl_;

    const uint32_t page_number = std::max<uint32_t>(1, page);
    std::string url = join_url(d.base_url, "search");
    url = svc::append_query(std::move(url), "query", svc::trim_utf8(query));
    url = svc::append_query(std::move(url), "type", "artist");
    url = svc::append_query(std::move(url), "page", std::to_string(page_number));
    const auto add_optional = [&url](const char* key, const std::string& value) {
        const std::string trimmed = svc::trim_utf8(value);
        if (!trimmed.empty()) url = svc::append_query(std::move(url), key, trimmed);
    };
    add_optional("genre", genre);
    add_optional("sort", sort);
    const Impl::Page fetched = d.fetch_html(url);
    return parser::parse_artist_search(fetched.html, fetched.final_url, page_number);
}

HanimeVideo AppServices::get_video(const std::string& video_code) {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    Impl& d = *impl_;

    const std::string raw = svc::trim_utf8(video_code);
    if (raw.empty()) throw AppError::invalid("视频代码不能为空。");
    const std::string code = parser::video_code_from(raw).value_or(raw);
    std::string url = join_url(d.base_url, "watch");
    url = svc::append_query(std::move(url), "v", code);
    const Impl::Page page = d.fetch_html(url);
    if (svc::is_login_url(page.final_url)) throw AppError::auth("访问该视频需要登录，请先登录 Hanime1 账号。");
    return parser::parse_video(page.html, page.final_url);
}

UserPage AppServices::get_user(const std::string& user_id, uint32_t page, UserSection section,
                               UserSort sort, UserFilter filter) {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    Impl& d = *impl_;

    std::string id = svc::trim_utf8(user_id);
    if (id.empty()) throw AppError::invalid("用户 ID 不能为空。");
    // Accept a full homepage URL as well as the bare numeric id.
    if (id.find("://") != std::string::npos) {
        const std::string marker = "/user/";
        const size_t pos = id.find(marker);
        if (pos != std::string::npos) {
            id = id.substr(pos + marker.size());
            id = id.substr(0, id.find_first_of("/?#"));
        }
    }
    if (id.empty() || id.find_first_not_of("0123456789") != std::string::npos) {
        throw AppError::invalid("无效的用户 ID。");
    }
    const uint32_t page_number = std::max<uint32_t>(1, page);
    std::string path = "user/" + id;
    std::string sort_key = "latest";
    if (sort == UserSort::Popular) {
        sort_key = "popular";
    } else if (sort == UserSort::Oldest) {
        sort_key = "oldest";
    }
    if (section == UserSection::Videos) {
        path += "/uploaded";
    } else if (section == UserSection::Playlists) {
        path += "/playlists";
    } else if (section == UserSection::Histories) {
        path += "/histories";
    } else if (section == UserSection::Favorites) {
        path += "/saves";
    } else if (section == UserSection::Likes) {
        path += "/likes";
    } else if (section == UserSection::Comments) {
        path += "/comments";
    }
    std::string url = join_url(d.base_url, path);
    if (section != UserSection::Home) {
        url = svc::append_query(std::move(url), "sort", sort_key);
    }
    if (section == UserSection::Likes || section == UserSection::Comments) {
        const char* sub = "all";
        if (filter == UserFilter::Video) sub = "video";
        else if (filter == UserFilter::Comment) sub = "comment";
        else if (filter == UserFilter::Reply) sub = "reply";
        url = svc::append_query(std::move(url), "sub", sub);
    }
    url = svc::append_query(std::move(url), "page", std::to_string(page_number));
    const Impl::Page result = d.fetch_html(url);
    if (svc::is_login_url(result.final_url)) throw AppError::auth("请先登录后再查看该用户主页。");
    return parser::parse_user_page(result.html, result.final_url, page_number);
}

SearchOptions AppServices::get_search_options() {
    const auto dir = locate_search_options_dir();
    auto read_asset = [&](const wchar_t* file, const char* fallback) -> std::string {
        if (dir) {
            const std::string path = svc::wide_to_utf8((*dir / file).wstring());
            if (const auto text = svc::read_text_file(path)) {
                if (!svc::trim_ascii(*text).empty()) return *text;
            }
        }
        return std::string(fallback);
    };
    auto ensure_array = [](std::string raw, const std::string& fallback) -> std::string {
        try {
            const json parsed = json::parse(raw);
            if (parsed.is_array()) return raw;
        } catch (...) {
        }
        return fallback;
    };
    auto ensure_object = [](std::string raw, const std::string& fallback) -> std::string {
        try {
            const json parsed = json::parse(raw);
            if (parsed.is_object()) return raw;
        } catch (...) {
        }
        return fallback;
    };

    const std::string genre = ensure_array(read_asset(L"genre.json", svc::embedded::k_genres.data()),
                                          embedded_search_asset("genre.json"));
    const std::string sort = ensure_array(read_asset(L"sort_option.json", svc::embedded::k_sort.data()),
                                         embedded_search_asset("sort_option.json"));
    const std::string dates =
        ensure_array(read_asset(L"release_date.json", svc::embedded::k_dates.data()), embedded_search_asset("release_date.json"));
    const std::string durations =
        ensure_array(read_asset(L"duration.json", svc::embedded::k_durations.data()), embedded_search_asset("duration.json"));
    const std::string brands = ensure_array(read_asset(L"brands.json", svc::embedded::k_brands.data()),
                                           embedded_search_asset("brands.json"));
    const std::string tags_raw = ensure_object(read_asset(L"tags.json", svc::embedded::k_tags.data()),
                                               embedded_search_asset("tags.json"));

    const auto parse_root = [](const std::string& raw) -> json {
        try {
            return json::parse(raw);
        } catch (...) {
            return json();
        }
    };

    SearchOptions options;
    options.genres = parse_option_array(parse_root(genre));
    options.sort = parse_option_array(parse_root(sort));
    options.dates = parse_option_array(parse_root(dates));
    options.durations = parse_option_array(parse_root(durations));
    options.brands = parse_option_array(parse_root(brands));

    json tags_root;
    try {
        tags_root = json::parse(tags_raw);
    } catch (const std::exception& error) {
        throw AppError::internal(std::string("内置搜索选项解析失败：") + error.what());
    }
    if (!tags_root.is_object()) throw AppError::internal("内置搜索选项解析失败：标签数据格式不正确。");

    static const std::pair<const char*, const char*> kTagGroups[] = {
        {"video_attributes", "影片属性"},
        {"character_relationships", "角色关系"},
        {"characteristics", "特征"},
        {"appearance_and_figure", "外貌与身材"},
        {"story_location", "故事地点"},
        {"story_plot", "故事剧情"},
        {"sex_positions", "性爱姿势"},
    };
    for (const auto& [key, label] : kTagGroups) {
        const auto it = tags_root.find(key);
        if (it == tags_root.end() || !it->is_array()) continue;
        std::vector<OptionItem> items = parse_option_items(*it);
        if (items.empty()) continue;
        options.tags.push_back(TagGroup{label, std::move(items)});
    }
    return options;
}

MyListResult AppServices::get_my_list(const std::string& kind, std::optional<uint32_t> page) {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    Impl& d = *impl_;

    const SessionInfo current = d.current_session();
    if (!current.user_id) throw AppError::auth("请先登录 Hanime1 账号。");

    std::string mapped;
    if (kind == "likes" || kind == "favorites" || kind == "fav") {
        mapped = "likes";
    } else if (kind == "saves" || kind == "watch_later" || kind == "watchLater") {
        mapped = "saves";
    } else {
        throw AppError::invalid("未知的列表类型。");
    }
    const uint32_t page_number = std::max<uint32_t>(1, page.value_or(1));
    std::string url = join_url(d.base_url, "user/" + *current.user_id + "/" + mapped);
    url = svc::append_query(std::move(url), "page", std::to_string(page_number));

    const Impl::Page result = d.fetch_html(url);
    if (svc::is_login_url(result.final_url)) throw AppError::auth("登录状态已过期，请重新登录。");
    return parser::parse_my_list(result.html, result.final_url);
}

MyListResult AppServices::get_online_history(std::optional<uint32_t> page, std::optional<std::string> sort) {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    Impl& d = *impl_;

    const SessionInfo current = d.current_session();
    if (!current.user_id) throw AppError::auth("请先登录 Hanime1 账号。");

    std::string sort_key = "latest";
    if (sort) {
        if (*sort == "popular") {
            sort_key = "popular";
        } else if (*sort == "oldest") {
            sort_key = "oldest";
        }
    }
    const uint32_t page_number = std::max<uint32_t>(1, page.value_or(1));
    std::string url = join_url(d.base_url, "user/" + *current.user_id + "/histories");
    url = svc::append_query(std::move(url), "sort", sort_key);
    url = svc::append_query(std::move(url), "page", std::to_string(page_number));

    const Impl::Page result = d.fetch_html(url);
    if (svc::is_login_url(result.final_url)) throw AppError::auth("登录状态已过期，请重新登录。");
    return parser::parse_my_list(result.html, result.final_url);
}

MyListResult AppServices::get_playlist(const std::string& list_code, std::optional<uint32_t> page) {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    Impl& d = *impl_;

    const uint32_t page_number = std::max<uint32_t>(1, page.value_or(1));
    std::string url = join_url(d.base_url, "playlist");
    url = svc::append_query(std::move(url), "list", svc::trim_utf8(list_code));
    url = svc::append_query(std::move(url), "page", std::to_string(page_number));

    const Impl::Page result = d.fetch_html(url);
    if (svc::is_login_url(result.final_url)) throw AppError::auth("登录状态已过期，请重新登录。");
    return parser::parse_playlist_page(result.html, result.final_url);
}

PlaylistsResult AppServices::get_playlists(std::optional<uint32_t> page) {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    Impl& d = *impl_;

    const SessionInfo current = d.current_session();
    if (!current.user_id) throw AppError::auth("请先登录 Hanime1 账号。");
    const uint32_t page_number = std::max<uint32_t>(1, page.value_or(1));
    std::string url = join_url(d.base_url, "user/" + *current.user_id + "/playlists");
    url = svc::append_query(std::move(url), "page", std::to_string(page_number));

    const Impl::Page result = d.fetch_html(url);
    if (svc::is_login_url(result.final_url)) throw AppError::auth("登录状态已过期，请重新登录。");
    return parser::parse_playlist_summaries(result.html, result.final_url);
}

UserAccount AppServices::get_user_account() {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    Impl& d = *impl_;

    const SessionInfo current = d.current_session();
    if (!current.user_id) throw AppError::auth("请先登录 Hanime1 账号。");
    const std::string url = join_url(d.base_url, "user/" + *current.user_id + "/edit");
    const Impl::Page result = d.fetch_html(url);
    if (svc::is_login_url(result.final_url)) throw AppError::auth("登录状态已过期，请重新登录。");
    return parser::parse_user_account(result.html, result.final_url);
}

void AppServices::set_favorite(const std::string& video_code, bool favorite, const std::string& csrf_token,
                               std::optional<std::string> user_id) {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    const std::string code = parser::video_code_from(video_code).value_or(video_code);
    // The site's /like endpoint is a toggle rather than an idempotent setter: like-status
    // carries the *current* state ("1" = liked, "" = not liked), so it has to be the inverse
    // of the desired state. Desktop sends the current state (isFav) the same way; sending the
    // target state here ("1" while not yet liked) makes the server treat it as a removal and
    // nothing changes.
    const std::vector<std::pair<std::string, std::string>> fields = {
        {"like-foreign-id", code},
        {"like-status", favorite ? "" : "1"},
        {"_token", svc::trim_utf8(csrf_token)},
        {"like-user-id", user_id.value_or("")},
        {"like-is-positive", "1"},
    };
    impl_->submit_form("like", csrf_token, fields, false);
}

void AppServices::rate_video(const std::string& video_code, bool is_positive, bool like_status,
                             bool unlike_status, int64_t likes_count, int64_t unlikes_count,
                             const std::string& csrf_token, std::optional<std::string> user_id) {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    const std::string code = parser::video_code_from(video_code).value_or(video_code);
    if (code.empty()) throw AppError::invalid("视频代码不能为空。");
    const std::vector<std::pair<std::string, std::string>> fields = {
        {"like-foreign-id", code},
        {"like-is-positive", is_positive ? "1" : "0"},
        {"like-status", like_status ? "1" : ""},
        {"unlike-status", unlike_status ? "1" : ""},
        {"likes-count", std::to_string(std::max<int64_t>(0, likes_count))},
        {"unlikes-count", std::to_string(std::max<int64_t>(0, unlikes_count))},
        {"_token", svc::trim_utf8(csrf_token)},
        {"like-user-id", user_id.value_or("")},
    };
    impl_->submit_form("like", csrf_token, fields, false);
}

void AppServices::set_my_list(const std::string& list_code, const std::string& video_code, bool checked,
                              const std::string& csrf_token) {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    const std::vector<std::pair<std::string, std::string>> fields = {
        {"_token", svc::trim_utf8(csrf_token)},
        {"input_id", list_code},
        {"video_id", video_code},
        {"is_checked", checked ? "true" : "false"},
        {"user_id", ""},
    };
    impl_->submit_form("save", csrf_token, fields, false);
}

void AppServices::subscribe_artist(const std::string& user_id, const std::string& artist_id, bool subscribe,
                                   const std::string& csrf_token) {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    const std::string uid = svc::trim_utf8(user_id);
    const std::string aid = svc::trim_utf8(artist_id);
    if (uid.empty() || aid.empty()) throw AppError::invalid("无法识别要订阅的作者。");
    const std::vector<std::pair<std::string, std::string>> fields = {
        {"_token", svc::trim_utf8(csrf_token)},
        {"subscribe-user-id", uid},
        {"subscribe-artist-id", aid},
        // Same fields as Android's HanimeSubscriptionService: the endpoint toggles the
        // relation, so the current state goes out ("1" means subscribed, "" not subscribed).
        {"subscribe-status", subscribe ? "" : "1"},
    };
    impl_->submit_form("subscribe", csrf_token, fields, false);
}

void AppServices::create_playlist(const std::string& video_code, const std::string& title,
                                  const std::string& description, const std::string& csrf_token) {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    const std::string trimmed_title = svc::trim_utf8(title);
    if (trimmed_title.empty()) throw AppError::invalid("播放列表名称不能为空。");
    const std::vector<std::pair<std::string, std::string>> fields = {
        {"_token", svc::trim_utf8(csrf_token)},
        {"create-playlist-video-id", video_code},
        {"playlist-title", trimmed_title},
        {"playlist-description", svc::trim_utf8(description)},
    };
    impl_->submit_form("createPlaylist", csrf_token, fields, true);
}

void AppServices::delete_playlist_item(const std::string& item_id, const std::string& csrf_token) {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    const std::string item = svc::trim_utf8(item_id);
    if (item.empty() || item.find('/') != std::string::npos || item.find('?') != std::string::npos) {
        throw AppError::invalid("无效的列表项 ID。");
    }
    impl_->submit_delete("playlist/items/" + item, csrf_token, std::nullopt, true);
}

void AppServices::delete_online_history(const std::string& video_code, const std::string& csrf_token) {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    const std::string code = parser::video_code_from(video_code).value_or(video_code);
    if (code.empty() || code.find('/') != std::string::npos) throw AppError::invalid("无效的视频代码。");
    const std::vector<std::pair<std::string, std::string>> fields = {{"tab", "histories"}};
    impl_->submit_delete("user/tab-item/" + code, csrf_token, fields, false);
}

CommentPage AppServices::get_comment_page(const std::string& video_code, std::optional<uint32_t> offset) {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    Impl& d = *impl_;

    const std::string code = parser::comment_code(video_code);
    std::string url = join_url(d.base_url, "loadComment");
    url = svc::append_query(std::move(url), "type", "video");
    url = svc::append_query(std::move(url), "id", code);
    if (offset && *offset != 0) url = svc::append_query(std::move(url), "offset", std::to_string(*offset));

    HttpRequest request;
    request.method = "GET";
    request.url = url;
    request.headers = {
        {"Accept", "application/json"},
        {"Referer", d.base_url + "/"},
    };
    const HttpResponse response = d.http->send(request);
    if (svc::is_login_url(response.final_url)) throw AppError::auth("请先登录后查看评论。");
    check_http_status(response);
    return parser::parse_comment_page(response.body);
}

std::vector<VideoComment> AppServices::get_comment_replies(const std::string& parent_id) {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    Impl& d = *impl_;

    if (!svc::is_positive_id(parent_id)) throw AppError::invalid("无法识别要查看回复的评论。");
    if (d.session.logged_in && !d.session.user_id) {
        throw AppError::auth("登录状态已过期，请重新登录后查看回复。");
    }

    std::string url = join_url(d.base_url, "loadReplies");
    url = svc::append_query(std::move(url), "id", parent_id);
    HttpRequest request;
    request.method = "GET";
    request.url = url;
    request.headers = {
        {"Accept", "application/json"},
        {"Referer", d.base_url + "/"},
    };
    const HttpResponse response = d.http->send(request);
    if (svc::is_login_url(response.final_url)) throw AppError::auth("请先登录后查看回复。");
    check_http_status(response);

    const std::string trimmed = svc::trim_utf8(response.body);
    if (!trimmed.empty() && trimmed.front() == '<') {
        const auto reason = parser::extract_api_error(response.body);
        throw AppError::auth(reason.value_or("评论会话已失效，请重新登录后查看回复。"));
    }
    return parser::parse_comment_replies(response.body);
}

CommentPosted AppServices::post_comment(const std::string& video_code, const std::string& csrf_token,
                                       const std::string& user_id, const std::string& text) {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    Impl& d = *impl_;

    const std::string body = svc::comment_text(text, true);
    const std::string code = parser::comment_code(video_code);
    const std::string uid = svc::trim_utf8(user_id);
    if (!svc::is_positive_id(uid)) throw AppError::invalid("当前登录用户与评论会话不匹配，请重新加载评论。");
    const std::string token = d.ensure_page_session(csrf_token, uid);
    const json payload = d.post_comment_action("createComment", token,
                                               {
                                                   {"_token", token},
                                                   {"comment-user-id", uid},
                                                   {"comment-type", "video"},
                                                   {"comment-foreign-id", code},
                                                   {"comment-text", body},
                                                   {"comment-count", "1"},
                                               });
    return Impl::parse_created(payload, false);
}

CommentPosted AppServices::reply_comment(const std::string& parent_id, const std::string& csrf_token,
                                         const std::string& text) {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    Impl& d = *impl_;

    const std::string body = svc::comment_text(text, true);
    const std::string parent = svc::trim_utf8(parent_id);
    if (!svc::is_positive_id(parent)) throw AppError::invalid("无法识别要回复的评论。");
    const std::string token = svc::validate_csrf(csrf_token);
    const json payload = d.post_comment_action("replyComment", token,
                                               {
                                                   {"_token", token},
                                                   {"reply-comment-id", parent},
                                                   {"reply-comment-text", body},
                                               });
    CommentPosted result = Impl::parse_created(payload, true);
    if (!result.parent_id) {
        result.parent_id = parent;
    } else if (*result.parent_id != parent) {
        result.comment.reset();
        result.parent_id = parent;
    }
    return result;
}

CommentReaction AppServices::like_comment(const std::string& csrf_token, const CommentReaction& action,
                                          bool is_positive) {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    Impl& d = *impl_;

    const std::string token = d.ensure_page_session(csrf_token, std::nullopt);
    if (action.is_positive != is_positive) throw AppError::invalid("请刷新这条评论后再切换评价。");
    if (!svc::is_positive_id(action.foreign_id) || action.likes_sum < -1000000 || action.likes_sum > 1000000) {
        throw AppError::invalid("无法识别这条评论的评分，请重新加载评论。");
    }
    CommentReaction optimistic = parser::next_reaction(action, is_positive);
    if (optimistic.liked == action.liked && optimistic.disliked == action.disliked) {
        throw AppError::invalid("请刷新这条评论后再切换评价。");
    }
    const std::vector<std::pair<std::string, std::string>> fields = {
        {"_token", token},
        {"foreign_type", "comment"},
        {"foreign_id", action.foreign_id},
        {"is_positive", is_positive ? "1" : "0"},
        {"comment-likes-count", std::to_string(std::max<std::int64_t>(action.likes_count, 0))},
        {"comment-likes-sum", std::to_string(action.likes_sum)},
        {"like-comment-status", action.liked ? "1" : "0"},
        {"unlike-comment-status", action.disliked ? "1" : "0"},
    };
    (void)d.post_comment_action("commentLike", token, fields);
    if (optimistic.likes_count < 0) optimistic.likes_count = 0;
    return optimistic;
}

std::vector<HistoryEntry> AppServices::get_history() const {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    return impl_->history;
}

std::vector<HistoryEntry> AppServices::save_history(const HistoryInput& input) {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    Impl& d = *impl_;

    const std::string code = svc::trim_utf8(input.video_code);
    if (code.empty()) throw AppError::invalid("视频代码不能为空");

    HistoryEntry entry;
    entry.video_code = code;
    entry.title = input.title;
    entry.cover_url = input.cover_url;
    if (input.artist && !svc::trim_utf8(*input.artist).empty()) entry.artist = *input.artist;
    if (input.duration && !svc::trim_utf8(*input.duration).empty()) entry.duration = *input.duration;
    entry.position_secs = std::isfinite(input.position_secs) ? std::max(0.0, input.position_secs) : 0.0;
    entry.duration_secs = std::isfinite(input.duration_secs) ? std::max(0.0, input.duration_secs) : 0.0;
    entry.updated_at = svc::now_millis();

    d.history.erase(std::remove_if(d.history.begin(), d.history.end(),
                                   [&](const HistoryEntry& item) { return item.video_code == code; }),
                    d.history.end());
    d.history.insert(d.history.begin(), std::move(entry));
    std::stable_sort(d.history.begin(), d.history.end(),
                     [](const HistoryEntry& a, const HistoryEntry& b) { return a.updated_at > b.updated_at; });
    if (d.history.size() > svc::kMaxHistoryEntries) d.history.resize(svc::kMaxHistoryEntries);
    d.persist_history();
    return d.history;
}

std::vector<HistoryEntry> AppServices::remove_history(const std::string& video_code) {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    Impl& d = *impl_;
    d.history.erase(std::remove_if(d.history.begin(), d.history.end(),
                                   [&](const HistoryEntry& item) { return item.video_code == video_code; }),
                    d.history.end());
    d.persist_history();
    return d.history;
}

void AppServices::clear_history() {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    Impl& d = *impl_;
    d.history.clear();
    d.persist_history();
}

std::vector<DownloadRecord> AppServices::get_downloads() const {
    return impl_->downloads->snapshot();
}

std::string AppServices::enqueue_download(const DownloadRequest& request) {
    if (svc::trim_utf8(request.video_code).empty()) throw AppError::invalid("视频代码不能为空。");
    if (request.url.empty()) throw AppError::invalid("下载地址为空，请切换清晰度后重试。");
    return impl_->downloads->enqueue(request);
}

void AppServices::pause_download(const std::string& id) { impl_->downloads->pause(id); }

void AppServices::resume_download(const std::string& id) { impl_->downloads->resume(id); }

void AppServices::remove_download(const std::string& id) { impl_->downloads->remove(id); }

namespace {

const char* notification_filter_value(NotificationFilter filter) {
    switch (filter) {
        case NotificationFilter::Unread: return "unread";
        case NotificationFilter::Replies: return "reply";
        case NotificationFilter::Likes: return "like";
        case NotificationFilter::System: return "system";
        case NotificationFilter::All:
        default: return "all";
    }
}

bool valid_notification_id(const std::string& id) {
    if (id.empty()) return false;
    for (const unsigned char c : id) {
        if (!std::isalnum(c) && c != '-' && c != '_') return false;
    }
    return true;
}

}  // namespace

NotificationPage AppServices::get_notifications(NotificationFilter filter, std::optional<uint32_t> page) {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    Impl& d = *impl_;
    (void)d.current_session();  // throws AppError::auth when not logged in
    const uint32_t page_number = std::max<uint32_t>(1, page.value_or(1));
    std::string url = join_url(d.base_url, "notifications");
    url = svc::append_query(std::move(url), "filter", notification_filter_value(filter));
    url = svc::append_query(std::move(url), "page", std::to_string(page_number));
    const Impl::Page result = d.fetch_html(url);
    if (svc::is_login_url(result.final_url)) throw AppError::auth("登录状态已过期，请重新登录。");
    return parser::parse_notifications(result.html, result.final_url, page_number);
}

NotificationDropdown AppServices::get_notification_dropdown() {
    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    Impl& d = *impl_;
    (void)d.current_session();
    HttpRequest request;
    request.method = "GET";
    request.url = join_url(d.base_url, "notifications/dropdown");
    request.headers = {
        {"Accept", "application/json, text/javascript, */*; q=0.01"},
        {"Accept-Language", "zh-CN,zh;q=0.9,zh-TW;q=0.8"},
        {"X-Requested-With", "XMLHttpRequest"},
        {"Referer", join_url(d.base_url, "notifications")},
    };
    HttpResponse response;
    try {
        response = d.http->send(request);
    } catch (const AppError& error) {
        throw AppError::network("加载通知失败：" + error.message());
    }
    if (response.cf_challenge) throw AppError("cloudflare", kCloudflareMessage);
    if (svc::is_login_url(response.final_url) || response.status == 401 || response.status == 419) {
        throw AppError::auth("登录状态已过期，请重新登录。");
    }
    if (response.status == 403 || response.status == 429) {
        throw AppError::blocked("站点拒绝了本次通知请求（HTTP " + std::to_string(response.status) +
                                "），可能触发了访问限制，请稍后再试。");
    }
    if (response.status < 200 || response.status >= 300) {
        throw AppError::network("加载通知失败（HTTP " + std::to_string(response.status) + "）。");
    }
    std::string base = d.base_url;
    if (base.empty() || base.back() != '/') base += '/';
    return parser::parse_notification_dropdown(response.body, base);
}

bool AppServices::mark_notification_read(const std::string& id, const std::string& kind,
                                         const std::string& csrf_token) {
    const std::string notif_id = svc::trim_utf8(id);
    const std::string csrf = svc::trim_utf8(csrf_token);
    if (notif_id.empty() || csrf.empty() || !valid_notification_id(notif_id)) return false;

    std::lock_guard<std::recursive_mutex> lock(impl_->mu);
    Impl& d = *impl_;
    const std::string type = kind.empty() ? "notification" : svc::trim_utf8(kind);
    json payload;
    payload["type"] = type;

    HttpRequest request;
    request.method = "POST";
    request.url = join_url(d.base_url, "notifications/" + notif_id + "/read");
    request.headers = {
        {"X-CSRF-TOKEN", csrf},
        {"Accept", "application/json, text/javascript, */*; q=0.01"},
        {"X-Requested-With", "XMLHttpRequest"},
        {"Referer", join_url(d.base_url, "notifications")},
    };
    request.content_type = "application/json; charset=UTF-8";
    request.body = payload.dump();
    try {
        const HttpResponse response = d.http->send(request);
        return !response.cf_challenge && response.status >= 200 && response.status < 300;
    } catch (...) {
        return false;
    }
}

}  // namespace hanime
