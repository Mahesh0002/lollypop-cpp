# Logical Bugs Analysis — Lollypop C++

**Status:** Draft  
**Date:** 2026-12-11  
**Scope:** Backend logic, UI/UX coordination, data integrity

---

## Executive Summary

The codebase is well-structured with clean separation of concerns, but several **user-visible logical bugs** exist, primarily around:

1. **Shuffle/Repeat/Repeat-One UI** — broken in the main transport bar (no "repeat all" button), inconsistent across panels
2. **Play Statistics** — counts loads not plays; ignores external MPRIS sources
3. **Track Identity** — architecture promises fingerprinting; implementation uses only `file_path`
4. **Lyrics Fetching** — `fetch_all_lyrics` re-fetches everything unconditionally

---

## 1. Shuffle / Repeat / Repeat-One — UI/Backend Mismatch

### 1.1 BottomPlayback (main transport bar) — Missing "Repeat All"

**File:** `frontend/src/panels/bottom_playback.cpp`  
**Lines:** 215–220, 341–348

```cpp
// Only TWO buttons created:
shuffle_button_ = make_mode_button("media-playlist-shuffle-symbolic", ...);
loop_button_   = make_mode_button("media-playlist-repeat-song-symbolic", ...); // "Repeat ONE"

// Callback maps loop button to set_repeat_one():
backend->set_repeat_one(gtk_toggle_button_get_active(button));
```

**Bug:** No "Repeat All" (playlist repeat) button exists in the primary transport controls. Users can only toggle Shuffle and Repeat-One.

**Impact:** High — primary playback UI lacks a standard feature.

---

### 1.2 RightNowPlaying — Visual Mutual Exclusivity Broken

**File:** `frontend/src/panels/right_now_playing.cpp`  
**Lines:** 333–353, 979–990

```cpp
// Two SEPARATE toggle buttons:
repeat_button_ = create_icon_button("media-playlist-repeat-symbolic", ...); // "Repeat playlist"
loop_button_   = create_icon_button("media-playlist-repeat-song-symbolic", ...); // "Repeat track"

// Callbacks:
backend->set_repeat(gtk_toggle_button_get_active(button));      // repeat button
backend->set_repeat_one(gtk_toggle_button_get_active(button));  // loop button
```

**Bug:** Backend uses a **tri-state enum** (`RepeatMode::None | Playlist | Track`) where only one mode can be active. But the UI has two independent toggles. When user clicks "Repeat playlist", backend clears "Repeat track", but the loop button **stays visually active** until the `repeat_one_changed` callback fires. Race conditions can leave both buttons lit.

**Impact:** Medium — confusing visual state.

---

### 1.3 FullscreenPlayerPanel — Three Independent Buttons

**File:** `frontend/src/panels/fullscreen_player_panel.cpp`  
**Lines:** 156–178, 267–281, 327–345

Three separate toggle buttons: Shuffle, Repeat, Repeat-One. Each has its own callback (`shuffle_callback_`, `repeat_callback_`, `repeat_one_callback_`). No coordination — clicking Repeat-On does not visually turn off Repeat-One button.

---

### 1.4 Backend Logic (Correct) — Tri-State Enum

**File:** `backend/include/queue_manager.hpp` + `backend/src/controller.cpp`

```cpp
enum class RepeatMode { None, Playlist, Track };

// Controller enforces mutual exclusivity:
void BackendController::set_repeat(bool enabled) {
    if (enabled) queue_manager_->set_repeat(RepeatMode::Playlist);
    else if (queue_manager_->repeat_mode() == RepeatMode::Playlist)
        queue_manager_->set_repeat(RepeatMode::None);
    // emits repeat_changed + repeat_one_changed
}

void BackendController::set_repeat_one(bool enabled) {
    if (enabled) queue_manager_->set_repeat(RepeatMode::Track);
    else if (queue_manager_->repeat_mode() == RepeatMode::Track)
        queue_manager_->set_repeat(RepeatMode::None);
    // emits repeat_changed + repeat_one_changed
}
```

