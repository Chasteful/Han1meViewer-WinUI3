// Offline tests for the service store layer: settings, history, and the cookie jar.
//
// Everything here is deterministic and network-free. Build (from the repo root, inside a
// vcvars64 environment):
//   cl /nologo /std:c++20 /EHsc /utf-8 /MD /O2 /bigobj /W3 ^
//      /Iinclude /Ithird_party /Ithird_party\curl\include /Ithird_party\nlohmann /Ithird_party\lexbor-src\source ^
//      src\Services\AppServices.cpp src\Services\HttpClient.cpp src\Services\ServiceInternals.cpp ^
//      src\Parsing\Parser.cpp tests\test_store.cpp ^
//      third_party\curl\lib\libcurl.lib build\lexbor\Release\lexbor_static.lib ^
//      /Fe:build\service_tests\test_store.exe
// (copy third_party\curl\bin\libcurl-x64.dll next to the exe; a ready-made script lives at
//  build\service_tests\build_service_tests.bat)
#include "hanime/Error.h"
#include "hanime/HttpClient.h"
#include "hanime/Models.h"
#include "hanime/Service.h"

#include "../src/Services/ServiceInternals.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace fs = std::filesystem;
using namespace hanime;

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond)                                                           \
    do {                                                                      \
        ++g_checks;                                                           \
        if (!(cond)) {                                                        \
            ++g_failures;                                                     \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);       \
        }                                                                     \
    } while (0)

template <typename A, typename B>
void check_eq_impl(const A& a, const B& b, const char* ea, const char* eb, int line) {
    ++g_checks;
    if (!(a == b)) {
        ++g_failures;
        std::ostringstream os;
        os << "FAIL line " << line << ": " << ea << " == " << eb << "\n  left:  " << a
           << "\n  right: " << b << "\n";
        std::fputs(os.str().c_str(), stdout);
    }
}
#define CHECK_EQ(a, b) check_eq_impl((a), (b), #a, #b, __LINE__)

