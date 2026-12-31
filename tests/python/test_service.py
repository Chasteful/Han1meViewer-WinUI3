"""Offline service tests ported from tests/test_service.cpp.

Covers validation helpers, base-URL normalisation/URL helpers, optimistic reactions and the
pre-network validation paths of AppServices. The live network smoke only runs when
HANIME_LIVE_SMOKE is set to a non-empty value other than "0".
"""
from __future__ import annotations

import os
import shutil
import tempfile
from pathlib import Path

from hanime_harness import (
    NativeError,
    call,
    check,
    contains,
    eq,
    ne,
    not_contains,
    raises_error,
    test,
)


def _temp_dir(prefix: str) -> Path:
    return Path(tempfile.mkdtemp(prefix=prefix))


def _reaction(
    foreign_id: str,
    is_positive: bool,
    likes_count: int = 0,
    likes_sum: int = 0,
    liked: bool = False,
    disliked: bool = False,
    liked_options=None,
) -> dict:
    return {
        "foreign_id": foreign_id,
        "is_positive": is_positive,
        "likes_count": likes_count,
        "likes_sum": likes_sum,
        "liked": liked,
        "disliked": disliked,
        "liked_options": liked_options,
    }


def _settings(**overrides) -> dict:
    """A complete Settings payload matching the production defaults."""
    settings = {
        "base_url": "https://hanime1.me",
        "theme": "system",
        "remember_progress": True,
        "preferred_quality": "auto",
        "nav_auto_hide": True,
        "nav_collapsed": False,
    }
    settings.update(overrides)
    return settings


@test
def test_id_text_csrf_validation() -> None:
    check(call("service.is_positive_id", value="1"))
    check(call("service.is_positive_id", value="19"))
    check(call("service.is_positive_id", value="0"))
    check(call("service.is_positive_id", value="9" * 128))
    check(not call("service.is_positive_id", value=""))
    check(not call("service.is_positive_id", value="abc"))
    check(not call("service.is_positive_id", value="-1"))
    check(not call("service.is_positive_id", value=" 1"))
    check(not call("service.is_positive_id", value="1 "))
    check(not call("service.is_positive_id", value="1/2"))
    check(not call("service.is_positive_id", value="9" * 129))
    check(not call("service.is_positive_id", value="\uff11\uff12\uff13"))  # full-width １２３

    eq(call("service.trim_utf8", value="  hello \t\r\n"), "hello")
    eq(call("service.trim_utf8", value="\u3000hi\u00a0"), "hi")  # U+3000, NBSP
    eq(call("service.trim_utf8", value="   "), "")
    eq(call("service.utf8_char_count", value="a\U0001F600\u4e2d"), 3)

    eq(call("service.comment_text", text="  hello \t\n", required=True), "hello")
    eq(call("service.comment_text", text="   ", required=False), "")
    eq(call("service.comment_text", text="", required=False), "")
    eq(call("service.comment_text", text="  spaced  ", required=False), "spaced")

    thousand = "\u8bc4" * 1000  # 评
    eq(call("service.utf8_char_count", value=thousand), 1000)
    eq(call("service.comment_text", text=thousand, required=True), thousand)
    eq(call("service.comment_text", text=" " + thousand + " \n", required=True), thousand)
    eq(call("service.comment_text", text=thousand, required=False), thousand)

    thousand_one = thousand + "\uff01"  # ！
    err = raises_error(
        "invalid",
        lambda: call("service.comment_text", text=thousand_one, required=True),
    )
    eq(err.message, "评论内容不能超过 1000 个字符。")
    err = raises_error(
        "invalid",
        lambda: call("service.comment_text", text=thousand_one, required=False),
    )
    eq(err.message, "评论内容不能超过 1000 个字符。")
    err = raises_error(
        "invalid", lambda: call("service.comment_text", text="", required=True)
    )
    eq(err.message, "评论内容不能为空。")
    err = raises_error(
        "invalid",
        lambda: call("service.comment_text", text=" \r\n\t\u3000 ", required=True),
    )
    eq(err.message, "评论内容不能为空。")

    # Multi-byte code points count as one character each, not one byte.
    emoji = "\U0001F600" * 1000
    eq(call("service.utf8_char_count", value=emoji), 1000)
    eq(call("service.comment_text", text=emoji, required=True), emoji)
    err = raises_error(
        "invalid", lambda: call("service.comment_text", text=emoji + "x", required=True)
    )
    eq(err.message, "评论内容不能超过 1000 个字符。")

    eq(call("service.validate_csrf", token="abcDEF123._-"), "abcDEF123._-")
    eq(call("service.validate_csrf", token="  tok  "), "tok")
    eq(len(call("service.validate_csrf", token="a" * 2048)), 2048)
    for bad in ("", "   ", "bad\r\nvalue", "has space", "tab\there", "a" * 2049, "中文"):
        err = raises_error(
            "auth", lambda bad=bad: call("service.validate_csrf", token=bad)
        )
        eq(err.message, "评论会话已失效，请刷新评论后重试。")


