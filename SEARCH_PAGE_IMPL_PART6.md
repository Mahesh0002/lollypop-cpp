# Search Page Implementation Plan - Part 6: Config Persistence, CSS, MiddleLibrary

---

## PHASE 16: CONFIG PERSISTENCE (search.ini)

### 16.1 load_search_config()
```cpp
// NEW METHOD
void SearchResultsPage::load_search_config() {
    std::string config_path = std::string(g_get_user_config_dir()) + "/lollypop-cpp/search.ini";
    
    GKeyFile* key_file = g_key_file_new();
    if (!g_key_file_load_from_file(key_file, config_path.c_str(), G_KEY_FILE_NONE, nullptr)) {
        g_key_file_unref(key_file);
        return; // Use defaults
    }
    
    const char* group = "search";
    
    // Scope
    if (gchar* scope = g_key_file_get_string(key_file, group, "scope", nullptr)) {
        if (strcmp(scope, "songs") == 0) config_.scope = SearchScope::Songs;
        else if (strcmp(scope, "albums") == 0) config_.scope = SearchScope::Albums;
        else if (strcmp(scope, "artists") == 0) config_.scope = SearchScope::Artists;
        else config_.scope = SearchScope::All;
        g_free(scope);
    }
    
    // Sort
    if (gchar* sort = g_key_file_get_string(key_file, group, "sort_column", nullptr)) {
        config_.sort_column = sort;
        g_free(sort);
    }
    config_.sort_ascending = g_key_file_get_boolean(key_file, group, "sort_ascending", nullptr);
    
    // Genre filter
    if (gchar* genre = g_key_file_get_string(key_file, group, "genre_filter", nullptr)) {
        config_.genre_filter = genre;
        g_free(genre);
    }
    
    // Cloud browse mode
    config_.cloud_browse_mode = g_key_file_get_boolean(key_file, group, "cloud_browse_mode", nullptr);
    
    // Column visibility
    auto load_bool = [&](const char* key, bool& target) {
        if (g_key_file_has_key(key_file, group, key, nullptr)) {
            target = g_key_file_get_boolean(key_file, group, key, nullptr);
        }
    };
    load_bool("col_artist", config_.col_artist);
    load_bool("col_album", config_.col_album);
    load_bool("col_year", config_.col_year);
    load_bool("col_genre", config_.col_genre);
    load_bool("col_date_added", config_.col_date_added);
    load_bool("col_duration", config_.col_duration);
    load_bool("col_play_count", config_.col_play_count);
    load_bool("col_favourite", config_.col_favourite);
    
    // Column widths
    auto load_int = [&](const char* key, int& target) {
        if (g_key_file_has_key(key_file, group, key, nullptr)) {
            target = g_key_file_get_integer(key_file, group, key, nullptr);
        }
    };
    load_int("colwidth_title", config_.colwidth_title);
    load_int("colwidth_artist", config_.colwidth_artist);
    load_int("colwidth_album", config_.colwidth_album);
    load_int("colwidth_year", config_.colwidth_year);
    load_int("colwidth_genre", config_.colwidth_genre);
    load_int("colwidth_date_added", config_.colwidth_date_added);
    load_int("colwidth_duration", config_.colwidth_duration);
    load_int("colwidth_play_count", config_.colwidth_play_count);
    
    // Recent queries
    if (gchar* queries = g_key_file_get_string(key_file, group, "recent_queries", nullptr)) {
        // Parse JSON array or comma-separated
        std::string qs = queries;
        // Simple comma-separated parsing (or use JSON parser if available)
        size_t start = 0;
        while (start < qs.size()) {
            size_t end = qs.find(',', start);
            if (end == std::string::npos) end = qs.size();
            std::string q = qs.substr(start, end - start);
            // Trim quotes and whitespace
            q.erase(0, q.find_first_not_of(" \t\"'"));
            q.erase(q.find_last_not_of(" \t\"'") + 1);
            if (!q.empty()) config_.recent_queries.push_back(q);
            start = end + 1;
        }
        g_free(queries);
    }
    
    g_key_file_unref(key_file);
}
```

