# SearchResultsPage — UI/UX Audit & Fix Backlog

Scope: `frontend/src/ui/pages/SearchResultsPage.cpp` (3695 lines), with its header
`include/ui/pages/SearchResultsPage.hpp`, `resources/style.css`, and its integration in
`frontend/src/panels/middle_library.cpp` and `frontend/src/main_window.cpp`.

Focus: UI and UX. Logical/concurrency bugs are listed only where they directly break
on-screen behaviour (wrong GTK API usage, wrong playback queue, layout shifts, dead
controls). Line numbers refer to the audited revision.

The resolving branch `fix/search-results-page-ui-ux` exists solely to fix the items below.

## Fix phases (one at a time)

| Phase | Findings | Goal |
| --- | --- | --- |
| 1 | #1–6 | UI-breaking bugs: invalid GTK casts, header/content overlap, broken Pango markup, debounce/cancellation, programmatic text re-trigger |
| 2 | #7–11 | Search bar & discoverability: initial focus, Ctrl+F/Escape, reachable recent queries/history, loading/cancel affordance, collapsible title, accessible name |
| 3 | #12–16, #33–35 | Header controls & accessibility: real chips/scope semantics, local scope re-render, persistent pills, toggle semantics, `:focus-visible`, compact header |
| 4 | #17–25 | Results presentation & states: Songs header, single loading state, actionable empty/error, responsive grids, lazy artwork, genre counts, cloud playlists, favourite/playing state |
| 5 | #26–29 | Navigation & playback: back from "View all", scroll preservation, correct row→track mapping, feedback for no-op cloud actions |
| 6 | #30–32 | Upload dialog: terminology, dead button, scrollable log/progress/cancel, inline validation |
| 7 | §8 + verification | Remove dead UI code, build/test verification, final review |

Each phase is implemented and committed separately before moving to the next.

---

## 1. UI-breaking bugs (fix first)

1. **Invalid `GTK_ENTRY()` cast on `GtkSearchEntry`** — lines 1357, 1359, 1366.
   In GTK 4 `GtkSearchEntry` derives from `GtkWidget` (it implements `GtkEditable`), not
   `GtkEntry`. Calling `gtk_entry_set_progress_pulse_step` / `gtk_entry_progress_pulse`
   on it triggers a GObject critical or crash on every keystroke. Replace the "spinner"
   with a real `GtkSpinner` in a wrapper box.

2. **Invalid `GTK_TOGGLE_BUTTON()` cast on `GtkCheckButton`** — lines 1481, 1495, 1486,
   and 3491. `GtkCheckButton` is also a direct `GtkWidget` subclass in GTK 4. The filter
   chips and the "Album / playlist" checkbox use toggle-button API and will emit
   criticals/misbehave on every toggle and on config load. Use `gtk_check_button_set_active`
   / `gtk_check_button_get_active`.

3. **Hovering/expanding the sticky header covers the content** — lines 299–316,
   1318–1331; `middle_library.cpp:215–231`. `MiddleLibrary::sync_sticky_header_margin()`
   only runs on page navigation, not when the revealers open on hover or on search state
   changes. So `content_box_`'s top margin stays at the collapsed height while the header
   grows, and the expanded rows overlap the first results row. Sync the margin on
   `notify::child-revealed`, or avoid height-changing reveals on hover.

4. **Match highlighting emits broken Pango markup** — `highlight_query_in_text`, lines
   2588–2615. User text is not escaped with `g_markup_escape_text`, so queries containing
   `<`, `&`, `>` break labels. Also `foreground="@accent_color"` is not a Pango color; use
   a CSS class / `gtk_label_set_attributes` instead. Lowercasing can also change byte
   offsets for some Unicode, corrupting offsets.

5. **Typing latency stacks up** — `on_search_changed` lines 1333–1373 adds a 250 ms
   debounce on top of `GtkSearchEntry`'s own `search-delay` (default 150 ms), so first
   feedback is ~400 ms. Meanwhile `search()` (line 3003) detaches a thread per query with
   a `CancellationToken` that is never cancelled; all workers serialize on
   `g_search_mutex`, so fast typing queues up multiple full remote catalog searches even
   though stale results are dropped. Set `gtk_search_entry_set_search_delay()` to 0 or drop
   the manual timer, and cancel superseded tokens.

6. **Programmatic text updates can re-trigger a search** — `set_search_entry_text`, lines
   470–481. `suppress_search_changed_` is cleared immediately, but
   `GtkSearchEntry::search-changed` is emitted after its delay, so restoring a recent query
   (line 1449) or history (line 2882) can schedule a fresh debounced search later.

## 2. Search bar & discoverability