@test
def test_base_url_and_url_helpers() -> None:
    eq(call("service.normalize_base_url", raw="hanime1.me"), "https://hanime1.me")
    eq(call("service.normalize_base_url", raw="  hanime1.me/  "), "https://hanime1.me")
    eq(
        call("service.normalize_base_url", raw="HTTPS://Example.COM/Path/?q=1#frag"),
        "https://example.com/Path",
    )
    eq(
        call("service.normalize_base_url", raw="https://hanime1.me///"),
        "https://hanime1.me",
    )
    eq(
        call("service.normalize_base_url", raw="http://hanime1.me"),
        "http://hanime1.me",
    )
    eq(
        call("service.normalize_base_url", raw="https://hanime1.me:443/"),
        "https://hanime1.me",
    )
    eq(
        call("service.normalize_base_url", raw="http://hanime1.me:80"),
        "http://hanime1.me",
    )
    eq(
        call("service.normalize_base_url", raw="https://hanime1.me:8443/a/b/"),
        "https://hanime1.me:8443/a/b",
    )
    eq(
        call("service.normalize_base_url", raw="hanime1.me:8080"),
        "https://hanime1.me:8080",
    )
    eq(
        call("service.normalize_base_url", raw="https://user:pass@hanime1.me/"),
        "https://user:pass@hanime1.me",
    )
    eq(
        call("service.normalize_base_url", raw="https://[::1]:8080/x"),
        "https://[::1]:8080/x",
    )
    eq(
        call("service.normalize_base_url", raw="https://[::1]:443/"),
        "https://[::1]",
    )
    eq(
        call("service.normalize_base_url", raw="https://hanime1.me/#section"),
        "https://hanime1.me",
    )
    eq(
        call("service.normalize_base_url", raw="https://hanime1.me/?page=2"),
        "https://hanime1.me",
    )

    def base_error(raw: str, code: str, message: str) -> None:
        err = raises_error(
            code, lambda: call("service.normalize_base_url", raw=raw)
        )
        eq(err.message, message)

    base_error("", "invalid", "站点地址不能为空")
    base_error("   ", "invalid", "站点地址不能为空")
    base_error("ftp://hanime1.me", "invalid", "站点地址必须以 http:// 或 https:// 开头")
    base_error("file:///etc/passwd", "invalid", "站点地址必须以 http:// 或 https:// 开头")
    base_error("https://", "invalid", "站点地址格式不正确")
    base_error("https:///path", "invalid", "站点地址格式不正确")
    base_error("https://exa mple.com", "invalid", "站点地址格式不正确")
    base_error("https://hanime1.me:99999", "invalid", "站点地址格式不正确")
    base_error("https://hanime1.me:abc", "invalid", "站点地址格式不正确")
    base_error("javascript:alert(1)", "invalid", "站点地址格式不正确")
    base_error("https://[::1/x", "invalid", "站点地址格式不正确")

    eq(call("service.url_encode", value="a b"), "a+b")
    eq(call("service.url_encode", value="a/b?c=d&e"), "a%2Fb%3Fc%3Dd%26e")
    eq(call("service.url_encode", value="a~b-c_d.e"), "a~b-c_d.e")
    eq(call("service.url_encode", value="中"), "%E4%B8%AD")
    eq(call("service.url_encode", value=""), "")

    url = call("service.append_query", url="https://x.test/search", key="page", value="1")
    eq(url, "https://x.test/search?page=1")
    url = call(
        "service.append_query", url=url, key="tags[]", value="无码 中文"
    )
    eq(url, "https://x.test/search?page=1&tags%5B%5D=%E6%97%A0%E7%A0%81+%E4%B8%AD%E6%96%87")
    url = call("service.append_query", url=url, key="broad", value="on")
    eq(
        url,
        "https://x.test/search?page=1&tags%5B%5D=%E6%97%A0%E7%A0%81+%E4%B8%AD%E6%96%87&broad=on",
    )

    eq(call("service.url_host", url="https://User@Example.COM:8443/x"), "example.com")
    eq(call("service.url_host", url="https://hanime1.me/"), "hanime1.me")
    eq(call("service.url_path", url="https://x.test/login?next=1"), "/login")
    eq(call("service.url_path", url="https://x.test"), "/")
    eq(call("service.url_scheme", url="HTTPS://x"), "https")

    check(call("service.is_login_url", url="https://hanime1.me/login"))
    check(call("service.is_login_url", url="https://hanime1.me/login/"))
    check(call("service.is_login_url", url="https://hanime1.me/login?next=/"))
    check(call("service.is_login_url", url="https://hanime1.me/user/login"))
    check(not call("service.is_login_url", url="https://hanime1.me/login-help"))
    check(not call("service.is_login_url", url="https://hanime1.me/watch?v=1"))
    check(not call("service.is_login_url", url="https://hanime1.me/"))
    check(call("service.now_millis") > 0)
    check(call("service.now_seconds") > 0)