**Correct behavior:** Backend is correct. The bug is purely in UI coordination.

---

### 1.5 MPRIS LoopStatus Mapping (Correct)

**File:** `backend/src/mpris_server.cpp` + `backend/src/controller.cpp:2883`

```cpp
// MPRIS LoopStatus: "None"=0, "Playlist"=1, "Track"=2
mpris_server_->set_loop_state_changed_callback([this](int loop_state) {
    if (loop_state == 1) set_repeat(true);
    else if (loop_state == 2) set_repeat_one(true);
    else { set_repeat(false); set_repeat_one(false); }
});
```

**Correct:** Maps MPRIS 3-state to backend tri-state properly.

---

### 1.6 Fix Strategy

| Panel | Current | Fix |
|-------|---------|-----|
| `BottomPlayback` | Shuffle + Loop(One) | Add Repeat-All button; cycle None → All → One → None on single button (standard UX) |
| `RightNowPlaying` | Repeat + Loop(One) separate | Single 3-state button OR keep two but sync visual state via callbacks |
| `FullscreenPlayerPanel` | 3 separate buttons | Same — single cycle button or sync trio |

**Recommended UX:** Single "Repeat" button cycling through 3 states (icon changes: `media-playlist-repeat-symbolic` → `media-playlist-repeat-song-symbolic` → `media-playlist-repeat-symbolic` with different color). This matches GNOME Music, Apple Music, Spotify.

---

## 2. Play Statistics — Counting Loads, Not Plays

### 2.1 Where Statistics Are Updated

**File:** `backend/src/controller.cpp:2297, 2331–2340`

```cpp
// In start_queue_index() — called when track STARTS LOADING:
audio_engine_->load_track(current_track_.file_path);
audio_engine_->play();
update_play_statistics();  // <-- HERE

void BackendController::update_play_statistics() {
    if (current_track_.id.empty()) return;
    storage_->update_play_count(current_track_.id);   // play_count++
    storage_->update_last_played(current_track_.id);  // last_played = now()
    current_track_.play_count++;
    current_track_.last_played = time(nullptr);
}
```

**Bug:** Called on **load**, not on meaningful play. A 3-second skip increments `play_count`.

---

### 2.2 External MPRIS Playback — Never Counted

**File:** `backend/src/playback_source_manager.cpp` + `backend/src/mpris_manager.cpp`

When `PlaybackSource::External` is active, all playback control delegates to external player via MPRIS. **No call to `update_play_statistics()` exists** for external source.

**Impact:** Plays from Spotify, VLC, etc. controlled via MPRIS are invisible to statistics.

---

### 2.3 No Play History Table

**Schema:** Only `tracks.play_count` (integer) + `tracks.last_played` (timestamp). No per-play timestamps, no completion ratio, no skip detection.

**Impact:** Cannot build "listening dashboard", "yearly recap", "skip analysis", "time-of-day mixes".

---

### 2.4 Fix Strategy

| Issue | Fix |
|-------|-----|
| Count on load | Move to completion callback (GStreamer `EOS` or position ≥ 50% / 30s) |
| External MPRIS | Track position via MPRIS `Position` property; on track change, if played ≥ threshold, call `update_play_statistics()` |
| History table | Add `play_history(track_id, played_at, seconds_played, completed, source)` — Tier 1 feature |

---

## 3. Track Identity — File Path Only, No Fingerprinting

### 3.1 Architecture Promise vs Implementation

**ARCHITECTURE.md §4:**
> "Resilient track identity matching (`path` → `(dev, inode)` → content fingerprint) so playlists and play counts survive directory moves."

**Implementation:** `storage/src/manager.cpp:608`

```sql
ON CONFLICT(file_path) DO UPDATE SET ...
```

**Only `file_path` is the unique key.** Moving a file = new row = lost `play_count`, `liked`, `last_played`, `date_added`.

---

