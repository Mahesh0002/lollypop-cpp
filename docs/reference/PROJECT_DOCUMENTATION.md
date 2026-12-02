# Lollypop C++ — Project Documentation

> A complete overhaul of the Lollypop music player written in C++ with a custom GTK 4 design.

---

## 1. Overview

**Lollypop C++** is a modern, C++20-based music player for Linux (Arch Linux primary target), built with a cleanly separated architecture:

| Layer | Responsibility | Key Technologies |
|-------|---------------|------------------|
| **Frontend** | GTK 4 presentation layer, UI panels, theming | GTK 4, libadwaita, GSK shaders, GResources, CSS |
| **Backend** | Core logic: playback, library, queue, MPRIS, visualization | GStreamer, TagLib, MPRIS/D-Bus, inotify, CAVA |
| **Storage** | SQLite persistence for library metadata and user data | SQLite 3, FTS5 |
| **Build** | CMake-based build system with ASan/LSan support | CMake 3.20+, C++20 |

The application is designed so the **frontend never talks directly to GStreamer, SQLite, TagLib, inotify, or MPRIS players**. All communication flows through `BackendController`, the single facade between UI and backend.

---

## 2. Architecture

### 2.1 High-Level Data Flow

```
GTK 4 FRONTEND
     |
     v
BackendController  (single facade / coordinator)
     |
     +------------------+------------------+
     |                  |                  |
     v                  v                  v
 Playback          LibraryManager     StorageManager
 Controller                         |          SQLite
     |                  |          (FTS5, WAL,
     v                  v           triggers)
QueueManager   FileWatcher  LibraryScanner
     |                  |           |
     |                  |           v
     |                  |        TagLib
     |                  |
     |                  v
     |          Unique Work Queue
     |                  |
     |                  v
     |         Audio Output (GStreamer)
     |                  |
     |                  v
     |      Visualization Branch (appsink -> FFT)
     |                  |
     |                  v
     |        Lock-free SPSC Ring Buffer
     |                  |
     |                  v
     |              FFT Worker -> Triple Buffer -> GTK UI
     |
     +------ MPRIS Server (expose this app as MPRIS player)

MPRIS Client <------> External MPRIS Players (Spotify, etc.)

ArtworkManager / LyricsManager / CacheManager
                     |
                     v
               StorageManager

All backend modules  --->  EventBus  --->  GTK Main Context
```

### 2.2 Architectural Principles

1. **Frontend/backend independence** — The GTK UI only depends on `BackendController`.
2. **Single facade** — `BackendController` is the only frontend-facing entry point.
3. **Single SQLite writer** — All database writes go through `StorageManager` on one writer thread.
4. **One playback source at a time** — Internal (GStreamer) vs external (MPRIS) are mutually exclusive, arbitrated by `PlaybackSourceManager`.
5. **Asynchronous processing** — Expensive operations (scanning, artwork, lyrics) run on worker threads.
6. **Bounded queues** — Prevent backlog when work exceeds processing capacity.
7. **Main-thread event delivery** — `EventBus` marshals all backend events onto the GTK main context.
8. **Real-time audio safety** — Streaming callbacks never allocate, lock, call GTK, or do file I/O.
9. **Explicit ownership** — Every subsystem, thread, callback, and resource has an owner.
10. **Test-first subsystems** — Individual subsystems are unit-tested before integration.

---

## 3. Technology Stack

| Domain | Technology | Purpose |
|--------|-----------|---------|
| Language | C++20/23 | Core application code |
| GUI | GTK 4 + libadwaita | Desktop UI |
| Audio | GStreamer 1.0 | Internal playback pipeline |
| Metadata | TagLib | Audio tag extraction (ID3, Vorbis, etc.) |
| Database | SQLite 3 + FTS5 | Library persistence, full-text search |
| IPC | MPRIS 2 / D-Bus | External player control & server exposure |
| Filesystem | Linux inotify | Library directory monitoring |
| Visualization | GStreamer appsink + FFT | Audio-reactive spectrum |
| Optional viz | CAVA | System-wide audio capture |
| Build | CMake 3.20+ | Build system |
| Tests | Custom C++ test suite | Unit & integration tests |
| Sanitizers | AddressSanitizer, LeakSanitizer | Memory safety (build option) |
| Resources | GResources + CSS | Embedded UI resources & styling |
| i18n | Gettext | Internationalization |

