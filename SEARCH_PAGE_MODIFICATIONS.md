# Search Page Modifications - Frontend Only

Based on analysis of AlbumsPage, SongsPage, ArtistsPage, PlaylistsPage, HomePage and their components (AlbumCard, TrackRow, AppleAlbumTile, AppleArtistTile, ArtistItem, PlaylistItem), here are 25+ visual and usability improvements for the SearchResultsPage.

---

## 1. **Replace Simple Album/Artist Rows with AppleAlbumTile / AppleArtistTile**
**Current:** Basic `GtkListBoxRow` with label + count for Albums/Artists sections
**Change:** Use `AppleAlbumTile` (300px square) for Albums section and `AppleArtistTile` for Artists section — matching AlbumsPage/ArtistsPage exactly
**Benefit:** Visual consistency, hover scrim with play/favorite, artwork lazy-loading, context menus

---

## 2. **FlowBox Grid Layout for Albums & Artists Sections**
**Current:** Vertical `GtkListBox` for all sections
**Change:** Use `GtkFlowBox` (non-homogeneous, 3–8 columns, 12px gaps) for Albums/Artists — same as AlbumsPage/ArtistsPage
**Benefit:** Responsive grid, album artwork at proper square aspect, multiple columns on wide windows

---

## 3. **Album/Artist Artwork Lazy-Loading via Scroll Adjustment**
**Current:** All artwork loads immediately
**Change:** Connect to scrolled window adjustment; only load artwork for visible rows ±1 row lookahead — copied from AlbumsPage::connect_scroll_adjustment / update_visible_artwork
**Benefit:** Performance with large result sets, no UI jank

---

## 4. **Sort Menu for Each Section Scope**
**Current:** No sorting in search results
**Change:** Add sort button (MenuButton with stateful actions) per scope: Songs (Title/Artist/Album/Year/Date Added/Plays), Albums (Title/Artist/Year/Recently Added), Artists (Name/Recently Added) — pattern from AlbumsPage/ArtistsPage/SongsPage
**Benefit:** User control over result ordering, persisted preference

---

## 5. **Section Headers with "View All" Navigation**
**Current:** Plain labels
**Change:** Section header = horizontal box with title (title3 weight) + "View All" button (accent color, footnote weight, hover → accent-bg) — pattern from HomePage section-title + section-view-all
**Benefit:** Navigate to full Albums/Artists/Songs pages filtered by query

---

## 6. **TrackRow for Songs Section (Full Column Layout)**
**Current:** TrackRow used but without column configuration
**Change:** Use `TrackRow` with `TrackRowOptions` matching SongsPage: configurable columns (Artist, Album, Year, Genre, Date Added, Duration, Play Count, Favourite), column resizing via drag, column visibility menu — full SongsPage feature parity
**Benefit:** Rich metadata, user-customizable columns, consistent with Songs page

---

## 7. **Genre Filter in Search Header (When Scope = Songs)**
**Current:** No genre filtering
**Change:** Add searchable genre picker popover (MenuButton → Popover with SearchEntry + ListBox) next to scope chips — copied from SongsPage::genre_button_ / genre_popover_
**Benefit:** Narrow song results by genre without leaving search

---

## 8. **Search Scope Persistence**
**Current:** Scope resets to "All" on page revisit
**Change:** Save/restore last used `SearchScope` in config file (like SongsPage saves sort_column, genre_filter, column widths) — use GKeyFile in `~/.config/lollypop-cpp/search.ini`
**Benefit:** Remembers user's preferred view

---

## 9. **Result Count Badges per Section**
**Current:** No counts shown
**Change:** Show count in section header: "Songs (1,234)" / "Albums (56)" / "Artists (12)" — like SongsPage genre_count_label_ and AlbumsPage subtitle
**Benefit:** Quick scan of result distribution

---

## 10. **Keyboard Navigation: Arrow Keys Between Sections**
**Current:** Tab only
**Change:** Add `GtkEventControllerKey` on list_box_/flow_box_: Up/Down within section, Left/Right to jump between section headers, Enter to activate — matching AppleAlbumTile key handling
**Benefit:** Power-user keyboard flow

---

## 11. **Search Entry: Recent Searches Dropdown**
**Current:** Plain search entry
**Change:** `GtkSearchEntry` with `gtk_search_entry_set_key_capture_widget` + custom popover showing last 10 queries (persisted) — like browser address bar
**Benefit:** Quick repeat searches