### 3.2 Scanner Cache — mtime+size Only

**File:** `backend/src/library_scanner.cpp:524–540`

```cpp
bool is_file_unchanged(const std::string& file_path) {
    // Checks mtime + size only
    return it->second.mtime == mtime && it->second.size == size;
}
```

No `st_ino` / `st_dev` check. If file is moved and mtime/size unchanged, scanner thinks it's unchanged but storage sees new `file_path`.

---

### 3.3 Fix Strategy

1. **Add `device_id` + `inode` columns to `tracks` table** (or separate `track_identity` table)
2. **On insert:** `stat(file_path)` → store `(dev, inode)` alongside path
3. **On conflict:** First try match by `(dev, inode)`; if not found, fall back to `file_path`
4. **Scanner:** Include `inode`/`dev` in cache key
5. **Content fingerprint** (Tier 2): SHA256 of first 1MB + last 1MB for moved+renamed files

---

## 4. Lyrics Fetching — Redundant/Unbounded Work

### 4.1 `fetch_all_lyrics()` Fetches Everything Unconditionally

**File:** `backend/src/controller.cpp:2150–2220`

```cpp
void BackendController::fetch_all_lyrics(...) {
    // NO check for existing lyrics!
    for (const auto& track : tracks) {
        auto wait = std::make_shared<LyricsFetchWait>();
        lyrics_manager_->request_lyrics(...);  // Fetches even if lyrics exist
        // 30-second timeout PER TRACK
    }
}
```

**Bug:** Unlike `fetch_missing_lyrics()` (which checks `storage_->get_lyrics()` first), this re-fetches for **all tracks**.

**Impact:** 10,000 tracks × 30s timeout = 83 hours worst-case.

---

### 4.2 `fetch_missing_lyrics()` — Double Check

**File:** `backend/src/controller.cpp:2083–2148`

```cpp
// Checks storage first:
bool has_lyrics = false;
{ storage_mutex_; auto existing = storage_->get_lyrics(track.id); has_lyrics = existing && !existing->text.empty(); }
if (has_lyrics) continue;

// But then LyricsManager::request_lyrics() re-checks:
if (!req.embedded_lyrics.empty()) { ... }  // embedded
if (lyrics.text.empty() && !req.file_path.empty()) { ... }  // local .lrc
if (lyrics.text.empty() && fetch_fn_) { ... }  // external
```

**Inefficiency:** Storage check + LyricsManager check = double work. Not a correctness bug but wasteful.

---

### 4.3 Fix Strategy

- `fetch_all_lyrics`: Add `has_lyrics` check (copy from `fetch_missing_lyrics`)
- `fetch_missing_lyrics`: Optionally skip LyricsManager's embedded/local re-check if storage says "has lyrics" (but keep for external fetch updates)
- Add configurable timeout / concurrency limit
- Add progress cancellation token that actually stops in-flight fetches

---

## 5. QueueManager Shuffle Edge Cases

### 5.1 `set_current_index()` Doesn't Re-Anchor Shuffle

**File:** `backend/src/queue_manager.cpp:259–277`

```cpp
bool QueueManager::set_current_index(size_t index) {
    // ...
    if (shuffle_ && !shuffle_dirty_) {
        const auto it = std::find(shuffle_order_.begin(), shuffle_order_.end(), index);
        shuffle_pos_ = it == shuffle_order_.end() ? 0 : distance(...);
    } else {
        shuffle_dirty_ = true;
        shuffle_pos_ = 0;
    }
}
```

**Bug:** When user clicks a track in shuffled queue, `shuffle_pos_` is updated but the **anchor** (current track at position 0 in `shuffle_order_`) is NOT rebuilt. Next `next_index()` advances from the clicked position, but the permutation still has the old track at position 0. This can cause:
- Playing the same track twice (if clicked track was at position 0)
- Skipping tracks

**Fix:** Call `ensure_shuffle_order_locked()` after `set_current_index()` in shuffle mode to re-anchor.

---

