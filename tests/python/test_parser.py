"""Python port of tests/test_parser.cpp.

Every test calls the real C++ parser through the native bridge (tests/native/
parser_bridge.cpp). Fixtures, assertions and error-code checks avoid weakening the
original C++ suite.
"""
import json
import re

from hanime_harness import call, check, eq, ne, contains, not_contains, raises_error, test

BASE = "https://hanime1.me"


# ---------------------------------------------------------------------------------------------
# Fixtures (copied from parser_tests.rs)
# ---------------------------------------------------------------------------------------------

def replace_all(s, old, new):
    return s.replace(old, new)


def replace_first(s, old, new):
    return s.replace(old, new, 1)


def card(code, title):
    return (
        '<div class="horizontal-card"><a href="/watch?v=' + code +
        '"><div class="thumb-container"><img src="/img/' + code +
        '.jpg" alt=""><div class="duration">12:34</div><div class="stat-item">4.5</div>'
        '<div class="stat-item">1.2K views</div></div></a><div class="title">' + title +
        '</div><div class="subtitle">Artist ' + code +
        ' • 2025-01-02</div><div class="stats-container"><div class="stat-item">7</div></div></div>'
    )


def home_fixture():
    rows = ""
    for i in range(14):
        inner = ""
        if i in (0, 1, 2, 3, 5, 6, 7, 8, 10, 11, 13):
            inner = card(str(1000 + i), "Card " + str(i))
        elif i == 12:
            inner = (
                '<a class="home-rows-videos-div" href="/watch?v=9001"><img src="/img/9001.jpg" alt="">'
                '<div class="home-rows-videos-title">Trailer One</div><div class="video-card-inner">'
                '<div class="hidden-xs">2025-02-01</div></div></a>'
            )
        rows += '<div class="home-row">' + inner + '</div>'
    return (
        "<!doctype html><html><body>\n"
        '<form><input type="hidden" name="_token" value="tok123"></form>\n'
        '<div id="user-modal-dp-wrapper"><img src="/images/avatar.png">'
        '<span id="user-modal-name">Tester</span></div>\n'
        '<a id="user-modal-trigger" href="/user/4242">profile</a>\n'
        '<div class="banner-prev"><img src="/images/banner.jpg" alt="Banner Title"></div>\n'
        '<div id="home-banner-wrapper"><h4>Banner desc</h4>'
        "<script>var banner = '/watch?v=555';</script></div>\n"
        '<div id="home-rows-wrapper">' + rows + "</div>\n"
        "</body></html>"
    )


def video_fixture():
    return """<!doctype html><html><body>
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
</body></html>"""


# comments_tests.rs fixtures
FUNCTION = (
    '<div id="comment-like-form-wrapper"><input type="hidden" name="_token" value="csrf">'
    '<input type="hidden" name="foreign_type" value="comment">'
    '<input type="hidden" name="foreign_id" value="901">'
    '<input type="hidden" name="is_positive" value="1">'
    '<input type="hidden" name="comment-likes-count" value="3">'
    '<input type="hidden" name="comment-likes-sum" value="2">'
    '<input type="hidden" name="like-comment-status" value="0">'
    '<input type="hidden" name="unlike-comment-status" value="0"></div>'
)


def comment_card(comment_id, body):
    return (
        '<div class="comment-item-block" data-comment-id="' + comment_id +
        '"><div class="comment-index-text"><a>Alice</a><span>2小時前</span></div><div>'
        '<span class="comment-index-text">' + body + '</span>'
        '<span class="comment-index-text">Alias</span></div>' + FUNCTION +
        '<div class="load-replies-btn"><div class="load-replies-btn-text">查看 2 則回覆</div></div></div>'
    )


# Website structure: Each reply is a data-reply-id node that comes with its own author,
# content, and like form.
def wrapped_reply(reply_id, name, text, parent_id="643919"):
    return (
        '<div data-reply-id="' + reply_id +
        '"><div class="report-btn-wrapper"><a href="/user/1"><img src="https://img/' + reply_id +
        '.jpg"></a><div class="comment-index-text"><a href="/user/1">' + name +
        '</a>&nbsp;<span>5分鐘前</span></div><div class="comment-index-text">'
        '<span class="notif-highlight-text">' + text +
        '</span></div></div><div><form class="comment-like-form">'
        '<input type="hidden" name="foreign_type" value="reply">'
        '<input type="hidden" id="foreign_id" name="foreign_id" value="' + reply_id +
        '"><input type="hidden" name="comment-likes-count" value="2">'
        '<input type="hidden" name="comment-likes-sum" value="1">'
        '<input type="hidden" name="like-comment-status" value="0">'
        '<input type="hidden" name="unlike-comment-status" value="0">'
        '<span style="color:white">thumb_up</span><span style="color:gray">2</span></form>'
        '<span class="comment-reply-btn" data-comment-id="' + parent_id +
        '">回覆</span></div></div>'
    )


# ---------------------------------------------------------------------------------------------
# URL helpers
# ---------------------------------------------------------------------------------------------

@test
def absolute_url_resolves_site_relative_paths():
    eq(call("parser.absolute_url", base=BASE, raw="/watch?v=1"), "https://hanime1.me/watch?v=1")
    eq(call("parser.absolute_url", base=BASE, raw="images/a.jpg"),
       "https://hanime1.me/images/a.jpg")
    eq(call("parser.absolute_url", base="https://hanime1.me/",
            raw="https://cdn.example/x.jpg"), "https://cdn.example/x.jpg")
    eq(call("parser.absolute_url", base=BASE, raw="data:image/png;base64,AAA"),
       "data:image/png;base64,AAA")
    eq(call("parser.absolute_url", base=BASE, raw="   "), "")
    eq(call("parser.absolute_url", base="not a url", raw="/x"), "/x")


