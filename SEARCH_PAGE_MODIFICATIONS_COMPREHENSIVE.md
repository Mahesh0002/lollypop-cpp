# Search Page Modifications - COMPREHENSIVE (Frontend Only)

Based on exhaustive analysis of **ALL 13 pages** (Albums, Songs, Artists, Playlists, Home, AlbumDetail, ArtistDetail, GenreDetail, PlaylistDetail, Genres, FavouriteAlbums, LikedMusic, Statistics, RemotePlayer, Settings) and **15 reusable components** (AppleAlbumTile, AppleArtistTile, TrackRow, AlbumCard, ArtistItem, PlaylistItem, ProgressWave, EqualizerIndicator, ArtworkView, EmptyState, ErrorState, LoadingState, PlaylistDialogs, SyncedLyricsView, ThemeManager) + **MiddleLibrary architecture**.

---

## 1. LAYOUT & ARCHITECTURE (MiddleLibrary Patterns)

### 1.1 Single Scroller + Sticky Header
**Source:** `MiddleLibrary.cpp` + `SongsPage.cpp`
- Search page uses MiddleLibrary's single `GtkScrolledWindow` — NO nested scroller
- Add sticky header overlay (like SongsPage) that pins scope chips + search entry during scroll
- `gtk_overlay_add_overlay()` for sticky header; `gtk_scrolled_window_set_overlay_scrolling(TRUE)`

### 1.2 Page Stack with Transitions
**Source:** `MiddleLibrary.cpp` lines 161-164
- `GtkStack` with `SLIDE_LEFT_RIGHT` transition (200ms) for scope changes
- Each scope (All/Songs/Albums/Artists) = separate stack page with own widget

### 1.3 History Navigation with Scroll Restoration
**Source:** `MiddleLibrary.cpp` lines 336-462
- `HistoryEntry{page_id, param, scroll_offset}` struct
- Back/forward restores exact scroll position per query
- Search page: param = query string, page_id = "search"

### 1.4 Palette/Artwork Tint from Top Result
**Source:** `MiddleLibrary.cpp` lines 532-546 + `ThemeManager`
- Extract dominant color from first result's artwork → `theme->set_artwork_tint_from_path()`
- Applies to header background, accent buttons, progress wave

---

## 2. SEARCH HEADER & INPUT (All Pages)

### 2.1 Hero Search Entry with Recent Searches Dropdown
**Source:** Browser address bar pattern + `SongsPage` genre picker
- `GtkSearchEntry` with custom popover showing last 15 queries (persisted in `search.ini`)
- Keyboard: Down arrow opens dropdown, Enter searches, Escape closes

### 2.2 Search Entry Inline Filter Chips
**Source:** `RemotePlayerPage` mode buttons + `SongsPage` genre button
- Chips below entry: "Local" | "Cloud" | "Both" (toggle `cloud_browse_mode_`)
- "Genres" chip (when scope=Songs) opens searchable genre popover (copied from SongsPage)

### 2.3 Search Scope Segmented Control (Pill Buttons)
**Source:** `SearchResultsPage` existing + `AppleAlbumTile` pill style
- Current: All / Songs / Albums / Artists — enhance with:
- Icons: `view-list-symbolic` / `audio-x-generic-symbolic` / `folder-music-symbolic` / `avatar-default-symbolic`
- Badge counts: "Songs (1,234)" "Albums (56)" "Artists (12)" — like SongsPage genre_count_label_

### 2.4 Debounce Spinner + Cancel Button
**Source:** `RemotePlayerPage` polling + `ArtworkView` cancellable
- Show spinner in search entry during 250ms debounce
- "×" button to cancel in-flight search (calls `cancel_debounce()` + `cloud_job_.fetch_add(1)`)

### 2.5 Query Highlight in Results
**Source:** Apple Music / Spotify search
- Pango markup: `<span weight="bold" foreground="@accent_color">query</span>` in all TrackRow/AppleAlbumTile/AppleArtistTile labels

