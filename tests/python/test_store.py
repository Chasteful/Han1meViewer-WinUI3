"""Offline tests for the service store layer ported from tests/test_store.cpp.

Covers settings defaults/persistence/tolerance/env override, local history add/update/remove/
clear/corrupt files/ordering/cap, the pure CookieJar API and HttpClient cookie persistence.
"""
from __future__ import annotations

import json
import os
import shutil
import tempfile
from pathlib import Path

from hanime_harness import (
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


def _write_file(path: Path, content: str) -> None:
    path.write_bytes(content.encode("utf-8"))


def _read_file(path: Path) -> str:
    return path.read_bytes().decode("utf-8")


def _settings(**overrides) -> dict:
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


def _make_input(code: str, title: str) -> dict:
    return {
        "video_code": code,
        "title": title,
        "cover_url": "https://hanime1.me/cover/" + code + ".jpg",
    }


def _make_cookie(name: str, value: str, domain: str, path: str, expires: int) -> dict:
    return {
        "name": name,
        "value": value,
        "domain": domain,
        "path": path,
        "secure": True,
        "http_only": False,
        "expires": expires,
    }


@test
def test_settings_defaults_and_persistence() -> None:
    temp = _temp_dir("hanime_store_test_")
    directory = str(temp)
    try:
        handle = call("service.create", dataDir=directory)
        try:
            eq(call("service.data_dir", handle=handle), directory)
            eq(call("service.base_url", handle=handle), "https://hanime1.me")
            eq(call("service.origin", handle=handle), "https://hanime1.me")
            defaults = call("service.get_settings", handle=handle)
            eq(defaults["base_url"], "https://hanime1.me")
            eq(defaults["theme"], "system")
            eq(defaults["remember_progress"], True)
            eq(defaults["preferred_quality"], "auto")
            eq(defaults["nav_auto_hide"], True)
            eq(defaults["nav_collapsed"], False)
            eq(defaults, _settings())
            check(not call("service.session", handle=handle)["logged_in"])
            eq(call("service.get_history", handle=handle), [])
            # Constructor must not create any state file on its own.
            check(not (temp / "settings.json").exists())
            check(not (temp / "history.json").exists())
            check(not (temp / "cookies.json").exists())
        finally:
            call("service.destroy", handle=handle)

        handle = call("service.create", dataDir=directory)
        try:
            nxt = _settings(
                base_url="  hanime1.me/  ",  # normalises to the default -> no refresh attempt
                theme="light",
                remember_progress=False,
                preferred_quality="  720P  ",
                nav_auto_hide=False,
                nav_collapsed=True,
            )
            saved = call("service.save_settings", handle=handle, settings=nxt)
            eq(saved["base_url"], "https://hanime1.me")
            eq(saved["theme"], "light")
            eq(saved["remember_progress"], False)
            eq(saved["preferred_quality"], "720P")
            eq(saved["nav_auto_hide"], False)
            eq(saved["nav_collapsed"], True)
            check((temp / "settings.json").exists())
            check(not (temp / "settings.tmp").exists())

            data = json.loads(_read_file(temp / "settings.json"))
            check(isinstance(data, dict))
            eq(data["baseUrl"], "https://hanime1.me")
            eq(data["theme"], "light")
            eq(data["rememberProgress"], False)
            eq(data["preferredQuality"], "720P")
            eq(data["navAutoHide"], False)
            eq(data["navCollapsed"], True)

            # Invalid theme -> system, blank quality -> auto.
            nxt["theme"] = "neon"
            nxt["preferred_quality"] = "   "
            normalized = call("service.save_settings", handle=handle, settings=nxt)
            eq(normalized["theme"], "system")
            eq(normalized["preferred_quality"], "auto")
            nxt["theme"] = "dark"
            nxt["preferred_quality"] = "4K"
            call("service.save_settings", handle=handle, settings=nxt)
        finally:
            call("service.destroy", handle=handle)

        handle = call("service.create", dataDir=directory)
        try:
            loaded = call("service.get_settings", handle=handle)
            eq(loaded["base_url"], "https://hanime1.me")
            eq(loaded["theme"], "dark")
            eq(loaded["remember_progress"], False)
            eq(loaded["preferred_quality"], "4K")
            eq(loaded["nav_auto_hide"], False)
            eq(loaded["nav_collapsed"], True)
            eq(call("service.base_url", handle=handle), "https://hanime1.me")
        finally:
            call("service.destroy", handle=handle)
    finally:
        shutil.rmtree(temp, ignore_errors=True)


@test
def test_settings_tolerance_and_normalization() -> None:
    temp = _temp_dir("hanime_store_test_")
    try:
        # Invalid base URL must be rejected without touching the stored settings.
        handle = call("service.create", dataDir=str(temp))
        try:
            bad = _settings(base_url="ftp://example.com")
            err = raises_error(
                "invalid",
                lambda: call("service.save_settings", handle=handle, settings=bad),
            )
            eq(err.code, "invalid")
            eq(call("service.base_url", handle=handle), "https://hanime1.me")
            after = call("service.get_settings", handle=handle)
            eq(after["base_url"], "https://hanime1.me")
            eq(after["theme"], "system")
        finally:
            call("service.destroy", handle=handle)

        # Corrupt / non-object / partial settings files fall back to defaults or per-field
        # defaults.
        _write_file(temp / "settings.json", "{{{ not json")
        handle = call("service.create", dataDir=str(temp))
        try:
            eq(call("service.get_settings", handle=handle), _settings())
            eq(call("service.base_url", handle=handle), "https://hanime1.me")
        finally:
            call("service.destroy", handle=handle)

        _write_file(temp / "settings.json", "[]")
        handle = call("service.create", dataDir=str(temp))
        try:
            eq(call("service.get_settings", handle=handle), _settings())
        finally:
            call("service.destroy", handle=handle)

        _write_file(
            temp / "settings.json", '{"baseUrl":"example.com","theme":"dark"}'
        )
        handle = call("service.create", dataDir=str(temp))
        try:
            loaded = call("service.get_settings", handle=handle)
            eq(loaded["base_url"], "https://example.com")
            eq(call("service.base_url", handle=handle), "https://example.com")
            eq(loaded["theme"], "dark")
            eq(loaded["remember_progress"], True)
            eq(loaded["preferred_quality"], "auto")
            eq(loaded["nav_auto_hide"], True)
            eq(loaded["nav_collapsed"], False)
        finally:
            call("service.destroy", handle=handle)

        _write_file(
            temp / "settings.json",
            '{"baseUrl":"ftp://bad","theme":"neon","rememberProgress":"yes",'
            '"preferredQuality":"   "}',
        )
        handle = call("service.create", dataDir=str(temp))
        try:
            loaded = call("service.get_settings", handle=handle)
            eq(loaded["base_url"], "https://hanime1.me")
            eq(loaded["theme"], "system")
            eq(loaded["remember_progress"], True)
            eq(loaded["preferred_quality"], "auto")
        finally:
            call("service.destroy", handle=handle)

        _write_file(
            temp / "settings.json",
            '{"baseUrl":"  ","theme":5,"preferredQuality":7}',
        )
        handle = call("service.create", dataDir=str(temp))
        try:
            loaded = call("service.get_settings", handle=handle)
            eq(loaded["base_url"], "https://hanime1.me")
            eq(loaded["theme"], "system")
            eq(loaded["preferred_quality"], "auto")
        finally:
            call("service.destroy", handle=handle)
    finally:
        shutil.rmtree(temp, ignore_errors=True)


@test
def test_data_dir_env_override() -> None:
    temp = _temp_dir("hanime_store_test_")
    env_dir = str(temp)
    old_value = os.environ.get("HANIME_DATA_DIR")
    handle = None
    try:
        os.environ["HANIME_DATA_DIR"] = env_dir
        handle = call("service.create")  # default argument -> env var
        eq(call("service.data_dir", handle=handle), env_dir)
        nxt = call("service.get_settings", handle=handle)
        nxt["theme"] = "light"
        call("service.save_settings", handle=handle, settings=nxt)
        call("service.destroy", handle=handle)
        handle = None
        check((temp / "settings.json").exists())
    finally:
        if handle is not None:
            call("service.destroy", handle=handle)
        if old_value is None:
            os.environ.pop("HANIME_DATA_DIR", None)
        else:
            os.environ["HANIME_DATA_DIR"] = old_value
        shutil.rmtree(temp, ignore_errors=True)


@test
def test_history_add_update_remove_clear() -> None:
    temp = _temp_dir("hanime_store_test_")
    directory = str(temp)
    try:
        handle = call("service.create", dataDir=directory)
        try:
            eq(call("service.get_history", handle=handle), [])

            # Empty code is rejected before touching state.
            err = raises_error(
                "invalid",
                lambda: call(
                    "service.save_history",
                    handle=handle,
                    entry=_make_input("   ", "blank"),
                ),
            )
            eq(err.code, "invalid")
            eq(err.message, "视频代码不能为空")
            eq(call("service.get_history", handle=handle), [])
            check(not (temp / "history.json").exists())

            # First entry: trimmed code, artist/duration filtering, clamping and sanitising.
            a = _make_input("  abc-1  ", "First")
            a["artist"] = "   "
            a["duration"] = " 12:00 "
            a["position_secs"] = -5.0
            a["duration_secs"] = 120.0
            lst = call("service.save_history", handle=handle, entry=a)
            eq(len(lst), 1)
            eq(lst[0]["video_code"], "abc-1")
            eq(lst[0]["title"], "First")
            eq(lst[0]["cover_url"], "https://hanime1.me/cover/  abc-1  .jpg")
            check(lst[0]["artist"] is None)
            check(lst[0]["duration"] is not None)
            eq(lst[0]["duration"], " 12:00 ")
            eq(lst[0]["position_secs"], 0.0)
            eq(lst[0]["duration_secs"], 120.0)
            check(lst[0]["updated_at"] > 0)

            # NaN / infinity fall back to 0. JSON cannot represent non-finite numbers, so the
            # bridge accepts the strings "NaN" / "Infinity" as markers for those doubles.
            weird = _make_input("weird", "Weird")
            weird["position_secs"] = "NaN"
            weird["duration_secs"] = "Infinity"
            weird["artist"] = "  Artist Name "
            lst = call("service.save_history", handle=handle, entry=weird)
            eq(len(lst), 2)
            eq(lst[0]["video_code"], "weird")
            eq(lst[0]["position_secs"], 0.0)
            eq(lst[0]["duration_secs"], 0.0)
            check(lst[0]["artist"] is not None)
            eq(lst[0]["artist"], "  Artist Name ")

            # Second normal save goes to the front.
            lst = call(
                "service.save_history", handle=handle, entry=_make_input("b2", "Second")
            )
            eq(len(lst), 3)
            eq(lst[0]["video_code"], "b2")
            eq(lst[1]["video_code"], "weird")
            eq(lst[2]["video_code"], "abc-1")

            # Updating an existing entry moves it to the front without duplicating it.
            update = _make_input("abc-1", "First (updated)")
            update["position_secs"] = 42.5
            update["duration_secs"] = 300.0
            lst = call("service.save_history", handle=handle, entry=update)
            eq(len(lst), 3)
            eq(lst[0]["video_code"], "abc-1")
            eq(lst[0]["title"], "First (updated)")
            eq(lst[0]["position_secs"], 42.5)
            eq(lst[0]["duration_secs"], 300.0)
            eq(lst[1]["video_code"], "b2")
            eq(lst[2]["video_code"], "weird")
            check(lst[0]["updated_at"] >= lst[1]["updated_at"])
            check(lst[1]["updated_at"] >= lst[2]["updated_at"])

            # Persisted as camelCase JSON with no temp leftovers.
            data = json.loads(_read_file(temp / "history.json"))
            check(isinstance(data, list))
            eq(len(data), 3)
            eq(data[0]["videoCode"], "abc-1")
            eq(data[0]["title"], "First (updated)")
            eq(data[0]["positionSecs"], 42.5)
            eq(data[0]["updatedAt"], lst[0]["updated_at"])
            contains(data[2], "artist")
            check(not (temp / "history.tmp").exists())
        finally:
            call("service.destroy", handle=handle)

        # A fresh instance sees the same order.
        reloaded = call("service.create", dataDir=directory)
        try:
            loaded = call("service.get_history", handle=reloaded)
            eq(len(loaded), 3)
            eq(loaded[0]["video_code"], "abc-1")
            eq(loaded[1]["video_code"], "b2")
            eq(loaded[2]["video_code"], "weird")
            eq(loaded[0]["position_secs"], 42.5)
            eq(loaded[0]["updated_at"], lst[0]["updated_at"])

            # remove_history does not trim; unknown codes are a no-op.
            after = call("service.remove_history", handle=reloaded, videoCode="nope")
            eq(len(after), 3)
            after = call("service.remove_history", handle=reloaded, videoCode="abc-1")
            eq(len(after), 2)
            eq(after[0]["video_code"], "b2")
            eq(after[1]["video_code"], "weird")
            eq(len(call("service.get_history", handle=reloaded)), 2)
        finally:
            call("service.destroy", handle=reloaded)

        reloaded = call("service.create", dataDir=directory)
        try:
            eq(len(call("service.get_history", handle=reloaded)), 2)
            call("service.clear_history", handle=reloaded)
            eq(call("service.get_history", handle=reloaded), [])
            eq(_read_file(temp / "history.json"), "[]")
            eq(len(json.loads(_read_file(temp / "history.json"))), 0)
        finally:
            call("service.destroy", handle=reloaded)

        reloaded = call("service.create", dataDir=directory)
        try:
            eq(call("service.get_history", handle=reloaded), [])
        finally:
            call("service.destroy", handle=reloaded)
    finally:
        shutil.rmtree(temp, ignore_errors=True)


@test
def test_history_corrupt_files_and_ordering() -> None:
    temp = _temp_dir("hanime_store_test_")
    cap_dir = _temp_dir("hanime_store_test_")
    try:
        _write_file(temp / "history.json", "}{ this is not json")
        handle = call("service.create", dataDir=str(temp))
        try:
            eq(call("service.get_history", handle=handle), [])
            # A corrupt file is replaced by a valid one on the next write.
            lst = call(
                "service.save_history", handle=handle, entry=_make_input("ok1", "OK")
            )
            eq(len(lst), 1)
            check(isinstance(json.loads(_read_file(temp / "history.json")), list))
        finally:
            call("service.destroy", handle=handle)

        # Object instead of array -> empty.
        _write_file(temp / "history.json", '{"videoCode":"x"}')
        handle = call("service.create", dataDir=str(temp))
        try:
            eq(call("service.get_history", handle=handle), [])
        finally:
            call("service.destroy", handle=handle)

        # Mixed valid/invalid entries: bad entries are skipped, the rest sorted newest-first.
        _write_file(
            temp / "history.json",
            """[
                {"videoCode":"older","title":"Older","coverUrl":"c1","updatedAt":5},
                {"title":"no code"},
                {"videoCode":"   "},
                42,
                {"videoCode":"newer","title":"Newer","coverUrl":"c2","positionSecs":"bad","updatedAt":10},
                {"videoCode":"  spaced  ","title":"Spaced","updatedAt":7.9},
                {"videoCode":"nulls","title":null,"positionSecs":null,"updatedAt":-3}
            ]""",
        )
        handle = call("service.create", dataDir=str(temp))
        try:
            lst = call("service.get_history", handle=handle)
            eq(len(lst), 4)
            eq(lst[0]["video_code"], "newer")
            eq(lst[0]["position_secs"], 0.0)
            eq(lst[0]["updated_at"], 10)
            eq(lst[1]["video_code"], "spaced")
            eq(lst[1]["updated_at"], 7)
            eq(lst[2]["video_code"], "older")
            eq(lst[2]["updated_at"], 5)
            eq(lst[3]["video_code"], "nulls")
            eq(lst[3]["title"], "")
            eq(lst[3]["updated_at"], -3)
        finally:
            call("service.destroy", handle=handle)

        # 500-entry cap, newest first.
        handle = call("service.create", dataDir=str(cap_dir))
        try:
            for i in range(1, 506):
                call(
                    "service.save_history",
                    handle=handle,
                    entry=_make_input("v" + str(i), "T" + str(i)),
                )
            lst = call("service.get_history", handle=handle)
            eq(len(lst), 500)
            eq(lst[0]["video_code"], "v505")
            eq(lst[-1]["video_code"], "v6")
        finally:
            call("service.destroy", handle=handle)

        handle = call("service.create", dataDir=str(cap_dir))
        try:
            lst = call("service.get_history", handle=handle)
            eq(len(lst), 500)
            eq(lst[0]["video_code"], "v505")
            eq(lst[-1]["video_code"], "v6")
        finally:
            call("service.destroy", handle=handle)
    finally:
        shutil.rmtree(temp, ignore_errors=True)
        shutil.rmtree(cap_dir, ignore_errors=True)


@test
def test_cookie_jar_set_cookie() -> None:
    now = 1700000000

    jar = call("cookie.new")
    try:
        call(
            "cookie.apply_set_cookie",
            handle=jar,
            url="https://hanime1.me/",
            setCookie="session=abc; Path=/; HttpOnly; Secure",
            now=now,
        )
        eq(call("cookie.size", handle=jar), 1)
        c = call("cookie.cookies", handle=jar)[0]
        eq(c["name"], "session")
        eq(c["value"], "abc")
        eq(c["domain"], "hanime1.me")
        check(c["host_only"])
        check(c["secure"])
        check(c["http_only"])
        eq(c["path"], "/")
        eq(c["expires"], 0)
        eq(
            call(
                "cookie.cookie_header",
                handle=jar,
                url="https://hanime1.me/watch?v=1",
                now=now,
            ),
            "session=abc",
        )
        eq(
            call("cookie.cookie_header", handle=jar, url="http://hanime1.me/", now=now),
            "",
        )
        eq(
            call("cookie.cookie_header", handle=jar, url="https://evil.example/", now=now),
            "",
        )
        eq(
            call(
                "cookie.cookie_header",
                handle=jar,
                url="https://sub.hanime1.me/",
                now=now,
            ),
            "",
        )
        eq(call("cookie.is_expired", cookie=c, now=now + 100000000), False)
    finally:
        call("cookie.destroy", handle=jar)

    # Domain cookie (leading dot, Max-Age).
    jar = call("cookie.new")
    try:
        call(
            "cookie.apply_set_cookie",
            handle=jar,
            url="https://hanime1.me/",
            setCookie="theme=dark; Domain=.hanime1.me; Path=/; Max-Age=3600",
            now=now,
        )
        eq(call("cookie.size", handle=jar), 1)
        c = call("cookie.cookies", handle=jar)[0]
        eq(c["domain"], "hanime1.me")
        check(not c["host_only"])
        eq(c["expires"], now + 3600)
        eq(
            call("cookie.cookie_header", handle=jar, url="https://hanime1.me/", now=now),
            "theme=dark",
        )
        eq(
            call(
                "cookie.cookie_header",
                handle=jar,
                url="https://www.hanime1.me/a",
                now=now,
            ),
            "theme=dark",
        )
        eq(
            call(
                "cookie.cookie_header",
                handle=jar,
                url="https://not-hanime1.me/",
                now=now,
            ),
            "",
        )
        eq(
            call(
                "cookie.cookie_header",
                handle=jar,
                url="https://hanime1.me/",
                now=now + 3599,
            ),
            "theme=dark",
        )
        eq(
            call(
                "cookie.cookie_header",
                handle=jar,
                url="https://hanime1.me/",
                now=now + 3600,
            ),
            "",
        )
        eq(call("cookie.purge_expired", handle=jar, now=now + 3600), 1)
        check(call("cookie.empty", handle=jar))
    finally:
        call("cookie.destroy", handle=jar)

    # Default path, replacement, rejecting a foreign Domain, and deletion via Max-Age=0.
    jar = call("cookie.new")
    try:
        call(
            "cookie.apply_set_cookie",
            handle=jar,
            url="https://hanime1.me/a/b/c",
            setCookie="p=1",
            now=now,
        )
        eq(call("cookie.size", handle=jar), 1)
        eq(call("cookie.cookies", handle=jar)[0]["path"], "/a/b")
        eq(
            call(
                "cookie.cookie_header",
                handle=jar,
                url="https://hanime1.me/a/b/d",
                now=now,
            ),
            "p=1",
        )
        eq(
            call(
                "cookie.cookie_header",
                handle=jar,
                url="https://hanime1.me/a/x",
                now=now,
            ),
            "",
        )
        eq(
            call(
                "cookie.cookie_header",
                handle=jar,
                url="https://hanime1.me/a/bc",
                now=now,
            ),
            "",
        )

        call(
            "cookie.apply_set_cookie",
            handle=jar,
            url="https://hanime1.me/a/b/c",
            setCookie="p=2",
            now=now,
        )
        eq(call("cookie.size", handle=jar), 1)
        eq(
            call(
                "cookie.cookie_header",
                handle=jar,
                url="https://hanime1.me/a/b/d",
                now=now,
            ),
            "p=2",
        )

        call(
            "cookie.apply_set_cookie",
            handle=jar,
            url="https://hanime1.me/a/b/c",
            setCookie="p=3; Domain=example.com",
            now=now,
        )
        eq(call("cookie.size", handle=jar), 1)
        eq(
            call(
                "cookie.cookie_header",
                handle=jar,
                url="https://hanime1.me/a/b/d",
                now=now,
            ),
            "p=2",
        )

        call(
            "cookie.apply_set_cookie",
            handle=jar,
            url="https://hanime1.me/a/b/c",
            setCookie="other=1; Path=/",
            now=now,
        )
        eq(call("cookie.size", handle=jar), 2)
        contains(
            call(
                "cookie.cookie_header",
                handle=jar,
                url="https://hanime1.me/a/b/d",
                now=now,
            ),
            "other=1",
        )

        call(
            "cookie.apply_set_cookie",
            handle=jar,
            url="https://hanime1.me/a/b/c",
            setCookie="p=; Max-Age=0",
            now=now,
        )
        eq(call("cookie.size", handle=jar), 1)
        not_contains(
            call(
                "cookie.cookie_header",
                handle=jar,
                url="https://hanime1.me/a/b/d",
                now=now,
            ),
            "p=",
        )

        # Garbage headers are ignored.
        call(
            "cookie.apply_set_cookie",
            handle=jar,
            url="https://hanime1.me/",
            setCookie="noequals",
            now=now,
        )
        call(
            "cookie.apply_set_cookie",
            handle=jar,
            url="https://hanime1.me/",
            setCookie="=value",
            now=now,
        )
        call(
            "cookie.apply_set_cookie",
            handle=jar,
            url="https://hanime1.me/",
            setCookie="",
            now=now,
        )
        eq(call("cookie.size", handle=jar), 1)
    finally:
        call("cookie.destroy", handle=jar)

    # Expires vs Max-Age precedence and Expires handling.
    jar = call("cookie.new")
    try:
        call(
            "cookie.apply_set_cookie",
            handle=jar,
            url="https://hanime1.me/",
            setCookie="a=1; Expires=Wed, 09 Jun 2027 10:00:00 GMT; Path=/",
            now=now,
        )
        eq(call("cookie.size", handle=jar), 1)
        c0 = call("cookie.cookies", handle=jar)[0]
        check(c0["expires"] > now + 1000000)
        eq(
            call("cookie.cookie_header", handle=jar, url="https://hanime1.me/", now=now),
            "a=1",
        )
        eq(
            call(
                "cookie.cookie_header",
                handle=jar,
                url="https://hanime1.me/",
                now=c0["expires"],
            ),
            "",
        )

        call(
            "cookie.apply_set_cookie",
            handle=jar,
            url="https://hanime1.me/",
            setCookie="a=1; Expires=Wed, 09 Jun 2027 10:00:00 GMT; Max-Age=10",
            now=now,
        )
        eq(call("cookie.size", handle=jar), 1)
        eq(call("cookie.cookies", handle=jar)[0]["expires"], now + 10)

        call(
            "cookie.apply_set_cookie",
            handle=jar,
            url="https://hanime1.me/",
            setCookie="b=1; Max-Age=-5",
            now=now,
        )
        eq(call("cookie.size", handle=jar), 1)
        call(
            "cookie.apply_set_cookie",
            handle=jar,
            url="https://hanime1.me/",
            setCookie="c=1; Expires=not a date",
            now=now,
        )
        eq(call("cookie.size", handle=jar), 2)
        eq(call("cookie.cookies", handle=jar)[1]["expires"], 0)
        call(
            "cookie.apply_set_cookie",
            handle=jar,
            url="https://hanime1.me/",
            setCookie="c=1; Max-Age=60; Expires=not a date",
            now=now,
        )
        eq(call("cookie.cookies", handle=jar)[1]["expires"], now + 60)
    finally:
        call("cookie.destroy", handle=jar)

    # Path matching helper.
    check(call("cookie.path_matches", requestPath="/", cookiePath="/"))
    check(call("cookie.path_matches", requestPath="/a/b", cookiePath="/a"))
    check(call("cookie.path_matches", requestPath="/a", cookiePath="/a"))
    check(not call("cookie.path_matches", requestPath="/abc", cookiePath="/a"))
    check(not call("cookie.path_matches", requestPath="/a", cookiePath="/a/b"))

    # Domain matching helper.
    check(
        call(
            "cookie.domain_matches",
            host="hanime1.me",
            cookieDomain="hanime1.me",
            hostOnly=True,
        )
    )
    check(
        not call(
            "cookie.domain_matches",
            host="www.hanime1.me",
            cookieDomain="hanime1.me",
            hostOnly=True,
        )
    )
    check(
        call(
            "cookie.domain_matches",
            host="www.hanime1.me",
            cookieDomain="hanime1.me",
            hostOnly=False,
        )
    )
    check(
        not call(
            "cookie.domain_matches",
            host="nothanime1.me",
            cookieDomain="hanime1.me",
            hostOnly=False,
        )
    )


@test
def test_cookie_jar_import_export_persistence() -> None:
    now = 1700000000

    jar = call("cookie.new")
    try:
        clearance = _make_cookie(
            "cf_clearance", "clear-me", ".hanime1.me", "/", now + 600
        )
        clearance["http_only"] = True
        call(
            "cookie.import_cookie_input",
            handle=jar,
            cookie=clearance,
            siteHost="hanime1.me",
            now=now,
        )
        eq(call("cookie.size", handle=jar), 1)
        c = call("cookie.cookies", handle=jar)[0]
        check(not c["host_only"])
        eq(c["domain"], "hanime1.me")
        eq(c["expires"], now + 600)
        eq(
            call("cookie.cookie_header", handle=jar, url="https://hanime1.me/", now=now),
            "cf_clearance=clear-me",
        )

        exported = call("cookie.export_cookies", handle=jar)
        eq(len(exported), 1)
        eq(exported[0]["name"], "cf_clearance")
        eq(exported[0]["value"], "clear-me")
        eq(exported[0]["domain"], "hanime1.me")
        eq(exported[0]["path"], "/")
        check(exported[0]["secure"])
        check(exported[0]["http_only"])
        eq(exported[0]["expires"], now + 600)

        # An expired import removes the matching stored cookie.
        dead = _make_cookie("cf_clearance", "", ".hanime1.me", "/", now - 1)
        call(
            "cookie.import_cookie_input",
            handle=jar,
            cookie=dead,
            siteHost="hanime1.me",
            now=now,
        )
        eq(call("cookie.size", handle=jar), 0)
    finally:
        call("cookie.destroy", handle=jar)

    jar = call("cookie.new")
    try:
        # Empty domain -> host-only cookie scoped to path /x.
        host = _make_cookie("a", "1", "", "/x", 0)
        host["secure"] = False
        call(
            "cookie.import_cookie_input",
            handle=jar,
            cookie=host,
            siteHost="hanime1.me",
            now=now,
        )
        eq(call("cookie.size", handle=jar), 1)
        c = call("cookie.cookies", handle=jar)[0]
        check(c["host_only"])
        eq(c["domain"], "hanime1.me")
        eq(c["path"], "/x")
        eq(
            call(
                "cookie.cookie_header",
                handle=jar,
                url="https://hanime1.me/x/y",
                now=now,
            ),
            "a=1",
        )
        eq(
            call(
                "cookie.cookie_header",
                handle=jar,
                url="https://hanime1.me/other",
                now=now,
            ),
            "",
        )
        eq(
            call(
                "cookie.cookie_header",
                handle=jar,
                url="https://sub.hanime1.me/x/y",
                now=now,
            ),
            "",
        )
        eq(
            call(
                "cookie.cookie_header",
                handle=jar,
                url="http://hanime1.me/x/y",
                now=now,
            ),
            "a=1",
        )

        # A cookie for a foreign domain is ignored.
        foreign = _make_cookie("evil", "1", "example.com", "/", 0)
        call(
            "cookie.import_cookie_input",
            handle=jar,
            cookie=foreign,
            siteHost="hanime1.me",
            now=now,
        )
        eq(call("cookie.size", handle=jar), 1)

        # A subdomain cookie is accepted for the apex host (host ends with "." + domain).
        sub = _make_cookie("s", "1", "sub.hanime1.me", "/", 0)
        call(
            "cookie.import_cookie_input",
            handle=jar,
            cookie=sub,
            siteHost="hanime1.me",
            now=now,
        )
        eq(call("cookie.size", handle=jar), 1)

        # Expired host-only import removes the host-only record.
        dead = _make_cookie("a", "", "", "/x", now - 10)
        call(
            "cookie.import_cookie_input",
            handle=jar,
            cookie=dead,
            siteHost="hanime1.me",
            now=now,
        )
        eq(call("cookie.size", handle=jar), 0)
    finally:
        call("cookie.destroy", handle=jar)

    # JSON round trip (reference-compatible [{url, value}] shape).
    jar = call("cookie.new")
    try:
        call(
            "cookie.apply_set_cookie",
            handle=jar,
            url="https://hanime1.me/",
            setCookie="sid=xyz; Path=/; HttpOnly; Secure; Max-Age=600",
            now=now,
        )
        call(
            "cookie.apply_set_cookie",
            handle=jar,
            url="https://hanime1.me/",
            setCookie="persist=1; Domain=hanime1.me; Path=/; Max-Age=7200",
            now=now,
        )
        saved = call("cookie.to_json", handle=jar)
        arr = json.loads(saved)
        check(isinstance(arr, list))
        eq(len(arr), 2)
        contains(arr[0], "url")
        contains(arr[0], "value")
        eq(arr[0]["url"], "https://hanime1.me/")
        contains(arr[0]["value"], "Expires=")
        contains(arr[1]["value"], "Domain=hanime1.me")

        restored = call("cookie.from_json", json=saved, now=now)
        try:
            eq(call("cookie.size", handle=restored), 2)
            header = call(
                "cookie.cookie_header",
                handle=restored,
                url="https://hanime1.me/",
                now=now,
            )
            contains(header, "sid=xyz")
            contains(header, "persist=1")
            cookies = call("cookie.cookies", handle=restored)
            eq(cookies[0]["expires"], now + 600)
            eq(cookies[1]["expires"], now + 7200)
            check(cookies[0]["http_only"])
            check(cookies[0]["secure"])
            check(cookies[0]["host_only"])
            check(not cookies[1]["host_only"])
        finally:
            call("cookie.destroy", handle=restored)

        # Expired cookies are filtered on load.
        partial = call("cookie.from_json", json=saved, now=now + 600)
        try:
            eq(call("cookie.size", handle=partial), 1)
            contains(
                call(
                    "cookie.cookie_header",
                    handle=partial,
                    url="https://hanime1.me/",
                    now=now + 600,
                ),
                "persist=1",
            )
        finally:
            call("cookie.destroy", handle=partial)

        expired_jar = call("cookie.from_json", json=saved, now=now + 7200)
        try:
            eq(call("cookie.size", handle=expired_jar), 0)
        finally:
            call("cookie.destroy", handle=expired_jar)

        # Corrupt files never throw and yield an empty jar.
        for text in ("not json", "{}", "", '[1,2,{"url":5}]'):
            corrupt_jar = call("cookie.from_json", json=text, now=now)
            try:
                eq(call("cookie.size", handle=corrupt_jar), 0)
            finally:
                call("cookie.destroy", handle=corrupt_jar)
    finally:
        call("cookie.destroy", handle=jar)

    # clear_auth keeps only cf_clearance; clear wipes everything.
    jar = call("cookie.new")
    try:
        call(
            "cookie.apply_set_cookie",
            handle=jar,
            url="https://hanime1.me/",
            setCookie="sid=1; Path=/",
            now=now,
        )
        call(
            "cookie.apply_set_cookie",
            handle=jar,
            url="https://hanime1.me/",
            setCookie="cf_clearance=keep; Path=/",
            now=now,
        )
        call(
            "cookie.apply_set_cookie",
            handle=jar,
            url="https://hanime1.me/",
            setCookie="remember=1; Path=/",
            now=now,
        )
        eq(call("cookie.size", handle=jar), 3)
        call("cookie.clear_auth", handle=jar)
        eq(call("cookie.size", handle=jar), 1)
        eq(
            call("cookie.cookie_header", handle=jar, url="https://hanime1.me/", now=now),
            "cf_clearance=keep",
        )
        call("cookie.clear", handle=jar)
        check(call("cookie.empty", handle=jar))
        eq(
            call("cookie.cookie_header", handle=jar, url="https://hanime1.me/", now=now),
            "",
        )
    finally:
        call("cookie.destroy", handle=jar)

    # HttpClient persistence round trip through cookies.json.
    temp = _temp_dir("hanime_store_test_")
    try:
        cookie_path = temp / "cookies.json"
        real_now = call("service.now_seconds")
        client = call("httpclient.create", cookieFile=str(cookie_path))
        try:
            clearance = _make_cookie(
                "cf_clearance", "clear-me", ".hanime1.me", "/", real_now + 3600
            )
            clearance["http_only"] = True
            session = _make_cookie("session", "sess-value", "", "/", 0)
            call(
                "httpclient.import_cookies",
                handle=client,
                cookies=[clearance, session],
                siteHost="hanime1.me",
            )
            exported = call("httpclient.export_cookies", handle=client)
            eq(len(exported), 2)
        finally:
            call("httpclient.destroy", handle=client)
        check(cookie_path.exists())

        arr = json.loads(_read_file(cookie_path))
        check(isinstance(arr, list))
        eq(len(arr), 2)
        saw_clearance = False
        for record in arr:
            value = record["value"]
            if "cf_clearance=clear-me" in value:
                saw_clearance = True
        check(saw_clearance)

        client = call("httpclient.create", cookieFile=str(cookie_path))
        try:
            exported = call("httpclient.export_cookies", handle=client)
            eq(len(exported), 2)
            saw_clearance = False
            saw_session = False
            for cookie in exported:
                if cookie["name"] == "cf_clearance":
                    saw_clearance = True
                    eq(cookie["value"], "clear-me")
                    eq(cookie["expires"], real_now + 3600)
                    check(cookie["http_only"])
                if cookie["name"] == "session":
                    saw_session = True
                    eq(cookie["value"], "sess-value")
                    eq(cookie["expires"], 0)
            check(saw_clearance)
            check(saw_session)

            # Logout clears auth but keeps the clearance cookie on disk.
            call("httpclient.clear_auth_cookies", handle=client)
            remaining = call("httpclient.export_cookies", handle=client)
            eq(len(remaining), 1)
            eq(remaining[0]["name"], "cf_clearance")
        finally:
            call("httpclient.destroy", handle=client)

        client = call("httpclient.create", cookieFile=str(cookie_path))
        try:
            exported = call("httpclient.export_cookies", handle=client)
            eq(len(exported), 1)
            eq(exported[0]["name"], "cf_clearance")
        finally:
            call("httpclient.destroy", handle=client)

        # Corrupt cookies.json is tolerated.
        broken = temp / "broken_cookies.json"
        _write_file(broken, "{{ not json at all")
        client = call("httpclient.create", cookieFile=str(broken))
        try:
            eq(call("httpclient.export_cookies", handle=client), [])
            c = _make_cookie("x", "1", "", "/", 0)
            call(
                "httpclient.import_cookies",
                handle=client,
                cookies=[c],
                siteHost="hanime1.me",
            )
            eq(len(call("httpclient.export_cookies", handle=client)), 1)
        finally:
            call("httpclient.destroy", handle=client)
    finally:
        shutil.rmtree(temp, ignore_errors=True)
