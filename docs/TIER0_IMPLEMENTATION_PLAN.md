# Tier 0 Implementation Plan: High-Impact, No-Schema-Change Features

**Status:** Draft  
**Target:** v0.x (next minor release)  
**Author:** Implementation planning  
**Date:** 2026-12-11

---

## Overview

This plan covers 10 features that require **zero schema migrations** and leverage existing data (`play_count`, `last_played`, `date_added`, `liked`, `genre`, `year`, `favorite`, `duration`) and existing query APIs. All work is confined to:

- `storage/include/manager.hpp` + `storage/src/manager.cpp` — new query methods
- `backend/include/controller.hpp` + `backend/src/controller.cpp` — pass-through + cache invalidation
- `include/services/ILibraryService.hpp` — interface additions
- Frontend pages/components in `frontend/src/ui/pages/` + `frontend/src/ui/components/` — new pages, Home sections, Songs column/sort
- Navigation registration in `frontend/src/panels/middle_library.cpp` + sidebar items

Each feature is independent; they can be merged in any order.

---

## Feature 1 — Top Tracks / Top Artists / Top Albums ("Most Played")

### Goal
Dedicated library pages showing most-played tracks, artists, and albums with play-count badges.

### Data & Queries
| Entity | SQL (conceptual) | Existing helper |
|---|---|---|
| Tracks | `SELECT * FROM tracks WHERE play_count > 0 ORDER BY play_count DESC LIMIT ?` | `get_tracks_paginated(sort="play_count", ascending=false)` |
| Artists | `SELECT a.*, SUM(t.play_count) AS total_plays FROM artists a JOIN artist_albums aa ON a.id=aa.artist_id JOIN album_tracks at ON aa.album_id=at.album_id JOIN tracks t ON at.track_id=t.id GROUP BY a.id ORDER BY total_plays DESC LIMIT ?` | **new** |
| Albums | `SELECT al.*, SUM(t.play_count) AS total_plays FROM albums al JOIN album_tracks at ON al.id=at.album_id JOIN tracks t ON at.track_id=t.id GROUP BY al.id ORDER BY total_plays DESC LIMIT ?` | **new** |

### Code Changes

**storage/include/manager.hpp**
```cpp
// New methods
std::vector<Track> get_top_tracks(int limit = 50);
std::vector<Artist> get_top_artists(int limit = 50);  // returns Artist with synthetic play_count field
std::vector<Album> get_top_albums(int limit = 50);    // returns Album with synthetic play_count field
```

**storage/src/manager.cpp** — implement with single-query aggregates; reuse `Track`/`Album`/`Artist` structs (add transient `play_count` via `std::optional<int>` or parallel vector).

**backend/include/controller.hpp** — pass-through:
```cpp
std::vector<Track> get_top_tracks(int limit = 50) override;
std::vector<Artist> get_top_artists(int limit = 50) override;
std::vector<Album> get_top_albums(int limit = 50) override;
```

**include/services/ILibraryService.hpp** — same signatures (pure virtual).

**Frontend:**
- New pages: `TopTracksPage.cpp/.hpp`, `TopArtistsPage.cpp/.hpp`, `TopAlbumsPage.cpp/.hpp` (reuse `AlbumsPage`/`ArtistsPage` patterns, add play-count column/badge).
- Register in `MiddleLibrary::create_placeholder_pages()` with IDs `"top-tracks"`, `"top-artists"`, `"top-albums"`.
- Sidebar: add three items under a new "Top Charts" section or as sub-items of Songs/Albums/Artists.

### Effects
- Users get instant "most played" views without any new data collection.
- Reuses existing keyset pagination infrastructure.

### Passing Criteria
- [ ] Pages load in <200 ms for 10k-track library (keyset pagination).
- [ ] Sort by play_count works and persists across navigation.
- [ ] Play count badge visible on each row/tile.
- [ ] Keyboard navigation + accessibility labels present.

---

## Feature 2 — Recently Played Page

### Goal
Full paginated page (not just 20-item Home strip) showing tracks ordered by `last_played DESC`.

### Data & Queries
`StorageManager::get_recently_played(limit)` already exists → just needs pagination support.

### Code Changes

**storage/include/manager.hpp**
```cpp
// Extend existing method with keyset pagination
std::vector<Track> get_recently_played_paginated(int limit, int64_t last_played_before = 0, const std::string& last_id = "");
```

**storage/src/manager.cpp** — keyset version: `WHERE last_played > 0 AND (last_played < ? OR (last_played = ? AND id > ?)) ORDER BY last_played DESC, id DESC LIMIT ?`.

**backend + ILibraryService** — pass-through.