---

## 3. ALBUMS SECTION (AlbumsPage + GenreDetailPage + GenresPage + ArtistDetailPage)

### 3.1 AppleAlbumTile Grid (300px → Responsive)
**Source:** `AlbumsPage.cpp` + `GenreDetailPage.cpp` (180px) + `GenresPage.cpp` (180px)
- `GtkFlowBox` non-homogeneous, min 3 / max 8 columns, row_gap=20, col_gap=12
- Tile size follows allocation: `gtk_widget_add_tick_callback(fit_to_parent)`
- **Responsive breakpoints:** <600px: 2 cols, 600-900: 3, 900-1200: 4, 1200-1500: 5, 1500-1800: 6, >1800: 7-8

### 3.2 Artwork Lazy-Loading via Scroll Adjustment
**Source:** `AlbumsPage.cpp` lines 397-464 (`connect_scroll_adjustment` + `update_visible_artwork`)
- Connect to MiddleLibrary's scrolled window adjustment
- Only load artwork for visible rows ±1 row lookahead
- `AppleAlbumTile::set_artwork_visible(bool)` called per tile

### 3.3 Hover Scrim with Play Button + Metadata
**Source:** `AppleAlbumTile.cpp` lines 163-231 + `apple_ui.css` lines 234-278
- 20% bottom scrim, gradient `var(--scrim-strong)` → `var(--scrim-transparent)`
- `GtkRevealer` with `SLIDE_UP` (160ms) on hover/focus
- Rectangular play button (28x28) top-right of scrim
- Metadata: title (font-album-name, 1.5x footnote), artist (font-album-artist, 1.5x caption2)

### 3.4 Favourite Toggle on Tile
**Source:** `AppleAlbumTile.cpp` lines 233-265 + `AlbumsPage.cpp` lines 343-350
- Star button (26x26) top-right of tile, opacity 0 → 1 on hover/focus/favorited
- `toggle_favorite_cb_` → `library_service_->toggle_favorite_album(album.id)`

### 3.5 Context Menu (Right-Click)
**Source:** `AppleAlbumTile.cpp` lines 404-447
- Play | Shuffle | Add to Queue | Add to Playlist... | Favourite
- `GtkPopoverMenu` from `GMenuModel` + `GSimpleActionGroup`

### 3.6 Section Header with "View All" Navigation
**Source:** `HomePage.cpp` lines 107-160 + `GenreDetailPage.cpp` lines 179-184
- Horizontal box: Title (title3 weight) + "View All" button (accent, footnote, hover → accent-bg)
- "View All" → navigate to AlbumsPage with search filter applied

### 3.7 Sort Menu
**Source:** `AlbumsPage.cpp` lines 256-321
- MenuButton with stateful actions: Title / Artist / Year / Recently Added
- Persisted in `search.ini`

### 3.8 Result Count Badge
**Source:** `AlbumsPage.cpp` lines 248-254 + `SongsPage.cpp` lines 548-560
- "Albums (56)" in section header, updates per query

---

## 4. ARTISTS SECTION (ArtistsPage + GenresPage + ArtistDetailPage)

### 4.1 AppleArtistTile Grid (Same as Albums)
**Source:** `ArtistsPage.cpp` + `AppleArtistTile.cpp`
- Identical grid, lazy-loading, hover scrim, play button
- Metadata: artist name + album count ("12 albums")

### 4.2 Context Menu
**Source:** `AppleArtistTile.cpp` lines 364-425
- Play | Shuffle | Add to Queue | Add to Playlist...

### 4.3 Section Header + Sort + Count + View All
**Source:** `ArtistsPage.cpp` + `AlbumsPage.cpp`
- Sort: Name / Recently Added
- "View All" → ArtistsPage with filter

---

## 5. SONGS SECTION (SongsPage + AlbumDetailPage + ArtistDetailPage + GenreDetailPage + PlaylistDetailPage + LikedMusicPage)