@test
def absolute_url_handles_base_paths_queries_and_dot_segments():
    eq(call("parser.absolute_url", base="https://hanime1.me", raw="?page=2"),
       "https://hanime1.me/?page=2")
    eq(call("parser.absolute_url", base="https://hanime1.me", raw="//cdn.example/a.jpg"),
       "https://cdn.example/a.jpg")
    # The base is treated as a directory (reference appends '/'), so this mirrors
    # Url::parse(base + "/").join(rel).
    eq(call("parser.absolute_url", base="https://hanime1.me/a/b/page", raw="c.jpg"),
       "https://hanime1.me/a/b/page/c.jpg")
    eq(call("parser.absolute_url", base="https://hanime1.me/a/b/page", raw="../c.jpg"),
       "https://hanime1.me/a/b/c.jpg")
    eq(call("parser.absolute_url", base="https://hanime1.me/watch?v=1#frag", raw="#top"),
       "https://hanime1.me/watch?v=1#top")
    # base with query/fragment is still treated as a directory prefix, like the reference.
    eq(call("parser.absolute_url", base="https://hanime1.me/?x=1#frag", raw="/x"),
       "https://hanime1.me/x")


@test
def video_code_is_extracted_from_watch_urls():
    eq(call("parser.video_code_from", raw="https://hanime1.me/watch?v=12345"), "12345")
    eq(call("parser.video_code_from", raw="/watch?v=777"), "777")
    eq(call("parser.video_code_from", raw="https://hanime1.me/watch?t=1&v=99"), "99")
    eq(call("parser.video_code_from", raw="https://hanime1.me/search?query=x"), None)
    eq(call("parser.video_code_from", raw=""), None)


@test
def login_token_and_form_errors_are_extracted():
    login = ('<html><body><form><input type="hidden" name="_token" value="abc123">'
             '</form></body></html>')
    eq(call("parser.extract_token_from_login_page", html=login), "abc123")
    eq(call("parser.extract_token_from_login_page",
            html='<html><body><input name="_token" value=""></body></html>'), None)
    eq(call("parser.extract_token_from_login_page",
            html="<html><body>nothing</body></html>"), None)

    eq(call("parser.extract_error_message",
            html='<div class="alert-danger">  Bad   credentials </div>'), "Bad credentials")
    eq(call("parser.extract_error_message", html=""), None)
    eq(call("parser.extract_error_message", html="<div>ok</div>"), None)


# ---------------------------------------------------------------------------------------------
# Home
# ---------------------------------------------------------------------------------------------

@test
def parse_home_extracts_account_banner_and_all_rows():
    home = call("parser.parse_home", html=home_fixture(), base=BASE)

    eq(home["csrf_token"], "tok123")
    eq(home["username"], "Tester")
    eq(home["user_id"], "4242")
    eq(home["avatar_url"], "https://hanime1.me/images/avatar.png")

    check(home["banner"] is not None)
    banner = home["banner"]
    eq(banner["title"], "Banner Title")
    eq(banner["description"], "Banner desc")
    eq(banner["pic_url"], "https://hanime1.me/images/banner.jpg")
    eq(banner["video_code"], "555")

    check(len(home["latest_release"]) > 0)
    check(len(home["latest_hanime"]) > 0)
    check(len(home["ecchi_anime"]) > 0)
    check(len(home["short_episode_anime"]) > 0)
    check(len(home["motion_anime"]) > 0)
    check(len(home["three_dcg"]) > 0)
    check(len(home["two_point_five_d_anime"]) > 0)
    check(len(home["two_d_anime"]) > 0)
    check(len(home["ai_generated"]) > 0)
    check(len(home["mmd"]) > 0)
    check(len(home["watching_now"]) > 0)
    if home["latest_release"]:
        eq(home["latest_release"][0]["video_code"], "1000")
    if home["latest_hanime"]:
        eq(home["latest_hanime"][0]["video_code"], "1001")
    if home["ecchi_anime"]:
        eq(home["ecchi_anime"][0]["video_code"], "1002")
    if home["short_episode_anime"]:
        eq(home["short_episode_anime"][0]["video_code"], "1003")
    if home["motion_anime"]:
        eq(home["motion_anime"][0]["video_code"], "1005")
    if home["three_dcg"]:
        eq(home["three_dcg"][0]["video_code"], "1006")
    if home["two_point_five_d_anime"]:
        eq(home["two_point_five_d_anime"][0]["video_code"], "1007")
    if home["two_d_anime"]:
        eq(home["two_d_anime"][0]["video_code"], "1008")
    if home["ai_generated"]:
        eq(home["ai_generated"][0]["video_code"], "1010")
    if home["mmd"]:
        eq(home["mmd"][0]["video_code"], "1011")
    if home["watching_now"]:
        eq(home["watching_now"][0]["video_code"], "1013")
    eq(home["cosplay"], [])

    if home["latest_release"]:
        first = home["latest_release"][0]
        eq(first["title"], "Card 0")
        eq(first["cover_url"], "https://hanime1.me/img/1000.jpg")
        eq(first["item_type"], 0)
        eq(first["duration"], "12:34")
        eq(first["views"], "1.2K views")
        eq(first["current_artist"], "Artist 1000")
        eq(first["upload_time"], "2025-01-02")
        eq(first["reviews"], "7")

    eq(len(home["new_anime_trailer"]), 1)
    if home["new_anime_trailer"]:
        trailer = home["new_anime_trailer"][0]
        eq(trailer["video_code"], "9001")
        eq(trailer["title"], "Trailer One")
        eq(trailer["item_type"], 1)
        eq(trailer["cover_url"], "https://hanime1.me/img/9001.jpg")
        eq(trailer["upload_time"], "2025-02-01")


