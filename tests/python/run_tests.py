"""Run the Python test suites.

Usage:
    python tests/python/run_tests.py [suite ...] [-k substring]
"""
from __future__ import annotations

import argparse
import importlib
import sys
import time
import traceback
from pathlib import Path

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

SUITES = ["parser", "media_proxy", "service", "store"]


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("suites", nargs="*", help="test suites to run (default: all)")
    parser.add_argument("-k", dest="keyword", default="", help="only tests whose name contains this")
    args = parser.parse_args()

    suites = args.suites or SUITES
    loaded: list[tuple[str, list[tuple[str, object]]]] = []
    for suite in suites:
        if suite not in SUITES:
            print(f"unknown suite: {suite}", file=sys.stderr)
            return 2
        module = importlib.import_module(f"test_{suite}")
        suite_tests = [
            (name, value)
            for name, value in vars(module).items()
            if callable(value) and getattr(value, "_hanime_test", False)
        ]
        suite_tests.sort(key=lambda item: item[1].__code__.co_firstlineno)
        loaded.append((suite, suite_tests))

    tests = [item for _, suite_tests in loaded for item in suite_tests]
    if args.keyword:
        tests = [item for item in tests if args.keyword in item[0]]

    failed = 0
    started = time.perf_counter()
    for suite, all_suite_tests in loaded:
        suite_tests = [item for item in all_suite_tests if item in tests]
        if not suite_tests:
            continue
        print(f"=== {suite} ===")
        for name, fn in suite_tests:
            try:
                fn()
            except Exception:
                failed += 1
                print(f"FAIL {name}")
                traceback.print_exc()
            else:
                print(f"PASS {name}")
    elapsed = time.perf_counter() - started
    print(f"\n{len(tests) - failed}/{len(tests)} tests passed in {elapsed:.2f}s")
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