---

## 4. Component Reference

### 4.1 Backend (`lollypop-backend`)

| Module | Header | Responsibility |
|--------|--------|----------------|
| **BackendController** | `backend/include/controller.hpp` | Main facade; owns playback state, coordinates all subsystems, exposes UI callbacks |
| **AudioEngine** | `backend/include/audio_engine.hpp` | GStreamer-based playback; load/play/pause/stop/seek/volume; gapless preload; visualization sample feed |
| **PlaybackSourceManager** | `backend/include/playback_source_manager.hpp` | Arbitrates Internal vs External playback source; routes commands to the active one |
| **QueueManager** | `backend/include/queue_manager.hpp` | Playback queue (deque + cursor), play-next FIFO, shuffle (Fisher–Yates), repeat modes |
| **LibraryScanner** | `backend/include/library_scanner.hpp` | Directory traversal, audio file detection, TagLib metadata extraction, incremental caching |
| **LibraryManager** | `backend/include/library_manager.hpp` | Scan coordination, unique work queue, periodic incremental scanning, library roots |
| **FileWatcher** | `backend/include/file_watcher.hpp` | inotify-based directory monitoring; Created/Modified/Deleted/Moved/Rescan events |
| **StorageManager** | `storage/include/manager.hpp` | SQLite CRUD for tracks, albums, artists, genres, playlists, lyrics, preferences; keyset pagination; FTS5 |
| **ArtworkManager** | `backend/include/artwork_manager.hpp` | Artwork extraction/caching with priority queue (Now Playing > Next Track > Background) |
| **LyricsManager** | `backend/include/lyrics_manager.hpp` | Embedded/external lyrics, LRC parsing, sync-to-position, cache via CacheManager |
| **CacheManager** | `backend/include/cache_manager.hpp` | Byte-budgeted LRU cache (hash map + doubly linked list), disk thumbnails keyed by (hash, size) |
| **EventBus** | `backend/include/event_bus.hpp` | Thread-safe event delivery; FIFO (ordered) + Conflated (latest-wins) classes; GTK main-context dispatch |
| **VisualizerEngine** | `backend/include/visualizer_engine.hpp` | Audio visualization pipeline: appsink -> SPSC ring -> FFT worker -> triple buffer -> GTK |
| **CavaVisualizer** | `backend/include/cava_visualizer.hpp` | Optional CAVA subprocess wrapper for system-wide audio capture (external players) |
| **MprisManager** | `backend/include/mpris_manager.hpp` | MPRIS client: discovers & controls external players (Spotify, etc.) |
| **MprisServer** | `backend/include/mpris_server.hpp` | MPRIS server: exposes this app as a MPRIS2 media player |

Key types (`types.hpp`): `Track`, `Album`, `Artist`, `Playlist`, `Lyrics`, `LyricLine`, `FileEvent`, `ScanProgress`.

### 4.2 Frontend (`lollypop-frontend`)

| Directory | Contents |
|-----------|----------|
| `include/main_window.hpp` | Main application window |
| `include/panels/` | UI panels: sidebar, library, now playing, fullscreen player, PIP window, waveform, spectrum |
| `include/ui/components/` | Reusable widgets: track rows, album/artist tiles, artwork view, lyrics views, volume dial, playlist dialogs |
| `include/ui/pages/` | Page views: songs, albums, artists, genres, playlists, liked music, search results |
| `include/ui/theme/` | Theme manager, accent color, design tokens |
| `include/services/` | `ILibraryService`, `ILyricsService`, `IPlayerService` interfaces + mocks |
| `include/util/` | `media_controls.hpp`, `safe_gtk.hpp`, `accessibility.hpp` |

Notable UI features:
- Apple HIG-inspired design mapped to GTK 4 (see `Apple_HIG_to_GTK4_Mapping.md`)
- Liquid Glass / material approximations via CSS `backdrop-filter`
- GSK GLSL shaders: glass, glass_reflection, glass_dial, waveform, morph
- Picture-in-Picture (PIP) window
- Fullscreen lyrics panel with synced (LRC) display
- Spectrum router and waveform visualization
- Media keys / MPRIS server integration

### 4.3 Storage (`lollypop-storage`)

