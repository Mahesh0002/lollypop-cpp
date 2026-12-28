/**
 * Lollypop C++ - Search Results Page Implementation
 * Worker-thread search with generation checks and main-thread application.
 */

#include "ui/pages/SearchResultsPage.hpp"
#include "main_window.hpp"
#include "controller.hpp"
#include "panels/middle_library.hpp"
#include "services/IPlayerService.hpp"
#include "ui/components/TrackRow.hpp"
#include "ui/components/AppleAlbumTile.hpp"
#include "ui/components/AppleArtistTile.hpp"
#include "ui/components/PlaylistItem.hpp"
#include "ui/components/ArtworkView.hpp"
#include "ui/theme/ThemeManager.hpp"
#include "util/accessibility.hpp"
#include "util/safe_gtk.hpp"
#include "config/i18n.hpp"
#include "remote/cancellation.hpp"
#include "ui/components/PlaylistDialogs.hpp"

#include <gtk/gtk.h>
#include <adwaita.h>
#include <algorithm>
#include <cctype>
#include <iostream>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_set>
#include <random>

namespace lollypop {

namespace {

// SQLite storage is shared with the UI thread; serialising searches keeps
// concurrent queries from overlapping while still keeping the UI responsive.
std::mutex g_search_mutex;

struct SearchResultPayload {
    std::shared_ptr<std::atomic<bool>> alive;
    SearchResultsPage* page;
    uint64_t generation;
    std::vector<Track> tracks;
};

struct BrowsePayload {
    std::shared_ptr<std::atomic<bool>> alive;
    SearchResultsPage* page;
    uint64_t generation;
    int mode;
    int limit;
    std::vector<Track> tracks;
    std::vector<Album> recent_albums;
    std::vector<Album> albums;
    std::vector<Album> genres;
    std::vector<Artist> artists;
};

struct BrowseChunkPayload {
    std::shared_ptr<std::atomic<bool>> alive;
    SearchResultsPage* page;
    uint64_t generation;
};

struct GenreTracksPayload {
    std::shared_ptr<std::atomic<bool>> alive;
    SearchResultsPage* page;
    uint64_t generation;
    std::string genre;
    std::vector<Track> tracks;
};

void free_search_result(gpointer data) {
    delete static_cast<SearchResultPayload*>(data);
}

enum class UploadJobKind { Download };

struct UploadJobPayload {
    std::shared_ptr<std::atomic<bool>> alive;
    SearchResultsPage* page;
    uint64_t job_generation;
    std::shared_ptr<UploadIdleState> idle_state;
    UploadJobKind kind;
    std::string out;
    std::string err;
    int exit_code = 0;
};

void free_upload_job(gpointer data) {
    delete static_cast<UploadJobPayload*>(data);
}

struct UploadLogPayload {
    std::shared_ptr<std::atomic<bool>> alive;
    SearchResultsPage* page;
    uint64_t job_generation;
    std::string line;
};

void free_upload_log(gpointer data) {
    delete static_cast<UploadLogPayload*>(data);
}

std::string normalize_genre_key(const std::string& value) {
    std::string key;
    for (char ch : value) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c == ' ' || c == '\t') {
            if (!key.empty()) key += ' ';
        } else {
            key += static_cast<char>(std::tolower(c));
        }
    }
    while (!key.empty() && key.back() == ' ') key.pop_back();
    return key;
}

void trim_genre_label(std::string& value) {
    const std::size_t first = value.find_first_not_of(" \t");
    if (first == std::string::npos) {
        value.clear();
        return;
    }
    const std::size_t last = value.find_last_not_of(" \t");
    value = value.substr(first, last - first + 1);
}

int compare_tracks_for_sort(const Track& a, const Track& b,
                            const std::string& column) {
    int cmp = 0;
    if (column == "artist") cmp = a.artist.compare(b.artist);
    else if (column == "album") cmp = a.album.compare(b.album);
    else if (column == "year")
        cmp = (a.year < b.year) ? -1 : (a.year > b.year) ? 1 : 0;
    else if (column == "genre") cmp = a.genre.compare(b.genre);
    else if (column == "date_added")
        cmp = (a.date_added < b.date_added) ? -1 :
              (a.date_added > b.date_added) ? 1 : 0;
    else if (column == "duration")
        cmp = (a.duration < b.duration) ? -1 : (a.duration > b.duration) ? 1 : 0;
    else if (column == "play_count")
        cmp = (a.play_count < b.play_count) ? -1 :
              (a.play_count > b.play_count) ? 1 : 0;
    else if (column == "liked")
        cmp = (a.liked == b.liked) ? 0 : (a.liked ? 1 : -1);
    else cmp = a.title.compare(b.title);
    if (cmp == 0) cmp = a.title.compare(b.title);
    return cmp;
}

void sort_tracks_for_column(std::vector<Track>& tracks, const std::string& column,
                            bool ascending) {
    std::sort(tracks.begin(), tracks.end(), [&](const Track& a, const Track& b) {
        const int cmp = compare_tracks_for_sort(a, b, column);
        return ascending ? cmp < 0 : cmp > 0;
    });
}

} // namespace

SearchResultsPage::SearchResultsPage(MainWindow* main_window,
                                     ILibraryService* library_service,
                                     BackendController* backend_controller)
    : main_window_(main_window),
      library_service_(library_service),
      backend_controller_(backend_controller),
      config_(),
      current_generation_(0),
      is_searching_(false),
      debounce_source_id_(0) {

    load_search_config();
    cloud_browse_mode_ = config_.cloud_browse_mode;
    setup_ui();

    // Subscribe to artwork-ready notifications so stale search rows refresh
    // when an async artwork fetch completes (no re-search required).
    if (backend_controller_) {
        artwork_ready_connection_ = backend_controller_->artwork_ready.connect(
            sigc::mem_fun(*this, &SearchResultsPage::on_artwork_ready));
    }

    // Restore last scope
    set_scope(config_.scope);

    // Apply column visibility from config
    // (TrackRow options will read from config_ in make_track_row_options)
}

SearchResultsPage::~SearchResultsPage() {
    // Disconnect before teardown so no artwork_ready broadcast can touch a
    // destroyed page.
    artwork_ready_connection_.disconnect();
    cancel_debounce();
    cancel_active_search();
    cancel_browse_chunking();
    if (sort_action_group_) {
        g_object_unref(sort_action_group_);
        sort_action_group_ = nullptr;
    }
    if (suppress_clear_source_id_ != 0) {
        g_source_remove(suppress_clear_source_id_);
        suppress_clear_source_id_ = 0;
    }
    cloud_job_.fetch_add(1);
    if (cloud_cancel_flag_) cloud_cancel_flag_->store(true, std::memory_order_release);
    *alive_ = false;
    if (upload_idle_state_) {
        guint source_id = 0;
        {
            std::lock_guard<std::mutex> lock(upload_idle_state_->mutex);
            upload_idle_state_->done = true;
            source_id = upload_idle_state_->id;
            upload_idle_state_->id = 0;
        }
        if (source_id != 0) g_source_remove(source_id);
    }
    // create_section() took a sink ref on every container so the scroll weak
    // notify stays registered; release it here so containers finalize and
    // disconnect their adjustment handlers.
    for (auto& section : sections_) {
        if (section.container) {
            g_object_unref(section.container);
            section.container = nullptr;
        }
    }
    if (upload_dialog_) {
        g_signal_handlers_disconnect_by_data(upload_dialog_, this);
        gtk_window_destroy(GTK_WINDOW(upload_dialog_));
        upload_dialog_ = nullptr;
    }

    std::thread to_join;
    {
        std::lock_guard<std::mutex> lock(cloud_worker_mutex_);
        to_join = std::move(cloud_worker_);
    }
    if (to_join.joinable()) to_join.join();

    std::lock_guard<std::mutex> lock(g_search_mutex);

    // Cleanup progress wave
    if (progress_wave_) {
        progress_wave_.reset();
    }
    if (synced_lyrics_view_) {
        synced_lyrics_view_.reset();
    }
}

// ============================================================================
// SETUP_UI - Complete Rewrite
// ============================================================================

void SearchResultsPage::setup_ui() {
    // Root widget - NO scroller, MiddleLibrary owns it
    GtkWidget* root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_hexpand(root, TRUE);
    gtk_widget_set_vexpand(root, TRUE);
    gtk_widget_add_css_class(root, "library-page");
    gtk_widget_add_css_class(root, "search-page");
    g_object_ref_sink(root);
    widget_.reset(root);

    // ============================================================
    // STICKY HEADER (pinned by MiddleLibrary overlay)
    // ============================================================
    sticky_header_.reset(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0));
    g_object_ref_sink(sticky_header_.get());
    gtk_widget_add_css_class(sticky_header_.get(), "search-sticky-header");
    gtk_widget_set_hexpand(sticky_header_.get(), TRUE);
    gtk_widget_set_visible(sticky_header_.get(), TRUE);
    // MiddleLibrary will add this as overlay child

    // --- Search Entry Row ---
    GtkWidget* search_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_add_css_class(search_row, "search-header-row");
    gtk_widget_set_margin_start(search_row, 24);
    gtk_widget_set_margin_end(search_row, 24);
    gtk_widget_set_margin_top(search_row, 12);
    gtk_widget_set_margin_bottom(search_row, 8);
    gtk_widget_set_hexpand(search_row, TRUE);
    gtk_widget_set_visible(search_row, TRUE);

    // Search label (collapsed when searching)
    search_label_.reset(gtk_label_new("Search"));
    g_object_ref_sink(search_label_.get());
    gtk_widget_add_css_class(search_label_.get(), "search-header-title");
    gtk_label_set_xalign(GTK_LABEL(search_label_.get()), 0.0);
    gtk_widget_set_visible(search_label_.get(), TRUE);
    gtk_box_append(GTK_BOX(search_row), search_label_.get());

    // Hero Search Entry (in a wrapper box alongside an activity spinner)
    GtkWidget* entry_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_add_css_class(entry_box, "search-entry-box");
    gtk_widget_set_hexpand(entry_box, TRUE);
    gtk_widget_set_visible(entry_box, TRUE);

    search_entry_.reset(gtk_search_entry_new());
    g_object_ref_sink(search_entry_.get());
    gtk_widget_add_css_class(search_entry_.get(), "search-hero-entry");
    gtk_search_entry_set_placeholder_text(
        GTK_SEARCH_ENTRY(search_entry_.get()),
        "Search artists, albums, tracks, playlists, genres\u2026");
    // The page owns its 250 ms debounce; GtkSearchEntry's own 150 ms delay
    // would stack on top of it and double the first-feedback latency.
    gtk_search_entry_set_search_delay(GTK_SEARCH_ENTRY(search_entry_.get()), 0);
    // Accessible name so screen readers announce the control reliably.
    accessibility::set_label(search_entry_.get(), "Search");
    gtk_widget_set_hexpand(search_entry_.get(), TRUE);
    gtk_widget_set_valign(search_entry_.get(), GTK_ALIGN_CENTER);
    gtk_widget_set_visible(search_entry_.get(), TRUE);

    search_spinner_.reset(gtk_spinner_new());
    g_object_ref_sink(search_spinner_.get());
    gtk_widget_add_css_class(search_spinner_.get(), "search-entry-spinner");
    gtk_widget_set_halign(search_spinner_.get(), GTK_ALIGN_CENTER);
    gtk_widget_set_valign(search_spinner_.get(), GTK_ALIGN_CENTER);
    gtk_widget_set_margin_start(search_spinner_.get(), 8);
    gtk_widget_set_margin_end(search_spinner_.get(), 12);
    gtk_widget_set_visible(search_spinner_.get(), FALSE);

    // Signals
    g_signal_connect(search_entry_.get(), "activate",
        G_CALLBACK(+[](GtkSearchEntry* entry, gpointer user_data) {
            auto* self = static_cast<SearchResultsPage*>(user_data);
            self->on_search_activated();
        }), this);
    g_signal_connect(search_entry_.get(), "search-changed",
        G_CALLBACK(+[](GtkSearchEntry* entry, gpointer user_data) {
            auto* self = static_cast<SearchResultsPage*>(user_data);
            self->on_search_changed();
        }), this);
    gtk_box_append(GTK_BOX(entry_box), search_entry_.get());
    gtk_box_append(GTK_BOX(entry_box), search_spinner_.get());
    gtk_box_append(GTK_BOX(search_row), entry_box);

    // Recent-queries (history) button - opens the saved-queries popover.
    recent_queries_btn_.reset(gtk_button_new());
    g_object_ref_sink(recent_queries_btn_.get());
    gtk_button_set_has_frame(GTK_BUTTON(recent_queries_btn_.get()), FALSE);
    gtk_widget_add_css_class(recent_queries_btn_.get(), "search-header-history");
    accessibility::set_label(recent_queries_btn_.get(), "Recent searches");
    GtkWidget* history_icon = gtk_image_new_from_icon_name("view-history-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(history_icon), 18);
    gtk_button_set_child(GTK_BUTTON(recent_queries_btn_.get()), history_icon);
    g_signal_connect(recent_queries_btn_.get(), "clicked",
        G_CALLBACK(+[](GtkButton*, gpointer user_data) {
            auto* self = static_cast<SearchResultsPage*>(user_data);
            self->show_recent_queries_popover();
        }), this);
    gtk_widget_set_visible(recent_queries_btn_.get(), TRUE);
    gtk_box_append(GTK_BOX(search_row), recent_queries_btn_.get());

    // Upload to Cloud button
    upload_button_.reset(gtk_button_new());
    g_object_ref_sink(upload_button_.get());
    gtk_button_set_has_frame(GTK_BUTTON(upload_button_.get()), FALSE);
    gtk_widget_add_css_class(upload_button_.get(), "search-header-upload");
    gtk_widget_set_tooltip_text(upload_button_.get(),
                                "Upload tracks to the cloud library");
    accessibility::set_label(upload_button_.get(), "Upload to Cloud Library");
    GtkWidget* upload_icon = gtk_image_new_from_icon_name("cloud-upload-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(upload_icon), 18);
    gtk_button_set_child(GTK_BUTTON(upload_button_.get()), upload_icon);
    g_signal_connect(upload_button_.get(), "clicked",
        G_CALLBACK(+[](GtkButton*, gpointer user_data) {
            auto* self = static_cast<SearchResultsPage*>(user_data);
            self->on_upload_clicked();
        }), this);
    gtk_widget_set_visible(upload_button_.get(), TRUE);
    gtk_box_append(GTK_BOX(search_row), upload_button_.get());

    gtk_box_append(GTK_BOX(sticky_header_.get()), search_row);

    // --- Filter Chips Row (Local / Cloud / Genres) - revealed on hover/active ---
    filter_chips_box_.reset(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8));
    g_object_ref_sink(filter_chips_box_.get());
    gtk_widget_add_css_class(filter_chips_box_.get(), "search-filter-chips");
    gtk_widget_set_margin_start(filter_chips_box_.get(), 24);
    gtk_widget_set_margin_end(filter_chips_box_.get(), 24);
    gtk_widget_set_margin_bottom(filter_chips_box_.get(), 8);
    gtk_widget_set_visible(filter_chips_box_.get(), TRUE);
    // Filter chips are persistent controls (not hover-only) for discoverability.
    // Append before setup so child controls find their parent in the tree.
    gtk_box_append(GTK_BOX(sticky_header_.get()), filter_chips_box_.get());
    setup_filter_chips();
    setup_genre_filter_popover(SearchSectionType::Songs);
    setup_sort_menu();

    // --- Scope Pills Row - always visible for discoverability ---
    scope_pills_box_.reset(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6));
    g_object_ref_sink(scope_pills_box_.get());
    gtk_widget_add_css_class(scope_pills_box_.get(), "search-scope-pills");
    gtk_widget_set_margin_start(scope_pills_box_.get(), 24);
    gtk_widget_set_margin_end(scope_pills_box_.get(), 24);
    gtk_widget_set_margin_bottom(scope_pills_box_.get(), 8);
    gtk_widget_set_visible(scope_pills_box_.get(), TRUE);
    setup_scope_pills();
    // Scope pills are persistent controls (not hover-only) for discoverability.
    gtk_box_append(GTK_BOX(sticky_header_.get()), scope_pills_box_.get());

    // --- Query Label (shows "Results for 'query'") ---
    query_label_.reset(gtk_label_new(""));
    g_object_ref_sink(query_label_.get());
    gtk_widget_add_css_class(query_label_.get(), "search-query-label");
    gtk_label_set_xalign(GTK_LABEL(query_label_.get()), 0.0);
    gtk_widget_set_margin_start(query_label_.get(), 24);
    gtk_widget_set_margin_end(query_label_.get(), 24);
    gtk_widget_set_visible(query_label_.get(), TRUE);
    gtk_box_append(GTK_BOX(sticky_header_.get()), query_label_.get());

    // --- Progress Wave Container (hidden until playing) ---
    progress_wave_container_.reset(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0));
    g_object_ref_sink(progress_wave_container_.get());
    gtk_widget_add_css_class(progress_wave_container_.get(), "search-progress-container");
    gtk_widget_set_margin_start(progress_wave_container_.get(), 24);
    gtk_widget_set_margin_end(progress_wave_container_.get(), 24);
    gtk_widget_set_margin_bottom(progress_wave_container_.get(), 8);
    gtk_widget_set_visible(progress_wave_container_.get(), FALSE);
    gtk_box_append(GTK_BOX(sticky_header_.get()), progress_wave_container_.get());

    // Hover no-op: filter/scope are persistent (no revealers). Expansion is
    // driven by update_header_expansion() based on search state.

    // ============================================================
    // CONTENT AREA (GtkStack for scope pages)
    // ============================================================
    content_area_.reset(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0));
    g_object_ref_sink(content_area_.get());
    gtk_widget_set_hexpand(content_area_.get(), TRUE);
    gtk_widget_set_vexpand(content_area_.get(), TRUE);
    gtk_widget_set_visible(content_area_.get(), TRUE);
    safe_box_append(GTK_BOX(root), content_area_.get());

    stack_.reset(gtk_stack_new());
    g_object_ref_sink(stack_.get());
    gtk_widget_add_css_class(stack_.get(), "search-results-stack");
    gtk_stack_set_transition_type(GTK_STACK(stack_.get()), GTK_STACK_TRANSITION_TYPE_SLIDE_LEFT_RIGHT);
    gtk_stack_set_transition_duration(GTK_STACK(stack_.get()), 200);
    gtk_widget_set_hexpand(stack_.get(), TRUE);
    gtk_widget_set_vexpand(stack_.get(), TRUE);
    gtk_widget_set_visible(stack_.get(), TRUE);
    safe_box_append(GTK_BOX(content_area_.get()), stack_.get());

    // Create all section pages in stack
    setup_stack_and_sections();

    // Global empty state (fallback)
    empty_state_.reset(gtk_box_new(GTK_ORIENTATION_VERTICAL, 16));
    g_object_ref_sink(empty_state_.get());
    gtk_widget_add_css_class(empty_state_.get(), "empty-state");
    gtk_widget_set_hexpand(empty_state_.get(), TRUE);
    gtk_widget_set_vexpand(empty_state_.get(), TRUE);
    gtk_widget_set_halign(empty_state_.get(), GTK_ALIGN_CENTER);
    gtk_widget_set_valign(empty_state_.get(), GTK_ALIGN_CENTER);
    gtk_widget_set_margin_top(empty_state_.get(), 48);
    gtk_widget_set_margin_bottom(empty_state_.get(), 48);

    GtkWidget* icon = gtk_image_new_from_icon_name("system-search-symbolic");
    gtk_widget_add_css_class(icon, "empty-state-icon");
    gtk_image_set_pixel_size(GTK_IMAGE(icon), 64);
    gtk_widget_set_halign(icon, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(icon, TRUE);
    gtk_box_append(GTK_BOX(empty_state_.get()), icon);

    empty_title_.reset(gtk_label_new("No results found"));
    g_object_ref_sink(empty_title_.get());
    gtk_widget_add_css_class(empty_title_.get(), "empty-state-title");
    gtk_label_set_xalign(GTK_LABEL(empty_title_.get()), 0.5);
    gtk_widget_set_halign(empty_title_.get(), GTK_ALIGN_CENTER);
    gtk_widget_set_visible(empty_title_.get(), TRUE);
    gtk_box_append(GTK_BOX(empty_state_.get()), empty_title_.get());

    empty_desc_.reset(gtk_label_new("Try a different search term"));
    g_object_ref_sink(empty_desc_.get());
    gtk_widget_add_css_class(empty_desc_.get(), "empty-state-description");
    gtk_label_set_xalign(GTK_LABEL(empty_desc_.get()), 0.5);
    gtk_label_set_wrap(GTK_LABEL(empty_desc_.get()), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(empty_desc_.get()), 40);
    gtk_widget_set_halign(empty_desc_.get(), GTK_ALIGN_CENTER);
    gtk_widget_set_visible(empty_desc_.get(), TRUE);
    gtk_box_append(GTK_BOX(empty_state_.get()), empty_desc_.get());

    // Action buttons for empty states (Retry, Refresh, etc.) - shown conditionally.
    empty_actions_box_.reset(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12));
    g_object_ref_sink(empty_actions_box_.get());
    gtk_widget_set_halign(empty_actions_box_.get(), GTK_ALIGN_CENTER);
    gtk_widget_set_valign(empty_actions_box_.get(), GTK_ALIGN_CENTER);
    gtk_widget_set_visible(empty_actions_box_.get(), FALSE);
    gtk_box_append(GTK_BOX(empty_state_.get()), empty_actions_box_.get());

    // Initial content is the browse landing page; sections fill in async.
    setup_browse();
    set_content(browse_page_.get());
}

void SearchResultsPage::setup_browse() {
    browse_page_.reset(gtk_box_new(GTK_ORIENTATION_VERTICAL, 24));
    g_object_ref_sink(browse_page_.get());
    gtk_widget_add_css_class(browse_page_.get(), "search-browse-page");
    gtk_widget_set_margin_start(browse_page_.get(), 24);
    gtk_widget_set_margin_end(browse_page_.get(), 24);
    gtk_widget_set_margin_top(browse_page_.get(), 24);
    gtk_widget_set_margin_bottom(browse_page_.get(), 24);
    gtk_widget_set_hexpand(browse_page_.get(), TRUE);
    gtk_widget_set_visible(browse_page_.get(), TRUE);

    auto make_section = [this](const char* title, BrowseMode mode, bool tracks, GtkWidget** out_header = nullptr) {
        GtkWidget* section = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
        gtk_widget_set_hexpand(section, TRUE);
        gtk_widget_set_visible(section, TRUE);

        GtkWidget* header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
        gtk_widget_set_hexpand(header, TRUE);
        gtk_widget_set_visible(header, TRUE);

        GtkWidget* label = gtk_label_new(title);
        gtk_widget_add_css_class(label, "section-title");
        gtk_label_set_xalign(GTK_LABEL(label), 0);
        gtk_widget_set_hexpand(label, TRUE);
        gtk_widget_set_visible(label, TRUE);
        gtk_box_append(GTK_BOX(header), label);

        GtkWidget* button = gtk_button_new_with_label("View all");
        gtk_widget_add_css_class(button, "flat");
        gtk_widget_set_halign(button, GTK_ALIGN_END);
        gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
        g_object_set_data(G_OBJECT(button), "browse-mode",
                          GINT_TO_POINTER(static_cast<int>(mode)));
        g_signal_connect(button, "clicked", G_CALLBACK(+[](GtkButton* button, gpointer data) {
            auto* self = static_cast<SearchResultsPage*>(data);
            auto mode = static_cast<BrowseMode>(
                GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "browse-mode")));
            self->show_browse_mode(mode);
        }), this);
        gtk_widget_set_visible(button, TRUE);
        gtk_box_append(GTK_BOX(header), button);
        gtk_box_append(GTK_BOX(section), header);

        if (tracks && out_header) {
            GtkWidget* columns = create_browse_track_header();
            gtk_widget_set_visible(columns, FALSE);
            gtk_box_append(GTK_BOX(section), columns);
            *out_header = columns;
        }

        GtkWidget* container = tracks ? gtk_list_box_new() : gtk_flow_box_new();
        if (tracks) {
            gtk_list_box_set_selection_mode(GTK_LIST_BOX(container), GTK_SELECTION_NONE);
            gtk_widget_add_css_class(container, "home-track-list");
        } else {
            gtk_widget_add_css_class(container, "home-album-grid");
            gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(container), GTK_SELECTION_NONE);
            gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(container), TRUE);
            gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(container), 2);
            gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(container), 8);
            gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(container), 16);
            gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(container), 16);
            gtk_widget_set_halign(container, GTK_ALIGN_FILL);
        }
        gtk_widget_set_hexpand(container, TRUE);
        gtk_widget_set_visible(container, TRUE);
        gtk_box_append(GTK_BOX(section), container);
        gtk_box_append(GTK_BOX(browse_page_.get()), section);
        return container;
    };
    browse_tracks_ = make_section("Recently played music", BrowseMode::RecentTracks, true, &browse_tracks_header_);
    browse_all_music_tracks_ = make_section("All Music", BrowseMode::AllMusic, true, &browse_all_music_header_);
    browse_recent_albums_ = make_section("Recently played albums", BrowseMode::RecentAlbums, false);
    browse_albums_ = make_section("Albums", BrowseMode::Albums, false);
    browse_genres_ = make_section("Genres", BrowseMode::Genres, false);
    browse_artists_ = make_section("Artists", BrowseMode::Artists, false);

    browse_message_ = gtk_label_new("");
    gtk_widget_add_css_class(browse_message_, "dim-label");
    gtk_label_set_xalign(GTK_LABEL(browse_message_), 0);
    gtk_widget_set_visible(browse_message_, TRUE);
    gtk_box_append(GTK_BOX(browse_page_.get()), browse_message_);

    // Back button: shown when in a browse sub-page, returns to Landing (#26).
    browse_back_btn_ = gtk_button_new_with_label("← Back");
    gtk_widget_add_css_class(browse_back_btn_, "flat");
    gtk_widget_set_halign(browse_back_btn_, GTK_ALIGN_START);
    gtk_widget_set_valign(browse_back_btn_, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(browse_back_btn_, FALSE);
    g_signal_connect(browse_back_btn_, "clicked",
        reinterpret_cast<GCallback>(+[](GtkButton*, gpointer data) {
            auto* self = static_cast<SearchResultsPage*>(data);
            self->show_browse_mode(BrowseMode::Landing);
        }), this);
    gtk_box_append(GTK_BOX(browse_page_.get()), browse_back_btn_);

    // Inline album-tracks view (hidden until an album is clicked)
    setup_album_tracks_page();
}