**Frontend:**
- New `RecentlyPlayedPage` (reuses `SongsPage` layout, sort fixed to `last_played` descending, no sort UI).
- Register as `"recently-played"`.
- Sidebar item: "Recently Played" (icon: `history-symbolic`).

### Effects
- Complete listening history browser, not just a snippet.

### Passing Criteria
- [ ] Infinite scroll / "Load more" works to end of history.
- [ ] Empty state when no plays recorded.
- [ ] "Clear history" action (deletes `last_played` values or new `play_history` rows — Tier 1; for now, Tier 0 can set `last_played=0` for selected tracks via multi-select).

---

## Feature 3 — Listening Time Totals

### Goal
Display "You've listened for X hours Y minutes" in Home page header / profile / settings.

### Data & Query
```sql
SELECT SUM(play_count * duration) FROM tracks WHERE play_count > 0;
```

### Code Changes

**storage/include/manager.hpp**
```cpp
int64_t get_total_listening_seconds() const;  // returns seconds
```

**storage/src/manager.cpp** — single aggregate query.

**backend + ILibraryService** — pass-through.

**Frontend:**
- `HomePage.cpp`: add a summary card at top of Home (or in sidebar footer) showing formatted time.
- Format: `format_duration(seconds)` → "42 h 17 m", "3 d 5 h", etc.

### Effects
- Zero-cost delight metric; encourages engagement.

### Passing Criteria
- [ ] Updates in real-time after a track finishes (listen to `library_changed` callback).
- [ ] Correct across library rescans (play_count persists).
- [ ] Format localizes (uses `g_date_time_format` or custom).

---

## Feature 4 — Genre Distribution (% of Plays per Genre)

### Goal
Visual breakdown: "Rock 34%, Electronic 22%, Hip-Hop 18%..." — usable as a Home section or dedicated page.

### Data & Query
```sql
SELECT g.genre, SUM(t.play_count) AS plays
FROM track_genres g
JOIN tracks t ON g.track_id = t.id
WHERE t.play_count > 0
GROUP BY g.genre
ORDER BY plays DESC;
```
+ hierarchy rollup via `genre_edges` (recursive CTE) — already exists in `get_genre_descendants()`.

### Code Changes

**storage/include/manager.hpp**
```cpp
struct GenreStat { std::string genre; int64_t play_count; double percentage; };
std::vector<GenreStat> get_genre_play_distribution(bool include_hierarchy = true);
```

**storage/src/manager.cpp** — CTE for hierarchy rollup if `include_hierarchy`.

**backend + ILibraryService** — pass-through.

**Frontend:**
- New `GenreDistributionPage` (pie/donut chart using GSK or simple horizontal bars).
- Or: Home section "Your Genres" showing top 5 + "View all" → page.

### Effects
- Visual identity of taste; no external API.

### Passing Criteria
- [ ] Percentages sum to 100% (rounding adjusted).
- [ ] Hierarchy toggle works (parent genre absorbs children).
- [ ] Click genre → navigates to `GenreDetailPage` filtered to that genre.

---

## Feature 5 — Rediscover / Forgotten Favourites

### Goal
Smart playlist / section: liked tracks not played in 90+ days, ranked by `play_count DESC`.

### Data & Query
```sql
SELECT * FROM tracks
WHERE liked = 1 AND last_played > 0 AND last_played < (strftime('%s','now') - 90*86400)
ORDER BY play_count DESC LIMIT 50;
```

### Code Changes

**storage/include/manager.hpp**
```cpp
std::vector<Track> get_forgotten_favourites(int limit = 50, int days_threshold = 90);
```

**storage/src/manager.cpp** — parameterized threshold.

**backend** — pass-through + smart criteria string: `"liked=1;max_days_since_played=90"` (extend `rebuild_smart_playlists` parser).

**Frontend:**
- Home section "Rediscover" (uses `create_section` like "Recently Added").
- Smart playlist template: add to "Create Smart Playlist" dialog presets.

### Effects
- Resurfaces loved-but-neglected music.

### Passing Criteria
- [ ] Threshold configurable via smart criteria (not hardcoded).
- [ ] Empty state: "No forgotten favourites — keep listening!"
- [ ] Plays from external MPRIS source update `last_played` (Tier 1; for Tier 0, only internal plays count).

---

## Feature 6 — Decade & Auto-Mixes from Smart Criteria

### Goal
Preset smart playlists: "1990s", "2000s", "Never Played", "High Rotation (50+ plays)".

### Data & Queries
Already supported by existing smart criteria parser:
- `min_year=1990;max_year=1999`
- `min_play_count=50`
- `min_play_count=0` (or special handling for `play_count=0`)

### Code Changes

**storage/src/manager.cpp** — parser already handles `min_year`, `max_year`, `min_play_count`. Add `play_count=0` special case (currently `min_play_count=0` means "no filter").

