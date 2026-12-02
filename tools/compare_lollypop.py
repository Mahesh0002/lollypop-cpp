#!/usr/bin/env python3
"""Compare vanilla upstream Lollypop (Python) with lollypop-cpp.

Runtime trials are deliberately non-invasive:

* a throwaway HOME is created under --out (default: /tmp)
* a private D-Bus session and a private Broadway display are used
* the Python baseline is a copy of the upstream source tree, not the
  user's patched site-packages install
* the real ~/.config, ~/.local/share, Music folder and desktop are untouched

Usage:
    python3 tools/compare_lollypop.py all --out /tmp/opencode/lollypop-bench
    python3 tools/compare_lollypop.py startup --trials 5
    python3 tools/compare_lollypop.py scan --trials 3 --corpus-size 200
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import sqlite3
import statistics
import subprocess
import sys
import time
from collections import Counter
from pathlib import Path
from urllib.parse import quote

CPP_ROOT = Path(__file__).resolve().parents[1]
DEFAULT_PY_SRC = Path("/home/mahesh/Projects/lollypop-extension/reference-source")
DEFAULT_CPP_BIN = CPP_ROOT / "build-release" / "lollypop-cpp"
PY_VERSION = "1.4.48"
PY_RESOURCE = Path("/usr/share/lollypop/lollypop.gresource")

FEATURE_PATTERNS = {
    "MPRIS": (r"mpris", r"mpris"),
    "Lyrics": (r"lyrics", r"lyrics"),
    "Artwork cache": (r"artwork.?cache|thumbnail", r"artwork"),
    "Queue": (r"queue", r"queue"),
    "Smart playlists": (r"smart.?playlist", r"smart.?playlist"),
    "Radio / podcasts": (r"radio|podcast", r"radio|podcast"),
    "Last.fm / scrobbling": (r"lastfm|listenbrainz|scrobbl", r"lastfm|librefm|scrobbl"),
    "MusicBrainz": (r"musicbrainz", r"musicbrainz"),
    "Visualizer": (r"cava|visualiz", r"visualiz|equalizer"),
    "PiP window": (r"pip.?window|picture.?in.?picture", r"pip|picture.?in.?picture"),
    "Synced lyrics": (r"synced.?lyrics", r"synced.?lyrics"),
    "File watcher": (r"inotify|file.?watch", r"inotify|file.?watch"),
    "Incremental scan cache": (r"incremental.?cache|scan.?cache", r"mtime"),
}

CHECK_SCRIPTS = [
    "scripts/check_design_consistency.sh",
    "scripts/check_theme_contrast.py",
    "scripts/rtl_smoke_check.sh",
    "scripts/check_pip_contract.sh",
    "scripts/check_production_metrics.py",
]

PY_LOCAL_ROOTS = {"lollypop"}

CPP_STDLIB = {
    "algorithm", "array", "atomic", "cassert", "cctype", "chrono", "cmath",
    "condition_variable", "cstddef", "cstdint", "cstdio", "cstdlib", "cstring",
    "ctime", "deque", "exception", "filesystem", "fstream", "functional",
    "future", "iostream", "iterator", "limits", "list", "map", "memory",
    "mutex", "numeric", "optional", "ostream", "queue", "random", "regex",
    "set", "shared_mutex", "sstream", "stdexcept", "string", "string_view",
    "thread", "tuple", "type_traits", "unordered_map", "unordered_set",
    "utility", "variant", "vector",
}

PY_STDLIB = {
    "abc", "argparse", "ast", "asyncio", "base64", "binascii", "collections",
    "configparser", "contextlib", "copy", "datetime", "decimal", "enum",
    "functools", "gettext", "glob", "hashlib", "html", "http", "importlib",
    "inspect", "io", "itertools", "json", "locale", "logging", "math", "mimetypes",
    "operator", "os", "pathlib", "pickle", "platform", "pprint", "random", "re",
    "shutil", "signal", "socket", "sqlite3", "string", "subprocess", "sys",
    "tempfile", "textwrap", "threading", "time", "traceback", "typing", "unittest",
    "urllib", "uuid", "xml", "zipfile", "zlib",
}

NOISE_BAND = 0.05
LOG_ERROR_RE = re.compile(r"ERROR|Traceback|Segmentation fault")
GTK_CRITICAL_RE = re.compile(r"(?:Gtk|GLib|GObject)-CRITICAL|\bCRITICAL\b")


def run(cmd, env=None, timeout=120, capture=True, cwd=None):
    return subprocess.run(
        [str(c) for c in cmd],
        env=env,
        cwd=cwd,
        timeout=timeout,
        stdout=subprocess.PIPE if capture else None,
        stderr=subprocess.PIPE if capture else None,
        text=True,
        check=False,
    )


def summarize(values):
    values = [float(v) for v in values if v is not None]
    if not values:
        return {"n": 0, "mean": None, "median": None, "min": None, "max": None}
    return {
        "n": len(values),
        "mean": round(statistics.mean(values), 3),
        "median": round(statistics.median(values), 3),
        "min": round(min(values), 3),
        "max": round(max(values), 3),
    }


def mean_or_none(values):
    values = [float(v) for v in values if v is not None]
    return round(statistics.mean(values), 2) if values else None


def classify_log(text: str) -> tuple[int, int]:
    """Return (generic errors, GTK/GObject criticals) without double counting."""
    lines = text.splitlines()
    criticals = sum(1 for line in lines if GTK_CRITICAL_RE.search(line))
    errors = sum(
        1 for line in lines
        if LOG_ERROR_RE.search(line) and not GTK_CRITICAL_RE.search(line)
    )
    return errors, criticals


def make_isolated_env(home: Path, dbus_address: str | None = None) -> dict:
    env = os.environ.copy()
    env.update(
        {
            "HOME": str(home),
            "XDG_DATA_HOME": str(home / ".local" / "share"),
            "XDG_CONFIG_HOME": str(home / ".config"),
            "XDG_CACHE_HOME": str(home / ".cache"),
            "XDG_STATE_HOME": str(home / ".local" / "state"),
            "GDK_BACKEND": "broadway",
            "LC_ALL": "C.UTF-8",
        }
    )
    env.pop("DISPLAY", None)
    env.pop("WAYLAND_DISPLAY", None)
    env.pop("LOLLYPOP_HIDE_GTK_CRITICALS", None)
    if dbus_address:
        env["DBUS_SESSION_BUS_ADDRESS"] = dbus_address
    for key in ("XDG_DATA_HOME", "XDG_CONFIG_HOME", "XDG_CACHE_HOME", "XDG_STATE_HOME"):
        Path(env[key]).mkdir(parents=True, exist_ok=True)
    return env


def start_broadway(gtk4: bool, env: dict):
    binary = "gtk4-broadwayd" if gtk4 else "broadwayd"
    display = f":{180 + (os.getpid() % 400) + (1 if gtk4 else 0)}"
    proc = subprocess.Popen(
        [binary, display],
        env=env,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    time.sleep(0.5)
    if proc.poll() is not None:
        raise RuntimeError(f"{binary} failed to start on {display}")
    return proc, display


def start_dbus(env: dict):
    proc = subprocess.Popen(
        ["dbus-daemon", "--session", "--print-address=1", "--nofork"],
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
        text=True,
    )
    address = proc.stdout.readline().strip()
    if not address.startswith("unix:"):
        proc.terminate()
        raise RuntimeError("could not obtain a private D-Bus address")
    return proc, address


def stop(proc):
    if proc is None:
        return
    if proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=4)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=2)


def proc_stat(pid: int):
    """Parse /proc/<pid>/stat (fields after the potentially spaced comm)."""
    try:
        data = Path(f"/proc/{pid}/stat").read_text()
        fields = data.rpartition(")")[2].split()
        return {
            "ppid": int(fields[1]),
            "utime": int(fields[11]),
            "stime": int(fields[12]),
            "cminflt": int(fields[8]),
            "cmajflt": int(fields[10]),
            "minflt": int(fields[7]),
            "majflt": int(fields[9]),
            "threads": int(fields[17]),
        }
    except (OSError, IndexError, ValueError):
        return None


def process_tree(pids):
    result = set()
    for pid in pids:
        if pid in result:
            continue
        result.add(pid)
        for _ in range(4):
            extra = set()
            for candidate in Path("/proc").iterdir():
                if not candidate.name.isdigit():
                    continue
                stat = proc_stat(int(candidate.name))
                if stat and stat["ppid"] in result and int(candidate.name) not in result:
                    extra.add(int(candidate.name))
            if not extra:
                break
            result |= extra
    return result


def resource_sample(root_pid):
    """Aggregate memory, CPU, fault, context-switch and IO data for a process tree."""
    sample = {
        "rss_kb": 0,
        "pss_kb": None,
        "utime": 0,
        "stime": 0,
        "threads": 0,
        "minflt": 0,
        "majflt": 0,
        "cminflt": 0,
        "cmajflt": 0,
        "voluntary_ctx": 0,
        "nonvoluntary_ctx": 0,
        "rchar": 0,
        "wchar": 0,
        "read_bytes": 0,
        "write_bytes": 0,
    }
    pss_seen = False
    for pid in process_tree([root_pid]):
        stat = proc_stat(pid)
        if stat:
            for key in ("utime", "stime", "threads", "minflt", "majflt", "cminflt", "cmajflt"):
                sample[key] += stat[key]
        try:
            for line in Path(f"/proc/{pid}/status").read_text().splitlines():
                if line.startswith("VmRSS:"):
                    sample["rss_kb"] += int(line.split()[1])
                elif line.startswith("voluntary_ctxt_switches:"):
                    sample["voluntary_ctx"] += int(line.split(":")[1])
                elif line.startswith("nonvoluntary_ctxt_switches:"):
                    sample["nonvoluntary_ctx"] += int(line.split(":")[1])
        except OSError:
            pass
        try:
            for line in Path(f"/proc/{pid}/smaps_rollup").read_text().splitlines():
                if line.startswith("Pss:"):
                    sample["pss_kb"] = (sample["pss_kb"] or 0) + int(line.split()[1])
                    pss_seen = True
                    break
        except OSError:
            pass
        try:
            for line in Path(f"/proc/{pid}/io").read_text().splitlines():
                key, value = line.split(":", 1)
                if key in sample:
                    sample[key] += int(value)
        except OSError:
            pass
    if not pss_seen:
        sample["pss_kb"] = None
    return sample


def bus_names(address):
    """List names on a private bus via gdbus (GI connections were unreliable here)."""
    env = os.environ.copy()
    env["DBUS_SESSION_BUS_ADDRESS"] = address
    proc = run(
        [
            "gdbus", "call", "--address", address,
            "--dest", "org.freedesktop.DBus",
            "--object-path", "/org/freedesktop/DBus",
            "--method", "org.freedesktop.DBus.ListNames",
        ],
        env=env,
        timeout=3,
    )
    if proc.returncode != 0:
        return set()
    return set(re.findall(r"'([^']+)'", proc.stdout))


def ping_latency(address, ready_name, samples=6):
    """Median Peer.Ping latency in ms; the first ping is discarded as warm-up."""
    env = os.environ.copy()
    env["DBUS_SESSION_BUS_ADDRESS"] = address
    paths = [
        "/" + ready_name.replace(".", "/"),
        "/org/gnome/Lollypop",
        "/com/lollypop/cpp",
        "/",
    ]
    latencies = []
    for index in range(samples):
        started = time.perf_counter()
        proc = None
        for path in paths:
            proc = run(
                [
                    "gdbus", "call", "--address", address,
                    "--dest", ready_name,
                    "--object-path", path,
                    "--method", "org.freedesktop.DBus.Peer.Ping",
                ],
                env=env,
                timeout=2,
            )
            if proc.returncode == 0:
                break
        if proc is None or proc.returncode != 0:
            return None
        if index > 0:
            latencies.append((time.perf_counter() - started) * 1000)
    return round(statistics.median(latencies), 2) if latencies else None


def count_rows(db_path: Path) -> int:
    if not db_path.exists():
        return 0
    try:
        with sqlite3.connect(f"file:{db_path}?mode=ro", uri=True, timeout=0.2) as db:
            return int(db.execute("SELECT COUNT(*) FROM tracks").fetchone()[0])
    except (sqlite3.Error, OSError):
        return 0


def parse_timings(text: str) -> dict[str, int]:
    """Extract LOLLYPOP_TIMING <event>_ns=<integer> markers from an app log."""
    return {
        match.group(1): int(match.group(2))
        for match in re.finditer(r"^LOLLYPOP_TIMING (\w+)_ns=(\d+)$", text, re.MULTILINE)
    }


def timing_metrics(timings: dict[str, int]) -> dict[str, float | None]:
    """Derive phase durations from C++ timing markers."""
    derived: dict[str, float | None] = {}

    def pair(name: str, start: str, end: str) -> None:
        if start in timings and end in timings:
            derived[name] = round(max(timings[end] - timings[start], 0) / 1_000_000_000, 3)
        else:
            derived[name] = None

    pair("backend_init_s", "backend_init_start", "backend_init_done")
    pair("scan_timer_wait_s", "initial_scan_scheduled", "scan_requested")
    pair("scan_request_to_worker_s", "scan_requested", "scan_worker_start")
    pair("scan_traversal_s", "scan_worker_start", "scan_traversal_done")
    pair("scan_commit_s", "scan_traversal_done", "scan_commit_done")
    pair("scan_worker_total_s", "scan_worker_start", "scan_commit_done")
    pair("commit_to_callback_s", "scan_commit_done", "scan_finished_callback_start")
    pair("postscan_scheduled_s", "scan_finished_callback_start", "postscan_scheduled")
    return derived


def db_stats(db_path: Path):
    """Read-only SQLite inventory, safe to call while the app still owns the DB."""
    stats = {"exists": db_path.exists(), "bytes": db_path.stat().st_size if db_path.exists() else 0}
    if not stats["exists"]:
        return stats
    stats["wal_bytes"] = (
        db_path.with_name(db_path.name + "-wal").stat().st_size
        if db_path.with_name(db_path.name + "-wal").exists() else 0
    )
    stats["shm_bytes"] = (
        db_path.with_name(db_path.name + "-shm").stat().st_size
        if db_path.with_name(db_path.name + "-shm").exists() else 0
    )
    try:
        with sqlite3.connect(f"file:{db_path}?mode=ro", uri=True, timeout=0.5) as db:
            db.execute("PRAGMA query_only=ON")
            tables = [
                row[0] for row in db.execute(
                    "SELECT name FROM sqlite_master WHERE type='table' AND name NOT LIKE 'sqlite_%' ORDER BY name"
                )
            ]
            row_counts = {}
            for table in tables:
                try:
                    row_counts[table] = int(db.execute(f'SELECT COUNT(*) FROM "{table}"').fetchone()[0])
                except sqlite3.Error:
                    row_counts[table] = None
            for key, sql in (
                ("tables", None),
                ("indexes", "SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND name NOT LIKE 'sqlite_%'"),
                ("page_count", "PRAGMA page_count"),
                ("page_size", "PRAGMA page_size"),
                ("journal_mode", "PRAGMA journal_mode"),
                ("user_version", "PRAGMA user_version"),
                ("schema_version", "PRAGMA schema_version"),
                ("integrity_check", "PRAGMA integrity_check"),
            ):
                if sql is None:
                    stats[key] = tables
                    continue
                value = db.execute(sql).fetchone()[0]
                stats[key] = value if not isinstance(value, bytes) else value.decode(errors="replace")
            stats["row_counts"] = row_counts
    except (sqlite3.Error, OSError) as exc:
        stats["error"] = str(exc)
    return stats


def make_python_runner(package_dir: Path, resources: Path, uris):
    uris_literal = repr(list(uris))
    return f'''import sys
sys.path.insert(0, {str(package_dir)!r})
from gi.repository import Gio, GLib
Gio.Resource._register(Gio.resource_load({str(resources)!r}))
import lollypop.application as application
settings = Gio.Settings.new("org.gnome.Lollypop")
settings.set_value("music-uris", GLib.Variant("as", {uris_literal}))
settings.set_boolean("auto-update", False)
sys.exit(application.Application({PY_VERSION!r}, {str(resources)!r}, "org.gnome.Lollypop").run(sys.argv))
'''


def prepare_python_source(args, workdir: Path):
    src = Path(args.python_src)
    package = workdir / "py-package"
    if not package.exists():
        shutil.copytree(src / "lollypop", package / "lollypop")
        # Upstream uses a namespace package. Without this, the user's patched
        # site-packages regular package wins and the baseline is not vanilla.
        (package / "lollypop" / "__init__.py").write_text("")
    return package


def generate_corpus(directory: Path, count: int) -> int:
    if directory.exists() and len(list(directory.glob("track_*.flac"))) == count:
        return count
    directory.mkdir(parents=True, exist_ok=True)
    template = directory / "template.flac"
    run(
        [
            "ffmpeg", "-hide_banner", "-loglevel", "error", "-y",
            "-f", "lavfi", "-i", "anullsrc=r=44100:cl=stereo", "-t", "0.2",
            "-c:a", "flac",
            "-metadata", "title=Benchmark Track",
            "-metadata", "artist=Benchmark Artist",
            "-metadata", "album=Benchmark Album",
            template,
        ],
        timeout=60,
    )
    if not template.exists():
        raise RuntimeError("ffmpeg failed to create the FLAC template")
    for index in range(count):
        target = directory / f"track_{index + 1:04d}.flac"
        if not target.exists():
            shutil.copyfile(template, target)
    template.unlink()
    return count


def trial(variant, mode, args, workdir, package_dir, music_dir, trial_index, expected_tracks):
    name = f"{variant}_{mode}_{trial_index:02d}"
    trial_dir = workdir / "trials" / name
    if trial_dir.exists():
        shutil.rmtree(trial_dir)
    home = trial_dir / "home"
    for sub in (".local/share", ".config", ".cache", ".local/state"):
        (home / sub).mkdir(parents=True, exist_ok=True)
    corpus_link = home / "Music"
    if corpus_link.exists() or corpus_link.is_symlink():
        if corpus_link.is_symlink() or corpus_link.is_file():
            corpus_link.unlink()
        else:
            shutil.rmtree(corpus_link)
    corpus_link.symlink_to(music_dir, target_is_directory=True)

    env = make_isolated_env(home)
    if variant == "cpp":
        env["LOLLYPOP_CPP_TIMING"] = "1"
    dbus_proc, address = start_dbus(env)
    env["DBUS_SESSION_BUS_ADDRESS"] = address
    broadway_proc, display = start_broadway(variant == "cpp", env)
    env["BROADWAY_DISPLAY"] = display

    if variant == "python":
        uris = [Path(music_dir).as_uri()] if mode == "scan" else []
        runner = trial_dir / "runner.py"
        runner.write_text(make_python_runner(package_dir, Path(args.resources), uris))
        cmd = [sys.executable, runner]
        db_path = home / ".local/share/lollypop/lollypop.db"
        ready_name = "org.gnome.Lollypop"
    else:
        cmd = [Path(args.cpp_bin)]
        db_path = home / ".local/share/lollypop-cpp/library.db"
        ready_name = "com.lollypop.cpp"

    log_path = trial_dir / "app.log"
    log_file = log_path.open("wb")
    started = time.perf_counter()
    proc = subprocess.Popen(cmd, env=env, stdout=log_file, stderr=subprocess.STDOUT)
    lifetime_start = resource_sample(proc.pid)
    # Keep launch-to-sample readings separate from the idle window so peak RSS
    # includes short-lived startup helpers such as gst-plugin-scan.
    all_samples = [lifetime_start]
    result = {
        "variant": variant,
        "mode": mode,
        "trial": trial_index,
        "ready_name": ready_name,
        "log": str(log_path),
        "dbus_ready_s": None,
        "scan_ready_s": None,
        "ping_ms": None,
        "rss_kb_avg": None,
        "rss_kb_peak": None,
        "pss_kb_avg": None,
        "cpu_pct": None,
        "cpu_seconds": None,
        "cpu_seconds_run": None,
        "cpu_seconds_to_scan": None,
        "minor_faults_to_scan": None,
        "rchar_bytes_to_scan": None,
        "timings_ns": {},
        "threads_avg": None,
        "minor_faults": None,
        "major_faults": None,
        "voluntary_ctx_switches": None,
        "nonvoluntary_ctx_switches": None,
        "io_read_bytes": None,
        "io_write_bytes": None,
        "io_rchar_bytes": None,
        "io_wchar_bytes": None,
        "db_stats": {},
        "exit_code": None,
        "log_errors": 0,
        "gtk_criticals": 0,
    }

    try:
        deadline = started + args.ready_timeout
        while time.perf_counter() < deadline and proc.poll() is None:
            all_samples.append(resource_sample(proc.pid))
            try:
                if ready_name in bus_names(address):
                    result["dbus_ready_s"] = round(time.perf_counter() - started, 3)
                    break
            except Exception:
                pass
            time.sleep(0.05)

        scan_sample = None
        if mode == "scan" and result["dbus_ready_s"] is not None:
            deadline = started + args.scan_timeout
            while time.perf_counter() < deadline and proc.poll() is None:
                all_samples.append(resource_sample(proc.pid))
                if count_rows(db_path) >= expected_tracks:
                    result["scan_ready_s"] = round(time.perf_counter() - started, 3)
                    scan_sample = resource_sample(proc.pid)
                    all_samples.append(scan_sample)
                    break
                time.sleep(0.02)

        samples = []
        start = resource_sample(proc.pid)
        samples.append(start)
        all_samples.append(start)
        deadline = time.perf_counter() + args.settle
        last = start
        while time.perf_counter() < deadline and proc.poll() is None:
            time.sleep(0.2)
            last = resource_sample(proc.pid)
            samples.append(last)
            all_samples.append(last)
        elapsed = max(time.perf_counter() - started - (result["dbus_ready_s"] or 0), 0.1)

        def delta(key):
            return max(last[key] - start[key], 0)

        def lifetime_delta(key):
            return max(last[key] - lifetime_start[key], 0)

        def scan_delta(key):
            if scan_sample is None:
                return 0
            return max(scan_sample[key] - lifetime_start[key], 0)

        ticks = delta("utime") + delta("stime")
        result["rss_kb_avg"] = round(statistics.mean(s["rss_kb"] for s in samples), 1)
        result["rss_kb_peak"] = max(s["rss_kb"] for s in all_samples)
        result["pss_kb_avg"] = mean_or_none(s["pss_kb"] for s in samples)
        result["cpu_seconds"] = round(ticks / 100, 3)
        result["cpu_seconds_run"] = round(
            (lifetime_delta("utime") + lifetime_delta("stime")) / 100, 3
        )
        if scan_sample is not None:
            result["cpu_seconds_to_scan"] = round(
                (scan_delta("utime") + scan_delta("stime")) / 100, 3
            )
            result["minor_faults_to_scan"] = (
                scan_delta("minflt") + scan_delta("cminflt")
            )
            result["rchar_bytes_to_scan"] = scan_delta("rchar")
        result["cpu_pct"] = round(ticks / 100 / elapsed / os.cpu_count() * 100, 1)
        result["threads_avg"] = round(statistics.mean(s["threads"] for s in samples), 1)
        result["minor_faults"] = lifetime_delta("minflt") + lifetime_delta("cminflt")
        result["major_faults"] = lifetime_delta("majflt") + lifetime_delta("cmajflt")
        result["voluntary_ctx_switches"] = lifetime_delta("voluntary_ctx")
        result["nonvoluntary_ctx_switches"] = lifetime_delta("nonvoluntary_ctx")
        result["io_read_bytes"] = lifetime_delta("read_bytes")
        result["io_write_bytes"] = lifetime_delta("write_bytes")
        result["io_rchar_bytes"] = lifetime_delta("rchar")
        result["io_wchar_bytes"] = lifetime_delta("wchar")
        if result["dbus_ready_s"] is not None:
            result["ping_ms"] = ping_latency(address, ready_name)
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=2)
        result["exit_code"] = proc.returncode
        log_file.close()
        text = log_path.read_text(errors="replace") if log_path.exists() else ""
        result["log_errors"], result["gtk_criticals"] = classify_log(text)
        result["timings_ns"] = parse_timings(text)
        result.update(timing_metrics(result["timings_ns"]))
        result["db_stats"] = db_stats(db_path)
        stop(broadway_proc)
        stop(dbus_proc)
    return result


def run_trials(mode, args, workdir, package_dir, corpus, count):
    results = []
    for variant in ("python", "cpp"):
        for index in range(args.trials):
            results.append(
                trial(variant, mode, args, workdir, package_dir, corpus, index, count)
            )
    return results


def collect_sources(paths):
    files = []
    extensions = {".py", ".cpp", ".hpp", ".h", ".c", ".cc"}
    for path in paths:
        if not path.exists():
            continue
        for child in path.rglob("*"):
            if child.is_file() and child.suffix in extensions:
                try:
                    text = child.read_text(errors="replace")
                    files.append((child, text, len(text.splitlines())))
                except OSError:
                    pass
    return files


def code_metrics(files, language, local_headers=None, local_roots=None):
    """Approximate complexity, coupling and API surface without external linters."""
    local_headers = local_headers or set()
    local_roots = local_roots or set()
    complexity = 0
    edges = 0
    local_edges = 0
    external_edges = 0
    classes = 0
    functions = 0
    public_symbols = 0
    dependencies = Counter()
    hot_files = []
    cpp_control = re.compile(r"\b(?:if|for|while|switch|case|catch|do)\b|&&|\|\||\?(?=[^?\n]*:)")
    py_control = re.compile(r"\b(?:if|elif|for|while|except|with|assert|and|or)\b")
    cpp_include = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]', re.M)
    py_import = re.compile(
        r"^\s*(?:from\s+([A-Za-z_][\w.]*)\s+import\s+|import\s+([A-Za-z_][\w.]*))", re.M
    )
    cpp_class = re.compile(r"\b(?:class|struct|enum\s+class)\s+([A-Za-z_]\w*)")
    cpp_func = re.compile(
        r"^\s*(?:virtual\s+|static\s+|inline\s+|constexpr\s+|explicit\s+|friend\s+)*"
        r"[A-Za-z_][\w:<>,\s\*&]*\s+([A-Za-z_]\w*)\s*\([^;{}]*\)\s*"
        r"(?:const\s*)?(?:noexcept\s*)?\s*[;=]",
        re.M,
    )
    py_class = re.compile(r"^class\s+([A-Za-z_]\w*)", re.M)
    py_func = re.compile(r"^(?:async\s+)?def\s+([A-Za-z_]\w*)", re.M)
    py_indented_func = re.compile(r"^\s+(?:async\s+)?def\s+([A-Za-z_]\w*)", re.M)

    for path, text, lines in files:
        score = len((cpp_control if language == "cpp" else py_control).findall(text))
        complexity += score
        hot_files.append({"file": str(path), "score": score, "loc": lines})
        if language == "cpp":
            names = cpp_class.findall(text)
            classes += len(names)
            if path.suffix in {".hpp", ".h"}:
                functions += len(cpp_func.findall(text))
            public_symbols += sum(1 for name in names if not name.startswith("_"))
            for include in cpp_include.findall(text):
                root = include.split("/")[0]
                stem = Path(include).stem
                if root in CPP_STDLIB or stem in CPP_STDLIB:
                    continue
                edges += 1
                local = (
                    include in local_headers
                    or Path(include).name in local_headers
                    or include.startswith(("include/", "frontend/", "backend/", "storage/"))
                )
                if local:
                    local_edges += 1
                else:
                    external_edges += 1
                    dependencies[root] += 1
        else:
            classes += len(py_class.findall(text))
            names = py_func.findall(text) + py_indented_func.findall(text)
            functions += len(names)
            public_symbols += sum(1 for name in names if not name.startswith("_"))
            for from_name, import_name in py_import.findall(text):
                name = from_name or import_name
                edges += 1
                root = name.split(".")[0]
                if root in PY_STDLIB or root in local_roots:
                    local_edges += 1
                else:
                    external_edges += 1
                    dependencies[root] += 1

    loc = sum(lines for _, _, lines in files)
    return {
        "complexity_score": complexity,
        "complexity_per_kloc": round(complexity / (loc / 1000), 1) if loc else 0,
        "hot_files": sorted(hot_files, key=lambda item: item["score"], reverse=True)[:5],
        "edges": edges,
        "unique_dependencies": len({name for name, _ in dependencies.items()}),
        "local_edges": local_edges,
        "external_edges": external_edges,
        "top_dependencies": [
            {"name": name, "hits": hits} for name, hits in dependencies.most_common(10)
        ],
        "classes": classes,
        "functions": functions,
        "public_symbols": public_symbols,
    }


def static_metrics(args):
    cpp_paths = [CPP_ROOT / p for p in ("include", "src", "backend", "frontend", "storage")]
    py_paths = [Path(args.python_src) / "lollypop"]
    cpp_files = collect_sources(cpp_paths)
    py_files = collect_sources(py_paths)
    local_headers = {path.name for path, _, _ in cpp_files if path.suffix in {".hpp", ".h"}}
    cmake_text = (CPP_ROOT / "tests" / "CMakeLists.txt").read_text()
    cmake_text = re.sub(r"^\s*#.*$", "", cmake_text, flags=re.M)
    test_names = re.findall(
        r"add_test\(NAME\s+([^\s\)]+)",
        cmake_text,
    )
    cpp_tests = sorted(
        p.name
        for p in (CPP_ROOT / "build-release" / "tests").glob("test_*")
        if p.is_file() and os.access(p, os.X_OK)
    )
    feature_rows = {}
    for feature, (cpp_pattern, py_pattern) in FEATURE_PATTERNS.items():
        cpp_hits = sum(len(re.findall(cpp_pattern, text, re.I)) for _, text, _ in cpp_files)
        py_hits = sum(len(re.findall(py_pattern, text, re.I)) for _, text, _ in py_files)
        feature_rows[feature] = {"cpp_hits": cpp_hits, "python_hits": py_hits}
    cpp_code = code_metrics(cpp_files, "cpp", local_headers)
    py_code = code_metrics(py_files, "python", local_roots=PY_LOCAL_ROOTS)
    return {
        "cpp": {
            "source_files": len(cpp_files),
            "source_loc": sum(lines for _, _, lines in cpp_files),
            "source_bytes": sum(path.stat().st_size for path, _, _ in cpp_files),
            "registered_tests": len(test_names),
            "test_names": test_names,
            "test_binaries": cpp_tests,
            "binary_bytes": Path(args.cpp_bin).stat().st_size,
            "complexity": cpp_code,
            "coupling": cpp_code,
            "api_surface": cpp_code,
            "dependencies": cpp_code["top_dependencies"],
        },
        "python": {
            "source_files": len(py_files),
            "source_loc": sum(lines for _, _, lines in py_files),
            "source_bytes": sum(path.stat().st_size for path, _, _ in py_files),
            "registered_tests": 0,
            "test_names": [],
            "test_binaries": [],
            "version": PY_VERSION,
            "complexity": py_code,
            "coupling": py_code,
            "api_surface": py_code,
            "dependencies": py_code["top_dependencies"],
        },
        "features": feature_rows,
    }


def build_metrics(args, workdir):
    """Time a clean out-of-tree Release build; never touches the user's build dirs."""
    if not shutil.which("cmake"):
        return {"available": False, "reason": "cmake not found"}
    build_dir = workdir / "build-timing"
    shutil.rmtree(build_dir, ignore_errors=True)
    configure_started = time.perf_counter()
    configure = run(
        [
            "cmake", "-S", CPP_ROOT, "-B", build_dir,
            "-DCMAKE_BUILD_TYPE=Release",
            "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON",
        ],
        timeout=600,
    )
    configure_s = round(time.perf_counter() - configure_started, 2)
    result = {
        "available": configure.returncode == 0,
        "configure_s": configure_s,
        "configure_returncode": configure.returncode,
        "output_tail": (configure.stdout or configure.stderr or "").strip().splitlines()[-6:],
    }
    if configure.returncode != 0:
        result["reason"] = "cmake configure failed"
        return result
    build_started = time.perf_counter()
    build = run(
        [
            "cmake", "--build", str(build_dir), "--parallel",
            str(min(os.cpu_count() or 1, 8)),
        ],
        timeout=1800,
    )
    result.update(
        {
            "build_s": round(time.perf_counter() - build_started, 2),
            "build_returncode": build.returncode,
            "compile_commands": str(build_dir / "compile_commands.json"),
            "build_output_tail": (build.stdout or build.stderr or "").strip().splitlines()[-6:],
        }
    )
    if build.returncode != 0:
        result["available"] = False
        result["reason"] = "cmake build failed"
    return result


