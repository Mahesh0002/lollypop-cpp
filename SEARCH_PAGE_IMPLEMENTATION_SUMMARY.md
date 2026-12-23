# Search Page Implementation - Complete Summary

## Overview
This document consolidates all implementation plans for transforming the SearchResultsPage into a feature-rich, visually appealing, and fully usable search experience — **using only existing frontend components and patterns** from the Lollypop C++ codebase.

---

## Document Index

| Part | File | Focus |
|------|------|-------|
| 1 | `SEARCH_PAGE_IMPLEMENTATION_PLAN.md` | Header types, constructor, setup_ui, stack |
| 2 | `SEARCH_PAGE_IMPL_PART2.md` | Sticky header, filter chips, scope pills, stack sections |
| 3 | `SEARCH_PAGE_IMPL_PART3.md` | Search logic, debounce, recent queries, results extraction |
| 4 | `SEARCH_PAGE_IMPL_PART4.md` | Albums/Artists sections with lazy loading |
| 5 | `SEARCH_PAGE_IMPL_PART5.md` | Songs section (full TrackRow), Playlists, Genres, Hero, ProgressWave |
| 6 | `SEARCH_PAGE_IMPL_PART6.md` | Config persistence, history, MiddleLibrary, CSS |

---

## Component Reuse Matrix (Zero New Components)

| Search Feature | Reused Component | Source Page |
|----------------|------------------|-------------|
| Album tiles (300px grid) | `AppleAlbumTile` | AlbumsPage, HomePage, GenreDetailPage |
| Artist tiles (300px grid) | `AppleArtistTile` | ArtistsPage |
| Genre tiles (180px grid) | `AppleAlbumTile` | GenresPage, GenreDetailPage |
| Playlist tiles (160px grid) | `PlaylistItem` | PlaylistsPage |
| Song rows (full columns) | `TrackRow` | SongsPage, AlbumDetailPage, ArtistDetailPage |
| Track columns (sort/resize/visibility) | `SongsPage` column logic | SongsPage |
| Genre filter popover | `SongsPage` genre picker | SongsPage |
| Section headers + View All | `HomePage` section pattern | HomePage |
| Top result hero (500px) | `AlbumDetailPage` hero | AlbumDetailPage |
| Related albums (112px scrim) | `ArtistDetailPage` related | ArtistDetailPage |
| About/Facts grid | `ArtistDetailPage` facts | ArtistDetailPage |
| ProgressWave | `ProgressWave` | RemotePlayerPage, NowPlayingPanel |
| EqualizerIndicator | `EqualizerIndicator` | TrackRow, AppleAlbumTile |
| SyncedLyricsView | `SyncedLyricsView` | RemotePlayerPage, FullscreenPlayer |
| Context menus (all types) | Existing in each component | Universal |
| EmptyState / ErrorState / LoadingState | Shared components | All pages |
| ArtworkView (lazy, cached) | `ArtworkView` | Universal |
| PlaylistDialogs | `PlaylistDialogs` | PlaylistsPage, LikedMusicPage |
| ThemeManager (artwork tint) | `ThemeManager` | SettingsPage, AlbumDetailPage |
| Config persistence (GKeyFile) | `SongsPage` pattern | SongsPage, SettingsPage |
| History + scroll restoration | `MiddleLibrary` | MiddleLibrary |
| Sticky header overlay | `MiddleLibrary` + `SongsPage` | MiddleLibrary, SongsPage |

---

## Implementation Phases

### Phase 1: Core Architecture (P0) - ~400 lines
- [ ] SearchResultsPage.hpp: New types, members, methods
- [ ] Constructor/destructor: config load, cleanup
- [ ] setup_ui(): Sticky header, filter chips, scope pills, GtkStack
- [ ] MiddleLibrary integration: sticky header overlay

### Phase 2: Search Input & Results (P0) - ~500 lines
- [ ] Hero search entry with spinner + recent queries popover
- [ ] Filter chips (Local/Cloud/Genres)
- [ ] Scope pills with badges + counts
- [ ] Debounced search with generation guards
- [ ] Enhanced results extraction (albums, artists, playlists, genres)

### Phase 3: Albums/Artists Sections (P0) - ~400 lines
- [ ] AppleAlbumTile grid (3-8 cols, 300px responsive)
- [ ] AppleArtistTile grid (identical)
- [ ] Scroll-adjusted lazy artwork loading
- [ ] Hover scrim + play button + favourite + context menu
- [ ] Section headers with View All + counts + sort menus

### Phase 4: Songs Section (P0) - ~600 lines
- [ ] Full TrackRow with 11 configurable columns
- [ ] Column drag-resize + visibility menu + sort
- [ ] Genre filter popover (searchable)
- [ ] Lazy pagination (50/page, scroll-triggered)
- [ ] Query highlighting in all labels
- [ ] Play/Shuffle section actions

### Phase 5: Playlists/Genres/Hero (P1) - ~300 lines
- [ ] PlaylistItem grid with context menu
- [ ] Genre tiles (180px) + chips alternative
- [ ] Top result hero (500px artwork + metadata + actions)
- [ ] Related albums grid (112px) for artists

### Phase 6: Progress Wave & Polish (P1) - ~200 lines
- [ ] ProgressWave in sticky header when playing
- [ ] EqualizerIndicator on playing tiles/rows
- [ ] SyncedLyricsView integration (optional tab)
- [ ] Loading skeletons (shimmer)
- [ ] Per-section empty/error states

### Phase 7: Persistence & A11y (P2) - ~150 lines
- [ ] search.ini config (scope, sort, columns, genre, recent queries)
- [ ] History navigation with scroll restoration
- [ ] Focus rings, reduced motion, keyboard nav
- [ ] Screen reader labels