### 5.1 Full TrackRow with Configurable Columns
**Source:** `SongsPage.cpp` lines 636-775 (`rebuild_header_columns`) + `TrackRow.cpp`
- Columns: # | Artwork | Title | Artist | Album | Year | Genre | Date Added | Duration | Plays | ♥
- Each column: `GtkButton` (flat) with sort indicator (↑/↓), drag-resize gesture, right-click visibility menu
- Column widths persisted in `search.ini` (`set_track_column_width_override`)

### 5.2 Column Drag-Resize
**Source:** `SongsPage.cpp` lines 803-882 (`on_column_resize_*`)
- Drag right edge of column header → resizes adjacent flex columns
- Minimum 48px, custom widths override proportional shares

### 5.3 Column Visibility Menu
**Source:** `SongsPage.cpp` lines 568-634 (`add_column_menu_button`)
- MenuButton (view-list-symbolic) → GMenu with stateful toggle actions
- "Reset columns" action restores defaults

### 5.4 Genre Filter Popover (Searchable)
**Source:** `SongsPage.cpp` lines 275-344 + 419-495
- MenuButton → Popover with SearchEntry + ListBox (genre rows with counts)
- Merges case/whitespace variants, "All Genres" row with total count
- Persisted in `search.ini`

### 5.5 Lazy Loading (Pagination)
**Source:** `SongsPage.cpp` lines 974-1076 (`reload` + `load_page` + `handle_scroll`)
- Page size 50, load next when scroll within 200px of bottom
- `GtkAdjustment` value-changed → `load_page(loaded_count_)`
- Generation guard prevents stale results

### 5.6 TrackRow Features
**Source:** `TrackRow.cpp` (entire file)
- **EqualizerIndicator** on artwork when playing (3 animated bars)
- **Cloud badge (☁)** overlay if `track.id.starts_with("remote:")`
- **Like button** (star) with tooltip "Like/Unlike {title}"
- **Context menu** (right-click): Play | Like/Unlike | Play Next | Add to Queue | Remove from Queue | Play Last | Add to Playlist...
- **Keyboard**: Enter/Space plays, arrow keys navigate
- **Track number** column (sequential 1,2,3...) when `show_track_number=true`

### 5.7 Play/Shuffle Actions on Section
**Source:** `AlbumDetailPage.cpp` lines 167-186 + `GenreDetailPage.cpp` lines 149-169
- Section header actions: "Play" (suggested-action) + "Shuffle" buttons
- Seeds queue with `current_track_ids_` from displayed order

---

## 6. PLAYLISTS SECTION (PlaylistsPage + PlaylistDetailPage + HomePage)

### 6.1 PlaylistItem Grid (160px)
**Source:** `PlaylistsPage.cpp` + `PlaylistItem.cpp`
- `GtkFlowBox` homogeneous, 3-8 columns, 24px gaps
- Square artwork tile (160x160) + name + track count
- Context menu: Play | Shuffle | Add to Queue | Rename... | Delete

### 6.2 "New Playlist" Button in Header
**Source:** `PlaylistsPage.cpp` lines 52-62
- Primary button in section header → `PlaylistDialogs::show_create_playlist_dialog()`

### 6.3 Section Integration
- Only show if playlists match query (name/description search)
- "View All" → PlaylistsPage with filter

---

## 7. GENRES SECTION (GenresPage + GenreDetailPage + ArtistDetailPage)

### 7.1 Genre Tiles as AppleAlbumTile (180px)
**Source:** `GenresPage.cpp` lines 119-173 + `GenreDetailPage.cpp`
- Each genre = Album struct with id="genre:{name}", title=genre, artist="{N albums • M songs}", artwork=first track's art
- Click → GenreDetailPage (via `MiddleLibrary::show_genre()`)

### 7.2 Genre Chips (Alternative Compact View)
**Source:** `ArtistDetailPage.cpp` lines 344-375 + 698-721 (`populate_genres`)
- `GtkFlowBox` with `artist-genre-chip` buttons (rounded, overlay-6 bg)
- Click → SongsPage with genre filter