@test
def parse_home_without_content_is_empty_and_does_not_panic():
    home = call("parser.parse_home",
                html='<html><body><div id="home-rows-wrapper"></div></body></html>', base=BASE)
    check(home["username"] is None)
    check(home["banner"] is None)
    eq(home["latest_release"], [])
    eq(home["new_anime_trailer"], [])


@test
def parse_home_ignores_mirror_site_id_and_class_prefixes():
    # hanime1.asia serves the same markup with every id/class token prefixed by
    # "hanime1_asia-" (e.g. id="hanime1_asia-user-modal-trigger"). The parser must
    # still see the same account and cards as on hanime1.me.
    def prefix_tokens(match):
        name, value = match.group(1), match.group(2)
        tokens = " ".join("hanime1_asia-" + t for t in value.split())
        return name + '="' + tokens + '"'

    html = re.sub(r'(id|class)="([^"]*)"', prefix_tokens, home_fixture())
    asia = "https://hanime1.asia"
    home = call("parser.parse_home", html=html, base=asia)
    eq(home["csrf_token"], "tok123")
    eq(home["username"], "Tester")
    eq(home["user_id"], "4242")
    eq(home["avatar_url"], asia + "/images/avatar.png")
    check(home["banner"] is not None)
    eq(home["banner"]["title"], "Banner Title")
    eq(home["banner"]["description"], "Banner desc")
    eq(len(home["latest_release"]), 1)
    eq(home["latest_release"][0]["video_code"], "1000")
    eq(home["latest_release"][0]["title"], "Card 0")
    eq(len(home["new_anime_trailer"]), 1)
    eq(home["new_anime_trailer"][0]["video_code"], "9001")


# ---------------------------------------------------------------------------------------------
# Search
# ---------------------------------------------------------------------------------------------

@test
def parse_search_reads_normal_cards_and_max_page():
    html = (
        '<html><body><input id="skip-page-input" oninput="validateNumberInput(this, 1, 7)">'
        '<div class="content-padding-new">' + card("2001", "One") + card("2002", "Two") +
        "</div></body></html>"
    )
    result = call("parser.parse_search", html=html, base=BASE, page=3)
    eq(len(result["items"]), 2)
    eq(result["total_pages"], 7)
    eq(result["page"], 3)
    if len(result["items"]) == 2:
        eq(result["items"][0]["video_code"], "2001")
        eq(result["items"][1]["title"], "Two")


@test
def parse_search_reads_simplified_cards():
    html = """<html><body><div class="home-rows-videos-wrapper">
<a class="home-rows-videos-div" href="/watch?v=2101"><img src="/i/1.jpg"><div class="home-rows-videos-title">S1</div></a>
<a class="home-rows-videos-div" href="/watch?v=2102"><img src="/i/2.jpg"><div class="home-rows-videos-title">S2</div></a>
</div></body></html>"""
    result = call("parser.parse_search", html=html, base=BASE, page=1)
    eq(len(result["items"]), 2)
    eq(result["total_pages"], 1)
    if len(result["items"]) == 2:
        eq(result["items"][0]["item_type"], 1)
        eq(result["items"][0]["video_code"], "2101")
        eq(result["items"][1]["video_code"], "2102")
        eq(result["items"][1]["title"], "S2")


# ---------------------------------------------------------------------------------------------
# Lists / playlists
# ---------------------------------------------------------------------------------------------

@test
def parse_my_list_keeps_playlist_item_ids():
    item = replace_all(card("3001", "Liked One"), 'class="horizontal-card"',
                       'class="user-tab-item-wrapper" id="playlist-item-501"')
    html = (
        '<html><body><input type="hidden" name="_token" value="tok-my">'
        '<div id="playlist-show-description">My liked list</div><div class="horizontal-row">' +
        item + '</div><input id="skip-page-input" oninput="validateNumberInput(this, 1, 4)">'
        "</body></html>"
    )
    result = call("parser.parse_my_list", html=html, base=BASE)
    eq(len(result["items"]), 1)
    if result["items"]:
        eq(result["items"][0]["video_code"], "3001")
        eq(result["items"][0]["playlist_item_id"], "501")
    eq(result["description"], "My liked list")
    eq(result["csrf_token"], "tok-my")
    eq(result["max_page"], 4)


@test
def parse_playlist_page_uses_playlist_description_and_pagination():
    item = replace_all(card("3101", "Custom One"), 'class="horizontal-card"',
                       'class="user-tab-item-wrapper" id="playlist-item-88"')
    html = (
        '<html><body><input type="hidden" name="_token" value="tok-pl">'
        '<p class="playlist-description">Custom list</p><div class="playlist-video-list">' +
        item + '</div><ul class="pagination"><li><a class="page-link" '
        'href="/playlist?list=abc&amp;page=3">3</a></li></ul></body></html>'
    )
    result = call("parser.parse_playlist_page", html=html, base=BASE)
    eq(len(result["items"]), 1)
    if result["items"]:
        eq(result["items"][0]["playlist_item_id"], "88")
    eq(result["description"], "Custom list")
    eq(result["max_page"], 3)


@test
def parse_playlist_summaries_reads_codes_titles_and_totals():
    html = ('<html><body><input type="hidden" name="_token" value="tok-lists">'
            '<div class="user-tab-item-wrapper"><a class="video-link" '
            'href="/playlist?list=abc123&amp;page=1"><img class="main-thumb" src="/img/pl.jpg">'
            '</a><div class="title">My Playlist</div><div class="stat-item">12 videos</div></div>'
            '</body></html>')
    result = call("parser.parse_playlist_summaries", html=html, base=BASE)
    eq(len(result["playlists"]), 1)
    if result["playlists"]:
        p = result["playlists"][0]
        eq(p["list_code"], "abc123")
        eq(p["title"], "My Playlist")
        eq(p["total"], 12)
        eq(p["cover_url"], "https://hanime1.me/img/pl.jpg")
    eq(result["csrf_token"], "tok-lists")
    eq(result["max_page"], 1)


