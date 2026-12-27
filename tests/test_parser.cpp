// Offline parser tests for the C++20 port.
//
// Ported from the reference Rust suites:
//   Han1meViewer-Desktop/src-tauri/tests/parser_tests.rs    (15 tests)
//   Han1meViewer-Desktop/src-tauri/tests/comments_tests.rs  (5 tests)
//   the pure comment helpers tested in comments.rs          (comment_code, next_reaction)
// plus a few extra smoke/coverage tests for paths the Rust suite leaves implicit.
//
// Build:
//   cl /std:c++20 /EHsc /utf-8 /Iinclude /Ithird_party /Ithird_party/lexbor-src/source ^
//      src\Parsing\Parser.cpp tests\test_parser.cpp build\lexbor\Release\lexbor_static.lib
//      /Fe:build\test_parser.exe
#include "hanime/Parser.h"

#include "hanime/Error.h"
#include "hanime/CookieImport.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace hanime;
using namespace hanime::parser;
using json = nlohmann::json;

int g_checks = 0;
int g_failures = 0;

template <class T>
void show_val(std::ostream& os, const T& v) {
    os << v;
}
inline void show_val(std::ostream& os, const std::nullopt_t&) { os << "None"; }
template <class T>
void show_val(std::ostream& os, const std::optional<T>& v) {
    if (v) {
        os << "Some(";
        show_val(os, *v);
        os << ")";
    } else {
        os << "None";
    }
}
template <class T>
void show_val(std::ostream& os, const std::vector<T>& v) {
    os << "[";
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) os << ", ";
        show_val(os, v[i]);
    }
    os << "]";
}

template <class A, class B>
bool check_eq_impl(const A& a, const B& b, const char* ea, const char* eb, const char* file, int line) {
    ++g_checks;
    if (a == b) return true;
    ++g_failures;
    std::cerr << "    FAIL " << file << ":" << line << "  " << ea << " == " << eb << "\n      lhs: ";
    show_val(std::cerr, a);
    std::cerr << "\n      rhs: ";
    show_val(std::cerr, b);
    std::cerr << "\n";
    return false;
}

#define CHECK(cond)                                                                \
    do {                                                                           \
        ++g_checks;                                                                \
        if (!(cond)) {                                                             \
            ++g_failures;                                                          \
            std::cerr << "    FAIL " << __FILE__ << ":" << __LINE__ << "  " #cond "\n"; \
        }                                                                          \
    } while (0)
#define CHECK_EQ(actual, expected) check_eq_impl((actual), (expected), #actual, #expected, __FILE__, __LINE__)

std::optional<std::string> Opt(const std::string& s) { return std::optional<std::string>(s); }

template <class F>
bool throws_code(F f, const std::string& code) {
    try {
        f();
    } catch (const AppError& e) {
        return e.code() == code;
    } catch (const std::exception& e) {
        std::cerr << "    unexpected non-AppError exception: " << e.what() << "\n";
        return false;
    }
    return false;
}

struct TestEntry {
    const char* name;
    void (*fn)();
};
std::vector<TestEntry>& registry() {
    static std::vector<TestEntry> r;
    return r;
}
struct Registrar {
    Registrar(const char* n, void (*f)()) { registry().push_back({n, f}); }
};
#define TEST(name)                                  \
    static void name();                             \
    static Registrar reg_##name(#name, name);       \
    static void name()

std::string replace_all(std::string s, const std::string& from, const std::string& to) {
    if (from.empty()) return s;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
    return s;
}

std::string replace_first(std::string s, const std::string& from, const std::string& to) {
    const size_t pos = s.find(from);
    if (pos != std::string::npos) s.replace(pos, from.size(), to);
    return s;
}

// ---------------------------------------------------------------------------------------------
// Fixtures (copied from parser_tests.rs)
// ---------------------------------------------------------------------------------------------

const std::string BASE = "https://hanime1.me";

std::string card(const std::string& code, const std::string& title) {
    return R"HTML(<div class="horizontal-card"><a href="/watch?v=)HTML" + code +
           R"HTML("><div class="thumb-container"><img src="/img/)HTML" + code +
           R"HTML(.jpg" alt=""><div class="duration">12:34</div><div class="stat-item">4.5</div><div class="stat-item">1.2K views</div></div></a><div class="title">)HTML" +
           title +
           R"HTML(</div><div class="subtitle">Artist )HTML" + code +
           R"HTML( • 2025-01-02</div><div class="stats-container"><div class="stat-item">7</div></div></div>)HTML";
}

std::string home_fixture() {
    std::string rows;
    for (uint32_t i = 0; i < 14; ++i) {
        std::string inner;
        switch (i) {
            case 0:
            case 1:
            case 2:
            case 3:
            case 5:
            case 6:
            case 7:
            case 8:
            case 10:
            case 11:
            case 13:
                inner = card(std::to_string(1000 + i), "Card " + std::to_string(i));
                break;
            case 12:
                inner = R"HTML(<a class="home-rows-videos-div" href="/watch?v=9001"><img src="/img/9001.jpg" alt=""><div class="home-rows-videos-title">Trailer One</div><div class="video-card-inner"><div class="hidden-xs">2025-02-01</div></div></a>)HTML";
                break;
            default:
                break;
        }
        rows += "<div class=\"home-row\">" + inner + "</div>";
    }
    return R"HTML(<!doctype html><html><body>
<form><input type="hidden" name="_token" value="tok123"></form>
<div id="user-modal-dp-wrapper"><img src="/images/avatar.png"><span id="user-modal-name">Tester</span></div>
<a id="user-modal-trigger" href="/user/4242">profile</a>
<div class="banner-prev"><img src="/images/banner.jpg" alt="Banner Title"></div>
<div id="home-banner-wrapper"><h4>Banner desc</h4><script>var banner = '/watch?v=555';</script></div>
<div id="home-rows-wrapper">)HTML" + rows + R"HTML(</div>
</body></html>)HTML";
}