- SQLite schema with tracks, albums, artists, genres, playlists, library roots, preferences
- FTS5 virtual table for full-text search with triggers (insert/update/delete sync)
- Genre hierarchy as a DAG (recursive CTE, cycle-safe via `UNION`)
- Keyset pagination (avoids OFFSET overhead on large libraries)
- WAL mode, foreign keys, prepared statements, transactions
- Read-only connections for worker threads (`ReadOnlyConnection` RAII)
- Integrity check, quick check, backup, vacuum

---

## 5. Key Design Features

### 5.1 Playback Source Arbitration

Two playback sources are mutually exclusive:

| Source | Technology | Use Case |
|--------|-----------|----------|
| Internal | GStreamer playbin | Play local files from the library |
| External | MPRIS client | Control Spotify, YouTube Music, etc. |

Transitions are controlled (pause internal before starting external, etc.). Events from an inactive source are rejected to prevent stale state overwrites.

### 5.2 Visualization Pipeline

Designed so visualization never blocks audio output:

1. **GStreamer appsink** pulls samples on the streaming thread
2. Samples copied into a **lock-free SPSC ring buffer** (no malloc, no mutex)
3. **FFT worker** reads samples, applies window, FFT, magnitudes, bands, smoothing
4. **Triple buffer** publishes latest frame; GTK draw callback polls without blocking
5. Appsink configured `leaky=downstream`, `max-buffers=1`, `drop=true`, `sync=false`

For external MPRIS players, **CAVA** provides system-wide audio capture as an alternative source.

### 5.3 EventBus

Two event classes:

| Class | Delivery | Examples |
|-------|----------|----------|
| **FIFO** | Ordered, every event | State changes, track changes, errors, queue mutations, scan completion |
| **Conflated** | Latest value per type | Position, spectrum frame, buffering percent |

All handlers run on the GTK main context via `Glib::Dispatcher`. Position updates include a timestamp and playback rate so the UI can interpolate smoothly between authoritative backend updates.

### 5.4 Incremental Library Scanning

- Files identified by mtime + size; unchanged files restored from an on-disk versioned cache (no TagLib re-parse)
- Bounded work queues with backpressure
- Single DB writer thread batches commits (~500 records)
- Stable track identity by database row ID (not file path); rescan matches by path → (dev, inode) → fingerprint
- Directory moves update the existing track row (preserving favorites, play history, playlist membership)

### 5.5 Artwork & Lyrics Caching

- **ArtworkManager**: priority queue, in-flight key dedup, stable cache key per `(album_artist, album)`, byte-budgeted LRU via CacheManager
- **LyricsManager**: embedded + external fetch + local `.lrc` sidecar, LRC parsing, sync-to-position, worker-thread retrieval (never blocks playback)
- **CacheManager**: hash map + doubly linked list LRU, byte budget (not item count), disk thumbnails keyed by `(hash, size)`, TTL support, orphan cleanup

---

## 6. Build System

### 6.1 Prerequisites

```bash
# Core
gtk4, libadwaita-1, sqlite3, glib-2.0, gio-2.0, gobject-2.0
gstreamer-1.0, gstreamer-audio-1.0, gstreamer-pbutils-1.0
taglib, libcurl, giomm-2.68
gettext, gsk-glsl-compiler (optional, for shaders)
cava (optional, for system visualization)
cmake (>= 3.20), make, g++/clang++ (C++20)
```

### 6.2 Building

```bash
cd /home/mahesh/Projects/lollypop-cpp
mkdir build && cd build
cmake ..
make
```

### 6.3 Build Options

| Option | Description | Default |
|--------|-------------|---------|
| `ASAN` | Enable AddressSanitizer | OFF |
| `LSAN` | Enable LeakSanitizer (with ASan) | OFF |

Example:
```bash
cmake -DASAN=ON -DLSAN=ON ..
```

### 6.4 CMake Targets

| Target | Type | Description |
|--------|------|-------------|
| `lollypop-storage` | STATIC | SQLite persistence layer |
| `lollypop-backend` | STATIC | Core backend logic |
| `lollypop-frontend` | STATIC | GTK 4 presentation layer |
| `lollypop-cpp` | EXECUTABLE | Main application binary |
| `shaders` | CUSTOM | GSK GLSL shader compilation |
| `resources` | CUSTOM | GResource compilation |
| `copy_resources` | CUSTOM | Copy CSS/resources to build dir |