# ---------------------------------------------------------------------------------------------
# User account
# ---------------------------------------------------------------------------------------------

@test
def parse_user_account_extracts_profile_fields():
    html = """<html><head><meta name="csrf-token" content="meta-token"></head><body>
<img id="playlist-avatar" src="/avatars/me.png">
<input name="name" value="  Tester  ">
<input id="email" name="email" value=" tester@example.com ">
<div class="profile-sub-stats-id">ID: 4242</div>
<span id="user-modal-created">2024-01-01</span>
<div class="profile-sub-stats-new-line">10 subscribers 20 videos</div>
</body></html>"""
    account = call("parser.parse_user_account", html=html, base=BASE)
    eq(account["csrf_token"], "meta-token")
    eq(account["avatar_url"], "https://hanime1.me/avatars/me.png")
    eq(account["username"], "Tester")
    eq(account["email"], "tester@example.com")
    eq(account["user_id"], "4242")
    eq(account["joined_label"], "2024-01-01")
    eq(account["subscriber_count"], 10)
    eq(account["video_count"], 20)
    check(account["email_editable"])

    disabled = replace_all(
        html,
        '<input id="email" name="email" value=" tester@example.com ">',
        '<input id="email" name="email" value=" tester@example.com " disabled>',
    )
    account2 = call("parser.parse_user_account", html=disabled, base=BASE)
    check(not account2["email_editable"])


@test
def parse_user_account_surfaces_form_errors():
    err = raises_error("invalid", lambda: call(
        "parser.parse_user_account",
        html='<html><body><div class="alert-danger"> Invalid credentials </div></body></html>',
        base=BASE,
    ))
    eq(err.code, "invalid")
    eq(err.message, "Invalid credentials")
    raises_error("parse", lambda: call(
        "parser.parse_user_account", html="<html><body>empty</body></html>", base=BASE))


# ---------------------------------------------------------------------------------------------
# Video
# ---------------------------------------------------------------------------------------------

@test
def parse_video_extracts_full_detail():
    video = call("parser.parse_video", html=video_fixture(), base=BASE)

    eq(video["title"], "Video Title JP")
    eq(video["cover_url"], "https://hanime1.me/covers/777.jpg")
    eq(video["chinese_title"], "Chinese Title")
    eq(video["introduction"], "Introduction text")
    eq(video["upload_time"], "2025-01-02")
    eq(video["views"], "1.2萬次")
    eq(video["csrf_token"], "csrf-video")
    eq(video["current_user_id"], "4242")
    check(video["is_fav"])
    check(not video["is_unlike"])
    eq(video["fav_times"], 1234)
    eq(video["unlikes_count"], 7)

    eq(len(video["video_urls"]), 3)
    if len(video["video_urls"]) == 3:
        eq(video["video_urls"][0]["quality"], "1080P")
        eq(video["video_urls"][1]["quality"], "720P")
        eq(video["video_urls"][2]["quality"], "Unknown")
        eq(video["video_urls"][0]["link"], "https://hanime1.me/media/777-1080p.mp4")
        eq(video["video_urls"][0]["subtype"], "mp4")
        eq(video["video_urls"][2]["link"], "https://hanime1.me/media/777-unknown.mp4")

    eq(len(video["tags"]), 2)
    if len(video["tags"]) == 2:
        eq(video["tags"][0], "Romance")
        eq(video["tags"][1], "Action")
    check(video["my_list"]["is_watch_later"])
    eq(len(video["my_list"]["my_list_info"]), 2)
    if len(video["my_list"]["my_list_info"]) == 2:
        info = video["my_list"]["my_list_info"]
        eq(info[0]["code"], "listA")
        eq(info[0]["title"], "My List A")
        check(info[0]["is_selected"])
        eq(info[1]["code"], "listB")
        check(not info[1]["is_selected"])

    check(video["playlist"] is not None)
    if video["playlist"] is not None:
        playlist = video["playlist"]
        eq(playlist["playlist_name"], "Playlist Name")
        eq(playlist["title_label"], "系列")
        eq(playlist["list_code"], "pl1")
        eq(len(playlist["video"]), 2)
        if playlist["video"]:
            first = playlist["video"][0]
            eq(first["video_code"], "8001")
            eq(first["title"], "Playlist Item 1")
            check(first["is_playing"])
            eq(first["duration"], "10:00")
            eq(first["views"], "5K views")
            eq(first["reviews"], "4.8")
            eq(first["current_artist"], "Artist P")
            eq(first["genre"], "Action")
            eq(first["upload_time"], "2025-01-01")
            eq(first["cover_url"], "https://hanime1.me/img/8001.jpg")
        if len(playlist["video"]) == 2:
            check(playlist["video"][1]["is_playing"])

    eq(len(video["related_hanimes"]), 1)
    if video["related_hanimes"]:
        eq(video["related_hanimes"][0]["video_code"], "8101")
        eq(video["related_hanimes"][0]["title"], "Related One")

    check(video["artist"] is not None)
    if video["artist"] is not None:
        artist = video["artist"]
        eq(artist["name"], "Artist Name")
        eq(artist["avatar_url"], "https://hanime1.me/avatars/artist.jpg")
        eq(artist["genre"], "Action")

    eq(video["original_comic"], "https://comic.example/1")
    eq(video["comment_count"], 42)

    eq(len(video["versions"]), 2)
    if len(video["versions"]) == 2:
        eq(video["versions"][0]["key"], "v2")
        eq(video["versions"][1]["key"], "v1")
        eq(video["versions"][0]["title"], "Version 2")
        eq(video["versions"][0]["duration_text"], "10:00")
        eq(len(video["versions"][0]["video_urls"]), 1)
        if video["versions"][0]["video_urls"]:
            eq(video["versions"][0]["video_urls"][0]["quality"], "480P")
        eq(len(video["versions"][1]["video_urls"]), 2)
        if len(video["versions"][1]["video_urls"]) == 2:
            eq(video["versions"][1]["video_urls"][0]["quality"], "1080P")
            eq(video["versions"][1]["video_urls"][1]["quality"], "720P")
            eq(video["versions"][1]["video_urls"][0]["link"], "/v/1-1080.mp4")
    eq(video["current_version_key"], "v2")