std::string video_fixture() {
    return R"HTML(<!doctype html><html><body>
<input type="hidden" name="_token" value="csrf-video">
<input type="hidden" name="like-user-id" value="4242">
<input type="hidden" name="like-status" value="1">
<input type="hidden" name="likes-count" value="1234">
<input type="hidden" name="unlikes-count" value="7">
<h4 id="shareBtn-title">Video Title JP</h4>
<video id="player" poster="/covers/777.jpg">
  <source src="/media/777-1080p.mp4" size="1080" type="video/mp4">
  <source src="/media/777-720p.mp4" size="720" type="video/mp4">
  <source src="/media/777-unknown.mp4" type="video/mp4">
</video>
<div class="video-details-wrapper">
  <div class="top"><div class="inner"><div class="views-line">觀看次數：1.2萬次 2025-01-02</div></div></div>
  <div class="detail-line"><p class="caption-title">Chinese Title</p><div class="video-caption-text">Introduction text</div></div>
  <div class="artist-row"><a href="/artist/9"><div><img src="/avatars/artist.jpg" style="position: absolute; border-radius: 50%;"></div></a></div>
  <div class="artist-block"><a id="video-artist-name" href="/artist/9">Artist Name</a><p>Action</p></div>
</div>
<div class="tag-block">
  <div class="single-video-tag"><a href="/search?tags%5B%5D=romance">#Romance (1)</a></div>
  <div class="single-video-tag"><a href="/search?tags%5B%5D=action">#Action</a></div>
  <div class="single-video-tag"><span>No link</span></div>
</div>
<label id="playlist-save-checkbox"><input type="checkbox" checked> Watch Later</label>
<div class="playlist-checkbox-wrapper"><span>My List A</span><input id="listA" type="checkbox" checked></div>
<div class="playlist-checkbox-wrapper"><span>My List B</span><input id="listB" type="checkbox"></div>
<div class="video-playlist-wrapper">
  <div id="playlist-top-block"><h4><span style="font-size: 12px; color: #aaa; font-weight: normal; margin-right: 4px;"> 系列 </span><a href="/playlist?list=pl1">Playlist Name</a></h4></div>
  <div id="playlist-scroll">
    <div class="playlist-hover-wrap videos-scroll" data-href="/watch?v=8001">
      <div class="thumb-container"><img class="main-thumb" src="/img/8001.jpg"><div class="duration">10:00</div><div class="stat-item">4.8</div><div class="stat-item">5K views</div></div>
      <h4 class="video-title"><a href="/watch?v=8001">Playlist Item 1</a></h4>
      <div class="meta-author"><a href="/artist/1">Artist P</a></div>
      <div class="meta-stats"><a href="/genre/action">Action</a><span>2025-01-01</span></div>
    </div>
    <div class="playlist-hover-wrap videos-scroll" data-href="/watch?v=8002">
      <div class="thumb-container"><img class="main-thumb" src="/img/8002.jpg"><div class="duration">09:00</div><div class="stat-item">4.1</div><div class="stat-item">2K views</div></div>
      <h4 class="video-title"><a href="/watch?v=8002">Playlist Item 2</a></h4>
      <div class="meta-author"><a href="/artist/2">Artist Q</a></div>
      <div class="meta-stats"><a href="/genre/drama">Drama</a><span>2025-01-02</span></div>
    </div>
  </div>
</div>
<div id="variation-switcher-bar">
  <button type="button" data-var-key="v2" class="active">Version 2</button>
  <button type="button" data-var-key="v1">Version 1</button>
</div>
<div id="related-tabcontent"><div>
  <div class="horizontal-card"><a href="/watch?v=8101"><div class="thumb-container"><img src="/img/8101.jpg"><div class="duration">11:00</div><div class="stat-item">4.0</div><div class="stat-item">1K views</div></div></a><div class="title">Related One</div><div class="subtitle">Artist R • 2025-01-03</div></div>
</div></div>
<a class="video-comic-btn" href="https://comic.example/1">Comic</a>
<span id="tab-comments-count">42</span>
<script>
var playbackVersions = [
  {"key":"v1","title":"Version 1","duration_text":"12:00","qualities":{"1080p":"/v/1-1080.mp4","720p":"/v/1-720.mp4"}},
  {"key":"v2","title":"Version 2","duration_text":"10:00","sd":"/v/2-480p.mp4"}
];
var activeKey = "v2";
</script>
</body></html>)HTML";
}

// comments_tests.rs fixtures
const std::string FUNCTION = R"HTML(<div id="comment-like-form-wrapper"><input type="hidden" name="_token" value="csrf"><input type="hidden" name="foreign_type" value="comment"><input type="hidden" name="foreign_id" value="901"><input type="hidden" name="is_positive" value="1"><input type="hidden" name="comment-likes-count" value="3"><input type="hidden" name="comment-likes-sum" value="2"><input type="hidden" name="like-comment-status" value="0"><input type="hidden" name="unlike-comment-status" value="0"></div>)HTML";

std::string comment_card(const std::string& id, const std::string& body) {
    return R"HTML(<div class="comment-item-block" data-comment-id=")HTML" + id +
           R"HTML("><div class="comment-index-text"><a>Alice</a><span>2小時前</span></div><div><span class="comment-index-text">)HTML" +
           body + R"HTML(</span><span class="comment-index-text">Alias</span></div>)HTML" + FUNCTION +
           R"HTML(<div class="load-replies-btn"><div class="load-replies-btn-text">查看 2 則回覆</div></div></div>)HTML";
}

//Website structure: Each reply is a data-reply-id node that comes with its own author, content, and like form.
std::string wrapped_reply(const std::string& id, const std::string& name, const std::string& text,
                          const std::string& parent_id = "643919") {
    return R"HTML(<div data-reply-id=")HTML" + id +
           R"HTML("><div class="report-btn-wrapper"><a href="/user/1"><img src="https://img/)HTML" + id +
           R"HTML(.jpg"></a><div class="comment-index-text"><a href="/user/1">)HTML" + name +
           R"HTML(</a>&nbsp;<span>5分鐘前</span></div><div class="comment-index-text"><span class="notif-highlight-text">)HTML" +
           text + R"HTML(</span></div></div><div><form class="comment-like-form"><input type="hidden" name="foreign_type" value="reply"><input type="hidden" id="foreign_id" name="foreign_id" value=")HTML" +
           id +
           R"HTML("><input type="hidden" name="comment-likes-count" value="2"><input type="hidden" name="comment-likes-sum" value="1"><input type="hidden" name="like-comment-status" value="0"><input type="hidden" name="unlike-comment-status" value="0"><span style="color:white">thumb_up</span><span style="color:gray">2</span></form><span class="comment-reply-btn" data-comment-id=")HTML" +
           parent_id + R"HTML(">回覆</span></div></div>)HTML";
}

// ---------------------------------------------------------------------------------------------
// URL helpers
// ---------------------------------------------------------------------------------------------

TEST(absolute_url_resolves_site_relative_paths) {
    CHECK_EQ(absolute_url(BASE, "/watch?v=1"), std::string("https://hanime1.me/watch?v=1"));
    CHECK_EQ(absolute_url(BASE, "images/a.jpg"), std::string("https://hanime1.me/images/a.jpg"));
    CHECK_EQ(absolute_url("https://hanime1.me/", "https://cdn.example/x.jpg"), std::string("https://cdn.example/x.jpg"));
    CHECK_EQ(absolute_url(BASE, "data:image/png;base64,AAA"), std::string("data:image/png;base64,AAA"));
    CHECK_EQ(absolute_url(BASE, "   "), std::string(""));
    CHECK_EQ(absolute_url("not a url", "/x"), std::string("/x"));
}

TEST(absolute_url_handles_base_paths_queries_and_dot_segments) {
    // Replaces the Rust `base_url_normalisation` test: normalize_base_url lives in store.rs, not
    // the parser contract. It exercises the parser's own base handling instead.
    CHECK_EQ(absolute_url("https://hanime1.me", "?page=2"), std::string("https://hanime1.me/?page=2"));
    CHECK_EQ(absolute_url("https://hanime1.me", "//cdn.example/a.jpg"), std::string("https://cdn.example/a.jpg"));
    // The base is treated as a directory (reference appends '/'), so this mirrors
    // Url::parse(base + "/").join(rel).
    CHECK_EQ(absolute_url("https://hanime1.me/a/b/page", "c.jpg"), std::string("https://hanime1.me/a/b/page/c.jpg"));
    CHECK_EQ(absolute_url("https://hanime1.me/a/b/page", "../c.jpg"), std::string("https://hanime1.me/a/b/c.jpg"));
    CHECK_EQ(absolute_url("https://hanime1.me/watch?v=1#frag", "#top"), std::string("https://hanime1.me/watch?v=1#top"));
    // base with query/fragment is still treated as a directory prefix, like the reference.
    CHECK_EQ(absolute_url("https://hanime1.me/?x=1#frag", "/x"), std::string("https://hanime1.me/x"));
}

TEST(video_code_is_extracted_from_watch_urls) {
    CHECK_EQ(video_code_from("https://hanime1.me/watch?v=12345"), Opt("12345"));
    CHECK_EQ(video_code_from("/watch?v=777"), Opt("777"));
    CHECK_EQ(video_code_from("https://hanime1.me/watch?t=1&v=99"), Opt("99"));
    CHECK_EQ(video_code_from("https://hanime1.me/search?query=x"), std::nullopt);
    CHECK_EQ(video_code_from(""), std::nullopt);
}