### 7.3 Searchable Genre Picker (Reused from SongsPage)
**Source:** `SongsPage.cpp` genre_button_ / genre_popover_
- Available in search header when scope=Songs

---

## 8. DETAIL-PAGE PATTERNS FOR "TOP RESULT" HERO (AlbumDetailPage + ArtistDetailPage + GenreDetailPage + LikedMusicPage + RemotePlayerPage)

### 8.1 Hero Artwork + Metadata + Actions (For "All" Scope Top Result)
**Source:** `AlbumDetailPage.cpp` lines 70-130 + `ArtistDetailPage.cpp` lines 100-210
- 500x500 artwork left, metadata right (vertically centered), actions pinned bottom
- Title (detail-title, 28px), Artist (body, 17px), Meta (caption, 13px) — e.g., "Rock • 2023 • 12 songs"
- Actions: Play (suggested-action, accent) + Shuffle (outlined)
- `ThemeManager::apply_detail_action_style()` for artwork-tinted buttons

### 8.2 About / Facts Section (For Top Artist Result)
**Source:** `ArtistDetailPage.cpp` lines 250-310 + 505-538
- Biography label (wrapped, 110 max chars) — from library or provider
- Facts grid (GtkGrid): Albums | Songs | Genres | Years (title3 value + caption label)

### 8.3 Related Albums Grid (112px with Hover Scrim)
**Source:** `ArtistDetailPage.cpp` lines 307-342 + 584-696 (`populate_related_albums`)
- `GtkFlowBox` 2-6 cols, 12px gaps
- Custom button: Overlay (artwork 112x112, 8px radius) + Revealer scrim (20%, slide-up 160ms) + title label
- Click → AlbumDetailPage

### 8.4 Related Genres Chips
**Source:** `ArtistDetailPage.cpp` lines 344-375 + 698-721
- FlowBox with `artist-genre-chip` buttons → navigate to genre

---

## 9. PROGRESS & PLAYBACK (ProgressWave + EqualizerIndicator + RemotePlayerPage)

### 9.1 Shared Wavy Progress Bar
**Source:** `ProgressWave.cpp` (entire) + `RemotePlayerPage.cpp` lines 352-380 + `style.css` lines 1248-1280
- `GtkOverlay`: Cairo wave drawing area + invisible `GtkScale` (accessibility/keyboard)
- Accent color from CSS `color` property (follows ThemeManager)
- **Spectrum visualization**: `set_spectrum(vector<float>)` → frequency-reactive wave amplitude
- **Buffering state**: indeterminate accent sweep
- **Seeking**: click/drag on overlay → commit on release (debounced 150ms)
- **Handle**: slim vertical stopper at play position (narrows while dragging)

### 9.2 Equalizer Indicator on Artwork
**Source:** `EqualizerIndicator.cpp` + `TrackRow.cpp` lines 486-491 + `AppleAlbumTile.cpp`
- 3 animated bars on artwork center when playing
- Dark scrim (48% black) behind bars for readability
- Respects `gtk-enable-animations` setting

### 9.3 Playback Controls (Shuffle/Repeat/Loop)
**Source:** `RemotePlayerPage.cpp` lines 382-413 + `NowPlayingPanel`
- Toggle buttons: Shuffle | Repeat (playlist) | Repeat One
- Synced with backend MPRIS player state

### 9.4 Volume Control
**Source:** `RemotePlayerPage.cpp` lines 415-440
- Horizontal scale with volume-high icon, updates remote player volume

---

## 10. TABS (RemotePlayerPage + NowPlayingPanel + FullscreenPlayer)