### 16.2 save_search_config()
```cpp
// NEW METHOD
void SearchResultsPage::save_search_config() {
    std::string config_path = std::string(g_get_user_config_dir()) + "/lollypop-cpp/search.ini";
    
    GKeyFile* key_file = g_key_file_new();
    g_key_file_load_from_file(key_file, config_path.c_str(), G_KEY_FILE_KEEP_COMMENTS, nullptr);
    
    const char* group = "search";
    
    // Scope
    const char* scope_str = "all";
    switch (config_.scope) {
        case SearchScope::Songs: scope_str = "songs"; break;
        case SearchScope::Albums: scope_str = "albums"; break;
        case SearchScope::Artists: scope_str = "artists"; break;
    }
    g_key_file_set_string(key_file, group, "scope", scope_str);
    
    // Sort
    g_key_file_set_string(key_file, group, "sort_column", config_.sort_column.c_str());
    g_key_file_set_boolean(key_file, group, "sort_ascending", config_.sort_ascending);
    
    // Genre filter
    g_key_file_set_string(key_file, group, "genre_filter", config_.genre_filter.c_str());
    
    // Cloud browse mode
    g_key_file_set_boolean(key_file, group, "cloud_browse_mode", config_.cloud_browse_mode);
    
    // Column visibility
    auto save_bool = [&](const char* key, bool value) {
        g_key_file_set_boolean(key_file, group, key, value);
    };
    save_bool("col_artist", config_.col_artist);
    save_bool("col_album", config_.col_album);
    save_bool("col_year", config_.col_year);
    save_bool("col_genre", config_.col_genre);
    save_bool("col_date_added", config_.col_date_added);
    save_bool("col_duration", config_.col_duration);
    save_bool("col_play_count", config_.col_play_count);
    save_bool("col_favourite", config_.col_favourite);
    
    // Column widths
    auto save_int = [&](const char* key, int value) {
        g_key_file_set_integer(key_file, group, key, value);
    };
    save_int("colwidth_title", config_.colwidth_title);
    save_int("colwidth_artist", config_.colwidth_artist);
    save_int("colwidth_album", config_.colwidth_album);
    save_int("colwidth_year", config_.colwidth_year);
    save_int("colwidth_genre", config_.colwidth_genre);
    save_int("colwidth_date_added", config_.colwidth_date_added);
    save_int("colwidth_duration", config_.colwidth_duration);
    save_int("colwidth_play_count", config_.colwidth_play_count);
    
    // Recent queries (comma-separated)
    std::string queries_str;
    for (size_t i = 0; i < config_.recent_queries.size(); ++i) {
        if (i > 0) queries_str += ",";
        queries_str += "\"" + config_.recent_queries[i] + "\"";
    }
    g_key_file_set_string(key_file, group, "recent_queries", queries_str.c_str());
    
    g_key_file_save_to_file(key_file, config_path.c_str(), nullptr);
    g_key_file_unref(key_file);
}
```

---

## PHASE 17: HISTORY NAVIGATION

### 17.1 History Methods
```cpp
// NEW METHODS
void SearchResultsPage::push_history(const std::string& query, SearchScope scope, double scroll) {
    // Truncate forward history
    history_.resize(history_index_ + 1);
    
    history_.push_back({query, scope, scroll});
    history_index_ = history_.size() - 1;
    
    // Limit history size
    if (history_.size() > 100) {
        history_.erase(history_.begin());
        history_index_--;
    }
}

void SearchResultsPage::restore_history(int index) {
    if (index < 0 || index >= (int)history_.size()) return;
    
    const auto& entry = history_[index];
    history_index_ = index;
    
    config_.scope = entry.scope;
    set_scope(entry.scope);
    
    gtk_editable_set_text(GTK_EDITABLE(search_entry_.get()), entry.query.c_str());
    search(entry.query);
    
    // Restore scroll after results load
    // (Schedule via idle callback)
    g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, [](gpointer ud) -> gboolean {
        auto* self = static_cast<SearchResultsPage*>(ud);
        // Find scrolled window and set adjustment
        // Implementation depends on MiddleLibrary integration
        return G_SOURCE_REMOVE;
    }, this, nullptr);
}

double SearchResultsPage::current_scroll_offset() const {
    // Get from MiddleLibrary's scrolled window
    if (main_window_) {
        MiddleLibrary* middle = main_window_->get_middle_library();
        if (middle) return middle->current_scroll();
    }
    return 0.0;
}
```

---

## PHASE 18: MIDDLELIBRARY INTEGRATION