**Frontend:**
- "Create Smart Playlist" dialog: add preset buttons for Decades (60s–2020s), "Never Played", "Heavy Rotation".
- Home sections: "90s Mix", "Never Played" (optional).

### Effects
- Instant curated mixes without manual curation.

### Passing Criteria
- [ ] Presets create valid smart playlists that auto-update on scan.
- [ ] "Never Played" correctly excludes `play_count > 0`.
- [ ] Decade playlists include tracks with `year` in range.

---

## Feature 7 — Library Health Audit

### Goal
Settings panel showing actionable issues:
- Tracks missing genre / year / artwork
- Duplicate titles (same title + artist + duration)
- Zero-duration files
- Albums without artwork

### Data & Queries
All metadata-only `SELECT COUNT(*)` with `WHERE` clauses.

### Code Changes

**storage/include/manager.hpp**
```cpp
struct LibraryHealthReport {
    int tracks_missing_genre;
    int tracks_missing_year;
    int tracks_missing_artwork;
    int tracks_zero_duration;
    int duplicate_track_groups;  // count of (title, artist, duration) groups with >1 track
    int albums_missing_artwork;
    int artists_missing_artwork;
};
LibraryHealthReport get_library_health() const;
```

**storage/src/manager.cpp** — 7 aggregate queries (can be one multi-result query).

**backend + ILibraryService** — pass-through.

**Frontend:**
- New page `LibraryHealthPage` in Settings stack.
- Each row: issue + count + "Fix" button (opens relevant filtered Songs page or artwork fetcher).
- "Re-scan library" button at bottom.

### Effects
- Helps users clean metadata; drives artwork fetcher usage.

### Passing Criteria
- [ ] Counts accurate after full scan.
- [ ] "Fix" navigates to correct filtered view.
- [ ] Runs in <1 s on 50k tracks.

---

## Feature 8 — "Never Played" Filter / Sort in Songs

### Goal
Songs page: filter toggle "Never Played" + sort by play_count (ascending puts never-played first).

### Code Changes

**storage/include/manager.hpp**
```cpp
// Extend get_tracks_paginated filter options
enum class PlayCountFilter { All, NeverPlayed, Played };
std::vector<Track> get_tracks_paginated(int limit, const std::string& sort_key,
                                        bool ascending, const std::string& genre_filter,
                                        PlayCountFilter play_filter = PlayCountFilter::All,
                                        int64_t last_sort_value = 0, const std::string& last_id = "");
```

**storage/src/manager.cpp** — add `AND play_count = 0` or `AND play_count > 0` to WHERE clause.

**backend + ILibraryService** — pass-through.

**Frontend (`SongsPage.cpp`):**
- Toolbar: filter chip "Never Played" (toggle).
- Sort: "Plays" column already exists → ascending = never-played first.

### Effects
- Discovery of unheard library tracks.

### Passing Criteria
- [ ] Filter combines with genre filter + sort.
- [ ] Pagination works with filter active.
- [ ] State persists across navigation (URL-like or session restore).

---

## Feature 9 — New This Week Section

### Goal
Home section showing tracks added in last 7 days, ordered by `date_added DESC`.

### Data & Query
```sql
SELECT * FROM tracks
WHERE date_added > (strftime('%s','now') - 7*86400)
ORDER BY date_added DESC LIMIT 20;
```

### Code Changes

**storage/include/manager.hpp**
```cpp
std::vector<Track> get_new_this_week(int limit = 20, int days = 7);
```

**storage/src/manager.cpp** — parameterized.

**Frontend:**
- `HomePage::create_album_section("New This Week", ...)` or track section.
- Auto-refresh on `library_changed`.

### Effects
- Highlights fresh imports.

### Passing Criteria
- [ ] Updates immediately after scan completes.
- [ ] Respects `date_added` (not file mtime).

---

## Feature 10 — Favourite Albums/Artists Ranked by Engagement

### Goal
"Top Favourite Albums" and "Top Favourite Artists" — only `favorite=1` albums / liked artists, ranked by total play count.

### Data & Queries
```sql
-- Albums
SELECT al.*, SUM(t.play_count) AS plays
FROM albums al
JOIN album_tracks at ON al.id = at.album_id
JOIN tracks t ON at.track_id = t.id
WHERE al.favorite = 1
GROUP BY al.id
ORDER BY plays DESC;

-- Artists (via liked tracks or favourite albums)
SELECT ar.*, SUM(t.play_count) AS plays
FROM artists ar
JOIN artist_albums aa ON ar.id = aa.artist_id
JOIN album_tracks at ON aa.album_id = at.album_id
JOIN tracks t ON at.track_id = t.id
WHERE t.liked = 1
GROUP BY ar.id
ORDER BY plays DESC;
```

### Code Changes