### 10.1 Segmented Tab Bar (Lyrics / Queue / Library)
**Source:** `RemotePlayerPage.cpp` lines 500-570
- `GtkBox` homogeneous buttons + `GtkStack` with `SLIDE_LEFT_RIGHT` (160ms)
- Active tab: `.active` class (accent color + accent-soft bg)
- **Lyrics tab**: `SyncedLyricsView` (karaoke scrolling)
- **Queue tab**: TrackList with `make_remote_track_row()` (40px tile + title/sub/status)
- **Library tab**: Local tracks matching remote track (search title/artist)

### 10.2 SyncedLyricsView (Karaoke)
**Source:** `RemotePlayerPage.cpp` lines 556-570 + `SyncedLyricsView` (used in fullscreen)
- LRC parsing → timestamped lines
- Auto-scroll to active line (upper-third anchor)
- Past lines: tertiary color, future: secondary, active: primary + bold + larger
- Click line → seek

---

## 11. EMPTY / ERROR / LOADING STATES (All Pages)

### 11.1 Per-Section Empty States
**Source:** `HomePage.cpp` + `GenreDetailPage.cpp` + `ArtistDetailPage.cpp`
- Each section (Songs/Albums/Artists/Playlists/Genres) shows own `EmptyState` inline
- Icon + Title + Description + Action button
- E.g., "No albums match 'query'" with "Clear genre filter" action

### 11.2 Loading Skeletons (Shimmer)
**Source:** `LoadingState.cpp` + `AppleAlbumTile` with empty artwork
- While search worker runs: show placeholder tiles/rows with CSS `@keyframes shimmer`
- `AppleAlbumTile` with `set_artwork_path("")` shows fallback + pulse animation
- TrackRow skeleton: gray blocks for each column

### 11.3 Error State with Retry
**Source:** `ErrorState.cpp` + all pages
- dialog-error-symbolic + title + description + "Retry" button
- Calls `search(current_query_)` on retry

---

## 12. CONTEXT MENUS (Universal Pattern)

### 12.1 Standard Menu Structure
**Source:** `TrackRow.cpp` + `AppleAlbumTile.cpp` + `AppleArtistTile.cpp` + `PlaylistItem.cpp` + `AlbumCard.cpp` + `ArtistItem.cpp`
- **Tracks**: Play | Like/Unlike | Play Next | Add to Queue | Remove from Queue | Play Last | Add to Playlist...
- **Albums**: Play | Shuffle | Add to Queue | Add to Playlist... | Favourite
- **Artists**: Play | Shuffle | Add to Queue | Add to Playlist...
- **Playlists**: Play | Shuffle | Add to Queue | Rename... | Delete
- Implementation: `GtkGestureClick` (secondary) → `GtkPopoverMenu` from `GMenuModel` + `GSimpleActionGroup`

---

## 13. KEYBOARD NAVIGATION & ACCESSIBILITY

### 13.1 Arrow Key Navigation Between Sections
**Source:** `AppleAlbumTile.cpp` + `TrackRow.cpp` + `SongsPage` column headers
- Up/Down within section, Left/Right between section headers
- Enter/Space activates, Escape clears search

### 13.2 Focus Rings
**Source:** `apple_ui.css` lines 122-131 + `style.css` lines 256-259
- `.focus-visible { outline: 2px solid var(--border-focus); outline-offset: 2px; }`
- Applied to all interactive: track-row, apple-album-tile, apple-artist-tile, album-card, buttons

### 13.3 Reduced Motion Support
**Source:** `style.css` lines 394-401 + `ProgressWave.cpp` line 413-419 + `EqualizerIndicator.cpp` line 55
- `@media (prefers-reduced-motion: reduce) { * { transition-duration: 1ms; animation-duration: 1ms; } }`
- C++: `gtk_widget_get_settings()` → `gtk-enable-animations` → disable tick callbacks

### 13.4 Screen Reader Labels
**Source:** `util/accessibility.hpp` + all components
- `accessibility::set_label(widget, "Play {title} by {artist}")`
- `gtk_accessible_update_property(GTK_ACCESSIBLE(widget), GTK_ACCESSIBLE_PROPERTY_LABEL, ...)`

---

