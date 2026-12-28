# Implementation roadmap (revised)

> Based on `apple_spotify_search_playback_caching_architecture.md`, a targeted source review of Lollypop C++, and the performance-first review of the original roadmap. Source and tests are authoritative where they differ from `ARCHITECTURE.md`. No application runs/benchmarks are claimed here — baseline numbers must come from Phase 0.

## Guiding principle

**Optimise the architecture for sustained performance, not individual operations.**

Avoid unnecessary database work, allocations, redundant network requests, excessive GTK widgets, repeated image decoding, and unnecessary audio downloads. Ensure one subsystem cannot interfere with another.

Three emphases throughout:

1. **Bounded work** — never retrieve, decode, allocate, download or prefetch substantially more than needed.
2. **Clear ownership** — every resource (audio, cache entry, artwork request, async callback) has an explicit lifetime.
3. **Isolation** — search, artwork, database and playback must not block one another.

Optimise aggressively but intelligently: predictable behaviour at 50,000 tracks matters more than loading 105 tracks very quickly.

**Scope:** applies to Lollypop's existing local/remote sources. Does not assume Apple Music/Spotify audio playback — their catalog APIs do not grant raw-audio access; those need separate authorised integrations.

Connect and harden existing components; do not replace working systems for optimisation's sake.

## Current state (existing building blocks)

| Area | Existing | Still needs attention |
| --- | --- | --- |
| Search | `SearchResultsPage.cpp`: 250 ms debounce, background search, generation checks | Cancellation propagation; searches serialised behind `g_search_mutex` may let an old search block a newer one; pagination; error states |
| Library search | `ILibraryService`; `backend/src/controller.cpp` merges local+remote | Scope, identity, limits, partial-failure reporting |
| SongsPage browsing | Manual pagination exists, but bottleneck not fully addressed (see Phase 1A) | Eager ID retrieval, full `Track` materialisation, main-thread DB, `GtkListBox` widget overhead, row recycling, genre aggregation |
| Artwork | `ArtworkView` + caches exist | Request coalescing, worker-thread decoding, cache keys, row reuse under scrolling |
| Queue | `QueueManager`: track IDs + unique entry IDs per occurrence | History, Play Next, snapshots, prefetch consistency |
| Playback | `AudioEngine`: custom GStreamer pipeline, async loading, buffering state, generation tokens | One consistent UI-facing state; resource lifetimes on transitions. `commit_next_track()` returns `false` — gapless not done |
| Remote cache | Separate RAM/disk caches, pinning APIs, prefetch scheduler | Which paths actually pin; reader lifetimes; cleanup races |
| Tests | Queue, cache, prefetch, seek etc. exist | Cross-component/user-flow tests |

## Performance targets (proposed goals, validate in Phase 0)

Measure p50 and p95, not best case. Also measure GTK frame-time consistency — fast load can still scroll badly.

| Operation | Suggested target |
| --- | --- |
| Local search first results | < 100 ms |
| SongsPage first visible content | < 150 ms |
| Cached artwork presentation | < 50 ms |
| UI response to filtering | < 100 ms |
| Rapid query changes | No stale results |
| Queue Next/Previous UI response | < 100 ms |
| Playback interruption during browsing | None audible |
| Cache memory/disk | Within configured budgets |

---

## Phase 0 — Performance baseline and instrumentation (new, mandatory first)

Do not optimise unmeasured components. Establish how the app actually behaves and where time/locks go.

Measure:

| Operation | Metrics |
| --- | --- |
| SongsPage loading | Query time, first-render latency |
| Database | Query duration, rows scanned, allocations |
| GTK list | Row creation, binding time, widget count |
| Search | Local latency, remote latency, time to first result |
| Artwork | Cache hit ratio, decoding latency |
| Playback | Time to first audio, underruns |
| Remote cache | RAM/disk hit rates, evictions |
| Prefetch | Readiness, wasted downloaded bytes |

Also: consistent tracing so one user action can be followed across UI → service → database → cache → playback engine; inspect threading and lock contention.

**Exit criteria:** baseline budget per target above; regression benchmarks runnable; bottlenecks ranked by evidence, not assumption (in particular: benchmark existing manual SongsPage pagination — see Phase 1A qualification).