void SearchResultsPage::show_browse() {
    cancel_debounce();
    cancel_active_search();
    set_search_spinner(false);
    current_query_.clear();
    pending_query_.clear();
    cloud_browse_mode_ = false;
    set_search_entry_text("");
    show_browse_mode(BrowseMode::Landing);
}

void SearchResultsPage::set_search_entry_text(const std::string& text) {
    if (!search_entry_) return;
    auto* editable = GTK_EDITABLE(search_entry_.get());
    const char* current = gtk_editable_get_text(editable);
    if (current && text == current) return;
    // GtkSearchEntry emits "search-changed" after its own delay even for
    // programmatic text changes. Suppress that single delayed emission instead
    // of clearing the guard immediately, and clear it on a timer in case no
    // signal arrives.
    suppress_search_changed_ = true;
    suppress_search_changed_text_ = text;
    if (suppress_clear_source_id_ != 0) {
        g_source_remove(suppress_clear_source_id_);
        suppress_clear_source_id_ = 0;
    }
    gtk_editable_set_text(editable, text.c_str());
    const guint delay = gtk_search_entry_get_search_delay(
        GTK_SEARCH_ENTRY(search_entry_.get())) + 50;
    suppress_clear_source_id_ = g_timeout_add(delay, [](gpointer data) -> gboolean {
        auto* self = static_cast<SearchResultsPage*>(data);
        self->suppress_clear_source_id_ = 0;
        self->suppress_search_changed_ = false;
        self->suppress_search_changed_text_.clear();
        return G_SOURCE_REMOVE;
    }, this);
}

void SearchResultsPage::set_search_spinner(bool active) {
    if (!search_spinner_) return;
    gtk_widget_set_visible(search_spinner_.get(), active ? TRUE : FALSE);
    if (active) gtk_spinner_start(GTK_SPINNER(search_spinner_.get()));
    else gtk_spinner_stop(GTK_SPINNER(search_spinner_.get()));
}

void SearchResultsPage::show_browse_mode(BrowseMode mode) {
    cancel_browse_chunking();
    ++current_generation_;
    all_tracks_.clear();
    songs_.clear();
    albums_.clear();
    artists_.clear();
    playlists_.clear();
    genres_.clear();
    browse_mode_ = mode;
    browse_offset_ = 0;
    browse_loading_ = false;
    browse_has_more_ = true;

    // Leave inline album-tracks view when switching to another browse mode.
    if (mode != BrowseMode::AlbumTracks) {
        viewing_album_.reset();
        result_track_ids_.clear();
    }

    safe_list_box_remove_all(GTK_LIST_BOX(browse_tracks_));
    safe_list_box_remove_all(GTK_LIST_BOX(browse_all_music_tracks_));
    safe_flow_box_remove_all(GTK_FLOW_BOX(browse_recent_albums_));
    safe_flow_box_remove_all(GTK_FLOW_BOX(browse_albums_));
    safe_flow_box_remove_all(GTK_FLOW_BOX(browse_genres_));
    safe_flow_box_remove_all(GTK_FLOW_BOX(browse_artists_));
    browse_rows_.clear();
    browse_tiles_.clear();
    browse_artist_tiles_.clear();
    for (auto pair : {std::make_pair(browse_tracks_, BrowseMode::RecentTracks),
                      std::make_pair(browse_all_music_tracks_, BrowseMode::AllMusic),
                      std::make_pair(browse_recent_albums_, BrowseMode::RecentAlbums),
                      std::make_pair(browse_albums_, BrowseMode::Albums),
                      std::make_pair(browse_genres_, BrowseMode::Genres),
                      std::make_pair(browse_artists_, BrowseMode::Artists)}) {
        GtkWidget* section = gtk_widget_get_parent(pair.first);
        const bool show = mode == BrowseMode::Landing || mode == pair.second;
        gtk_widget_set_visible(section, show);
        GtkWidget* header = gtk_widget_get_first_child(section);
        GtkWidget* button = gtk_widget_get_last_child(header);
        gtk_widget_set_visible(button, mode == BrowseMode::Landing);
    }
    if (browse_tracks_header_)
        gtk_widget_set_visible(browse_tracks_header_, FALSE);
    if (browse_all_music_header_)
        gtk_widget_set_visible(browse_all_music_header_, mode == BrowseMode::AllMusic);
    gtk_label_set_text(GTK_LABEL(browse_message_), "Loading…");
    if (browse_back_btn_) gtk_widget_set_visible(browse_back_btn_, mode != BrowseMode::Landing);
    set_content(browse_page_.get());
    update_header_expansion();
    load_browse_page();
}

void SearchResultsPage::setup_album_tracks_page() {
    album_tracks_page_.reset(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0));
    g_object_ref_sink(album_tracks_page_.get());
    gtk_widget_add_css_class(album_tracks_page_.get(), "search-album-tracks-page");
    gtk_widget_set_hexpand(album_tracks_page_.get(), TRUE);
    gtk_widget_set_vexpand(album_tracks_page_.get(), TRUE);
    gtk_widget_set_visible(album_tracks_page_.get(), FALSE);
    gtk_box_append(GTK_BOX(content_area_.get()), album_tracks_page_.get());

    // Header: back button + album title
    GtkWidget* header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_add_css_class(header, "search-album-tracks-header");
    gtk_widget_set_hexpand(header, TRUE);
    gtk_widget_set_margin_start(header, 24);
    gtk_widget_set_margin_end(header, 24);
    gtk_widget_set_margin_top(header, 16);
    gtk_widget_set_margin_bottom(header, 8);
    gtk_widget_set_visible(header, TRUE);
    gtk_box_append(GTK_BOX(album_tracks_page_.get()), header);

    album_tracks_back_btn_ = gtk_button_new_with_label("Back");
    gtk_widget_add_css_class(album_tracks_back_btn_, "search-album-tracks-back");
    gtk_button_set_has_frame(GTK_BUTTON(album_tracks_back_btn_), FALSE);
    gtk_widget_set_halign(album_tracks_back_btn_, GTK_ALIGN_START);
    gtk_widget_set_visible(album_tracks_back_btn_, TRUE);
    g_signal_connect(album_tracks_back_btn_, "clicked",
        G_CALLBACK(+[](GtkButton*, gpointer user_data) {
            auto* self = static_cast<SearchResultsPage*>(user_data);
            self->go_back_to_search_results();
        }), this);
    gtk_box_append(GTK_BOX(header), album_tracks_back_btn_);

    album_tracks_title_ = gtk_label_new("");
    gtk_widget_add_css_class(album_tracks_title_, "search-album-tracks-title");
    gtk_label_set_xalign(GTK_LABEL(album_tracks_title_), 0.0);
    gtk_label_set_ellipsize(GTK_LABEL(album_tracks_title_), PANGO_ELLIPSIZE_END);
    gtk_widget_set_hexpand(album_tracks_title_, TRUE);
    gtk_widget_set_visible(album_tracks_title_, TRUE);
    gtk_box_append(GTK_BOX(header), album_tracks_title_);

    // Track list
    album_tracks_list_ = gtk_list_box_new();
    gtk_widget_add_css_class(album_tracks_list_, "search-album-tracks-list");
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(album_tracks_list_), GTK_SELECTION_NONE);
    gtk_widget_set_hexpand(album_tracks_list_, TRUE);
    gtk_widget_set_vexpand(album_tracks_list_, TRUE);
    gtk_widget_set_visible(album_tracks_list_, TRUE);
    gtk_box_append(GTK_BOX(album_tracks_page_.get()), album_tracks_list_);
}

void SearchResultsPage::show_album_tracks(const Album& album) {
    // Save the current result track IDs so we can restore them when going back.
    saved_result_track_ids_ = result_track_ids_;

    viewing_tracks_.reset();
    viewing_album_ = album;
    result_track_ids_ = album.track_ids;

    // Remember which browse sub-page we came from so "Back" returns there
    // instead of always dumping the user at the Landing (#27).
    if (current_query_.empty()) {
        browse_return_mode_ = browse_mode_;
    }

    if (album_tracks_title_) {
        gtk_label_set_text(GTK_LABEL(album_tracks_title_), album.title.c_str());
    }

    render_album_tracks(album);
    set_content(album_tracks_page_.get());
    update_header_expansion();
}

void SearchResultsPage::go_back_to_search_results() {
    ++current_generation_;
    viewing_album_.reset();
    viewing_tracks_.reset();

    // Restore the result track IDs that were active before entering album view.
    result_track_ids_ = std::move(saved_result_track_ids_);
    saved_result_track_ids_.clear();

    if (!current_query_.empty()) {
        // Return to search results stack
        set_content(stack_.get());
        switch (config_.scope) {
            case SearchScope::Songs:
                show_section(SearchSectionType::Songs);
                break;
            case SearchScope::Albums:
                show_section(SearchSectionType::Albums);
                break;
            case SearchScope::Artists:
                show_section(SearchSectionType::Artists);
                break;
            case SearchScope::Playlists:
                show_section(SearchSectionType::Playlists);
                break;
            case SearchScope::Genres:
                show_section(SearchSectionType::Genres);
                break;
            case SearchScope::All:
            default:
                show_section(SearchSectionType::Songs);
                break;
        }
    } else {
        // Return to the browse sub-page we came from (preserve scroll, no
        // refetch). Null-safe: bail out if any widget is missing.
        auto section_widgets = {
            std::make_pair(browse_tracks_, BrowseMode::RecentTracks),
            std::make_pair(browse_all_music_tracks_, BrowseMode::AllMusic),
            std::make_pair(browse_recent_albums_, BrowseMode::RecentAlbums),
            std::make_pair(browse_albums_, BrowseMode::Albums),
            std::make_pair(browse_genres_, BrowseMode::Genres),
            std::make_pair(browse_artists_, BrowseMode::Artists),
        };

        BrowseMode target = browse_return_mode_;
        // If returning to Landing (or unknown), show all sections.
        const bool landing = (target == BrowseMode::Landing);
        bool target_found = landing;

        for (const auto& [widget, mode] : section_widgets) {
            if (!widget) continue;
            GtkWidget* section = gtk_widget_get_parent(widget);
            if (!section) continue;
            bool show = landing || (mode == target);
            gtk_widget_set_visible(section, show);
            if (!landing && show) target_found = true;

            GtkWidget* header = gtk_widget_get_first_child(section);
            GtkWidget* button = header ? gtk_widget_get_last_child(header) : nullptr;
            // "View all"/"More" buttons visible only on Landing.
            if (button) gtk_widget_set_visible(button, landing ? TRUE : FALSE);
        }
        // Fall back to Landing if the remembered sub-page widget is missing.
        if (!target_found) {
            target = BrowseMode::Landing;
            for (const auto& [widget, mode] : section_widgets) {
                if (!widget) continue;
                GtkWidget* section = gtk_widget_get_parent(widget);
                if (!section) continue;
                gtk_widget_set_visible(section, TRUE);
                GtkWidget* header = gtk_widget_get_first_child(section);
                GtkWidget* button = header ? gtk_widget_get_last_child(header) : nullptr;
                if (button) gtk_widget_set_visible(button, TRUE);
            }
        }
        browse_mode_ = target;
        if (browse_tracks_header_)
            gtk_widget_set_visible(browse_tracks_header_, FALSE);
        if (browse_all_music_header_)
            gtk_widget_set_visible(browse_all_music_header_, browse_mode_ == BrowseMode::AllMusic);

        if (browse_back_btn_) gtk_widget_set_visible(browse_back_btn_, target != BrowseMode::Landing);
        if (browse_message_) gtk_label_set_text(GTK_LABEL(browse_message_), "");
        set_content(browse_page_.get());
    }
    update_header_expansion();
}

void SearchResultsPage::render_album_tracks(const Album& album) {
    if (!album_tracks_list_) return;

    safe_list_box_remove_all(GTK_LIST_BOX(album_tracks_list_));
    album_track_rows_.clear();

    std::vector<Track> tracks;
    if (viewing_tracks_) {
        tracks = *viewing_tracks_;
    } else if (library_service_) {
        tracks = library_service_->get_tracks_by_ids(album.track_ids);
    }

    // Fallback: build minimal Track stubs so the list isn't blank when the
    // library service can't resolve the IDs (e.g. remote-only tracks).
    if (tracks.empty() && !album.track_ids.empty()) {
        for (size_t i = 0; i < album.track_ids.size(); ++i) {
            Track t;
            t.id = album.track_ids[i];
            t.title = "";
            t.artist = album.artist;
            t.album = album.title;
            t.artwork_path = album.artwork_path;
            t.track_number = static_cast<int>(i + 1);
            tracks.push_back(t);
        }
    }

    // Remove any previously shown "No tracks" message to avoid duplicates (#27).
    if (album_tracks_no_tracks_msg_) {
        gtk_widget_unparent(album_tracks_no_tracks_msg_);
        album_tracks_no_tracks_msg_ = nullptr;
    }

    for (size_t i = 0; i < tracks.size(); ++i) {
        const Track& track = tracks[i];

        TrackRowOptions options;
        options.show_track_number = true;
        options.show_album = true;
        options.show_duration = true;
        options.show_favourite = true;

        auto row = std::make_unique<TrackRow>(main_window_, track,
                                               static_cast<int>(i + 1), options);

        // Pass the track's own ID so the correct track plays even if
        // get_tracks_by_ids returned a different order than album.track_ids (#28).
        row->set_play_callback([this, i](const Track& t) {
            on_track_played(t, i);
        });
        row->set_like_callback([this](const Track& t, bool liked) {
            on_track_liked(t, liked);
        });

        // Insert-time cache check: show already-cached remote artwork immediately.
        if (backend_controller_ && !track.artwork_sha256.empty() && track.artwork_path.empty()) {
            if (auto* rs = backend_controller_->get_remote_service()) {
                if (auto* cache = rs->cache()) {
                    if (auto p = cache->cached_path(track.artwork_sha256)) {
                        row->refresh_artwork(track.artwork_sha256, *p);
                    }
                }
            }
        }

        GtkWidget* w = row->get_widget();
        safe_list_box_append(GTK_LIST_BOX(album_tracks_list_), w);
        album_track_rows_.push_back(std::move(row));
    }

    if (tracks.empty()) {
        GtkWidget* msg = gtk_label_new("No tracks available for this album");
        gtk_widget_add_css_class(msg, "dim-label");
        gtk_label_set_xalign(GTK_LABEL(msg), 0.5);
        gtk_widget_set_margin_top(msg, 48);
        gtk_widget_set_halign(msg, GTK_ALIGN_CENTER);
        gtk_widget_set_visible(msg, TRUE);
        gtk_box_append(GTK_BOX(album_tracks_page_.get()), msg);
        album_tracks_no_tracks_msg_ = msg;
    }
}

void SearchResultsPage::show_genre_tracks(const std::string& genre) {
    if (genre.empty() || !main_window_) return;
    ++current_generation_;
    cancel_browse_chunking();
    saved_result_track_ids_ = result_track_ids_;
    if (current_query_.empty()) browse_return_mode_ = browse_mode_;

    viewing_tracks_.reset();
    Album header;
    header.title = genre;
    header.artist = "Genre";
    viewing_album_ = header;
    if (album_tracks_title_)
        gtk_label_set_text(GTK_LABEL(album_tracks_title_), (genre + " songs").c_str());
    safe_list_box_remove_all(GTK_LIST_BOX(album_tracks_list_));
    album_track_rows_.clear();
    set_content(album_tracks_page_.get());
    update_header_expansion();

    auto alive = alive_;
    auto* self = this;
    auto* remote_service = backend_controller_ ? backend_controller_->get_remote_service() : nullptr;
    const auto generation = current_generation_;
    std::thread([alive, self, remote_service, generation, genre]() {
        auto* p = new GenreTracksPayload{alive, self, generation, genre, {}};
        if (remote_service) {
            std::lock_guard<std::mutex> lock(g_search_mutex);
            // Page through every remote track carrying this genre metadata.
            for (int offset = 0; *alive; offset += 50) {
                auto page = remote_service->get_remote_tracks_by_genre(
                    genre, 50, offset, /*prefetch_art=*/true);
                if (page.empty()) break;
                p->tracks.insert(p->tracks.end(), page.begin(), page.end());
                if (page.size() < 50) break;
            }
        }
        g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, +[](gpointer data) -> gboolean {
            auto* p = static_cast<GenreTracksPayload*>(data);
            if (!*p->alive || p->generation != p->page->current_generation_)
                return G_SOURCE_REMOVE;
            auto* self = p->page;
            self->viewing_tracks_ = std::move(p->tracks);
            self->result_track_ids_.clear();
            for (const auto& t : *self->viewing_tracks_)
                self->result_track_ids_.push_back(t.id);
            if (self->viewing_album_) {
                self->viewing_album_->track_ids = self->result_track_ids_;
                self->render_album_tracks(*self->viewing_album_);
            }
            return G_SOURCE_REMOVE;
        }, p, +[](gpointer d) { delete static_cast<GenreTracksPayload*>(d); });
    }).detach();
}

void SearchResultsPage::load_browse_page() {
    if (browse_loading_ || browse_chunking_ || !browse_has_more_) return;
    // The search page is cloud-specific: browse the remote catalogue.
    if (!backend_controller_) {
        show_cloud_empty_state("Cloud library not configured");
        return;
    }
    auto* remote_service = backend_controller_->get_remote_service();
    if (!remote_service) {
        show_cloud_empty_state("Cloud library not available (remote service not initialized)");
        return;
    }
    if (!remote_service->enabled()) {
        show_cloud_empty_state("Cloud library is disabled in settings");
        return;
    }
    if (!remote_service->catalogue() || !remote_service->catalogue()->has_snapshot()) {
        show_cloud_empty_state("Cloud catalogue not synced yet (check remote settings/refresh)");
        return;
    }
    browse_loading_ = true;
    const auto mode = browse_mode_;
    const int offset = static_cast<int>(browse_offset_);
    // Landing shows a small preview (5 tracks, 5 albums per row). View all
    // pages fetch 40 at a time and pull further pages on scroll.
    const int limit = mode == BrowseMode::Landing ? 5 : 40;
    const auto generation = current_generation_;
    auto alive = alive_;
    auto* self = this;
    std::thread([alive, remote_service, self, mode, offset, limit, generation]() {
        auto* p = new BrowsePayload{alive, self, generation, static_cast<int>(mode), limit, {}, {}, {}, {}};
        {
            // The page destructor waits for database users before the service is destroyed.
            std::lock_guard<std::mutex> lock(g_search_mutex);
            if (!*alive) { delete p; return; }
            if (mode == BrowseMode::Landing || mode == BrowseMode::RecentTracks)
                p->tracks = remote_service->get_recently_played_remote_tracks(
                    limit, offset, false);
            if (mode == BrowseMode::Landing || mode == BrowseMode::AllMusic)
                p->tracks = remote_service->get_all_remote_tracks(
                    limit, false, {}, offset);
            if (mode == BrowseMode::Landing || mode == BrowseMode::RecentAlbums)
                p->recent_albums = remote_service->get_recently_played_remote_album_page(
                    limit, offset);
            if (mode == BrowseMode::Landing || mode == BrowseMode::Albums)
                p->albums = remote_service->get_remote_album_page(limit, offset);
            if (mode == BrowseMode::Landing || mode == BrowseMode::Genres)
                p->genres = remote_service->get_remote_genre_page(limit, offset);
            if (mode == BrowseMode::Landing || mode == BrowseMode::Artists)
                p->artists = remote_service->get_remote_artist_page(limit, offset);
        }
        g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, +[](gpointer data) -> gboolean {
            auto* p = static_cast<BrowsePayload*>(data);
            if (!*p->alive || p->generation != p->page->current_generation_) return G_SOURCE_REMOVE;
            auto* self = p->page;
            const auto mode = static_cast<BrowseMode>(p->mode);
            const size_t count = mode == BrowseMode::RecentTracks ? p->tracks.size() :
                                 mode == BrowseMode::AllMusic ? p->tracks.size() :
                                 mode == BrowseMode::RecentAlbums ? p->recent_albums.size() :
                                 mode == BrowseMode::Genres ? p->genres.size() :
                                 mode == BrowseMode::Artists ? p->artists.size() : p->albums.size();
            self->browse_loading_ = false;
            // Only View all lists page; Landing stays a fixed 5-item preview.
            self->browse_has_more_ = mode != BrowseMode::Landing && count == static_cast<size_t>(p->limit);
            const bool first_page = self->browse_offset_ == 0;
            self->browse_offset_ += count;
            if (mode == BrowseMode::AllMusic && !p->tracks.empty() && first_page) {
                sort_tracks_for_column(p->tracks, self->config_.sort_column,
                                       self->config_.sort_ascending);
            }
            for (const auto& track : p->tracks) self->result_track_ids_.push_back(track.id);
            // Track rows are created incrementally (after albums) across idle
            // callbacks so the GTK main loop stays responsive while a page of
            // up to 40 TrackRow widgets loads.
            self->cancel_browse_chunking();
            self->browse_pending_mode_ = mode;
            self->browse_pending_tracks_ = std::move(p->tracks);
            self->browse_pending_index_ = 0;
            self->browse_chunking_ = !self->browse_pending_tracks_.empty();
            auto add_albums = [self](GtkWidget* grid, const std::vector<Album>& albums) {
                for (const auto& album : albums) {
                    auto tile = std::make_unique<AppleAlbumTile>(album, 300, true, true);
                    tile->set_favorite(album.favorite);
                    tile->set_play_callback([self](const Album& a) { self->on_album_played(a); });
                    tile->set_play_toggle_callback([self](const Album& a) { self->on_album_play_toggled(a); });
                    tile->set_click_callback([self](const Album& a) { self->on_album_clicked(a); });
                    auto* tile_ptr = tile.get();
                    auto favorite = std::make_shared<bool>(album.favorite);
                    tile->set_favorite_toggle_callback([self, tile_ptr, favorite](const Album& a) {
                        if (!self->library_service_) return;
                        self->library_service_->toggle_favorite_album(a.id);
                        *favorite = !*favorite;
                        tile_ptr->set_favorite(*favorite);
                    });
                    safe_flow_box_append(GTK_FLOW_BOX(grid), tile->get_widget());
                    self->browse_tiles_.push_back(std::move(tile));
                }
            };
            add_albums(self->browse_recent_albums_, p->recent_albums);
            add_albums(self->browse_albums_, p->albums);
            for (const auto& genre : p->genres) {
                auto tile = std::make_unique<AppleAlbumTile>(genre, 300, false, true);
                tile->set_play_callback([self](const Album& a) { self->on_genre_played(a); });
                tile->set_play_toggle_callback([self](const Album& a) { self->on_genre_play_toggled(a); });
                tile->set_click_callback([self](const Album& a) { self->on_genre_clicked(a); });
                safe_flow_box_append(GTK_FLOW_BOX(self->browse_genres_), tile->get_widget());
                self->browse_tiles_.push_back(std::move(tile));
            }
            auto add_artists = [self](GtkWidget* grid, const std::vector<Artist>& artists) {
                for (const auto& artist : artists) {
                    auto tile = std::make_unique<AppleArtistTile>(artist, 300);
                    tile->set_play_callback([self](const Artist& a) { self->on_artist_played(a); });
                    tile->set_play_toggle_callback([self](const Artist& a) { self->on_artist_play_toggled(a); });
                    tile->set_click_callback([self](const Artist& a) { self->on_artist_clicked(a); });
                    tile->set_artist_action_callback([self](const Artist& a, const char* action) {
                        if (!self->main_window_) return;
                        IPlayerService* backend = self->main_window_->get_backend();
                        if (!backend) return;
                        if (std::strcmp(action, "play") == 0) {
                            self->on_artist_played(a);
                        } else if (std::strcmp(action, "shuffle") == 0) {
                            if (self->library_service_) {
                                auto tracks = self->library_service_->get_tracks_by_artist(a.name);
                                std::vector<std::string> ids;
                                for (const auto& track : tracks) ids.push_back(track.id);
                                std::random_device rd;
                                std::mt19937 g(rd());
                                std::shuffle(ids.begin(), ids.end(), g);
                                if (!ids.empty()) backend->play_tracks(ids, 0);
                            }
                        } else if (std::strcmp(action, "add_to_queue") == 0) {
                            if (self->library_service_) {
                                for (const auto& track : self->library_service_->get_tracks_by_artist(a.name))
                                    backend->enqueue_track(track.id, false);
                            }
                        } else if (std::strcmp(action, "add_to_playlist") == 0) {
                            if (self->library_service_) {
                                auto tracks = self->library_service_->get_tracks_by_artist(a.name);
                                std::vector<std::string> ids;
                                for (const auto& track : tracks) ids.push_back(track.id);
                                playlist_dialogs::show_add_to_playlist_dialog(
                                    self->main_window_->get_window(), self->library_service_, ids);
                            }
                        }
                    });
                    safe_flow_box_append(GTK_FLOW_BOX(grid), tile->get_widget());
                    self->browse_artist_tiles_.push_back(std::move(tile));
                }
            };
            add_artists(self->browse_artists_, p->artists);
            if (self->browse_chunking_) {
                // Schedule the first chunk; it reschedules itself until done.
                auto* chunk = new BrowseChunkPayload{self->alive_, self, p->generation};
                self->browse_chunk_source_id_ = g_idle_add_full(
                    G_PRIORITY_DEFAULT_IDLE,
                    +[](gpointer d) -> gboolean {
                        return SearchResultsPage::browse_create_rows_chunk(d);
                    },
                    chunk, +[](gpointer d) { delete static_cast<BrowseChunkPayload*>(d); });
                return G_SOURCE_REMOVE;
            }
            const bool empty = self->browse_rows_.empty() && self->browse_tiles_.empty() &&
                               self->browse_artist_tiles_.empty();
            gtk_label_set_text(GTK_LABEL(self->browse_message_), empty ?
                (mode == BrowseMode::Albums ? "No albums in the cloud library"
                 : mode == BrowseMode::Genres ? "No genres in the cloud library"
                 : mode == BrowseMode::Artists ? "No artists in the cloud library"
                 : mode == BrowseMode::AllMusic ? "No music in the cloud library"
                                                : "Nothing played recently") : "");
            return G_SOURCE_REMOVE;
        }, p, +[](gpointer data) { delete static_cast<BrowsePayload*>(data); });
    }).detach();
}