struct TempDir {
    fs::path path;
    TempDir() {
        const auto stamp = static_cast<unsigned long long>(GetTickCount64());
        path = fs::temp_directory_path() /
               ("hanime_store_test_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(stamp));
        std::error_code ec;
        fs::remove_all(path, ec);
        fs::create_directories(path, ec);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
};

void write_file(const fs::path& path, const std::string& content) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::string read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream os;
    os << in.rdbuf();
    return os.str();
}

std::string find_dir_entry(const fs::path& dir) {
    const auto s = dir.wstring();
    return svc::wide_to_utf8(s);
}

// ---------------------------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------------------------

void test_settings_defaults_and_persistence() {
    TempDir temp;
    const std::string dir = find_dir_entry(temp.path);

    {
        AppServices svc(dir);
        CHECK_EQ(svc.data_dir(), dir);
        CHECK_EQ(svc.base_url(), std::string(kDefaultBaseUrl));
        CHECK_EQ(svc.origin(), std::string(kDefaultBaseUrl));
        const Settings defaults = svc.get_settings();
        CHECK_EQ(defaults.base_url, std::string(kDefaultBaseUrl));
        CHECK_EQ(defaults.theme, std::string("system"));
        CHECK_EQ(defaults.remember_progress, true);
        CHECK_EQ(defaults.preferred_quality, std::string("auto"));
        CHECK_EQ(defaults.player_backend, std::string("mediaplayer"));
        CHECK(defaults == Settings{});
        CHECK(!svc.session().logged_in);
        CHECK(svc.get_history().empty());
        // Constructor must not create any state file on its own.
        CHECK(!fs::exists(temp.path / L"settings.json"));
        CHECK(!fs::exists(temp.path / L"history.json"));
        CHECK(!fs::exists(temp.path / L"cookies.json"));
    }

    {
        AppServices svc(dir);
        Settings next;
        next.base_url = "  hanime1.me/  ";  // normalises to the default -> no refresh attempt
        next.theme = "light";
        next.remember_progress = false;
        next.preferred_quality = "  720P  ";
        next.player_backend = " mpv ";
        const Settings saved = svc.save_settings(next);
        CHECK_EQ(saved.base_url, std::string("https://hanime1.me"));
        CHECK_EQ(saved.theme, std::string("light"));
        CHECK_EQ(saved.remember_progress, false);
        CHECK_EQ(saved.preferred_quality, std::string("720P"));
        CHECK_EQ(saved.player_backend, std::string("mpv"));
        CHECK(fs::exists(temp.path / L"settings.json"));
        CHECK(!fs::exists(temp.path / L"settings.tmp"));

        const auto json = nlohmann::json::parse(read_file(temp.path / L"settings.json"));
        CHECK(json.is_object());
        CHECK_EQ(json.at("baseUrl").get<std::string>(), std::string("https://hanime1.me"));
        CHECK_EQ(json.at("theme").get<std::string>(), std::string("light"));
        CHECK_EQ(json.at("rememberProgress").get<bool>(), false);
        CHECK_EQ(json.at("preferredQuality").get<std::string>(), std::string("720P"));
        CHECK_EQ(json.at("playerBackend").get<std::string>(), std::string("mpv"));

        // Invalid theme -> system, blank quality -> auto.
        next.theme = "neon";
        next.preferred_quality = "   ";
        next.player_backend = "vlc";
        const Settings normalized = svc.save_settings(next);
        CHECK_EQ(normalized.theme, std::string("system"));
        CHECK_EQ(normalized.preferred_quality, std::string("auto"));
        CHECK_EQ(normalized.player_backend, std::string("mediaplayer"));
        next.theme = "dark";
        next.preferred_quality = "4K";
        next.player_backend = "mpv";
        svc.save_settings(next);
    }

    {
        AppServices svc(dir);
        const Settings loaded = svc.get_settings();
        CHECK_EQ(loaded.base_url, std::string("https://hanime1.me"));
        CHECK_EQ(loaded.theme, std::string("dark"));
        CHECK_EQ(loaded.remember_progress, false);
        CHECK_EQ(loaded.preferred_quality, std::string("4K"));
        CHECK_EQ(loaded.player_backend, std::string("mpv"));
        CHECK_EQ(svc.base_url(), std::string("https://hanime1.me"));
    }
}

void test_settings_tolerance_and_normalization() {
    TempDir temp;

    // Invalid base URL must be rejected without touching the stored settings.
    {
        AppServices svc(find_dir_entry(temp.path));
        Settings bad;
        bad.base_url = "ftp://example.com";
        bool threw = false;
        std::string code;
        try {
            svc.save_settings(bad);
        } catch (const AppError& error) {
            threw = true;
            code = error.code();
        }
        CHECK(threw);
        CHECK_EQ(code, std::string("invalid"));
        CHECK_EQ(svc.base_url(), std::string("https://hanime1.me"));
        const Settings after = svc.get_settings();
        CHECK_EQ(after.base_url, std::string("https://hanime1.me"));
        CHECK_EQ(after.theme, std::string("system"));
    }

    // Corrupt / non-object / partial settings files fall back to defaults or per-field defaults.
    write_file(temp.path / L"settings.json", "{{{ not json");
    {
        AppServices svc(find_dir_entry(temp.path));
        CHECK(svc.get_settings() == Settings{});
        CHECK_EQ(svc.base_url(), std::string(kDefaultBaseUrl));
    }
    write_file(temp.path / L"settings.json", "[]");
    {
        AppServices svc(find_dir_entry(temp.path));
        CHECK(svc.get_settings() == Settings{});
    }
    write_file(temp.path / L"settings.json",
               R"({"baseUrl":"example.com","theme":"dark"})");
    {
        AppServices svc(find_dir_entry(temp.path));
        const Settings loaded = svc.get_settings();
        CHECK_EQ(loaded.base_url, std::string("https://example.com"));
        CHECK_EQ(svc.base_url(), std::string("https://example.com"));
        CHECK_EQ(loaded.theme, std::string("dark"));
        CHECK_EQ(loaded.remember_progress, true);
        CHECK_EQ(loaded.preferred_quality, std::string("auto"));
        CHECK_EQ(loaded.player_backend, std::string("mediaplayer"));
    }
    write_file(temp.path / L"settings.json",
               R"({"baseUrl":"ftp://bad","theme":"neon","rememberProgress":"yes","preferredQuality":"   "})");
    {
        AppServices svc(find_dir_entry(temp.path));
        const Settings loaded = svc.get_settings();
        CHECK_EQ(loaded.base_url, std::string(kDefaultBaseUrl));
        CHECK_EQ(loaded.theme, std::string("system"));
        CHECK_EQ(loaded.remember_progress, true);
        CHECK_EQ(loaded.preferred_quality, std::string("auto"));
    }
    write_file(temp.path / L"settings.json",
               R"({"baseUrl":"  ","theme":5,"preferredQuality":7,"playerBackend":"mpv"})");
    {
        AppServices svc(find_dir_entry(temp.path));
        const Settings loaded = svc.get_settings();
        CHECK_EQ(loaded.base_url, std::string(kDefaultBaseUrl));
        CHECK_EQ(loaded.theme, std::string("system"));
        CHECK_EQ(loaded.preferred_quality, std::string("auto"));
        CHECK_EQ(loaded.player_backend, std::string("mpv"));
    }
    write_file(temp.path / L"settings.json", R"({"playerBackend":7})");
    {
        AppServices svc(find_dir_entry(temp.path));
        CHECK_EQ(svc.get_settings().player_backend, std::string("mediaplayer"));
    }
}

void test_data_dir_env_override() {
    TempDir temp;
    const std::string env_dir = find_dir_entry(temp.path);
    const std::wstring wide_env = svc::utf8_to_wide(env_dir);
    SetEnvironmentVariableW(L"HANIME_DATA_DIR", wide_env.c_str());
    {
        AppServices svc;  // default argument -> env var
        CHECK_EQ(svc.data_dir(), env_dir);
        Settings next = svc.get_settings();
        next.theme = "light";
        svc.save_settings(next);
    }
    CHECK(fs::exists(temp.path / L"settings.json"));
    SetEnvironmentVariableW(L"HANIME_DATA_DIR", nullptr);
}

// ---------------------------------------------------------------------------------------------
// History
// ---------------------------------------------------------------------------------------------

HistoryInput make_input(const std::string& code, const std::string& title) {
    HistoryInput input;
    input.video_code = code;
    input.title = title;
    input.cover_url = "https://hanime1.me/cover/" + code + ".jpg";
    return input;
}

void test_history_add_update_remove_clear() {
    TempDir temp;
    const std::string dir = find_dir_entry(temp.path);
    AppServices svc(dir);

    CHECK(svc.get_history().empty());

    // Empty code is rejected before touching state.
    {
        bool threw = false;
        std::string code;
        std::string message;
        try {
            svc.save_history(make_input("   ", "blank"));
        } catch (const AppError& error) {
            threw = true;
            code = error.code();
            message = error.message();
        }
        CHECK(threw);
        CHECK_EQ(code, std::string("invalid"));
        CHECK_EQ(message, std::string("视频代码不能为空"));
        CHECK(svc.get_history().empty());
        CHECK(!fs::exists(temp.path / L"history.json"));
    }

    // First entry: trimmed code, artist/duration filtering, clamping and sanitising.
    HistoryInput a = make_input("  abc-1  ", "First");
    a.artist = "   ";
    a.duration = " 12:00 ";
    a.position_secs = -5.0;
    a.duration_secs = 120.0;
    auto list = svc.save_history(a);
    CHECK_EQ(list.size(), static_cast<std::size_t>(1));
    CHECK_EQ(list[0].video_code, std::string("abc-1"));
    CHECK_EQ(list[0].title, std::string("First"));
    CHECK_EQ(list[0].cover_url, std::string("https://hanime1.me/cover/  abc-1  .jpg"));
    CHECK(!list[0].artist.has_value());
    CHECK(list[0].duration.has_value());
    CHECK_EQ(*list[0].duration, std::string(" 12:00 "));
    CHECK_EQ(list[0].position_secs, 0.0);
    CHECK_EQ(list[0].duration_secs, 120.0);
    CHECK(list[0].updated_at > 0);

    // NaN / infinity fall back to 0.
    HistoryInput weird = make_input("weird", "Weird");
    weird.position_secs = std::numeric_limits<double>::quiet_NaN();
    weird.duration_secs = std::numeric_limits<double>::infinity();
    weird.artist = "  Artist Name ";
    list = svc.save_history(weird);
    CHECK_EQ(list.size(), static_cast<std::size_t>(2));
    CHECK_EQ(list[0].video_code, std::string("weird"));
    CHECK_EQ(list[0].position_secs, 0.0);
    CHECK_EQ(list[0].duration_secs, 0.0);
    CHECK(list[0].artist.has_value());
    CHECK_EQ(*list[0].artist, std::string("  Artist Name "));

    // Second normal save goes to the front.
    list = svc.save_history(make_input("b2", "Second"));
    CHECK_EQ(list.size(), static_cast<std::size_t>(3));
    CHECK_EQ(list[0].video_code, std::string("b2"));
    CHECK_EQ(list[1].video_code, std::string("weird"));
    CHECK_EQ(list[2].video_code, std::string("abc-1"));

    // Updating an existing entry moves it to the front without duplicating it.
    HistoryInput update = make_input("abc-1", "First (updated)");
    update.position_secs = 42.5;
    update.duration_secs = 300.0;
    list = svc.save_history(update);
    CHECK_EQ(list.size(), static_cast<std::size_t>(3));
    CHECK_EQ(list[0].video_code, std::string("abc-1"));
    CHECK_EQ(list[0].title, std::string("First (updated)"));
    CHECK_EQ(list[0].position_secs, 42.5);
    CHECK_EQ(list[0].duration_secs, 300.0);
    CHECK_EQ(list[1].video_code, std::string("b2"));
    CHECK_EQ(list[2].video_code, std::string("weird"));
    CHECK(list[0].updated_at >= list[1].updated_at);
    CHECK(list[1].updated_at >= list[2].updated_at);

    // Persisted as camelCase JSON with no temp leftovers.
    {
        const auto json = nlohmann::json::parse(read_file(temp.path / L"history.json"));
        CHECK(json.is_array());
        CHECK_EQ(json.size(), static_cast<std::size_t>(3));
        CHECK_EQ(json[0].at("videoCode").get<std::string>(), std::string("abc-1"));
        CHECK_EQ(json[0].at("title").get<std::string>(), std::string("First (updated)"));
        CHECK_EQ(json[0].at("positionSecs").get<double>(), 42.5);
        CHECK_EQ(json[0].at("updatedAt").get<std::int64_t>(), list[0].updated_at);
        CHECK(json[2].contains("artist"));
        CHECK(!fs::exists(temp.path / L"history.tmp"));
    }

    // A fresh instance sees the same order.
    {
        AppServices reloaded(dir);
        const auto loaded = reloaded.get_history();
        CHECK_EQ(loaded.size(), static_cast<std::size_t>(3));
        CHECK_EQ(loaded[0].video_code, std::string("abc-1"));
        CHECK_EQ(loaded[1].video_code, std::string("b2"));
        CHECK_EQ(loaded[2].video_code, std::string("weird"));
        CHECK_EQ(loaded[0].position_secs, 42.5);
        CHECK_EQ(loaded[0].updated_at, list[0].updated_at);

        // remove_history does not trim; unknown codes are a no-op.
        auto after = reloaded.remove_history("nope");
        CHECK_EQ(after.size(), static_cast<std::size_t>(3));
        after = reloaded.remove_history("abc-1");
        CHECK_EQ(after.size(), static_cast<std::size_t>(2));
        CHECK_EQ(after[0].video_code, std::string("b2"));
        CHECK_EQ(after[1].video_code, std::string("weird"));
        CHECK_EQ(reloaded.get_history().size(), static_cast<std::size_t>(2));
    }
    {
        AppServices reloaded(dir);
        CHECK_EQ(reloaded.get_history().size(), static_cast<std::size_t>(2));
        reloaded.clear_history();
        CHECK(reloaded.get_history().empty());
        CHECK_EQ(read_file(temp.path / L"history.json"), std::string("[]"));
        CHECK_EQ(nlohmann::json::parse(read_file(temp.path / L"history.json")).size(),
                 static_cast<std::size_t>(0));
    }
    {
        AppServices reloaded(dir);
        CHECK(reloaded.get_history().empty());
    }
}

void test_history_corrupt_files_and_ordering() {
    TempDir temp;

    write_file(temp.path / L"history.json", "}{ this is not json");
    {
        AppServices svc(find_dir_entry(temp.path));
        CHECK(svc.get_history().empty());
        // A corrupt file is replaced by a valid one on the next write.
        const auto list = svc.save_history(make_input("ok1", "OK"));
        CHECK_EQ(list.size(), static_cast<std::size_t>(1));
        CHECK(nlohmann::json::parse(read_file(temp.path / L"history.json")).is_array());
    }

    // Object instead of array -> empty.
    write_file(temp.path / L"history.json", R"({"videoCode":"x"})");
    {
        AppServices svc(find_dir_entry(temp.path));
        CHECK(svc.get_history().empty());
    }

    // Mixed valid/invalid entries: bad entries are skipped, the rest sorted newest-first.
    write_file(temp.path / L"history.json",
               R"([
                   {"videoCode":"older","title":"Older","coverUrl":"c1","updatedAt":5},
                   {"title":"no code"},
                   {"videoCode":"   "},
                   42,
                   {"videoCode":"newer","title":"Newer","coverUrl":"c2","positionSecs":"bad","updatedAt":10},
                   {"videoCode":"  spaced  ","title":"Spaced","updatedAt":7.9},
                   {"videoCode":"nulls","title":null,"positionSecs":null,"updatedAt":-3}
               ])");
    {
        AppServices svc(find_dir_entry(temp.path));
        const auto list = svc.get_history();
        CHECK_EQ(list.size(), static_cast<std::size_t>(4));
        CHECK_EQ(list[0].video_code, std::string("newer"));
        CHECK_EQ(list[0].position_secs, 0.0);
        CHECK_EQ(list[0].updated_at, 10);
        CHECK_EQ(list[1].video_code, std::string("spaced"));
        CHECK_EQ(list[1].updated_at, static_cast<std::int64_t>(7));
        CHECK_EQ(list[2].video_code, std::string("older"));
        CHECK_EQ(list[2].updated_at, 5);
        CHECK_EQ(list[3].video_code, std::string("nulls"));
        CHECK_EQ(list[3].title, std::string(""));
        CHECK_EQ(list[3].updated_at, -3);
    }

    // 500-entry cap, newest first.
    TempDir cap_dir;
    {
        AppServices svc(find_dir_entry(cap_dir.path));
        for (int i = 1; i <= 505; ++i) svc.save_history(make_input("v" + std::to_string(i), "T" + std::to_string(i)));
        const auto list = svc.get_history();
        CHECK_EQ(list.size(), static_cast<std::size_t>(500));
        CHECK_EQ(list.front().video_code, std::string("v505"));
        CHECK_EQ(list.back().video_code, std::string("v6"));
    }
    {
        AppServices svc(find_dir_entry(cap_dir.path));
        const auto list = svc.get_history();
        CHECK_EQ(list.size(), static_cast<std::size_t>(500));
        CHECK_EQ(list.front().video_code, std::string("v505"));
        CHECK_EQ(list.back().video_code, std::string("v6"));
    }
}

// ---------------------------------------------------------------------------------------------
// Cookie jar
// ---------------------------------------------------------------------------------------------

CookieInput make_cookie(const std::string& name, const std::string& value, const std::string& domain,
                        const std::string& path, std::int64_t expires) {
    CookieInput cookie;
    cookie.name = name;
    cookie.value = value;
    cookie.domain = domain;
    cookie.path = path;
    cookie.secure = true;
    cookie.http_only = false;
    cookie.expires = expires;
    return cookie;
}

void test_cookie_jar_set_cookie() {
    const std::int64_t now = 1700000000;

    {
        CookieJar jar;
        jar.apply_set_cookie("https://hanime1.me/", "session=abc; Path=/; HttpOnly; Secure", now);
        CHECK_EQ(jar.size(), static_cast<std::size_t>(1));
        const StoredCookie& c = jar.cookies()[0];
        CHECK_EQ(c.name, std::string("session"));
        CHECK_EQ(c.value, std::string("abc"));
        CHECK_EQ(c.domain, std::string("hanime1.me"));
        CHECK(c.host_only);
        CHECK(c.secure);
        CHECK(c.http_only);
        CHECK_EQ(c.path, std::string("/"));
        CHECK_EQ(c.expires, static_cast<std::int64_t>(0));
        CHECK_EQ(jar.cookie_header("https://hanime1.me/watch?v=1", now), std::string("session=abc"));
        CHECK_EQ(jar.cookie_header("http://hanime1.me/", now), std::string(""));
        CHECK_EQ(jar.cookie_header("https://evil.example/", now), std::string(""));
        CHECK_EQ(jar.cookie_header("https://sub.hanime1.me/", now), std::string(""));
        CHECK_EQ(CookieJar::is_expired(c, now + 100000000), false);
    }

    // Domain cookie (leading dot, Max-Age).
    {
        CookieJar jar;
        jar.apply_set_cookie("https://hanime1.me/", "theme=dark; Domain=.hanime1.me; Path=/; Max-Age=3600", now);
        CHECK_EQ(jar.size(), static_cast<std::size_t>(1));
        const StoredCookie& c = jar.cookies()[0];
        CHECK_EQ(c.domain, std::string("hanime1.me"));
        CHECK(!c.host_only);
        CHECK_EQ(c.expires, now + 3600);
        CHECK_EQ(jar.cookie_header("https://hanime1.me/", now), std::string("theme=dark"));
        CHECK_EQ(jar.cookie_header("https://www.hanime1.me/a", now), std::string("theme=dark"));
        CHECK_EQ(jar.cookie_header("https://not-hanime1.me/", now), std::string(""));
        CHECK_EQ(jar.cookie_header("https://hanime1.me/", now + 3599), std::string("theme=dark"));
        CHECK_EQ(jar.cookie_header("https://hanime1.me/", now + 3600), std::string(""));
        CHECK_EQ(jar.purge_expired(now + 3600), static_cast<std::size_t>(1));
        CHECK(jar.empty());
    }

    // Default path, replacement, rejecting a foreign Domain, and deletion via Max-Age=0.
    {
        CookieJar jar;
        jar.apply_set_cookie("https://hanime1.me/a/b/c", "p=1", now);
        CHECK_EQ(jar.size(), static_cast<std::size_t>(1));
        CHECK_EQ(jar.cookies()[0].path, std::string("/a/b"));
        CHECK_EQ(jar.cookie_header("https://hanime1.me/a/b/d", now), std::string("p=1"));
        CHECK_EQ(jar.cookie_header("https://hanime1.me/a/x", now), std::string(""));
        CHECK_EQ(jar.cookie_header("https://hanime1.me/a/bc", now), std::string(""));

        jar.apply_set_cookie("https://hanime1.me/a/b/c", "p=2", now);
        CHECK_EQ(jar.size(), static_cast<std::size_t>(1));
        CHECK_EQ(jar.cookie_header("https://hanime1.me/a/b/d", now), std::string("p=2"));

        jar.apply_set_cookie("https://hanime1.me/a/b/c", "p=3; Domain=example.com", now);
        CHECK_EQ(jar.size(), static_cast<std::size_t>(1));
        CHECK_EQ(jar.cookie_header("https://hanime1.me/a/b/d", now), std::string("p=2"));

        jar.apply_set_cookie("https://hanime1.me/a/b/c", "other=1; Path=/", now);
        CHECK_EQ(jar.size(), static_cast<std::size_t>(2));
        CHECK(jar.cookie_header("https://hanime1.me/a/b/d", now).find("other=1") != std::string::npos);

        jar.apply_set_cookie("https://hanime1.me/a/b/c", "p=; Max-Age=0", now);
        CHECK_EQ(jar.size(), static_cast<std::size_t>(1));
        CHECK_EQ(jar.cookie_header("https://hanime1.me/a/b/d", now).find("p="), std::string::npos);

        // Garbage headers are ignored.
        jar.apply_set_cookie("https://hanime1.me/", "noequals", now);
        jar.apply_set_cookie("https://hanime1.me/", "=value", now);
        jar.apply_set_cookie("https://hanime1.me/", "", now);
        CHECK_EQ(jar.size(), static_cast<std::size_t>(1));
    }

    // Expires vs Max-Age precedence and Expires handling.
    {
        CookieJar jar;
        jar.apply_set_cookie("https://hanime1.me/", "a=1; Expires=Wed, 09 Jun 2027 10:00:00 GMT; Path=/", now);
        CHECK_EQ(jar.size(), static_cast<std::size_t>(1));
        CHECK(jar.cookies()[0].expires > now + 1000000);
        CHECK_EQ(jar.cookie_header("https://hanime1.me/", now), std::string("a=1"));
        CHECK_EQ(jar.cookie_header("https://hanime1.me/", jar.cookies()[0].expires), std::string(""));

        jar.apply_set_cookie("https://hanime1.me/", "a=1; Expires=Wed, 09 Jun 2027 10:00:00 GMT; Max-Age=10", now);
        CHECK_EQ(jar.size(), static_cast<std::size_t>(1));
        CHECK_EQ(jar.cookies()[0].expires, now + 10);

        jar.apply_set_cookie("https://hanime1.me/", "b=1; Max-Age=-5", now);
        CHECK_EQ(jar.size(), static_cast<std::size_t>(1));
        jar.apply_set_cookie("https://hanime1.me/", "c=1; Expires=not a date", now);
        CHECK_EQ(jar.size(), static_cast<std::size_t>(2));
        CHECK_EQ(jar.cookies()[1].expires, static_cast<std::int64_t>(0));
        jar.apply_set_cookie("https://hanime1.me/", "c=1; Max-Age=60; Expires=not a date", now);
        CHECK_EQ(jar.cookies()[1].expires, now + 60);
    }

    // Path matching helper.
    CHECK(CookieJar::path_matches("/", "/"));
    CHECK(CookieJar::path_matches("/a/b", "/a"));
    CHECK(CookieJar::path_matches("/a", "/a"));
    CHECK(!CookieJar::path_matches("/abc", "/a"));
    CHECK(!CookieJar::path_matches("/a", "/a/b"));

    // Domain matching helper.
    CHECK(CookieJar::domain_matches("hanime1.me", "hanime1.me", true));
    CHECK(!CookieJar::domain_matches("www.hanime1.me", "hanime1.me", true));
    CHECK(CookieJar::domain_matches("www.hanime1.me", "hanime1.me", false));
    CHECK(!CookieJar::domain_matches("nothanime1.me", "hanime1.me", false));
}

void test_cookie_jar_import_export_persistence() {
    const std::int64_t now = 1700000000;

    {
        CookieJar jar;
        CookieInput clearance = make_cookie("cf_clearance", "clear-me", ".hanime1.me", "/", now + 600);
        clearance.http_only = true;
        jar.import_cookie_input(clearance, "hanime1.me", now);
        CHECK_EQ(jar.size(), static_cast<std::size_t>(1));
        CHECK(!jar.cookies()[0].host_only);
        CHECK_EQ(jar.cookies()[0].domain, std::string("hanime1.me"));
        CHECK_EQ(jar.cookies()[0].expires, now + 600);
        CHECK_EQ(jar.cookie_header("https://hanime1.me/", now), std::string("cf_clearance=clear-me"));

        const auto exported = jar.export_cookies();
        CHECK_EQ(exported.size(), static_cast<std::size_t>(1));
        CHECK_EQ(exported[0].name, std::string("cf_clearance"));
        CHECK_EQ(exported[0].value, std::string("clear-me"));
        CHECK_EQ(exported[0].domain, std::string("hanime1.me"));
        CHECK_EQ(exported[0].path, std::string("/"));
        CHECK(exported[0].secure);
        CHECK(exported[0].http_only);
        CHECK_EQ(exported[0].expires, now + 600);

        // An expired import removes the matching stored cookie.
        CookieInput dead = make_cookie("cf_clearance", "", ".hanime1.me", "/", now - 1);
        jar.import_cookie_input(dead, "hanime1.me", now);
        CHECK_EQ(jar.size(), static_cast<std::size_t>(0));
    }

    {
        CookieJar jar;
        // Empty domain -> host-only cookie scoped to path /x.
        CookieInput host = make_cookie("a", "1", "", "/x", 0);
        host.secure = false;
        jar.import_cookie_input(host, "hanime1.me", now);
        CHECK_EQ(jar.size(), static_cast<std::size_t>(1));
        CHECK(jar.cookies()[0].host_only);
        CHECK_EQ(jar.cookies()[0].domain, std::string("hanime1.me"));
        CHECK_EQ(jar.cookies()[0].path, std::string("/x"));
        CHECK_EQ(jar.cookie_header("https://hanime1.me/x/y", now), std::string("a=1"));
        CHECK_EQ(jar.cookie_header("https://hanime1.me/other", now), std::string(""));
        CHECK_EQ(jar.cookie_header("https://sub.hanime1.me/x/y", now), std::string(""));
        CHECK_EQ(jar.cookie_header("http://hanime1.me/x/y", now), std::string("a=1"));

        // A cookie for a foreign domain is ignored.
        CookieInput foreign = make_cookie("evil", "1", "example.com", "/", 0);
        jar.import_cookie_input(foreign, "hanime1.me", now);
        CHECK_EQ(jar.size(), static_cast<std::size_t>(1));

        // A subdomain cookie is accepted for the apex host (host ends with "." + domain).
        CookieInput sub = make_cookie("s", "1", "sub.hanime1.me", "/", 0);
        jar.import_cookie_input(sub, "hanime1.me", now);
        CHECK_EQ(jar.size(), static_cast<std::size_t>(1));

        // Expired host-only import removes the host-only record.
        CookieInput dead = make_cookie("a", "", "", "/x", now - 10);
        jar.import_cookie_input(dead, "hanime1.me", now);
        CHECK_EQ(jar.size(), static_cast<std::size_t>(0));
    }

    // JSON round trip (reference-compatible [{url, value}] shape).
    {
        CookieJar jar;
        jar.apply_set_cookie("https://hanime1.me/", "sid=xyz; Path=/; HttpOnly; Secure; Max-Age=600", now);
        jar.apply_set_cookie("https://hanime1.me/", "persist=1; Domain=hanime1.me; Path=/; Max-Age=7200", now);
        const std::string saved = jar.to_json();
        const auto arr = nlohmann::json::parse(saved);
        CHECK(arr.is_array());
        CHECK_EQ(arr.size(), static_cast<std::size_t>(2));
        CHECK(arr[0].contains("url"));
        CHECK(arr[0].contains("value"));
        CHECK_EQ(arr[0].at("url").get<std::string>(), std::string("https://hanime1.me/"));
        CHECK(arr[0].at("value").get<std::string>().find("Expires=") != std::string::npos);
        CHECK(arr[1].at("value").get<std::string>().find("Domain=hanime1.me") != std::string::npos);

        CookieJar restored = CookieJar::from_json(saved, now);
        CHECK_EQ(restored.size(), static_cast<std::size_t>(2));
        const std::string header = restored.cookie_header("https://hanime1.me/", now);
        CHECK(header.find("sid=xyz") != std::string::npos);
        CHECK(header.find("persist=1") != std::string::npos);
        CHECK_EQ(restored.cookies()[0].expires, now + 600);
        CHECK_EQ(restored.cookies()[1].expires, now + 7200);
        CHECK(restored.cookies()[0].http_only);
        CHECK(restored.cookies()[0].secure);
        CHECK(restored.cookies()[0].host_only);
        CHECK(!restored.cookies()[1].host_only);

        // Expired cookies are filtered on load.
        CookieJar partial = CookieJar::from_json(saved, now + 600);
        CHECK_EQ(partial.size(), static_cast<std::size_t>(1));
        CHECK(partial.cookie_header("https://hanime1.me/", now + 600).find("persist=1") != std::string::npos);
        CHECK_EQ(CookieJar::from_json(saved, now + 7200).size(), static_cast<std::size_t>(0));

        // Corrupt files never throw and yield an empty jar.
        CHECK_EQ(CookieJar::from_json("not json", now).size(), static_cast<std::size_t>(0));
        CHECK_EQ(CookieJar::from_json("{}", now).size(), static_cast<std::size_t>(0));
        CHECK_EQ(CookieJar::from_json("", now).size(), static_cast<std::size_t>(0));
        CHECK_EQ(CookieJar::from_json("[1,2,{\"url\":5}]", now).size(), static_cast<std::size_t>(0));
    }

    // clear_auth keeps only cf_clearance; clear wipes everything.
    {
        CookieJar jar;
        jar.apply_set_cookie("https://hanime1.me/", "sid=1; Path=/", now);
        jar.apply_set_cookie("https://hanime1.me/", "cf_clearance=keep; Path=/", now);
        jar.apply_set_cookie("https://hanime1.me/", "remember=1; Path=/", now);
        CHECK_EQ(jar.size(), static_cast<std::size_t>(3));
        jar.clear_auth();
        CHECK_EQ(jar.size(), static_cast<std::size_t>(1));
        CHECK_EQ(jar.cookie_header("https://hanime1.me/", now), std::string("cf_clearance=keep"));
        jar.clear();
        CHECK(jar.empty());
        CHECK_EQ(jar.cookie_header("https://hanime1.me/", now), std::string(""));
    }

    // HttpClient persistence round trip through cookies.json.
    TempDir temp;
    const fs::path cookie_path = temp.path / L"cookies.json";
    const std::int64_t real_now = svc::now_seconds();
    {
        HttpClient client(cookie_path.string());
        CookieInput clearance = make_cookie("cf_clearance", "clear-me", ".hanime1.me", "/", real_now + 3600);
        clearance.http_only = true;
        CookieInput session = make_cookie("session", "sess-value", "", "/", 0);
        client.import_cookies({clearance, session}, "hanime1.me");
        const auto exported = client.export_cookies();
        CHECK_EQ(exported.size(), static_cast<std::size_t>(2));
    }
    CHECK(fs::exists(cookie_path));
    {
        const auto arr = nlohmann::json::parse(read_file(cookie_path));
        CHECK(arr.is_array());
        CHECK_EQ(arr.size(), static_cast<std::size_t>(2));
        bool saw_clearance = false;
        for (const auto& record : arr) {
            const auto value = record.at("value").get<std::string>();
            if (value.find("cf_clearance=clear-me") != std::string::npos) saw_clearance = true;
        }
        CHECK(saw_clearance);
    }
    {
        HttpClient client(cookie_path.string());
        const auto exported = client.export_cookies();
        CHECK_EQ(exported.size(), static_cast<std::size_t>(2));
        bool saw_clearance = false;
        bool saw_session = false;
        for (const auto& cookie : exported) {
            if (cookie.name == "cf_clearance") {
                saw_clearance = true;
                CHECK_EQ(cookie.value, std::string("clear-me"));
                CHECK_EQ(cookie.expires, real_now + 3600);
                CHECK(cookie.http_only);
            }
            if (cookie.name == "session") {
                saw_session = true;
                CHECK_EQ(cookie.value, std::string("sess-value"));
                CHECK_EQ(cookie.expires, static_cast<std::int64_t>(0));
            }
        }
        CHECK(saw_clearance);
        CHECK(saw_session);

        // Logout clears auth but keeps the clearance cookie on disk.
        client.clear_auth_cookies();
        const auto remaining = client.export_cookies();
        CHECK_EQ(remaining.size(), static_cast<std::size_t>(1));
        CHECK_EQ(remaining[0].name, std::string("cf_clearance"));
    }
    {
        HttpClient client(cookie_path.string());
        const auto exported = client.export_cookies();
        CHECK_EQ(exported.size(), static_cast<std::size_t>(1));
        CHECK_EQ(exported[0].name, std::string("cf_clearance"));
    }

    // Corrupt cookies.json is tolerated.
    {
        const fs::path broken = temp.path / L"broken_cookies.json";
        write_file(broken, "{{ not json at all");
        HttpClient client(broken.string());
        CHECK(client.export_cookies().empty());
        CookieInput c = make_cookie("x", "1", "", "/", 0);
        client.import_cookies({c}, "hanime1.me");
        CHECK_EQ(client.export_cookies().size(), static_cast<std::size_t>(1));
    }
}

int main() {
    SetConsoleOutputCP(CP_UTF8);
    test_settings_defaults_and_persistence();
    test_settings_tolerance_and_normalization();
    test_data_dir_env_override();
    test_history_add_update_remove_clear();
    test_history_corrupt_files_and_ordering();
    test_cookie_jar_set_cookie();
    test_cookie_jar_import_export_persistence();

    std::printf("test_store: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