@test
def parse_video_reports_missing_page_title():
    raises_error("parse", lambda: call(
        "parser.parse_video", html="<html><body><p>blocked</p></body></html>", base=BASE))


# ---------------------------------------------------------------------------------------------
# Video comments
# ---------------------------------------------------------------------------------------------

@test
def pages_project_raw_card_content_and_allow_reply_ids():
    html = (
        '<input type="hidden" name="comment-user-id" value="42">'
        '<div id="comment-scroll-sentinel" data-has-more="1" data-next-offset="100"></div>' +
        comment_card("701", "first &lt;b&gt;literal&lt;/b&gt;<br>second\nline")
    )
    page = call("parser.parse_comment_page", body=json.dumps({"items_html": html}))
    eq(page["user_id"], "42")
    eq(page["csrf_token"], "csrf")
    check(page["has_more"])
    eq(page["next_offset"], 100)
    eq(len(page["items"]), 1)
    if page["items"]:
        comment = page["items"][0]
        eq(comment["id"], "701")
        eq(comment["key"], "701")
        eq(comment["reply_target_id"], "901")
        eq(comment["content"], "first <b>literal</b>\nsecond\nline")
        eq(comment["username"], "Alice")
        eq(comment["date"], "2小時前")
        eq(comment["reply_count"], 2)
        check(comment["has_more_replies"])
        check(comment["action"] is not None)
        if comment["action"] is not None:
            action = comment["action"]
            eq(action["foreign_id"], "901")
            check(action["is_positive"])
            eq(action["likes_count"], 3)
            eq(action["likes_sum"], 2)
            check(not action["liked"])
    raises_error("parse", lambda: call("parser.parse_comment_page", body="{}"))
    raises_error("parse", lambda: call(
        "parser.parse_comment_page", body='{"has_more": true, "items_html": ""}'))
    raises_error("parse", lambda: call(
        "parser.parse_comment_page",
        body='{"has_more":false,"items_html":"<div class=\'comment-item-block\'></div>"}'))
    empty = call("parser.parse_comment_page",
                 body='{"has_more":false,"items_html":"","comment_count":0}')
    eq(empty["items"], [])
    eq(empty["total_count"], 0)
    anonymous = call(
        "parser.parse_comment_page",
        body='{"has_more":false,"items_html":"<div class=\'comment-item-block\' '
             'data-comment-id=\'702\'><div class=\'comment-index-text\'><a>Bob</a>'
             '<span>刚刚</span></div><span class=\'comment-index-text\'>only reading</span></div>"}',
    )
    eq(len(anonymous["items"]), 1)
    if anonymous["items"]:
        eq(anonymous["items"][0]["id"], "702")
        eq(anonymous["items"][0]["content"], "only reading")
        check(anonymous["items"][0]["action"] is None)


@test
def wrapped_reply_nodes_are_parsed_individually_and_keep_their_own_action():
    single = ('<div id="reply-start-643919">' + wrapped_reply("304320", "Alice", "only reply") +
              "</div>")
    one = call("parser.parse_comment_replies",
               body=json.dumps({"comment_id": "643919", "replies": single}))
    eq(len(one), 1)
    if one:
        eq(one[0]["id"], "304320")
        eq(one[0]["reply_target_id"], "643919")
        eq(one[0]["username"], "Alice")
        eq(one[0]["content"], "only reply")
        eq(one[0]["avatar_url"], "https://img/304320.jpg")
        check(one[0]["is_reply"])

    three = ('<div id="reply-start-643919">' + wrapped_reply("304320", "Alice", "first") +
             wrapped_reply("304333", "Bob", "second") +
             wrapped_reply("304336", "Carol", "third") + "</div>")
    replies = call("parser.parse_comment_replies",
                   body=json.dumps({"comment_id": "643919", "replies": three}))
    eq(len(replies), 3)
    if len(replies) == 3:
        ids = ["304320", "304333", "304336"]
        texts = ["first", "second", "third"]
        for i in range(len(replies)):
            eq(replies[i]["id"], ids[i])
            eq(replies[i]["content"], texts[i])
            eq(replies[i]["reply_target_id"], "643919")
            check(replies[i]["action"] is not None)
            if replies[i]["action"] is not None:
                eq(replies[i]["action"]["foreign_id"], replies[i]["id"])
                eq(replies[i]["action"]["likes_count"], 2)
                eq(replies[i]["action"]["likes_sum"], 1)

    posted = call(
        "parser.parse_posted_comment",
        body=json.dumps({"comment_id": "643919",
                         "single_video_comment": wrapped_reply("304999", "Dora", "new reply")}),
        is_reply=True,
    )
    eq(posted["parent_id"], "643919")
    check(posted["comment"] is not None)
    if posted["comment"] is not None:
        eq(posted["comment"]["id"], "304999")
        eq(posted["comment"]["reply_target_id"], "643919")
        eq(posted["comment"]["content"], "new reply")


@test
def reply_loading_validates_malformed_payloads_and_unknown_markup():
    ok = True
    try:
        call("parser.parse_comment_replies", body='{"replies":[]}')
    except Exception:
        ok = False
    check(ok)
    raises_error("parse", lambda: call("parser.parse_comment_replies", body='{"replies":17}'))
    raises_error("parse", lambda: call("parser.parse_comment_replies", body="not-json"))
    raises_error("parse", lambda: call(
        "parser.parse_comment_replies",
        body='{"replies":"<div id=\'reply-start\'>unrecognised markup</div>"}'))
    unidentified = call(
        "parser.parse_posted_comment",
        body='{"replies":"<div data-reply-id=\'1\'>unrecognised markup</div>"}', is_reply=True)
    check(unidentified["comment"] is None)
    empty = call("parser.parse_posted_comment", body="{}", is_reply=True)
    check(empty["comment"] is None)
    check(empty["parent_id"] is None)