gboolean SearchResultsPage::browse_create_rows_chunk(gpointer data) {
    auto* p = static_cast<BrowseChunkPayload*>(data);
    // Abort without touching the page if it was destroyed.
    if (!*p->alive) return G_SOURCE_REMOVE;
    auto* self = p->page;
    self->browse_chunk_source_id_ = 0;
    // A newer navigation superseded this chunk; leave its state alone.
    if (p->generation != self->current_generation_) return G_SOURCE_REMOVE;
    if (self->browse_pending_index_ >= self->browse_pending_tracks_.size()) {
        self->cancel_browse_chunking();
        return G_SOURCE_REMOVE;
    }
    constexpr size_t kChunkSize = 8;
    const auto mode = self->browse_pending_mode_;
    TrackRowOptions options = self->make_track_row_options();
    options.show_track_number = true;
    size_t end = std::min(self->browse_pending_index_ + kChunkSize,
                          self->browse_pending_tracks_.size());
    for (size_t i = self->browse_pending_index_; i < end; ++i) {
        const auto& track = self->browse_pending_tracks_[i];
        auto row = std::make_unique<TrackRow>(self->main_window_, track,
            static_cast<int>(self->browse_rows_.size() + 1), options);
        const size_t index = self->browse_rows_.size();
        row->set_play_callback([self, index](const Track& t) { self->on_track_played(t, index); });
        row->set_like_callback([self](const Track& t, bool liked) { self->on_track_liked(t, liked); });

        // Insert-time cache check: show already-cached remote artwork immediately.
        if (self->backend_controller_ && !track.artwork_sha256.empty() && track.artwork_path.empty()) {
            if (auto* rs = self->backend_controller_->get_remote_service()) {
                if (auto* cache = rs->cache()) {
                    if (auto p = cache->cached_path(track.artwork_sha256)) {
                        row->refresh_artwork(track.artwork_sha256, *p);
                    }
                }
            }
        }

        safe_list_box_append(mode == BrowseMode::AllMusic ?
            GTK_LIST_BOX(self->browse_all_music_tracks_) :
            GTK_LIST_BOX(self->browse_tracks_), row->get_widget());
        self->browse_rows_.push_back(std::move(row));
    }
    self->browse_pending_index_ = end;
    if (self->browse_pending_index_ >= self->browse_pending_tracks_.size()) {
        // Final chunk done: clear pending state and set the empty-state message.
        const bool empty = self->browse_rows_.empty() && self->browse_tiles_.empty() &&
                           self->browse_artist_tiles_.empty();
        gtk_label_set_text(GTK_LABEL(self->browse_message_), empty ?
            (mode == BrowseMode::Albums ? "No albums in the cloud library"
             : mode == BrowseMode::Genres ? "No genres in the cloud library"
             : mode == BrowseMode::Artists ? "No artists in the cloud library"
             : mode == BrowseMode::AllMusic ? "No music in the cloud library"
                                             : "Nothing played recently") : "");
        self->cancel_browse_chunking();
        return G_SOURCE_REMOVE;
    }
    auto* next = new BrowseChunkPayload{self->alive_, self, p->generation};
    self->browse_chunk_source_id_ = g_idle_add_full(
        G_PRIORITY_DEFAULT_IDLE,
        +[](gpointer d) -> gboolean { return SearchResultsPage::browse_create_rows_chunk(d); },
        next, +[](gpointer d) { delete static_cast<BrowseChunkPayload*>(d); });
    return G_SOURCE_REMOVE;
}

void SearchResultsPage::cancel_browse_chunking() {
    if (browse_chunk_source_id_ != 0) {
        const guint id = browse_chunk_source_id_;
        browse_chunk_source_id_ = 0;
        g_source_remove(id);
    }
    browse_chunking_ = false;
    browse_pending_tracks_.clear();
    browse_pending_index_ = 0;
}

void SearchResultsPage::set_content(GtkWidget* child) {
    if (!content_area_ || !child) return;
    if (gtk_widget_get_parent(child) != content_area_.get()) {
        gtk_box_append(GTK_BOX(content_area_.get()), child);
    }
    // Show only the requested content widget.
    for (GtkWidget* c = gtk_widget_get_first_child(content_area_.get()); c; c = gtk_widget_get_next_sibling(c)) {
        gtk_widget_set_visible(c, c == child);
    }
}

// ============================================================================
// STACK & SECTIONS
// ============================================================================

void SearchResultsPage::setup_stack_and_sections() {
    // Section order: All, Songs, Albums, Artists, Playlists, Genres
    // Each gets a page in the stack

    create_section(SearchSectionType::Songs);
    create_section(SearchSectionType::Albums);
    create_section(SearchSectionType::Artists);
    create_section(SearchSectionType::Playlists);
    create_section(SearchSectionType::Genres);

    // "All" scope shows combined view - we'll handle via visibility
    // For now, show Songs as default
    show_section(SearchSectionType::Songs);
}

GtkWidget* SearchResultsPage::build_track_columns_header(const TrackRowOptions& options) {
    GtkWidget* header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL,
                                    track_list_metrics::kColumnGap);
    gtk_widget_set_layout_manager(header, create_track_columns_layout());
    gtk_widget_add_css_class(header, "search-columns-row");
    gtk_widget_add_css_class(header, "search-column-header");
    gtk_widget_set_margin_start(header, track_list_metrics::kSideMargin);
    gtk_widget_set_margin_end(header, track_list_metrics::kSideMargin);
    gtk_widget_set_hexpand(header, TRUE);
    gtk_widget_set_size_request(header, -1, 28);
    gtk_widget_set_visible(header, TRUE);

    // Leading slot must match TrackRow's first child: a number label for
    // numbered rows, artwork otherwise.
    const int lead_width = options.show_track_number
        ? track_list_metrics::kNumberWidth
        : track_list_metrics::kArtworkSize;
    GtkWidget* lead_col = gtk_label_new("");
    gtk_widget_add_css_class(lead_col, "search-column-header");
    gtk_widget_set_size_request(lead_col, lead_width, -1);
    set_track_column_role(lead_col, TrackColumnRole::Fixed);
    gtk_widget_set_visible(lead_col, TRUE);
    gtk_box_append(GTK_BOX(header), lead_col);

    // Single column definition shared by headers and TrackRowOptions.
    const struct {
        const char* title;
        const char* field;
        TrackColumnRole role;
        int width;
        bool visible;
    } columns[] = {
        {_("Title"), "title", TrackColumnRole::Title, 0, true},
        {_("Artist"), "artist", TrackColumnRole::Artist, 0, true},
        {_("Album"), "album", TrackColumnRole::Album, 0, options.show_album},
        {_("Year"), "year", TrackColumnRole::Year,
         track_list_metrics::kYearWidth, options.show_year},
        {_("Genre"), "genre", TrackColumnRole::Genre,
         track_list_metrics::kGenreWidth, options.show_genre},
        {_("Date Added"), "date_added", TrackColumnRole::DateAdded,
         track_list_metrics::kDateAddedWidth, options.show_date_added},
        {_("Duration"), "duration", TrackColumnRole::Duration,
         track_list_metrics::kDurationWidth, options.show_duration},
        {_("Plays"), "play_count", TrackColumnRole::PlayCount,
         track_list_metrics::kPlayCountWidth, options.show_play_count},
        {_("Favourite"), "liked", TrackColumnRole::Favourite,
         track_list_metrics::kLikeColumnWidth, options.show_favourite},
    };

    for (const auto& col : columns) {
        if (!col.visible) continue;
        GtkWidget* button = gtk_button_new();
        gtk_button_set_has_frame(GTK_BUTTON(button), FALSE);
        gtk_widget_add_css_class(button, "search-column-header");
        gtk_widget_add_css_class(button, "search-column-header-button");
        gtk_widget_set_size_request(button, col.width, 24);
        std::string text = col.title;
        const bool is_active_sort = config_.sort_column == col.field;
        if (is_active_sort) {
            text += config_.sort_ascending ? " \u2191" : " \u2193";
            gtk_widget_add_css_class(button, "search-column-sort-active");
        }
        GtkWidget* label = gtk_label_new(text.c_str());
        gtk_label_set_xalign(GTK_LABEL(label),
                             col.role == TrackColumnRole::Duration ||
                                     col.role == TrackColumnRole::PlayCount
                                 ? 1.0
                                 : 0.0);
        gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
        gtk_widget_set_hexpand(label, TRUE);
        gtk_widget_set_visible(label, TRUE);
        gtk_button_set_child(GTK_BUTTON(button), label);
        g_object_set_data_full(G_OBJECT(button), "sort-field",
                               g_strdup(col.field), g_free);
        g_object_set_data_full(G_OBJECT(button), "sort-title",
                               g_strdup(col.title), g_free);
        g_signal_connect(button, "clicked",
                         G_CALLBACK(on_track_column_sort_clicked), this);
        set_track_column_role(button, col.role);
        gtk_widget_set_visible(button, TRUE);
        gtk_box_append(GTK_BOX(header), button);
    }

    return header;
}

GtkWidget* SearchResultsPage::create_browse_track_header() {
    GtkWidget* header = build_track_columns_header(make_track_row_options());
    gtk_widget_add_css_class(header, "search-track-columns-header");
    return header;
}

void SearchResultsPage::update_sort_indicators(GtkWidget* header) {
    if (!header) return;
    for (GtkWidget* child = gtk_widget_get_first_child(header); child;
         child = gtk_widget_get_next_sibling(child)) {
        const char* field = static_cast<const char*>(
            g_object_get_data(G_OBJECT(child), "sort-field"));
        const char* title = static_cast<const char*>(
            g_object_get_data(G_OBJECT(child), "sort-title"));
        if (!field || !title) continue;
        const bool active = config_.sort_column == field;
        std::string text = title;
        if (active) {
            text += config_.sort_ascending ? " \u2191" : " \u2193";
            gtk_widget_add_css_class(child, "search-column-sort-active");
        } else {
            gtk_widget_remove_css_class(child, "search-column-sort-active");
        }
        if (GtkWidget* label = gtk_button_get_child(GTK_BUTTON(child))) {
            if (GTK_IS_LABEL(label)) {
                gtk_label_set_text(GTK_LABEL(label), text.c_str());
            }
        }
    }
}

void SearchResultsPage::create_section(SearchSectionType type) {
    SectionData& section = sections_[static_cast<int>(type)];
    section.type = type;
    section.visible = true;

    GtkWidget* page = nullptr;
    GtkWidget* container = nullptr;

    switch (type) {
        case SearchSectionType::Songs: {
            // ListBox with header columns
            page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
            gtk_widget_set_hexpand(page, TRUE);
            gtk_widget_set_vexpand(page, TRUE);

            // Column header (sticky within this section)
            GtkWidget* columns_header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
            gtk_widget_add_css_class(columns_header, "search-track-columns-header");
            gtk_widget_set_hexpand(columns_header, TRUE);
            gtk_widget_set_visible(columns_header, TRUE);
            // Columns built in setup_track_columns_header()
            section.header = columns_header;
            gtk_box_append(GTK_BOX(page), columns_header);

            // Track list
            container = gtk_list_box_new();
            g_object_ref_sink(container);
            gtk_widget_add_css_class(container, "search-track-list");
            gtk_list_box_set_selection_mode(GTK_LIST_BOX(container), GTK_SELECTION_NONE);
            gtk_widget_set_hexpand(container, TRUE);
            gtk_widget_set_vexpand(container, TRUE);
            gtk_widget_set_visible(container, TRUE);
            gtk_box_append(GTK_BOX(page), container);
            break;
        }

        case SearchSectionType::Albums:
        case SearchSectionType::Artists:
        case SearchSectionType::Playlists:
        case SearchSectionType::Genres: {
            // FlowBox grid
            page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
            gtk_widget_set_hexpand(page, TRUE);
            gtk_widget_set_vexpand(page, TRUE);

            container = gtk_flow_box_new();
            g_object_ref_sink(container);
            gtk_widget_add_css_class(container, "search-results-grid");
            gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(container), FALSE);
            gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(container), 3);
            gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(container), 8);
            gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(container), 20);
            gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(container), 12);
            gtk_widget_set_hexpand(container, TRUE);
            gtk_widget_set_halign(container, GTK_ALIGN_FILL);
            gtk_widget_set_vexpand(container, FALSE);
            gtk_widget_set_visible(container, TRUE);
            gtk_box_append(GTK_BOX(page), container);
            break;
        }
    }

    section.container = container;

    // Per-section empty state
    section.empty_state = create_empty_state_widget(type);
    gtk_widget_set_visible(section.empty_state, FALSE);
    gtk_box_append(GTK_BOX(page), section.empty_state);

    // Per-section loading skeletons
    section.loading_skeleton = create_loading_skeletons_widget(type);
    gtk_widget_set_visible(section.loading_skeleton, FALSE);
    gtk_box_append(GTK_BOX(page), section.loading_skeleton);

    // Add to stack
    const char* page_name = nullptr;
    switch (type) {
        case SearchSectionType::Songs: page_name = "songs"; break;
        case SearchSectionType::Albums: page_name = "albums"; break;
        case SearchSectionType::Artists: page_name = "artists"; break;
        case SearchSectionType::Playlists: page_name = "playlists"; break;
        case SearchSectionType::Genres: page_name = "genres"; break;
    }
    gtk_stack_add_named(GTK_STACK(stack_.get()), page, page_name);
}

void SearchResultsPage::show_section(SearchSectionType type) {
    const char* page_name = nullptr;
    switch (type) {
        case SearchSectionType::Songs: page_name = "songs"; break;
        case SearchSectionType::Albums: page_name = "albums"; break;
        case SearchSectionType::Artists: page_name = "artists"; break;
        case SearchSectionType::Playlists: page_name = "playlists"; break;
        case SearchSectionType::Genres: page_name = "genres"; break;
    }
    if (page_name) gtk_stack_set_visible_child_name(GTK_STACK(stack_.get()), page_name);

    // Update scope pills
    update_scope_pills_for_scope(type);
}

void SearchResultsPage::update_scope_pills_for_scope(SearchSectionType type) {
    // Sync active scope pill to match the currently visible section.
    (void)type;
    update_scope_pill_counts();
}

// ============================================================================
// SECTION HELPERS
// ============================================================================

GtkWidget* SearchResultsPage::create_empty_state_widget(SearchSectionType type) {
    const char* icon_name = "system-search-symbolic";
    const char* title = "No results found";
    const char* description = "Try a different search term";

    switch (type) {
        case SearchSectionType::Songs:
            icon_name = "audio-x-generic-symbolic";
            title = "No songs found";
            description = "No tracks match your search";
            break;
        case SearchSectionType::Albums:
            icon_name = "folder-music-symbolic";
            title = "No albums found";
            description = "No albums match your search";
            break;
        case SearchSectionType::Artists:
            icon_name = "avatar-default-symbolic";
            title = "No artists found";
            description = "No artists match your search";
            break;
        case SearchSectionType::Playlists:
            icon_name = "view-list-symbolic";
            title = "No playlists found";
            description = "No playlists match your search";
            break;
        case SearchSectionType::Genres:
            icon_name = "tag-symbolic";
            title = "No genres found";
            description = "No genres match your search";
            break;
    }

    GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 16);
    gtk_widget_add_css_class(box, "empty-state");
    gtk_widget_set_hexpand(box, TRUE);
    gtk_widget_set_vexpand(box, TRUE);
    gtk_widget_set_halign(box, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(box, GTK_ALIGN_CENTER);
    gtk_widget_set_margin_top(box, 48);
    gtk_widget_set_margin_bottom(box, 48);

    GtkWidget* icon = gtk_image_new_from_icon_name(icon_name);
    gtk_widget_add_css_class(icon, "empty-state-icon");
    gtk_image_set_pixel_size(GTK_IMAGE(icon), 64);
    gtk_widget_set_halign(icon, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(icon, TRUE);
    gtk_box_append(GTK_BOX(box), icon);

    GtkWidget* title_label = gtk_label_new(title);
    gtk_widget_add_css_class(title_label, "empty-state-title");
    gtk_label_set_xalign(GTK_LABEL(title_label), 0.5);
    gtk_widget_set_halign(title_label, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(title_label, TRUE);
    gtk_box_append(GTK_BOX(box), title_label);

    GtkWidget* desc_label = gtk_label_new(description);
    gtk_widget_add_css_class(desc_label, "empty-state-description");
    gtk_label_set_xalign(GTK_LABEL(desc_label), 0.5);
    gtk_label_set_wrap(GTK_LABEL(desc_label), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(desc_label), 40);
    gtk_widget_set_halign(desc_label, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(desc_label, TRUE);
    gtk_box_append(GTK_BOX(box), desc_label);

    return box;
}

GtkWidget* SearchResultsPage::create_loading_skeletons_widget(SearchSectionType type) {
    GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 16);
    gtk_widget_add_css_class(box, "search-loading-skeletons");
    gtk_widget_set_hexpand(box, TRUE);
    gtk_widget_set_visible(box, TRUE);

    int count = (type == SearchSectionType::Songs) ? 6 : 8;

    for (int i = 0; i < count; ++i) {
        GtkWidget* skeleton = nullptr;
        if (type == SearchSectionType::Songs) {
            // Track row skeleton
            skeleton = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
            gtk_widget_add_css_class(skeleton, "search-skeleton-row");
            gtk_widget_set_size_request(skeleton, -1, 56);
            gtk_widget_set_margin_start(skeleton, 24);
            gtk_widget_set_margin_end(skeleton, 24);

            GtkWidget* artwork_placeholder = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
            gtk_widget_add_css_class(artwork_placeholder, "search-skeleton-artwork");
            gtk_widget_set_size_request(artwork_placeholder, 40, 40);
            gtk_widget_set_margin_top(artwork_placeholder, 8);
            gtk_widget_set_margin_bottom(artwork_placeholder, 8);
            gtk_widget_set_visible(artwork_placeholder, TRUE);
            gtk_box_append(GTK_BOX(skeleton), artwork_placeholder);

            GtkWidget* text_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
            gtk_widget_set_hexpand(text_box, TRUE);
            gtk_widget_set_visible(text_box, TRUE);
            gtk_box_append(GTK_BOX(skeleton), text_box);

            GtkWidget* line1 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
            gtk_widget_add_css_class(line1, "search-skeleton-text");
            gtk_widget_set_size_request(line1, -1, 16);
            gtk_widget_set_visible(line1, TRUE);
            gtk_box_append(GTK_BOX(text_box), line1);

            GtkWidget* line2 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
            gtk_widget_add_css_class(line2, "search-skeleton-text");
            gtk_widget_set_size_request(line2, 120, 12);
            gtk_widget_set_visible(line2, TRUE);
            gtk_box_append(GTK_BOX(text_box), line2);
        } else {
            // Tile skeleton (album/artist/playlist/genre)
            skeleton = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
            gtk_widget_add_css_class(skeleton, "search-skeleton-tile");
            gtk_widget_set_size_request(skeleton, 180, 180);
            gtk_widget_set_visible(skeleton, TRUE);

            GtkWidget* artwork_placeholder = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
            gtk_widget_add_css_class(artwork_placeholder, "search-skeleton-tile-artwork");
            gtk_widget_set_hexpand(artwork_placeholder, TRUE);
            gtk_widget_set_vexpand(artwork_placeholder, TRUE);
            gtk_widget_set_visible(artwork_placeholder, TRUE);
            gtk_box_append(GTK_BOX(skeleton), artwork_placeholder);

            GtkWidget* text_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
            gtk_widget_set_margin_top(text_box, 8);
            gtk_widget_set_margin_bottom(text_box, 8);
            gtk_widget_set_margin_start(text_box, 10);
            gtk_widget_set_margin_end(text_box, 10);
            gtk_widget_set_visible(text_box, TRUE);
            gtk_box_append(GTK_BOX(skeleton), text_box);

            GtkWidget* line1 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
            gtk_widget_add_css_class(line1, "search-skeleton-text");
            gtk_widget_set_size_request(line1, -1, 14);
            gtk_widget_set_visible(line1, TRUE);
            gtk_box_append(GTK_BOX(text_box), line1);

            GtkWidget* line2 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
            gtk_widget_add_css_class(line2, "search-skeleton-text");
            gtk_widget_set_size_request(line2, -1, 12);
            gtk_widget_set_visible(line2, TRUE);
            gtk_box_append(GTK_BOX(text_box), line2);
        }
        gtk_box_append(GTK_BOX(box), skeleton);
    }

    return box;
}

void SearchResultsPage::create_section_header(SearchSectionType type, const char* title, size_t count) {
    SectionData& section = sections_[static_cast<int>(type)];
    if (!section.header) return;

    // Clear existing header content
    GtkWidget* child = gtk_widget_get_first_child(section.header);
    while (child) {
        GtkWidget* next = gtk_widget_get_next_sibling(child);
        gtk_box_remove(GTK_BOX(section.header), child);
        child = next;
    }

    // Title with count
    GtkWidget* header_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_add_css_class(header_box, "search-section-header");
    gtk_widget_set_margin_start(header_box, 24);
    gtk_widget_set_margin_end(header_box, 24);
    gtk_widget_set_margin_top(header_box, 24);
    gtk_widget_set_margin_bottom(header_box, 12);
    gtk_widget_set_hexpand(header_box, TRUE);
    gtk_widget_set_visible(header_box, TRUE);

    GtkWidget* title_label = gtk_label_new(title);
    gtk_widget_add_css_class(title_label, "search-section-title");
    gtk_label_set_xalign(GTK_LABEL(title_label), 0.0);
    gtk_widget_set_visible(title_label, TRUE);
    gtk_box_append(GTK_BOX(header_box), title_label);

    // Count badge
    char count_str[32];
    snprintf(count_str, sizeof(count_str), "%zu", count);
    GtkWidget* count_label = gtk_label_new(count_str);
    gtk_widget_add_css_class(count_label, "search-section-count");
    gtk_label_set_xalign(GTK_LABEL(count_label), 1.0);
    gtk_widget_set_visible(count_label, TRUE);
    gtk_box_append(GTK_BOX(header_box), count_label);

    // View All button
    GtkWidget* view_all_btn = gtk_button_new_with_label("View All");
    gtk_widget_add_css_class(view_all_btn, "search-section-view-all");
    gtk_button_set_has_frame(GTK_BUTTON(view_all_btn), FALSE);
    gtk_widget_set_visible(view_all_btn, TRUE);

    switch (type) {
        case SearchSectionType::Albums:
            if (on_view_all_albums_) {
                g_signal_connect(view_all_btn, "clicked",
                    G_CALLBACK(+[](GtkButton*, gpointer ud) {
                        auto* self = static_cast<SearchResultsPage*>(ud);
                        if (self->on_view_all_albums_) self->on_view_all_albums_();
                    }), this);
            }
            break;
        case SearchSectionType::Artists:
            if (on_view_all_artists_) {
                g_signal_connect(view_all_btn, "clicked",
                    G_CALLBACK(+[](GtkButton*, gpointer ud) {
                        auto* self = static_cast<SearchResultsPage*>(ud);
                        if (self->on_view_all_artists_) self->on_view_all_artists_();
                    }), this);
            }
            break;
        case SearchSectionType::Songs:
            if (on_view_all_songs_) {
                g_signal_connect(view_all_btn, "clicked",
                    G_CALLBACK(+[](GtkButton*, gpointer ud) {
                        auto* self = static_cast<SearchResultsPage*>(ud);
                        if (self->on_view_all_songs_) self->on_view_all_songs_();
                    }), this);
            }
            break;
        case SearchSectionType::Playlists:
            if (on_view_all_playlists_) {
                g_signal_connect(view_all_btn, "clicked",
                    G_CALLBACK(+[](GtkButton*, gpointer ud) {
                        auto* self = static_cast<SearchResultsPage*>(ud);
                        if (self->on_view_all_playlists_) self->on_view_all_playlists_();
                    }), this);
            }
            break;
        case SearchSectionType::Genres:
            if (on_view_all_genres_) {
                g_signal_connect(view_all_btn, "clicked",
                    G_CALLBACK(+[](GtkButton*, gpointer ud) {
                        auto* self = static_cast<SearchResultsPage*>(ud);
                        if (self->on_view_all_genres_) self->on_view_all_genres_();
                    }), this);
            }
            break;
    }
    gtk_box_append(GTK_BOX(header_box), view_all_btn);

    gtk_box_append(GTK_BOX(section.header), header_box);
}

void SearchResultsPage::clear_section(SearchSectionType type) {
    SectionData& section = sections_[static_cast<int>(type)];
    if (!section.container) return;

    if (GTK_IS_LIST_BOX(section.container)) {
        safe_list_box_remove_all(GTK_LIST_BOX(section.container));
    } else if (GTK_IS_FLOW_BOX(section.container)) {
        safe_flow_box_remove_all(GTK_FLOW_BOX(section.container));
    }

    section.album_tiles.clear();
    section.artist_tiles.clear();
    section.track_rows.clear();
    section.playlist_items.clear();
    section.track_ids.clear();
    section.has_results = false;

    if (section.empty_state) {
        gtk_widget_set_visible(section.empty_state, FALSE);
    }
    if (section.loading_skeleton) {
        gtk_widget_set_visible(section.loading_skeleton, FALSE);
    }
    if (section.container) {
        gtk_widget_set_visible(section.container, TRUE);
    }
}

// ============================================================================
// SEARCH ENTRY & RECENT QUERIES
// ============================================================================

void SearchResultsPage::update_header_expansion() {
    const bool has_query = !current_query_.empty() || !pending_query_.empty();
    const bool expanded = is_searching_ || has_query || cloud_browse_mode_;
    if (sticky_header_) {
        if (expanded) gtk_widget_add_css_class(sticky_header_.get(), "search-header-expanded");
        else gtk_widget_remove_css_class(sticky_header_.get(), "search-header-expanded");
        // (Filter chips and scope pills are now persistent, not inside revealers,
        // so there are no "filter-revealer"/"scope-revealer"/"query-revealer" children.)
    }
    // Collapse the "Search" title label while searching so it doesn't steal
    // space from the hero entry on narrow widths.
    if (search_label_) {
        gtk_widget_set_visible(search_label_.get(), expanded ? FALSE : TRUE);
    }
    if (genre_button_) {
        if (GtkWidget* genre_row = gtk_widget_get_parent(genre_button_)) {
            gtk_widget_set_visible(genre_row, expanded ? TRUE : FALSE);
        }
    }
}

void SearchResultsPage::on_search_changed() {
    const char* text = gtk_editable_get_text(GTK_EDITABLE(search_entry_.get()));
    if (suppress_search_changed_) {
        if (text && suppress_search_changed_text_ == text) {
            // Consume the single delayed signal emitted by our programmatic update.
            suppress_search_changed_ = false;
            suppress_search_changed_text_.clear();
            if (suppress_clear_source_id_ != 0) {
                g_source_remove(suppress_clear_source_id_);
                suppress_clear_source_id_ = 0;
            }
            return;
        }
        // The user typed over our programmatic update; resume normal handling.
        suppress_search_changed_ = false;
        suppress_search_changed_text_.clear();
        if (suppress_clear_source_id_ != 0) {
            g_source_remove(suppress_clear_source_id_);
            suppress_clear_source_id_ = 0;
        }
    }
    cancel_debounce();

    pending_query_ = text ? text : "";

    // Trim check
    std::string trimmed = pending_query_;
    size_t s0 = trimmed.find_first_not_of(" \t\r\n");
    if (s0 == std::string::npos) trimmed.clear();
    else trimmed = trimmed.substr(s0, trimmed.find_last_not_of(" \t\r\n") - s0 + 1);

    if (trimmed.empty()) {
        is_searching_ = false;
        current_query_.clear();
        pending_query_.clear();
        cloud_browse_mode_ = false;
        cancel_active_search();
        set_search_spinner(false);
        show_browse_mode(BrowseMode::Landing);
        return;
    }

    // Show spinner while debouncing the query.
    ++current_generation_;  // Discard landing/older results during debounce.
    cancel_active_search();
    is_searching_ = true;
    set_search_spinner(true);
    update_header_expansion();

    debounce_source_id_ = g_timeout_add(250, [](gpointer data) -> gboolean {
        auto* self = static_cast<SearchResultsPage*>(data);
        self->debounce_source_id_ = 0;
        self->is_searching_ = false;
        if (self->alive_ && *self->alive_ && !self->pending_query_.empty()) {
            self->search(self->pending_query_);
        } else {
            self->set_search_spinner(false);
        }
        self->update_header_expansion();
        return G_SOURCE_REMOVE;
    }, this);
}

void SearchResultsPage::on_search_activated() {
    cancel_debounce();
    if (!backend_controller_) return;

    const char* text = gtk_editable_get_text(GTK_EDITABLE(search_entry_.get()));
    std::string query = text ? text : "";

    // Trim
    size_t start = query.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) {
        show_browse();
        return;
    }
    size_t end = query.find_last_not_of(" \t\r\n");
    query = query.substr(start, end - start + 1);

    // Add to recent queries
    add_recent_query(query);

    update_header_expansion();
    search(query);
}

void SearchResultsPage::add_recent_query(const std::string& query) {
    if (query.empty()) return;

    // Remove if exists
    auto it = std::find(config_.recent_queries.begin(), config_.recent_queries.end(), query);
    if (it != config_.recent_queries.end()) {
        config_.recent_queries.erase(it);
    }

    // Add to front
    config_.recent_queries.insert(config_.recent_queries.begin(), query);

    // Limit to 15
    if (config_.recent_queries.size() > 15) {
        config_.recent_queries.resize(15);
    }

    save_search_config();
    rebuild_recent_queries_popover();
}

void SearchResultsPage::rebuild_recent_queries_popover() {
    if (!recent_queries_popover_) return;

    GtkWidget* list = gtk_list_box_new();
    gtk_widget_add_css_class(list, "recent-queries-list");
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_SINGLE);

    // "Clear history" header
    GtkWidget* clear_row = gtk_button_new_with_label("Clear search history");
    gtk_widget_add_css_class(clear_row, "recent-queries-clear");
    gtk_button_set_has_frame(GTK_BUTTON(clear_row), FALSE);
    g_signal_connect(clear_row, "clicked", G_CALLBACK(+[](GtkButton*, gpointer ud) {
        auto* self = static_cast<SearchResultsPage*>(ud);
        self->config_.recent_queries.clear();
        self->save_search_config();
        self->rebuild_recent_queries_popover();
    }), this);
    gtk_list_box_append(GTK_LIST_BOX(list), clear_row);

    // Recent queries
    for (const auto& q : config_.recent_queries) {
        GtkWidget* row = gtk_button_new_with_label(q.c_str());
        gtk_widget_add_css_class(row, "recent-query-row");
        gtk_button_set_has_frame(GTK_BUTTON(row), FALSE);
        gtk_widget_set_hexpand(row, TRUE);
        gtk_label_set_xalign(GTK_LABEL(gtk_button_get_child(GTK_BUTTON(row))), 0.0);
        g_signal_connect(row, "clicked", G_CALLBACK(+[](GtkButton* btn, gpointer ud) {
            auto* self = static_cast<SearchResultsPage*>(ud);
            const char* label = gtk_button_get_label(btn);
            if (label) {
                self->set_search_entry_text(label);
                self->on_search_activated();
            }
            gtk_popover_popdown(GTK_POPOVER(self->recent_queries_popover_.get()));
        }), this);
        gtk_list_box_append(GTK_LIST_BOX(list), row);
    }

    gtk_popover_set_child(GTK_POPOVER(recent_queries_popover_.get()), list);
}