## Phase 1 — Library, search and metadata

Three independent subsystems. Directly addresses current lag.

### 1A. Library browsing — SongsPage bottleneck (new explicit scope)

The original roadmap underweighted this. Fix explicitly:

1. Replace eager full-library ID retrieval with **database-level pagination**.
2. Return lightweight **`TrackSummary`** objects, not complete `Track` objects.
3. **Keyset pagination** with deterministic sorting.
4. Move DB queries to **background workers**; nothing heavy on GTK main thread.
5. Investigate replacing `GtkListBox` with **`GtkListView` + `GtkListItemFactory`**; proper bind/unbind lifecycle and row reuse.
6. Cache **genre counts** with library-revision-based invalidation.

> Qualification: benchmark first. If old pages stay instantiated and accumulate hundreds of widgets, virtualization (`GtkListView`) is especially valuable. If only one bounded page is ever instantiated, migration may offer less immediate benefit. No complexity without measured benefit.

Database supporting work (only where query plans justify): covering indexes (note storage/write cost), prepared-statement reuse, batched model updates to avoid notification storms.

### 1B. Search

Keep debounce + generation checks (defence in depth even with cancellation). Fix execution model: generation checks stop stale *application* of results, but a serialised old search can still *delay* a newer one.

```mermaid
flowchart LR
    Q[New query] --> C[Search controller<br/>generation ID]
    C --> L[Local search worker]
    C --> R[Remote search worker]
    L --> FTS[FTS5]
    R --> RP[Remote provider]
    L --> LR[Local results]
    RP --> RR[Remote results]
    LR --> U1[Update local section]
    RR --> U2[Update remote section]
    U1 --> UI[Search UI]
    U2 --> UI
```

Requirements:

- Bounded executor / equivalent async mechanism — not unlimited workers per keystroke.
- Cancel obsolete operations where the source supports it; never hold a shared storage mutex across remote network ops.
- Deliver **local and remote results independently** (partial delivery); independent pagination per section.
- Distinguish: loading / empty / error / offline / partially available. Remote failure ≠ empty result.
- Preserve stable local/remote track identity; display metadata separate from playback-source resolution; keep both identities where remote result maps to a different playable item.
- Searching must not download audio merely because results appear.

### 1C. Artwork and metadata

Retain existing `ArtworkView`/cache; formalise an **ArtworkService** responsible for:

- Request deduplication/coalescing
- Background decoding + resizing (never synchronous decode on GTK thread)
- Resolution-aware cache keys
- Memory + disk cache management, invalidation
- Cancellation
- Safe delivery to recycled rows (no stale callback painting a reused/destroyed widget)

Render title/artist/album/duration as soon as metadata is available; artwork loads independently.

**Affected:** `SearchResultsPage.cpp`, SongsPage + DB layer, `ArtworkView.cpp`, `ArtworkCache.cpp`, `ILibraryService.hpp`, `controller.cpp`, `remote_library_service.cpp`, `remote_catalogue.cpp`, storage/search tests.

**Users notice:** responsive typing, no stale replacement, text before artwork, honest empty-vs-error states, fast SongsPage scrolling on large libraries.

**Completion:** rapid changes never show stale results; no UI blocking; offline/remote failure ≠ empty; tests for cancellation, stale responses, duplicate artwork, mixed local/remote, large-library pagination.

## Phase 2 — Queue and playback state

Preserve distinction: **Queue = what should play. Playback engine = what is actually happening.**

1. **Standardise operations:** Play Now / Play Next / Add to Queue precisely defined. Preserve duplicates via entry IDs — e.g. `A{101,#1}, B{205,#2}, C{101,#3}` are independent occurrences; removing #3 must never remove #1. Reorder/remove target an occurrence, not a track ID. Explicit shuffle/repeat/Previous semantics.
2. **Consistent views:** current/upcoming/history need not be three physical containers if the existing model yields correct stable views. All surfaces show same logical order incl. Play Next. Queue edits invalidate obsolete next-track preparation.
3. **Coherent snapshot:** build on `PlaybackState.hpp`, `QueueSnapshot.hpp`, `LoadState`, `IPlayerService`. Immutable or **revisioned snapshots** so bottom player, Now Playing, PiP, fullscreen, MPRIS stay synchronised. Represent resolve/load/buffer/play/pause/seek/error; keep GStreamer details behind backend.
4. **Robust transitions:** generation IDs ignore stale load completions after rapid Next/Prev; UI from selected occurrence + engine's actual status; local vs external/MPRIS behaviour kept appropriately separate.

