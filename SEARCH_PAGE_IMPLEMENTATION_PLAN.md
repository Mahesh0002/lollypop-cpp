# Search Page Implementation Plan - Detailed Code Changes

This document specifies **exact code changes** needed in `SearchResultsPage.cpp/hpp` and related files to implement all 50+ modifications. All changes are **frontend-only** — reuse existing components.

---

## FILES TO MODIFY

| File | Purpose |
|------|---------|
| `frontend/src/ui/pages/SearchResultsPage.cpp` | Main implementation (major rewrite) |
| `frontend/include/ui/pages/SearchResultsPage.hpp` | New members, types, callbacks |
| `resources/style.css` | Search-specific CSS classes |
| `resources/apple_ui.css` | Apple-style search classes |
| `frontend/src/panels/middle_library.cpp` | Sticky header integration |
| `frontend/src/ui/components/TrackRow.cpp` | Query highlighting support |
| `frontend/src/ui/components/AppleAlbumTile.cpp` | Query highlighting support |
| `frontend/src/ui/components/AppleArtistTile.cpp` | Query highlighting support |

---

## PHASE 1: CORE ARCHITECTURE (SearchResultsPage.hpp)

### 1.1 New Includes & Forward Declarations
```cpp
// SearchResultsPage.hpp - ADD to includes
#include "ui/components/AppleAlbumTile.hpp"
#include "ui/components/AppleArtistTile.hpp"
#include "ui/components/PlaylistItem.hpp"
#include "ui/components/ProgressWave.hpp"
#include "ui/components/SyncedLyricsView.hpp"
#include "ui/components/EmptyState.hpp"
#include "ui/components/ErrorState.hpp"
#include "ui/components/LoadingState.hpp"
#include "panels/progress_wave.hpp"
#include "ui/theme/ThemeManager.hpp"
#include <gdk/gdk.h>  // for GdkRGBA
```

### 1.2 New Types & Structs
```cpp
// ADD to SearchResultsPage class (private section)

enum class SearchSectionType { Songs, Albums, Artists, Playlists, Genres };

struct SectionData {
    SearchSectionType type;
    GtkWidget* container = nullptr;           // FlowBox or ListBox
    GtkWidget* header = nullptr;              // Section header widget
    GtkWidget* empty_state = nullptr;         // Per-section EmptyState
    GtkWidget* loading_skeleton = nullptr;    // Per-section skeleton
    bool visible = false;
    bool has_results = false;
    std::vector<std::unique_ptr<AppleAlbumTile>> album_tiles;
    std::vector<std::unique_ptr<AppleArtistTile>> artist_tiles;
    std::vector<std::unique_ptr<TrackRow>> track_rows;
    std::vector<std::unique_ptr<PlaylistItem>> playlist_items;
    std::vector<std::string> track_ids;       // For playback queue
};

struct SearchConfig {
    SearchScope scope = SearchScope::All;
    std::string sort_column = "title";
    bool sort_ascending = true;
    std::string genre_filter;
    bool cloud_browse_mode = false;
    std::vector<std::string> recent_queries;  // max 15
    // Column visibility
    bool col_artist = true, col_album = true, col_year = true;
    bool col_genre = true, col_date_added = true, col_duration = true;
    bool col_play_count = true, col_favourite = true;
    // Column widths (0 = auto)
    int colwidth_title = 0, colwidth_artist = 0, colwidth_album = 0;
    int colwidth_year = 0, colwidth_genre = 0, colwidth_date_added = 0;
    int colwidth_duration = 0, colwidth_play_count = 0;
};

struct HistoryEntry {
    std::string query;
    SearchScope scope;
    double scroll_offset = 0.0;
};
```

### 1.3 New Member Variables
```cpp
// ADD to SearchResultsPage private section:

// UI Containers
std::unique_ptr<GtkWidget, WidgetDeleter> stack_;           // GtkStack for scope pages
std::unique_ptr<GtkWidget, WidgetDeleter> sticky_header_;   // Pinned header overlay
std::unique_ptr<GtkWidget, WidgetDeleter> search_entry_;    // Hero search entry
std::unique_ptr<GtkWidget, WidgetDeleter> recent_queries_popover_;
std::unique_ptr<GtkWidget, WidgetDeleter> filter_chips_box_; // Local/Cloud/Genres chips
std::unique_ptr<GtkWidget, WidgetDeleter> scope_pills_box_;  // All/Songs/Albums/Artists
std::unique_ptr<GtkWidget, WidgetDeleter> progress_wave_container_;
std::unique_ptr<ProgressWave> progress_wave_;
std::unique_ptr<SyncedLyricsView> synced_lyrics_view_;

// Section Data (one per scope)
std::array<SectionData, 5> sections_;  // indexed by SearchSectionType

// Config & State
SearchConfig config_;
std::vector<HistoryEntry> history_;
int history_index_ = -1;
std::string current_query_;
uint64_t current_generation_ = 0;

// Artwork tint
std::string palette_artwork_path_;

// Debounce & Loading
bool is_searching_ = false;
guint debounce_source_id_ = 0;
std::string pending_query_;

// Callbacks
std::function<void()> on_view_all_albums_;
std::function<void()> on_view_all_artists_;
std::function<void()> on_view_all_songs_;
std::function<void()> on_view_all_playlists_;
std::function<void()> on_view_all_genres_;
```