TEST(login_token_and_form_errors_are_extracted) {
    const std::string login = R"HTML(<html><body><form><input type="hidden" name="_token" value="abc123"></form></body></html>)HTML";
    CHECK_EQ(extract_token_from_login_page(login), Opt("abc123"));
    CHECK_EQ(extract_token_from_login_page("<html><body><input name=\"_token\" value=\"\"></body></html>"), std::nullopt);
    CHECK_EQ(extract_token_from_login_page("<html><body>nothing</body></html>"), std::nullopt);

    CHECK_EQ(extract_error_message(R"HTML(<div class="alert-danger">  Bad   credentials </div>)HTML"), Opt("Bad credentials"));
    CHECK_EQ(extract_error_message(""), std::nullopt);
    CHECK_EQ(extract_error_message("<div>ok</div>"), std::nullopt);
}

// ---------------------------------------------------------------------------------------------
// Home
// ---------------------------------------------------------------------------------------------

TEST(parse_home_extracts_account_banner_and_all_rows) {
    const HomePage home = parse_home(home_fixture(), BASE);

    CHECK_EQ(home.csrf_token, Opt("tok123"));
    CHECK_EQ(home.username, Opt("Tester"));
    CHECK_EQ(home.user_id, Opt("4242"));
    CHECK_EQ(home.avatar_url, Opt("https://hanime1.me/images/avatar.png"));

    CHECK(home.banner.has_value());
    if (home.banner) {
        const Banner& banner = *home.banner;
        CHECK_EQ(banner.title, std::string("Banner Title"));
        CHECK_EQ(banner.description, Opt("Banner desc"));
        CHECK_EQ(banner.pic_url, std::string("https://hanime1.me/images/banner.jpg"));
        CHECK_EQ(banner.video_code, Opt("555"));
    }

    CHECK(!home.latest_release.empty());
    CHECK(!home.latest_hanime.empty());
    CHECK(!home.ecchi_anime.empty());
    CHECK(!home.short_episode_anime.empty());
    CHECK(!home.motion_anime.empty());
    CHECK(!home.three_dcg.empty());
    CHECK(!home.two_point_five_d_anime.empty());
    CHECK(!home.two_d_anime.empty());
    CHECK(!home.ai_generated.empty());
    CHECK(!home.mmd.empty());
    CHECK(!home.watching_now.empty());
    if (!home.latest_release.empty()) CHECK_EQ(home.latest_release[0].video_code, std::string("1000"));
    if (!home.latest_hanime.empty()) CHECK_EQ(home.latest_hanime[0].video_code, std::string("1001"));
    if (!home.ecchi_anime.empty()) CHECK_EQ(home.ecchi_anime[0].video_code, std::string("1002"));
    if (!home.short_episode_anime.empty()) CHECK_EQ(home.short_episode_anime[0].video_code, std::string("1003"));
    if (!home.motion_anime.empty()) CHECK_EQ(home.motion_anime[0].video_code, std::string("1005"));
    if (!home.three_dcg.empty()) CHECK_EQ(home.three_dcg[0].video_code, std::string("1006"));
    if (!home.two_point_five_d_anime.empty()) CHECK_EQ(home.two_point_five_d_anime[0].video_code, std::string("1007"));
    if (!home.two_d_anime.empty()) CHECK_EQ(home.two_d_anime[0].video_code, std::string("1008"));
    if (!home.ai_generated.empty()) CHECK_EQ(home.ai_generated[0].video_code, std::string("1010"));
    if (!home.mmd.empty()) CHECK_EQ(home.mmd[0].video_code, std::string("1011"));
    if (!home.watching_now.empty()) CHECK_EQ(home.watching_now[0].video_code, std::string("1013"));
    CHECK(home.cosplay.empty());

    if (!home.latest_release.empty()) {
        const HanimeInfo& first = home.latest_release[0];
        CHECK_EQ(first.title, std::string("Card 0"));
        CHECK_EQ(first.cover_url, std::string("https://hanime1.me/img/1000.jpg"));
        CHECK_EQ(first.item_type, 0);
        CHECK_EQ(first.duration, Opt("12:34"));
        CHECK_EQ(first.views, Opt("1.2K views"));
        CHECK_EQ(first.current_artist, Opt("Artist 1000"));
        CHECK_EQ(first.upload_time, Opt("2025-01-02"));
        CHECK_EQ(first.reviews, Opt("7"));
    }

    CHECK_EQ(home.new_anime_trailer.size(), size_t(1));
    if (!home.new_anime_trailer.empty()) {
        const HanimeInfo& trailer = home.new_anime_trailer[0];
        CHECK_EQ(trailer.video_code, std::string("9001"));
        CHECK_EQ(trailer.title, std::string("Trailer One"));
        CHECK_EQ(trailer.item_type, 1);
        CHECK_EQ(trailer.cover_url, std::string("https://hanime1.me/img/9001.jpg"));
        CHECK_EQ(trailer.upload_time, Opt("2025-02-01"));
    }
}

TEST(parse_home_without_content_is_empty_and_does_not_panic) {
    const HomePage home = parse_home("<html><body><div id=\"home-rows-wrapper\"></div></body></html>", BASE);
    CHECK(!home.username.has_value());
    CHECK(!home.banner.has_value());
    CHECK(home.latest_release.empty());
    CHECK(home.new_anime_trailer.empty());
}

// ---------------------------------------------------------------------------------------------
// Search
// ---------------------------------------------------------------------------------------------

TEST(parse_search_reads_normal_cards_and_max_page) {
    const std::string html =
        R"HTML(<html><body><input id="skip-page-input" oninput="validateNumberInput(this, 1, 7)"><div class="content-padding-new">)HTML" +
        card("2001", "One") + card("2002", "Two") + "</div></body></html>";
    const SearchResult result = parse_search(html, BASE, 3);
    CHECK_EQ(result.items.size(), size_t(2));
    CHECK_EQ(result.total_pages, 7u);
    CHECK_EQ(result.page, 3u);
    if (result.items.size() == 2) {
        CHECK_EQ(result.items[0].video_code, std::string("2001"));
        CHECK_EQ(result.items[1].title, std::string("Two"));
    }
}

TEST(parse_search_reads_simplified_cards) {
    const std::string html = R"HTML(<html><body><div class="home-rows-videos-wrapper">
<a class="home-rows-videos-div" href="/watch?v=2101"><img src="/i/1.jpg"><div class="home-rows-videos-title">S1</div></a>
<a class="home-rows-videos-div" href="/watch?v=2102"><img src="/i/2.jpg"><div class="home-rows-videos-title">S2</div></a>
</div></body></html>)HTML";
    const SearchResult result = parse_search(html, BASE, 1);
    CHECK_EQ(result.items.size(), size_t(2));
    CHECK_EQ(result.total_pages, 1u);
    if (result.items.size() == 2) {
        CHECK_EQ(result.items[0].item_type, 1);
        CHECK_EQ(result.items[0].video_code, std::string("2101"));
        CHECK_EQ(result.items[1].video_code, std::string("2102"));
        CHECK_EQ(result.items[1].title, std::string("S2"));
    }
}

// ---------------------------------------------------------------------------------------------
// Lists / playlists
// ---------------------------------------------------------------------------------------------

TEST(parse_my_list_keeps_playlist_item_ids) {
    const std::string item = replace_all(card("3001", "Liked One"), "class=\"horizontal-card\"",
                                         "class=\"user-tab-item-wrapper\" id=\"playlist-item-501\"");
    const std::string html =
        R"HTML(<html><body><input type="hidden" name="_token" value="tok-my"><div id="playlist-show-description">My liked list</div><div class="horizontal-row">)HTML" +
        item + R"HTML(</div><input id="skip-page-input" oninput="validateNumberInput(this, 1, 4)"></body></html>)HTML";
    const MyListResult result = parse_my_list(html, BASE);
    CHECK_EQ(result.items.size(), size_t(1));
    if (!result.items.empty()) {
        CHECK_EQ(result.items[0].video_code, std::string("3001"));
        CHECK_EQ(result.items[0].playlist_item_id, Opt("501"));
    }
    CHECK_EQ(result.description, Opt("My liked list"));
    CHECK_EQ(result.csrf_token, Opt("tok-my"));
    CHECK_EQ(result.max_page, 4u);
}