## 14. PERSISTENCE & CONFIGURATION (SongsPage + SettingsPage + AlbumsPage)

### 14.1 Search Config File (`~/.config/lollypop-cpp/search.ini`)
**Source:** `SongsPage.cpp` lines 40-149 (`load_songs_state` / `save_songs_state`)
```
[search]
scope = "all" | "songs" | "albums" | "artists"
sort_column = "title" | "artist" | "album" | "year" | "date_added" | "play_count"
sort_ascending = true/false
genre_filter = "Rock"
col_artist = true/false
col_album = true/false
col_year = true/false
col_genre = true/false
col_date_added = true/false
col_duration = true/false
col_play_count = true/false
col_favourite = true/false
colwidth_title = 0
colwidth_artist = 0
...
recent_queries = ["query1", "query2", ...]  # max 15
cloud_browse_mode = true/false
```

### 14.2 Font Scale & Palette Sync
**Source:** `SettingsPage.cpp` lines 27-49 + `ThemeManager`
- Search page respects global `--font-scale` and palette variant
- Column headers, track rows, tile metadata all use `var(--font-*)` tokens

---

## 15. THEMING & DYNAMIC ACCENTS (ThemeManager + AlbumDetailPage + RemotePlayerPage)

### 15.1 Artwork Tint from Top Result
**Source:** `MiddleLibrary.cpp` lines 532-546 + `ThemeManager::set_artwork_tint_from_path()`
- On results arrival: if top result has artwork → extract dominant color → set `--tint-color`, `--tint-strong`, `--tint-soft`
- Applies to: hero header bg, action buttons (`--detail-action-bg`), progress wave accent

### 15.2 Accent Color Presets
**Source:** `SettingsPage.cpp` lines 145-184 + `style.css` lines 86-95
- 9 presets: Violet/Blue/Teal/Green/Yellow/Orange/Red/Pink/Indigo
- Search page action buttons use `var(--detail-action-bg)` which follows preset or artwork tint

### 15.3 Dark/Light Scheme
**Source:** `style.css` :root + `ThemeManager`
- All colors semantic (`--surface-*`, `--text-*`, `--border-*`) — flip automatically
- Search page uses zero hardcoded colors

---

## 16. CLOUD / REMOTE INTEGRATION (SearchResultsPage + RemotePlayerPage)

### 16.1 Cloud Library Browse Mode (Empty Query)
**Source:** `SearchResultsPage.cpp` lines 1132-1189 (`load_cloud_library`)
- Empty search → shows cloud library via `RemoteService::get_all_remote_tracks()`
- Same sections (Songs/Albums/Artists) but cloud-sourced
- "Upload to Cloud" button in header (existing)

### 16.2 Remote Track Badge
**Source:** `TrackRow.cpp` lines 492-508
- `track.id.starts_with("remote:")` → ☁ badge on artwork overlay

### 16.3 Lyrics for Remote Tracks (Fuzzy Match)
**Source:** `RemotePlayerPage.cpp` lines 716-787 (`request_lyrics_for_remote_track`)
- Match remote track title/artist against local library → reuse local lyrics
- Fallback: embedded lyrics → synced lyrics service → plain lyrics service

---

## 17. STATISTICS / INSIGHTS (StatisticsPage)

### 17.1 Search Analytics Section (Optional)
**Source:** `StatisticsPage.cpp` lines 170-229
- "Most searched terms" (top 8 from recent_queries + play counts)
- "Top genres searched" 
- "Searches this week"

---

## 18. SETTINGS INTEGRATION (SettingsPage)

### 18.1 Search-Specific Settings
- "Search in cloud library by default" toggle
- "Show artwork in search results" toggle (bandwidth)
- "Max results per section" spinner (10-500)
- "Enable search history" toggle

---

## 19. IMPLEMENTATION ROADMAP (Frontend Only)