### 5.2 `peek_next_index()` Returns nullopt for Shuffle+Repeat-All at Wrap

**File:** `backend/src/queue_manager.cpp:133–140`

```cpp
if (shuffle_) {
    if (shuffle_dirty_ || shuffle_order_.empty()) return std::nullopt;
    size_t pos = shuffle_pos_ + 1;
    if (pos >= shuffle_order_.size()) {
        // "A repeat-all wrap builds a fresh permutation, so the next track is not knowable"
        return std::nullopt;
    }
    return shuffle_order_[pos];
}
```

**Bug:** UI "Next track" preview shows nothing when at end of shuffled permutation with repeat-all on. The comment says it's unknowable because a fresh permutation is generated on wrap — but the current permutation IS known until `next_index()` regenerates it.

**Fix:** Return `shuffle_order_[0]` (the anchored current track) or the first track of the *current* permutation. The fresh permutation only happens on actual wrap.

---

### 5.3 Fresh Permutation on Every Repeat-All Wrap

**File:** `backend/src/queue_manager.cpp:183–192`

```cpp
if (repeat_mode_ == RepeatMode::Playlist) {
    shuffle_dirty_ = true;
    ensure_shuffle_order_locked();  // Generates NEW permutation
    shuffle_pos_ = shuffle_order_.size() > 1 ? 1 : 0;
    current_index_ = shuffle_order_[shuffle_pos_];
}
```

**Design choice:** By design, repeat-all in shuffle mode generates a new shuffle order each cycle. This prevents "same order forever" but means the queue view changes on wrap.

**Note:** Not a bug per se, but worth documenting. Some users expect the same shuffled order to repeat.

---

## 6. Cache Invalidation — Potential Race (Low Risk)

### 6.1 Flow

1. `update_play_statistics()` → `invalidate_read_caches()` (clears `tracks_cache_valid_`)
2. `save_metadata_cache()` → `preload_common_queries()` → reloads from storage if invalid
3. Storage has updated `play_count` (from step 1)

**Appears correct** — invalidation forces reload from DB on next cache save.

**Potential issue:** If `save_metadata_cache()` runs *during* `update_play_statistics()` (between DB update and cache invalidation), it might save stale cache. But both hold different mutexes (`storage_mutex_` vs `read_caches_mutex_`), so no deadlock but possible stale save.

**Fix:** Acquire `read_caches_mutex_` in `update_play_statistics()` before DB update, or use a single mutex for both.

---

## 7. File Watcher — IN_MOVE_SELF Race (Low)

### 7.1 Directory Move Handling

**File:** `backend/src/file_watcher.cpp:249–266`

```cpp
} else if (event->mask & IN_MOVE_SELF) {
    // The watched directory itself was moved.
    // Old watch auto-removed by kernel; re-add for new location.
    std::lock_guard<std::mutex> lock(mutex);
    auto it = wd_to_path.find(event->wd);
    if (it != wd_to_path.end()) {
        path_to_wd.erase(it->second);
        wd_to_path.erase(it);
    }
    if (is_dir) {
        add_watch_locked(full_path, true);  // full_path is OLD path!
        events.push_back(FileEvent{FileEventType::Created, full_path, {}, true});
    }
}
```

**Bug:** `full_path` is constructed from `base_path` (old path) + `event->name` (empty for `IN_MOVE_SELF`). So `full_path` = old path. `add_watch_locked(old_path)` will fail (directory no longer there). The new path is not reported by inotify for `IN_MOVE_SELF`.

**Fix:** Cannot reliably detect new path from `IN_MOVE_SELF` alone. Need to re-scan parent or use `fanotify` (Linux 5.1+). Current approach logs error but continues.

---

## 8. Smart Playlist Criteria — Missing "play_count=0"

### 8.1 Parser Gap

**File:** `storage/src/manager.cpp:1895–1896`

```cpp
} else if (key == "min_play_count") {
    rules.push_back({"tracks.play_count >= ?", value, true});
}
```

