/**
 * Lollypop C++ - Search Results Page
 * Displays search results with lazy loading.
 *
 * The page owns no scrolled window of its own: MiddleLibrary provides one
 * shared scroller for the whole middle panel. Results are fetched on a worker
 * thread and applied on the main thread only when the generation still
 * matches, so fast typing can never flash stale results.
 */

#pragma once

#include <gtk/gtk.h>
#include <adwaita.h>
#include <sigc++/sigc++.h>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <array>
#include <unordered_set>
#include <map>
#include <set>
#include <optional>

#include "ui/components/LibraryPage.hpp"
#include "ui/components/TrackListMetrics.hpp"
#include "ui/components/TrackRow.hpp"
#include "ui/components/AppleAlbumTile.hpp"
#include "ui/components/AppleArtistTile.hpp"
#include "ui/components/ArtworkView.hpp"
#include "ui/components/PlaylistItem.hpp"
#include "ui/components/SyncedLyricsView.hpp"
#include "ui/components/EmptyState.hpp"
#include "ui/components/ErrorState.hpp"
#include "ui/components/LoadingState.hpp"
#include "panels/progress_wave.hpp"
#include "ui/theme/ThemeManager.hpp"
#include "services/ILibraryService.hpp"
#include <gdk/gdk.h>

namespace lollypop {

// Serializes publishing an upload idle source ID with its cancellation and
// the idle callback so a fast idle cannot race a dead source ID.
struct UploadIdleState {
    std::mutex mutex;
    guint id = 0;
    bool done = false;
};

class MainWindow;
class BackendController;
class MiddleLibrary;

class SearchResultsPage : public LibraryPage {
public:
    SearchResultsPage(MainWindow* main_window,
                      ILibraryService* library_service,
                      BackendController* backend_controller);
    ~SearchResultsPage();

    SearchResultsPage(const SearchResultsPage&) = delete;
    SearchResultsPage& operator=(const SearchResultsPage&) = delete;

    GtkWidget* get_widget() const { return widget_.get(); }
    void refresh() override;
    std::string get_page_id() const override { return "search"; }

    enum class SearchScope { All, Songs, Albums, Artists, Playlists, Genres };
    enum class SearchSectionType { Songs, Albums, Artists, Playlists, Genres };

    void search(const std::string& query);
    // Re-render already-fetched results for the current scope without a remote fetch.
    void re_render_with_scope();
    // Called by MiddleLibrary when the shared scroller moves.
    void handle_scroll(GtkAdjustment* adjustment);
    // Load cloud library content (shown when search query is empty).
    void load_cloud_library();
    // Empty-query landing page and its paged View all lists.
    void show_browse();

    // Sticky header getter for MiddleLibrary
    GtkWidget* get_sticky_header() { return sticky_header_.get(); }
    void reattach_sticky_header();

    // Hero search entry getter (for focus on page entry).
    GtkWidget* get_search_entry() { return search_entry_.get(); }

    // Called by the scroll lazy-loading trampoline (free function at file scope)
    // to update visible artwork for a section when the user scrolls into it.
    void update_visible_artwork_for_section(SearchSectionType type);

    // View All callbacks
    void set_view_all_albums_callback(std::function<void()> cb);
    void set_view_all_artists_callback(std::function<void()> cb);
    void set_view_all_songs_callback(std::function<void()> cb);
    void set_view_all_playlists_callback(std::function<void()> cb);
    void set_view_all_genres_callback(std::function<void()> cb);

    // Palette/artwork tint
    std::string palette_artwork_path() const override { return palette_artwork_path_; }

    // Progress wave
    void set_progress_wave_visible(bool visible);
    void update_progress_wave(const Track& current_track);

private:
    struct GenreEntry {
        std::string name;
        size_t album_count = 0;
        size_t track_count = 0;
        std::string artwork_path;
        std::vector<std::string> track_ids;
        std::set<std::string> albums;  // unique album names per genre
    };

    // Use global types from types.hpp for Album, Artist, Playlist
    // Local extensions for search-specific data
    struct AlbumExt {
        int track_count = 0;
    };

    struct ArtistExt {
        int album_count = 0;
        int track_count = 0;
    };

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
        std::string source_filter = "all";  // "all", "local", "cloud"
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

    struct WidgetDeleter {
        void operator()(GtkWidget* w) const {
            if (w) g_object_unref(w);
        }
    };