TEST(parse_playlist_page_uses_playlist_description_and_pagination) {
    const std::string item = replace_all(card("3101", "Custom One"), "class=\"horizontal-card\"",
                                         "class=\"user-tab-item-wrapper\" id=\"playlist-item-88\"");
    const std::string html =
        R"HTML(<html><body><input type="hidden" name="_token" value="tok-pl"><p class="playlist-description">Custom list</p><div class="playlist-video-list">)HTML" +
        item + R"HTML(</div><ul class="pagination"><li><a class="page-link" href="/playlist?list=abc&amp;page=3">3</a></li></ul></body></html>)HTML";
    const MyListResult result = parse_playlist_page(html, BASE);
    CHECK_EQ(result.items.size(), size_t(1));
    if (!result.items.empty()) CHECK_EQ(result.items[0].playlist_item_id, Opt("88"));
    CHECK_EQ(result.description, Opt("Custom list"));
    CHECK_EQ(result.max_page, 3u);
}

TEST(parse_playlist_summaries_reads_codes_titles_and_totals) {
    const std::string html = R"HTML(<html><body><input type="hidden" name="_token" value="tok-lists"><div class="user-tab-item-wrapper"><a class="video-link" href="/playlist?list=abc123&amp;page=1"><img class="main-thumb" src="/img/pl.jpg"></a><div class="title">My Playlist</div><div class="stat-item">12 videos</div></div></body></html>)HTML";
    const PlaylistsResult result = parse_playlist_summaries(html, BASE);
    CHECK_EQ(result.playlists.size(), size_t(1));
    if (!result.playlists.empty()) {
        const PlaylistSummary& p = result.playlists[0];
        CHECK_EQ(p.list_code, std::string("abc123"));
        CHECK_EQ(p.title, std::string("My Playlist"));
        CHECK_EQ(p.total, int64_t(12));
        CHECK_EQ(p.cover_url, Opt("https://hanime1.me/img/pl.jpg"));
    }
    CHECK_EQ(result.csrf_token, Opt("tok-lists"));
    CHECK_EQ(result.max_page, 1u);
}

// ---------------------------------------------------------------------------------------------
// User account
// ---------------------------------------------------------------------------------------------

TEST(parse_user_account_extracts_profile_fields) {
    const std::string html = R"HTML(<html><head><meta name="csrf-token" content="meta-token"></head><body>
<img id="playlist-avatar" src="/avatars/me.png">
<input name="name" value="  Tester  ">
<input id="email" name="email" value=" tester@example.com ">
<div class="profile-sub-stats-id">ID: 4242</div>
<span id="user-modal-created">2024-01-01</span>
<div class="profile-sub-stats-new-line">10 subscribers 20 videos</div>
</body></html>)HTML";
    const UserAccount account = parse_user_account(html, BASE);
    CHECK_EQ(account.csrf_token, Opt("meta-token"));
    CHECK_EQ(account.avatar_url, std::string("https://hanime1.me/avatars/me.png"));
    CHECK_EQ(account.username, std::string("Tester"));
    CHECK_EQ(account.email, std::string("tester@example.com"));
    CHECK_EQ(account.user_id, std::string("4242"));
    CHECK_EQ(account.joined_label, Opt("2024-01-01"));
    CHECK_EQ(account.subscriber_count, int64_t(10));
    CHECK_EQ(account.video_count, int64_t(20));
    CHECK(account.email_editable);

    const std::string disabled = replace_all(html, R"HTML(<input id="email" name="email" value=" tester@example.com ">)HTML",
                                            R"HTML(<input id="email" name="email" value=" tester@example.com " disabled>)HTML");
    const UserAccount account2 = parse_user_account(disabled, BASE);
    CHECK(!account2.email_editable);
}

TEST(parse_user_account_surfaces_form_errors) {
    try {
        (void)parse_user_account(
            R"HTML(<html><body><div class="alert-danger"> Invalid credentials </div></body></html>)HTML", BASE);
        CHECK(false);
    } catch (const AppError& err) {
        CHECK_EQ(err.code(), std::string("invalid"));
        CHECK_EQ(err.message(), std::string("Invalid credentials"));
    }
    CHECK(throws_code([] { (void)parse_user_account("<html><body>empty</body></html>", BASE); }, "parse"));
}

// ---------------------------------------------------------------------------------------------
// Video
// ---------------------------------------------------------------------------------------------

TEST(parse_video_extracts_full_detail) {
    const HanimeVideo video = parse_video(video_fixture(), BASE);

    CHECK_EQ(video.title, std::string("Video Title JP"));
    CHECK_EQ(video.cover_url, std::string("https://hanime1.me/covers/777.jpg"));
    CHECK_EQ(video.chinese_title, Opt("Chinese Title"));
    CHECK_EQ(video.introduction, Opt("Introduction text"));
    CHECK_EQ(video.upload_time, Opt("2025-01-02"));
    CHECK_EQ(video.views, Opt("1.2萬次"));
    CHECK_EQ(video.csrf_token, Opt("csrf-video"));
    CHECK_EQ(video.current_user_id, Opt("4242"));
    CHECK(video.is_fav);
    CHECK(!video.is_unlike);
    CHECK_EQ(video.fav_times, std::optional<int64_t>(1234));
    CHECK_EQ(video.unlikes_count, std::optional<int64_t>(7));

    CHECK_EQ(video.video_urls.size(), size_t(3));
    if (video.video_urls.size() == 3) {
        CHECK_EQ(video.video_urls[0].quality, std::string("1080P"));
        CHECK_EQ(video.video_urls[1].quality, std::string("720P"));
        CHECK_EQ(video.video_urls[2].quality, std::string("Unknown"));
        CHECK_EQ(video.video_urls[0].link, std::string("https://hanime1.me/media/777-1080p.mp4"));
        CHECK_EQ(video.video_urls[0].subtype, Opt("mp4"));
        CHECK_EQ(video.video_urls[2].link, std::string("https://hanime1.me/media/777-unknown.mp4"));
    }

    CHECK_EQ(video.tags.size(), size_t(2));
    if (video.tags.size() == 2) {
        CHECK_EQ(video.tags[0], std::string("Romance"));
        CHECK_EQ(video.tags[1], std::string("Action"));
    }
    CHECK(video.my_list.is_watch_later);
    CHECK_EQ(video.my_list.my_list_info.size(), size_t(2));
    if (video.my_list.my_list_info.size() == 2) {
        CHECK_EQ(video.my_list.my_list_info[0].code, std::string("listA"));
        CHECK_EQ(video.my_list.my_list_info[0].title, std::string("My List A"));
        CHECK(video.my_list.my_list_info[0].is_selected);
        CHECK_EQ(video.my_list.my_list_info[1].code, std::string("listB"));
        CHECK(!video.my_list.my_list_info[1].is_selected);
    }

    CHECK(video.playlist.has_value());
    if (video.playlist) {
        const Playlist& playlist = *video.playlist;
        CHECK_EQ(playlist.playlist_name, Opt("Playlist Name"));
        CHECK_EQ(playlist.title_label, Opt("系列"));
        CHECK_EQ(playlist.list_code, Opt("pl1"));
        CHECK_EQ(playlist.video.size(), size_t(2));
        if (!playlist.video.empty()) {
            const HanimeInfo& first = playlist.video[0];
            CHECK_EQ(first.video_code, std::string("8001"));
            CHECK_EQ(first.title, std::string("Playlist Item 1"));
            CHECK(first.is_playing);
            CHECK_EQ(first.duration, Opt("10:00"));
            CHECK_EQ(first.views, Opt("5K views"));
            CHECK_EQ(first.reviews, Opt("4.8"));
            CHECK_EQ(first.current_artist, Opt("Artist P"));
            CHECK_EQ(first.genre, Opt("Action"));
            CHECK_EQ(first.upload_time, Opt("2025-01-01"));
            CHECK_EQ(first.cover_url, std::string("https://hanime1.me/img/8001.jpg"));
        }
        if (playlist.video.size() == 2) CHECK(playlist.video[1].is_playing);
    }

    CHECK_EQ(video.related_hanimes.size(), size_t(1));
    if (!video.related_hanimes.empty()) {
        CHECK_EQ(video.related_hanimes[0].video_code, std::string("8101"));
        CHECK_EQ(video.related_hanimes[0].title, std::string("Related One"));
    }

    CHECK(video.artist.has_value());
    if (video.artist) {
        const Artist& artist = *video.artist;
        CHECK_EQ(artist.name, std::string("Artist Name"));
        CHECK_EQ(artist.avatar_url, Opt("https://hanime1.me/avatars/artist.jpg"));
        CHECK_EQ(artist.genre, Opt("Action"));
    }

    CHECK_EQ(video.original_comic, Opt("https://comic.example/1"));
    CHECK_EQ(video.comment_count, std::optional<int64_t>(42));

    CHECK_EQ(video.versions.size(), size_t(2));
    if (video.versions.size() == 2) {
        CHECK_EQ(video.versions[0].key, std::string("v2"));
        CHECK_EQ(video.versions[1].key, std::string("v1"));
        CHECK_EQ(video.versions[0].title, std::string("Version 2"));
        CHECK_EQ(video.versions[0].duration_text, Opt("10:00"));
        CHECK_EQ(video.versions[0].video_urls.size(), size_t(1));
        if (!video.versions[0].video_urls.empty()) {
            CHECK_EQ(video.versions[0].video_urls[0].quality, std::string("480P"));
        }
        CHECK_EQ(video.versions[1].video_urls.size(), size_t(2));
        if (video.versions[1].video_urls.size() == 2) {
            CHECK_EQ(video.versions[1].video_urls[0].quality, std::string("1080P"));
            CHECK_EQ(video.versions[1].video_urls[1].quality, std::string("720P"));
            CHECK_EQ(video.versions[1].video_urls[0].link, std::string("/v/1-1080.mp4"));
        }
    }
    CHECK_EQ(video.current_version_key, Opt("v2"));
}