**Missing:** No handler for `play_count=0` (or `max_play_count=0`) to mean "never played". `min_play_count=0` currently means "no filter".

**Fix:** Add `key == "max_play_count"` or special-case `min_play_count=0` with explicit "=0" semantics.

---

## 9. External Artwork / Metadata — No Progress Feedback

### 9.1 `apply_local_metadata_pipeline()` / `refresh_album_artwork_from_itunes()`

**File:** `backend/src/controller.cpp:177–190`

These spawn background workers but provide **no progress callback** to UI. User clicks "Refresh Artwork" and sees nothing until done.

---

## 10. MPRIS External Player Control — Capability Sync

### 10.1 `sync_mpris_capabilities()`

**File:** `backend/src/controller.cpp:510–530`

Updates MPRIS `CanGoNext`, `CanGoPrevious`, `CanSeek` based on current playback source. But if external player changes capabilities dynamically (e.g., Spotify disables seek for free tier), Lollypop doesn't re-query.

**Fix:** Periodically re-query or listen to MPRIS `PropertiesChanged` for capability changes.

---

## Summary Table

| # | Component | Bug | Severity | Fix Effort |
|---|-----------|-----|----------|------------|
| 1.1 | BottomPlayback | No "Repeat All" button | **Critical** | Low (add button + cycle logic) |
| 1.2 | RightNowPlaying | Visual mutual exclusivity broken | High | Medium (sync button states) |
| 1.3 | FullscreenPlayerPanel | 3 independent buttons | High | Medium |
| 2.1 | Play Statistics | Counts on load, not play | **Critical** | Medium (GStreamer EOS hook) |
| 2.2 | External MPRIS | Never updates stats | **Critical** | Medium (MPRIS position tracking) |
| 2.3 | No play history | Only totals stored | High | Medium (new table) |
| 3.1 | Track Identity | file_path only, no fingerprint | High | High (schema + scanner + storage) |
| 4.1 | fetch_all_lyrics | Re-fetches everything | Medium | Low (add has_lyrics check) |
| 4.2 | fetch_missing_lyrics | Double embedded/local check | Low | Low |
| 5.1 | set_current_index | Doesn't re-anchor shuffle | Medium | Low (call ensure_shuffle_order) |
| 5.2 | peek_next_index | nullopt at shuffle wrap | Low | Low (return current perm first) |
| 6 | Cache race | Possible stale save | Low | Low (mutex ordering) |
| 7 | IN_MOVE_SELF | Can't detect new path | Low | Medium (fanotify or rescan) |
| 8 | Smart criteria | No "never played" filter | Low | Low (add parser case) |
| 9 | Artwork refresh | No progress feedback | Low | Medium (add callback) |
| 10 | MPRIS capabilities | Static, not dynamic | Low | Medium (PropertiesChanged) |

---

## Recommended Fix Order

1. **Week 1:** Shuffle/Repeat UI (1.1, 1.2, 1.3) — user-facing, high visibility
2. **Week 2:** Play Statistics (2.1, 2.2) — data integrity
3. **Week 3:** Track Identity (3.1) — architectural debt, enables future features
4. **Week 4:** Lyrics Fetching (4.1, 4.2) — performance
5. **Week 5+:** Remaining items

---

## Testing Checklist for Shuffle/Repeat Fix

- [ ] BottomPlayback: Single Repeat button cycles None → All → One → None
- [ ] RightNowPlaying: Repeat button cycles same; Loop button removed or synced
- [ ] FullscreenPlayerPanel: Same cycle button
- [ ] MPRIS: LoopStatus reflects correct state after each click
- [ ] Persistence: Repeat mode saved/restored across restarts
- [ ] Queue view: Shuffle + Repeat-All shows fresh permutation on wrap
- [ ] Keyboard shortcuts: `R` cycles repeat, `S` toggles shuffle
- [ ] Accessibility: Button labels update ("Repeat", "Repeat All", "Repeat One")