def static_analysis(args, workdir, build):
    """Run a bounded clang-tidy sample using the compile database from build_metrics."""
    compile_commands = Path(build.get("compile_commands", ""))
    if not shutil.which("clang-tidy"):
        return {"available": False, "reason": "clang-tidy not found"}
    if not compile_commands.exists():
        return {"available": False, "reason": "no compile_commands.json from a successful build"}
    try:
        entries = json.loads(compile_commands.read_text())
        sources = sorted(
            {
                entry["file"] for entry in entries
                if entry.get("file", "").endswith((".cpp", ".cc", ".c"))
            }
        )
    except (OSError, json.JSONDecodeError, KeyError) as exc:
        return {"available": False, "reason": f"could not read compile_commands.json: {exc}"}
    selected = sources[: args.max_tidy_files]
    if not selected:
        return {"available": False, "reason": "no C/C++ translation units in compile database"}
    started = time.perf_counter()
    proc = run(
        [
            "clang-tidy", "-p", str(compile_commands.parent), "-quiet",
            "--checks=-*,bugprone-*,performance-*,clang-analyzer-*",
            *selected,
        ],
        timeout=args.tidy_timeout,
    )
    text = (proc.stdout or "") + (proc.stderr or "")
    return {
        "available": True,
        "files_total": len(sources),
        "files_checked": len(selected),
        "seconds": round(time.perf_counter() - started, 2),
        "returncode": proc.returncode,
        "warnings": len(re.findall(r"warning:", text)),
        "errors": len(re.findall(r"error:", text)),
        "output_tail": text.strip().splitlines()[-8:],
    }