void SearchResultsPage::show_recent_queries_popover() {
    if (!recent_queries_popover_) {
        recent_queries_popover_.reset(gtk_popover_new());
        g_object_ref_sink(recent_queries_popover_.get());
        gtk_widget_add_css_class(recent_queries_popover_.get(), "recent-queries-popover");
        gtk_widget_set_parent(recent_queries_popover_.get(), search_entry_.get());
        gtk_popover_set_position(GTK_POPOVER(recent_queries_popover_.get()), GTK_POS_BOTTOM);
    }
    rebuild_recent_queries_popover();
    gtk_widget_set_visible(recent_queries_popover_.get(), TRUE);
}

// ============================================================================
// FILTER CHIPS (Local / Cloud / Genres)
// ============================================================================

void SearchResultsPage::setup_filter_chips() {
    auto make_chip = [this](const char* label, const char* filter_id) {
        GtkWidget* chip = gtk_check_button_new_with_label(label);
        gtk_widget_add_css_class(chip, "pill");
        gtk_widget_add_css_class(chip, "search-filter-chip");
        g_signal_connect(chip, "toggled", G_CALLBACK(+[](GtkCheckButton* btn, gpointer ud) {
            auto* self = static_cast<SearchResultsPage*>(ud);
            const char* id = static_cast<const char*>(g_object_get_data(G_OBJECT(btn), "filter-id"));
            bool active = gtk_check_button_get_active(btn);
            self->on_filter_chip_toggled(id, active);
        }), this);
        g_object_set_data(G_OBJECT(chip), "filter-id", (gpointer)filter_id);
        gtk_widget_set_visible(chip, TRUE);
        return chip;
    };

    GtkWidget* all_chip = make_chip("All Sources", "all");
    GtkWidget* local_chip = make_chip("Local Library", "local");
    GtkWidget* cloud_chip = make_chip("Cloud Library", "cloud");

    // Set initial state from config
    if (config_.source_filter == "local") {
        gtk_check_button_set_active(GTK_CHECK_BUTTON(local_chip), TRUE);
    } else if (config_.source_filter == "cloud") {
        gtk_check_button_set_active(GTK_CHECK_BUTTON(cloud_chip), TRUE);
    } else {
        gtk_check_button_set_active(GTK_CHECK_BUTTON(all_chip), TRUE);
    }

    gtk_box_append(GTK_BOX(filter_chips_box_.get()), all_chip);
    gtk_box_append(GTK_BOX(filter_chips_box_.get()), local_chip);
    gtk_box_append(GTK_BOX(filter_chips_box_.get()), cloud_chip);
}

void SearchResultsPage::on_filter_chip_toggled(const std::string& filter, bool active) {
    if (!active) return;  // Only act on activation, deactivation is handled by exclusivity

    // Deactivate other chips (mutual exclusivity)
    GtkWidget* child = gtk_widget_get_first_child(filter_chips_box_.get());
    while (child) {
        const char* id = static_cast<const char*>(g_object_get_data(G_OBJECT(child), "filter-id"));
        if (id && std::string(id) != filter) {
            gtk_check_button_set_active(GTK_CHECK_BUTTON(child), false);
        }
        child = gtk_widget_get_next_sibling(child);
    }

    config_.source_filter = filter;
    save_search_config();

    // Re-render existing results with the new source filter (no remote fetch).
    if (!current_query_.empty()) {
        re_render_with_scope();
    } else if (cloud_browse_mode_) {
        load_cloud_library();
    }
}

// ============================================================================
// SCOPE PILLS
// ============================================================================

void SearchResultsPage::setup_scope_pills() {
    auto make_pill = [this](const char* label, const char* icon_name, SearchScope scope) -> GtkWidget* {
        // Use GtkCheckButton for proper toggle semantics (accessible checked/unchecked state).
        GtkWidget* pill = gtk_check_button_new();
        gtk_widget_add_css_class(pill, "pill");
        gtk_widget_add_css_class(pill, "search-scope-pill");

        GtkWidget* box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        gtk_widget_set_visible(box, TRUE);

        if (icon_name) {
            GtkWidget* icon = gtk_image_new_from_icon_name(icon_name);
            gtk_image_set_pixel_size(GTK_IMAGE(icon), 16);
            gtk_widget_set_visible(icon, TRUE);
            gtk_box_append(GTK_BOX(box), icon);
        }

        GtkWidget* lbl = gtk_label_new(label);
        gtk_widget_add_css_class(lbl, "search-scope-pill-label");
        gtk_widget_set_visible(lbl, TRUE);
        gtk_box_append(GTK_BOX(box), lbl);

        // Count badge
        GtkWidget* badge = gtk_label_new("");
        gtk_widget_add_css_class(badge, "search-scope-pill-badge");
        gtk_widget_set_visible(badge, FALSE);
        gtk_box_append(GTK_BOX(box), badge);

        gtk_button_set_child(GTK_BUTTON(pill), box);
        g_object_set_data(G_OBJECT(pill), "scope-type", GINT_TO_POINTER(static_cast<int>(scope)));

        // Accessible label for icon-bearing pills
        std::string acc_label = label;
        accessibility::set_label(pill, acc_label.c_str());

        g_signal_connect(pill, "toggled", G_CALLBACK(+[](GtkCheckButton* btn, gpointer ud) {
            auto* self = static_cast<SearchResultsPage*>(ud);
            auto scope = static_cast<SearchScope>(GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "scope-type")));
            bool active = gtk_check_button_get_active(btn);
            if (self->updating_pills_) return;  // ignore toggles fired while bulk-updating state
            if (active) {
                // Mutual exclusivity: deactivate all other pills.
                GtkWidget* child = gtk_widget_get_first_child(self->scope_pills_box_.get());
                while (child) {
                    if (child != GTK_WIDGET(btn)) {
                        gtk_check_button_set_active(GTK_CHECK_BUTTON(child), FALSE);
                    }
                    child = gtk_widget_get_next_sibling(child);
                }
                self->on_scope_pill_selected(scope);
            } else {
                // Deactivating the currently active pill: re-activate it so there's always one active.
                // Guard to avoid a redundant on_scope_pill_selected() from the re-activation toggle.
                self->updating_pills_ = true;
                gtk_check_button_set_active(btn, TRUE);
                self->updating_pills_ = false;
            }
        }), this);

        gtk_widget_set_visible(pill, TRUE);
        return pill;
    };

    GtkWidget* all_pill = make_pill("All", "view-list-symbolic", SearchScope::All);
    GtkWidget* songs_pill = make_pill("Songs", "audio-x-generic-symbolic", SearchScope::Songs);
    GtkWidget* albums_pill = make_pill("Albums", "folder-music-symbolic", SearchScope::Albums);
    GtkWidget* artists_pill = make_pill("Artists", "avatar-default-symbolic", SearchScope::Artists);
    GtkWidget* playlists_pill = make_pill("Playlists", "view-list-symbolic", SearchScope::Playlists);
    GtkWidget* genres_pill = make_pill("Genres", "tag-symbolic", SearchScope::Genres);

    gtk_box_append(GTK_BOX(scope_pills_box_.get()), all_pill);
    gtk_box_append(GTK_BOX(scope_pills_box_.get()), songs_pill);
    gtk_box_append(GTK_BOX(scope_pills_box_.get()), albums_pill);
    gtk_box_append(GTK_BOX(scope_pills_box_.get()), artists_pill);
    gtk_box_append(GTK_BOX(scope_pills_box_.get()), playlists_pill);
    gtk_box_append(GTK_BOX(scope_pills_box_.get()), genres_pill);
}

void SearchResultsPage::on_scope_pill_selected(SearchScope scope) {
    config_.scope = scope;
    save_search_config();

    // Local re-render: switch scope and re-render already-fetched results.
    // No remote search is re-run (fixes #14: scope switch resets scroll + re-fetches).
    set_scope(scope);

    SearchSectionType section = SearchScopeToSection(scope);
    show_section(section);
    update_scope_pill_counts();
}

void SearchResultsPage::update_scope_pill_counts() {
    // Update badge counts on scope pills
    if (!scope_pills_box_) return;

    updating_pills_ = true;
    auto restore = [this] { updating_pills_ = false; };
    // restore is called at end of scope via RAII-style lambda invocation below.

    GtkWidget* child = gtk_widget_get_first_child(scope_pills_box_.get());
    while (child) {
        int scope_val = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(child), "scope-type"));
        SearchScope scope = static_cast<SearchScope>(scope_val);

        GtkWidget* badge = nullptr;
        GtkWidget* box = gtk_button_get_child(GTK_BUTTON(child));
        if (box) {
            badge = gtk_widget_get_last_child(box);
        }

        if (badge) {
            size_t count = 0;
            switch (scope) {
                case SearchScope::Songs:    count = songs_.size();    break;
                case SearchScope::Albums:   count = albums_.size();   break;
                case SearchScope::Artists:  count = artists_.size();  break;
                case SearchScope::Playlists: count = playlists_.size(); break;
                case SearchScope::Genres:   count = genres_.size();   break;
                case SearchScope::All:      count = songs_.size();    break; // All shows combined; badge = song count
            }

            if (count > 0) {
                char count_str[16];
                snprintf(count_str, sizeof(count_str), "%zu", count);
                gtk_label_set_text(GTK_LABEL(badge), count_str);
                gtk_widget_set_visible(badge, TRUE);
            } else {
                gtk_widget_set_visible(badge, FALSE);
            }
        }

        // Update active state - show active for current scope or visible section
        bool is_active = false;
        if (scope == SearchScope::All) {
            is_active = (scope_ == SearchScope::All); // All scope only active when scope is All
        } else {
            is_active = (scope_ == scope);
        }
        // Also mark active if this section is currently visible (for Playlists/Genres clicks)
        if (stack_) {
            const char* visible = gtk_stack_get_visible_child_name(GTK_STACK(stack_.get()));
            if (visible) {
                std::string vis = visible;
                std::string st_name;
                switch (scope) {
                    case SearchScope::Songs: st_name = "songs"; break;
                    case SearchScope::Albums: st_name = "albums"; break;
                    case SearchScope::Artists: st_name = "artists"; break;
                    case SearchScope::Playlists: st_name = "playlists"; break;
                    case SearchScope::Genres: st_name = "genres"; break;
                    default: st_name = "songs"; break;
                }
                if (vis == st_name) is_active = true;
            }
        }

        // Use toggle-button state (proper toggle semantics for a11y), not just a CSS class.
        // updating_pills_ guard prevents these set_active calls from re-entering the handler.
        gtk_check_button_set_active(GTK_CHECK_BUTTON(child), is_active ? TRUE : FALSE);

        child = gtk_widget_get_next_sibling(child);
    }

    updating_pills_ = false;
}

// ============================================================================
// SECTION RENDERING
// ============================================================================

void SearchResultsPage::render_albums_section(const std::vector<Track>& tracks) {
    SectionData& section = sections_[static_cast<int>(SearchSectionType::Albums)];
    if (!section.visible) return;

    clear_section(SearchSectionType::Albums);

    auto albums = extract_albums_from_tracks(tracks);
    if (albums.empty()) {
        gtk_widget_set_visible(section.empty_state, TRUE);
        gtk_widget_set_visible(section.container, FALSE);
        return;
    }

    gtk_widget_set_visible(section.container, TRUE);
    gtk_widget_set_visible(section.empty_state, FALSE);

    // Create header with count + View All
    create_section_header(SearchSectionType::Albums, "Albums", albums.size());

    // Populate tiles
    populate_album_tiles(SearchSectionType::Albums, albums);

    // Connect scroll lazy-loading
    connect_tile_scroll_lazy_loading(SearchSectionType::Albums);

    section.has_results = true;
}

void SearchResultsPage::populate_album_tiles(SearchSectionType type, const std::vector<Album>& albums) {
    SectionData& section = sections_[static_cast<int>(type)];
    auto* flow_box = GTK_FLOW_BOX(section.container);

    safe_flow_box_remove_all(flow_box);
    section.album_tiles.clear();
    section.album_tiles.reserve(albums.size());

    for (size_t i = 0; i < albums.size(); ++i) {
        const Album& album = albums[i];

        // Create AppleAlbumTile with hover scrim (300px default, will fit to grid)
        auto tile = std::make_unique<AppleAlbumTile>(album, 300, true, true);

        // Callbacks
        tile->set_play_callback([this](const Album& a) {
            on_album_played(a);
        });
        tile->set_click_callback([this](const Album& a) {
            on_album_clicked(a);
        });
        tile->set_play_toggle_callback([this](const Album& a) {
            on_album_play_toggled(a);
        });
        tile->set_favorite_query_callback([this](const Album& a) {
            // Match by real ID first, then by (title, artist) for cloud/synthetic IDs.
            if (favourite_album_ids_.count(a.id) != 0) return true;
            if (library_service_) {
                auto fav_albums = library_service_->get_favourite_albums();
                for (const auto& fa : fav_albums) {
                    if (fa.title == a.title && fa.artist == a.artist) return true;
                }
            }
            return false;
        });
        tile->set_favorite_toggle_callback([this](const Album& a) {
            if (library_service_) {
                library_service_->toggle_favorite_album(a.id);
            }
        });
        tile->set_album_action_callback([this](const Album& a, const char* action) {
            if (!main_window_) return;
            IPlayerService* backend = main_window_->get_backend();
            if (!backend) return;

            if (strcmp(action, "play") == 0) {
                backend->play_tracks(a.track_ids, 0);
            } else if (strcmp(action, "shuffle") == 0) {
                std::vector<std::string> shuffled = a.track_ids;
                std::random_device rd;
                std::mt19937 g(rd());
                std::shuffle(shuffled.begin(), shuffled.end(), g);
                backend->play_tracks(shuffled, 0);
            } else if (strcmp(action, "add_to_queue") == 0) {
                for (const auto& track_id : a.track_ids) {
                    backend->enqueue_track(track_id, false);
                }
            } else if (strcmp(action, "add_to_playlist") == 0) {
                playlist_dialogs::show_add_to_playlist_dialog(
                    main_window_->get_window(), library_service_, a.track_ids);
            } else if (strcmp(action, "toggle_favorite") == 0) {
                if (library_service_) {
                    library_service_->toggle_favorite_album(a.id);
                }
            }
        });

        // Highlight query in metadata
        std::string highlighted_title = highlight_query_in_text(album.title);
        std::string highlighted_artist = highlight_query_in_text(album.artist);
        if (highlighted_title != album.title) {
            gtk_label_set_markup(GTK_LABEL(tile->get_name_label()), highlighted_title.c_str());
        }
        if (highlighted_artist != album.artist) {
            gtk_label_set_markup(GTK_LABEL(tile->get_artist_label()), highlighted_artist.c_str());
        }

        // Set playing state if any track from this album is currently playing (#25).
        if (auto* backend = main_window_->get_backend()) {
            if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
                if (player->is_playing()) {
                    const Track& current = player->get_current_track();
                    if (std::find(album.track_ids.begin(), album.track_ids.end(), current.id) != album.track_ids.end()) {
                        tile->set_playing(true);
                    }
                }
            }
        }

        GtkWidget* w = tile->get_widget();
        safe_flow_box_append(flow_box, w);
        section.album_tiles.push_back(std::move(tile));
    }
}

void SearchResultsPage::render_artists_section(const std::vector<Track>& tracks) {
    SectionData& section = sections_[static_cast<int>(SearchSectionType::Artists)];
    if (!section.visible) return;

    clear_section(SearchSectionType::Artists);

    auto artists = extract_artists_from_tracks(tracks);
    if (artists.empty()) {
        gtk_widget_set_visible(section.empty_state, TRUE);
        gtk_widget_set_visible(section.container, FALSE);
        return;
    }

    gtk_widget_set_visible(section.container, TRUE);
    gtk_widget_set_visible(section.empty_state, FALSE);

    create_section_header(SearchSectionType::Artists, "Artists", artists.size());
    populate_artist_tiles(SearchSectionType::Artists, artists);
    connect_tile_scroll_lazy_loading(SearchSectionType::Artists); // Reuse same logic

    section.has_results = true;
}

void SearchResultsPage::populate_artist_tiles(SearchSectionType type, const std::vector<Artist>& artists) {
    SectionData& section = sections_[static_cast<int>(type)];
    auto* flow_box = GTK_FLOW_BOX(section.container);

    safe_flow_box_remove_all(flow_box);
    section.artist_tiles.clear();
    section.artist_tiles.reserve(artists.size());

    for (size_t i = 0; i < artists.size(); ++i) {
        const Artist& artist = artists[i];

        auto tile = std::make_unique<AppleArtistTile>(artist, 300);

        tile->set_play_callback([this](const Artist& a) { on_artist_played(a); });
        tile->set_click_callback([this](const Artist& a) { on_artist_clicked(a); });
        tile->set_play_toggle_callback([this](const Artist& a) { on_artist_play_toggled(a); });
        tile->set_artist_action_callback([this](const Artist& a, const char* action) {
            if (!main_window_) return;
            IPlayerService* backend = main_window_->get_backend();
            if (!backend) return;

            // Resolve track IDs for this artist from search results (cloud-safe, #29).
            std::vector<std::string> track_ids;
            for (const auto& t : songs_) {
                if (t.artist == a.name) track_ids.push_back(t.id);
            }

            if (strcmp(action, "play") == 0) {
                on_artist_played(a);
            } else if (strcmp(action, "shuffle") == 0) {
                if (!track_ids.empty()) {
                    std::random_device rd;
                    std::mt19937 g(rd());
                    std::shuffle(track_ids.begin(), track_ids.end(), g);
                    backend->play_tracks(track_ids, 0);
                }
            } else if (strcmp(action, "add_to_queue") == 0) {
                for (const auto& track_id : track_ids) {
                    backend->enqueue_track(track_id, false);
                }
            } else if (strcmp(action, "add_to_playlist") == 0) {
                if (!track_ids.empty()) {
                    playlist_dialogs::show_add_to_playlist_dialog(
                        main_window_->get_window(), library_service_, track_ids);
                }
            }
        });

        // Highlight query
        std::string highlighted_name = highlight_query_in_text(artist.name);
        if (highlighted_name != artist.name) {
            gtk_label_set_markup(GTK_LABEL(tile->get_name_label()), highlighted_name.c_str());
        }

        // Set playing state if any track by this artist is currently playing (#25).
        if (auto* backend = main_window_->get_backend()) {
            if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
                if (player->is_playing() && player->get_current_track().artist == artist.name) {
                    tile->set_playing(true);
                }
            }
        }

        GtkWidget* w = tile->get_widget();
        safe_flow_box_append(flow_box, w);
        section.artist_tiles.push_back(std::move(tile));
    }
}

// ============================================================================
// LAZY LOADING FOR ALBUM/ARTIST TILES
// ============================================================================

struct ScrollConn {
    std::shared_ptr<std::atomic<bool>> alive;
    SearchResultsPage* page = nullptr;
    SearchResultsPage::SearchSectionType type = SearchResultsPage::SearchSectionType::Songs;
    GtkAdjustment* adjustment = nullptr;
    guint handler_id = 0;
};

// Trampoline for the scrolled-window "value-changed" signal: updates visible
// artwork for the section this connection belongs to.
static void on_scroll_value_changed(GtkAdjustment* adj, gpointer data) {
    auto* conn = static_cast<ScrollConn*>(data);
    if (conn && conn->alive && *conn->alive && conn->page) {
        conn->page->update_visible_artwork_for_section(conn->type);
    }
    (void)adj;
}

// Called when a section's flow-box container is destroyed: release the
// adjustment reference and free the connection record (no leak, no double-free).
static void scroll_container_destroyed(gpointer data, GObject* object) {
    g_object_set_data(object, "scroll-conn", nullptr);
    g_object_set_data(object, "scroll-adjustment", nullptr);
    auto* conn = static_cast<ScrollConn*>(data);
    if (conn) {
        if (conn->adjustment && conn->handler_id != 0) {
            g_signal_handler_disconnect(conn->adjustment, conn->handler_id);
            conn->handler_id = 0;
        }
        if (conn->adjustment) {
            g_object_unref(conn->adjustment);
            conn->adjustment = nullptr;
        }
        delete conn;
    }
    (void)object;
}

