// Offline service tests: validation helpers, base-URL normalisation, optimistic reactions
// and the pre-network validation paths of AppServices. A live network smoke runs only when
// HANIME_LIVE_SMOKE=1 is set in the environment.
//
// Build (from the repo root, inside a vcvars64 environment):
//   cl /nologo /std:c++20 /EHsc /utf-8 /MD /O2 /bigobj /W3 ^
//      /Iinclude /Ithird_party /Ithird_party\curl\include /Ithird_party\nlohmann ^
//      /Ithird_party\lexbor-src\source ^
//      src\Services\AppServices.cpp src\Services\HttpClient.cpp src\Services\ServiceInternals.cpp ^
//      src\Parsing\Parser.cpp tests\test_service.cpp ^
//      third_party\curl\lib\libcurl.lib build\lexbor\Release\lexbor_static.lib ^
//      /Fe:build\service_tests\test_service.exe
// (copy third_party\curl\bin\libcurl-x64.dll next to the exe; a ready-made script lives at
//  build\service_tests\build_service_tests.bat). Run live smoke with HANIME_LIVE_SMOKE=1.
#include "hanime/Error.h"
#include "hanime/HttpClient.h"
#include "hanime/Models.h"
#include "hanime/Parser.h"
#include "hanime/Service.h"

#include "../src/Services/ServiceInternals.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <sstream>
#include <string>
#include <vector>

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

template <typename Fn>
void check_error_impl(Fn&& fn, const char* code, const char* message, bool check_message, int line) {
    ++g_checks;
    try {
        fn();
        ++g_failures;
        std::printf("FAIL line %d: expected AppError(%s) but nothing was thrown\n", line, code);
    } catch (const AppError& error) {
        const bool code_ok = error.code() == code;
        const bool message_ok = !check_message || error.message() == message;
        if (!code_ok || !message_ok) {
            ++g_failures;
            std::printf("FAIL line %d: expected AppError(%s, \"%s\") but got AppError(%s, \"%s\")\n", line, code,
                        message, error.code().c_str(), error.message().c_str());
        }
    } catch (const std::exception& error) {
        ++g_failures;
        std::printf("FAIL line %d: unexpected exception %s\n", line, error.what());
    }
}
#define CHECK_ERROR(expr, code, message) \
    check_error_impl([&]() { (void)(expr); }, code, message, true, __LINE__)
#define CHECK_ERROR_CODE(expr, code) \
    check_error_impl([&]() { (void)(expr); }, code, "", false, __LINE__)