    // UI Containers
    std::unique_ptr<GtkWidget, WidgetDeleter> widget_;                    // Root widget
    std::unique_ptr<GtkWidget, WidgetDeleter> sticky_header_;             // Pinned header overlay
    std::unique_ptr<GtkWidget, WidgetDeleter> header_hover_revealer_;     // Hover-revealed tags
    std::unique_ptr<GtkWidget, WidgetDeleter> header_hover_box_;          // Container for hover tags
    bool header_hovered_ = false;
    std::unique_ptr<GtkWidget, WidgetDeleter> search_entry_;              // Hero search entry
    std::unique_ptr<GtkWidget, WidgetDeleter> search_spinner_;            // Search activity spinner
    std::unique_ptr<GtkWidget, WidgetDeleter> search_label_;              // "Search" title (collapses when searching)
    std::unique_ptr<GtkWidget, WidgetDeleter> recent_queries_popover_;
    std::unique_ptr<GtkWidget, WidgetDeleter> recent_queries_btn_;        // History/clock icon button
    std::unique_ptr<GtkWidget, WidgetDeleter> filter_chips_box_;          // Local/Cloud/Genres chips
    // Genre picker (adopted from SongsPage)
    GtkWidget* genre_button_ = nullptr;
    GtkWidget* genre_button_label_ = nullptr;
    GtkWidget* genre_popover_ = nullptr;
    GtkWidget* genre_search_ = nullptr;
    GtkWidget* genre_list_ = nullptr;
    GtkWidget* genre_clear_button_ = nullptr;
    GtkWidget* genre_count_label_ = nullptr;
    int genre_total_tracks_ = 0;
    // Sort menu (adopted from AlbumsPage/ArtistsPage)
    GtkWidget* sort_button_ = nullptr;
    GSimpleActionGroup* sort_action_group_ = nullptr;
    std::unique_ptr<GtkWidget, WidgetDeleter> scope_pills_box_;           // All/Songs/Albums/Artists
    bool updating_pills_ = false;  // guard against re-entrant toggled signals while bulk-setting state
    std::unique_ptr<GtkWidget, WidgetDeleter> progress_wave_container_;
    std::unique_ptr<GtkWidget, WidgetDeleter> query_label_;
    std::unique_ptr<GtkWidget, WidgetDeleter> upload_button_;
    std::unique_ptr<GtkWidget, WidgetDeleter> content_area_;              // Main content box
    std::unique_ptr<GtkWidget, WidgetDeleter> stack_;                     // GtkStack for scope pages
    std::unique_ptr<GtkWidget, WidgetDeleter> empty_state_;
    std::unique_ptr<GtkWidget, WidgetDeleter> empty_title_;
    std::unique_ptr<GtkWidget, WidgetDeleter> empty_desc_;
    std::unique_ptr<GtkWidget, WidgetDeleter> empty_actions_box_;  // action buttons for empty states
    std::unique_ptr<GtkWidget, WidgetDeleter> top_hero_widget_;
    std::unique_ptr<ArtworkView> hero_artwork_view_owner_;
    std::unique_ptr<GtkWidget, WidgetDeleter> browse_page_;
    GtkWidget* browse_tracks_ = nullptr;
    GtkWidget* browse_all_music_tracks_ = nullptr;
    GtkWidget* browse_tracks_header_ = nullptr;
    GtkWidget* browse_all_music_header_ = nullptr;
    GtkWidget* browse_recent_albums_ = nullptr;
    GtkWidget* browse_albums_ = nullptr;
    GtkWidget* browse_genres_ = nullptr;
    GtkWidget* browse_artists_ = nullptr;
    GtkWidget* browse_message_ = nullptr;
    GtkWidget* browse_back_btn_ = nullptr;  // "← Back" from browse sub-page to Landing (#26)
    std::vector<std::unique_ptr<TrackRow>> browse_rows_;
    std::vector<std::unique_ptr<AppleAlbumTile>> browse_tiles_;
    std::vector<std::unique_ptr<AppleArtistTile>> browse_artist_tiles_;
    enum class BrowseMode { Landing, RecentTracks, RecentAlbums, Albums, Genres, Artists, AllMusic, AlbumTracks };
    BrowseMode browse_mode_ = BrowseMode::Landing;
    BrowseMode browse_return_mode_ = BrowseMode::Landing;  // sub-page to return to from album view
    bool browse_loading_ = false;
    bool browse_has_more_ = false;
    size_t browse_offset_ = 0;