TEST(parse_video_reports_missing_page_title) {
    CHECK(throws_code([] { (void)parse_video("<html><body><p>blocked</p></body></html>", BASE); }, "parse"));
}

// ---------------------------------------------------------------------------------------------
// Video comments
// ---------------------------------------------------------------------------------------------

TEST(pages_project_raw_card_content_and_allow_reply_ids) {
    const std::string html =
        R"HTML(<input type="hidden" name="comment-user-id" value="42"><div id="comment-scroll-sentinel" data-has-more="1" data-next-offset="100"></div>)HTML" +
        comment_card("701", "first &lt;b&gt;literal&lt;/b&gt;<br>second\nline");
    const CommentPage page = parse_comment_page(json{{"items_html", html}}.dump());
    CHECK_EQ(page.user_id, Opt("42"));
    CHECK_EQ(page.csrf_token, Opt("csrf"));
    CHECK(page.has_more);
    CHECK_EQ(page.next_offset, std::optional<uint32_t>(100));
    CHECK_EQ(page.items.size(), size_t(1));
    if (!page.items.empty()) {
        const VideoComment& comment = page.items[0];
        CHECK_EQ(comment.id, Opt("701"));
        CHECK_EQ(comment.key, std::string("701"));
        CHECK_EQ(comment.reply_target_id, Opt("901"));
        CHECK_EQ(comment.content, std::string("first <b>literal</b>\nsecond\nline"));
        CHECK_EQ(comment.username, std::string("Alice"));
        CHECK_EQ(comment.date, std::string("2小時前"));
        CHECK_EQ(comment.reply_count, 2u);
        CHECK(comment.has_more_replies);
        CHECK(comment.action.has_value());
        if (comment.action) {
            const CommentReaction& action = *comment.action;
            CHECK_EQ(action.foreign_id, std::string("901"));
            CHECK(action.is_positive);
            CHECK_EQ(action.likes_count, int64_t(3));
            CHECK_EQ(action.likes_sum, int64_t(2));
            CHECK(!action.liked);
        }
    }
    CHECK(throws_code([] { (void)parse_comment_page("{}"); }, "parse"));
    CHECK(throws_code([] { (void)parse_comment_page(R"JSON({"has_more": true, "items_html": ""})JSON"); }, "parse"));
    CHECK(throws_code([] {
        (void)parse_comment_page(R"JSON({"has_more":false,"items_html":"<div class='comment-item-block'></div>"})JSON");
    }, "parse"));
    const CommentPage empty = parse_comment_page(R"JSON({"has_more":false,"items_html":"","comment_count":0})JSON");
    CHECK(empty.items.empty());
    CHECK_EQ(empty.total_count, std::optional<uint32_t>(0));
    const CommentPage anonymous = parse_comment_page(
        R"JSON({"has_more":false,"items_html":"<div class='comment-item-block' data-comment-id='702'><div class='comment-index-text'><a>Bob</a><span>刚刚</span></div><span class='comment-index-text'>only reading</span></div>"})JSON");
    CHECK_EQ(anonymous.items.size(), size_t(1));
    if (!anonymous.items.empty()) {
        CHECK_EQ(anonymous.items[0].id, Opt("702"));
        CHECK_EQ(anonymous.items[0].content, std::string("only reading"));
        CHECK(!anonymous.items[0].action.has_value());
    }
}

TEST(wrapped_reply_nodes_are_parsed_individually_and_keep_their_own_action) {
    const std::string single = "<div id=\"reply-start-643919\">" + wrapped_reply("304320", "Alice", "only reply") +
                               "</div>";
    const std::vector<VideoComment> one =
        parse_comment_replies(json{{"comment_id", "643919"}, {"replies", single}}.dump());
    CHECK_EQ(one.size(), size_t(1));
    if (!one.empty()) {
        CHECK_EQ(one[0].id, Opt("304320"));
        CHECK_EQ(one[0].reply_target_id, Opt("643919"));
        CHECK_EQ(one[0].username, std::string("Alice"));
        CHECK_EQ(one[0].content, std::string("only reply"));
        CHECK_EQ(one[0].avatar_url, std::string("https://img/304320.jpg"));
        CHECK(one[0].is_reply);
    }

    const std::string three = "<div id=\"reply-start-643919\">" + wrapped_reply("304320", "Alice", "first") +
                              wrapped_reply("304333", "Bob", "second") +
                              wrapped_reply("304336", "Carol", "third") + "</div>";
    const std::vector<VideoComment> replies =
        parse_comment_replies(json{{"comment_id", "643919"}, {"replies", three}}.dump());
    CHECK_EQ(replies.size(), size_t(3));
    if (replies.size() == 3) {
        const std::vector<std::string> ids{"304320", "304333", "304336"};
        const std::vector<std::string> texts{"first", "second", "third"};
        for (size_t i = 0; i < replies.size(); ++i) {
            CHECK_EQ(replies[i].id, Opt(ids[i]));
            CHECK_EQ(replies[i].content, texts[i]);
            CHECK_EQ(replies[i].reply_target_id, Opt("643919"));
            CHECK(replies[i].action.has_value());
            if (replies[i].action) {
                CHECK_EQ(replies[i].action->foreign_id, *replies[i].id);
                CHECK_EQ(replies[i].action->likes_count, int64_t(2));
                CHECK_EQ(replies[i].action->likes_sum, int64_t(1));
            }
        }
    }

    const CommentPosted posted = parse_posted_comment(
        json{{"comment_id", "643919"},
             {"single_video_comment", wrapped_reply("304999", "Dora", "new reply")}}
            .dump(),
        true);
    CHECK_EQ(posted.parent_id, Opt("643919"));
    CHECK(posted.comment.has_value());
    if (posted.comment) {
        CHECK_EQ(posted.comment->id, Opt("304999"));
        CHECK_EQ(posted.comment->reply_target_id, Opt("643919"));
        CHECK_EQ(posted.comment->content, std::string("new reply"));
    }
}