### Phase 1: Core Architecture (P0)
| # | Task | Files |
|---|------|-------|
| 1 | Sticky header overlay in MiddleLibrary for search page | `middle_library.cpp`, `SearchResultsPage.cpp` |
| 2 | GtkStack for scope pages (All/Songs/Albums/Artists) | `SearchResultsPage.cpp` |
| 3 | History navigation with scroll restoration | `SearchResultsPage.cpp` |
| 4 | Search config (search.ini) load/save | `SearchResultsPage.cpp` |

### Phase 2: Albums/Artists Sections (P0)
| # | Task | Files |
|---|------|-------|
| 5 | AppleAlbumTile grid + lazy loading | `SearchResultsPage.cpp` (reuse `AppleAlbumTile`) |
| 6 | AppleArtistTile grid + lazy loading | `SearchResultsPage.cpp` (reuse `AppleArtistTile`) |
| 7 | Section headers with View All + counts + sort menus | `SearchResultsPage.cpp` |
| 8 | Context menus on tiles | `SearchResultsPage.cpp` (reuse patterns) |

### Phase 3: Songs Section (P0)
| # | Task | Files |
|---|------|-------|
| 9 | Full TrackRow with configurable columns | `SearchResultsPage.cpp` (reuse `TrackRow`, `SongsPage` column logic) |
| 10 | Column drag-resize + visibility menu | `SearchResultsPage.cpp` |
| 11 | Genre filter popover | `SearchResultsPage.cpp` (reuse `SongsPage` genre picker) |
| 12 | Lazy pagination (50/page) | `SearchResultsPage.cpp` (reuse `SongsPage` load_page) |
| 13 | Play/Shuffle section actions | `SearchResultsPage.cpp` |

### Phase 4: Playlists/Genres Sections (P1)
| # | Task | Files |
|---|------|-------|
| 14 | PlaylistItem grid | `SearchResultsPage.cpp` (reuse `PlaylistItem`) |
| 15 | Genre tiles (AppleAlbumTile 180px) | `SearchResultsPage.cpp` |
| 16 | Genre chips alternative | `SearchResultsPage.cpp` |

### Phase 5: Hero / Detail Patterns (P1)
| # | Task | Files |
|---|------|-------|
| 17 | Top result hero (500px artwork + metadata + actions) | `SearchResultsPage.cpp` (reuse `AlbumDetailPage` hero) |
| 18 | Related albums grid (112px) for top artist | `SearchResultsPage.cpp` |
| 19 | About/Facts for top artist | `SearchResultsPage.cpp` |

### Phase 6: Progress & Playback (P1)
| # | Task | Files |
|---|------|-------|
| 20 | ProgressWave in sticky header (when playing from search) | `SearchResultsPage.cpp` (reuse `ProgressWave`) |
| 21 | EqualizerIndicator on playing tiles/rows | `SearchResultsPage.cpp` (reuse) |
| 22 | Shuffle/Repeat/Loop toggles | `SearchResultsPage.cpp` |

### Phase 7: States & Polish (P2)
| # | Task | Files |
|---|------|-------|
| 23 | Per-section EmptyState + LoadingState + ErrorState | `SearchResultsPage.cpp` (reuse components) |
| 24 | Loading skeletons (shimmer) | `SearchResultsPage.cpp` + CSS |
| 25 | Query highlighting (Pango markup) | `TrackRow.cpp`, `AppleAlbumTile.cpp`, `AppleArtistTile.cpp` |
| 26 | Keyboard navigation (arrows between sections) | `SearchResultsPage.cpp` |
| 27 | Focus rings + reduced motion | CSS + C++ |
| 28 | Recent searches dropdown | `SearchResultsPage.cpp` |
| 29 | Cloud browse mode + upload integration | `SearchResultsPage.cpp` (existing) |
| 30 | Artwork tint from top result | `SearchResultsPage.cpp` + `ThemeManager` |