void SearchResultsPage::connect_tile_scroll_lazy_loading(SearchSectionType type) {
    SectionData& section = sections_[static_cast<int>(type)];
    if (!section.container) return;

    // Find scrolled window ancestor (MiddleLibrary's)
    GtkWidget* parent = gtk_widget_get_parent(section.container);
    while (parent && !GTK_IS_SCROLLED_WINDOW(parent)) {
        parent = gtk_widget_get_parent(parent);
    }

    if (!parent) return;

    GtkAdjustment* adjustment = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(parent));
    if (!adjustment) return;

    // Clean up any previous connection for this section to avoid duplicate
    // handlers, leaked adjustment refs, and stacked weak refs.
    auto* old_conn = static_cast<ScrollConn*>(
        g_object_get_data(G_OBJECT(section.container), "scroll-conn"));
    if (old_conn) {
        g_signal_handler_disconnect(old_conn->adjustment, old_conn->handler_id);
        g_object_weak_unref(G_OBJECT(section.container),
                            scroll_container_destroyed, old_conn);
        g_object_set_data(G_OBJECT(section.container), "scroll-conn", nullptr);
        g_object_set_data(G_OBJECT(section.container), "scroll-adjustment", nullptr);
        // weak_unref does not invoke the notify, so free manually here:
        if (old_conn->adjustment) g_object_unref(old_conn->adjustment);
        delete old_conn;
    }

    auto* conn = new ScrollConn{alive_, this, type, adjustment, 0};
    g_object_ref(adjustment);  // balanced by unref in scroll_container_destroyed / cleanup above
    conn->handler_id = g_signal_connect(adjustment, "value-changed",
        G_CALLBACK(on_scroll_value_changed), conn);
    g_object_set_data(G_OBJECT(section.container), "scroll-conn", conn);
    g_object_set_data(G_OBJECT(section.container), "scroll-adjustment", adjustment);

    // Weak ref on the container so the adjustment ref is released exactly once
    // when the container is destroyed (no stacked weak refs, no double-free).
    g_object_weak_ref(G_OBJECT(section.container), scroll_container_destroyed, conn);

    // Initial visible-range update.
    update_visible_artwork_for_section(type);
}

void SearchResultsPage::update_visible_artwork_for_section(SearchSectionType type) {
    SectionData& section = sections_[static_cast<int>(type)];
    if (section.album_tiles.empty() && section.artist_tiles.empty()) return;

    GtkAdjustment* adjustment = static_cast<GtkAdjustment*>(
        g_object_get_data(G_OBJECT(section.container), "scroll-adjustment"));
    if (!adjustment) return;

    double value = gtk_adjustment_get_value(adjustment);
    double page_size = gtk_adjustment_get_page_size(adjustment);
    if (page_size <= 0) page_size = 300 * 2;

    // Compute columns from flow box allocation instead of hardcoding 6.
    GtkWidget* container = section.container;
    int columns = 6;
    if (GTK_IS_FLOW_BOX(container)) {
        GtkAllocation alloc;
        gtk_widget_get_allocation(container, &alloc);
        if (alloc.width > 0) {
            // Each tile is ~300px + spacing; estimate columns from width.
            columns = std::max(1, alloc.width / 320);
        }
    }

    int row_height = 300 + 20; // tile + gap

    int first_row = std::max(0, static_cast<int>(std::floor(value / row_height)) - 1);
    int rows = std::max(2, static_cast<int>(std::ceil(page_size / row_height)) + 2);
    size_t first = static_cast<size_t>(first_row) * columns;
    size_t last_row = static_cast<size_t>(first_row + rows);

    // Update visible artwork for both album and artist tiles.
    auto update_range = [columns, first, last_row](auto& tiles) {
        for (size_t i = 0; i < tiles.size(); ++i) {
            tiles[i]->set_artwork_visible(i >= first && i < last_row * columns);
        }
    };
    update_range(section.album_tiles);
    update_range(section.artist_tiles);
}

// ============================================================================
// SONGS SECTION (Simple TrackRow list)
// ============================================================================

void SearchResultsPage::render_songs_section(const std::vector<Track>& tracks) {
    SectionData& section = sections_[static_cast<int>(SearchSectionType::Songs)];
    if (!section.visible) return;

    clear_section(SearchSectionType::Songs);

    if (tracks.empty()) {
        gtk_widget_set_visible(section.empty_state, TRUE);
        gtk_widget_set_visible(section.container, FALSE);
        return;
    }

    gtk_widget_set_visible(section.container, TRUE);
    gtk_widget_set_visible(section.empty_state, FALSE);

    // Section header with count + View All
    create_section_header(SearchSectionType::Songs, "Songs", tracks.size());

    // Sortable column headers (adopted from SongsPage).
    setup_track_columns_header(SearchSectionType::Songs);

    // Populate track rows
    populate_track_rows(SearchSectionType::Songs, tracks);

    // Store track IDs for playback queue
    section.track_ids.clear();
    section.track_ids.reserve(tracks.size());
    for (const auto& track : tracks) section.track_ids.push_back(track.id);

    section.has_results = true;
}

void SearchResultsPage::populate_track_rows(SearchSectionType type, const std::vector<Track>& tracks) {
    SectionData& section = sections_[static_cast<int>(type)];
    auto* list_box = GTK_LIST_BOX(section.container);

    safe_list_box_remove_all(list_box);
    section.track_rows.clear();
    section.track_rows.reserve(tracks.size());

    TrackRowOptions options = make_track_row_options();
    options.show_track_number = true;
    options.enable_queue_actions = true;

    for (size_t i = 0; i < tracks.size(); ++i) {
        const Track& track = tracks[i];

        auto row = std::make_unique<TrackRow>(main_window_, track,
                                               static_cast<int>(i + 1), options);

        // Highlight query in title/artist/album
        std::string highlighted_title = highlight_query_in_text(track.title);
        std::string highlighted_artist = highlight_query_in_text(track.artist);
        std::string highlighted_album = highlight_query_in_text(track.album);

        if (highlighted_title != track.title) {
            gtk_label_set_markup(GTK_LABEL(row->get_title_label()), highlighted_title.c_str());
        }
        if (highlighted_artist != track.artist) {
            gtk_label_set_markup(GTK_LABEL(row->get_artist_label()), highlighted_artist.c_str());
        }
        if (highlighted_album != track.album) {
            gtk_label_set_markup(GTK_LABEL(row->get_album_label()), highlighted_album.c_str());
        }

        row->set_play_callback([this, i](const Track& t) {
            on_track_played(t, i);
        });
        row->set_like_callback([this](const Track& t, bool liked) {
            on_track_liked(t, liked);
        });

        row->set_queue_action_callback([this, track](const Track&, const char* action) {
            const std::string action_track_id = track.id;
            if (!main_window_) return;
            IPlayerService* backend = main_window_->get_backend();
            if (!backend) return;

            if (std::strcmp(action, "play_next") == 0) {
                backend->enqueue_track(action_track_id, true);
            } else if (std::strcmp(action, "add_to_queue") == 0 ||
                       std::strcmp(action, "play_last") == 0) {
                backend->enqueue_track(action_track_id, false);
            } else if (std::strcmp(action, "remove_from_queue") == 0) {
                const auto queue = backend->get_queue();
                for (size_t j = 0; j < queue.size(); ++j) {
                    if (queue[j] == action_track_id) {
                        backend->remove_from_queue(j);
                        return;
                    }
                }
            } else if (std::strcmp(action, "add_to_playlist") == 0) {
                playlist_dialogs::show_add_to_playlist_dialog(
                    main_window_->get_window(), library_service_,
                    {action_track_id});
            }
        });

        // Insert-time cache check: if remote artwork is already cached (fetched
        // by a previous search or prefetch) but not yet attached to this track,
        // show it immediately instead of leaving the row empty.
        if (backend_controller_ && !track.artwork_sha256.empty() && track.artwork_path.empty()) {
            if (auto* rs = backend_controller_->get_remote_service()) {
                if (auto* cache = rs->cache()) {
                    if (auto p = cache->cached_path(track.artwork_sha256)) {
                        row->refresh_artwork(track.artwork_sha256, *p);
                    }
                }
            }
        }

        // Set playing state so the row shows active for the currently playing track (#25).
        if (auto* backend = main_window_->get_backend()) {
            if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
                if (player->is_playing() && player->get_current_track().id == track.id) {
                    row->set_playing(true);
                }
            }
        }

        GtkWidget* w = row->get_widget();
        safe_list_box_append(list_box, w);
        section.track_rows.push_back(std::move(row));
    }
}

// ============================================================================
// PLAYLISTS SECTION
// ============================================================================

void SearchResultsPage::render_playlists_section(const std::vector<Playlist>& playlists) {
    SectionData& section = sections_[static_cast<int>(SearchSectionType::Playlists)];
    if (!section.visible) return;

    clear_section(SearchSectionType::Playlists);

    if (playlists.empty()) {
        gtk_widget_set_visible(section.empty_state, TRUE);
        gtk_widget_set_visible(section.container, FALSE);
        return;
    }

    gtk_widget_set_visible(section.container, TRUE);
    gtk_widget_set_visible(section.empty_state, FALSE);

    create_section_header(SearchSectionType::Playlists, "Playlists", playlists.size());
    populate_playlist_items(SearchSectionType::Playlists, playlists);

    section.has_results = true;
}

void SearchResultsPage::populate_playlist_items(SearchSectionType type, const std::vector<Playlist>& playlists) {
    SectionData& section = sections_[static_cast<int>(type)];
    auto* flow_box = GTK_FLOW_BOX(section.container);

    safe_flow_box_remove_all(flow_box);
    section.playlist_items.clear();
    section.playlist_items.reserve(playlists.size());

    for (const auto& playlist : playlists) {
        auto item = std::make_unique<PlaylistItem>(main_window_, playlist);

        item->set_click_callback([this](const Playlist& p) { on_playlist_clicked(p); });
        item->set_play_callback([this](const Playlist& p) { on_playlist_played(p); });
        item->set_playlist_action_callback([this](const Playlist& p, const char* action) {
            if (!main_window_) return;
            IPlayerService* backend = main_window_->get_backend();
            if (!backend) return;

            if (strcmp(action, "play") == 0) {
                backend->play_tracks(p.track_ids, 0);
            } else if (strcmp(action, "shuffle") == 0) {
                std::vector<std::string> shuffled = p.track_ids;
                std::random_device rd;
                std::mt19937 g(rd());
                std::shuffle(shuffled.begin(), shuffled.end(), g);
                backend->play_tracks(shuffled, 0);
            } else if (strcmp(action, "add_to_queue") == 0) {
                for (const auto& track_id : p.track_ids) {
                    backend->enqueue_track(track_id, false);
                }
            } else if (strcmp(action, "rename") == 0) {
                playlist_dialogs::show_rename_playlist_dialog(
                    main_window_->get_window(), library_service_, p,
                    [this] { refresh(); });
            } else if (strcmp(action, "delete") == 0) {
                playlist_dialogs::show_delete_playlist_dialog(
                    main_window_->get_window(), library_service_, p);
            }
        });

        // Highlight query in playlist name
        std::string highlighted_name = highlight_query_in_text(playlist.name);
        if (highlighted_name != playlist.name) {
            gtk_label_set_markup(GTK_LABEL(item->get_name_label()), highlighted_name.c_str());
        }

        GtkWidget* w = item->get_widget();
        safe_flow_box_append(flow_box, w);
        section.playlist_items.push_back(std::move(item));
    }
}

// ============================================================================
// GENRES SECTION
// ============================================================================

void SearchResultsPage::render_genres_section(const std::vector<GenreEntry>& genres) {
    SectionData& section = sections_[static_cast<int>(SearchSectionType::Genres)];
    if (!section.visible) return;

    clear_section(SearchSectionType::Genres);

    if (genres.empty()) {
        gtk_widget_set_visible(section.empty_state, TRUE);
        gtk_widget_set_visible(section.container, FALSE);
        return;
    }

    gtk_widget_set_visible(section.container, TRUE);
    gtk_widget_set_visible(section.empty_state, FALSE);

    create_section_header(SearchSectionType::Genres, "Genres", genres.size());
    populate_genre_tiles(SearchSectionType::Genres, genres);

    section.has_results = true;
}

void SearchResultsPage::populate_genre_tiles(SearchSectionType type, const std::vector<GenreEntry>& genres) {
    SectionData& section = sections_[static_cast<int>(type)];
    auto* flow_box = GTK_FLOW_BOX(section.container);

    safe_flow_box_remove_all(flow_box);
    // Reuse album tiles for genres (180px like GenresPage)

    for (const auto& genre : genres) {
        // Create Album struct from GenreEntry
        Album album;
        album.id = "genre:" + genre.name;
        album.title = genre.name;
        album.artist = std::to_string(genre.album_count) + " albums \u2022 " +
                       std::to_string(genre.track_count) + " songs";
        album.artwork_path = genre.artwork_path;
        album.track_ids = genre.track_ids;

        auto tile = std::make_unique<AppleAlbumTile>(album, 180, false, true);

        tile->set_play_callback([this](const Album& a) { on_genre_played(a); });
        tile->set_click_callback([this](const Album& a) { on_genre_clicked(a); });
        tile->set_play_toggle_callback([this](const Album& a) { on_genre_play_toggled(a); });

        // Highlight query in genre name
        std::string highlighted_name = highlight_query_in_text(genre.name);
        if (highlighted_name != genre.name) {
            gtk_label_set_markup(GTK_LABEL(tile->get_name_label()), highlighted_name.c_str());
        }

        GtkWidget* w = tile->get_widget();
        safe_flow_box_append(flow_box, w);
        section.album_tiles.push_back(std::move(tile));
    }
}

// ============================================================================
// ARTIST CALLBACKS
// ============================================================================

void SearchResultsPage::on_artist_played(const Artist& artist) {
    // Use tracks from search results (cloud-safe) instead of local DB (#29).
    std::vector<std::string> track_ids;
    for (const auto& t : songs_) {
        if (t.artist == artist.name) track_ids.push_back(t.id);
    }
    if (track_ids.empty()) return;

    if (auto* backend = main_window_->get_backend()) {
        if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
            player->play_tracks(track_ids, 0);
        }
    }
}

void SearchResultsPage::on_artist_play_toggled(const Artist& artist) {
    if (!main_window_) return;
    auto* player = dynamic_cast<IPlayerService*>(main_window_->get_backend());
    if (!player) return;

    const Track current = player->get_current_track();
    // Check if current track is from this artist using search results (#29).
    bool same_artist = false;
    for (const auto& t : songs_) {
        if (t.artist == artist.name && t.id == current.id) { same_artist = true; break; }
    }
    if (same_artist) {
        player->toggle_play_pause();
    } else {
        on_artist_played(artist);
    }
}

void SearchResultsPage::on_artist_clicked(const Artist& artist) {
    if (main_window_) {
        MiddleLibrary* middle = main_window_->get_middle_library();
        if (middle) middle->open_artist_detail(artist.id);
    }
}

// ============================================================================
// PLAYLIST CALLBACKS
// ============================================================================

void SearchResultsPage::on_playlist_clicked(const Playlist& playlist) {
    if (main_window_) {
        MiddleLibrary* middle = main_window_->get_middle_library();
        if (middle) middle->open_playlist_detail(playlist.id);
    }
}

void SearchResultsPage::on_playlist_played(const Playlist& playlist) {
    if (auto* backend = main_window_->get_backend()) {
        if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
            player->play_tracks(playlist.track_ids, 0);
        }
    }
}

// ============================================================================
// GENRE CALLBACKS
// ============================================================================

void SearchResultsPage::on_genre_played(const Album& genre) {
    if (genre.track_ids.empty()) return;
    if (auto* backend = main_window_->get_backend()) {
        if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
            player->play_tracks(genre.track_ids, 0);
        }
    }
}

void SearchResultsPage::on_genre_play_toggled(const Album& genre) {
    if (!main_window_) return;
    auto* player = dynamic_cast<IPlayerService*>(main_window_->get_backend());
    if (!player) return;

    const Track current = player->get_current_track();
    bool same_genre = std::find(genre.track_ids.begin(), genre.track_ids.end(), current.id) != genre.track_ids.end();
    if (same_genre) {
        player->toggle_play_pause();
    } else {
        on_genre_played(genre);
    }
}

void SearchResultsPage::on_genre_clicked(const Album& genre) {
    // Show every remote track carrying this genre metadata inline.
    show_genre_tracks(genre.title);
}

// ============================================================================
// TOP RESULT HERO (AlbumDetailPage Pattern)
// ============================================================================

void SearchResultsPage::render_top_result_hero(const Track& top_track) {
    clear_top_result_hero();

    // Create hero widget (500px artwork + metadata + actions)
    GtkWidget* hero = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 24);
    gtk_widget_add_css_class(hero, "search-top-hero");
    gtk_widget_set_hexpand(hero, TRUE);
    gtk_widget_set_vexpand(hero, FALSE);
    gtk_widget_set_size_request(hero, -1, 500);
    gtk_widget_set_visible(hero, TRUE);

    // Artwork (500x500)
    GtkWidget* artwork_wrapper = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(artwork_wrapper, "detail-artwork");
    gtk_widget_set_size_request(artwork_wrapper, 500, 500);
    gtk_widget_set_overflow(artwork_wrapper, GTK_OVERFLOW_HIDDEN);
    gtk_widget_set_hexpand(artwork_wrapper, FALSE);
    gtk_widget_set_vexpand(artwork_wrapper, FALSE);
    gtk_widget_set_halign(artwork_wrapper, GTK_ALIGN_START);
    gtk_widget_set_valign(artwork_wrapper, GTK_ALIGN_START);
    gtk_widget_set_visible(artwork_wrapper, TRUE);
    gtk_box_append(GTK_BOX(hero), artwork_wrapper);

    auto artwork_view = std::make_unique<ArtworkView>();
    hero_artwork_view_owner_ = std::move(artwork_view);
    hero_artwork_view_owner_->set_preferred_size(500, 500);
    artwork_view->set_corner_radius(12.0);
    artwork_view->set_artwork_path(top_track.artwork_path);
    hero_artwork_view_ = hero_artwork_view_owner_.get();
    hero_artwork_sha256_ = top_track.artwork_sha256;
    GtkWidget* artwork = hero_artwork_view_owner_->get_widget();
    gtk_widget_add_css_class(artwork, "detail-artwork-image");
    gtk_widget_set_visible(artwork, TRUE);
    gtk_box_append(GTK_BOX(artwork_wrapper), artwork);

    // Store for cleanup (would need a member variable for artwork_view)
    // For now, just let it be managed by the widget hierarchy

    // Metadata column
    GtkWidget* data_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_halign(data_box, GTK_ALIGN_START);
    gtk_widget_set_valign(data_box, GTK_ALIGN_FILL);
    gtk_widget_set_hexpand(data_box, TRUE);
    gtk_widget_set_vexpand(data_box, FALSE);
    gtk_widget_set_size_request(data_box, -1, 500);
    gtk_widget_set_visible(data_box, TRUE);
    gtk_box_append(GTK_BOX(hero), data_box);

    GtkWidget* metadata_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_halign(metadata_box, GTK_ALIGN_START);
    gtk_widget_set_valign(metadata_box, GTK_ALIGN_CENTER);
    gtk_widget_set_hexpand(metadata_box, TRUE);
    gtk_widget_set_vexpand(metadata_box, TRUE);
    gtk_widget_set_visible(metadata_box, TRUE);
    gtk_box_append(GTK_BOX(data_box), metadata_box);

    // Title
    GtkWidget* title = gtk_label_new(top_track.title.c_str());
    gtk_widget_add_css_class(title, "detail-title");
    gtk_label_set_xalign(GTK_LABEL(title), 0.0);
    gtk_label_set_ellipsize(GTK_LABEL(title), PANGO_ELLIPSIZE_END);
    gtk_widget_set_visible(title, TRUE);
    gtk_box_append(GTK_BOX(metadata_box), title);

    // Artist
    GtkWidget* artist = gtk_label_new(top_track.artist.c_str());
    gtk_widget_add_css_class(artist, "body");
    gtk_label_set_xalign(GTK_LABEL(artist), 0.0);
    gtk_label_set_ellipsize(GTK_LABEL(artist), PANGO_ELLIPSIZE_END);
    gtk_widget_set_visible(artist, TRUE);
    gtk_box_append(GTK_BOX(metadata_box), artist);

    // Meta (album \u2022 year)
    std::string meta = top_track.album;
    if (top_track.year > 0) meta += " \u2022 " + std::to_string(top_track.year);
    GtkWidget* meta_lbl = gtk_label_new(meta.c_str());
    gtk_widget_add_css_class(meta_lbl, "caption");
    gtk_widget_add_css_class(meta_lbl, "detail-meta");
    gtk_label_set_xalign(GTK_LABEL(meta_lbl), 0.0);
    gtk_widget_set_visible(meta_lbl, TRUE);
    gtk_box_append(GTK_BOX(metadata_box), meta_lbl);

    // Actions (Play / Shuffle)
    GtkWidget* actions = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_add_css_class(actions, "album-detail-actions");
    gtk_box_set_homogeneous(GTK_BOX(actions), TRUE);
    gtk_widget_set_halign(actions, GTK_ALIGN_START);
    gtk_widget_set_valign(actions, GTK_ALIGN_END);
    gtk_widget_set_visible(actions, TRUE);
    gtk_box_append(GTK_BOX(data_box), actions);

    GtkWidget* play_btn = gtk_button_new_with_label("Play");
    gtk_widget_add_css_class(play_btn, "album-detail-action-button");
    gtk_widget_add_css_class(play_btn, "album-detail-play-button");
    if (ThemeManager* theme = main_window_ ? main_window_->get_theme_manager() : nullptr) {
        theme->apply_detail_action_style(play_btn);
    }
    
    // Store track for callbacks
    hero_track_ = top_track;
    
    g_signal_connect(play_btn, "clicked", G_CALLBACK(+[](GtkButton*, gpointer ud) {
        auto* self = static_cast<SearchResultsPage*>(ud);
        self->on_track_played(self->hero_track_, 0);
    }), this);
    gtk_widget_set_visible(play_btn, TRUE);
    gtk_box_append(GTK_BOX(actions), play_btn);

    GtkWidget* shuffle_btn = gtk_button_new_with_label("Shuffle");
    gtk_widget_add_css_class(shuffle_btn, "album-detail-action-button");
    if (ThemeManager* theme = main_window_ ? main_window_->get_theme_manager() : nullptr) {
        theme->apply_detail_action_style(shuffle_btn);
    }
    g_signal_connect(shuffle_btn, "clicked", G_CALLBACK(+[](GtkButton*, gpointer ud) {
        auto* self = static_cast<SearchResultsPage*>(ud);
        self->on_track_played_shuffled(self->hero_track_);
    }), this);
    gtk_widget_set_visible(shuffle_btn, TRUE);
    gtk_box_append(GTK_BOX(actions), shuffle_btn);

    // Insert at top of content area (before stack)
    GtkWidget* first_child = gtk_widget_get_first_child(content_area_.get());
    if (first_child == stack_.get()) {
        gtk_box_prepend(GTK_BOX(content_area_.get()), hero);
    } else {
        gtk_box_insert_child_after(GTK_BOX(content_area_.get()), hero, nullptr);
    }

    // Store hero widget for cleanup
    g_object_ref_sink(hero);
    top_hero_widget_.reset(hero);
}

void SearchResultsPage::clear_top_result_hero() {
    if (top_hero_widget_) {
        GtkWidget* parent = gtk_widget_get_parent(top_hero_widget_.get());
        if (GTK_IS_BOX(parent)) {
            gtk_box_remove(GTK_BOX(parent), top_hero_widget_.get());
        } else {
            gtk_widget_unparent(top_hero_widget_.get());
        }
        top_hero_widget_.reset();
    }
    hero_artwork_view_owner_.reset();
    hero_artwork_view_ = nullptr;
    hero_artwork_sha256_.clear();
}

void SearchResultsPage::on_track_played_shuffled(const Track& track) {
    if (result_track_ids_.empty()) return;
    std::vector<std::string> shuffled = result_track_ids_;
    std::random_device rd;
    std::mt19937 g(rd());
    std::shuffle(shuffled.begin(), shuffled.end(), g);
    if (auto* backend = main_window_->get_backend()) {
        if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
            player->play_tracks(shuffled, 0);
        }
    }
}

void SearchResultsPage::on_artwork_ready(const std::string& sha,
                                         const std::string& path) {
    if (*alive_ == false || sha.empty() || path.empty()) return;

    auto refresh_container = [this, &sha, &path](
        const std::vector<std::unique_ptr<TrackRow>>& rows) {
        for (auto& row : rows) {
            if (row) row->refresh_artwork(sha, path);
        }
    };

    // Search results track rows.
    for (auto& section : sections_) refresh_container(section.track_rows);
    // Cloud browse / album-tracks rows (same row type, same matching key).
    refresh_container(browse_rows_);
    refresh_container(album_track_rows_);
    // Cloud browse tiles (genre cards prefetch their cover art asynchronously).
    for (auto& tile : browse_tiles_) {
        if (!tile) continue;
        const Album& album = tile->get_album();
        if (album.artwork_sha256 == sha && album.artwork_path.empty()) {
            Album updated = album;
            updated.artwork_path = path;
            tile->update_album(updated, true);
        }
    }
    // Top-result hero (shown for the most relevant track).
    if (!hero_artwork_sha256_.empty() && sha == hero_artwork_sha256_ &&
        hero_artwork_view_) {
        hero_artwork_view_->set_artwork_path(path);
    }
}

// ============================================================================
// PROGRESS WAVE INTEGRATION
// ============================================================================

void SearchResultsPage::setup_progress_wave() {
    progress_wave_ = std::make_unique<ProgressWave>();

    // Configure for search page
    progress_wave_->set_seek_callback([this](double seconds) {
        if (auto* backend = main_window_->get_backend()) {
            if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
                player->seek(seconds);
            }
        }
    });

    GtkWidget* wave_widget = progress_wave_->get_widget();
    gtk_widget_set_visible(wave_widget, TRUE);
    gtk_box_append(GTK_BOX(progress_wave_container_.get()), wave_widget);
}

void SearchResultsPage::show_progress_wave_for_track(const Track& track) {
    if (!progress_wave_) setup_progress_wave();

    if (auto* backend = main_window_->get_backend()) {
        if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
            if (player->is_playing() && player->get_current_track().id == track.id) {
                gtk_widget_set_visible(progress_wave_container_.get(), TRUE);

                double duration = player->get_duration();
                double position = player->get_position();

                progress_wave_->set_duration(duration);
                progress_wave_->set_progress(duration > 0 ? position / duration : 0);
                progress_wave_->set_playing(true);
                progress_wave_->set_can_seek(player->can_seek() && duration > 0);

                // Update accent color from theme
                GdkRGBA accent;
                GtkWidget* wave_widget = progress_wave_->get_widget();
                gtk_widget_get_color(wave_widget, &accent);
                progress_wave_->set_accent_color(accent.red, accent.green, accent.blue, accent.alpha);
            }
        }
    }
}