**Affected:** `queue_manager.{hpp,cpp}`, `controller.cpp`, `PlaybackState.hpp`, `QueueSnapshot.hpp`, `IPlayerService.hpp`, all player surfaces, `test_queue_manager.cpp`, `test_remote_queue.cpp`.

**Completion:** correct with duplicates/shuffle/repeat/edits/empty; all surfaces consistent; no stale commits on rapid skipping; external-player controls still work.

## Phase 3 — Buffering, cache safety and prefetch

Most detail-sensitive phase. **Do not introduce a second cache framework** — strict ownership on existing RAM/disk caches, pinning, scheduler.

### Scoped resource leases

```
Playback Controller → Cache Lease → Media Source → GStreamer
```

Lease valid while engine or any active reader needs the media. Transition order:

1. Next source acquires its lease.
2. New pipeline/source ready.
3. Playback transitions.
4. Old pipeline releases readers.
5. Old lease released.
6. Cache may evict old media if unneeded.

Safer than treating controller's current pin as sole "in-use" signal. Specifically audit: `start_remote_queue_entry()` releases controller's existing pin when starting another remote entry — verify against actual reader/engine lifetimes before assuming cleanup is safe.

### Requirements

- Cache boundaries: metadata/artwork ≠ media bytes ≠ decoded buffers. Temp cache ≠ offline download.
- **Atomic cache writes:** interrupted/partial downloads never reused as valid complete media (validate before reuse).
- Cleanup (incl. manual clear) respects active leases; evict low-priority unpinned first; explicit RAM/disk budgets; no cleanup on GTK/audio-critical path; defined behaviour for full disk / network failure / unavailable media.
- Prioritise current track over speculation. Cancel/reprioritise on skip, reorder, repeat/shuffle/source change.

### Prefetch policy (conservative)

| Resource | Priority |
| --- | --- |
| Currently playing | Critical |
| Next queue occurrence | High |
| Explicitly selected track | High |
| Following likely track | Low |
| Remaining queue | No speculative fetching |

Prepare only the next track initially. Scheduler must understand Play Next (separate FIFO in `QueueManager`), shuffle, repeat, edits — otherwise it downloads the wrong "next". This is why Phase 2 precedes aggressive prefetch.

Instrument: time-to-first-audio, buffering count/duration, cache hits, bytes fetched, evictions, next-track readiness, wasted bytes. Measure before tuning sizes.

**Affected:** `controller.cpp`, `audio_engine.cpp`, `cached_cloud_source.hpp`, `remote_media_cache.hpp`, `remote_media_ram_cache.hpp`, `prefetch_scheduler.hpp` + impls/tests.

**Completion:** in-use media never evicted; partial writes never reused; prefetch = actual next incl. Play Next/shuffle; tests for network failure, full disk, repeated seek, rapid edits, eviction-during-playback.

## Phase 4 — Optimisation and polish

1. **State/error presentation:** resolving, buffering, unavailable, retry — understandable; UI usable during network failure.
2. **Cache controls (optional):** usage + limits display; safe clear that cannot interrupt active playback; offline downloads kept conceptually separate.
3. **Gapless/crossfade:** separate tasks, not existing capability. `commit_next_track()` returns `false`; custom pipeline stays unless a tested change justifies `playbin3`. Prove end-of-track + ownership first, then evaluate per source type. No feature may assume gapless works.
4. **Offline downloads (only if explicitly scoped):** source permission, lifecycle, user controls, storage accounting, separate deletion rules. Temp cache entries are not guaranteed offline copies.

Plus **benchmark-driven tuning** of earlier phases (indexes, buffer reuse/preallocation, budgets) — each item justified by measurement, not implemented automatically.