    // Incremental TrackRow creation: rows are added in small chunks across
    // idle callbacks so the GTK main loop stays responsive while a page loads.
    bool browse_chunking_ = false;
    guint browse_chunk_source_id_ = 0;
    std::vector<Track> browse_pending_tracks_;
    size_t browse_pending_index_ = 0;
    BrowseMode browse_pending_mode_ = BrowseMode::Landing;
    std::vector<Track> all_music_tracks_;  // full sorted All Music catalogue
    // AllMusic windowing: keep only visible rows mounted to avoid 10k-widget cost.
    size_t all_music_window_start_ = 0;
    size_t all_music_window_count_ = 0;
    std::unordered_map<std::string, std::vector<TrackRow*>> browse_artwork_index_;

    // Inline "view this album's / genre's tracks" view (stays on search page)
    std::optional<Album> viewing_album_;
    std::optional<std::vector<Track>> viewing_tracks_;
    std::unique_ptr<GtkWidget, WidgetDeleter> album_tracks_page_;  // stack page holding header + track list
    GtkWidget* album_tracks_list_ = nullptr;   // GtkListBox of TrackRow
    GtkWidget* album_tracks_back_btn_ = nullptr;  // Back button in the header
    GtkWidget* album_tracks_title_ = nullptr;     // album title label in header
    GtkWidget* album_tracks_no_tracks_msg_ = nullptr;  // "No tracks" message (avoid duplicates #27)
    std::vector<std::unique_ptr<TrackRow>> album_track_rows_;
    std::vector<std::string> saved_result_track_ids_;  // result_track_ids_ before entering album view

    // Core dependencies (from original header)
    MainWindow* main_window_ = nullptr;
    ILibraryService* library_service_ = nullptr;
    BackendController* backend_controller_ = nullptr;
    std::unordered_set<std::string> favourite_album_ids_;

    // Legacy scope filter chips (for compatibility)
    std::unique_ptr<GtkWidget, WidgetDeleter> scope_box_;
    std::unique_ptr<GtkWidget, WidgetDeleter> scope_all_btn_;
    std::unique_ptr<GtkWidget, WidgetDeleter> scope_songs_btn_;
    std::unique_ptr<GtkWidget, WidgetDeleter> scope_albums_btn_;
    std::unique_ptr<GtkWidget, WidgetDeleter> scope_artists_btn_;

    // Section Data (one per scope)
    std::array<SectionData, 5> sections_;  // indexed by SearchSectionType

    // Progress Wave & Lyrics
    std::unique_ptr<ProgressWave> progress_wave_;
    std::unique_ptr<SyncedLyricsView> synced_lyrics_view_;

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
    bool suppress_search_changed_ = false;
    std::string suppress_search_changed_text_;
    guint suppress_clear_source_id_ = 0;
    guint debounce_source_id_ = 0;
    std::string pending_query_;
    std::shared_ptr<std::atomic<bool>> active_search_cancel_flag_;

    // Callbacks
    std::function<void()> on_view_all_albums_;
    std::function<void()> on_view_all_artists_;
    std::function<void()> on_view_all_songs_;
    std::function<void()> on_view_all_playlists_;
    std::function<void()> on_view_all_genres_;

    // Cloud library browse: owned joinable worker (never detached).
    std::mutex cloud_worker_mutex_;
    std::thread cloud_worker_;
    std::atomic<uint64_t> cloud_job_{0};
    std::shared_ptr<std::atomic<bool>> cloud_cancel_flag_;
    bool cloud_browse_mode_ = false;

    // Upload dialog widgets
    GtkWidget* upload_dialog_ = nullptr;
    GtkWidget* upload_url_entry_ = nullptr;
    GtkWidget* upload_album_check_ = nullptr;
    GtkWidget* upload_log_scrolled_ = nullptr;   // scrollable log (#31)
    GtkWidget* upload_log_label_ = nullptr;      // scrollable log label (#31)
    GtkWidget* upload_progress_bar_ = nullptr;   // progress bar (#31)
    GtkWidget* upload_cancel_btn_ = nullptr;     // cancel button (#31)
    GtkWidget* upload_download_btn_ = nullptr;

    std::string pending_upload_query_;
    bool pending_upload_album_ = false;
    std::atomic<uint64_t> upload_job_generation_{0};
    std::shared_ptr<UploadIdleState> upload_idle_state_ =
        std::make_shared<UploadIdleState>();