### 1.4 New Public Methods
```cpp
// ADD to public section:
void set_view_all_albums_callback(std::function<void()> cb);
void set_view_all_artists_callback(std::function<void()> cb);
void set_view_all_songs_callback(std::function<void()> cb);
void set_view_all_playlists_callback(std::function<void()> cb);
void set_view_all_genres_callback(std::function<void()> cb);

const std::string& palette_artwork_path() const { return palette_artwork_path_; }
void set_progress_wave_visible(bool visible);
void update_progress_wave(const Track& current_track);
```

### 1.5 New Private Methods
```cpp
// ADD to private section:

// Config persistence
void load_search_config();
void save_search_config();

// Stack & Sections
void setup_stack_and_sections();
void create_section(SearchSectionType type);
void show_section(SearchSectionType type);
void hide_section(SearchSectionType type);

// Sticky Header
void setup_sticky_header(MiddleLibrary* middle);
void update_sticky_header_visibility();

// Search Entry & Recent Queries
void setup_search_entry();
void show_recent_queries_popover();
void add_recent_query(const std::string& query);

// Filter Chips
void setup_filter_chips();
void on_filter_chip_toggled(const std::string& filter, bool active);

// Scope Pills
void setup_scope_pills();
void update_scope_pill_counts();
void on_scope_pill_clicked(SearchSectionType type);

// Section Rendering
void render_albums_section(const std::vector<Track>& tracks);
void render_artists_section(const std::vector<Track>& tracks);
void render_songs_section(const std::vector<Track>& tracks);
void render_playlists_section(const std::vector<Track>& tracks);
void render_genres_section(const std::vector<Track>& tracks);

// Section Helpers
void create_section_header(SearchSectionType type, const char* title, size_t count);
void create_empty_state(SearchSectionType type, const char* message);
void create_loading_skeletons(SearchSectionType type);
void clear_section(SearchSectionType type);

// Album/Artist Tiles
void populate_album_tiles(SearchSectionType type, const std::vector<Album>& albums);
void populate_artist_tiles(SearchSectionType type, const std::vector<Artist>& artists);
void connect_tile_scroll_lazy_loading(SearchSectionType type);

// TrackRow with Full Columns
void populate_track_rows(SearchSectionType type, const std::vector<Track>& tracks);
TrackRowOptions make_track_row_options() const;
void setup_track_columns_header(SearchSectionType type);
void on_track_column_sort(const char* field);
void on_track_column_visibility_changed(const char* column, bool visible);
void on_track_column_resize(TrackColumnRole left, TrackColumnRole right, int delta);

// Genre Filter
void setup_genre_filter_popover(SearchSectionType type);
void rebuild_genre_filter(SearchSectionType type);

// Playlists
void populate_playlist_items(SearchSectionType type, const std::vector<Playlist>& playlists);

// Genres
void populate_genre_tiles(SearchSectionType type, const std::vector<GenreEntry>& genres);

// Top Result Hero
void render_top_result_hero(const Track& top_track);
void clear_top_result_hero();

// Progress Wave
void setup_progress_wave();
void show_progress_wave_for_track(const Track& track);
void hide_progress_wave();

// History & Navigation
void push_history(const std::string& query, SearchScope scope, double scroll);
void restore_history(int index);
double current_scroll_offset() const;

// Artwork Tint
void update_palette_from_top_result(const std::vector<Track>& tracks);

// Query Highlighting
std::string highlight_query_in_text(const std::string& text) const;

// Results Processing (enhanced)
void apply_sectioned_results_enhanced(uint64_t generation, std::vector<Track>&& tracks);
std::vector<Album> extract_albums_from_tracks(const std::vector<Track>& tracks);
std::vector<Artist> extract_artists_from_tracks(const std::vector<Track>& tracks);
std::vector<Playlist> extract_playlists_from_tracks(const std::vector<Track>& tracks);
std::vector<GenreEntry> extract_genres_from_tracks(const std::vector<Track>& tracks);

// Cloud Library
void render_cloud_library_results(const std::vector<Track>& tracks);
```