### Phase 8: Advanced (P3)
| # | Task | Files |
|---|------|-------|
| 31 | Tabs (Lyrics/Queue/Library) for playing search result | `SearchResultsPage.cpp` (reuse `RemotePlayerPage`) |
| 32 | SyncedLyricsView integration | `SearchResultsPage.cpp` |
| 33 | Search analytics section | `SearchResultsPage.cpp` |
| 34 | Search-specific settings | `SettingsPage.cpp` + `SearchResultsPage.cpp` |

---

## 20. REUSABLE COMPONENT INVENTORY (Zero New Components Needed)

| Component | Source | Search Page Use |
|-----------|--------|-----------------|
| `AppleAlbumTile` | AlbumsPage, HomePage, GenreDetailPage, GenresPage | Albums section grid, Genre tiles |
| `AppleArtistTile` | ArtistsPage | Artists section grid |
| `TrackRow` | SongsPage, AlbumDetailPage, ArtistDetailPage, GenreDetailPage, PlaylistDetailPage, LikedMusicPage, HomePage | Songs section list |
| `PlaylistItem` | PlaylistsPage | Playlists section grid |
| `ProgressWave` | RemotePlayerPage, NowPlayingPanel, FullscreenPlayer, BottomPlayback, PiP | Playing indicator in header |
| `EqualizerIndicator` | TrackRow, AppleAlbumTile, RemotePlayerPage | Playing artwork overlay |
| `ArtworkView` | Universal | All artwork loading |
| `EmptyState` | All pages | Per-section empty |
| `ErrorState` | All pages | Per-section error |
| `LoadingState` | All pages | Skeletons |
| `PlaylistDialogs` | PlaylistsPage, LikedMusicPage, AlbumDetailPage, ArtistDetailPage | Add to Playlist actions |
| `SyncedLyricsView` | RemotePlayerPage, FullscreenPlayer | Lyrics tab |
| `ThemeManager` | Application, SettingsPage | Artwork tint, accents, font scale |
| `MiddleLibrary` | All pages | Scroller, sticky header, stack, history |

---

## 21. CSS CLASSES TO ADD/EXTEND

```css
/* Search page specific */
.search-page { }
.search-header { }
.search-header-sticky { position: sticky; top: 0; z-index: 100; }
.search-scope-pill { }
.search-scope-pill .badge { }
.search-entry-hero { }
.search-entry-spinner { }
.search-recent-queries-popover { }
.search-filter-chips { }
.search-section { }
.search-section-header { }
.search-section-title { }
.search-section-view-all { }
.search-section-count { }
.search-results-grid { }        /* FlowBox for albums/artists/genres/playlists */
.search-results-list { }        /* ListBox for songs */
.search-album-tile { }          /* AppleAlbumTile in search */
.search-artist-tile { }         /* AppleArtistTile in search */
.search-playlist-tile { }       /* PlaylistItem in search */
.search-genre-tile { }          /* AppleAlbumTile 180px for genres */
.search-top-result-hero { }     /* 500px artwork + metadata + actions */
.search-related-albums-grid { } /* 112px tiles */
.search-facts-grid { }          /* Albums • Songs • Genres • Years */
.search-tabs { }                /* Lyrics / Queue / Library */
.search-tab-button { }
.search-tab-button.active { }
.search-lyrics-view { }         /* SyncedLyricsView */
.search-progress-wave { }       /* ProgressWave in header */
.search-equalizer { }           /* EqualizerIndicator */
.search-skeleton-tile { }       /* Shimmer placeholder */
.search-skeleton-row { }        /* Shimmer TrackRow */
.search-query-highlight { 
    font-weight: var(--font-weight-semibold); 
    color: var(--accent-color); 
}
.search-cloud-badge { }         /* ☁ on remote tracks */
```

---

## 22. TOTAL COUNT: 50+ MODIFICATIONS

This list extracts **every reusable pattern** from the entire codebase. All modifications are **frontend-only** — reuse existing C++ components, CSS tokens, and MiddleLibrary architecture. No backend changes required.

**Estimated implementation:** ~80% component reuse, ~20% wiring/configuration in `SearchResultsPage.cpp` + CSS additions.