@test
def test_next_reaction() -> None:
    up = _reaction("19", True, 3, 2)

    liked = call("service.next_reaction", action=up, is_positive=True)
    check(liked["liked"])
    check(not liked["disliked"])
    eq(liked["likes_count"], 4)
    eq(liked["likes_sum"], 3)
    eq(liked["foreign_id"], "19")
    check(liked["is_positive"])

    unliked = call("service.next_reaction", action=liked, is_positive=True)
    check(not unliked["liked"])
    check(not unliked["disliked"])
    eq(unliked["likes_count"], 3)
    eq(unliked["likes_sum"], 2)

    liked_again = call("service.next_reaction", action=unliked, is_positive=True)
    check(liked_again["liked"])
    eq(liked_again["likes_count"], 4)
    eq(liked_again["likes_sum"], 3)

    down = _reaction("19", False, 3, 2)

    disliked = call("service.next_reaction", action=down, is_positive=False)
    check(disliked["disliked"])
    check(not disliked["liked"])
    eq(disliked["likes_count"], 4)
    eq(disliked["likes_sum"], 1)

    undisliked = call("service.next_reaction", action=disliked, is_positive=False)
    check(not undisliked["disliked"])
    check(not undisliked["liked"])
    eq(undisliked["likes_count"], 3)
    eq(undisliked["likes_sum"], 2)

    # is_positive is the clicked direction, so a stale value must not block a request.
    mismatch = _reaction("19", True, 1, 1)
    switched = call("service.next_reaction", action=mismatch, is_positive=False)
    check(not switched["liked"])
    check(switched["disliked"])
    eq(switched["likes_count"], 2)
    eq(switched["likes_sum"], 0)
    eq(switched["foreign_id"], "19")
    eq(switched["is_positive"], False)

    # Switching from liked to disliked keeps the total vote count and moves the sum by 2.
    liked_state = _reaction("19", True, 14, 12, liked=True)
    switched_down = call("service.next_reaction", action=liked_state, is_positive=False)
    eq((switched_down["liked"], switched_down["disliked"]), (False, True))
    eq((switched_down["likes_count"], switched_down["likes_sum"]), (14, 10))
    switched_up = call("service.next_reaction", action=switched_down, is_positive=True)
    eq((switched_up["liked"], switched_up["disliked"]), (True, False))
    eq((switched_up["likes_count"], switched_up["likes_sum"]), (14, 12))

    # Counts never go below zero.
    zero = _reaction("7", True, 0, 0, liked=True)
    cancelled = call("service.next_reaction", action=zero, is_positive=True)
    check(not cancelled["liked"])
    eq(cancelled["likes_count"], 0)
    eq(cancelled["likes_sum"], -1)

    zero_down = _reaction("7", False, 0, 0, disliked=True)
    cancelled_down = call("service.next_reaction", action=zero_down, is_positive=False)
    check(not cancelled_down["disliked"])
    eq(cancelled_down["likes_count"], 0)
    eq(cancelled_down["likes_sum"], 1)

    # liked_options survive the transition.
    with_options = _reaction(
        "21",
        True,
        liked_options=[{"label": "Nice", "value": "nice", "image": None}],
    )
    nxt = call("service.next_reaction", action=with_options, is_positive=True)
    check(nxt["liked_options"] is not None)
    eq(len(nxt["liked_options"]), 1)
    eq(nxt["liked_options"][0]["value"], "nice")