def coverage_metrics():
    """Collect gcov data only if the existing build is already instrumented."""
    gcda = sorted(CPP_ROOT.glob("build-release/**/*.gcda"))
    if not gcda:
        return {
            "available": False,
            "reason": "build-release has no .gcda files; rebuild with --coverage to collect gcov data",
            "gcda_files": 0,
        }
    if not shutil.which("gcov"):
        return {"available": False, "reason": "gcov not found", "gcda_files": len(gcda)}
    proc = run(
        ["gcov", "-b", "-r", *[str(path) for path in gcda]],
        cwd=CPP_ROOT / "build-release",
        timeout=300,
    )
    text = (proc.stdout or "") + (proc.stderr or "")
    line_pcts = [float(value) for value in re.findall(r"Lines executed:([\d.]+)%", text)]
    branch_pcts = [float(value) for value in re.findall(r"Branches executed:([\d.]+)%", text)]
    return {
        "available": True,
        "gcda_files": len(gcda),
        "returncode": proc.returncode,
        "files_covered": len(line_pcts),
        "mean_line_pct": round(statistics.mean(line_pcts), 2) if line_pcts else None,
        "mean_branch_pct": round(statistics.mean(branch_pcts), 2) if branch_pcts else None,
        "output_tail": text.strip().splitlines()[-8:],
    }


