// CookieImport.cpp — pure parsing for manually pasted cookies (raw Cookie header or a
// browser-extension JSON export). Shared by the WinUI login dialog and the offline tests.
#include "hanime/CookieImport.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace hanime {
namespace {

using json = nlohmann::json;

bool ascii_space(char ch) {
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
}

std::string_view trim_view(std::string_view text) {
    std::size_t first = 0;
    while (first < text.size() && ascii_space(text[first])) ++first;
    std::size_t last = text.size();
    while (last > first && ascii_space(text[last - 1])) --last;
    return text.substr(first, last - first);
}

std::string trim_copy(std::string_view text) { return std::string(trim_view(text)); }

// Mirrors the Android client's cookie cleaning: only printable ASCII survives.
std::string ascii_printable(std::string_view text) {
    std::string cleaned;
    cleaned.reserve(text.size());
    for (const unsigned char ch : text) {
        if (ch >= 0x20 && ch <= 0x7e) cleaned.push_back(static_cast<char>(ch));
    }
    return cleaned;
}

bool is_cookie_name(std::string_view name) {
    if (name.empty()) return false;
    for (const unsigned char ch : name) {
        const bool token = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                           (ch >= '0' && ch <= '9') || ch == '!' || ch == '#' || ch == '$' ||
                           ch == '%' || ch == '&' || ch == '\'' || ch == '*' || ch == '+' ||
                           ch == '-' || ch == '.' || ch == '^' || ch == '_' || ch == '`' ||
                           ch == '|' || ch == '~';
        if (!token) return false;
    }
    return true;
}

char ascii_lower(char ch) {
    return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
}

bool starts_with_cookie_prefix(std::string_view text) {
    return text.size() >= 7 && ascii_lower(text[0]) == 'c' && ascii_lower(text[1]) == 'o' &&
           ascii_lower(text[2]) == 'o' && ascii_lower(text[3]) == 'k' && ascii_lower(text[4]) == 'i' &&
           ascii_lower(text[5]) == 'e' && text[6] == ':';
}

std::vector<CookieInput> parse_raw(std::string_view text) {
    text = trim_view(text);
    if (starts_with_cookie_prefix(text)) text = trim_view(text.substr(7));

    std::vector<CookieInput> cookies;
    std::size_t start = 0;
    while (start <= text.size()) {
        std::size_t end = start;
        while (end < text.size() && text[end] != ';' && text[end] != '\r' && text[end] != '\n') ++end;
        const std::string piece = trim_copy(text.substr(start, end - start));
        const std::size_t equals = piece.find('=');
        if (equals != std::string::npos) {
            CookieInput cookie;
            cookie.name = ascii_printable(trim_view(std::string_view(piece).substr(0, equals)));
            cookie.value = ascii_printable(trim_view(std::string_view(piece).substr(equals + 1)));
            if (is_cookie_name(cookie.name)) cookies.push_back(std::move(cookie));
        }
        if (end >= text.size()) break;
        start = end + 1;  // also skips blank/extra separators because empty pieces are ignored
    }
    return cookies;
}

std::string json_string(json const& object, char const* key) {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_string()) return {};
    return it->get<std::string>();
}

bool json_bool(json const& object, char const* key, bool fallback) {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_boolean()) return fallback;
    return it->get<bool>();
}

std::optional<double> json_number(json const& value) {
    if (value.is_number()) {
        try {
            return value.get<double>();
        } catch (...) {
            return std::nullopt;
        }
    }
    if (value.is_string()) {
        const std::string text = trim_copy(value.get_ref<std::string const&>());
        if (text.empty()) return std::nullopt;
        try {
            std::size_t used = 0;
            const double parsed = std::stod(text, &used);
            if (used == text.size() && std::isfinite(parsed)) return parsed;
        } catch (...) {
        }
    }
    return std::nullopt;
}