---

## 12. **Search Entry: Inline Filter Chips (Local / Cloud / Both)**
**Current:** Implicit local+cloud
**Change:** Add toggle chips below search entry: "Local Library", "Cloud Library", "Both" — controls `cloud_browse_mode_` and search backend
**Benefit:** Explicit source control, matches cloud upload feature

---

## 13. **Empty State Per Section (Not Global)**
**Current:** Single empty state for all
**Change:** Each section (Songs/Albums/Artists) shows its own `EmptyState` inline when that section has zero results — like HomePage sections
**Benefit:** Granular feedback ("No albums match" vs "No artists match")

---

## 14. **Loading Skeletons Per Section**
**Current:** Single "Searching..." message
**Change:** Show shimmer placeholder tiles (AppleAlbumTile with `artwork_view_->set_artwork_path("")` + CSS `.loading` pulse) for Albums/Artists; skeleton TrackRows for Songs — while worker thread runs
**Benefit:** Perceived performance, layout stability

---

## 15. **Play/Shuffle/Queue Actions on Album/Artist Tiles**
**Current:** Click plays, no context menu
**Change:** Full `album_action_cb_` / `artist_action_cb_` with context menu (Play, Shuffle, Add to Queue, Add to Playlist, Favourite) — exactly as AppleAlbumTile/AppleArtistTile
**Benefit:** Consistent actions everywhere albums/artists appear

---

## 16. **Favourite Toggle on Album Tiles**
**Current:** No favourite in search
**Change:** Show favourite button (star) on AppleAlbumTile in Albums section; click toggles `library_service_->toggle_favorite_album()` — pattern from AlbumsPage/AppleAlbumTile
**Benefit:** Quick favourite management from search

---

## 17. **Cloud Source Badge on Remote Tracks**
**Current:** No visual distinction
**Change:** In TrackRow, if `track.id` starts with "remote:" show ☁ badge overlay on artwork — copied from TrackRow::setup_ui (lines 492-508)
**Benefit:** Instant local vs cloud identification

---

## 18. **Equalizer Indicator on Playing Track**
**Current:** Only CSS `.playing` class
**Change:** Use `EqualizerIndicator` overlay on track artwork when `track.id == current_playing.id` — from TrackRow::setup_ui (lines 486-491)
**Benefit:** Animated "now playing" feedback matching queue/now-playing

---

## 19. **TrackRow Context Menu (Right-Click)**
**Current:** No context menu on search track rows
**Change:** Full context menu: Play, Like/Unlike, Play Next, Add to Queue, Remove from Queue, Play Last, Add to Playlist — from TrackRow::create_context_menu
**Benefit:** Power actions without leaving search

---

## 20. **Album/Artist Context Menu (Right-Click)**
**Current:** No context menu
**Change:** Context menu on AppleAlbumTile/AppleArtistTile: Play, Shuffle, Add to Queue, Add to Playlist, Favourite — from AppleAlbumTile::create_context_menu
**Benefit:** Consistent secondary actions

---

## 21. **Search Header: Sticky/Fixed During Scroll**
**Current:** Scrolls with content
**Change:** Wrap header in `GtkBox` pinned by MiddleLibrary's sticky overlay (like SongsPage header_box_ pinned in MiddleLibrary) — header stays visible while results scroll
**Benefit:** Always-accessible search entry, scope chips, filters

---

## 22. **Debounced Search with Visual Indicator**
**Current:** 250ms debounce, no feedback
**Change:** Show subtle spinner in search entry (`gtk_entry_set_progress_fraction` pulsing) while worker runs; cancel previous on new keystroke — enhance existing debounce
**Benefit:** User knows search is in progress

---

## 23. **"No Results" Suggestions**
**Current:** "Try a different search term"
**Change:** When empty: show suggestions — "Search cloud library", "Check spelling", "Try broader term", recent searches — like Apple Music empty state
**Benefit:** Guided recovery

---

## 24. **Responsive Column Count for Album/Artist Grids**
**Current:** Fixed or not implemented
**Change:** `gtk_flow_box_set_min_children_per_line(3)`, `max(8)`, column gap 12px, row gap 20px — computed from allocation like AlbumsPage::visible_columns()
**Benefit:** Adapts to window width, 3–8 columns