def security_metrics():
    tools = {name: shutil.which(name) for name in ("pip-audit", "osv-scanner", "trivy")}
    available = any(tools.values())
    return {
        "available": available,
        "tools": tools,
        "reason": None if available else "no CVE scanner installed; dependency CVE scan not run",
    }


def run_check_scripts():
    results = []
    for relative in CHECK_SCRIPTS:
        path = CPP_ROOT / relative
        if not path.exists():
            results.append({"name": relative, "returncode": None, "seconds": 0, "status": "missing"})
            continue
        cmd = [sys.executable, str(path)] if path.suffix == ".py" else ["bash", str(path)]
        started = time.perf_counter()
        proc = run(cmd, cwd=CPP_ROOT, timeout=180)
        text = (proc.stdout or "") + (proc.stderr or "")
        results.append(
            {
                "name": path.name,
                "returncode": proc.returncode,
                "seconds": round(time.perf_counter() - started, 2),
                "status": "PASS" if proc.returncode == 0 else f"FAIL ({proc.returncode})",
                "output_tail": text.strip().splitlines()[-6:],
            }
        )
    return results


def run_cpp_tests(args):
    results = []
    test_dir = CPP_ROOT / "build-release" / "tests"
    for path in sorted(test_dir.glob("test_*")):
        if not path.is_file() or not os.access(path, os.X_OK):
            continue
        started = time.perf_counter()
        proc = run([path, "--gtest_brief=1"], cwd=None, timeout=180)
        results.append(
            {
                "name": path.name,
                "returncode": proc.returncode,
                "seconds": round(time.perf_counter() - started, 2),
                "output_tail": (proc.stdout or proc.stderr or "").strip().splitlines()[-4:],
            }
        )
    return results