// Cookie-Editor / EditThisCookie export `expirationDate` as Unix seconds (possibly fractional);
// Chrome's cookies API uses `expirationDate` too, while some exporters call it `expires`.
// Missing, null, 0 or negative means a session cookie (CookieInput::expires == 0).
std::int64_t cookie_expiry(json const& item) {
    if (json_bool(item, "session", false)) return 0;
    for (const char* key : {"expirationDate", "expires", "expiry"}) {
        const auto it = item.find(key);
        if (it == item.end()) continue;
        const auto seconds = json_number(*it);
        if (!seconds || !std::isfinite(*seconds) || *seconds <= 0.0) return 0;
        constexpr double kMaxSeconds = 253402300799.0;  // 9999-12-31T23:59:59Z
        return static_cast<std::int64_t>(std::min(*seconds, kMaxSeconds));
    }
    return 0;
}

std::string normalize_domain(std::string text) {
    text = trim_copy(text);
    std::size_t first = 0;
    while (first < text.size() && text[first] == '.') ++first;
    std::size_t last = text.size();
    while (last > first && text[last - 1] == '.') --last;
    std::string result = text.substr(first, last - first);
    for (char& ch : result) ch = ascii_lower(ch);
    return result;
}

std::string normalize_path(std::string text) {
    text = trim_copy(text);
    if (text.empty()) return "/";
    if (text.front() != '/') text.insert(text.begin(), '/');
    return text;
}

void append_json_cookie(json const& item, std::vector<CookieInput>& cookies) {
    if (!item.is_object()) return;
    std::string name = trim_copy(json_string(item, "name"));
    if (!is_cookie_name(name)) return;

    CookieInput cookie;
    cookie.name = std::move(name);
    cookie.value = ascii_printable(json_string(item, "value"));
    cookie.domain = normalize_domain(json_string(item, "domain"));
    cookie.path = normalize_path(json_string(item, "path"));
    cookie.secure = json_bool(item, "secure", true);
    cookie.http_only = json_bool(item, "httpOnly", false) || json_bool(item, "httponly", false);
    cookie.expires = cookie_expiry(item);
    cookies.push_back(std::move(cookie));
}

// A plain {"name": "value"} map (as printed by some cookie helpers).
void append_flat_map(json const& object, std::vector<CookieInput>& cookies) {
    for (auto it = object.begin(); it != object.end(); ++it) {
        if (!it.value().is_string()) continue;
        std::string name = trim_copy(it.key());
        if (!is_cookie_name(name)) continue;
        CookieInput cookie;
        cookie.name = std::move(name);
        cookie.value = ascii_printable(it.value().get_ref<std::string const&>());
        cookies.push_back(std::move(cookie));
    }
}

std::vector<CookieInput> parse_json(json const& root) {
    std::vector<CookieInput> cookies;
    if (root.is_array()) {
        for (const auto& item : root) append_json_cookie(item, cookies);
        return cookies;
    }
    if (!root.is_object()) return cookies;

    const auto list = root.find("cookies");
    if (list != root.end() && list->is_array()) {
        for (const auto& item : *list) append_json_cookie(item, cookies);
        return cookies;
    }
    const auto name = root.find("name");
    const auto value = root.find("value");
    if (name != root.end() && name->is_string() && value != root.end() && value->is_string()) {
        append_json_cookie(root, cookies);
        return cookies;
    }
    append_flat_map(root, cookies);
    return cookies;
}

}  // namespace

std::vector<CookieInput> parse_cookie_import(std::string_view text) {
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xef &&
        static_cast<unsigned char>(text[1]) == 0xbb && static_cast<unsigned char>(text[2]) == 0xbf) {
        text.remove_prefix(3);
    }
    text = trim_view(text);
    if (text.empty()) return {};

    const char first = text.front();
    if (first == '[' || first == '{') {
        try {
            const json root = json::parse(text.begin(), text.end(), nullptr, false);
            if (!root.is_discarded()) return parse_json(root);
        } catch (...) {
        }
        // A raw cookie header never starts with a bracket, so malformed JSON yields no cookies.
        return {};
    }
    return parse_raw(text);
}

}  // namespace hanime