**storage/include/manager.hpp**
```cpp
std::vector<Album> get_favourite_albums_ranked(int limit = 50);
std::vector<Artist> get_top_liked_artists(int limit = 50);
```

**Frontend:**
- `FavouriteAlbumsPage` already exists → add ranking sort option.
- New section/page for "Top Liked Artists".

### Effects
- Surfaces favourites you actually listen to vs. just marked.

### Passing Criteria
- [ ] Albums with 0 plays appear last.
- [ ] Click → detail page works.

---

## Cross-Cutting Implementation Notes

### Cache Invalidation
All new queries read from `tracks`/`albums`/`artists` tables. Existing `invalidate_read_caches()` in `BackendController` (called on scan complete, track update, like toggle) already covers them. No new invalidation needed.

### Pagination Pattern
Follow `SongsPage` keyset pattern:
- `generation_` counter incremented on filter/sort change.
- `last_sort_value` + `last_id` passed to next page request.
- `TrackListMetrics::kPageSize = 30` rows per fetch.

### Accessibility
- Every new page: `gtk_accessible_update_property` for role, label.
- Column headers: `GTK_ACCESSIBLE_ROLE_COLUMN_HEADER`.
- Play count cells: `aria-label="Played 42 times"`.

### Testing
Add to `tests/test_storage.cpp`:
```cpp
TEST(StorageManager, TopTracks_ReturnsCorrectOrder) { ... }
TEST(StorageManager, RecentlyPlayed_PaginationWorks) { ... }
TEST(StorageManager, GenreDistribution_SumsTo100) { ... }
TEST(StorageManager, LibraryHealth_CountsMatch) { ... }
```

Run: `ctest -R test_storage --output-on-failure`

### Documentation
Update `ARCHITECTURE.md` §12 Extension Points with new query examples.
Update `README.md` feature list.

---

## Dependency Graph & Suggested Merge Order

```
1. Top Tracks/Artists/Albums (core queries)
2. Recently Played Page (pagination extension)
3. Listening Time Totals (single aggregate)
4. Genre Distribution (CTE + hierarchy)
5. Never Played Filter (SongsPage filter)
6. New This Week (Home section)
7. Rediscover (smart criteria + Home section)
8. Decade/Auto-Mix Presets (smart criteria UI)
9. Favourite Albums/Artists Ranked (reuses 1)
10. Library Health Audit (Settings page)
```

Features 1–3 are pure backend + one frontend page each.  
Features 4–6 add Home sections.  
Features 7–10 add smart-criteria presets + Settings page.

---

## Acceptance Checklist (Definition of Done)

| Item | Required |
|---|---|
| All 10 features implemented and merged | ✅ |
| `ctest` passes (including new storage tests) | ✅ |
| No schema migration (`PRAGMA user_version` unchanged) | ✅ |
| Cold-start latency unchanged (benchmark) | ✅ |
| Memory RSS increase < 5 MB | ✅ |
| Accessibility audit: `axe-core` or manual tab-through | ✅ |
| RTL layout verified | ✅ |
| HiDPI 150%/200% verified | ✅ |
| `clang-tidy` clean on new files | ✅ |
| `README.md` + `ARCHITECTURE.md` updated | ✅ |

---

## Out of Scope (Tier 1+)

- Accurate play counting (50% completion threshold) — needs `play_history` table.
- External MPRIS source play counting — needs source-aware `update_play_statistics`.
- Yearly recap / Wrapped — needs history timestamps.
- Last.fm scrobbling — needs OAuth + network.
- Cross-device sync — needs server + conflict resolution.

These are explicitly **not** part of Tier 0.

---

## Appendix: File Touch Map

```
storage/
  include/manager.hpp          +10 method declarations
  src/manager.cpp              +10 implementations (~250 LOC)

backend/
  include/controller.hpp       +10 pass-through declarations
  src/controller.cpp           +10 implementations + cache invalidation (trivial)

include/services/
  ILibraryService.hpp          +10 pure virtual declarations

frontend/
  src/ui/pages/
    TopTracksPage.{hpp,cpp}    new
    TopArtistsPage.{hpp,cpp}   new
    TopAlbumsPage.{hpp,cpp}    new
    RecentlyPlayedPage.{hpp,cpp} new
    GenreDistributionPage.{hpp,cpp} new
    LibraryHealthPage.{hpp,cpp} new
  src/ui/components/
    HomePage.cpp               +4 sections + listening time card
    SongsPage.cpp              + filter chip + sort handling
  src/panels/
    middle_library.cpp         +7 page registrations
    apple_sidebar.cpp          +3-5 nav items
  src/main_window.cpp          (no changes expected)

tests/
  test_storage.cpp             +4 test cases
```

Estimated total new code: ~1,200 LOC (backend + frontend).