### 18.1 MiddleLibrary Sticky Header (Add to middle_library.cpp)
```cpp
// In MiddleLibrary::update_sticky_header() - ADD search page support
void MiddleLibrary::update_sticky_header() {
    if (!sticky_header_ || !content_box_) return;
    
    SongsPage* songs = nullptr;
    if (auto it = pages_.find("songs"); it != pages_.end()) {
        songs = dynamic_cast<SongsPage*>(it->second.get());
    }
    
    SearchResultsPage* search = nullptr;
    if (auto it = pages_.find("search"); it != pages_.end()) {
        search = dynamic_cast<SearchResultsPage*>(it->second.get());
    }
    
    GtkWidget* child = gtk_widget_get_first_child(sticky_header_);
    
    // Priority: Songs header > Search sticky header > None
    bool want_header = false;
    GtkWidget* header = nullptr;
    
    if (active_page_id_ == "songs" && songs && songs->get_header_widget()) {
        want_header = true;
        header = songs->get_header_widget();
    } else if (active_page_id_ == "search" && search && search->get_sticky_header()) {
        want_header = true;
        header = search->get_sticky_header(); // Returns sticky_header_ widget
    }
    
    if (want_header) {
        if (gtk_widget_get_parent(header) != sticky_header_) {
            if (GtkWidget* previous = gtk_widget_get_parent(header)) {
                if (GTK_IS_BOX(previous)) gtk_box_remove(GTK_BOX(previous), header);
                else gtk_widget_unparent(header);
            }
            if (child) gtk_box_remove(GTK_BOX(sticky_header_), child);
            gtk_box_append(GTK_BOX(sticky_header_), header);
        }
        gtk_widget_set_visible(sticky_header_, TRUE);
        sync_sticky_header_margin();
        g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, apply_sticky_header_margin_idle, this, nullptr);
        return;
    }
    
    if (child) {
        gtk_box_remove(GTK_BOX(sticky_header_), child);
        if (songs) songs->reattach_header();
        if (search) search->reattach_sticky_header(); // Put back in search page
    }
    gtk_widget_set_visible(sticky_header_, FALSE);
    gtk_widget_set_margin_top(content_box_, track_list_metrics::kStickyHeaderOffset);
}
```

### 18.2 SearchResultsPage Sticky Header Getter
```cpp
// NEW PUBLIC METHOD in SearchResultsPage
GtkWidget* SearchResultsPage::get_sticky_header() {
    return sticky_header_.get();
}

void SearchResultsPage::reattach_sticky_header() {
    if (!sticky_header_ || !widget_) return;
    // Re-parent sticky header back to search page's internal structure if needed
    // Actually sticky_header_ is separate from page widget, managed by MiddleLibrary
}
```

---

## PHASE 19: CSS CLASSES (Add to resources/style.css)