7. **No focus on entering the search page** and **no keyboard shortcut** to reach it.
   `MiddleLibrary::navigate_to_page("search")` (`middle_library.cpp:393–403`) never calls
   `gtk_widget_grab_focus(search_entry_)`, and `MainWindow::on_key_pressed` has no Ctrl+F
   or `/` handling. Add focus + a Ctrl+F shortcut, and `Escape` to clear/cancel the query.

8. **Recent searches are implemented but unreachable** — `show_recent_queries_popover()`
   (lines 1419–1470) is never called anywhere; there's no history icon button next to the
   entry, so the 15 saved queries and "Clear search history" are dead weight. Same for
   `restore_history()`/`push_history()` (lines 2859–2893).

9. **No loading or cancel affordance during an actual query.** `is_searching_` is cleared
   before `search()` runs (line 1365) and never set in `search()`, so there is no spinner,
   progress indicator, or "Stop" button while the remote catalogue is queried.

10. **The "Search" title label never collapses** (line 179) despite the comment
    "collapsed when searching"; on narrow widths it steals space from the hero entry.

11. **No accessible name on `search_entry_`** — only a placeholder. Add
    `accessibility::set_label()` so screen readers announce it reliably.

## 3. Header controls: chips and pills

12. **Filter chips don't filter anything.** `setup_filter_chips` (lines 1476–1501) creates
    "Local Library", "Cloud Library", "Genres" check buttons, but this page is always
    cloud-only; `on_filter_chip_toggled` (lines 1503–1518) mostly just saves config,
    "Local" and "Genres" are no-ops (genre popover is an empty stub at line 2908), and the
    `icon` parameter is ignored. Either make them real, mutually-exclusive source filters
    or remove them. Having two independent "Local" and "Cloud" checkboxes also allows both
    or neither to be on with no feedback.

13. **"All" and "Songs" pills are the same control** — line 1564 gives `All`
    `SearchSectionType::Songs`, so `on_scope_pill_clicked` (lines 1579–1598) maps it to
    `SearchScope::Songs` and both pills can appear active at once
    (`update_scope_pill_counts`, lines 1645–1675). Users cannot select an "All" combined
    view, which `apply_sectioned_results_enhanced` explicitly admits is unimplemented
    (line 2666).

14. **Switching scope re-runs the whole remote search and resets scroll** — `set_scope()` →
    `search()` (lines 3155–3167) on every pill click, showing skeletons again. Scope should
    be a local re-render of already-fetched results.

15. **Playlists and Genres pills don't update `scope_`** (lines 1581–1597), so active state
    comes only from the stack's visible child, and returning from an album view
    (`go_back_to_search_results`, lines 598–611) restores `config_.scope` (e.g. Songs)
    instead of the section the user was in.

16. **Hover-only reveal of chips, pills, and query label** (lines 230–287) hurts
    discoverability and excludes touch/keyboard users. Keep the scope pills visible (at
    least whenever there are results) and use hover only for optional extras.

## 4. Results presentation and states

17. **Missing section header for Songs.** `create_section_header` is called for
    Albums/Artists/Playlists/Genres but not Songs (`render_songs_section`, lines
    1935–1959), so the "All" view opens with an unlabeled song list while the
    `.search-track-columns-header` container styled in CSS (`style.css:2378`) stays empty.
    Add title, count, and View All for Songs.

18. **Loading state is misleading.** `search()` shows skeletons for *all* sections (lines
    2983–2994) even though `section.visible` is always true and only one stack page is
    visible; `show_browse_mode` always sets `"Loading…"` (line 516) even for cached/empty/
    error states and leaves it behind when `show_cloud_empty_state` switches content. Show
    one loading state for the active view only.

19. **Empty/error states aren't actionable.** `show_cloud_empty_state` (lines 3131–3149)
    and `show_empty_state` (lines 3624–3643) only show text — no "Retry", "Refresh
    catalogue", "Open settings", or recent-query suggestions when cloud is
    disabled/unsynced or a query returns nothing. Two parallel empty-state mechanisms
    (global `empty_state_` plus per-section `section.empty_state`) also duplicate each other.

20. **Fixed grid sizing / non-responsive browse grid.** Search grid uses `min 3 / max 8`
    (lines 977–978) but tiles request 300 px; browse grid hardcodes 5 columns (lines
    433–434). Neither adapts well to narrow windows or sidebars.

21. **Lazy artwork loading is effectively broken** — `connect_tile_scroll_lazy_loading` /
    `update_visible_artwork_for_section` (lines 1878–1929). The lambda always passes
    `SearchSectionType::Albums` even for Artists, hardcodes 6 columns and 320 px rows
    regardless of the 3–8 column grid, and `g_object_ref(adjustment)` is never balanced
    (plus a new `value-changed` handler on every render). Visible tiles can show blank
    artwork.

22. **Genre tiles always say "0 albums"** — `extract_genres_from_tracks` leaves
    `album_count = 0` (line 2577), used in the subtitle at line 2123. Either compute
    unique albums or drop the count.