void SearchResultsPage::hide_progress_wave() {
    gtk_widget_set_visible(progress_wave_container_.get(), FALSE);
    if (progress_wave_) {
        progress_wave_->set_playing(false);
    }
}

void SearchResultsPage::set_progress_wave_visible(bool visible) {
    if (visible) {
        // Show progress wave for current track if playing
        if (auto* backend = main_window_->get_backend()) {
            if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
                if (player->is_playing()) {
                    show_progress_wave_for_track(player->get_current_track());
                }
            }
        }
    } else {
        hide_progress_wave();
    }
}

void SearchResultsPage::update_progress_wave(const Track& current_track) {
    show_progress_wave_for_track(current_track);
}

// ============================================================================
// EXTRACTION HELPERS
// ============================================================================

std::vector<Album> SearchResultsPage::extract_albums_from_tracks(const std::vector<Track>& tracks) {
    std::vector<Album> albums;
    std::unordered_map<std::string, size_t> album_index; // key -> index in albums vector

    for (const auto& track : tracks) {
        if (track.album.empty()) continue;
        std::string key = track.album + "||" + track.artist;
        
        auto it = album_index.find(key);
        if (it == album_index.end()) {
            // New album
            Album album;
            album.id = key;
            album.title = track.album;
            album.artist = track.artist;
            album.year = track.year;
            album.artwork_path = track.artwork_path;
            album.track_ids.push_back(track.id);
            album_index[key] = albums.size();
            albums.push_back(std::move(album));
        } else {
            // Existing album - add track_id
            albums[it->second].track_ids.push_back(track.id);
        }
    }
    
    return albums;
}

std::vector<Artist> SearchResultsPage::extract_artists_from_tracks(const std::vector<Track>& tracks) {
    std::vector<Artist> artists;
    std::unordered_map<std::string, size_t> artist_index; // name -> index in artists vector

    for (const auto& track : tracks) {
        if (track.artist.empty()) continue;
        
        auto it = artist_index.find(track.artist);
        if (it == artist_index.end()) {
            // New artist
            Artist artist;
            artist.id = track.artist;
            artist.name = track.artist;
            artist.artwork_path = track.artwork_path;
            artist.album_ids.push_back(track.album);
            artist_index[track.artist] = artists.size();
            artists.push_back(std::move(artist));
        } else {
            // Existing artist - add album if not already present
            if (!track.album.empty() && 
                std::find(artists[it->second].album_ids.begin(), 
                         artists[it->second].album_ids.end(), track.album) == artists[it->second].album_ids.end()) {
                artists[it->second].album_ids.push_back(track.album);
            }
        }
    }

    return artists;
}

std::vector<Playlist> SearchResultsPage::extract_playlists_from_tracks(const std::vector<Track>& tracks) {
    // Search results are cloud-only; playlists are a local-library concept.
    // Do not mix local playlists into cloud results (#23). Return empty so
    // the Playlists section shows no results for cloud searches.
    (void)tracks;
    return {};
}

std::vector<SearchResultsPage::GenreEntry> SearchResultsPage::extract_genres_from_tracks(const std::vector<Track>& tracks) {
    std::map<std::string, GenreEntry> genre_map;

    for (const auto& track : tracks) {
        std::string label = track.genre;
        trim_genre_label(label);
        if (label.empty()) continue;
        const std::string key = normalize_genre_key(label);
        auto& entry = genre_map[key];
        if (entry.name.empty()) entry.name = label;
        entry.track_count++;
        entry.track_ids.push_back(track.id);
        if (entry.artwork_path.empty()) entry.artwork_path = track.artwork_path;
        if (!track.album.empty()) {
            entry.albums.insert(track.album);
        }
    }

    std::vector<GenreEntry> genres;
    for (auto& [_, entry] : genre_map) {
        entry.album_count = entry.albums.size();
        genres.push_back(std::move(entry));
    }

    return genres;
}

// ============================================================================
// QUERY HIGHLIGHTING
// ============================================================================

std::string SearchResultsPage::highlight_query_in_text(const std::string& text) const {
    if (current_query_.empty() || text.empty()) return text;

    // Build a casefolded copy of the text together with a map from each folded
    // byte offset back to the original UTF-8 offset. Folding per character keeps
    // offsets valid even when casefolding changes a character's byte length
    // (e.g. "ß" -> "ss"), and avoids corrupting non-ASCII labels.
    std::string folded;
    std::vector<size_t> folded_to_orig;
    folded_to_orig.reserve(text.size() + 1);
    for (const char* p = text.c_str(); *p != '\0'; ) {
        const size_t orig_offset = static_cast<size_t>(p - text.c_str());
        const char* next = g_utf8_next_char(p);
        const std::string character(p, next);
        gchar* folded_char = g_utf8_casefold(character.c_str(), -1);
        if (folded_char) {
            for (size_t i = 0; folded_char[i] != '\0'; ++i) {
                folded_to_orig.push_back(orig_offset);
            }
            folded += folded_char;
            g_free(folded_char);
        }
        p = next;
    }
    folded_to_orig.push_back(text.size());

    gchar* folded_query = g_utf8_casefold(current_query_.c_str(), -1);
    if (!folded_query || *folded_query == '\0') {
        g_free(folded_query);
        return text;
    }
    const std::string needle(folded_query);
    g_free(folded_query);

    std::string result;
    size_t folded_pos = 0;
    size_t orig_cursor = 0;
    bool found = false;
    while (folded_pos < folded.size()) {
        const size_t hit = folded.find(needle, folded_pos);
        if (hit == std::string::npos) break;
        const size_t match_start = folded_to_orig[hit];
        if (hit + needle.size() >= folded_to_orig.size()) break;
        const size_t match_end = folded_to_orig[hit + needle.size()];
        if (match_end <= match_start) {
            folded_pos = hit + needle.size();
            continue;
        }
        if (match_start < orig_cursor) {
            folded_pos = hit + 1;
            continue;
        }
        found = true;
        gchar* before = g_markup_escape_text(
            text.substr(orig_cursor, match_start - orig_cursor).c_str(), -1);
        gchar* matched = g_markup_escape_text(
            text.substr(match_start, match_end - match_start).c_str(), -1);
        result += before;
        result += "<span weight=\"bold\">";
        result += matched;
        result += "</span>";
        g_free(before);
        g_free(matched);
        orig_cursor = match_end;
        folded_pos = hit + needle.size();
    }
    if (!found) return text;  // Let callers keep plain text when nothing matched.

    gchar* tail = g_markup_escape_text(text.substr(orig_cursor).c_str(), -1);
    result += tail;
    g_free(tail);
    return result;
}

// ============================================================================
// ENHANCED RESULTS PROCESSING
// ============================================================================

void SearchResultsPage::populate_result_cache(const std::vector<Track>& tracks) {
    songs_ = tracks;
    albums_ = extract_albums_from_tracks(tracks);
    artists_ = extract_artists_from_tracks(tracks);
    playlists_ = extract_playlists_from_tracks(tracks);
    genres_ = extract_genres_from_tracks(tracks);
}

std::vector<Track> SearchResultsPage::filtered_and_sorted_tracks() const {
    std::vector<Track> filtered;
    if (config_.source_filter == "cloud") {
        for (const auto& t : all_tracks_) {
            if (g_str_has_prefix(t.id.c_str(), "remote:")) filtered.push_back(t);
        }
    } else if (config_.source_filter == "local") {
        for (const auto& t : all_tracks_) {
            if (!g_str_has_prefix(t.id.c_str(), "remote:")) filtered.push_back(t);
        }
    } else {
        filtered = all_tracks_;
    }
    if (!config_.genre_filter.empty()) {
        const std::string key = normalize_genre_key(config_.genre_filter);
        std::vector<Track> genre_filtered;
        genre_filtered.reserve(filtered.size());
        for (const auto& t : filtered) {
            if (normalize_genre_key(t.genre) == key) {
                genre_filtered.push_back(t);
            }
        }
        filtered = std::move(genre_filtered);
    }
    sort_tracks_for_column(filtered, config_.sort_column,
                           config_.sort_ascending);
    return filtered;
}

void SearchResultsPage::apply_sectioned_results_enhanced(uint64_t generation, std::vector<Track>&& tracks) {
    if (generation != current_generation_) return;

    is_searching_ = false;
    active_search_cancel_flag_.reset();
    set_search_spinner(false);

    // Clear all sections
    for (auto& section : sections_) {
        clear_section(section.type);
    }

    if (tracks.empty()) {
        result_track_ids_.clear();
        all_tracks_.clear();
        top_results_.clear();
        genres_.clear();
        songs_.clear();
        rebuild_genre_filter(SearchSectionType::Songs);
        for (auto& section : sections_) {
            if (section.visible) {
                if (section.loading_skeleton) gtk_widget_set_visible(section.loading_skeleton, FALSE);
                gtk_widget_set_visible(section.empty_state, TRUE);
                gtk_widget_set_visible(section.container, FALSE);
            }
        }
        show_empty_state("No results found for \"" + current_query_ + "\"");
        update_scope_pill_counts();
        return;
    }

    // Keep the unfiltered result set; displayed tracks apply source, genre
    // and sort config through one shared path.
    all_tracks_ = tracks;
    std::vector<Track> displayed = filtered_and_sorted_tracks();

    // Store displayed track IDs in order for playback.
    result_track_ids_.clear();
    result_track_ids_.reserve(displayed.size());
    for (const auto& track : displayed) result_track_ids_.push_back(track.id);

    // Cache derived sections from the displayed set, but build the genre
    // picker from all_tracks_ so filtering does not hide other genres.
    populate_result_cache(displayed);
    rebuild_genre_filter(SearchSectionType::Songs);
    const auto& albums = albums_;
    const auto& artists = artists_;
    const auto& playlists = playlists_;
    const auto& genres = genres_;

    if (displayed.empty()) {
        top_results_.clear();
        for (auto& section : sections_) {
            if (section.visible) {
                if (section.loading_skeleton) gtk_widget_set_visible(section.loading_skeleton, FALSE);
                gtk_widget_set_visible(section.empty_state, TRUE);
                gtk_widget_set_visible(section.container, FALSE);
            }
        }
        show_empty_state("No results match the current filters");
        update_scope_pill_counts();
        update_header_expansion();
        return;
    }

    // Populate favourite album IDs so heart icons reflect local favourites.
    favourite_album_ids_.clear();
    if (library_service_) {
        auto fav_albums = library_service_->get_favourite_albums();
        for (const auto& fa : fav_albums) favourite_album_ids_.insert(fa.id);
    }

    // Top Results (first 5 tracks)
    const auto top_count = std::min<size_t>(5, displayed.size());
    top_results_.assign(displayed.begin(), displayed.begin() + static_cast<std::vector<Track>::difference_type>(top_count));

    // Render per section based on scope
    switch (config_.scope) {
        case SearchScope::All:
            render_songs_section(displayed);
            render_albums_section(displayed);
            render_artists_section(displayed);
            render_playlists_section(playlists);
            render_genres_section(genres);
            show_section(SearchSectionType::Songs); // combined "All" view: show songs first
            break;
        case SearchScope::Songs:
            render_songs_section(displayed);
            show_section(SearchSectionType::Songs);
            break;
        case SearchScope::Albums:
            render_albums_section(displayed);
            show_section(SearchSectionType::Albums);
            break;
        case SearchScope::Artists:
            render_artists_section(displayed);
            show_section(SearchSectionType::Artists);
            break;
        case SearchScope::Playlists:
            render_playlists_section(playlists);
            show_section(SearchSectionType::Playlists);
            break;
        case SearchScope::Genres:
            render_genres_section(genres);
            show_section(SearchSectionType::Genres);
            break;
    }

    // Update palette from top result
    update_palette_from_top_result(displayed);

    // Update scope pill counts
    update_scope_pill_counts();

    // Show the results stack (may be hidden by empty state).
    set_content(stack_.get());

    // Push history with scroll
    push_history(current_query_, config_.scope, 0.0);
    
    // Keep header expanded when there are results
    update_header_expansion();
}

// ============================================================================
// CONFIG PERSISTENCE (search.ini)
// ============================================================================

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
        else if (strcmp(scope, "playlists") == 0) config_.scope = SearchScope::Playlists;
        else if (strcmp(scope, "genres") == 0) config_.scope = SearchScope::Genres;
        else config_.scope = SearchScope::All;
        g_free(scope);
    }

    // Source filter
    if (gchar* filter = g_key_file_get_string(key_file, group, "source_filter", nullptr)) {
        config_.source_filter = filter;
        g_free(filter);
    }

    // Sort
    if (gchar* sort = g_key_file_get_string(key_file, group, "sort_column", nullptr)) {
        config_.sort_column = sort;
        g_free(sort);
    }
    if (g_key_file_has_key(key_file, group, "sort_ascending", nullptr)) {
        config_.sort_ascending = g_key_file_get_boolean(key_file, group, "sort_ascending", nullptr);
    }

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
        case SearchScope::Playlists: scope_str = "playlists"; break;
        case SearchScope::Genres: scope_str = "genres"; break;
    }
    g_key_file_set_string(key_file, group, "scope", scope_str);

    // Source filter
    g_key_file_set_string(key_file, group, "source_filter", config_.source_filter.c_str());

    // Sort
    g_key_file_set_string(key_file, group, "sort_column", config_.sort_column.c_str());
    g_key_file_set_boolean(key_file, group, "sort_ascending", config_.sort_ascending);

    // Genre filter
    g_key_file_set_string(key_file, group, "genre_filter", config_.genre_filter.c_str());

    // Cloud browse mode
    config_.cloud_browse_mode = cloud_browse_mode_;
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

// ============================================================================
// HISTORY NAVIGATION
// ============================================================================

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

    set_search_entry_text(entry.query);
    search(entry.query);
}

double SearchResultsPage::current_scroll_offset() const {
    // Get from MiddleLibrary's scrolled window
    if (main_window_) {
        MiddleLibrary* middle = main_window_->get_middle_library();
        if (middle) return middle->current_scroll();
    }
    return 0.0;
}

// ============================================================================
// GENRE FILTER POPOVER
// ============================================================================

void SearchResultsPage::setup_genre_filter_popover(SearchSectionType type) {
    // Reuse SongsPage genre filter logic: a menu button whose popover holds a
    // searchable list of genres with counts. Built from the current result set.
    (void)type;

    genre_button_ = gtk_menu_button_new();
    gtk_widget_add_css_class(genre_button_, "songs-genre-filter");
    gtk_widget_set_tooltip_text(genre_button_, _("Filter by genre"));
    gtk_accessible_update_property(GTK_ACCESSIBLE(genre_button_),
                                   GTK_ACCESSIBLE_PROPERTY_LABEL,
                                   _("Filter by genre"), -1);
    gtk_widget_set_halign(genre_button_, GTK_ALIGN_START);
    gtk_widget_set_size_request(genre_button_, 160, -1);
    gtk_widget_set_visible(genre_button_, TRUE);

    GtkWidget* button_content = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_visible(button_content, TRUE);
    genre_button_label_ = gtk_label_new(_("All Genres"));
    gtk_label_set_ellipsize(GTK_LABEL(genre_button_label_), PANGO_ELLIPSIZE_END);
    gtk_label_set_xalign(GTK_LABEL(genre_button_label_), 0.0);
    gtk_widget_set_hexpand(genre_button_label_, TRUE);
    gtk_widget_set_visible(genre_button_label_, TRUE);
    gtk_box_append(GTK_BOX(button_content), genre_button_label_);
    GtkWidget* arrow = gtk_image_new_from_icon_name("pan-down-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(arrow), 12);
    gtk_widget_set_visible(arrow, TRUE);
    gtk_box_append(GTK_BOX(button_content), arrow);
    gtk_menu_button_set_child(GTK_MENU_BUTTON(genre_button_), button_content);

    genre_popover_ = gtk_popover_new();
    gtk_widget_add_css_class(genre_popover_, "genre-picker-popover");
    GtkWidget* popover_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_margin_top(popover_box, 8);
    gtk_widget_set_margin_bottom(popover_box, 8);
    gtk_widget_set_margin_start(popover_box, 8);
    gtk_widget_set_margin_end(popover_box, 8);
    gtk_widget_set_visible(popover_box, TRUE);

    genre_search_ = gtk_search_entry_new();
    gtk_widget_add_css_class(genre_search_, "genre-picker-search");
    gtk_entry_set_placeholder_text(GTK_ENTRY(genre_search_), _("Search genres"));
    gtk_accessible_update_property(GTK_ACCESSIBLE(genre_search_),
                                   GTK_ACCESSIBLE_PROPERTY_LABEL,
                                   _("Search genres"), -1);
    gtk_widget_set_visible(genre_search_, TRUE);
    g_signal_connect(genre_search_, "search-changed",
                     G_CALLBACK(on_genre_search_changed), this);
    gtk_box_append(GTK_BOX(popover_box), genre_search_);

    GtkWidget* genre_scroller = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(genre_scroller),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_propagate_natural_height(
        GTK_SCROLLED_WINDOW(genre_scroller), TRUE);
    gtk_scrolled_window_set_min_content_height(
        GTK_SCROLLED_WINDOW(genre_scroller), 120);
    gtk_scrolled_window_set_max_content_height(
        GTK_SCROLLED_WINDOW(genre_scroller), 320);
    gtk_widget_set_visible(genre_scroller, TRUE);

    genre_list_ = gtk_list_box_new();
    gtk_widget_add_css_class(genre_list_, "genre-picker-list");
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(genre_list_),
                                    GTK_SELECTION_NONE);
    gtk_widget_set_visible(genre_list_, TRUE);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(genre_scroller),
                                  genre_list_);
    gtk_box_append(GTK_BOX(popover_box), genre_scroller);

    gtk_popover_set_child(GTK_POPOVER(genre_popover_), popover_box);
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(genre_button_), genre_popover_);
    g_signal_connect(genre_popover_, "show",
                     G_CALLBACK(on_genre_popover_shown), this);

    GtkWidget* clear_button =
        gtk_button_new_from_icon_name("window-close-symbolic");
    gtk_button_set_has_frame(GTK_BUTTON(clear_button), FALSE);
    gtk_widget_add_css_class(clear_button, "songs-filter-clear");
    if (GtkWidget* icon = gtk_button_get_child(GTK_BUTTON(clear_button))) {
        gtk_image_set_pixel_size(GTK_IMAGE(icon), 14);
    }
    gtk_widget_set_tooltip_text(clear_button, _("Clear genre filter"));
    gtk_accessible_update_property(GTK_ACCESSIBLE(clear_button),
                                   GTK_ACCESSIBLE_PROPERTY_LABEL,
                                   _("Clear genre filter"), -1);
    gtk_widget_set_valign(clear_button, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(clear_button, FALSE);
    g_signal_connect(clear_button, "clicked",
                     G_CALLBACK(on_genre_clear_clicked), this);
    genre_clear_button_ = clear_button;

    GtkWidget* count_label = gtk_label_new("");
    gtk_widget_add_css_class(count_label, "songs-filter-count");
    gtk_label_set_ellipsize(GTK_LABEL(count_label), PANGO_ELLIPSIZE_END);
    gtk_widget_set_valign(count_label, GTK_ALIGN_CENTER);
    gtk_widget_set_margin_start(count_label, 10);
    gtk_widget_set_hexpand(count_label, FALSE);
    gtk_widget_set_visible(count_label, TRUE);
    genre_count_label_ = count_label;

    // Append the genre filter row after the filter chips in the sticky header.
    GtkWidget* genre_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_add_css_class(genre_row, "search-genre-filter-row");
    gtk_widget_set_margin_start(genre_row, 24);
    gtk_widget_set_margin_end(genre_row, 24);
    gtk_widget_set_margin_bottom(genre_row, 8);
    gtk_widget_set_hexpand(genre_row, TRUE);
    gtk_widget_set_visible(genre_row, TRUE);
    gtk_box_append(GTK_BOX(genre_row), genre_button_);
    gtk_box_append(GTK_BOX(genre_row), clear_button);
    gtk_box_append(GTK_BOX(genre_row), count_label);

    if (filter_chips_box_) {
        GtkWidget* parent = gtk_widget_get_parent(filter_chips_box_.get());
        if (parent && GTK_IS_BOX(parent)) {
            gtk_box_insert_child_after(GTK_BOX(parent), genre_row,
                                       filter_chips_box_.get());
        }
    } else if (sticky_header_) {
        gtk_box_append(GTK_BOX(sticky_header_.get()), genre_row);
    }

    rebuild_genre_filter(SearchSectionType::Songs);
}

void SearchResultsPage::rebuild_genre_filter(SearchSectionType type) {
    // Build the genre list from the full result set, never from the already
    // filtered subset, so the picker keeps every genre selectable.
    // Merge case/whitespace variants so one picker entry covers them all.
    if (!genre_list_) return;

    const auto genre_source = all_tracks_.empty()
        ? genres_ : extract_genres_from_tracks(all_tracks_);
    std::map<std::string, std::pair<std::string, int>> merged;
    genre_total_tracks_ = 0;
    for (const auto& ge : genre_source) {
        std::string label = ge.name;
        trim_genre_label(label);
        if (label.empty()) continue;
        auto& entry = merged[normalize_genre_key(label)];
        if (entry.first.empty()) entry.first = label;
        entry.second += static_cast<int>(ge.track_count);
        genre_total_tracks_ += static_cast<int>(ge.track_count);
    }

    safe_list_box_remove_all(GTK_LIST_BOX(genre_list_));
    safe_list_box_append(GTK_LIST_BOX(genre_list_),
                         make_genre_row("", _("All Genres"), genre_total_tracks_));
    bool filter_present = config_.genre_filter.empty() ||
        merged.count(normalize_genre_key(config_.genre_filter)) > 0;
    for (const auto& [key, entry] : merged) {
        (void)key;
        safe_list_box_append(GTK_LIST_BOX(genre_list_),
                             make_genre_row(entry.first, entry.first,
                                            entry.second));
    }
    // Keep a programmatically-set filter selectable even when absent from
    // the current result snapshot.
    if (!filter_present) {
        safe_list_box_append(GTK_LIST_BOX(genre_list_),
                             make_genre_row(config_.genre_filter, config_.genre_filter, 0));
    }
    refresh_genre_rows();
    apply_genre_search();
    update_filter_controls();
}

void SearchResultsPage::refresh_genre_rows() {
    if (!genre_list_) return;
    const std::string active = normalize_genre_key(config_.genre_filter);
    for (GtkWidget* child = gtk_widget_get_first_child(genre_list_); child;
         child = gtk_widget_get_next_sibling(child)) {
        GtkWidget* row = GTK_IS_LIST_BOX_ROW(child)
            ? gtk_list_box_row_get_child(GTK_LIST_BOX_ROW(child))
            : child;
        if (!row) continue;
        const char* value = static_cast<const char*>(
            g_object_get_data(G_OBJECT(row), "genre-value"));
        GtkWidget* check = static_cast<GtkWidget*>(
            g_object_get_data(G_OBJECT(row), "genre-check"));
        if (!check) continue;
        const std::string key = normalize_genre_key(value ? value : "");
        gtk_widget_set_visible(check,
                               key == active ? TRUE : FALSE);
    }
}

void SearchResultsPage::apply_genre_search() {
    if (!genre_list_ || !genre_search_) return;
    const char* text = gtk_editable_get_text(GTK_EDITABLE(genre_search_));
    const std::string query = normalize_genre_key(text ? text : "");
    for (GtkWidget* child = gtk_widget_get_first_child(genre_list_); child;
         child = gtk_widget_get_next_sibling(child)) {
        GtkWidget* row = GTK_IS_LIST_BOX_ROW(child)
            ? gtk_list_box_row_get_child(GTK_LIST_BOX_ROW(child))
            : child;
        if (!row) continue;
        const char* value = static_cast<const char*>(
            g_object_get_data(G_OBJECT(row), "genre-value"));
        const char* key = static_cast<const char*>(
            g_object_get_data(G_OBJECT(row), "genre-search-key"));
        const bool visible = !value || !*value || query.empty() ||
            (key && std::string(key).find(query) != std::string::npos);
        gtk_widget_set_visible(child, visible ? TRUE : FALSE);
    }
}

GtkWidget* SearchResultsPage::make_genre_row(const std::string& value,
                                             const std::string& label, int count) {
    GtkWidget* row = gtk_button_new();
    gtk_button_set_has_frame(GTK_BUTTON(row), FALSE);
    gtk_widget_add_css_class(row, "genre-picker-row");
    gtk_widget_set_hexpand(row, TRUE);
    gtk_widget_set_visible(row, TRUE);
    g_object_set_data_full(G_OBJECT(row), "genre-value",
                           g_strdup(value.c_str()), g_free);
    g_object_set_data_full(G_OBJECT(row), "genre-search-key",
                           g_strdup(normalize_genre_key(label).c_str()), g_free);
    g_signal_connect(row, "clicked", G_CALLBACK(on_genre_row_clicked), this);

    GtkWidget* content = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_visible(content, TRUE);

    GtkWidget* check = gtk_image_new_from_icon_name("object-select-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(check), 12);
    gtk_widget_set_visible(check, FALSE);
    g_object_set_data(G_OBJECT(row), "genre-check", check);
    gtk_box_append(GTK_BOX(content), check);

    GtkWidget* name = gtk_label_new(label.c_str());
    gtk_widget_add_css_class(name, "genre-picker-name");
    gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_END);
    gtk_label_set_xalign(GTK_LABEL(name), 0.0);
    gtk_widget_set_hexpand(name, TRUE);
    gtk_widget_set_visible(name, TRUE);
    gtk_box_append(GTK_BOX(content), name);

    GtkWidget* count_label = gtk_label_new(std::to_string(count).c_str());
    gtk_widget_add_css_class(count_label, "genre-picker-count");
    gtk_widget_set_visible(count_label, TRUE);
    gtk_box_append(GTK_BOX(content), count_label);

    gtk_button_set_child(GTK_BUTTON(row), content);
    return row;
}