---

## 25. **Track Number Column in Songs Section**
**Current:** No track numbers
**Change:** Show sequential number (1, 2, 3…) in TrackRow via `options_.show_track_number = true` — like SongsPage queue mode
**Benefit:** Position reference, matches album detail

---

## 26. **Search Query Highlighting in Results**
**Current:** No highlight
**Change:** In TrackRow/AppleAlbumTile/AppleArtistTile labels, use Pango markup to bold/color-match query substring in title/artist/album — e.g., `<span weight="bold" foreground="#8B6CFF">query</span>`
**Benefit:** Instant visual match confirmation

---

## 27. **Save/Restore Column Widths (Songs Section)**
**Current:** Not persisted
**Change:** Persist `TrackColumnRole` custom widths to `search.ini` via `set_track_column_width_override` / `track_column_width_override` — same as SongsPage
**Benefit:** Personalized column layout survives restart

---

## 28. **Focus Ring Consistency**
**Current:** Basic focus
**Change:** Ensure all interactive rows (TrackRow, AppleAlbumTile, AppleArtistTile) have `:focus-visible { outline: 2px solid var(--border-focus); outline-offset: 2px; }` — from apple_ui.css lines 122-131
**Benefit:** Accessibility, keyboard visibility

---

## 29. **Reduce Motion Support**
**Current:** No respect for prefers-reduced-motion
**Change:** Add `.reduce-motion * { transition-duration: 1ms; animation-duration: 1ms; }` — from style.css lines 394-401; C++ adds class on `GtkSettings::gtk-enable-animations = false`
**Benefit:** Accessibility compliance

---

## 30. **Dark/Light Theme Artwork Tint in Section Headers**
**Current:** Plain headers
**Change:** When artwork available for top result, extract dominant color → tint section header background (like AlbumDetailPage hero) — optional, via `ThemeManager::set_artwork_tint()`
**Benefit:** Immersive, contextual visual identity

---

## Implementation Priority (Frontend Only)

| Priority | Items | Effort |
|----------|-------|--------|
| **P0 (Core UX)** | 1, 2, 3, 5, 6, 11, 13, 14 | High |
| **P1 (Feature Parity)** | 4, 7, 9, 15, 16, 17, 18, 19, 20, 24 | Medium |
| **P2 (Polish)** | 8, 10, 12, 21, 22, 23, 25, 26, 27, 28, 29 | Low–Medium |
| **P3 (Delight)** | 30 | Low |

---

## Files to Modify

- `frontend/src/ui/pages/SearchResultsPage.cpp` / `.hpp` — main implementation
- `resources/style.css` / `resources/apple_ui.css` — new search-specific classes
- `frontend/src/ui/components/` — reuse existing: `AppleAlbumTile`, `AppleArtistTile`, `TrackRow`, `EmptyState`, `EqualizerIndicator`, `ArtworkView`
- Config: `~/.config/lollypop-cpp/search.ini` (new)

---

## Reusable Components (No New Code Needed)

| Component | Source | Use In Search |
|-----------|--------|---------------|
| `AppleAlbumTile` | AlbumsPage/HomePage | Albums section grid |
| `AppleArtistTile` | ArtistsPage | Artists section grid |
| `TrackRow` | SongsPage/HomePage | Songs section list |
| `EmptyState` | All pages | Per-section empty |
| `LoadingState` | All pages | Skeletons |
| `EqualizerIndicator` | TrackRow | Playing track artwork |
| `ArtworkView` | All | Artwork loading/caching |
| `PlaylistDialogs` | PlaylistsPage | Add to Playlist actions |

---

## CSS Classes to Add (style.css / apple_ui.css)

```css
/* Search page specific */
.search-page { }
.search-header { }
.search-scope-chip { }
.search-section-header { }
.search-section-row { }
.search-results-grid { }        /* FlowBox for albums/artists */
.search-results-list { }        /* ListBox for songs */
.search-empty-suggestions { }
.search-loading-skeleton { }
.search-query-highlight { 
    font-weight: var(--font-weight-semibold); 
    color: var(--accent-color); 
}
```

---

This list provides 30 modifications (exceeding 25) covering visual consistency, feature parity with other pages, accessibility, and polish — all achievable in frontend code only.