@test
def test_service_offline_validation() -> None:
    temp = _temp_dir("hanime_service_test_")
    handle = call("service.create", dataDir=str(temp))
    try:
        session = call("service.session", handle=handle)
        check(not session["logged_in"])
        check(session["user_id"] is None)
        eq(call("service.export_cookies", handle=handle), [])
        eq(call("service.data_dir", handle=handle), str(temp))

        # Logout without a session is harmless.
        out = call("service.logout", handle=handle)
        check(not out["logged_in"])
        eq(call("service.export_cookies", handle=handle), [])

        err = raises_error(
            "invalid", lambda: call("service.get_video", handle=handle, videoCode="   ")
        )
        eq(err.message, "视频代码不能为空。")
        err = raises_error(
            "invalid", lambda: call("service.get_video", handle=handle, videoCode="")
        )
        eq(err.message, "视频代码不能为空。")

        # Form actions validate the CSRF token before any network access.
        err = raises_error(
            "auth",
            lambda: call(
                "service.set_favorite",
                handle=handle,
                videoCode="abc",
                favorite=True,
                csrfToken="   ",
            ),
        )
        eq(err.message, "登录状态已过期，请重新登录。")
        err = raises_error(
            "auth",
            lambda: call(
                "service.set_my_list",
                handle=handle,
                listCode="list",
                videoCode="abc",
                checked=True,
                csrfToken="",
            ),
        )
        eq(err.message, "登录状态已过期，请重新登录。")
        err = raises_error(
            "invalid",
            lambda: call(
                "service.create_playlist",
                handle=handle,
                videoCode="abc",
                title="  ",
                description="desc",
                csrfToken="tok",
            ),
        )
        eq(err.message, "播放列表名称不能为空。")
        err = raises_error(
            "invalid",
            lambda: call(
                "service.create_playlist",
                handle=handle,
                videoCode="abc",
                title="\t\n",
                description="desc",
                csrfToken="tok",
            ),
        )
        eq(err.message, "播放列表名称不能为空。")
        err = raises_error(
            "auth",
            lambda: call(
                "service.create_playlist",
                handle=handle,
                videoCode="abc",
                title="title",
                description="desc",
                csrfToken="   ",
            ),
        )
        eq(err.message, "登录状态已过期，请重新登录。")
        err = raises_error(
            "invalid",
            lambda: call(
                "service.delete_playlist_item",
                handle=handle,
                itemId="  ",
                csrfToken="tok",
            ),
        )
        eq(err.message, "无效的列表项 ID。")
        err = raises_error(
            "invalid",
            lambda: call(
                "service.delete_playlist_item",
                handle=handle,
                itemId="a/b",
                csrfToken="tok",
            ),
        )
        eq(err.message, "无效的列表项 ID。")
        err = raises_error(
            "invalid",
            lambda: call(
                "service.delete_playlist_item",
                handle=handle,
                itemId="a?b",
                csrfToken="tok",
            ),
        )
        eq(err.message, "无效的列表项 ID。")
        err = raises_error(
            "auth",
            lambda: call(
                "service.delete_playlist_item",
                handle=handle,
                itemId="item",
                csrfToken="  ",
            ),
        )
        eq(err.message, "登录状态已过期，请重新登录。")
        err = raises_error(
            "invalid",
            lambda: call(
                "service.delete_online_history",
                handle=handle,
                videoCode="",
                csrfToken="tok",
            ),
        )
        eq(err.message, "无效的视频代码。")
        err = raises_error(
            "invalid",
            lambda: call(
                "service.delete_online_history",
                handle=handle,
                videoCode="a/b",
                csrfToken="tok",
            ),
        )
        eq(err.message, "无效的视频代码。")
        err = raises_error(
            "auth",
            lambda: call(
                "service.delete_online_history",
                handle=handle,
                videoCode="abc",
                csrfToken="",
            ),
        )
        eq(err.message, "登录状态已过期，请重新登录。")

        # Comment validation, in the same order as comments.rs.
        for parent_id in ("abc", "123abc", "9" * 129, ""):
            err = raises_error(
                "invalid",
                lambda parent_id=parent_id: call(
                    "service.get_comment_replies", handle=handle, parentId=parent_id
                ),
            )
            eq(err.message, "无法识别要查看回复的评论。")
        raises_error(
            "invalid",
            lambda: call(
                "service.get_comment_page", handle=handle, videoCode="abc", offset=None
            ),
        )
        raises_error(
            "invalid",
            lambda: call(
                "service.get_comment_page", handle=handle, videoCode="a b", offset=10
            ),
        )
        raises_error(
            "invalid",
            lambda: call(
                "service.get_comment_page", handle=handle, videoCode="", offset=0
            ),
        )

        err = raises_error(
            "invalid",
            lambda: call(
                "service.reply_comment",
                handle=handle,
                parentId="abc",
                csrfToken="tok",
                text="hello",
            ),
        )
        eq(err.message, "无法识别要回复的评论。")
        err = raises_error(
            "auth",
            lambda: call(
                "service.reply_comment",
                handle=handle,
                parentId=" 123 ",
                csrfToken="",
                text="hello",
            ),
        )
        eq(err.message, "评论会话已失效，请刷新评论后重试。")
        err = raises_error(
            "auth",
            lambda: call(
                "service.reply_comment",
                handle=handle,
                parentId="123",
                csrfToken="bad\r\ntoken",
                text="hello",
            ),
        )
        eq(err.message, "评论会话已失效，请刷新评论后重试。")
        err = raises_error(
            "invalid",
            lambda: call(
                "service.reply_comment",
                handle=handle,
                parentId="123",
                csrfToken="tok",
                text="   ",
            ),
        )
        eq(err.message, "评论内容不能为空。")
        err = raises_error(
            "auth",
            lambda: call(
                "service.reply_comment",
                handle=handle,
                parentId="123",
                csrfToken="tok",
                text="hello",
            ),
        )
        eq(err.message, "登录状态已过期，请重新登录。")

        err = raises_error(
            "invalid",
            lambda: call(
                "service.post_comment",
                handle=handle,
                videoCode="123",
                csrfToken="tok",
                userId="user",
                text="hello",
            ),
        )
        eq(err.message, "当前登录用户与评论会话不匹配，请重新加载评论。")
        err = raises_error(
            "invalid",
            lambda: call(
                "service.post_comment",
                handle=handle,
                videoCode="123",
                csrfToken="tok",
                userId="",
                text="hello",
            ),
        )
        eq(err.message, "当前登录用户与评论会话不匹配，请重新加载评论。")
        err = raises_error(
            "invalid",
            lambda: call(
                "service.post_comment",
                handle=handle,
                videoCode="123",
                csrfToken="tok",
                userId="1",
                text="   ",
            ),
        )
        eq(err.message, "评论内容不能为空。")
        err = raises_error(
            "invalid",
            lambda: call(
                "service.post_comment",
                handle=handle,
                videoCode="123",
                csrfToken="tok",
                userId="1",
                text="a" * 1001,
            ),
        )
        eq(err.message, "评论内容不能超过 1000 个字符。")
        raises_error(
            "invalid",
            lambda: call(
                "service.post_comment",
                handle=handle,
                videoCode="abc",
                csrfToken="tok",
                userId="1",
                text="hello",
            ),
        )
        err = raises_error(
            "auth",
            lambda: call(
                "service.post_comment",
                handle=handle,
                videoCode="123",
                csrfToken="tok",
                userId="1",
                text="hello",
            ),
        )
        eq(err.message, "登录状态已过期，请重新登录。")
        err = raises_error(
            "auth",
            lambda: call(
                "service.post_comment",
                handle=handle,
                videoCode="123",
                csrfToken="",
                userId="1",
                text="hello",
            ),
        )
        eq(err.message, "评论会话已失效，请刷新评论后重试。")
        err = raises_error(
            "auth",
            lambda: call(
                "service.post_comment",
                handle=handle,
                videoCode="123",
                csrfToken="tok",
                userId="1",
                text="hello",
            ),
        )
        eq(err.message, "登录状态已过期，请重新登录。")

        action = _reaction("19", True, 3, 2)
        err = raises_error(
            "auth",
            lambda: call(
                "service.like_comment",
                handle=handle,
                csrfToken="",
                action=action,
                isPositive=True,
            ),
        )
        eq(err.message, "评论会话已失效，请刷新评论后重试。")
        err = raises_error(
            "auth",
            lambda: call(
                "service.like_comment",
                handle=handle,
                csrfToken="tok",
                action=action,
                isPositive=True,
            ),
        )
        eq(err.message, "登录状态已过期，请重新登录。")

        # No secret ever lands in the history: history stays empty after those rejected calls.
        eq(call("service.get_history", handle=handle), [])
    finally:
        call("service.destroy", handle=handle)
        shutil.rmtree(temp, ignore_errors=True)


