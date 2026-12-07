# Lollypop C++

A native C++20 rewrite of the [Lollypop](https://gitlab.gnome.org/World/lollypop) music player for Linux, built with GTK 4, `libadwaita`, GStreamer, and SQLite.

[![CI](https://github.com/Mahesh0002/lollypop-cpp/actions/workflows/ci.yml/badge.svg)](https://github.com/Mahesh0002/lollypop-cpp/actions/workflows/ci.yml)

This project explores what a modern desktop music player looks like when re-architected around strict UI/backend decoupling, single-writer SQLite persistence, and lock-free audio visualization—while keeping the interface clean, accessible, and responsive.

---

## Architecture & Engineering Highlights

* **Strict Frontend/Backend Decoupling:** The GTK 4 presentation layer communicates exclusively through a single `BackendController` facade and never interacts directly with GStreamer, SQLite, TagLib, `inotify`, or D-Bus/MPRIS.
* **Lock-Free Audio Visualization Pipeline:** GStreamer `appsink` (`leaky=downstream`) samples are copied into a lock-free single-producer/single-consumer (SPSC) ring buffer on the streaming thread—avoiding heap allocations and mutex locks—before an FFT worker processes frames into a triple buffer polled by the GTK UI. Optional CAVA integration supports system-wide audio capture for external players.
* **Semantic Event Dispatch (`EventBus`):** Backend events are marshaled onto the GTK main context in two distinct classes: **FIFO** (ordered delivery for state transitions, track changes, and errors) and **Conflated** (latest-wins delivery for high-frequency telemetry like playback position and spectrum frames).
* **SQLite Persistence (WAL + FTS5):**
  * Single-writer thread architecture paired with RAII read-only connections for worker threads.
  * Trigger-synced FTS5 virtual tables for instant full-text search.
  * Keyset pagination to avoid `OFFSET` scan degradation on large libraries, plus cycle-safe recursive CTEs (`UNION`) for DAG-based genre hierarchies.
  * Resilient track identity matching (`path` → `(dev, inode)` → content fingerprint) so playlists and play counts survive directory moves.
* **Playback Source Arbitration:** Mutually exclusive arbitration between internal local playback (GStreamer) and external player control (MPRIS2 client), alongside an MPRIS2 server interface and Picture-in-Picture (PiP) player window.
* **Custom GTK 4 & GSK Styling:** Token-driven light/dark themes with 9 accent palettes, custom GSK GLSL shaders (glass reflection, dials, waveforms, morphing), and automated static checks for contrast, accessibility labels, focus rings, and RTL layout readiness.

---

## Headless Benchmark Observations (C++ vs. Python 1.4.48)

To track resource usage and startup behavior during development, the repository includes an isolated benchmarking harness (`tools/compare_lollypop.py`) that runs both `lollypop-cpp` and upstream Python Lollypop `1.4.48` inside throwaway `HOME` directories with private D-Bus and GTK Broadway sessions.

| Metric (Median Across Trials) | Python 1.4.48 | Lollypop C++ | Notes |
| :--- | :--- | :--- | :--- |
| **Cold Start (D-Bus Ready)** | `0.533s` | `0.261s` | Process launch until GApplication D-Bus name appears |
| **120-Track FLAC Scan** | `1.508s` | `0.725s` | Launch until final track row is committed to SQLite (`0.016s` in C++ TagLib/DB worker) |
| **Idle Memory (RSS / PSS)** | `122.3 MB` / `67.3 MB` | `96.9 MB` / `53.4 MB` | Measured over a fixed post-readiness idle window |
| **Peak Memory (Launch to Sample)** | `211.1 MB` | `201.3 MB` | Dominated in both builds by the cold-cache `gst-plugin-scan` helper |
| **Scan CPU Time (to Final Row)** | `1.100s` | `0.290s` | Aggregated user + system CPU time across the process tree |
| **Database + WAL Footprint** | `88 KiB` | `539 KiB` | Deliberate trade-off: C++ enables WAL mode, FTS5 tables, and 9 indexes |
| **Thread Count (Idle Window)** | `19.4` | `23.3` | Reflects dedicated background worker pools for DB writes, scanning, and artwork |

### Important Caveats & Limitations

These numbers come from controlled, headless conditions on a single development machine and do not represent comprehensive real-world performance:

* **Synthetic Corpus:** The scan benchmark uses 120 identical short FLAC files copied from a single template, exercising directory traversal and SQLite inserts rather than diverse metadata, large libraries (10,000+ tracks), or incremental rescans.
* **Headless Execution:** Running under the Broadway backend avoids real GPU compositing, shader compilation, first-paint frame timing, and audio hardware I/O.
* **Feature Parity:** Upstream Python Lollypop supports a broader set of network integrations (such as Last.fm scrobbling and radio/podcasts) that are not present in this C++ build.

Full methodology, static analysis results, and remaining gaps are documented in [`METRICS_COMPARISON.md`](METRICS_COMPARISON.md) and [`PRODUCTION_METRICS.md`](PRODUCTION_METRICS.md).

---

## Project Layout

```text
lollypop-cpp/
├── backend/        # AudioEngine, QueueManager, LibraryScanner, EventBus, MPRIS, Visualizer
├── frontend/       # GTK 4 / libadwaita windows, panels, pages, theme tokens, UI services
├── storage/        # SQLite WAL/FTS5 persistence layer, keyset pagination, migrations
├── include/        # Shared domain types and service interfaces
├── resources/      # CSS stylesheets, GResource manifests, GSK GLSL shaders
├── tests/          # CTest unit & integration suites + static design/contract checks
└── tools/          # Headless comparison harness (compare_lollypop.py)
```

---

## Building & Running

### Dependencies

* **Build tools:** CMake (`>= 3.20`), `make`, C++20-capable compiler (`g++` or `clang++`), `gettext`
* **Libraries:** `gtk4`, `libadwaita-1`, `sqlite3`, `glib-2.0`, `gio-2.0`, `glibmm-2.68`, `giomm-2.68`, `gstreamer-1.0`, `gstreamer-audio-1.0`, `gstreamer-pbutils-1.0`, `taglib`, `libcurl`
* **Optional:** `cava` (system-wide audio visualization), `gsk-glsl-compiler` (shader compilation)

On Arch Linux:
```bash
sudo pacman -S gtk4 libadwaita sqlite gstreamer gst-plugins-base taglib libcurl glibmm-2.68 cmake make gcc gettext
```

### Build Instructions

```bash
mkdir -p build && cd build
cmake -DCMAKE_BUILD_TYPE=Release ..
make -j$(nproc)
```

To build with AddressSanitizer and LeakSanitizer enabled:
```bash
mkdir -p build-asan && cd build-asan
cmake -DASAN=ON -DLSAN=ON ..
make -j$(nproc)
```

### Running Tests & Verification Checks

```bash
cd build
ctest --output-on-failure
```

The test suite includes compiled C++ unit/integration tests (`test_authority`, `test_backend`, `test_eventbus`, `test_layout_stress`, `test_queue_manager`, `test_scan_incremental`, `test_seek`) alongside static checks for CSS token consistency, WCAG color contrast, RTL layout rules, and PiP UI contracts.

---

## Current Status & Known Focus Areas

* **Desktop & Compositor Verification:** Automated checks currently run headlessly; visual verification across HiDPI text scaling (150%/200%), RTL layouts, and real compositor frame timing is ongoing.
* **Codebase Cleanup:** Active work includes tightening lifetime guards on asynchronous UI/backend callbacks, breaking down `BackendController` into smaller cohesive units, and resolving remaining `clang-tidy` diagnostics.