    // Sectioned result data (populated by apply_sectioned_results).
    std::vector<Track> top_results_;   // first N most-relevant tracks
    std::vector<Track> all_tracks_;    // unfiltered master result set
    std::vector<Track> songs_;         // currently displayed tracks
    std::vector<Album> albums_;        // unique albums
    std::vector<Artist> artists_;      // unique artists
    std::vector<Playlist> playlists_;  // matched playlists
    std::vector<GenreEntry> genres_;   // genres from tracks
    SearchScope scope_ = SearchScope::All;
    std::vector<std::string> result_track_ids_;
    Track hero_track_;                 // Track for top result hero
    ArtworkView* hero_artwork_view_ = nullptr;  // owned by the widget hierarchy
    std::string hero_artwork_sha256_;           // to match artwork_ready broadcasts

    // Plain C++ object: GWeakRef must not be used on `this`. Main-thread
    // callbacks test the token before touching the page.
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
    guint idle_source_id_ = 0;
    sigc::connection artwork_ready_connection_;

    // Methods
    void setup_ui();
    void setup_browse();
    void load_browse_page();
    // Creates a chunk of TrackRow widgets on the main thread; returns
    // G_SOURCE_CONTINUE while more rows remain, G_SOURCE_REMOVE when done.
    static gboolean browse_create_rows_chunk(gpointer data);
    void cancel_browse_chunking();
    bool sort_all_music_in_place();
    void rebuild_all_music_window(size_t start);
    void update_all_music_window(GtkAdjustment* adjustment);
    void rebuild_browse_artwork_index();
    void show_browse_mode(BrowseMode mode);
    GtkWidget* build_track_columns_header(const TrackRowOptions& options);
    GtkWidget* create_browse_track_header();
    void update_sort_indicators(GtkWidget* header);
    // Inline album-tracks view: show an album's tracks without leaving search page
    void show_album_tracks(const Album& album);
    // Inline genre-tracks view: list every remote song in a genre card
    void show_genre_tracks(const std::string& genre);
    void go_back_to_search_results();
    void setup_album_tracks_page();
    void render_album_tracks(const Album& album);
    void setup_search_header();  // Kept for compatibility - will be refactored
    void set_content(GtkWidget* child);

    // Config persistence
    void load_search_config();
    void save_search_config();

    // Stack & Sections
    void setup_stack_and_sections();
    void create_section(SearchSectionType type);
    void show_section(SearchSectionType type);
    void hide_section(SearchSectionType type);
    void update_scope_pills_for_scope(SearchSectionType type);

    // Sticky Header
    void setup_sticky_header(MiddleLibrary* middle);
    void update_sticky_header_visibility();
    void set_header_hovered(bool hovered);

    // Search Entry & Recent Queries
    void setup_search_entry();
    void set_search_entry_text(const std::string& text);
    void set_search_spinner(bool active);
    void show_recent_queries_popover();
    void add_recent_query(const std::string& query);
    void rebuild_recent_queries_popover();

    // Filter Chips
    void setup_filter_chips();
    void on_filter_chip_toggled(const std::string& filter, bool active);

    // Scope Pills
    void setup_scope_pills();
    void update_scope_pill_counts();
    void on_scope_pill_selected(SearchScope scope);

    // Section Rendering
    void render_albums_section(const std::vector<Track>& tracks);
    void render_artists_section(const std::vector<Track>& tracks);
    void render_songs_section(const std::vector<Track>& tracks);
    void render_playlists_section(const std::vector<Playlist>& playlists);
    void render_genres_section(const std::vector<GenreEntry>& genres);

    // Section Helpers
    void create_section_header(SearchSectionType type, const char* title, size_t count);
    GtkWidget* create_empty_state_widget(SearchSectionType type);
    GtkWidget* create_loading_skeletons_widget(SearchSectionType type);
    void clear_section(SearchSectionType type);

    // Album/Artist Tiles
    void populate_album_tiles(SearchSectionType type, const std::vector<Album>& albums);
    void populate_artist_tiles(SearchSectionType type, const std::vector<Artist>& artists);
    void connect_tile_scroll_lazy_loading(SearchSectionType type);