@test
def test_service_base_change_and_cookie_logout() -> None:
    temp = _temp_dir("hanime_service_test_")
    directory = str(temp)
    handle = call("service.create", dataDir=directory)
    try:
        # Switch to a refused loopback origin: save_settings attempts a refresh and must swallow
        # the failure, and the new origin must be persisted/normalised.
        nxt = call("service.get_settings", handle=handle)
        nxt["base_url"] = "http://127.0.0.1:1/"
        nxt["theme"] = "light"
        nxt["preferred_quality"] = "  1080P  "
        nxt["remember_progress"] = False
        saved = call("service.save_settings", handle=handle, settings=nxt)
        eq(saved["base_url"], "http://127.0.0.1:1")
        eq(call("service.base_url", handle=handle), "http://127.0.0.1:1")
        eq(call("service.origin", handle=handle), "http://127.0.0.1:1")
        eq(saved["theme"], "light")
        eq(saved["preferred_quality"], "1080P")
        eq(saved["remember_progress"], False)
        check(not call("service.session", handle=handle)["logged_in"])

        reloaded = call("service.create", dataDir=directory)
        try:
            eq(call("service.base_url", handle=reloaded), "http://127.0.0.1:1")
            reloaded_settings = call("service.get_settings", handle=reloaded)
            eq(reloaded_settings["theme"], "light")
            eq(reloaded_settings["preferred_quality"], "1080P")
            eq(reloaded_settings["remember_progress"], False)
        finally:
            call("service.destroy", handle=reloaded)

        # An invalid base URL is rejected and the stored one is left untouched.
        bad = call("service.get_settings", handle=handle)
        bad["base_url"] = ""
        err = raises_error(
            "invalid",
            lambda: call("service.save_settings", handle=handle, settings=bad),
        )
        eq(err.message, "站点地址不能为空")
        eq(call("service.base_url", handle=handle), "http://127.0.0.1:1")
        bad["base_url"] = "ftp://example.com"
        err = raises_error(
            "invalid",
            lambda: call("service.save_settings", handle=handle, settings=bad),
        )
        eq(err.message, "站点地址必须以 http:// 或 https:// 开头")
        eq(call("service.base_url", handle=handle), "http://127.0.0.1:1")

        # Cookie import -> refresh attempt (refused, swallowed) -> cached logged-out session.
        now = call("service.now_seconds")
        clearance = {
            "name": "cf_clearance",
            "value": "clearance-value",
            "domain": "127.0.0.1",
            "path": "/",
            "secure": True,
            "http_only": True,
            "expires": now + 3600,
        }
        session_cookie = {
            "name": "hanime_session",
            "value": "session-value",
            "domain": "",
            "path": "/",
            "secure": True,
            "http_only": True,
            "expires": now + 3600,
        }

        after_import = call(
            "service.login_with_cookies",
            handle=handle,
            cookies=[clearance, session_cookie],
        )
        check(not after_import["logged_in"])
        check("hanime_service_test_" in temp.name)

        exported = call("service.export_cookies", handle=handle)
        eq(len(exported), 2)
        saw_clearance = False
        saw_session = False
        for cookie in exported:
            if cookie["name"] == "cf_clearance":
                saw_clearance = True
                eq(cookie["value"], "clearance-value")
                eq(cookie["expires"], now + 3600)
            if cookie["name"] == "hanime_session":
                saw_session = True
                eq(cookie["value"], "session-value")
                eq(cookie["domain"], "127.0.0.1")
        check(saw_clearance)
        check(saw_session)

        # Logout clears auth cookies but keeps Cloudflare clearance.
        logged_out = call("service.logout", handle=handle)
        check(not logged_out["logged_in"])
        exported = call("service.export_cookies", handle=handle)
        eq(len(exported), 1)
        eq(exported[0]["name"], "cf_clearance")
        eq(exported[0]["value"], "clearance-value")

        # Clearance persists across a restart; the session cookie is gone.
        reloaded = call("service.create", dataDir=directory)
        try:
            cards = call("service.export_cookies", handle=reloaded)
            eq(len(cards), 1)
            eq(cards[0]["name"], "cf_clearance")
            check(not call("service.session", handle=reloaded)["logged_in"])
        finally:
            call("service.destroy", handle=reloaded)

        # Importing again restores cookies; an expired cookie is not re-added.
        expired = dict(session_cookie)
        expired["name"] = "old_session"
        expired["expires"] = now - 100
        call("service.login_with_cookies", handle=handle, cookies=[expired])
        exported = call("service.export_cookies", handle=handle)
        eq(len(exported), 1)
        saw_old = False
        for cookie in exported:
            if cookie["name"] == "old_session":
                saw_old = True
        check(not saw_old)

        # Clearing auth with only clearance present keeps it; a plain clear is not exposed but
        # the ctor reload still sees the file on disk.
        eq(call("service.logout", handle=handle)["logged_in"], False)
        exported = call("service.export_cookies", handle=handle)
        eq(len(exported), 1)
    finally:
        call("service.destroy", handle=handle)
        shutil.rmtree(temp, ignore_errors=True)