23. **Playlist results come from the local DB on the UI thread** —
    `extract_playlists_from_tracks` (lines 2535–2557) ignores `tracks` and calls
    `library_service_->get_all_playlists()` synchronously inside result application, mixing
    local playlists into cloud-only results.

24. **Album favourite state never works on search results.** `favourite_album_ids_` is
    never populated, and `extract_albums_from_tracks` invents
    `album.id = "album||artist"` (line 2488), so the heart icon is always empty and
    toggling it writes a synthetic ID that won't match real albums elsewhere.

25. **Search-result tiles look inactive for the currently playing item.** Tiles have
    `set_playing`/`refresh_play_icon`, but neither `populate_album_tiles` nor
    `populate_artist_tiles` nor `populate_track_rows` sets the playing state on render;
    only browse tiles sync favourite state locally (lines 760–766).

## 5. Navigation and playback UX

26. **No back button from "View all" browse sub-pages.** `show_browse_mode` (lines
    483–519) hides all other landing sections and the "View all" buttons but adds no
    "← Back" / breadcrumb; the only way back to Landing is to clear the entry.

27. **Back from inline album view loses scroll position.** `go_back_to_search_results`
    (line 615) calls `show_browse_mode(browse_mode_)`, which re-fetches from offset 0 and
    resets scroll, instead of just switching content back to `browse_page_`. Also
    `render_album_tracks` (lines 670–678) appends the "No tracks available" label to
    `album_tracks_page_` without removing previous ones, so repeated empty albums stack
    duplicate messages.

28. **Clicking a row can play the wrong track.** On Landing, `load_browse_page` overwrites
    `p->tracks` with the "All Music" page (lines 716–721) while `browse_create_rows_chunk`
    (lines 855–863) assigns row indices starting at 0 for both "Recently played" and "All
    Music" against that single `result_track_ids_` vector. In album view,
    `on_track_played(t, i)` uses the resolved-track index while `result_track_ids_` is
    `album.track_ids`, whose order is not guaranteed to match `get_tracks_by_ids`.

29. **Artist/album actions silently do nothing on cloud results.** Shuffle, Add to queue,
    Add to playlist (lines 1745–1770, 1827–1860) call
    `library_service_->get_tracks_by_artist` (local DB) or use synthetic album IDs;
    `on_artist_clicked` passes `artist.id = artist.name` to `open_artist_detail` (line
    2188), which expects a real ID. Give no-op actions feedback or disable them for remote
    items.

## 6. Upload dialog

30. **Confusing terminology and a dead button.** Header tooltip says "Download and publish
    tracks to the cloud library" (line 215), dialog says "Upload to Cloud Library", primary
    button says "Upload to Cloud", and a permanently disabled "Published to Cloud" button
    (lines 3336–3341) just takes space.

31. **Raw log in a growing label, no progress or cancel.** `append_upload_log` (lines
    3379–3388) concatenates up to 2000 chars of script output into a `GtkLabel` and calls
    `gtk_window_present` on every line (stealing focus repeatedly). There's no scrollable
    log, progress bar, success/failure icon, or cancel button for the long-running detached
    thread; the dialog also has no transient parent.

32. **Inline validation missing.** Empty URL appends "Error: …" to the log (line 3482);
    use inline entry error state + accessible alert and keep the primary button disabled
    until input is valid.

## 7. Accessibility and polish

33. **No toggle semantics on scope pills/filter chips** — active state is a CSS class only
    (lines 1671–1675), so assistive tech cannot announce the selected scope. Use
    `GtkToggleButton`/`GtkCheckButton` or set accessible states, and add
    `accessibility::set_label()` for icon-bearing pills.

34. **No `:focus-visible` treatment for the new search-specific controls**
    (`.search-scope-pill`, `.search-filter-chip`, `.search-header-upload`) comparable to
    the rest of `style.css`; keyboard navigation through the header is hard to follow.

35. **Sticky header is tall when expanded** — up to four stacked rows plus progress wave,
    and `sync_sticky_header_margin` runs only on navigation (already noted in #3), so small
    windows lose a lot of vertical space.

## 8. Unfinished / dead UI code worth removing or completing

`render_top_result_hero` (line 2250, never called), `top_results_` (line 2656),
`setup_search_header` (declared only), `update_scope_pills_for_scope` (empty body, line
1029), `setup_genre_filter_popover`/`rebuild_genre_filter` (stubs, lines 2908–2917),
`on_debounce_timeout` (unused, line 3027), `reattach_sticky_header` (no-op, line 3692),
`upload_publish_btn_`, and `songs_` / `track_ids_for_album` / `track_ids_for_artist` /
`track_index_of` (never populated). Cleaning these up will make the page's actual UI flow
much easier to reason about.