struct TempDir {
    fs::path path;
    TempDir() {
        const auto stamp = static_cast<unsigned long long>(GetTickCount64());
        path = fs::temp_directory_path() /
               ("hanime_service_test_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(stamp));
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

std::string dir_string(const fs::path& path) { return svc::wide_to_utf8(path.wstring()); }

// ---------------------------------------------------------------------------------------------
// Pure validation helpers (comments.rs semantics)
// ---------------------------------------------------------------------------------------------

void test_id_text_csrf_validation() {
    CHECK(svc::is_positive_id("1"));
    CHECK(svc::is_positive_id("19"));
    CHECK(svc::is_positive_id("0"));
    CHECK(svc::is_positive_id(std::string(128, '9')));
    CHECK(!svc::is_positive_id(""));
    CHECK(!svc::is_positive_id("abc"));
    CHECK(!svc::is_positive_id("-1"));
    CHECK(!svc::is_positive_id(" 1"));
    CHECK(!svc::is_positive_id("1 "));
    CHECK(!svc::is_positive_id("1/2"));
    CHECK(!svc::is_positive_id(std::string(129, '9')));
    CHECK(!svc::is_positive_id("\xEF\xBC\x91\xEF\xBC\x92\xEF\xBC\x93"));  // full-width １２３

    CHECK_EQ(svc::trim_utf8("  hello \t\r\n"), std::string("hello"));
    CHECK_EQ(svc::trim_utf8("\xE3\x80\x80hi\xC2\xA0"), std::string("hi"));  // U+3000, NBSP
    CHECK_EQ(svc::trim_utf8("   "), std::string(""));
    CHECK_EQ(svc::utf8_char_count("a\xF0\x9F\x98\x80\xE4\xB8\xAD"), static_cast<std::size_t>(3));

    CHECK_EQ(svc::comment_text("  hello \t\n", true), std::string("hello"));
    CHECK_EQ(svc::comment_text("   ", false), std::string(""));
    CHECK_EQ(svc::comment_text("", false), std::string(""));
    CHECK_EQ(svc::comment_text("  spaced  ", false), std::string("spaced"));

    std::string thousand;
    for (int i = 0; i < 1000; ++i) thousand += "\xE8\xAF\x84";  // 评
    CHECK_EQ(svc::utf8_char_count(thousand), static_cast<std::size_t>(1000));
    CHECK_EQ(svc::comment_text(thousand, true), thousand);
    CHECK_EQ(svc::comment_text(" " + thousand + " \n", true), thousand);
    CHECK_EQ(svc::comment_text(thousand, false), thousand);

    const std::string thousand_one = thousand + "\xEF\xBC\x81";  // ！
    CHECK_ERROR(svc::comment_text(thousand_one, true), "invalid", "评论内容不能超过 1000 个字符。");
    CHECK_ERROR(svc::comment_text(thousand_one, false), "invalid", "评论内容不能超过 1000 个字符。");
    CHECK_ERROR(svc::comment_text("", true), "invalid", "评论内容不能为空。");
    CHECK_ERROR(svc::comment_text(" \r\n\t\xE3\x80\x80 ", true), "invalid", "评论内容不能为空。");

    // Multi-byte code points count as one character each, not one byte.
    std::string emoji;
    for (int i = 0; i < 1000; ++i) emoji += "\xF0\x9F\x98\x80";
    CHECK_EQ(svc::utf8_char_count(emoji), static_cast<std::size_t>(1000));
    CHECK_EQ(svc::comment_text(emoji, true), emoji);
    CHECK_ERROR(svc::comment_text(emoji + "x", true), "invalid", "评论内容不能超过 1000 个字符。");

    CHECK_EQ(svc::validate_csrf("abcDEF123._-"), std::string("abcDEF123._-"));
    CHECK_EQ(svc::validate_csrf("  tok  "), std::string("tok"));
    CHECK_EQ(svc::validate_csrf(std::string(2048, 'a')).size(), static_cast<std::size_t>(2048));
    CHECK_ERROR(svc::validate_csrf(""), "auth", "评论会话已失效，请刷新评论后重试。");
    CHECK_ERROR(svc::validate_csrf("   "), "auth", "评论会话已失效，请刷新评论后重试。");
    CHECK_ERROR(svc::validate_csrf("bad\r\nvalue"), "auth", "评论会话已失效，请刷新评论后重试。");
    CHECK_ERROR(svc::validate_csrf("has space"), "auth", "评论会话已失效，请刷新评论后重试。");
    CHECK_ERROR(svc::validate_csrf("tab\there"), "auth", "评论会话已失效，请刷新评论后重试。");
    CHECK_ERROR(svc::validate_csrf(std::string(2049, 'a')), "auth", "评论会话已失效，请刷新评论后重试。");
    CHECK_ERROR(svc::validate_csrf("\xE4\xB8\xAD\xE6\x96\x87"), "auth", "评论会话已失效，请刷新评论后重试。");
}

void test_base_url_and_url_helpers() {
    CHECK_EQ(svc::normalize_base_url("hanime1.me"), std::string("https://hanime1.me"));
    CHECK_EQ(svc::normalize_base_url("  hanime1.me/  "), std::string("https://hanime1.me"));
    CHECK_EQ(svc::normalize_base_url("HTTPS://Example.COM/Path/?q=1#frag"),
             std::string("https://example.com/Path"));
    CHECK_EQ(svc::normalize_base_url("https://hanime1.me///"), std::string("https://hanime1.me"));
    CHECK_EQ(svc::normalize_base_url("http://hanime1.me"), std::string("http://hanime1.me"));
    CHECK_EQ(svc::normalize_base_url("https://hanime1.me:443/"), std::string("https://hanime1.me"));
    CHECK_EQ(svc::normalize_base_url("http://hanime1.me:80"), std::string("http://hanime1.me"));
    CHECK_EQ(svc::normalize_base_url("https://hanime1.me:8443/a/b/"), std::string("https://hanime1.me:8443/a/b"));
    CHECK_EQ(svc::normalize_base_url("hanime1.me:8080"), std::string("https://hanime1.me:8080"));
    CHECK_EQ(svc::normalize_base_url("https://user:pass@hanime1.me/"), std::string("https://user:pass@hanime1.me"));
    CHECK_EQ(svc::normalize_base_url("https://[::1]:8080/x"), std::string("https://[::1]:8080/x"));
    CHECK_EQ(svc::normalize_base_url("https://[::1]:443/"), std::string("https://[::1]"));
    CHECK_EQ(svc::normalize_base_url("https://hanime1.me/#section"), std::string("https://hanime1.me"));
    CHECK_EQ(svc::normalize_base_url("https://hanime1.me/?page=2"), std::string("https://hanime1.me"));

    CHECK_ERROR(svc::normalize_base_url(""), "invalid", "站点地址不能为空");
    CHECK_ERROR(svc::normalize_base_url("   "), "invalid", "站点地址不能为空");
    CHECK_ERROR(svc::normalize_base_url("ftp://hanime1.me"), "invalid", "站点地址必须以 http:// 或 https:// 开头");
    CHECK_ERROR(svc::normalize_base_url("file:///etc/passwd"), "invalid", "站点地址必须以 http:// 或 https:// 开头");
    CHECK_ERROR(svc::normalize_base_url("https://"), "invalid", "站点地址格式不正确");
    CHECK_ERROR(svc::normalize_base_url("https:///path"), "invalid", "站点地址格式不正确");
    CHECK_ERROR(svc::normalize_base_url("https://exa mple.com"), "invalid", "站点地址格式不正确");
    CHECK_ERROR(svc::normalize_base_url("https://hanime1.me:99999"), "invalid", "站点地址格式不正确");
    CHECK_ERROR(svc::normalize_base_url("https://hanime1.me:abc"), "invalid", "站点地址格式不正确");
    CHECK_ERROR(svc::normalize_base_url("javascript:alert(1)"), "invalid", "站点地址格式不正确");
    CHECK_ERROR(svc::normalize_base_url("https://[::1/x"), "invalid", "站点地址格式不正确");

    CHECK_EQ(svc::url_encode("a b"), std::string("a+b"));
    CHECK_EQ(svc::url_encode("a/b?c=d&e"), std::string("a%2Fb%3Fc%3Dd%26e"));
    CHECK_EQ(svc::url_encode("a~b-c_d.e"), std::string("a~b-c_d.e"));
    CHECK_EQ(svc::url_encode("\xE4\xB8\xAD"), std::string("%E4%B8%AD"));
    CHECK_EQ(svc::url_encode(""), std::string(""));

    std::string url = svc::append_query("https://x.test/search", "page", "1");
    CHECK_EQ(url, std::string("https://x.test/search?page=1"));
    url = svc::append_query(url, "tags[]", "\xE6\x97\xA0\xE7\xA0\x81 \xE4\xB8\xAD\xE6\x96\x87");
    CHECK_EQ(url, std::string("https://x.test/search?page=1&tags%5B%5D=%E6%97%A0%E7%A0%81+%E4%B8%AD%E6%96%87"));
    url = svc::append_query(url, "broad", "on");
    CHECK_EQ(url, std::string("https://x.test/search?page=1&tags%5B%5D=%E6%97%A0%E7%A0%81+%E4%B8%AD%E6%96%87&broad=on"));

    CHECK_EQ(svc::url_host("https://User@Example.COM:8443/x"), std::string("example.com"));
    CHECK_EQ(svc::url_host("https://hanime1.me/"), std::string("hanime1.me"));
    CHECK_EQ(svc::url_path("https://x.test/login?next=1"), std::string("/login"));
    CHECK_EQ(svc::url_path("https://x.test"), std::string("/"));
    CHECK_EQ(svc::url_scheme("HTTPS://x"), std::string("https"));

    CHECK(svc::is_login_url("https://hanime1.me/login"));
    CHECK(svc::is_login_url("https://hanime1.me/login/"));
    CHECK(svc::is_login_url("https://hanime1.me/login?next=/"));
    CHECK(svc::is_login_url("https://hanime1.me/user/login"));
    CHECK(!svc::is_login_url("https://hanime1.me/login-help"));
    CHECK(!svc::is_login_url("https://hanime1.me/watch?v=1"));
    CHECK(!svc::is_login_url("https://hanime1.me/"));
    CHECK(svc::now_millis() > 0);
    CHECK(svc::now_seconds() > 0);
}

void test_next_reaction() {
    CommentReaction up;
    up.foreign_id = "19";
    up.is_positive = true;
    up.likes_count = 3;
    up.likes_sum = 2;

    const CommentReaction liked = parser::next_reaction(up, true);
    CHECK(liked.liked);
    CHECK(!liked.disliked);
    CHECK_EQ(liked.likes_count, static_cast<std::int64_t>(4));
    CHECK_EQ(liked.likes_sum, static_cast<std::int64_t>(3));
    CHECK_EQ(liked.foreign_id, std::string("19"));
    CHECK(liked.is_positive);

    const CommentReaction unliked = parser::next_reaction(liked, true);
    CHECK(!unliked.liked);
    CHECK(!unliked.disliked);
    CHECK_EQ(unliked.likes_count, static_cast<std::int64_t>(3));
    CHECK_EQ(unliked.likes_sum, static_cast<std::int64_t>(2));

    const CommentReaction liked_again = parser::next_reaction(unliked, true);
    CHECK(liked_again.liked);
    CHECK_EQ(liked_again.likes_count, static_cast<std::int64_t>(4));
    CHECK_EQ(liked_again.likes_sum, static_cast<std::int64_t>(3));

    CommentReaction down;
    down.foreign_id = "19";
    down.is_positive = false;
    down.likes_count = 3;
    down.likes_sum = 2;

    const CommentReaction disliked = parser::next_reaction(down, false);
    CHECK(disliked.disliked);
    CHECK(!disliked.liked);
    CHECK_EQ(disliked.likes_count, static_cast<std::int64_t>(2));
    CHECK_EQ(disliked.likes_sum, static_cast<std::int64_t>(1));

    const CommentReaction undisliked = parser::next_reaction(disliked, false);
    CHECK(!undisliked.disliked);
    CHECK(!undisliked.liked);
    CHECK_EQ(undisliked.likes_count, static_cast<std::int64_t>(3));
    CHECK_EQ(undisliked.likes_sum, static_cast<std::int64_t>(2));

    // Wrong-side request leaves the reaction untouched.
    CommentReaction mismatch;
    mismatch.foreign_id = "19";
    mismatch.is_positive = true;
    mismatch.likes_count = 1;
    mismatch.likes_sum = 1;
    const CommentReaction untouched = parser::next_reaction(mismatch, false);
    CHECK(!untouched.liked);
    CHECK(!untouched.disliked);
    CHECK_EQ(untouched.likes_count, static_cast<std::int64_t>(1));
    CHECK_EQ(untouched.likes_sum, static_cast<std::int64_t>(1));
    CHECK_EQ(untouched.foreign_id, std::string("19"));
    CHECK_EQ(untouched.is_positive, true);

    // Counts never go below zero.
    CommentReaction zero;
    zero.foreign_id = "7";
    zero.is_positive = true;
    zero.likes_count = 0;
    zero.likes_sum = 0;
    zero.liked = true;
    const CommentReaction cancelled = parser::next_reaction(zero, true);
    CHECK(!cancelled.liked);
    CHECK_EQ(cancelled.likes_count, static_cast<std::int64_t>(0));
    CHECK_EQ(cancelled.likes_sum, static_cast<std::int64_t>(-1));

    CommentReaction zero_down;
    zero_down.foreign_id = "7";
    zero_down.is_positive = false;
    zero_down.likes_count = 0;
    zero_down.likes_sum = 0;
    zero_down.disliked = true;
    const CommentReaction cancelled_down = parser::next_reaction(zero_down, false);
    CHECK(!cancelled_down.disliked);
    CHECK_EQ(cancelled_down.likes_count, static_cast<std::int64_t>(1));  // reference: (false,false) removes a dislike -> +1
    CHECK_EQ(cancelled_down.likes_sum, static_cast<std::int64_t>(1));

    // liked_options survive the transition.
    CommentReaction with_options;
    with_options.foreign_id = "21";
    with_options.is_positive = true;
    with_options.liked_options = std::vector<CommentOption>{CommentOption{"Nice", "nice", std::nullopt}};
    const CommentReaction next = parser::next_reaction(with_options, true);
    CHECK(next.liked_options.has_value());
    CHECK_EQ(next.liked_options->size(), static_cast<std::size_t>(1));
    CHECK_EQ(next.liked_options->at(0).value, std::string("nice"));
}

// ---------------------------------------------------------------------------------------------
// AppServices pre-network validation
// ---------------------------------------------------------------------------------------------

void test_service_offline_validation() {
    TempDir temp;
    AppServices svc(dir_string(temp.path));

    CHECK(!svc.session().logged_in);
    CHECK(!svc.session().user_id.has_value());
    CHECK(svc.export_cookies().empty());
    CHECK_EQ(svc.data_dir(), dir_string(temp.path));

    // Logout without a session is harmless.
    const SessionInfo out = svc.logout();
    CHECK(!out.logged_in);
    CHECK(svc.export_cookies().empty());

    CHECK_ERROR(svc.get_video("   "), "invalid", "视频代码不能为空。");
    CHECK_ERROR(svc.get_video(""), "invalid", "视频代码不能为空。");

    // Form actions validate the CSRF token before any network access.
    CHECK_ERROR(svc.set_favorite("abc", true, "   "), "auth", "登录状态已过期，请重新登录。");
    CHECK_ERROR(svc.set_my_list("list", "abc", true, ""), "auth", "登录状态已过期，请重新登录。");
    CHECK_ERROR(svc.create_playlist("abc", "  ", "desc", "tok"), "invalid", "播放列表名称不能为空。");
    CHECK_ERROR(svc.create_playlist("abc", "\t\n", "desc", "tok"), "invalid", "播放列表名称不能为空。");
    CHECK_ERROR(svc.create_playlist("abc", "title", "desc", "   "), "auth", "登录状态已过期，请重新登录。");
    CHECK_ERROR(svc.delete_playlist_item("  ", "tok"), "invalid", "无效的列表项 ID。");
    CHECK_ERROR(svc.delete_playlist_item("a/b", "tok"), "invalid", "无效的列表项 ID。");
    CHECK_ERROR(svc.delete_playlist_item("a?b", "tok"), "invalid", "无效的列表项 ID。");
    CHECK_ERROR(svc.delete_playlist_item("item", "  "), "auth", "登录状态已过期，请重新登录。");
    CHECK_ERROR(svc.delete_online_history("", "tok"), "invalid", "无效的视频代码。");
    CHECK_ERROR(svc.delete_online_history("a/b", "tok"), "invalid", "无效的视频代码。");
    CHECK_ERROR(svc.delete_online_history("abc", ""), "auth", "登录状态已过期，请重新登录。");

    // Comment validation, in the same order as comments.rs.
    CHECK_ERROR(svc.get_comment_replies("abc"), "invalid", "无法识别要查看回复的评论。");
    CHECK_ERROR(svc.get_comment_replies("123abc"), "invalid", "无法识别要查看回复的评论。");
    CHECK_ERROR(svc.get_comment_replies(std::string(129, '9')), "invalid", "无法识别要查看回复的评论。");
    CHECK_ERROR(svc.get_comment_replies(""), "invalid", "无法识别要查看回复的评论。");
    CHECK_ERROR_CODE(svc.get_comment_page("abc", std::nullopt), "invalid");
    CHECK_ERROR_CODE(svc.get_comment_page("a b", 10), "invalid");
    CHECK_ERROR_CODE(svc.get_comment_page("", 0), "invalid");

    CHECK_ERROR(svc.reply_comment("abc", "tok", "hello"), "invalid", "无法识别要回复的评论。");
    CHECK_ERROR(svc.reply_comment(" 123 ", "", "hello"), "auth", "评论会话已失效，请刷新评论后重试。");
    CHECK_ERROR(svc.reply_comment("123", "bad\r\ntoken", "hello"), "auth", "评论会话已失效，请刷新评论后重试。");
    CHECK_ERROR(svc.reply_comment("123", "tok", "   "), "invalid", "评论内容不能为空。");
    CHECK_ERROR(svc.reply_comment("123", "tok", "hello"), "auth", "登录状态已过期，请重新登录。");

    CHECK_ERROR(svc.post_comment("123", "tok", "user", "hello"), "invalid",
                "当前登录用户与评论会话不匹配，请重新加载评论。");
    CHECK_ERROR(svc.post_comment("123", "tok", "", "hello"), "invalid",
                "当前登录用户与评论会话不匹配，请重新加载评论。");
    CHECK_ERROR(svc.post_comment("123", "tok", "1", "   "), "invalid", "评论内容不能为空。");
    CHECK_ERROR(svc.post_comment("123", "tok", "1", std::string(1001, 'a')), "invalid",
                "评论内容不能超过 1000 个字符。");
    CHECK_ERROR_CODE(svc.post_comment("abc", "tok", "1", "hello"), "invalid");
    CHECK_ERROR(svc.post_comment("123", "tok", "1", "hello"), "auth", "登录状态已过期，请重新登录。");
    CHECK_ERROR(svc.post_comment("123", "", "1", "hello"), "auth", "评论会话已失效，请刷新评论后重试。");
    CHECK_ERROR(svc.post_comment("123", "tok", "1", "hello"), "auth", "登录状态已过期，请重新登录。");

    CommentReaction action;
    action.foreign_id = "19";
    action.is_positive = true;
    action.likes_count = 3;
    action.likes_sum = 2;
    CHECK_ERROR(svc.like_comment("", action, true), "auth", "评论会话已失效，请刷新评论后重试。");
    CHECK_ERROR(svc.like_comment("tok", action, true), "auth", "登录状态已过期，请重新登录。");

    // No secret ever lands in the history: history stays empty after those rejected calls.
    CHECK(svc.get_history().empty());
}

void test_service_base_change_and_cookie_logout() {
    TempDir temp;
    const std::string dir = dir_string(temp.path);
    AppServices svc(dir);

    // Switch to a refused loopback origin: save_settings attempts a refresh and must swallow
    // the failure, and the new origin must be persisted/normalised.
    Settings next = svc.get_settings();
    next.base_url = "http://127.0.0.1:1/";
    next.theme = "light";
    next.preferred_quality = "  1080P  ";
    next.remember_progress = false;
    const Settings saved = svc.save_settings(next);
    CHECK_EQ(saved.base_url, std::string("http://127.0.0.1:1"));
    CHECK_EQ(svc.base_url(), std::string("http://127.0.0.1:1"));
    CHECK_EQ(svc.origin(), std::string("http://127.0.0.1:1"));
    CHECK_EQ(saved.theme, std::string("light"));
    CHECK_EQ(saved.preferred_quality, std::string("1080P"));
    CHECK_EQ(saved.remember_progress, false);
    CHECK(!svc.session().logged_in);

    {
        AppServices reloaded(dir);
        CHECK_EQ(reloaded.base_url(), std::string("http://127.0.0.1:1"));
        CHECK_EQ(reloaded.get_settings().theme, std::string("light"));
        CHECK_EQ(reloaded.get_settings().preferred_quality, std::string("1080P"));
        CHECK_EQ(reloaded.get_settings().remember_progress, false);
    }

    // An invalid base URL is rejected and the stored one is left untouched.
    Settings bad = svc.get_settings();
    bad.base_url = "";
    CHECK_ERROR(svc.save_settings(bad), "invalid", "站点地址不能为空");
    CHECK_EQ(svc.base_url(), std::string("http://127.0.0.1:1"));
    bad.base_url = "ftp://example.com";
    CHECK_ERROR(svc.save_settings(bad), "invalid", "站点地址必须以 http:// 或 https:// 开头");
    CHECK_EQ(svc.base_url(), std::string("http://127.0.0.1:1"));

    // Cookie import -> refresh attempt (refused, swallowed) -> cached logged-out session.
    const std::int64_t now = svc::now_seconds();
    CookieInput clearance;
    clearance.name = "cf_clearance";
    clearance.value = "clearance-value";
    clearance.domain = "127.0.0.1";
    clearance.path = "/";
    clearance.secure = true;
    clearance.http_only = true;
    clearance.expires = now + 3600;
    CookieInput session_cookie;
    session_cookie.name = "hanime_session";
    session_cookie.value = "session-value";
    session_cookie.domain = "";
    session_cookie.path = "/";
    session_cookie.secure = true;
    session_cookie.http_only = true;
    session_cookie.expires = now + 3600;

    const SessionInfo after_import = svc.login_with_cookies({clearance, session_cookie});
    CHECK(!after_import.logged_in);
    CHECK(temp.path.wstring().find(L"hanime_service_test_") != std::wstring::npos);

    std::vector<CookieInput> exported = svc.export_cookies();
    CHECK_EQ(exported.size(), static_cast<std::size_t>(2));
    bool saw_clearance = false;
    bool saw_session = false;
    for (const auto& cookie : exported) {
        if (cookie.name == "cf_clearance") {
            saw_clearance = true;
            CHECK_EQ(cookie.value, std::string("clearance-value"));
            CHECK_EQ(cookie.expires, now + 3600);
        }
        if (cookie.name == "hanime_session") {
            saw_session = true;
            CHECK_EQ(cookie.value, std::string("session-value"));
            CHECK_EQ(cookie.domain, std::string("127.0.0.1"));
        }
    }
    CHECK(saw_clearance);
    CHECK(saw_session);

    // Logout clears auth cookies but keeps Cloudflare clearance.
    const SessionInfo logged_out = svc.logout();
    CHECK(!logged_out.logged_in);
    exported = svc.export_cookies();
    CHECK_EQ(exported.size(), static_cast<std::size_t>(1));
    CHECK_EQ(exported[0].name, std::string("cf_clearance"));
    CHECK_EQ(exported[0].value, std::string("clearance-value"));

    // Clearance persists across a restart; the session cookie is gone.
    {
        AppServices reloaded(dir);
        const auto cards = reloaded.export_cookies();
        CHECK_EQ(cards.size(), static_cast<std::size_t>(1));
        CHECK_EQ(cards[0].name, std::string("cf_clearance"));
        CHECK(!reloaded.session().logged_in);
    }

    // Importing again restores cookies; an expired cookie is not re-added.
    CookieInput expired = session_cookie;
    expired.name = "old_session";
    expired.expires = now - 100;
    svc.login_with_cookies({expired});
    exported = svc.export_cookies();
    CHECK_EQ(exported.size(), static_cast<std::size_t>(1));
    bool saw_old = false;
    for (const auto& cookie : exported) {
        if (cookie.name == "old_session") saw_old = true;
    }
    CHECK(!saw_old);

    // Clearing auth with only clearance present keeps it; a plain clear is not exposed but the
    // ctor reload still sees the file on disk.
    CHECK(svc.logout().logged_in == false);
    exported = svc.export_cookies();
    CHECK_EQ(exported.size(), static_cast<std::size_t>(1));
}

// ---------------------------------------------------------------------------------------------
// Live smoke (opt-in): HANIME_LIVE_SMOKE=1
// ---------------------------------------------------------------------------------------------

void run_live_smoke() {
    std::printf("[live] --- live network smoke (HANIME_LIVE_SMOKE=1) ---\n");
    {
        HttpClient client;
        HttpRequest request;
        request.url = "https://hanime1.me/";
        request.timeout_ms = 30000;
        request.connect_timeout_ms = 15000;
        try {
            const HttpResponse response = client.send(request);
            std::printf("[live] raw GET status=%ld final_url=%s bytes=%zu cf_challenge=%d content_type=%s\n",
                        response.status, response.final_url.c_str(), response.body.size(),
                        response.cf_challenge ? 1 : 0, response.content_type.c_str());
            std::string preview = response.body.substr(0, 200);
            for (char& ch : preview) {
                if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
            }
            std::printf("[live] body preview: %s\n", preview.c_str());
            ++g_checks;
            if (response.status == 0) ++g_failures;
        } catch (const AppError& error) {
            ++g_checks;
            ++g_failures;
            std::printf("[live] raw GET failed: code=%s message=%s\n", error.code().c_str(), error.message().c_str());
        }
    }

    TempDir temp;
    AppServices svc(dir_string(temp.path));
    HttpRequest probe;
    probe.url = "https://hanime1.me/";
    probe.timeout_ms = 30000;
    bool reachable = false;
    try {
        HttpClient client;
        const HttpResponse response = client.send(probe);
        reachable = response.status >= 200 && response.status < 400 && !response.cf_challenge;
    } catch (const AppError&) {
    }

    try {
        const HomePage home = svc.get_home();
        const std::size_t latest = home.latest_hanime.size() + home.latest_release.size();
        std::printf("[live] AppServices::get_home OK: logged_in=%d user_id=%s latest=%zu+%zu ecchi=%zu "
                    "watching_now=%zu banner=%d\n",
                    svc.session().logged_in ? 1 : 0, svc.session().user_id.value_or("-").c_str(),
                    home.latest_hanime.size(), home.latest_release.size(), home.ecchi_anime.size(),
                    home.watching_now.size(), home.banner.has_value() ? 1 : 0);
        ++g_checks;
    } catch (const AppError& error) {
        ++g_checks;
        if (reachable) ++g_failures;
        std::printf("[live] AppServices::get_home FAILED: code=%s message=%s\n", error.code().c_str(),
                    error.message().c_str());
    }

    try {
        const SearchOptions options = svc.get_search_options();
        std::printf("[live] search options: genres=%zu av_genres=%zu sort=%zu dates=%zu durations=%zu "
                    "tags_groups=%zu brands=%zu\n",
                    options.genres.size(), options.av_genres.size(), options.sort.size(), options.dates.size(),
                    options.durations.size(), options.tags.size(), options.brands.size());
        ++g_checks;
        if (options.genres.empty() || options.tags.size() < 2 || options.brands.empty()) ++g_failures;
        if (!options.genres.empty()) {
            const OptionItem& first = options.genres.front();
            std::printf("[live] first genre: label=%s value=\"%s\" (\"全部\" must map to empty)\n",
                        first.label.c_str(), first.value.c_str());
            ++g_checks;
            if (!first.value.empty()) ++g_failures;
        }
        if (!options.tags.empty()) {
            const TagGroup& group = options.tags.front();
            std::printf("[live] first tag group: %s (%zu items), first=%s\n", group.group.c_str(),
                        group.items.size(), group.items.empty() ? "-" : group.items.front().label.c_str());
        }
    } catch (const AppError& error) {
        ++g_checks;
        ++g_failures;
        std::printf("[live] get_search_options FAILED: code=%s message=%s\n", error.code().c_str(),
                    error.message().c_str());
    }

    if (reachable) {
        try {
            const SearchResult result = svc.search(SearchParams{});
            std::printf("[live] search page 1: items=%zu page=%u total_pages=%u\n", result.items.size(),
                        result.page, result.total_pages);
            ++g_checks;
            if (result.items.empty()) ++g_failures;
        } catch (const AppError& error) {
            ++g_checks;
            ++g_failures;
            std::printf("[live] search FAILED: code=%s message=%s\n", error.code().c_str(), error.message().c_str());
        }
    }
    std::printf("[live] --- end live smoke ---\n");
}

int main() {
    SetConsoleOutputCP(CP_UTF8);
    test_id_text_csrf_validation();
    test_base_url_and_url_helpers();
    test_next_reaction();
    test_service_offline_validation();
    test_service_base_change_and_cookie_logout();

    const char* live = std::getenv("HANIME_LIVE_SMOKE");
    if (live != nullptr && live[0] != '\0' && std::string(live) != "0") {
        run_live_smoke();
    }

    std::printf("test_service: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
