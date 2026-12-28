# Remote Backend Fixes for Better UX/UI

## Problem
The application freezes when loading more than ~100 music files from the remote catalogue. The root causes are in the remote fetching backend code.

## Fixes

### Fix 1: Batch file lookups in `RemoteLibraryService::search_tracks` (remote_library_service.cpp)

**Problem:** `search_tracks()` calls `catalogue_->get_file(info.file_sha256)` per track, opening a new SQLite read-only connection per track. With N tracks, this creates N connections and N queries, which freezes the worker thread.

**Solution:** Batch all file lookups using the existing `catalogue_->get_files(shas)` API, which performs a single `WHERE sha256 IN (...)` query over one connection.

**Changed code** (lines ~261-290 in `remote_library_service.cpp`):
- Before: per-track `catalogue_->get_file()` inside the loop + per-track `remote_track_to_track(info)` which internally does another `get_file()` when file is null.
- After: Collect all `file_sha256` values first, then call `catalogue_->get_files(shas)` once. Pass the resulting `RemoteFileInfo*` to `make_remote_track()` which already handles the batched lookup. Remove the redundant per-track `get_file()` call that was inside the loop.

### Fix 2: Add SQL indexes to `RemoteCatalogueManager` for LIKE queries (remote_catalogue.cpp)

**Problem:** `search_tracks(const std::string& query)` uses `LIKE '%query%'` on title/artist/album columns with no database indexes. As the catalogue grows, each search does a full table scan, causing increasing latency.

**Solution:** Add SQLite indexes on `tracks(title)`, `tracks(artist)`, and `tracks(album)` columns. Also consider adding a `tracks_fts` FTS5 virtual table for full-text search, analogous to the local StorageManager.

**Code changes:**
- In `RemoteCatalogueManager` constructor or `validate_database`, add:
  ```sql
  CREATE INDEX IF NOT EXISTS idx_tracks_title ON tracks(title);
  CREATE INDEX IF NOT EXISTS idx_tracks_artist ON tracks(artist);
  CREATE INDEX IF NOT EXISTS idx_tracks_album ON tracks(album);
  ```
- Optionally add FTS5 table `tracks_fts` with content=`tracks` and search on title/artist/album.

### Fix 3: Add limit/offset pagination to `RemoteCatalogueManager::search_tracks` (remote_catalogue.cpp)

**Problem:** The LIKE query has a hardcoded `LIMIT 200` with no way for the caller to request fewer results or page through them. This forces loading many tracks at once.

**Solution:** Add `limit` and `offset` parameters to `search_tracks` so the UI can request e.g. 20 results at a time.

**Changed SQL:**
```sql
SELECT ... FROM tracks t WHERE t.title LIKE ? OR t.artist LIKE ? OR t.album LIKE ? LIMIT ? OFFSET ?;
```
Bind the user-supplied limit/offset instead of the hardcoded 200.

### Fix 4: Add limit/offset to `RemoteLibraryService::search_tracks` (remote_library_service.hpp/cpp)

**Problem:** `search_tracks` doesn't accept limit/offset; always returns all matching tracks (up to 200 from the SQL level). Combined with per-track lookups, this freezes the UI.

**Solution:** Accept `limit` and `offset` parameters; pass them through to `catalogue_->search_tracks(query, limit, offset)`. Cap the default to a reasonable page size (e.g., 20) when called from the UI.

### Fix 5: Cap `get_all_remote_tracks` limit and ensure batched file lookups stay efficient (remote_library_service.cpp)

**Problem:** `get_all_remote_tracks` already caps at `limit = 50` ("Cap a single-shot cloud load to one page"), but the limit check happens after the cap — there's a window where a caller could pass limit > 50 and still get a large page. Also the batch file lookup uses `get_files` which is good, but ensure the limit is enforced before any work.

**Solution:** Keep the 50-limit cap but also ensure that `limit` is clamped before fetching track infos, and that `offset` is respected properly so UI can page: `get_all_remote_tracks(limit=20, offset=0)`, then `get_all_remote_tracks(limit=20, offset=20)`, etc.

### Fix 6: Throttle artwork prefetcher enqueues (remote_artwork_prefetcher.hpp/cpp)

**Problem:** When `get_all_remote_tracks` is called with `prefetch_art=true`, each track enqueues an artwork fetch via `artwork_prefetcher_->enqueue(...)`. With 50+ tracks, this could flood the 2-worker prefetcher queue and cause delays.

**Solution:** In `prefetch_artwork` or the caller, limit enqueues to e.g. first N tracks (those visible in the UI page) and let the rest warm lazily. Or increase the prefetcher's worker count/cache size.

### Fix 7: Avoid double `get_file()` lookup in `search_tracks` path (remote_library_service.cpp)

**Problem:** In `search_tracks`, after `catalogue_->search_tracks(query)` returns `RemoteTrackInfo`, the code calls `remote_track_to_track(info)` (which internally calls `catalogue_->get_file()` when `file` is nullptr), and then **after** that calls `catalogue_->get_file(info.file_sha256)` again. This is a double lookup per track.

**Solution:** Refactor `search_tracks` to use `make_remote_track(info, prefetch_art, cancel)` (or equivalent) which already handles the file lookup once via the batched path. Or pass the `RemoteFileInfo` from the batch lookup into `remote_track_to_track`.

---

## Summary of Files Modified

- `backend/src/remote/remote_library_service.cpp` — Fixes 1, 5, 7
- `backend/src/remote/remote_catalogue.cpp` — Fixes 2, 3
- `backend/include/remote/remote_catalogue.hpp` — No changes needed (interface unchanged)
- `backend/src/remote/remote_artwork_prefetcher.cpp` — Fix 6 (optional)