# ---------------------------------------------------------------------------------------------
# Extra tests (pure comment helpers from comments.rs + coverage of legacy paths)
# ---------------------------------------------------------------------------------------------

@test
def comment_code_accepts_only_trimmed_digits():
    eq(call("parser.comment_code", raw=" 701 "), "701")
    eq(call("parser.comment_code", raw="0"), "0")
    raises_error("invalid", lambda: call("parser.comment_code", raw="foo"))
    raises_error("invalid", lambda: call("parser.comment_code", raw="../login"))
    raises_error("invalid", lambda: call("parser.comment_code", raw=""))
    raises_error("invalid", lambda: call("parser.comment_code", raw="12a"))


@test
def next_reaction_toggles_like_and_dislike_state():
    def seeded(is_positive):
        return {
            "foreign_id": "19",
            "is_positive": is_positive,
            "likes_count": 3,
            "likes_sum": 2,
            "liked": False,
            "disliked": False,
        }

    def next_reaction(action, is_positive):
        return call("parser.next_reaction", action=action, is_positive=is_positive)

    up = next_reaction(seeded(True), True)
    eq(up["likes_count"], 4)
    eq(up["likes_sum"], 3)
    check(up["liked"])
    check(not up["disliked"])
    undone = next_reaction(up, True)
    eq(undone["likes_count"], 3)
    check(not undone["liked"])

    down = next_reaction(seeded(False), False)
    eq(down["likes_count"], 4)
    eq(down["likes_sum"], 1)
    check(not down["liked"])
    check(down["disliked"])
    undone_down = next_reaction(down, False)
    eq(undone_down["likes_count"], 3)
    eq(undone_down["likes_sum"], 2)

    cross = next_reaction(up, False)
    check(cross["disliked"])
    check(not cross["liked"])
    eq(cross["likes_count"], 4)
    eq(cross["likes_sum"], 1)
    eq(cross["is_positive"], False)
    back = next_reaction(cross, True)
    check(back["liked"])
    check(not back["disliked"])
    eq(back["likes_count"], 4)
    eq(back["likes_sum"], 3)
    eq(back["is_positive"], True)
    eq(next_reaction(seeded(True), True)["foreign_id"], "19")


@test
def extract_api_error_reads_json_and_html_errors():
    eq(call("parser.extract_api_error", body='{"message":"  Server said no  "}'),
       "Server said no")
    eq(call("parser.extract_api_error", body='{"error":"boom"}'), "boom")
    eq(call("parser.extract_api_error",
            body='{"errors":{"email":["  bad email  ","second"]}}'), "bad email")
    eq(call("parser.extract_api_error", body='{"message":"   ","error":"fallback"}'),
       "fallback")
    eq(call("parser.extract_api_error",
            body='<div class="alert-danger">  HTML   err </div>'), "HTML err")
    eq(call("parser.extract_api_error", body=""), None)
    eq(call("parser.extract_api_error", body="plain text"), None)
    eq(call("parser.extract_api_error", body="{bad json"), None)
    eq(call("parser.extract_api_error", body='{"errors":{"email":[]}}'), None)
    eq(call("parser.extract_api_error", body='{"message":"ok","errors":{"x":["no"]}}'),
       "ok")


@test
def empty_inputs_are_safe_for_every_parser():
    eq(call("parser.extract_token_from_login_page", html=""), None)
    eq(call("parser.extract_error_message", html=""), None)
    eq(call("parser.absolute_url", base="", raw=""), "")
    eq(call("parser.video_code_from", raw=" "), None)

    home = call("parser.parse_home", html="", base=BASE)
    check(home["banner"] is None)
    eq(home["latest_release"], [])
    search = call("parser.parse_search", html="", base=BASE, page=1)
    eq(search["items"], [])
    eq(search["total_pages"], 1)
    eq(search["page"], 1)
    my_list = call("parser.parse_my_list", html="", base=BASE)
    eq(my_list["items"], [])
    eq(my_list["max_page"], 1)
    playlist_page = call("parser.parse_playlist_page", html="", base=BASE)
    eq(playlist_page["items"], [])
    playlists = call("parser.parse_playlist_summaries", html="", base=BASE)
    eq(playlists["playlists"], [])
    eq(playlists["max_page"], 1)
    raises_error("parse", lambda: call("parser.parse_user_account", html="", base=BASE))
    raises_error("parse", lambda: call("parser.parse_video", html="", base=BASE))
    raises_error("parse", lambda: call("parser.parse_comment_page", body=""))
    raises_error("parse", lambda: call("parser.parse_comment_replies", body=""))
    posted = call("parser.parse_posted_comment", body="", is_reply=False)
    check(posted["comment"] is None)
    check(posted["parent_id"] is None)
    eq(call("parser.extract_api_error", body=""), None)


@test
def legacy_comment_fragment_groups_four_children_and_reads_legacy_ids():
    # #comment-start layout: 4 sibling elements per comment ("comment-<id>", header, content, form).
    html = """<div id="comment-start">
<div id="comment-880"><div class="comment-index-text"><a>Legacy</a><span>1天前</span></div></div>
<div class="comment-index-text">legacy content</div>
<div id="comment-like-form-wrapper"><input type="hidden" name="foreign_id" value="881"><input type="hidden" name="is_positive" value="1"></div>
<div class="spacer"></div>
</div>"""
    page = call("parser.parse_comment_page",
                body=json.dumps({"items_html": html, "has_more": False}))
    eq(len(page["items"]), 1)
    if page["items"]:
        eq(page["items"][0]["id"], "880")
        eq(page["items"][0]["key"], "880")
        eq(page["items"][0]["username"], "Legacy")
        eq(page["items"][0]["date"], "1天前")
        eq(page["items"][0]["content"], "legacy content")
        eq(page["items"][0]["reply_target_id"], "881")
        check(page["items"][0]["action"] is not None)