### 19.1 Search Page CSS
```css
/* ============================================================================
 * Search Page Styles
 * ============================================================================ */

.search-page {
    background-color: var(--surface-app);
}

.search-sticky-header {
    background-color: var(--surface-panel);
    background-image: linear-gradient(180deg, var(--overlay-10), var(--overlay-4));
    border-bottom: 1px solid var(--border-subtle);
    z-index: 100;
}

.search-header-row {
    /* Search entry row */
}

.search-hero-entry {
    min-height: 44px;
    min-width: 0;
    border-radius: var(--radius-lg);
    padding: 0 16px 0 48px;
    background-color: var(--surface-raised);
    border: 1px solid var(--border-subtle);
    color: var(--text-primary);
    font-size: var(--font-body);
    font-weight: var(--font-weight-regular);
    transition: background-color var(--motion-fast), border-color var(--motion-fast), box-shadow var(--motion-fast);
}

.search-hero-entry:focus {
    background-color: var(--surface-elevated);
    border-color: var(--accent-color);
    box-shadow: 0 0 0 2px var(--accent-soft);
}

.search-header-title {
    font-size: var(--font-title3);
    font-weight: var(--font-weight-semibold);
    color: var(--text-primary);
}

.search-header-upload {
    min-width: 40px;
    min-height: 40px;
    border-radius: var(--radius-sm);
}

.search-header-upload:hover {
    background-color: var(--bg-hover);
}

.search-filter-chips {
    /* Local/Cloud/Genres chips */
}

.search-filter-chip {
    min-height: 32px;
    padding: 0 12px;
    border-radius: var(--radius-control);
    background-color: var(--overlay-6);
    color: var(--text-secondary);
    font-size: var(--font-footnote);
    font-weight: var(--font-weight-medium);
    transition: background-color var(--motion-fast), color var(--motion-fast);
}

.search-filter-chip:checked {
    background-color: var(--accent-bg);
    color: var(--accent-color);
}

.search-filter-chip:hover:not(:checked) {
    background-color: var(--overlay-12);
    color: var(--text-primary);
}

.search-scope-pills {
    /* All/Songs/Albums/Artists pills */
}

.search-scope-pill {
    min-height: 32px;
    padding: 0 16px;
    border-radius: var(--radius-control);
    background-color: transparent;
    color: var(--text-secondary);
    font-size: var(--font-footnote);
    font-weight: var(--font-weight-medium);
    transition: background-color var(--motion-fast), color var(--motion-fast);
}

.search-scope-pill:hover {
    background-color: var(--bg-hover);
    color: var(--text-primary);
}

.search-scope-pill.active,
.search-scope-pill:checked {
    background-color: var(--accent-bg);
    color: var(--accent-color);
}

.search-scope-pill-label {
    /* Pill text */
}

.search-scope-pill-badge {
    min-width: 20px;
    min-height: 20px;
    padding: 0 6px;
    border-radius: 10px;
    background-color: var(--accent-color);
    color: var(--accent-on);
    font-size: var(--font-caption2);
    font-weight: var(--font-weight-bold);
}

.search-query-label {
    font-size: var(--font-footnote);
    color: var(--text-tertiary);
    padding: 4px 0;
}

.search-progress-container {
    /* ProgressWave when playing */
}

.search-results-stack {
    /* GtkStack for scope pages */
}

.search-section {
    margin-bottom: 32px;
}

.search-section-header {
    display: flex;
    justify-content: space-between;
    align-items: center;
    margin: 24px 24px 12px 24px;
}

.search-section-title {
    font-size: var(--font-title3);
    font-weight: var(--font-weight-semibold);
    color: var(--text-primary);
}

.search-section-view-all {
    color: var(--accent-color);
    font-size: var(--font-footnote);
    font-weight: var(--font-weight-medium);
    padding: 4px 8px;
    border-radius: var(--radius-xs);
    transition: background-color var(--motion-fast);
}

.search-section-view-all:hover {
    background-color: var(--accent-bg);
}

.search-section-count {
    font-size: var(--font-footnote);
    color: var(--text-tertiary);
}

.search-results-grid {
    /* FlowBox for albums/artists/genres/playlists */
}

.search-track-list {
    /* ListBox for songs */
}

.search-track-columns-header {
    background-color: var(--surface-panel);
    padding: 0 24px;
    height: 36px;
    border-bottom: 1px solid var(--border-subtle);
    position: sticky;
    top: 0;
    z-index: 10;
}

.search-track-column-header {
    /* Column header buttons */
}

.search-track-column-header-button {
    min-height: 28px;
    padding: 0 8px;
    border-radius: var(--radius-xs);
    background-color: transparent;
    color: var(--text-secondary);
    font-size: var(--font-caption1);
    font-weight: var(--font-weight-semibold);
    text-transform: uppercase;
    letter-spacing: 0.08em;
    transition: background-color var(--motion-fast), color var(--motion-fast);
}

.search-track-column-header-button:hover {
    background-color: var(--bg-hover);
    color: var(--text-primary);
}

.search-track-column-header-button.search-column-sort-active {
    color: var(--accent-color);
}

.search-track-column-header-fixed {
    /* Artwork column - fixed width */
    width: 56px;
    flex-shrink: 0;
}

.search-column-sort-active {
    /* Active sort indicator */
}

.search-top-hero {
    /* 500px hero for top result */
    margin: 0 24px 24px 24px;
    border-radius: var(--radius-xl);
    background-color: var(--surface-panel);
    background-image: linear-gradient(180deg, var(--tint-strong), transparent);
}

.search-top-hero .detail-artwork {
    border-radius: 12px;
    box-shadow: 0 10px 28px var(--shadow-38);
}

.search-top-hero .detail-title {
    font-size: var(--font-title1);
    font-weight: var(--font-weight-semibold);
}

.search-top-hero .album-detail-action-button {
    min-height: 36px;
    padding: 0 18px;
    border-radius: var(--radius-control);
}

.search-progress-wave {
    /* ProgressWave in header */
    height: 28px;
}

.search-skeleton-tile {
    /* Loading skeleton for album/artist tiles */
    background: linear-gradient(90deg, 
        var(--surface-raised) 25%, 
        var(--surface-elevated) 50%, 
        var(--surface-raised) 75%);
    background-size: 200% 100%;
    animation: shimmer 1.5s infinite;
    border-radius: 12px;
}

.search-skeleton-row {
    /* Loading skeleton for track rows */
    background: linear-gradient(90deg, 
        var(--surface-raised) 25%, 
        var(--surface-elevated) 50%, 
        var(--surface-raised) 75%);
    background-size: 200% 100%;
    animation: shimmer 1.5s infinite;
}

@keyframes shimmer {
    0% { background-position: -200% 0; }
    100% { background-position: 200% 0; }
}

/* Query highlight */
.search-query-highlight {
    font-weight: var(--font-weight-semibold);
    color: var(--accent-color);
}

/* Recent queries popover */
.recent-queries-popover {
    max-height: 400px;
}

.recent-queries-list {
    padding: 8px;
}

.recent-query-row {
    padding: 8px 12px;
    border-radius: var(--radius-sm);
    text-align: left;
}

.recent-query-row:hover {
    background-color: var(--bg-hover);
}

.recent-queries-clear {
    color: var(--text-tertiary);
    font-size: var(--font-caption1);
    padding: 8px 12px;
}

.recent-queries-clear:hover {
    color: var(--error);
    background-color: var(--error-soft);
}

/* Empty states per section */
.search-section .empty-state {
    margin: 24px;
    padding: 24px;
}

.search-section .empty-state-icon {
    font-size: 48px;
    color: var(--text-tertiary);
}

.search-section .empty-state-title {
    font-size: var(--font-body);
    font-weight: var(--font-weight-semibold);
    color: var(--text-primary);
    margin-top: 12px;
}

.search-section .empty-state-description {
    font-size: var(--font-footnote);
    color: var(--text-secondary);
    margin-top: 4px;
}

/* Focus rings */
.search-page :focus-visible,
.search-track-row:focus-visible,
.search-album-tile:focus-visible,
.search-artist-tile:focus-visible,
.search-playlist-tile:focus-visible {
    outline: 2px solid var(--border-focus);
    outline-offset: 2px;
}

/* Reduced motion */
@media (prefers-reduced-motion: reduce) {
    .search-page * {
        transition-duration: 1ms !important;
        animation-duration: 1ms !important;
    }
}
```