### 6.5 Existing Build Directory

A build with AddressSanitizer already exists at `build-asan/`:

```bash
cd /home/mahesh/Projects/lollypop-cpp/build-asan
make
```

---

## 7. Project Files

```
lollypop-cpp/
├── CMakeLists.txt              # Root build: frontend+backend+storage+tests, main executable
├── README.md                   # Brief project overview
├── PROJECT_DOCUMENTATION.md    # This document
├── plan.md                     # Detailed backend implementation plan & roadmap
├── Apple_HIG_to_GTK4_Mapping.md # UI design mapping (Apple HIG -> GTK 4)
├── QUICKSHELL_MEDIA_REFERENCE.md
├── Root_Cause_Mitigation.md
├── backend/
│   ├── CMakeLists.txt
│   ├── include/*.hpp           # All backend headers
│   └── src/*.cpp               # All backend sources
├── frontend/
│   ├── CMakeLists.txt
│   ├── include/                # Frontend headers (panels, components, pages, theme, services, util)
│   └── src/                    # Frontend sources (main_window, panels, components, pages, lyrics, theme, util)
├── storage/
│   ├── CMakeLists.txt
│   ├── include/manager.hpp     # StorageManager (SQLite)
│   └── src/*.cpp               # Storage implementation
├── include/                    # Top-level shared headers (types.hpp, services, etc.)
├── resources/                  # UI resources: CSS, gresource.xml, shaders (glsl)
├── tests/                      # Unit tests (backend, layout stress, scan incremental, queue, etc.)
└── third_party/json.hpp        # nlohmann JSON (header-only)
```

---

## 8. Current Implementation Status

Per `plan.md` Section 2:

| Component | Status |
|-----------|--------|
| SQLite Storage | COMPLETE |
| Query Delegation | COMPLETE |
| BackendController API | IMPLEMENTED (integration not yet fully verified) |
| Playback State Machine | PARTIAL |
| AudioEngine | PENDING (GStreamer playback) |
| QueueManager | PENDING |
| LibraryScanner | PENDING / Verify existing |
| FileWatcher | PENDING / Verify existing |
| LibraryManager | PENDING |
| ArtworkManager | PENDING |
| LyricsManager | PENDING |
| CacheManager | PENDING |
| EventBus | PENDING |
| VisualizerEngine | PENDING |
| CAVA Integration | OPTIONAL / PENDING |
| MPRIS Client | PENDING |
| MPRIS Server | PENDING |
| Position Polling | PENDING |
| Smart Recommendation Engine | FUTURE |
| Tests | PENDING |

A component is considered COMPLETE only after implementation, unit tests, lifecycle tests, and integration tests pass.

---

## 9. Related Documents

- `README.md` — Quick start and design goals
- `plan.md` — Full backend implementation plan, architecture, data structures, concurrency, bug fixes, testing strategy
- `Apple_HIG_to_GTK4_Mapping.md` — UI design guide mapping Apple HIG concepts to GTK 4.24
- `QUICKSHELL_MEDIA_REFERENCE.md` — QuickShell media reference
- `Root_Cause_Mitigation.md` — Root cause analysis and mitigation notes

---

## 10. Getting Started

### For Developers

1. **Install dependencies** (Arch Linux example):
   ```bash
   sudo pacman -S gtk4 libadwaita sqlite gstreamer taglib libcurl glibmm cmake make gcc gettext
   ```

2. **Configure and build**:
   ```bash
   mkdir build && cd build
   cmake ..
   make -j$(nproc)
   ```

3. **Run**:
   ```bash
   ./lollypop-cpp
   ```

4. **Enable sanitizers** (for debugging memory issues):
   ```bash
   cmake -DASAN=ON -DLSAN=ON ..
   make
   ```

### For Contributors

- The frontend must never call GStreamer, SQLite, TagLib, inotify, or MPRIS directly — route through `BackendController`.
- All database writes go through `StorageManager` (single writer).
- Real-time audio callbacks must be allocation-free and lock-free.
- Add unit tests for new subsystems under `tests/`.
- Follow the C++20 standard; enable all compiler warnings (`-Wall -Wextra -Wpedantic` etc.).

---

*Document generated from the Lollypop C++ source tree at `/home/mahesh/Projects/lollypop-cpp`.*