void SearchResultsPage::set_genre_filter(const std::string& genre) {
    config_.genre_filter = genre;
    save_search_config();
    update_filter_controls();
    // Re-render existing results with the new genre filter (no remote fetch).
    if (!current_query_.empty() || cloud_browse_mode_) {
        re_render_with_scope();
    }
}

void SearchResultsPage::update_filter_controls() {
    if (genre_clear_button_) {
        gtk_widget_set_visible(genre_clear_button_,
                               config_.genre_filter.empty() ? FALSE : TRUE);
    }
    if (genre_button_) {
        std::string tip;
        if (config_.genre_filter.empty()) {
            tip = _("Filter by genre");
        } else {
            char tip_buf[256];
            std::snprintf(tip_buf, sizeof(tip_buf),
                          _("Genre: %s (clear to reset)"),
                          config_.genre_filter.c_str());
            tip = tip_buf;
        }
        gtk_widget_set_tooltip_text(genre_button_, tip.c_str());
    }
    if (genre_button_label_) {
        gtk_label_set_text(GTK_LABEL(genre_button_label_),
                           config_.genre_filter.empty() ? _("All Genres")
                                                        : config_.genre_filter.c_str());
    }
    refresh_genre_rows();
    if (!genre_count_label_) return;
    std::string text;
    if (genre_total_tracks_ == 0) {
        text = _("No songs");
    } else {
        char count_buf[64];
        std::snprintf(count_buf, sizeof(count_buf),
                      P_("%zu song", "%zu songs", genre_total_tracks_),
                      static_cast<size_t>(genre_total_tracks_));
        text = config_.genre_filter.empty()
            ? std::string(count_buf)
            : config_.genre_filter + " · " + count_buf;
    }
    gtk_label_set_text(GTK_LABEL(genre_count_label_), text.c_str());
}

void SearchResultsPage::on_genre_row_clicked(GtkButton* button, gpointer user_data) {
    auto* self = static_cast<SearchResultsPage*>(user_data);
    if (!self) return;
    const char* value = static_cast<const char*>(
        g_object_get_data(G_OBJECT(button), "genre-value"));
    self->set_genre_filter(value ? value : "");
    if (self->genre_popover_) {
        gtk_popover_popdown(GTK_POPOVER(self->genre_popover_));
    }
}

void SearchResultsPage::on_genre_search_changed(GtkSearchEntry* /*entry*/,
                                                gpointer user_data) {
    auto* self = static_cast<SearchResultsPage*>(user_data);
    if (self) self->apply_genre_search();
}

void SearchResultsPage::on_genre_popover_shown(GtkWidget* /*widget*/,
                                               gpointer user_data) {
    auto* self = static_cast<SearchResultsPage*>(user_data);
    if (self && self->genre_search_) {
        gtk_widget_grab_focus(self->genre_search_);
    }
}

void SearchResultsPage::on_genre_clear_clicked(GtkButton* /*button*/,
                                               gpointer user_data) {
    auto* self = static_cast<SearchResultsPage*>(user_data);
    if (self) self->set_genre_filter("");
}

// ============================================================================
// SORT MENU (adopted from AlbumsPage/ArtistsPage)
// ============================================================================

void SearchResultsPage::setup_sort_menu() {
    sort_action_group_ = g_simple_action_group_new();

    struct SortEntry {
        const char* name;
        const char* label;
    };
    const SortEntry entries[] = {
        {"title", "Title"},
        {"artist", "Artist"},
        {"year", "Year"},
        {"recent", "Recently Added"},
    };

    GMenu* menu = g_menu_new();
    for (const auto& entry : entries) {
        GSimpleAction* action = g_simple_action_new_stateful(
            entry.name, nullptr, g_variant_new_boolean(FALSE));
        g_signal_connect(action, "activate", G_CALLBACK(on_sort_action), this);
        g_action_map_add_action(G_ACTION_MAP(sort_action_group_),
                                G_ACTION(action));
        g_object_unref(action);

        const std::string action_name = std::string("search-sort.") + entry.name;
        g_menu_append(menu, entry.label, action_name.c_str());
    }

    sort_button_ = gtk_menu_button_new();
    gtk_widget_add_css_class(sort_button_, "search-sort-button");
    gtk_widget_set_tooltip_text(sort_button_, _("Sort"));
    gtk_accessible_update_property(GTK_ACCESSIBLE(sort_button_),
                                   GTK_ACCESSIBLE_PROPERTY_LABEL,
                                   _("Sort"), -1);
    gtk_widget_set_halign(sort_button_, GTK_ALIGN_END);
    gtk_widget_set_hexpand(sort_button_, FALSE);
    gtk_widget_set_visible(sort_button_, TRUE);

    GtkWidget* button_content = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_visible(button_content, TRUE);
    GtkWidget* sort_label = gtk_label_new(_("Sort"));
    gtk_widget_add_css_class(sort_label, "search-sort-label");
    gtk_widget_set_halign(sort_label, GTK_ALIGN_END);
    gtk_widget_set_visible(sort_label, TRUE);
    gtk_box_append(GTK_BOX(button_content), sort_label);
    GtkWidget* arrow = gtk_image_new_from_icon_name("pan-down-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(arrow), 12);
    gtk_widget_set_visible(arrow, TRUE);
    gtk_box_append(GTK_BOX(button_content), arrow);
    gtk_menu_button_set_child(GTK_MENU_BUTTON(sort_button_), button_content);

    gtk_widget_insert_action_group(sort_button_, "search-sort",
                                   G_ACTION_GROUP(sort_action_group_));
    gtk_menu_button_set_menu_model(GTK_MENU_BUTTON(sort_button_),
                                   G_MENU_MODEL(menu));
    g_object_unref(menu);

    update_sort_action_states();

    // Append the sort button to the genre filter row area (after filter chips).
    if (filter_chips_box_) {
        GtkWidget* parent = gtk_widget_get_parent(filter_chips_box_.get());
        if (parent && GTK_IS_BOX(parent)) {
            gtk_box_insert_child_after(GTK_BOX(parent), sort_button_,
                                       filter_chips_box_.get());
        }
    } else if (sticky_header_) {
        gtk_box_append(GTK_BOX(sticky_header_.get()), sort_button_);
    }
}

void SearchResultsPage::update_sort_action_states() {
    if (!sort_action_group_) return;
    const char* actions[] = {"title", "artist", "year", "recent"};
    const char* columns[] = {"title", "artist", "year", "date_added"};
    for (size_t i = 0; i < G_N_ELEMENTS(actions); ++i) {
        GSimpleAction* action = G_SIMPLE_ACTION(g_action_map_lookup_action(
            G_ACTION_MAP(sort_action_group_), actions[i]));
        if (action) {
            g_simple_action_set_state(action,
                                      g_variant_new_boolean(
                                          config_.sort_column == columns[i]));
        }
    }
    if (sort_button_) {
        GtkWidget* child = gtk_menu_button_get_child(GTK_MENU_BUTTON(sort_button_));
        // Find the label child and update text
        if (child && GTK_IS_BOX(child)) {
            GtkWidget* first = gtk_widget_get_first_child(child);
            if (first && GTK_IS_LABEL(first)) {
                std::string label = _("Sort");
                if (config_.sort_column == "artist") label = _("Artist");
                else if (config_.sort_column == "year") label = _("Year");
                else if (config_.sort_column == "date_added") label = _("Recently Added");
                else label = _("Title");
                gtk_label_set_text(GTK_LABEL(first), label.c_str());
            }
        }
    }
}

void SearchResultsPage::set_sort_column(const std::string& column, bool ascending) {
    if (config_.sort_column == column && config_.sort_ascending == ascending) return;
    config_.sort_column = column;
    config_.sort_ascending = ascending;
    save_search_config();
    update_sort_action_states();
    re_render_with_scope();
}

void SearchResultsPage::on_sort_action(GSimpleAction* action, GVariant*,
                                       gpointer user_data) {
    auto* self = static_cast<SearchResultsPage*>(user_data);
    if (!self) return;
    const char* name = g_action_get_name(G_ACTION(action));
    std::string column = name ? name : "title";
    // Map action names to config sort_column values
    if (column == "recent") column = "date_added";
    // Toggle ascending if same column clicked again
    bool ascending = !(self->config_.sort_column == column &&
                       self->config_.sort_ascending);
    if (self->config_.sort_column != column) ascending = true;
    self->set_sort_column(column, ascending);
}

TrackRowOptions SearchResultsPage::make_track_row_options() const {
    TrackRowOptions options;
    options.show_track_number = true;
    options.show_album = config_.col_album;
    options.show_duration = config_.col_duration;
    options.show_favourite = config_.col_favourite;
    options.show_year = config_.col_year;
    options.show_genre = config_.col_genre;
    options.show_date_added = config_.col_date_added;
    options.show_play_count = config_.col_play_count;
    return options;
}

void SearchResultsPage::on_track_column_sort(const char* field) {
    if (!field) return;
    if (config_.sort_column == field) {
        config_.sort_ascending = !config_.sort_ascending;
    } else {
        config_.sort_column = field;
        config_.sort_ascending = true;
    }
    save_search_config();
    update_sort_action_states();
    if (current_query_.empty()) {
        update_sort_indicators(browse_tracks_header_);
        update_sort_indicators(browse_all_music_header_);
        show_browse_mode(browse_mode_);
    } else {
        re_render_with_scope();
    }
}

void SearchResultsPage::on_track_column_sort_clicked(GtkButton* button,
                                                     gpointer user_data) {
    auto* self = static_cast<SearchResultsPage*>(user_data);
    if (!self || !button) return;
    const char* field = static_cast<const char*>(
        g_object_get_data(G_OBJECT(button), "sort-field"));
    self->on_track_column_sort(field);
}

void SearchResultsPage::setup_track_columns_header(SearchSectionType type) {
    if (type != SearchSectionType::Songs) return;
    SectionData& section = sections_[static_cast<int>(type)];
    if (!section.header) return;

    // Remove any prior columns row so re-renders don't duplicate it.
    GtkWidget* prior = nullptr;
    for (GtkWidget* c = gtk_widget_get_first_child(section.header); c;
         c = gtk_widget_get_next_sibling(c)) {
        GtkStyleContext* ctx = gtk_widget_get_style_context(c);
        if (ctx && gtk_style_context_has_class(ctx, "search-columns-row")) {
            prior = c;
            break;
        }
    }
    if (prior) gtk_box_remove(GTK_BOX(section.header), prior);

    gtk_box_append(GTK_BOX(section.header),
                   build_track_columns_header(make_track_row_options()));
}

// ============================================================================
// ARTWORK TINT FROM TOP RESULT
// ============================================================================

void SearchResultsPage::update_palette_from_top_result(const std::vector<Track>& tracks) {
    if (tracks.empty()) return;

    const Track& top_track = tracks[0];
    if (!top_track.artwork_path.empty()) {
        palette_artwork_path_ = top_track.artwork_path;
        if (main_window_) {
            if (auto* theme = main_window_->get_theme_manager()) {
                theme->set_artwork_tint_from_path(top_track.artwork_path);
            }
        }
    }
}

// ============================================================================
// SEARCH LOGIC
// ============================================================================

void SearchResultsPage::search(const std::string& query) {
    const uint64_t generation = ++current_generation_;
    current_query_ = query;
    cloud_browse_mode_ = false;  // Explicit search clears cloud browse mode

    // This call is authoritative: cancel any pending debounced search.
    cancel_debounce();

    // Sync the search entry with the query being executed without feeding
    // "search-changed" back into the debounce loop.
    set_search_entry_text(query);

    if (query.empty()) {
        show_browse();
        return;
    }

    if (query_label_) {
        gtk_label_set_text(GTK_LABEL(query_label_.get()),
                           ("Results for \"" + query + "\"").c_str());
    }

    // The search page is cloud-specific: query the remote library catalogue
    // backed by the HF S3 bucket instead of the local library.
    if (!backend_controller_) {
        show_cloud_empty_state("Cloud library not configured");
        return;
    }
    auto* remote_service = backend_controller_->get_remote_service();
    if (!remote_service) {
        show_cloud_empty_state("Cloud library not available (remote service not initialized)");
        return;
    }
    if (!remote_service->enabled()) {
        show_cloud_empty_state("Cloud library is disabled in settings");
        return;
    }
    if (!remote_service->catalogue() || !remote_service->catalogue()->has_snapshot()) {
        show_cloud_empty_state("Cloud catalogue not synced yet (check remote settings/refresh)");
        return;
    }

    // The remote query is now in flight: show the spinner and keep the header
    // expanded so the user sees a loading affordance while results arrive.
    is_searching_ = true;
    set_search_spinner(true);
    update_header_expansion();

    // Show loading skeletons only for the active section (not all sections).
    // Only one stack page is visible at a time; showing skeletons everywhere
    // (Finding #25) causes misleading loading indicators for off-screen sections.
    for (auto& section : sections_) {
        bool is_active_section = false;
        switch (config_.scope) {
            case SearchScope::All:    is_active_section = (section.type == SearchSectionType::Songs); break;
            case SearchScope::Songs:  is_active_section = (section.type == SearchSectionType::Songs); break;
            case SearchScope::Albums: is_active_section = (section.type == SearchSectionType::Albums); break;
            case SearchScope::Artists: is_active_section = (section.type == SearchSectionType::Artists); break;
            case SearchScope::Playlists: is_active_section = (section.type == SearchSectionType::Playlists); break;
            case SearchScope::Genres: is_active_section = (section.type == SearchSectionType::Genres); break;
        }
        if (!is_active_section) continue;
        if (section.loading_skeleton) {
            gtk_widget_set_visible(section.loading_skeleton, TRUE);
        }
        if (section.container) {
            gtk_widget_set_visible(section.container, FALSE);
        }
        if (section.empty_state) {
            gtk_widget_set_visible(section.empty_state, FALSE);
        }
    }

    // Cancel any in-flight search so stale results never overwrite newer ones.
    cancel_active_search();

    auto cancel_flag = std::make_shared<std::atomic<bool>>(false);
    active_search_cancel_flag_ = cancel_flag;
    CancellationToken cancel_token(cancel_flag);

    std::shared_ptr<std::atomic<bool>> alive = alive_;
    SearchResultsPage* self = this;

    std::thread([remote_service, alive, self, generation, query, cancel_token]() {
        std::vector<Track> tracks;
        {
            std::lock_guard<std::mutex> lock(g_search_mutex);
            if (!alive || !*alive) return;  // Page/service torn down
            if (cancel_token.cancelled()) return;
            tracks = remote_service->search_tracks(query, 50, 0, cancel_token);
        }

        auto* payload = new SearchResultPayload{
            alive, self, generation, std::move(tracks)};
        g_idle_add_full(
            G_PRIORITY_DEFAULT_IDLE,
            [](gpointer data) -> gboolean {
                auto* p = static_cast<SearchResultPayload*>(data);
                if (p->alive && *p->alive && p->page) {
                    p->page->apply_sectioned_results_enhanced(
                        p->generation, std::move(p->tracks));
                }
                return G_SOURCE_REMOVE;
            },
            payload, free_search_result);
    }).detach();
}

gboolean SearchResultsPage::on_debounce_timeout(gpointer data) {
    auto* self = static_cast<SearchResultsPage*>(data);
    self->debounce_source_id_ = 0;
    if (self->alive_ && *self->alive_ && !self->pending_query_.empty()) {
        self->search(self->pending_query_);
    }
    return G_SOURCE_REMOVE;
}

void SearchResultsPage::cancel_debounce() {
    if (debounce_source_id_ != 0) {
        g_source_remove(debounce_source_id_);
        debounce_source_id_ = 0;
    }
}

void SearchResultsPage::cancel_active_search() {
    if (active_search_cancel_flag_) {
        active_search_cancel_flag_->store(true, std::memory_order_release);
        active_search_cancel_flag_.reset();
    }
}

// ============================================================================
// CLOUD LIBRARY BROWSING
// ============================================================================

void SearchResultsPage::load_cloud_library() {
    if (!backend_controller_) {
        show_cloud_empty_state("Cloud library not configured");
        return;
    }

    auto* remote_service = backend_controller_->get_remote_service();
    if (!remote_service) {
        show_cloud_empty_state("Cloud library not available (remote service not initialized)");
        return;
    }
    if (!remote_service->enabled()) {
        show_cloud_empty_state("Cloud library is disabled in settings");
        return;
    }
    if (!remote_service->catalogue() || !remote_service->catalogue()->has_snapshot()) {
        show_cloud_empty_state("Cloud catalogue not synced yet (check remote settings/refresh)");
        return;
    }

    // Show loading state immediately (non-blocking).
    for (auto& section : sections_) {
        if (section.visible && section.loading_skeleton) {
            gtk_widget_set_visible(section.loading_skeleton, TRUE);
        }
        if (section.visible && section.container) {
            gtk_widget_set_visible(section.container, FALSE);
        }
        if (section.visible && section.empty_state) {
            gtk_widget_set_visible(section.empty_state, FALSE);
        }
    }

    if (query_label_) {
        gtk_label_set_text(GTK_LABEL(query_label_.get()), "Cloud Library");
    }

    std::shared_ptr<std::atomic<bool>> alive = alive_;
    const uint64_t generation = ++current_generation_;
    const uint64_t job = ++cloud_job_;
    current_query_.clear();
    cloud_browse_mode_ = true;
    update_header_expansion();

    // Cancel the previous cloud query before joining so the UI never blocks on
    // a stale 500-track fetch.
    if (cloud_cancel_flag_) cloud_cancel_flag_->store(true, std::memory_order_release);
    auto cancel_flag = std::make_shared<std::atomic<bool>>(false);
    cloud_cancel_flag_ = cancel_flag;
    CancellationToken cancel_token(cancel_flag);

    // Join any previous finished worker; then start new owned worker (never detached).
    {
        std::lock_guard<std::mutex> lock(cloud_worker_mutex_);
        if (cloud_worker_.joinable()) cloud_worker_.join();
        cloud_worker_ = std::thread([this, remote_service, alive, generation, job, cancel_token]() {
            std::vector<Track> tracks;
            {
                std::lock_guard<std::mutex> slock(g_search_mutex);
                if (!alive || !*alive || job != cloud_job_.load()) return;
                // One bounded page; MUST stay local-only (prefetch_art=false).
                tracks = remote_service->get_all_remote_tracks(50, false, cancel_token, 0);
            }
            auto* payload = new SearchResultPayload{alive, this, generation, std::move(tracks)};
            g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, [](gpointer data) -> gboolean {
                auto* p = static_cast<SearchResultPayload*>(data);
                if (p->alive && *p->alive && p->page)
                    p->page->apply_cloud_library_results(p->generation, std::move(p->tracks));
                return G_SOURCE_REMOVE;
            }, payload, free_search_result);
        });
    }
}

void SearchResultsPage::apply_cloud_library_results(uint64_t generation,
                                                    std::vector<Track>&& tracks) {
    if (generation != current_generation_) return;  // Stale result

    if (tracks.empty()) {
        show_cloud_empty_state("No tracks in cloud library");
        return;
    }

    // Render through the same path as local search (extracts albums/artists/genres).
    apply_sectioned_results_enhanced(generation, std::move(tracks));
    cancel_active_search();
    set_search_spinner(false);
    is_searching_ = false;
    update_header_expansion();
}

// ============================================================================
// SCOPE HANDLING
// ============================================================================

SearchResultsPage::SearchSectionType SearchResultsPage::SearchScopeToSection(SearchResultsPage::SearchScope scope) {
    switch (scope) {
        case SearchResultsPage::SearchScope::Songs:    return SearchResultsPage::SearchSectionType::Songs;
        case SearchResultsPage::SearchScope::Albums:   return SearchResultsPage::SearchSectionType::Albums;
        case SearchResultsPage::SearchScope::Artists:  return SearchResultsPage::SearchSectionType::Artists;
        case SearchResultsPage::SearchScope::Playlists: return SearchResultsPage::SearchSectionType::Playlists;
        case SearchResultsPage::SearchScope::Genres:   return SearchResultsPage::SearchSectionType::Genres;
        case SearchResultsPage::SearchScope::All:
        default:                                       return SearchResultsPage::SearchSectionType::Songs;
    }
}

void SearchResultsPage::set_scope(SearchScope scope) {
    scope_ = scope;
    config_.scope = scope;
    save_search_config();
    update_scope_pill_counts();
    // Local re-render: re-render already-fetched results for the new scope.
    // No remote search is re-run (fixes #14: scope switch resets scroll + re-fetches).
    re_render_with_scope();
}

void SearchResultsPage::re_render_with_scope() {
    // Clear all sections first
    for (auto& section : sections_) {
        clear_section(section.type);
    }

    // Build the displayed track list from the unfiltered master result set
    // using the shared source/genre/sort pipeline.
    std::vector<Track> filtered_tracks = filtered_and_sorted_tracks();
    populate_result_cache(filtered_tracks);
    rebuild_genre_filter(SearchSectionType::Songs);
    result_track_ids_.clear();
    result_track_ids_.reserve(filtered_tracks.size());
    for (const auto& t : filtered_tracks) result_track_ids_.push_back(t.id);

    if (filtered_tracks.empty()) {
        for (auto& section : sections_) {
            if (section.visible) {
                if (section.loading_skeleton) gtk_widget_set_visible(section.loading_skeleton, FALSE);
                gtk_widget_set_visible(section.empty_state, TRUE);
                gtk_widget_set_visible(section.container, FALSE);
            }
        }
        show_empty_state("No results found for \"" + current_query_ + "\"");
        update_scope_pill_counts();
        return;
    }

    const auto& albums = albums_;
    const auto& artists = artists_;
    const auto& playlists = playlists_;
    const auto& genres = genres_;

    // Render per section based on scope
    switch (config_.scope) {
        case SearchScope::All:
            render_songs_section(filtered_tracks);
            render_albums_section(filtered_tracks);
            render_artists_section(filtered_tracks);
            render_playlists_section(playlists);
            render_genres_section(genres);
            show_section(SearchSectionType::Songs);
            break;
        case SearchScope::Songs:
            render_songs_section(filtered_tracks);
            show_section(SearchSectionType::Songs);
            break;
        case SearchScope::Albums:
            render_albums_section(filtered_tracks);
            show_section(SearchSectionType::Albums);
            break;
        case SearchScope::Artists:
            render_artists_section(filtered_tracks);
            show_section(SearchSectionType::Artists);
            break;
        case SearchScope::Playlists:
            render_playlists_section(playlists);
            show_section(SearchSectionType::Playlists);
            break;
        case SearchScope::Genres:
            render_genres_section(genres);
            show_section(SearchSectionType::Genres);
            break;
    }

    // Update scope pill counts
    update_scope_pill_counts();

    // Show the results stack
    set_content(stack_.get());

    // Keep header expanded when there are results
    update_header_expansion();
}

void SearchResultsPage::update_scope_buttons() {
    // Update scope pills active state
    update_scope_pill_counts();
}

// ============================================================================
// PLAYBACK CALLBACKS
// ============================================================================

void SearchResultsPage::on_track_played(const Track& track, size_t /*index*/) {
    if (result_track_ids_.empty()) return;
    if (auto* backend = main_window_->get_backend()) {
        if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
            // Locate the track's position in result_track_ids_ by ID so the
            // correct track plays even if get_tracks_by_ids reordered them (#28).
            size_t start = 0;
            auto it = std::find(result_track_ids_.begin(), result_track_ids_.end(), track.id);
            if (it != result_track_ids_.end())
                start = static_cast<size_t>(it - result_track_ids_.begin());
            player->play_tracks(result_track_ids_, start);
        }
    }
}

void SearchResultsPage::on_track_liked(const Track& track, bool liked) {
    if (library_service_) {
        library_service_->toggle_like(track.id);
    }
}

void SearchResultsPage::on_album_played(const Album& album) {
    if (auto* backend = main_window_->get_backend()) {
        if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
            player->play_tracks(album.track_ids, 0);
        }
    }
}

void SearchResultsPage::on_album_play_toggled(const Album& album) {
    if (!main_window_) return;
    auto* player = dynamic_cast<IPlayerService*>(main_window_->get_backend());
    if (!player) return;

    const Track current = player->get_current_track();
    bool same_album = std::find(album.track_ids.begin(), album.track_ids.end(), current.id) != album.track_ids.end();
    if (same_album) {
        player->toggle_play_pause();
    } else {
        on_album_played(album);
    }
}

void SearchResultsPage::on_album_clicked(const Album& album) {
    // Show the album's tracks inline on the search page instead of
    // navigating away to AlbumDetailPage. A Back button returns to results.
    show_album_tracks(album);
}

// ============================================================================
// UPLOAD TO CLOUD
// ============================================================================

namespace {
std::filesystem::path extension_dir_path() {
    if (const char* env = g_getenv("MUSIC_EXTENSION_DIR"); env && *env)
        return std::filesystem::path(env);

    // Preferred: user config location (portable, no source-tree assumption)
    const char* cfg = g_get_user_config_dir();
    std::filesystem::path base = cfg && *cfg ? cfg : g_get_home_dir();
    std::filesystem::path preferred = base / "lollypop-cpp" / "extension";
    if (std::filesystem::exists(preferred / "scripts" / "push_media_check.py"))
        return preferred;

    // Optional: alongside the running binary for packaged/dev builds
    gchar* exe = g_file_read_link("/proc/self/exe", nullptr);
    if (exe) {
        std::filesystem::path near = std::filesystem::path(exe).parent_path() / "../share/lollypop-cpp/extension";
        g_free(exe);
        std::error_code ec;
        near = std::filesystem::weakly_canonical(near, ec);
        if (!ec && std::filesystem::exists(near / "scripts" / "push_media_check.py"))
            return near;
    }
    return preferred; // deterministic; UI can show actionable "missing extension" error
}

std::string extension_dir() { return extension_dir_path().string(); }

std::string venv_python() {
    return extension_dir() + "/.venv/bin/python";
}

std::string upload_python() {
    std::string python = venv_python();
    return g_file_test(python.c_str(), G_FILE_TEST_EXISTS) ? python : "python3";
}

std::string push_media_check_script() {
    return extension_dir() + "/scripts/push_media_check.py";
}
} // namespace