TEST(reply_loading_validates_malformed_payloads_and_unknown_markup) {
    bool ok = true;
    try {
        (void)parse_comment_replies(R"JSON({"replies":[]})JSON");
    } catch (const AppError&) {
        ok = false;
    }
    CHECK(ok);
    CHECK(throws_code([] { (void)parse_comment_replies(R"JSON({"replies":17})JSON"); }, "parse"));
    CHECK(throws_code([] { (void)parse_comment_replies("not-json"); }, "parse"));
    CHECK(throws_code(
        [] { (void)parse_comment_replies(R"JSON({"replies":"<div id='reply-start'>unrecognised markup</div>"})JSON"); },
        "parse"));
    const CommentPosted unidentified =
        parse_posted_comment(R"JSON({"replies":"<div data-reply-id='1'>unrecognised markup</div>"})JSON", true);
    CHECK(!unidentified.comment.has_value());
    const CommentPosted empty = parse_posted_comment("{}", true);
    CHECK(!empty.comment.has_value());
    CHECK(!empty.parent_id.has_value());
}

// ---------------------------------------------------------------------------------------------
// Extra tests (pure comment helpers from comments.rs + coverage of legacy paths)
// ---------------------------------------------------------------------------------------------

TEST(comment_code_accepts_only_trimmed_digits) {
    CHECK_EQ(comment_code(" 701 "), std::string("701"));
    CHECK_EQ(comment_code("0"), std::string("0"));
    CHECK(throws_code([] { (void)comment_code("foo"); }, "invalid"));
    CHECK(throws_code([] { (void)comment_code("../login"); }, "invalid"));
    CHECK(throws_code([] { (void)comment_code(""); }, "invalid"));
    CHECK(throws_code([] { (void)comment_code("12a"); }, "invalid"));
}

TEST(next_reaction_toggles_like_and_dislike_state) {
    const auto seeded = [](bool is_positive) {
        CommentReaction action;
        action.foreign_id = "19";
        action.is_positive = is_positive;
        action.likes_count = 3;
        action.likes_sum = 2;
        action.liked = false;
        action.disliked = false;
        return action;
    };
    const CommentReaction up = next_reaction(seeded(true), true);
    CHECK_EQ(up.likes_count, int64_t(4));
    CHECK_EQ(up.likes_sum, int64_t(3));
    CHECK(up.liked);
    CHECK(!up.disliked);
    const CommentReaction undone = next_reaction(up, true);
    CHECK_EQ(undone.likes_count, int64_t(3));
    CHECK(!undone.liked);

    const CommentReaction down = next_reaction(seeded(false), false);
    CHECK_EQ(down.likes_count, int64_t(2));
    CHECK_EQ(down.likes_sum, int64_t(1));
    CHECK(!down.liked);
    CHECK(down.disliked);
    const CommentReaction undone_down = next_reaction(down, false);
    CHECK_EQ(undone_down.likes_sum, int64_t(2));

    const CommentReaction cross = next_reaction(seeded(true), false);
    CHECK(!cross.disliked);
    CHECK(!cross.liked);
    CHECK_EQ(cross.likes_count, int64_t(3));
    CHECK_EQ(next_reaction(seeded(true), true).foreign_id, std::string("19"));
    CHECK_EQ(next_reaction(seeded(true), true).is_positive, true);
}

TEST(extract_api_error_reads_json_and_html_errors) {
    CHECK_EQ(extract_api_error(R"JSON({"message":"  Server said no  "})JSON"), Opt("Server said no"));
    CHECK_EQ(extract_api_error(R"JSON({"error":"boom"})JSON"), Opt("boom"));
    CHECK_EQ(extract_api_error(R"JSON({"errors":{"email":["  bad email  ","second"]}})JSON"), Opt("bad email"));
    CHECK_EQ(extract_api_error(R"JSON({"message":"   ","error":"fallback"})JSON"), Opt("fallback"));
    CHECK_EQ(extract_api_error("<div class=\"alert-danger\">  HTML   err </div>"), Opt("HTML err"));
    CHECK_EQ(extract_api_error(""), std::nullopt);
    CHECK_EQ(extract_api_error("plain text"), std::nullopt);
    CHECK_EQ(extract_api_error("{bad json"), std::nullopt);
    CHECK_EQ(extract_api_error(R"JSON({"errors":{"email":[]}})JSON"), std::nullopt);
    CHECK_EQ(extract_api_error(R"JSON({"message":"ok","errors":{"x":["no"]}})JSON"), Opt("ok"));
}

TEST(empty_inputs_are_safe_for_every_parser) {
    // Smoke test: every exported parse function accepts (and rejects, where the reference does)
    // empty or minimal input without crashing.
    CHECK_EQ(extract_token_from_login_page(""), std::nullopt);
    CHECK_EQ(extract_error_message(""), std::nullopt);
    CHECK_EQ(absolute_url("", ""), std::string(""));
    CHECK_EQ(video_code_from(" "), std::nullopt);

    const HomePage home = parse_home("", BASE);
    CHECK(!home.banner.has_value());
    CHECK(home.latest_release.empty());
    const SearchResult search = parse_search("", BASE, 1);
    CHECK(search.items.empty());
    CHECK_EQ(search.total_pages, 1u);
    CHECK_EQ(search.page, 1u);
    const MyListResult my_list = parse_my_list("", BASE);
    CHECK(my_list.items.empty());
    CHECK_EQ(my_list.max_page, 1u);
    const MyListResult playlist_page = parse_playlist_page("", BASE);
    CHECK(playlist_page.items.empty());
    const PlaylistsResult playlists = parse_playlist_summaries("", BASE);
    CHECK(playlists.playlists.empty());
    CHECK_EQ(playlists.max_page, 1u);
    CHECK(throws_code([] { (void)parse_user_account("", BASE); }, "parse"));
    CHECK(throws_code([] { (void)parse_video("", BASE); }, "parse"));
    CHECK(throws_code([] { (void)parse_comment_page(""); }, "parse"));
    CHECK(throws_code([] { (void)parse_comment_replies(""); }, "parse"));
    const CommentPosted posted = parse_posted_comment("", false);
    CHECK(!posted.comment.has_value());
    CHECK(!posted.parent_id.has_value());
    CHECK_EQ(extract_api_error(""), std::nullopt);
}

TEST(legacy_comment_fragment_groups_four_children_and_reads_legacy_ids) {
    // #comment-start layout: 4 sibling elements per comment ("comment-<id>", header, content, form).
    const std::string html = R"HTML(<div id="comment-start">
<div id="comment-880"><div class="comment-index-text"><a>Legacy</a><span>1天前</span></div></div>
<div class="comment-index-text">legacy content</div>
<div id="comment-like-form-wrapper"><input type="hidden" name="foreign_id" value="881"><input type="hidden" name="is_positive" value="1"></div>
<div class="spacer"></div>
</div>)HTML";
    const CommentPage page = parse_comment_page(json{{"items_html", html}, {"has_more", false}}.dump());
    CHECK_EQ(page.items.size(), size_t(1));
    if (!page.items.empty()) {
        CHECK_EQ(page.items[0].id, Opt("880"));
        CHECK_EQ(page.items[0].key, std::string("880"));
        CHECK_EQ(page.items[0].username, std::string("Legacy"));
        CHECK_EQ(page.items[0].date, std::string("1天前"));
        CHECK_EQ(page.items[0].content, std::string("legacy content"));
        CHECK_EQ(page.items[0].reply_target_id, Opt("881"));
        CHECK(page.items[0].action.has_value());
    }
}