@test
def test_live_smoke() -> None:
    live = os.environ.get("HANIME_LIVE_SMOKE")
    if not live or live == "0":
        return
    print("[live] --- live network smoke (HANIME_LIVE_SMOKE=1) ---")

    response = call(
        "http.send", url="https://hanime1.me/", timeoutMs=30000, connectTimeoutMs=15000
    )
    print(
        f"[live] raw GET status={response['status']} final_url={response['final_url']} "
        f"bytes={response['body_size']} cf_challenge={1 if response['cf_challenge'] else 0} "
        f"content_type={response['content_type']}"
    )
    preview = response["body"][:200].replace("\n", " ").replace("\r", " ").replace("\t", " ")
    print(f"[live] body preview: {preview}")
    check(response["status"] != 0)

    temp = _temp_dir("hanime_service_test_")
    handle = call("service.create", dataDir=str(temp))
    try:
        reachable = False
        try:
            probe = call("http.send", url="https://hanime1.me/", timeoutMs=30000)
            reachable = (
                200 <= probe["status"] < 400 and not probe["cf_challenge"]
            )
        except NativeError:
            pass

        try:
            home = call("service.get_home", handle=handle)
            session = call("service.session", handle=handle)
            print(
                f"[live] AppServices::get_home OK: logged_in={1 if session['logged_in'] else 0} "
                f"user_id={session['user_id'] or '-'} latest={home['latest_hanime']}+"
                f"{home['latest_release']} ecchi={home['ecchi_anime']} "
                f"watching_now={home['watching_now']} banner={1 if home['banner'] else 0}"
            )
        except NativeError as exc:
            print(f"[live] AppServices::get_home FAILED: code={exc.code} message={exc.message}")
            check(not reachable, "get_home failed while the site was reachable")

        try:
            options = call("service.get_search_options", handle=handle)
            print(
                f"[live] search options: genres={len(options['genres'])} "
                f"av_genres={len(options['av_genres'])} sort={len(options['sort'])} "
                f"dates={len(options['dates'])} durations={len(options['durations'])} "
                f"tags_groups={len(options['tags'])} brands={len(options['brands'])}"
            )
            check(
                len(options["genres"]) > 0
                and len(options["tags"]) >= 2
                and len(options["brands"]) > 0,
                "search options missing expected groups",
            )
            if options["genres"]:
                first = options["genres"][0]
                print(
                    f"[live] first genre: label={first['label']} value=\"{first['value']}\" "
                    "(\"全部\" must map to empty)"
                )
                check(first["value"] == "", "first genre label 全部 must map to empty value")
            if options["tags"]:
                group = options["tags"][0]
                first_item = group["items"][0]["label"] if group["items"] else "-"
                print(
                    f"[live] first tag group: {group['group']} ({len(group['items'])} items), "
                    f"first={first_item}"
                )
        except NativeError as exc:
            print(f"[live] get_search_options FAILED: code={exc.code} message={exc.message}")
            raise AssertionError(f"get_search_options failed: {exc.code}: {exc.message}")

        if reachable:
            try:
                result = call("service.search", handle=handle, params={})
                print(
                    f"[live] search page 1: items={result['items']} page={result['page']} "
                    f"total_pages={result['total_pages']}"
                )
                check(result["items"] > 0, "search page 1 returned no items")
            except NativeError as exc:
                print(f"[live] search FAILED: code={exc.code} message={exc.message}")
                raise AssertionError(f"search failed: {exc.code}: {exc.message}")
    finally:
        call("service.destroy", handle=handle)
        shutil.rmtree(temp, ignore_errors=True)
    print("[live] --- end live smoke ---")
