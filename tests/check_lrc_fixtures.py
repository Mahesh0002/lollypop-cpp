#!/usr/bin/env python3
"""Validate the shared LRC fixtures against the Python extension parser.

The C++ side validates the same fixtures in test_regressions.cpp
(LrcFixtures.SharedFixturesParse).  This script covers the Python parser
(synced_lyrics.parse_lrc in the lollypop-extension tree, which lives
outside this repo).  If that tree is not present, prints SKIP and exits 0.

Run:  python3 tests/check_lrc_fixtures.py
"""

from __future__ import annotations

import importlib.util
import pathlib
import sys

HERE = pathlib.Path(__file__).resolve()
FIXTURES = HERE.parent / "fixtures" / "lrc"
# lollypop-cpp/tests -> ~/Projects/lollypop-cpp -> ~/Projects -> ~/
HOME = HERE.parents[3]
SYNCED = (HOME / "apple theme and design analysis" / "lollypop-extension"
          / "src" / "synced_lyrics.py")


def load_parser():
    spec = importlib.util.spec_from_file_location("synced_lyrics", SYNCED)
    mod = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = mod   # dataclasses look the module up by name
    spec.loader.exec_module(mod)
    return mod.parse_lrc


def expected_for(name: str):
    rows = []
    for line in (FIXTURES / f"{name}.expected").read_text().splitlines():
        if not line.strip():
            continue
        ms, text = line.split("\t", 1)
        rows.append((int(ms), text))
    return rows


def main() -> int:
    if not SYNCED.exists():
        print(f"SKIP synced_lyrics not found at {SYNCED}")
        return 0
    parse_lrc = load_parser()
    failures = 0
    for lrc in sorted(FIXTURES.glob("*.lrc")):
        name = lrc.stem
        want = expected_for(name)
        got = [(line.start_ms, line.text) for line in parse_lrc(lrc.read_text())]
        if got != want:
            failures += 1
            print(f"FAIL {name}: got {got} want {want}")
        else:
            print(f"PASS {name} ({len(want)} lines)")
        if name == "words":
            line = parse_lrc(lrc.read_text())[0]
            starts = [w[0] for w in line.words]
            if starts != [1000, 1500]:
                failures += 1
                print(f"FAIL words timings: {starts} want [1000, 1500]")
            else:
                print("PASS words timings [1000, 1500]")
    print("FAILURES", failures)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