TEST(legacy_playlist_layout_and_embed_source_are_supported) {
    const std::string html = R"HTML(<html><body>
<h4 id="shareBtn-title">Legacy Video</h4>
<video id="player"></video>
<div id="player-div-wrapper"><script>const source = 'https://cdn.example/embed.mp4';</script></div>
<div class="video-details-wrapper">
  <div class="top"><div class="inner"><div class="views-line">观看次数：20次 2024-05-06</div></div></div>
  <div class="detail-line"><p class="caption-title">Legacy CN</p><div class="video-caption-text">Legacy intro</div></div>
</div>
<div id="video-playlist-wrapper">
  <div><div><div><h4>Legacy List</h4></div></div></div>
  <div id="playlist-scroll">
    <div class="playlist-item">
      <div><a href="/watch?v=7001">open</a></div>
      <div class="card-mobile-panel">
        <div><div><div><img src="/img/a.jpg" alt="Ignored"></div><div><img src="/img/7001.jpg" alt="Legacy Item"></div></div></div>
        <div><div><div><div>播放中</div></div></div></div>
        <div class="card-mobile-duration">08:00</div>
        <div class="card-mobile-duration">x</div>
        <div class="card-mobile-duration">3K views</div>
        <div class="card-mobile-duration card-playlist-large">9</div>
        <a class="card-mobile-user" href="/artist/5">Legacy Artist</a>
      </div>
    </div>
  </div>
</div>
</body></html>)HTML";
    const HanimeVideo video = parse_video(html, BASE);
    CHECK_EQ(video.title, std::string("Legacy Video"));
    CHECK_EQ(video.upload_time, Opt("2024-05-06"));
    CHECK_EQ(video.views, Opt("20次"));
    CHECK_EQ(video.video_urls.size(), size_t(1));
    if (!video.video_urls.empty()) {
        CHECK_EQ(video.video_urls[0].link, std::string("https://cdn.example/embed.mp4"));
        CHECK_EQ(video.video_urls[0].quality, std::string("Unknown"));
    }
    CHECK(video.playlist.has_value());
    if (video.playlist) {
        CHECK_EQ(video.playlist->playlist_name, Opt("Legacy List"));
        CHECK_EQ(video.playlist->video.size(), size_t(1));
        if (!video.playlist->video.empty()) {
            const HanimeInfo& info = video.playlist->video[0];
            CHECK_EQ(info.video_code, std::string("7001"));
            CHECK_EQ(info.title, std::string("Legacy Item"));
            CHECK_EQ(info.cover_url, std::string("https://hanime1.me/img/7001.jpg"));
            CHECK(info.is_playing);
            CHECK_EQ(info.duration, Opt("08:00"));
            CHECK_EQ(info.views, Opt("3K views"));
            CHECK_EQ(info.reviews, Opt("9"));
            CHECK_EQ(info.current_artist, Opt("Legacy Artist"));
        }
    }
}

TEST(cookie_import_raw_header) {
    // Raw Cookie request-header value: ';' and pasted line breaks both separate entries.
    const auto cookies = parse_cookie_import(
        "  hanime1_session=abc%3D123; cf_clearance=xyz; _ga=GA1.1.2; bad name=nope; =empty; flag ;"
        "\r\nremember_web_59=long-token\r\n");
    CHECK_EQ(cookies.size(), size_t(4));
    CHECK_EQ(cookies[0].name, std::string("hanime1_session"));
    CHECK_EQ(cookies[0].value, std::string("abc%3D123"));
    CHECK_EQ(cookies[1].name, std::string("cf_clearance"));
    CHECK_EQ(cookies[1].value, std::string("xyz"));
    CHECK_EQ(cookies[2].name, std::string("_ga"));
    CHECK_EQ(cookies[2].value, std::string("GA1.1.2"));
    CHECK_EQ(cookies[3].name, std::string("remember_web_59"));
    CHECK_EQ(cookies[3].value, std::string("long-token"));
    CHECK(cookies[3].domain.empty());
    CHECK_EQ(cookies[3].path, std::string("/"));
    CHECK(cookies[3].secure);
    CHECK_EQ(cookies[3].expires, std::int64_t(0));
}

TEST(cookie_import_raw_prefix_bom_and_cleaning) {
    const auto cookies = parse_cookie_import(
        std::string("\xEF\xBB\xBF") + "cookie:  session = a b ; ; token=value\x01" "with" "\x7f" "control ; empty=; ");
    CHECK_EQ(cookies.size(), size_t(3));
    CHECK_EQ(cookies[0].name, std::string("session"));
    CHECK_EQ(cookies[0].value, std::string("a b"));  // inner spaces are value data, edges are trimmed
    CHECK_EQ(cookies[1].name, std::string("token"));
    CHECK_EQ(cookies[1].value, std::string("valuewithcontrol"));
    CHECK_EQ(cookies[2].name, std::string("empty"));
    CHECK(cookies[2].value.empty());
}

TEST(cookie_import_extension_json_array) {
    // Shape of a Cookie-Editor / EditThisCookie export (the session cookie first).
    const auto cookies = parse_cookie_import(R"json([
        {"domain": ".hanime1.me", "expirationDate": 1893456000.5, "hostOnly": false, "httpOnly": true,
         "name": "hanime1_session", "path": "/", "sameSite": "lax", "secure": true, "session": false,
         "value": "abc=def"},
        {"domain": "hanime1.me", "expirationDate": null, "name": "cf_clearance", "path": "member",
         "secure": false, "value": "token"},
        {"domain": ".other.example", "expirationDate": 1893456000, "name": "_ga", "value": "GA1.2.3"},
        {"domain": "hanime1.me", "name": "bad name", "value": "x"},
        {"domain": "hanime1.me", "name": "emptyvalue", "value": ""}
    ])json");
    CHECK_EQ(cookies.size(), size_t(4));
    CHECK_EQ(cookies[0].name, std::string("hanime1_session"));
    CHECK_EQ(cookies[0].value, std::string("abc=def"));
    CHECK_EQ(cookies[0].domain, std::string("hanime1.me"));  // leading dot normalised away
    CHECK_EQ(cookies[0].path, std::string("/"));
    CHECK(cookies[0].secure);
    CHECK(cookies[0].http_only);
    CHECK_EQ(cookies[0].expires, std::int64_t(1893456000));
    CHECK_EQ(cookies[1].name, std::string("cf_clearance"));
    CHECK_EQ(cookies[1].path, std::string("/member"));
    CHECK(!cookies[1].secure);
    CHECK(!cookies[1].http_only);
    CHECK_EQ(cookies[1].expires, std::int64_t(0));  // null expiration -> session
    CHECK_EQ(cookies[2].domain, std::string("other.example"));  // kept; CookieJar filters by site host
    CHECK_EQ(cookies[2].path, std::string("/"));
    CHECK(cookies[2].secure);
    CHECK_EQ(cookies[2].expires, std::int64_t(1893456000));
    CHECK_EQ(cookies[3].name, std::string("emptyvalue"));
    CHECK(cookies[3].value.empty());
}

TEST(cookie_import_json_wrappers_and_flat_map) {
    const auto wrapped = parse_cookie_import(R"json({"cookies": [
        {"name": "a", "value": "1", "domain": ".HaniMe1.Me.", "expirationDate": "1700000000"}
    ]})json");
    CHECK_EQ(wrapped.size(), size_t(1));
    CHECK_EQ(wrapped[0].name, std::string("a"));
    CHECK_EQ(wrapped[0].domain, std::string("hanime1.me"));
    CHECK_EQ(wrapped[0].expires, std::int64_t(1700000000));
    CHECK_EQ(wrapped[0].path, std::string("/"));
    CHECK(wrapped[0].secure);

    const auto single = parse_cookie_import(
        R"json({"name": "s", "value": "v", "httpOnly": true, "session": true, "expirationDate": 1893456000})json");
    CHECK_EQ(single.size(), size_t(1));
    CHECK_EQ(single[0].name, std::string("s"));
    CHECK_EQ(single[0].value, std::string("v"));
    CHECK(single[0].http_only);
    CHECK_EQ(single[0].expires, std::int64_t(0));  // session flag wins

    const auto flat = parse_cookie_import(R"json({"hanime1_session": "abc", "cf_clearance": "xyz"})json");
    CHECK_EQ(flat.size(), size_t(2));
    CHECK_EQ(flat[0].name, std::string("cf_clearance"));
    CHECK_EQ(flat[0].value, std::string("xyz"));
    CHECK_EQ(flat[1].name, std::string("hanime1_session"));
    CHECK_EQ(flat[1].value, std::string("abc"));
}