---

## PHASE 20: APPLE UI CSS (Add to resources/apple_ui.css)

### 20.1 Apple-Style Search Classes
```css
/* Search page Apple-style overrides */

.search-page .apple-album-tile {
    /* Already defined - works in search */
}

.search-page .apple-album-tile-hover-scrim .apple-album-scrim,
.search-page .apple-album-tile-hover-scrim.hover .apple-album-scrim {
    /* Hover scrim - already defined */
}

.search-page .apple-artist-tile {
    /* Already defined */
}

.search-page .apple-artist-tile-hover-scrim .apple-album-scrim,
.search-page .apple-artist-tile-hover-scrim.hover .apple-album-scrim {
    /* Hover scrim - already defined */
}

/* Search-specific tile sizes */
.search-page .search-album-tile {
    /* 300px default, fits to grid */
}

.search-page .search-artist-tile {
    /* 300px default */
}

.search-page .search-genre-tile {
    /* 180px like GenresPage */
}

.search-page .search-playlist-tile {
    /* 160px like PlaylistsPage */
}

/* Hero artwork */
.search-top-hero .detail-artwork {
    border-radius: 12px;
    box-shadow: 0 10px 28px var(--shadow-38);
}

.search-top-hero .detail-artwork-image {
    border-radius: 12px;
}

/* Action buttons with artwork tint */
.search-top-hero .album-detail-action-button {
    background-color: var(--detail-action-bg);
    color: var(--detail-action-on);
}

.search-top-hero .album-detail-action-button:hover {
    background-color: var(--detail-action-hover);
}

.search-top-hero .album-detail-play-button {
    font-weight: var(--font-weight-bold);
    box-shadow: 0 4px 12px var(--shadow-20);
}
```

---