    // TrackRow with Full Columns
    void populate_track_rows(SearchSectionType type, const std::vector<Track>& tracks);
    std::vector<Track> filtered_and_sorted_tracks() const;
    TrackRowOptions make_track_row_options() const;
    void setup_track_columns_header(SearchSectionType type);
    void on_track_column_sort(const char* field);
    void on_track_column_visibility_changed(const char* column, bool visible);
    void on_track_column_resize(TrackColumnRole left, TrackColumnRole right, int delta);
    static void on_track_column_sort_clicked(GtkButton* button, gpointer user_data);

    // Genre Filter
    void setup_genre_filter_popover(SearchSectionType type);
    void rebuild_genre_filter(SearchSectionType type);
    void refresh_genre_rows();
    void apply_genre_search();
    GtkWidget* make_genre_row(const std::string& value, const std::string& label,
                              int count);
    void set_genre_filter(const std::string& genre);
    void update_filter_controls();
    static void on_genre_row_clicked(GtkButton* button, gpointer user_data);
    static void on_genre_search_changed(GtkSearchEntry* entry, gpointer user_data);
    static void on_genre_popover_shown(GtkWidget* widget, gpointer user_data);
    static void on_genre_clear_clicked(GtkButton* button, gpointer user_data);

    // Sort menu
    void setup_sort_menu();
    void update_sort_action_states();
    void set_sort_column(const std::string& column, bool ascending);
    static void on_sort_action(GSimpleAction* action, GVariant*, gpointer user_data);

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
    void populate_result_cache(const std::vector<Track>& tracks);
    std::vector<Album> extract_albums_from_tracks(const std::vector<Track>& tracks);
    std::vector<Artist> extract_artists_from_tracks(const std::vector<Track>& tracks);
    std::vector<Playlist> extract_playlists_from_tracks(const std::vector<Track>& tracks);
    std::vector<GenreEntry> extract_genres_from_tracks(const std::vector<Track>& tracks);

    // Cloud Library

    // Header expansion
    void update_header_expansion();

    // Search Logic
    void on_search_activated();
    void on_search_changed();
    static gboolean on_debounce_timeout(gpointer data);
    void cancel_debounce();
    void cancel_active_search();

    // Scope handling
    void set_scope(SearchScope scope);
    SearchSectionType SearchScopeToSection(SearchScope scope);
    void update_scope_buttons();

    // Playback callbacks
    void on_track_played(const Track& track, size_t index);
    void on_track_liked(const Track& track, bool liked);
    void on_album_played(const Album& album);
    void on_artist_played(const Artist& artist);
    void on_album_play_toggled(const Album& album);
    void on_artist_play_toggled(const Artist& artist);
    void on_album_clicked(const Album& album);
    void on_artist_clicked(const Artist& artist);
    void on_playlist_clicked(const Playlist& playlist);
    void on_playlist_played(const Playlist& playlist);
    void on_genre_played(const Album& genre);
    void on_genre_play_toggled(const Album& genre);
    void on_genre_clicked(const Album& genre);
    void on_track_played_shuffled(const Track& track);

    // Called by the controller on the GTK main thread when remote artwork
    // becomes available; refreshes any stale rows for that artwork sha256.
    void on_artwork_ready(const std::string& sha, const std::string& path);

    // Upload to Cloud
    void on_upload_clicked();
    void on_upload_download();
    void on_upload_download_finished(const std::string& out,
                                     const std::string& err, int exit_code);
    void on_upload_response(int response_id);
    void run_upload_command(const std::vector<std::string>& args,
                            std::string& out, std::string& err, int& exit_code);
    static void run_upload_command_popen(
        const std::vector<std::string>& args,
        std::string& out, std::string& err, int& exit_code,
        const std::function<void(const std::string&)>& on_output = {});
    void append_upload_log(const std::string& text);

    // Helpers
    std::vector<std::string> track_ids_for_album(const std::string& album_name) const;
    std::vector<std::string> track_ids_for_artist(const std::string& artist_name) const;
    size_t track_index_of(const std::string& track_id) const;
    void show_empty_state(const std::string& message);
    void show_cloud_empty_state(const std::string& message);
    void add_empty_action(const char* label, std::function<void()> cb);

    // Single empty-state presentation (adopted from AlbumsPage EmptyState pattern).
    void present_empty_state(const std::string& title, const std::string& message);
    void apply_cloud_library_results(uint64_t generation, std::vector<Track>&& tracks);
    void apply_sectioned_results(uint64_t generation, std::vector<Track>&& tracks);  // Legacy
    void rebuild_list();  // Legacy
    void clear_rows();    // Legacy
};

} // namespace lollypop