TEST(cookie_import_rejects_garbage) {
    CHECK(parse_cookie_import("").empty());
    CHECK(parse_cookie_import("  \r\n\t ").empty());
    CHECK(parse_cookie_import("no equals here; ; = ; only; bad name=x").empty());
    CHECK(parse_cookie_import("[not json").empty());
    CHECK(parse_cookie_import("{\"cookies\": [").empty());
    CHECK(parse_cookie_import("[]").empty());
    CHECK(parse_cookie_import("[1, \"two\", null]").empty());
}

// The author block on a video page links to the uploader homepage (/user/<id>/) in the live
// markup; only old fixtures use /artist/<id>, which must simply leave user_id empty.
TEST(video_artist_user_link_is_parsed) {
    const std::string html = R"HTML(<html><body>
<h4 id="shareBtn-title">Title</h4>
<div class="video-details-wrapper">
  <div><a href="/user/367299/"><div><img src="/avatars/artist.jpg" style="position: absolute; border-radius: 50%;"></div></a></div>
  <div class="artist-block"><a id="video-artist-name" href="/user/367299/">Uploader Name</a><p>裏番</p></div>
</div>
</body></html>)HTML";
    const HanimeVideo video = parse_video(html, BASE);
    CHECK(video.artist.has_value());
    if (video.artist) {
        CHECK_EQ(video.artist->name, std::string("Uploader Name"));
        CHECK_EQ(video.artist->genre, Opt("裏番"));
        CHECK_EQ(video.artist->user_id, Opt("367299"));
    }
}

TEST(user_page_profile_and_uploaded_videos) {
    const std::string html = R"HTML(<html><body>
<div class="profile-header">
  <div class="profile-avatar-wrapper"><img src="/avatars/user.jpg"></div>
  <h1 class="profile-display-name">Uploader Name</h1>
  <div class="profile-sub-stats-id">@ 367299</div>
  <div class="profile-sub-stats-new-line">165,724 位訂閱者 • 481 部影片</div>
</div>
<div class="horizontal-card">
  <a href="/watch?v=1781"><div class="thumb-container"><img src="/img/1781.jpg"><div class="duration">26:04</div><div class="stat-item">98%</div><div class="stat-item">158萬次</div></div></a>
  <div class="title">User Video One</div>
  <div class="subtitle"><a href="/artist/367299">Uploader</a><span class="subtitle-time">• 1週前</span></div>
</div>
<ul class="pagination"><li><a class="page-link" href="/user/367299/uploaded?page=2">2</a></li></ul>
</body></html>)HTML";
    const UserPage page =
        parse_user_page(html, "https://hanime1.me/user/367299/uploaded?page=1", 1);
    CHECK_EQ(page.name, std::string("Uploader Name"));
    CHECK_EQ(page.user_id, std::string("367299"));
    CHECK_EQ(page.avatar_url, std::string("https://hanime1.me/avatars/user.jpg"));
    CHECK_EQ(page.subscriber_count, int64_t(165724));
    CHECK_EQ(page.video_count, int64_t(481));
    CHECK_EQ(page.total_pages, uint32_t(2));
    CHECK_EQ(page.videos.size(), size_t(1));
    if (!page.videos.empty()) {
        CHECK_EQ(page.videos[0].video_code, std::string("1781"));
        CHECK_EQ(page.videos[0].title, std::string("User Video One"));
        CHECK_EQ(page.videos[0].duration, Opt("26:04"));
        CHECK_EQ(page.videos[0].views, Opt("158萬次"));
        CHECK_EQ(page.videos[0].upload_time, Opt("1週前"));
    }
    CHECK(throws_code([] { (void)parse_user_page("<html><body></body></html>", BASE, 1); }, "parse"));
}

TEST(artist_search_parses_cards_and_page_count) {
    const std::string html = R"HTML(<html><body>
<form><input id="skip-page-input" name="page" value="1" oninput="validateNumberInput(this, 1, 7)"></form>
<div class="content-padding-new">
  <div class="row no-gutter">
    <div class="col-xs-6 col-sm-4 col-md-1 search-artist-card hover-lighter multiple-link-wrapper home-artist-card">
      <a class="overlay" href="https://hanime1.me/search?query=HSCK&amp;genre="></a>
      <div class="card-mobile-panel inner">
        <div style="position: relative;">
          <img style="width: 100%;" src="/image/icon/card_artist_background.jpg">
          <img style="position: absolute;" src="https://i.imgur.com/mS6Fdr2b.png" loading="lazy">
        </div>
        <div class="card-mobile-details-wrapper">
          <div class="card-mobile-title search-artist-title">HSCK</div>
          <div class="card-mobile-genre-wrapper"><span class="card-mobile-user search-artist-count">47890 部影片</span></div>
        </div>
      </div>
    </div>
    <div class="col-xs-6 col-sm-4 col-md-1 search-artist-card hover-lighter multiple-link-wrapper home-artist-card">
      <a class="overlay" href="https://hanime1.me/search?query=Miku%20Artist&amp;genre="></a>
      <div class="card-mobile-panel inner">
        <div style="position: relative;">
          <img style="width: 100%;" src="/image/icon/card_artist_background.jpg">
        </div>
        <div class="card-mobile-details-wrapper">
          <div class="card-mobile-title search-artist-title">Miku Artist</div>
        </div>
      </div>
    </div>
  </div>
</div>
<ul class="pagination"><li><a class="page-link" href="?type=artist&amp;page=7">7</a></li></ul>
</body></html>)HTML";
    const ArtistSearchResult result =
        parse_artist_search(html, "https://hanime1.me/search?type=artist", 1);
    CHECK_EQ(result.page, uint32_t(1));
    CHECK_EQ(result.total_pages, uint32_t(7));
    CHECK_EQ(result.items.size(), size_t(2));
    if (result.items.size() == 2) {
        CHECK_EQ(result.items[0].name, std::string("HSCK"));
        CHECK_EQ(result.items[0].query, std::string("HSCK"));
        CHECK_EQ(result.items[0].avatar_url, Opt("https://i.imgur.com/mS6Fdr2b.png"));
        CHECK_EQ(result.items[0].video_count, Opt("47890 部影片"));
        CHECK_EQ(result.items[1].name, std::string("Miku Artist"));
        CHECK_EQ(result.items[1].query, std::string("Miku Artist"));
        CHECK(!result.items[1].avatar_url.has_value());
        CHECK(!result.items[1].video_count.has_value());
    }

    const ArtistSearchResult empty = parse_artist_search(
        "<html><body><div class=\"content-padding-new\"><div class=\"row\"></div></div></body></html>",
        BASE, 3);
    CHECK(empty.items.empty());
    CHECK_EQ(empty.page, uint32_t(3));
    CHECK_EQ(empty.total_pages, uint32_t(1));
}

}  // namespace

int main() {
    for (const TestEntry& entry : registry()) {
        const int before = g_failures;
        try {
            entry.fn();
        } catch (const AppError& e) {
            ++g_failures;
            std::cerr << "    UNEXPECTED AppError [" << e.code() << "]: " << e.message() << "\n";
        } catch (const std::exception& e) {
            ++g_failures;
            std::cerr << "    UNEXPECTED exception: " << e.what() << "\n";
        } catch (...) {
            ++g_failures;
            std::cerr << "    UNEXPECTED unknown exception\n";
        }
        std::cout << (g_failures == before ? "[PASS] " : "[FAIL] ") << entry.name << "\n";
    }
    std::cout << "\n" << registry().size() << " tests, " << g_checks << " checks, " << g_failures
              << " failures\n";
    return g_failures == 0 ? 0 : 1;
}