## PHASE 21: TRACKROW QUERY HIGHLIGHT SUPPORT

### 21.1 TrackRow.hpp - Add Label Getters
```cpp
// In TrackRow.hpp - ADD public getters for labels
class TrackRow {
public:
    // ... existing ...
    
    GtkWidget* get_title_label() const { return title_label_.get(); }
    GtkWidget* get_artist_label() const { return artist_label_.get(); }
    GtkWidget* get_album_label() const { return album_label_.get(); }
    
    // ... existing ...
};
```

### 21.2 AppleAlbumTile.hpp - Add Label Getters
```cpp
// In AppleAlbumTile.hpp - ADD public getters
class AppleAlbumTile {
public:
    // ... existing ...
    
    GtkWidget* get_name_label() const { return name_label_; }
    GtkWidget* get_artist_label() const { return artist_label_; }
    
    // ... existing ...
};
```

---

## PHASE 22: BUILD SYSTEM UPDATES

### 22.1 CMakeLists.txt (frontend) - Ensure All Components Linked
```cmake
# In frontend/CMakeLists.txt - ensure these are in lollypop-frontend sources:
# ui/components/AppleAlbumTile.cpp
# ui/components/AppleArtistTile.cpp
# ui/components/TrackRow.cpp
# ui/components/PlaylistItem.cpp
# ui/components/ProgressWave.cpp
# ui/components/EqualizerIndicator.cpp
# ui/components/ArtworkView.cpp
# ui/components/EmptyState.cpp
# ui/components/ErrorState.cpp
# ui/components/LoadingState.cpp
# ui/components/PlaylistDialogs.cpp
# ui/components/SyncedLyricsView.cpp
# panels/progress_wave.cpp
# ui/theme/ThemeManager.cpp
```

---

## PHASE 23: TESTING CHECKLIST

### 23.1 Manual Test Cases
- [ ] Empty query → Cloud library browse mode
- [ ] Query "test" → Results in All/Songs/Albums/Artists/Playlists/Genres
- [ ] Scope pills switch correctly, persist across restarts
- [ ] Column sort/resize/visibility in Songs section persists
- [ ] Genre filter popover works in Songs scope
- [ ] Album tiles: hover scrim, play button, favourite, context menu
- [ ] Artist tiles: hover scrim, play button, context menu
- [ ] TrackRow: equalizer, cloud badge, like, context menu
- [ ] Playlist items: context menu (rename/delete)
- [ ] Genre tiles: click → GenreDetailPage
- [ ] Top result hero appears for strong matches
- [ ] Progress wave shows when playing from search
- [ ] Query highlighting works in all labels
- [ ] Recent queries dropdown works
- [ ] History back/forward restores scroll
- [ ] Config persists in ~/.config/lollypop-cpp/search.ini
- [ ] Sticky header works in MiddleLibrary
- [ ] Artwork tint from top result applies to header
- [ ] Dark/light theme works
- [ ] Reduced motion respected
- [ ] Keyboard navigation (arrows, Enter, Escape)
- [ ] Focus rings visible
- [ ] Screen reader labels present
- [ ] Lazy loading: artwork loads only when visible
- [ ] Pagination: load more on scroll (Songs section)
- [ ] Cloud badge (☁) on remote tracks
- [ ] Upload to Cloud dialog works
- [ ] Empty states per section
- [ ] Loading skeletons while searching
- [ ] Error state with retry

---

## SUMMARY: FILES TO MODIFY

| File | Changes |
|------|---------|
| `frontend/include/ui/pages/SearchResultsPage.hpp` | +150 lines: new types, members, methods |
| `frontend/src/ui/pages/SearchResultsPage.cpp` | ~2000 lines: complete rewrite of setup_ui, search, results, sections |
| `resources/style.css` | +300 lines: search page styles |
| `resources/apple_ui.css` | +50 lines: Apple-style search overrides |
| `frontend/src/panels/middle_library.cpp` | +30 lines: sticky header integration |
| `frontend/src/ui/components/TrackRow.hpp/cpp` | +10 lines: label getters |
| `frontend/src/ui/components/AppleAlbumTile.hpp/cpp` | +10 lines: label getters |
| `frontend/src/ui/components/AppleArtistTile.hpp/cpp` | +5 lines: label getters (if needed) |

**Total: ~2500 lines of new/modified frontend code, zero backend changes.**