### Phase 8: CSS & Theming (P2) - ~200 lines
- [ ] style.css: search page classes
- [ ] apple_ui.css: Apple-style overrides
- [ ] Artwork tint from top result

---

## Key Implementation Patterns

### 1. Section Data Structure
```cpp
struct SectionData {
    SearchSectionType type;
    GtkWidget* container;      // FlowBox or ListBox
    GtkWidget* header;         // Section header
    GtkWidget* empty_state;    // Per-section EmptyState
    GtkWidget* loading_skeleton;
    bool visible;
    // Component vectors...
};
```

### 2. Generation Guards (Stale Result Prevention)
```cpp
// In search worker thread:
uint64_t generation = ++current_generation_;
// In idle callback:
if (generation != current_generation_) return; // Stale
```

### 3. Lazy Artwork Loading
```cpp
// Connect to scrolled window adjustment
// Update visible range ±1 row on scroll
tile->set_artwork_visible(in_viewport);
```

### 4. Query Highlighting
```cpp
// Pango markup in labels:
gtk_label_set_markup(label, "<span weight=\"bold\" foreground=\"@accent_color\">query</span>");
```

### 5. Config Persistence (GKeyFile)
```cpp
// ~/.config/lollypop-cpp/search.ini
[search]
scope = "songs"
sort_column = "artist"
col_artist = true
colwidth_artist = 200
recent_queries = ["query1","query2"]
```

---

## Testing Checklist (Critical Path)

| Feature | Test |
|---------|------|
| **Empty query** | Shows cloud library browse mode |
| **Query "test"** | Results in all 6 sections |
| **Scope pills** | Switch correctly, persist restart |
| **Column sort** | Click header → sort indicator → persist |
| **Column resize** | Drag edge → adjacent columns adjust → persist |
| **Column visibility** | Menu → toggle → persist |
| **Genre filter** | Popover → search → filter → persist |
| **Album tiles** | Hover → scrim+play → click → AlbumDetail |
| **Artist tiles** | Hover → scrim+play → click → ArtistDetail |
| **TrackRow** | Play → equalizer → like → context menu |
| **Playlist items** | Context → rename/delete |
| **Genre tiles** | Click → GenreDetailPage |
| **Top hero** | Appears for strong match |
| **Progress wave** | Shows when playing from search |
| **Query highlight** | Bold accent in all labels |
| **Recent queries** | Dropdown → click → search |
| **History back** | Restores query + scroll |
| **Config persist** | search.ini updated |
| **Sticky header** | Pinned during scroll |
| **Artwork tint** | Header + buttons tinted |
| **Dark/light** | All colors semantic |
| **Reduced motion** | Animations disabled |
| **Keyboard** | Arrows, Enter, Escape work |
| **Focus rings** | Visible on all interactive |
| **Lazy loading** | Artwork loads on scroll |
| **Pagination** | Load more at bottom |
| **Cloud badge** | ☁ on remote tracks |
| **Upload dialog** | Works |
| **Empty states** | Per-section |
| **Skeletons** | Shimmer while loading |
| **Error + retry** | Works |

---

## File Change Summary

| File | Lines Added | Lines Modified | Type |
|------|-------------|----------------|------|
| `frontend/include/ui/pages/SearchResultsPage.hpp` | 180 | 20 | Types, members, declarations |
| `frontend/src/ui/pages/SearchResultsPage.cpp` | 2200 | 500 | Complete rewrite |
| `resources/style.css` | 350 | 0 | New search classes |
| `resources/apple_ui.css` | 60 | 0 | Apple overrides |
| `frontend/src/panels/middle_library.cpp` | 40 | 10 | Sticky header integration |
| `frontend/src/ui/components/TrackRow.hpp/cpp` | 15 | 5 | Label getters |
| `frontend/src/ui/components/AppleAlbumTile.hpp/cpp` | 15 | 5 | Label getters |
| `frontend/src/ui/components/AppleArtistTile.hpp/cpp` | 10 | 5 | Label getters |

**Total: ~2,900 lines of frontend code changes**

---

## Zero Backend Changes Required

All modifications use:
- Existing `ILibraryService` methods (`search_tracks`, `get_all_albums`, `get_tracks_by_genre`, etc.)
- Existing `BackendController` for cloud library
- Existing `IPlayerService` for playback
- Existing `ThemeManager` for artwork tint
- Existing `PlaylistDialogs` for playlist operations

---

## Estimated Effort

| Phase | Complexity | Est. Days |
|-------|------------|-----------|
| 1-2: Core + Search | High | 3-4 |
| 3: Albums/Artists | Medium | 2-3 |
| 4: Songs Section | High | 3-4 |
| 5: Playlists/Genres/Hero | Medium | 2 |
| 6: Progress/Polish | Medium | 2 |
| 7: Persistence/A11y | Low | 1-2 |
| 8: CSS/Theming | Low | 1 |
| **Total** | | **14-20 days** |

---

## Final Notes

1. **No new components** — everything reuses battle-tested code from 13 existing pages
2. **Consistent UX** — patterns match AlbumsPage, SongsPage, ArtistsPage exactly
3. **Performance** — lazy loading, generation guards, pagination prevent jank
4. **Accessibility** — focus rings, screen readers, reduced motion, keyboard nav
5. **Persistence** — user preferences survive restarts
6. **Theming** — respects dark/light, accent presets, font scale, artwork tint
7. **Maintainability** — single source of truth for each pattern (components)

This implementation brings the Search page to **full feature parity** with the best pages in the app (Albums, Songs, Artists) while adding search-specific affordances (recent queries, filter chips, query highlighting, multi-scope views).