void SearchResultsPage::on_upload_clicked() {
    if (upload_dialog_) {
        gtk_window_present(GTK_WINDOW(upload_dialog_));
        return;
    }

    GtkWindow* parent_window = main_window_ ? GTK_WINDOW(main_window_->get_window()) : nullptr;
    upload_dialog_ = gtk_dialog_new_with_buttons(
        "Upload to Cloud Library",
        parent_window,
        parent_window ? static_cast<GtkDialogFlags>(
                            GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT)
                      : GTK_DIALOG_MODAL,
        "_Close", GTK_RESPONSE_CLOSE,
        nullptr);
    gtk_window_set_default_size(GTK_WINDOW(upload_dialog_), 600, 500);
    g_signal_connect(upload_dialog_, "destroy",
                     G_CALLBACK(+[](GtkWidget*, gpointer user_data) {
                         auto* self = static_cast<SearchResultsPage*>(user_data);
                         self->upload_dialog_ = nullptr;
                         self->upload_url_entry_ = nullptr;
                         self->upload_album_check_ = nullptr;
                         self->upload_log_scrolled_ = nullptr;
                         self->upload_log_label_ = nullptr;
                         self->upload_progress_bar_ = nullptr;
                         self->upload_cancel_btn_ = nullptr;
                         self->upload_download_btn_ = nullptr;
                     }), this);
    g_signal_connect(upload_dialog_, "response",
                     G_CALLBACK(+[](GtkDialog*, int response_id,
                                    gpointer user_data) {
                         auto* self = static_cast<SearchResultsPage*>(user_data);
                         if (!self || !self->alive_ || !*self->alive_) return;
                         self->on_upload_response(response_id);
                     }),
                     this);

    GtkWidget* content = gtk_dialog_get_content_area(GTK_DIALOG(upload_dialog_));
    gtk_widget_set_hexpand(content, TRUE);
    gtk_widget_set_valign(content, GTK_ALIGN_START);
    gtk_box_set_spacing(GTK_BOX(content), 12);
    gtk_widget_set_margin_start(content, 12);
    gtk_widget_set_margin_end(content, 12);
    gtk_widget_set_margin_top(content, 12);
    gtk_widget_set_margin_bottom(content, 12);

    // --- URL entry ---
    GtkWidget* url_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_hexpand(url_box, TRUE);
    gtk_widget_set_visible(url_box, TRUE);

    GtkWidget* url_label = gtk_label_new("URL or search text");
    gtk_widget_add_css_class(url_label, "caption");
    gtk_label_set_xalign(GTK_LABEL(url_label), 0.0);
    gtk_widget_set_visible(url_label, TRUE);
    gtk_box_append(GTK_BOX(url_box), url_label);

    upload_url_entry_ = gtk_entry_new();
    gtk_widget_add_css_class(upload_url_entry_, "upload-url-entry");
    gtk_entry_set_placeholder_text(GTK_ENTRY(upload_url_entry_),
        "https://music.apple.com/... or search text");
    gtk_widget_set_hexpand(upload_url_entry_, TRUE);
    gtk_widget_set_visible(upload_url_entry_, TRUE);
    gtk_box_append(GTK_BOX(url_box), upload_url_entry_);

    gtk_box_append(GTK_BOX(content), url_box);

    // --- Album checkbox ---
    upload_album_check_ = gtk_check_button_new_with_label("Album / playlist");
    gtk_widget_set_visible(upload_album_check_, TRUE);
    gtk_box_append(GTK_BOX(content), upload_album_check_);

    // --- Upload button (combined download + publish to cloud) ---
    upload_download_btn_ = gtk_button_new_with_label("Upload to Cloud");
    gtk_widget_add_css_class(upload_download_btn_, "upload-download-btn");
    gtk_widget_set_hexpand(upload_download_btn_, TRUE);
    gtk_widget_set_visible(upload_download_btn_, TRUE);
    g_signal_connect(upload_download_btn_, "clicked",
                     G_CALLBACK(+[](GtkButton*, gpointer user_data) {
                         auto* self = static_cast<SearchResultsPage*>(user_data);
                         self->on_upload_download();
                     }),
                     this);
    gtk_box_append(GTK_BOX(content), upload_download_btn_);

    // --- Status / log area (scrollable) ---
    upload_log_scrolled_ = gtk_scrolled_window_new();
    gtk_widget_add_css_class(upload_log_scrolled_, "upload-log-scrolled");
    gtk_widget_set_hexpand(upload_log_scrolled_, TRUE);
    gtk_widget_set_vexpand(upload_log_scrolled_, TRUE);
    gtk_widget_set_visible(upload_log_scrolled_, TRUE);
    gtk_box_append(GTK_BOX(content), upload_log_scrolled_);

    upload_log_label_ = gtk_label_new("Ready — nothing saved locally");
    gtk_widget_add_css_class(upload_log_label_, "upload-log-label");
    gtk_label_set_xalign(GTK_LABEL(upload_log_label_), 0.0);
    gtk_label_set_yalign(GTK_LABEL(upload_log_label_), 0.0);
    gtk_label_set_wrap(GTK_LABEL(upload_log_label_), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(upload_log_label_), PANGO_WRAP_WORD_CHAR);
    gtk_widget_set_hexpand(upload_log_label_, TRUE);
    gtk_widget_set_vexpand(upload_log_label_, FALSE);
    gtk_widget_set_visible(upload_log_label_, TRUE);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(upload_log_scrolled_),
                                  upload_log_label_);

    // --- Progress bar ---
    upload_progress_bar_ = gtk_progress_bar_new();
    gtk_widget_add_css_class(upload_progress_bar_, "upload-progress-bar");
    gtk_progress_bar_set_show_text(GTK_PROGRESS_BAR(upload_progress_bar_), TRUE);
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(upload_progress_bar_), 0.0);
    gtk_widget_set_hexpand(upload_progress_bar_, TRUE);
    gtk_widget_set_visible(upload_progress_bar_, FALSE);
    gtk_box_append(GTK_BOX(content), upload_progress_bar_);

    // --- Cancel / close button row ---
    GtkWidget* btn_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_set_hexpand(btn_box, TRUE);
    gtk_widget_set_halign(btn_box, GTK_ALIGN_END);
    gtk_widget_set_visible(btn_box, TRUE);

    upload_cancel_btn_ = gtk_button_new_with_label("Cancel");
    gtk_widget_add_css_class(upload_cancel_btn_, "upload-cancel-btn");
    gtk_widget_set_sensitive(upload_cancel_btn_, FALSE);
    gtk_widget_set_visible(upload_cancel_btn_, TRUE);
    g_signal_connect(upload_cancel_btn_, "clicked",
        reinterpret_cast<GCallback>(+[](GtkButton*, gpointer user_data) {
            auto* self = static_cast<SearchResultsPage*>(user_data);
            if (!self || !self->alive_ || !*self->alive_) return;
            ++self->upload_job_generation_;  // invalidate in-flight job
        }), this);
    gtk_box_append(GTK_BOX(btn_box), upload_cancel_btn_);

    GtkWidget* close_btn = gtk_button_new_with_label("Close");
    gtk_widget_add_css_class(close_btn, "flat");
    gtk_widget_set_visible(close_btn, TRUE);
    g_signal_connect(close_btn, "clicked",
        reinterpret_cast<GCallback>(+[](GtkButton*, gpointer user_data) {
            auto* self = static_cast<SearchResultsPage*>(user_data);
            if (!self || !self->alive_ || !*self->alive_ || !self->upload_dialog_) return;
            GtkWidget* dialog = self->upload_dialog_;
            self->upload_dialog_ = nullptr;
            gtk_window_close(GTK_WINDOW(dialog));
        }), this);
    gtk_box_append(GTK_BOX(btn_box), close_btn);

    gtk_box_append(GTK_BOX(content), btn_box);

    // Set transient parent so the dialog is modal to the main window.
    if (parent_window) {
        gtk_window_set_transient_for(GTK_WINDOW(upload_dialog_), parent_window);
    }

    gtk_widget_show(upload_dialog_);
}

void SearchResultsPage::on_upload_response(int response_id) {
    if (response_id == GTK_RESPONSE_CLOSE || response_id == GTK_RESPONSE_DELETE_EVENT) {
        GtkWidget* dialog = upload_dialog_;
        upload_dialog_ = nullptr;
        if (dialog) gtk_window_close(GTK_WINDOW(dialog));
        upload_url_entry_ = nullptr;
        upload_album_check_ = nullptr;
        upload_log_scrolled_ = nullptr;
        upload_log_label_ = nullptr;
        upload_progress_bar_ = nullptr;
        upload_cancel_btn_ = nullptr;
        upload_download_btn_ = nullptr;
        pending_upload_query_.clear();
        pending_upload_album_ = false;
        // Invalidate any in-flight upload job so its queued log/finish
        // callbacks cannot touch a later dialog instance.
        ++upload_job_generation_;
        // A stale upload idle must not run against the (now-null) dialog
        // widgets once the dialog is closed.
        if (upload_idle_state_) {
            guint source_id = 0;
            {
                std::lock_guard<std::mutex> lock(upload_idle_state_->mutex);
                upload_idle_state_->done = true;
                source_id = upload_idle_state_->id;
                upload_idle_state_->id = 0;
            }
            if (source_id != 0) g_source_remove(source_id);
        }
    }
}

void SearchResultsPage::append_upload_log(const std::string& text) {
    if (!upload_log_label_) return;
    std::string current = gtk_label_get_text(GTK_LABEL(upload_log_label_));
    std::string updated = current.empty() ? text : current + "\n" + text;
    // Keep the log from growing without bound
    if (updated.size() > 2000) {
        size_t start = updated.size() - 2000;
        while (start < updated.size() &&
               (static_cast<unsigned char>(updated[start]) & 0xC0) == 0x80) {
            ++start;
        }
        updated = updated.substr(start);
    }
    gtk_label_set_text(GTK_LABEL(upload_log_label_), updated.c_str());
    // Auto-scroll log to bottom
    if (upload_log_scrolled_) {
        GtkAdjustment* adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(upload_log_scrolled_));
        if (adj) {
            const double bottom = std::max(0.0,
                gtk_adjustment_get_upper(adj) - gtk_adjustment_get_page_size(adj));
            gtk_adjustment_set_value(adj, bottom);
        }
    }
}

void SearchResultsPage::run_upload_command(const std::vector<std::string>& args,
                                           std::string& out, std::string& err,
                                           int& exit_code) {
    // Build argv for g_spawn_sync
    std::vector<gchar*> argv;
    for (const auto& a : args) argv.push_back(const_cast<gchar*>(a.c_str()));
    argv.push_back(nullptr);

    gchar* stdout_str = nullptr;
    gchar* stderr_str = nullptr;
    gint status = 0;
    GError* error = nullptr;

    // Spawn with absolute paths (no PATH search needed); capture GError so we
    // can report *why* spawning failed instead of a generic 127.
    gboolean ok = g_spawn_sync(nullptr, argv.data(), nullptr,
                               static_cast<GSpawnFlags>(G_SPAWN_SEARCH_PATH | G_SPAWN_DO_NOT_REAP_CHILD),
                               nullptr, nullptr,
                               &stdout_str, &stderr_str, &status, &error);

    if (ok) {
        out = stdout_str ? stdout_str : "";
        err = stderr_str ? stderr_str : "";
        exit_code = g_spawn_check_wait_status(status, nullptr) ? 0 : 1;
        g_free(stdout_str);
        g_free(stderr_str);
    } else {
        out = "";
        err = error ? error->message : "failed to spawn process";
        g_error_free(error);
        exit_code = 127;
    }
}

void SearchResultsPage::run_upload_command_popen(
    const std::vector<std::string>& args,
    std::string& out, std::string& err, int& exit_code,
    const std::function<void(const std::string&)>& on_output) {
    // Build a shell command string (popen uses /bin/sh -c, so PATH resolution
    // works reliably even when launched from the desktop environment).
    // Always single-quote every argument: Apple Music URLs contain '&' and
    // other shell metacharacters.
    std::string cmd;
    for (size_t i = 0; i < args.size(); ++i) {
        if (i > 0) cmd += " ";
        const std::string& a = args[i];
        std::string escaped;
        for (char c : a) {
            if (c == '\'') escaped += "'\\''";
            else escaped += c;
        }
        cmd += "'" + escaped + "'";
    }
    cmd += " 2>&1";

    FILE* pipe = popen(cmd.c_str(), "r");
    if (!pipe) {
        out = "";
        err = "failed to spawn process";
        exit_code = 127;
        return;
    }

    char buffer[4096];
    while (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
        std::string line(buffer);
        out += line;
        if (on_output) {
            while (!line.empty() &&
                   (line.back() == '\n' || line.back() == '\r')) {
                line.pop_back();
            }
            if (!line.empty()) on_output(line);
        }
    }
    int rc = pclose(pipe);
    if (WIFEXITED(rc)) {
        exit_code = WEXITSTATUS(rc);
    } else {
        exit_code = 1;
    }
    err.clear(); // stderr merged into out via "2>&1"
}

void SearchResultsPage::on_upload_download() {
    if (!upload_url_entry_) return;

    const char* text = gtk_editable_get_text(
        GTK_EDITABLE(upload_url_entry_));
    std::string query = text ? text : "";
    size_t start = query.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) {
        // Inline validation: show error state on the entry (#32).
        gtk_widget_add_css_class(upload_url_entry_, "error");
        gtk_widget_set_tooltip_text(upload_url_entry_,
            "Please enter a URL or search text");
        append_upload_log("Error: please enter a URL or search text");
        return;
    }
    // Clear any previous error state (#32).
    gtk_widget_remove_css_class(upload_url_entry_, "error");
    gtk_widget_set_tooltip_text(upload_url_entry_, nullptr);

    size_t end = query.find_last_not_of(" \t\r\n");
    query = query.substr(start, end - start + 1);

    // Remember the query for publishing later
    pending_upload_query_ = query;
    pending_upload_album_ = gtk_check_button_get_active(
        GTK_CHECK_BUTTON(upload_album_check_));

    gtk_widget_set_sensitive(upload_download_btn_, FALSE);
    append_upload_log("Uploading to cloud (RAM-only): " + query);

    // Show progress and cancel affordance (#31).
    if (upload_progress_bar_) {
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(upload_progress_bar_), 0.0);
        gtk_progress_bar_set_text(GTK_PROGRESS_BAR(upload_progress_bar_), "Uploading…");
        gtk_widget_set_visible(upload_progress_bar_, TRUE);
    }
    if (upload_cancel_btn_) gtk_widget_set_sensitive(upload_cancel_btn_, TRUE);

    // Run upload in a background thread so the UI stays responsive.
    // push_media_check --rm stages one FLAC at a time in RAM (/tmp on Arch),
    // uploads it with a hash-verified key, then deletes that track's staging
    // dir immediately -- peak RAM is one track, not the whole playlist.
    auto* self = this;
    std::string query_copy = query;
    bool album_mode = pending_upload_album_;
    std::shared_ptr<std::atomic<bool>> alive = alive_;
    uint64_t job_generation = ++upload_job_generation_;
    auto idle_state = upload_idle_state_;
    std::thread([self, query_copy, album_mode, alive, job_generation,
                 idle_state]() {
        if (!alive || !*alive) return;
        std::vector<std::string> args;
        args.push_back(upload_python());
        args.push_back(push_media_check_script());
        args.push_back("--rm");
        if (album_mode) {
            args.push_back("album");
        }
        args.push_back(query_copy);

        auto on_output = [self, alive, job_generation](const std::string& line) {
            auto* log_payload = new UploadLogPayload{
                alive, self, job_generation, line};
            g_idle_add_full(
                G_PRIORITY_DEFAULT_IDLE,
                [](gpointer data) -> gboolean {
                    auto* p = static_cast<UploadLogPayload*>(data);
                    if (!p->alive || !*p->alive ||
                        p->job_generation != p->page->upload_job_generation_) {
                        return G_SOURCE_REMOVE;
                    }
                    p->page->append_upload_log(p->line);
                    return G_SOURCE_REMOVE;
                },
                log_payload, free_upload_log);
        };

        std::string out, err;
        int exit_code = 0;
        SearchResultsPage::run_upload_command_popen(
            args, out, err, exit_code, on_output);

        // Marshal results into a heap payload (copied by value) so the idle
        // callback never races on shared members or touches a torn-down page.
        auto* payload = new UploadJobPayload{
            alive, self, job_generation, idle_state, UploadJobKind::Download,
            std::move(out), std::move(err), exit_code};
        const guint source_id = g_idle_add_full(
            G_PRIORITY_DEFAULT_IDLE,
            [](gpointer data) -> gboolean {
                auto* p = static_cast<UploadJobPayload*>(data);
                if (p->idle_state) {
                    std::lock_guard<std::mutex> lock(p->idle_state->mutex);
                    p->idle_state->done = true;
                    p->idle_state->id = 0;
                }
                if (!p->alive || !*p->alive ||
                    p->job_generation != p->page->upload_job_generation_) {
                    return G_SOURCE_REMOVE;
                }
                p->page->on_upload_download_finished(p->out, p->err,
                                                     p->exit_code);
                return G_SOURCE_REMOVE;
            },
            payload, free_upload_job);
        // Publish under the same lock as cancellation; if the dialog closed
        // while the source was being created, remove it here instead.
        bool stale = false;
        {
            std::lock_guard<std::mutex> lock(idle_state->mutex);
            if (idle_state->done || !*alive) stale = true;
            else idle_state->id = source_id;
        }
        if (stale) g_source_remove(source_id);
    }).detach();
}

void SearchResultsPage::on_upload_download_finished(const std::string& out,
                                                    const std::string& err,
                                                    int exit_code) {
    (void)out;
    (void)err; // output was streamed to the dialog as it arrived
    append_upload_log("Upload exit code: " + std::to_string(exit_code));

    // push_media_check --rm streams each track: RAM staging, hash-verified
    // upload, immediate cleanup -- nothing saved locally.
    if (exit_code == 0) {
        append_upload_log("Upload complete! File(s) uploaded directly to HF bucket.");
        append_upload_log("Temp staging cleaned up \u2014 nothing saved locally.");
        // Refresh search results to show newly published cloud tracks.
        if (cloud_browse_mode_) {
            load_cloud_library();
        } else {
            // Prefer the active search; if none, use a text query typed into the
            // upload dialog (URLs themselves are not meaningful search terms).
            std::string refresh_query = current_query_;
            if (refresh_query.empty() && !pending_upload_query_.empty() &&
                pending_upload_query_.find("://") == std::string::npos &&
                pending_upload_query_.rfind("www.", 0) != 0) {
                refresh_query = pending_upload_query_;
            }
            if (!refresh_query.empty()) {
                search(refresh_query);
            }
        }
    } else {
        append_upload_log("Upload failed. See log above.");
    }
    // Hide progress and reset cancel affordance (#31).
    if (upload_progress_bar_) {
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(upload_progress_bar_), 0.0);
        gtk_widget_set_visible(upload_progress_bar_, FALSE);
    }
    if (upload_cancel_btn_) gtk_widget_set_sensitive(upload_cancel_btn_, FALSE);
    if (upload_download_btn_) {
        gtk_widget_set_sensitive(upload_download_btn_, TRUE);
    }
}

// ============================================================================
// HELPERS
// ============================================================================

std::vector<std::string> SearchResultsPage::track_ids_for_album(
    const std::string& album_name) const {
    std::vector<std::string> ids;
    for (const auto& t : songs_) {
        if (t.album == album_name) ids.push_back(t.id);
    }
    return ids;
}

std::vector<std::string> SearchResultsPage::track_ids_for_artist(
    const std::string& artist_name) const {
    std::vector<std::string> ids;
    for (const auto& t : songs_) {
        if (t.artist == artist_name) ids.push_back(t.id);
    }
    return ids;
}

size_t SearchResultsPage::track_index_of(const std::string& track_id) const {
    for (size_t i = 0; i < songs_.size(); ++i) {
        if (songs_[i].id == track_id) return i;
    }
    return 0;
}

void SearchResultsPage::present_empty_state(const std::string& title,
                                            const std::string& message) {
    // Single empty-state presentation: hide visible sections/skeletons/containers,
    // show per-section empty state, set title/desc, switch to the empty-state
    // page, clear action buttons, reset search flag and header expansion.
    for (auto& section : sections_) {
        if (section.visible) {
            gtk_widget_set_visible(section.loading_skeleton, FALSE);
            gtk_widget_set_visible(section.container, FALSE);
            gtk_widget_set_visible(section.empty_state, TRUE);
        }
    }
    if (empty_title_) {
        gtk_label_set_text(GTK_LABEL(empty_title_.get()), title.c_str());
    }
    if (empty_desc_) {
        gtk_label_set_text(GTK_LABEL(empty_desc_.get()), message.c_str());
    }
    set_content(empty_state_.get());

    // Clear any previously-added action buttons (GTK 4 has no remove-all).
    if (auto* box = empty_actions_box_.get()) {
        while (GtkWidget* child = gtk_widget_get_first_child(box)) {
            gtk_widget_unparent(child);
        }
    }

    // Keep expansion state consistent with current mode.
    is_searching_ = false;
    update_header_expansion();
}

void SearchResultsPage::show_empty_state(const std::string& message) {
    present_empty_state("No results found", message);

    // Action button: retry the same search.
    add_empty_action("Retry", [this] {
        if (!current_query_.empty()) search(current_query_);
    });
    gtk_widget_set_visible(empty_actions_box_.get(),
                           !current_query_.empty());
}

void SearchResultsPage::show_cloud_empty_state(const std::string& message) {
    set_search_spinner(false);
    present_empty_state("Cloud Library", message);

    gtk_widget_set_visible(empty_actions_box_.get(), FALSE);

    bool has_backend = backend_controller_ != nullptr;
    bool has_remote = has_backend && backend_controller_->get_remote_service() != nullptr;
    bool remote_enabled = has_remote && backend_controller_->get_remote_service()->enabled();
    bool catalogue_synced = remote_enabled && backend_controller_->get_remote_service()->catalogue() &&
                            backend_controller_->get_remote_service()->catalogue()->has_snapshot();

    if (!has_backend) {
        add_empty_action("Open Settings", [this] {
            if (main_window_) {
                if (auto* ml = main_window_->get_middle_library())
                    ml->set_active_page("settings");
            }
        });
    } else if (!has_remote) {
        add_empty_action("Open Settings", [this] {
            if (main_window_) {
                if (auto* ml = main_window_->get_middle_library())
                    ml->set_active_page("settings");
            }
        });
    } else if (!remote_enabled) {
        add_empty_action("Enable Cloud Library", [this] {
            if (main_window_) {
                if (auto* ml = main_window_->get_middle_library())
                    ml->set_active_page("settings");
            }
        });
        add_empty_action("Refresh Catalogue", [this] {
            auto cancel_flag = std::make_shared<std::atomic<bool>>(false);
            CancellationToken cancel_token(cancel_flag);
            if (auto* rs = backend_controller_->get_remote_service())
                rs->refresh_catalogue(cancel_token);
        });
    } else if (!catalogue_synced) {
        add_empty_action("Refresh Catalogue", [this] {
            auto cancel_flag = std::make_shared<std::atomic<bool>>(false);
            CancellationToken cancel_token(cancel_flag);
            if (auto* rs = backend_controller_->get_remote_service())
                rs->refresh_catalogue(cancel_token);
        });
    } else {
        add_empty_action("Retry", [this] {
            if (!current_query_.empty()) search(current_query_);
            else load_cloud_library();
        });
    }
    gtk_widget_set_visible(empty_actions_box_.get(), TRUE);
}

void SearchResultsPage::add_empty_action(const char* label, std::function<void()> cb) {
    GtkWidget* btn = gtk_button_new_with_label(label);
    gtk_widget_add_css_class(btn, "flat");
    gtk_widget_set_hexpand(btn, FALSE);
    gtk_widget_set_valign(btn, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(btn, TRUE);
    using EmptyActionCtx = std::pair<std::shared_ptr<std::atomic<bool>>, std::function<void()>>;
    auto* ctx = new EmptyActionCtx{alive_, std::move(cb)};
    g_signal_connect_data(btn, "clicked",
        reinterpret_cast<GCallback>(+[](GtkButton*, gpointer ud) {
            auto* p = static_cast<EmptyActionCtx*>(ud);
            if (p->second && p->first && *p->first) p->second();
        }), ctx,
        [](gpointer ud, GClosure*) { delete static_cast<EmptyActionCtx*>(ud); },
        static_cast<GConnectFlags>(0));
    gtk_box_append(GTK_BOX(empty_actions_box_.get()), btn);
}

void SearchResultsPage::handle_scroll(GtkAdjustment* adjustment) {
    if (!adjustment || browse_mode_ == BrowseMode::Landing || !browse_page_ ||
        !gtk_widget_get_visible(browse_page_.get())) return;
    if (gtk_adjustment_get_value(adjustment) + gtk_adjustment_get_page_size(adjustment) >=
        gtk_adjustment_get_upper(adjustment) - 300) load_browse_page();
}

// Legacy methods (kept for compatibility)
void SearchResultsPage::apply_sectioned_results(uint64_t generation,
                                                std::vector<Track>&& tracks) {
    // Delegate to enhanced version
    apply_sectioned_results_enhanced(generation, std::move(tracks));
}

void SearchResultsPage::rebuild_list() {
    // Legacy - no longer used with stack-based sections
}

void SearchResultsPage::clear_rows() {
    // Legacy - no longer used with stack-based sections
}

void SearchResultsPage::refresh() {
    if (!current_query_.empty()) {
        search(current_query_);
    } else if (cloud_browse_mode_) {
        load_cloud_library();
    } else {
        show_browse_mode(browse_mode_);
    }
}

// Public callback setters
void SearchResultsPage::set_view_all_albums_callback(std::function<void()> cb) {
    on_view_all_albums_ = std::move(cb);
}
void SearchResultsPage::set_view_all_artists_callback(std::function<void()> cb) {
    on_view_all_artists_ = std::move(cb);
}
void SearchResultsPage::set_view_all_songs_callback(std::function<void()> cb) {
    on_view_all_songs_ = std::move(cb);
}
void SearchResultsPage::set_view_all_playlists_callback(std::function<void()> cb) {
    on_view_all_playlists_ = std::move(cb);
}
void SearchResultsPage::set_view_all_genres_callback(std::function<void()> cb) {
    on_view_all_genres_ = std::move(cb);
}

void SearchResultsPage::reattach_sticky_header() {
    // Sticky header is managed by MiddleLibrary overlay
}

} // namespace lollypop