**Completion:** storage controls never delete active playback; gapless claims backed by audible-transition tests per source; offline survives cache cleanup and respects permissions.

---

## Application-wide change map

| Area | Now | After |
| --- | --- | --- |
| SongsPage/library browsing | Eager/manual paging, heavy models/widgets | DB keyset pagination, `TrackSummary`, background queries, recycled rows, cached genre counts |
| Search page | Debounce+generation, serialised worker | Bounded concurrent local/remote, cancellation, partial delivery, explicit states |
| Library/remote catalog | Local+remote records | Stable identities; metadata ≠ source resolution |
| Artwork | View + caches | ArtworkService: coalescing, bg decode, resolution-aware keys, safe row delivery |
| Queue views | Occurrence IDs exist | Consistent occurrence editing, Play Next/shuffle/repeat/history semantics |
| Now Playing/controls | Track + controls | Consistent revisioned snapshot: loading/buffering/errors/current occurrence |
| Controller | Coordinates queue/engine/cache | Owns transitions, cancellation, leases, next-track prep |
| Audio engine | Custom GStreamer pipeline | Same pipeline unless tested change justified; authoritative state out |
| Remote cache | RAM/disk, pins, scheduler | Leases, atomic writes, bounds, validation, safe eviction |
| Settings/storage | Existing cache behaviour | Optional usage/clear controls; offline separate |
| MPRIS/PiP/fullscreen | Observe/control playback | Same queue/playback state, no external-player regression |
| Tests/diagnostics | Component tests | Phase 0 benchmarks/tracing + end-to-end lifecycle tests |

## Approved sequence

```
Phase 0: baseline + instrumentation          (mandatory, first)
    ↓
Phase 1: library browsing + search + artwork/metadata
    ↓
Phase 2: authoritative queue + playback state
    ↓
Phase 3: leases, safe cache, queue-aware prefetch
    ↓
Phase 4: benchmark-driven tuning, gapless eval, cache controls, optional offline
```

Phase 0 and expanded Phase 1 are mandatory before queue/caching changes. Phase 2 before aggressive prefetch: know the actual next occurrence before preparing it.

---

## Engineering directive for implementation

1. Audit actual implementation first; source+tests authoritative over docs.
2. Preserve existing services/interfaces/infrastructure; extend, don't duplicate.
3. SongsPage: no eager full-library load; DB keyset pagination; `TrackSummary`; evaluate `GtkListView` recycling; DB/image work off main thread; GTK only on main thread; no widgets created on worker threads.
4. Search: obsolete ≠ blocking newer; bounded concurrency; effective cancellation + generation checks; independent local/remote delivery and pagination; empty ≠ partial failure.
5. Artwork: dedupe, resolution-aware keys, bg decode, no stale callbacks to recycled/destroyed widgets.
6. Queue: preserve occurrence identity; consistent snapshots on every surface.
7. Playback resources: explicit ownership/leases; never evict in-use media.
8. Cache writes/cancellation/eviction/prefetch safe under concurrency; no audio-critical work on unrestricted task queues.
9. No speculative complexity — every substantial optimisation needs measurable justification.
10. Baseline before change; incremental changes; existing tests after each; regression tests for new behaviour; profile after and compare to baseline. Test: rapid search/queue changes, interrupted downloads, artwork failure, eviction during playback, network failure, large libraries, uninterrupted playback while browsing/searching/editing. Preserve MPRIS/PiP/fullscreen/external-player behaviour.

> An optimisation is not complete because code landed — only when tests + measured improvement prove it. Document for each architectural change: why, what it extends/replaces, expected benefit, regression risks.

## Suggested first task

Phase 0 baseline for SongsPage + search specifically:

1. Measure current SongsPage pagination behaviour (widget accumulation? query/materialisation cost? main-thread stalls?).
2. Verify whether an older search can block a newer one despite generation guard.
3. Verify Play Next in queue snapshot and prefetch window.
4. Verify old remote pin release timing vs engine releasing readers.
5. Record baselines: search latency, time-to-first-audio, buffering, transitions.