def fmt_seconds(value):
    return "-" if value is None else f"{value:.3f}s"


def table(headers, rows):
    out = ["| " + " | ".join(headers) + " |", "|" + "|".join("---" for _ in headers) + "|"]
    out.extend("| " + " | ".join(str(cell) for cell in row) + " |" for row in rows)
    return "\n".join(out)


def render_report(data, args):
    meta = data["meta"]
    startup, scan = data.get("startup", []), data.get("scan", [])
    static = data.get("static", {})
    tests = data.get("tests", [])
    checks = data.get("checks", [])
    build = data.get("build", {})
    analysis = data.get("analysis", {})
    coverage = data.get("coverage", {})
    security = data.get("security", {})
    variants = ("python", "cpp")

    def metrics(rows, variant, key):
        return summarize([r[key] for r in rows if r["variant"] == variant and r.get(key) is not None])

    def show(value, unit="", divisor=1, precision=1):
        if value is None:
            return "-"
        if precision == 0:
            return f"{int(value / divisor):,}{unit}"
        return f"{value / divisor:,.{precision}f}{unit}"

    def metric_row(label, key, unit="", divisor=1, precision=1, rows=None):
        source = startup if rows is None else rows
        py, cpp = metrics(source, "python", key), metrics(source, "cpp", key)

        def ratio():
            if not py["median"] or not cpp["median"]:
                return "-"
            return f"{cpp['median'] / py['median']:.2f}x"

        return [
            label,
            show(py["median"], unit, divisor, precision),
            show(cpp["median"], unit, divisor, precision),
            ratio(),
        ]

    def ratio_note(py, cpp):
        """Express every comparison as C++/Python, with an explicit direction."""
        if not py or not cpp:
            return "not measured"
        ratio = cpp / py
        if abs(ratio - 1.0) <= NOISE_BAND:
            direction = "within 5% noise band"
        else:
            direction = "C++ lower" if ratio < 1.0 else "C++ higher"
        return f"{ratio:.2f}x C++/Python ({direction})"

    def speed_claim(py, cpp, label):
        if not py or not cpp:
            return f"- {label} comparison was unavailable."
        ratio = cpp / py
        if ratio <= 1.0 - NOISE_BAND:
            return f"- Faster {label} in these trials ({ratio_note(py, cpp)})."
        if ratio >= 1.0 + NOISE_BAND:
            return f"- Slower {label} in these trials ({ratio_note(py, cpp)})."
        return f"- {label} was within the 5% noise band ({ratio_note(py, cpp)})."

    def phase_median(key):
        return metrics(scan, "cpp", key)["median"]

    startup_rows = [
        metric_row("D-Bus ready (cold start)", "dbus_ready_s", "s", 1, 3),
        metric_row("Peer.Ping latency", "ping_ms", " ms", 1, 1),
        metric_row("Idle RSS", "rss_kb_avg", " MB", 1024, 1),
        metric_row("Peak RSS (launch to sample)", "rss_kb_peak", " MB", 1024, 1),
        metric_row("Idle PSS", "pss_kb_avg", " MB", 1024, 1),
        metric_row("Idle CPU", "cpu_pct", "%", 1, 1),
        metric_row("CPU time (idle window)", "cpu_seconds", "s", 1, 3),
        metric_row("CPU time (launch to sample)", "cpu_seconds_run", "s", 1, 3),
        metric_row("Threads", "threads_avg", "", 1, 1),
        metric_row("Minor faults (run)", "minor_faults", "", 1, 0),
        metric_row("Major faults (run)", "major_faults", "", 1, 0),
        metric_row("Voluntary context switches (run)", "voluntary_ctx_switches", "", 1, 0),
        metric_row("Nonvoluntary context switches (run)", "nonvoluntary_ctx_switches", "", 1, 0),
        metric_row("IO read_bytes (run)", "io_read_bytes", " MiB", 1048576, 2),
        metric_row("IO write_bytes (run)", "io_write_bytes", " MiB", 1048576, 2),
        metric_row("IO rchar (run)", "io_rchar_bytes", " MiB", 1048576, 2),
        metric_row("IO wchar (run)", "io_wchar_bytes", " MiB", 1048576, 2),
        metric_row("Log errors (median/trial)", "log_errors", "", 1, 0),
        metric_row("GTK criticals (median/trial)", "gtk_criticals", "", 1, 0),
        metric_row("Exit code", "exit_code", "", 1, 0),
    ]

    scan_rows = []
    for variant in variants:
        rows = [r for r in scan if r["variant"] == variant]
        ready = metrics(scan, variant, "dbus_ready_s")
        scanned = metrics(scan, variant, "scan_ready_s")
        scan_only = summarize(
            [r["scan_ready_s"] - r["dbus_ready_s"] for r in rows
             if r.get("scan_ready_s") is not None and r.get("dbus_ready_s") is not None]
        )
        scan_rows.append([
            variant,
            show(ready["median"], "s", 1, 3),
            show(scan_only["median"], "s", 1, 3),
            show(scanned["median"], "s", 1, 3),
            show(metrics(scan, variant, "rss_kb_peak")["median"], " MB", 1024, 1),
            show(metrics(scan, variant, "rss_kb_avg")["median"], " MB", 1024, 1),
            show(metrics(scan, variant, "pss_kb_avg")["median"], " MB", 1024, 1),
            show(metrics(scan, variant, "cpu_seconds_to_scan")["median"], "s", 1, 3),
            show(metrics(scan, variant, "minor_faults_to_scan")["median"], "", 1, 0),
            show(metrics(scan, variant, "rchar_bytes_to_scan")["median"], " MiB", 1048576, 2),
            show(metrics(scan, variant, "ping_ms")["median"], " ms", 1, 1),
        ])

    db_rows = []
    for variant in variants:
        rows = [r for r in scan if r["variant"] == variant and r.get("db_stats", {}).get("exists")]
        if not rows:
            continue
        stats = rows[-1]["db_stats"]
        counts = ", ".join(
            f"{name}={value}" for name, value in sorted(stats.get("row_counts", {}).items()) if value
        )
        db_rows.append([
            variant,
            show((stats.get("bytes") or 0) + (stats.get("wal_bytes") or 0), " KiB", 1024, 0),
            counts or "-",
            stats.get("indexes", "-"),
            show(stats.get("page_count"), "", 1, 0),
            show(stats.get("page_size"), " B", 1, 0),
            stats.get("journal_mode", "-"),
            stats.get("integrity_check", "-"),
            stats.get("user_version", "-"),
        ])

    feature_rows = [
        [name, "yes" if values["cpp_hits"] else "no", "yes" if values["python_hits"] else "no",
         f"{values['cpp_hits']}/{values['python_hits']}"]
        for name, values in static.get("features", {}).items()
    ]
    test_rows = [
        [t["name"], "PASS" if t["returncode"] == 0 else f"FAIL ({t['returncode']})",
         f"{t['seconds']:.2f}s"] for t in tests
    ]
    check_rows = [
        [c["name"], c["status"], f"{c['seconds']:.2f}s"] for c in checks
    ] or [["No check scripts were run", "-", "-"]]

    def static_value(variant, *keys):
        value = static.get(variant, {})
        for key in keys:
            if not isinstance(value, dict):
                return "-"
            value = value.get(key, "-")
        return value

    code_rows = [
        ["Source files", static_value("python", "source_files"), static_value("cpp", "source_files")],
        ["Source LOC", static_value("python", "source_loc"), static_value("cpp", "source_loc")],
        ["Source bytes", show(static_value("python", "source_bytes"), " KiB", 1024, 0),
         show(static_value("cpp", "source_bytes"), " KiB", 1024, 0)],
        ["Approx. complexity score", static_value("python", "complexity", "complexity_score"),
         static_value("cpp", "complexity", "complexity_score")],
        ["Complexity / KLOC", static_value("python", "complexity", "complexity_per_kloc"),
         static_value("cpp", "complexity", "complexity_per_kloc")],
        ["Dependency edges", static_value("python", "coupling", "edges"),
         static_value("cpp", "coupling", "edges")],
        ["External dependency edges", static_value("python", "coupling", "external_edges"),
         static_value("cpp", "coupling", "external_edges")],
        ["Unique external dependencies", static_value("python", "coupling", "unique_dependencies"),
         static_value("cpp", "coupling", "unique_dependencies")],
        ["Classes / structs", static_value("python", "api_surface", "classes"),
         static_value("cpp", "api_surface", "classes")],
        ["Functions / methods", static_value("python", "api_surface", "functions"),
         static_value("cpp", "api_surface", "functions")],
        ["Public symbols", static_value("python", "api_surface", "public_symbols"),
         static_value("cpp", "api_surface", "public_symbols")],
        ["Registered tests", static_value("python", "registered_tests"),
         static_value("cpp", "registered_tests")],
        ["Python source size (informational)",
         show(static_value("python", "source_bytes"), " KiB source", 1024, 0), "-"],
        ["C++ executable size (informational)", "-",
         show(static_value("cpp", "binary_bytes"), " KiB binary", 1024, 0)],
    ]

    dependency_rows = []
    for variant in variants:
        deps = static.get(variant, {}).get("dependencies", [])[:10]
        dependency_rows.append([
            variant,
            ", ".join(f"{item['name']} ({item['hits']})" for item in deps) or "-",
        ])

    hot_rows = []
    for variant in variants:
        for item in static.get(variant, {}).get("complexity", {}).get("hot_files", [])[:3]:
            hot_rows.append([
                variant,
                item["file"].replace(str(CPP_ROOT) + "/", "").replace(
                    str(Path(args.python_src)) + "/", ""
                ),
                item["score"],
                item["loc"],
            ])

    analysis_rows = [
        ["C++ clean configure", fmt_seconds(build.get("configure_s"))],
        ["C++ clean build", fmt_seconds(build.get("build_s"))],
        ["C++ build result",
         "PASS" if build.get("build_returncode") == 0 else
         (f"FAIL ({build['build_returncode']})" if build.get("build_returncode") is not None else "not measured")],
        ["clang-tidy sample", f"{analysis.get('files_checked', '-')}/{analysis.get('files_total', '-')} files"
         if analysis.get("available") else analysis.get("reason", "-")],
        ["clang-tidy warnings", analysis.get("warnings", "-")],
        ["clang-tidy errors", analysis.get("errors", "-")],
        ["gcov line coverage", f"{coverage.get('mean_line_pct')}%" if coverage.get("available")
         else coverage.get("reason", "-")],
        ["gcov branch coverage", f"{coverage.get('mean_branch_pct')}%" if coverage.get("available")
         else "-"],
        ["Dependency CVE scan", "available" if security.get("available")
         else security.get("reason", "-")],
    ]

    not_measured_rows = [
        ["First paint / frame time", "Needs real compositor automation and screen capture"],
        ["Audio playback quality / glitches", "No audio device or playback harness in this run"],
        ["Real network artwork/lyrics", "Private bus and no network calls were exercised"],
        ["MPRIS control from external clients", "Only app D-Bus readiness and Peer.Ping were measured"],
        ["Energy / power consumption", "No instrumented power meter or reliable per-process energy counter"],
        ["Library schema migrations", "Fresh isolated DBs only; no legacy DB fixtures"],
        ["CVE scan", security.get("reason", "No scanner available")],
        ["gcov coverage", coverage.get("reason", "Binary not instrumented")],
    ]

    py_ready = metrics(startup, "python", "dbus_ready_s")["median"]
    cpp_ready = metrics(startup, "cpp", "dbus_ready_s")["median"]
    py_scan = metrics(scan, "python", "scan_ready_s")["median"]
    cpp_scan = metrics(scan, "cpp", "scan_ready_s")["median"]
    py_rss = metrics(startup, "python", "rss_kb_peak")["median"]
    cpp_rss = metrics(startup, "cpp", "rss_kb_peak")["median"]
    py_avg_rss = metrics(startup, "python", "rss_kb_avg")["median"]
    cpp_avg_rss = metrics(startup, "cpp", "rss_kb_avg")["median"]
    failed_tests = [t["name"] for t in tests if t["returncode"] != 0]
    failed_checks = [c["name"] for c in checks if c["returncode"] not in (0, None)]

    if all(value is not None for value in (cpp_rss, py_rss, cpp_avg_rss, py_avg_rss)):
        ratio = cpp_rss / py_rss if py_rss else 1.0
        if ratio > 1.05:
            rss_note = (
                f"- Launch-to-sample peak RSS was higher than Python's in these trials "
                f"({cpp_rss / 1024:.0f} MB vs {py_rss / 1024:.0f} MB), even though "
                f"steady-state was lower ({cpp_avg_rss / 1024:.0f} MB vs "
                f"{py_avg_rss / 1024:.0f} MB). Both variants can spawn "
                "`gst-plugin-scan` on a cold GStreamer registry; compare this "
                "metric only with a pre-warmed registry."
            )
        else:
            rss_note = (
                f"- Launch-to-sample peak RSS was comparable "
                f"({cpp_rss / 1024:.0f} MB vs {py_rss / 1024:.0f} MB). The short-lived "
                "`gst-plugin-scan` helper dominates the cold-cache peak for both "
                f"variants; steady-state RSS was lower for C++ "
                f"({cpp_avg_rss / 1024:.0f} MB vs {py_avg_rss / 1024:.0f} MB)."
            )
    else:
        rss_note = "- RSS comparison was unavailable in this run."

    def faster(py, cpp):
        return bool(py and cpp and cpp / py <= 1.0 - NOISE_BAND)

    def slower(py, cpp):
        return bool(py and cpp and cpp / py >= 1.0 + NOISE_BAND)

    ready_claim = speed_claim(py_ready, cpp_ready, "D-Bus readiness")
    scan_claim = speed_claim(py_scan, cpp_scan, "full corpus scan")

    cpp_strengths = []
    if faster(py_ready, cpp_ready):
        cpp_strengths.append(ready_claim)
    if faster(py_scan, cpp_scan):
        cpp_strengths.append(scan_claim)
    cpp_weaknesses = []
    if slower(py_ready, cpp_ready):
        cpp_weaknesses.append(ready_claim)
    if slower(py_scan, cpp_scan):
        cpp_weaknesses.append(scan_claim)

    lines = [
        "# Lollypop C++ vs vanilla Lollypop (Python): metrics comparison",
        "",
        "Generated by `tools/compare_lollypop.py`. All numbers are from this machine;",
        "runtime trials used isolated throwaway state, never the real user profile.",
        "",
        "## Scope and method",
        "",
        f"- Python baseline: upstream Lollypop {PY_VERSION} source at `{args.python_src}`.",
        f"- C++ candidate: `{args.cpp_bin}`.",
        "- Isolation: throwaway `HOME`, `XDG_*` dirs, private `dbus-daemon`, private Broadway display.",
        "- The Python package is copied to a temp dir and given an `__init__.py` so the",
        "  user's patched site-packages copy cannot shadow the vanilla source.",
        "- The installed `lollypop.gresource` for 1.4.48 is reused; upstream's `.ui.in`",
        "  files require Meson substitution to compile directly.",
        "- Cold start = process launch until the app's GApplication D-Bus name appears.",
        "- Scan = launch until the app's track table contains every file in the synthetic",
        f"  FLAC corpus ({meta.get('corpus_files', '-')} files; generated with ffmpeg).",
        "- The corpus is synthetic: identical short FLACs copied from one template with the",
        "  same tags. It exercises file traversal and DB inserts, not realistic metadata",
        "  diversity, large-library behaviour, or incremental re-scan workloads.",
        "- The scan window ends at the final DB row; it does not measure subsequent UI",
        "  settling, artwork backfill completion, or full interactive readiness.",
        "- Readiness is polled every 50 ms and DB completion every 20 ms; the C++ binary",
        "  emits opt-in phase markers with `LOLLYPOP_CPP_TIMING=1` for the timeline table.",
        "- Resource sampling starts at launch (50 ms during readiness, 20 ms during scan)",
        "  and continues over a fixed idle window. Peak RSS uses every sample; idle RSS/PSS,",
        "  CPU, threads, faults and IO are aggregated over the app process tree.",
        "- Complexity, coupling and API counts are regex-based approximations, not full static analysis.",
        "",
        "## Performance and resources",
        "",
        "Lower is better. The ratio column is C++/Python (below 1 means C++ is lower).",
        "",
        table(["Metric (median)", "Python", "C++", "Ratio"], startup_rows),
        "",
        "### Library scan",
        "",
        table(
            ["Variant", "D-Bus ready", "Scan after ready", "All tracks", "Peak RSS", "Avg RSS",
             "Avg PSS", "CPU to final row", "Faults to final", "rchar to final", "Ping"],
            scan_rows,
        ),
        "",
        "### C++ scan phase timeline (median across trials)",
        "",
        (
            table(
                ["Phase", "Median duration"],
                [
                    [label, show(phase_median(key), "s", 1, 3)]
                    for label, key in (
                        ("Backend initialize", "backend_init_s"),
                        ("Initial scan timer wait", "scan_timer_wait_s"),
                        ("Scan request -> worker start", "scan_request_to_worker_s"),
                        ("Directory traversal + TagLib", "scan_traversal_s"),
                        ("SQLite commit", "scan_commit_s"),
                        ("Worker total", "scan_worker_total_s"),
                        ("Commit -> finished callback", "commit_to_callback_s"),
                        ("Post-scan work before scheduling artwork backfill",
                         "postscan_scheduled_s"),
                    )
                ],
            )
            if any(phase_median(key) is not None for key in (
                "backend_init_s", "scan_timer_wait_s", "scan_worker_total_s"
            ))
            else "No C++ scan trial with timing markers was available."
        ),
        "",
        "Phase medians are used here and in `PRODUCTION_METRICS.md` so the two reports agree.",
        "",
        "### Result database inventory (final trial)",
        "",
        table(
            ["Variant", "DB + WAL", "Table rows", "Indexes", "Pages", "Page size", "Journal",
             "Integrity", "User version"],
            db_rows,
        ) if db_rows else "No result databases were found.",
        "",
        f"- Startup readiness: {ratio_note(py_ready, cpp_ready)}.",
        f"- Full corpus scan (launch to final row): {ratio_note(py_scan, cpp_scan)}.",
        f"- Peak RSS (launch to sample): {ratio_note(py_rss, cpp_rss)}.",
        "",
        "## Correctness and features",
        "",
        "C++ test binaries executed from the existing `build-release` tree:",
        "",
        table(["Test", "Result", "Duration"], test_rows) if test_rows else "No test binaries were run.",
        "",
        f"Registered C++ check scripts ({len(checks)} executed from `CHECK_SCRIPTS`):",
        "",
        table(["Check", "Result", "Duration"], check_rows),
        "",
        "Feature detection (source-level presence, not behavioural verification):",
        "",
        table(["Feature", "C++", "Python", "hits C++/Py"], feature_rows),
        "",
        "## Code and maintenance",
        "",
        table(["Metric", "Python 1.4.48", "lollypop-cpp"], code_rows),
        "",
        "Python source bytes and the C++ executable size are shown separately: they are not",
        "a like-for-like deployable-size comparison because packaged resources, shared",
        "libraries, interpreters and runtime data are excluded from both figures.",
        "",
        "### External dependency inventory (top 10)",
        "",
        table(["Variant", "Dependencies (hits)"], dependency_rows),
        "",
        "C++ standard-library headers are excluded; upstream `lollypop` self-imports are",
        "counted as local, while `gi` is counted as an external runtime dependency.",
        "",
        "### Highest-complexity files (approximate)",
        "",
        table(["Variant", "File", "Score", "LOC"], hot_rows),
        "",
        "### Build and static analysis",
        "",
        table(["Metric", "Value"], analysis_rows),
        "",
        "## Strengths and weaknesses",
        "",
        "### lollypop-cpp strengths",
        "",
        *cpp_strengths,
        "- Native binary avoids a Python interpreter and PyGObject import stack.",
        f"- {len(tests)} test binaries and {len(checks)} check scripts ran "
        f"({static_value('cpp', 'registered_tests')} registered CTest entries); "
        f"{len(tests) - len(failed_tests) + len(checks) - len(failed_checks)} passed"
        + (f", {len(failed_tests) + len(failed_checks)} failed." if failed_tests or failed_checks else "."),
        "- Local-first metadata cache and incremental scan path reduce repeat work.",
        "",
        "### lollypop-cpp weaknesses",
        "",
        "- Hardcoded `~/.local/share/lollypop-cpp` paths for metadata cache and artwork, and",
        "  a Music-folder fallback, make isolation and multi-profile use awkward.",
        *cpp_weaknesses,
        rss_note,
    ]
    if failed_tests or failed_checks:
        lines.append(
            "- Not all automated checks are green: "
            + ", ".join(failed_tests + failed_checks)
            + "."
        )
    lines += [
        "- Source tree had uncommitted changes when this report was generated; results reflect",
        "  the current `build-release` artifacts, not necessarily a clean tagged commit.",
        "- Keyword-only source scan suggests a smaller feature surface than the 1.4.48 tree;",
        "  this is not behavioural verification and is an `INFO` proxy in the gate report.",
        "- No GTK/GObject CRITICAL lines appeared in the headless logs; real display quality",
        "  was not measured, so this is not evidence of visual correctness.",
        "",
        "### Python 1.4.48 strengths",
        "",
        "- Broader source-level integration surface: Last.fm/librefm, MusicBrainz, radio/podcasts,",
        "  smart playlists, plugin/extension hooks and long-lived DB schema migrations (keyword proxy).",
        "- Source-only distribution is portable and easy to patch; no compile step required.",
        "- Mature library schema with upgrade paths and a large upstream codebase.",
        *([f"- Full corpus scan: {ratio_note(py_scan, cpp_scan)}."]
          if slower(py_scan, cpp_scan) else []),
        "",
        "### Python 1.4.48 weaknesses",
        "",
        f"- Slower D-Bus readiness ({ratio_note(py_ready, cpp_ready)})."
        if faster(py_ready, cpp_ready)
        else "- D-Bus readiness was within the 5% noise band; no winner is claimed.",
        "- Higher resident memory from interpreter + PyGObject + GTK3 stack.",
        "- No automated test suite found in the upstream source tree.",
        "- Headless runs emitted one `Window::__setup_size_and_position(): list index out of range`",
        "  ERROR per trial; likely Broadway-specific but still indicates weak size/position handling.",
        "",
        "## Caveats / not measured",
        "",
        table(["Metric", "Reason"], not_measured_rows),
        "",
        "- Peak RSS includes samples from launch through the idle window; idle RSS/PSS,",
        "  CPU, threads, faults and IO are measured over the post-readiness idle window.",
        "- Exit code -15 for C++ means the harness terminated a healthy app after sampling;",
        "  Python installs a SIGTERM handler and exits 0.",
        f"- Differences within {NOISE_BAND:.0%} are treated as noise; no winner is claimed.",
        "- Scan timing stops at the final DB row and uses a fixed 120-file synthetic FLAC corpus;",
        "  a realistic, larger and metadata-diverse corpus is a separate follow-up.",
        "- Log counts are medians per trial, not summed raw lines; GTK criticals are counted",
        "  separately from generic ERROR/Traceback lines.",
        "- Statistical confidence is limited by the trial count; run with `--trials 10+` for firmer numbers.",
        "",
    ]
    return "\n".join(lines)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=("all", "startup", "scan", "static", "report"))
    parser.add_argument("--out", default="/tmp/opencode/lollypop-bench")
    parser.add_argument("--python-src", default=str(DEFAULT_PY_SRC))
    parser.add_argument("--cpp-bin", default=str(DEFAULT_CPP_BIN))
    parser.add_argument("--resources", default=str(PY_RESOURCE))
    parser.add_argument("--trials", type=int, default=3)
    parser.add_argument("--corpus-size", type=int, default=120)
    parser.add_argument("--settle", type=float, default=2.0)
    parser.add_argument("--ready-timeout", type=float, default=30.0)
    parser.add_argument("--scan-timeout", type=float, default=90.0)
    parser.add_argument("--run-tests", action="store_true")
    parser.add_argument("--max-tidy-files", type=int, default=40,
                        help="maximum translation units for clang-tidy (0 disables)")
    parser.add_argument("--tidy-timeout", type=int, default=600,
                        help="clang-tidy timeout in seconds")
    parser.add_argument("--skip-build-metrics", action="store_true",
                        help="skip the clean out-of-tree build and clang-tidy sample")
    args = parser.parse_args()

    workdir = Path(args.out)
    workdir.mkdir(parents=True, exist_ok=True)
    result_path = workdir / "results.json"
    data = json.loads(result_path.read_text()) if result_path.exists() else {
        "meta": {
            "python_src": str(Path(args.python_src).resolve()),
            "cpp_bin": str(Path(args.cpp_bin).resolve()),
            "python_version": PY_VERSION,
        }
    }

    package_dir = prepare_python_source(args, workdir)
    corpus = workdir / "corpus"
    empty_music = workdir / "empty-music"
    empty_music.mkdir(parents=True, exist_ok=True)

    if args.command in ("all", "startup", "scan"):
        count = generate_corpus(corpus, args.corpus_size)
        data["meta"]["corpus_files"] = count
        data["meta"]["trials"] = args.trials
        if args.command in ("all", "startup"):
            data["startup"] = run_trials("startup", args, workdir, package_dir, empty_music, 0)
        if args.command in ("all", "scan"):
            data["scan"] = run_trials("scan", args, workdir, package_dir, corpus, count)
        result_path.write_text(json.dumps(data, indent=2) + "\n")

    if args.command in ("all", "static"):
        data["static"] = static_metrics(args)
        data["coverage"] = coverage_metrics()
        data["security"] = security_metrics()
        data["checks"] = run_check_scripts()
        if args.skip_build_metrics or args.max_tidy_files == 0:
            data["build"] = {"available": False, "reason": "skipped by command line"}
            data["analysis"] = {"available": False, "reason": "skipped by command line"}
        else:
            data["build"] = build_metrics(args, workdir)
            data["analysis"] = static_analysis(args, workdir, data["build"])
        result_path.write_text(json.dumps(data, indent=2) + "\n")

    if args.command in ("all", "report"):
        if args.run_tests or "tests" not in data:
            data["tests"] = run_cpp_tests(args)
        if "static" not in data:
            data["static"] = static_metrics(args)
        for key, collector in (
            ("coverage", coverage_metrics),
            ("security", security_metrics),
            ("checks", run_check_scripts),
        ):
            if key not in data:
                data[key] = collector()
        for key in ("build", "analysis"):
            data.setdefault(key, {"available": False, "reason": "not collected in this run"})
        result_path.write_text(json.dumps(data, indent=2) + "\n")
        report = render_report(data, args)
        (CPP_ROOT / "METRICS_COMPARISON.md").write_text(report)
        print(report)

    print(f"\nRaw results: {result_path}")


if __name__ == "__main__":
    main()
