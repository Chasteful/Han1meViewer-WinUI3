"""Shared harness for the Python test suites.

The tests run against the real C++ implementation through the prebuilt
``hanime_test_bridge.dll``. Editing Python tests never compiles C++; only a
change to native sources triggers a rebuild (see scripts/test.ps1).
"""
from __future__ import annotations

import ctypes
import json
import os
from pathlib import Path
from typing import Any, Callable

ROOT = Path(__file__).resolve().parents[2]
BUILD_DIR = ROOT / "build" / "test_bridge"
DLL_PATH = BUILD_DIR / "hanime_test_bridge.dll"


class NativeError(Exception):
    def __init__(self, code: str, message: str, kind: str = "app") -> None:
        super().__init__(f"{code}: {message}" if code else message)
        self.code = code
        self.message = message
        self.kind = kind


class Native:
    def __init__(self) -> None:
        if not DLL_PATH.exists():
            raise FileNotFoundError(
                f"Native test bridge not found at {DLL_PATH}. Run scripts/test.ps1 first."
            )
        try:
            os.add_dll_directory(str(BUILD_DIR))
        except (AttributeError, OSError):
            pass
        self._lib = ctypes.CDLL(str(DLL_PATH))
        self._call = self._lib.hanime_test_call
        self._call.argtypes = [ctypes.c_char_p, ctypes.c_char_p]
        self._call.restype = ctypes.c_char_p

    def call(self, command: str, **args: Any) -> Any:
        payload = json.dumps(args, ensure_ascii=False).encode("utf-8")
        raw = self._call(command.encode("utf-8"), payload)
        if raw is None:
            raise NativeError("", "native call returned no data", "exception")
        response = json.loads(raw.decode("utf-8"))
        if not response.get("ok"):
            error = response.get("error", {})
            raise NativeError(
                str(error.get("code", "")),
                str(error.get("message", "")),
                str(error.get("kind", "app")),
            )
        return response.get("result")


_native: Native | None = None


def native() -> Native:
    global _native
    if _native is None:
        _native = Native()
    return _native


def call(command: str, **args: Any) -> Any:
    return native().call(command, **args)


def test(fn: Callable[[], None]) -> Callable[[], None]:
    fn._hanime_test = True  # type: ignore[attr-defined]
    return fn


def check(condition: Any, message: str = "") -> None:
    if not condition:
        raise AssertionError(message or "condition failed")


def eq(actual: Any, expected: Any, message: str = "") -> None:
    if actual != expected:
        suffix = f" ({message})" if message else ""
        raise AssertionError(f"{actual!r} != {expected!r}{suffix}")


def ne(actual: Any, unexpected: Any, message: str = "") -> None:
    if actual == unexpected:
        suffix = f" ({message})" if message else ""
        raise AssertionError(f"{actual!r} unexpectedly equals {unexpected!r}{suffix}")


def contains(container: Any, item: Any, message: str = "") -> None:
    if item not in container:
        suffix = f" ({message})" if message else ""
        raise AssertionError(f"{item!r} not found in {container!r}{suffix}")


def not_contains(container: Any, item: Any, message: str = "") -> None:
    if item in container:
        suffix = f" ({message})" if message else ""
        raise AssertionError(f"{item!r} unexpectedly found in {container!r}{suffix}")


def raises_error(code: str, fn: Callable[[], Any]) -> NativeError:
    try:
        fn()
    except NativeError as exc:
        if exc.code != code:
            raise AssertionError(f"expected error code {code!r}, got {exc.code!r}: {exc.message}")
        return exc
    raise AssertionError(f"expected error code {code!r}, but no error was raised")