@test
def legacy_playlist_layout_and_embed_source_are_supported():
    html = """<html><body>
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
</body></html>"""
    video = call("parser.parse_video", html=html, base=BASE)
    eq(video["title"], "Legacy Video")
    eq(video["upload_time"], "2024-05-06")
    eq(video["views"], "20次")
    eq(len(video["video_urls"]), 1)
    if video["video_urls"]:
        eq(video["video_urls"][0]["link"], "https://cdn.example/embed.mp4")
        eq(video["video_urls"][0]["quality"], "Unknown")
    check(video["playlist"] is not None)
    if video["playlist"] is not None:
        eq(video["playlist"]["playlist_name"], "Legacy List")
        eq(len(video["playlist"]["video"]), 1)
        if video["playlist"]["video"]:
            info = video["playlist"]["video"][0]
            eq(info["video_code"], "7001")
            eq(info["title"], "Legacy Item")
            eq(info["cover_url"], "https://hanime1.me/img/7001.jpg")
            check(info["is_playing"])
            eq(info["duration"], "08:00")
            eq(info["views"], "3K views")
            eq(info["reviews"], "9")
            eq(info["current_artist"], "Legacy Artist")


@test
def video_sources_support_deferred_data_src_links():
    html = """<html><body>
<h4 id="shareBtn-title">Deferred Source Video</h4>
<video id="player">
  <source data-src="https://vdownload.hembed.com/777-720p.mp4?secure=abc" type="video/mp4" size="720">
  <source data-src="https://vdownload.hembed.com/777-1080p.mp4?secure=def" type="video/mp4" size="1080">
  <source src="https://vdownload.hembed.com/777-480p.mp4" type="video/mp4" size="480">
</video>
<div class="video-details-wrapper">
  <div class="top"><div class="inner"><div class="views-line">觀看次數：1次 2025-01-02</div></div></div>
  <div class="detail-line"><p class="caption-title">Deferred CN</p><div class="video-caption-text">Intro</div></div>
</div>
</body></html>"""
    video = call("parser.parse_video", html=html, base=BASE)
    eq(len(video["video_urls"]), 3)
    if len(video["video_urls"]) == 3:
        eq(video["video_urls"][0]["quality"], "1080P")
        eq(video["video_urls"][0]["link"], "https://vdownload.hembed.com/777-1080p.mp4?secure=def")
        eq(video["video_urls"][1]["quality"], "720P")
        eq(video["video_urls"][1]["link"], "https://vdownload.hembed.com/777-720p.mp4?secure=abc")
        eq(video["video_urls"][2]["quality"], "480P")
        eq(video["video_urls"][2]["link"], "https://vdownload.hembed.com/777-480p.mp4")


@test
def cookie_import_raw_header():
    # Raw Cookie request-header value: ';' and pasted line breaks both separate entries.
    cookies = call(
        "parser.parse_cookie_import",
        text="  hanime1_session=abc%3D123; cf_clearance=xyz; _ga=GA1.1.2; bad name=nope; "
             "=empty; flag ;\r\nremember_web_59=long-token\r\n",
    )
    eq(len(cookies), 4)
    eq(cookies[0]["name"], "hanime1_session")
    eq(cookies[0]["value"], "abc%3D123")
    eq(cookies[1]["name"], "cf_clearance")
    eq(cookies[1]["value"], "xyz")
    eq(cookies[2]["name"], "_ga")
    eq(cookies[2]["value"], "GA1.1.2")
    eq(cookies[3]["name"], "remember_web_59")
    eq(cookies[3]["value"], "long-token")
    eq(cookies[3]["domain"], "")
    eq(cookies[3]["path"], "/")
    check(cookies[3]["secure"])
    eq(cookies[3]["expires"], 0)


@test
def cookie_import_raw_prefix_bom_and_cleaning():
    cookies = call(
        "parser.parse_cookie_import",
        text="\ufeff" + "cookie:  session = a b ; ; token=value\x01with\x7fcontrol ; empty=; ",
    )
    eq(len(cookies), 3)
    eq(cookies[0]["name"], "session")
    # inner spaces are value data, edges are trimmed
    eq(cookies[0]["value"], "a b")
    eq(cookies[1]["name"], "token")
    eq(cookies[1]["value"], "valuewithcontrol")
    eq(cookies[2]["name"], "empty")
    eq(cookies[2]["value"], "")


@test
def cookie_import_extension_json_array():
    # Shape of a Cookie-Editor / EditThisCookie export (the session cookie first).
    cookies = call("parser.parse_cookie_import", text=r"""[
        {"domain": ".hanime1.me", "expirationDate": 1893456000.5, "hostOnly": false, "httpOnly": true,
         "name": "hanime1_session", "path": "/", "sameSite": "lax", "secure": true, "session": false,
         "value": "abc=def"},
        {"domain": "hanime1.me", "expirationDate": null, "name": "cf_clearance", "path": "member",
         "secure": false, "value": "token"},
        {"domain": ".other.example", "expirationDate": 1893456000, "name": "_ga", "value": "GA1.2.3"},
        {"domain": "hanime1.me", "name": "bad name", "value": "x"},
        {"domain": "hanime1.me", "name": "emptyvalue", "value": ""}
    ]""")
    eq(len(cookies), 4)
    eq(cookies[0]["name"], "hanime1_session")
    eq(cookies[0]["value"], "abc=def")
    # leading dot normalised away
    eq(cookies[0]["domain"], "hanime1.me")
    eq(cookies[0]["path"], "/")
    check(cookies[0]["secure"])
    check(cookies[0]["http_only"])
    eq(cookies[0]["expires"], 1893456000)
    eq(cookies[1]["name"], "cf_clearance")
    eq(cookies[1]["path"], "/member")
    check(not cookies[1]["secure"])
    check(not cookies[1]["http_only"])
    # null expiration -> session
    eq(cookies[1]["expires"], 0)
    # kept; CookieJar filters by site host
    eq(cookies[2]["domain"], "other.example")
    eq(cookies[2]["path"], "/")
    check(cookies[2]["secure"])
    eq(cookies[2]["expires"], 1893456000)
    eq(cookies[3]["name"], "emptyvalue")
    eq(cookies[3]["value"], "")


@test
def cookie_import_json_wrappers_and_flat_map():
    wrapped = call("parser.parse_cookie_import", text=r"""{"cookies": [
        {"name": "a", "value": "1", "domain": ".HaniMe1.Me.", "expirationDate": "1700000000"}
    ]}""")
    eq(len(wrapped), 1)
    eq(wrapped[0]["name"], "a")
    eq(wrapped[0]["domain"], "hanime1.me")
    eq(wrapped[0]["expires"], 1700000000)
    eq(wrapped[0]["path"], "/")
    check(wrapped[0]["secure"])

    single = call(
        "parser.parse_cookie_import",
        text='{"name": "s", "value": "v", "httpOnly": true, "session": true, '
             '"expirationDate": 1893456000}',
    )
    eq(len(single), 1)
    eq(single[0]["name"], "s")
    eq(single[0]["value"], "v")
    check(single[0]["http_only"])
    # session flag wins
    eq(single[0]["expires"], 0)

    flat = call("parser.parse_cookie_import",
                text='{"hanime1_session": "abc", "cf_clearance": "xyz"}')
    eq(len(flat), 2)
    eq(flat[0]["name"], "cf_clearance")
    eq(flat[0]["value"], "xyz")
    eq(flat[1]["name"], "hanime1_session")
    eq(flat[1]["value"], "abc")


@test
def cookie_import_rejects_garbage():
    eq(call("parser.parse_cookie_import", text=""), [])
    eq(call("parser.parse_cookie_import", text="  \r\n\t "), [])
    eq(call("parser.parse_cookie_import", text="no equals here; ; = ; only; bad name=x"), [])
    eq(call("parser.parse_cookie_import", text="[not json"), [])
    eq(call("parser.parse_cookie_import", text='{"cookies": ['), [])
    eq(call("parser.parse_cookie_import", text="[]"), [])
    eq(call("parser.parse_cookie_import", text='[1, "two", null]'), [])


# The author block on a video page links to the uploader homepage (/user/<id>/) in the live
# markup; only old fixtures use /artist/<id>, which must simply leave user_id empty.
@test
def video_artist_user_link_is_parsed():
    html = """<html><body>
<h4 id="shareBtn-title">Title</h4>
<div class="video-details-wrapper">
  <div><a href="/user/367299/"><div><img src="/avatars/artist.jpg" style="position: absolute; border-radius: 50%;"></div></a></div>
  <div class="artist-block"><a id="video-artist-name" href="/user/367299/">Uploader Name</a><p>裏番</p></div>
</div>
</body></html>"""
    video = call("parser.parse_video", html=html, base=BASE)
    check(video["artist"] is not None)
    if video["artist"] is not None:
        eq(video["artist"]["name"], "Uploader Name")
        eq(video["artist"]["genre"], "裏番")
        eq(video["artist"]["user_id"], "367299")


@test
def user_page_profile_and_uploaded_videos():
    html = """<html><body>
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
</body></html>"""
    page = call("parser.parse_user_page", html=html,
                base="https://hanime1.me/user/367299/uploaded?page=1", page=1)
    eq(page["name"], "Uploader Name")
    eq(page["user_id"], "367299")
    eq(page["avatar_url"], "https://hanime1.me/avatars/user.jpg")
    eq(page["subscriber_count"], 165724)
    eq(page["video_count"], 481)
    eq(page["total_pages"], 2)
    eq(len(page["videos"]), 1)
    if page["videos"]:
        eq(page["videos"][0]["video_code"], "1781")
        eq(page["videos"][0]["title"], "User Video One")
        eq(page["videos"][0]["duration"], "26:04")
        eq(page["videos"][0]["views"], "158萬次")
        eq(page["videos"][0]["upload_time"], "1週前")
    raises_error("parse", lambda: call(
        "parser.parse_user_page", html="<html><body></body></html>", base=BASE, page=1))


@test
def artist_search_parses_cards_and_page_count():
    html = """<html><body>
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
</body></html>"""
    result = call("parser.parse_artist_search", html=html,
                  base="https://hanime1.me/search?type=artist", page=1)
    eq(result["page"], 1)
    eq(result["total_pages"], 7)
    eq(len(result["items"]), 2)
    if len(result["items"]) == 2:
        eq(result["items"][0]["name"], "HSCK")
        eq(result["items"][0]["query"], "HSCK")
        eq(result["items"][0]["avatar_url"], "https://i.imgur.com/mS6Fdr2b.png")
        eq(result["items"][0]["video_count"], "47890 部影片")
        eq(result["items"][1]["name"], "Miku Artist")
        eq(result["items"][1]["query"], "Miku Artist")
        check(result["items"][1]["avatar_url"] is None)
        check(result["items"][1]["video_count"] is None)

    empty = call("parser.parse_artist_search",
                 html='<html><body><div class="content-padding-new"><div class="row"></div></div></body></html>',
                 base=BASE, page=3)
    eq(empty["items"], [])
    eq(empty["page"], 3)
    eq(empty["total_pages"], 1)
