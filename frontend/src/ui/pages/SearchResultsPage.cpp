/**
 * Lollypop C++ - Search Results Page Implementation
 * Worker-thread search with generation checks and main-thread application.
 */

#include "ui/pages/SearchResultsPage.hpp"
#include "SearchResultsPage.SearchQueryState.hpp"
#include "main_window.hpp"
#include "controller.hpp"
#include "panels/middle_library.hpp"
#include "ui/components/TrackRow.hpp"
#include "util/accessibility.hpp"
#include "util/safe_gtk.hpp"

#include <functional>
#include <gtk/gtk.h>
#include <mutex>
#include <sigc++/sigc++.h>
#include <thread>
#include <unistd.h>
#include <utility>

namespace lollypop {

using namespace search_detail;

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

    // --- Hover-revealed tags (filter chips, scope pills, query label, genre row) ---
    header_hover_revealer_.reset(gtk_revealer_new());
    g_object_ref_sink(header_hover_revealer_.get());
    gtk_widget_set_hexpand(header_hover_revealer_.get(), TRUE);
    gtk_revealer_set_transition_type(
        GTK_REVEALER(header_hover_revealer_.get()),
        GTK_REVEALER_TRANSITION_TYPE_SLIDE_DOWN);
    gtk_revealer_set_transition_duration(GTK_REVEALER(header_hover_revealer_.get()), 180);
    gtk_revealer_set_reveal_child(GTK_REVEALER(header_hover_revealer_.get()), FALSE);
    gtk_widget_set_visible(header_hover_revealer_.get(), TRUE);
    gtk_box_append(GTK_BOX(sticky_header_.get()), header_hover_revealer_.get());
    // MiddleLibrary watches this revealer to keep the content offset in sync.
    g_object_set_data(G_OBJECT(sticky_header_.get()), "filter-revealer",
                      header_hover_revealer_.get());

    header_hover_box_.reset(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0));
    g_object_ref_sink(header_hover_box_.get());
    gtk_widget_set_hexpand(header_hover_box_.get(), TRUE);
    gtk_widget_set_visible(header_hover_box_.get(), TRUE);
    gtk_revealer_set_child(GTK_REVEALER(header_hover_revealer_.get()),
                           header_hover_box_.get());

    // Hover the header to reveal the tags; leaving collapses back to the plain
    // searchbar + history/clock + upload buttons.
    GtkEventController* header_motion = gtk_event_controller_motion_new();
    gtk_widget_add_controller(sticky_header_.get(), header_motion);
    g_signal_connect(header_motion, "enter",
        G_CALLBACK(+[](GtkEventControllerMotion*, double, double, gpointer user_data) {
            static_cast<SearchResultsPage*>(user_data)->set_header_hovered(true);
        }), this);
    g_signal_connect(header_motion, "leave",
        G_CALLBACK(+[](GtkEventControllerMotion*, gpointer user_data) {
            static_cast<SearchResultsPage*>(user_data)->set_header_hovered(false);
        }), this);

    // --- Filter Chips Row (Local / Cloud / Genres) ---
    filter_chips_box_.reset(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8));
    g_object_ref_sink(filter_chips_box_.get());
    gtk_widget_add_css_class(filter_chips_box_.get(), "search-filter-chips");
    gtk_widget_set_margin_start(filter_chips_box_.get(), 24);
    gtk_widget_set_margin_end(filter_chips_box_.get(), 24);
    gtk_widget_set_margin_bottom(filter_chips_box_.get(), 8);
    gtk_widget_set_visible(filter_chips_box_.get(), TRUE);
    // Append before setup so child controls find their parent in the tree.
    gtk_box_append(GTK_BOX(header_hover_box_.get()), filter_chips_box_.get());
    setup_filter_chips();
    setup_genre_filter_popover(SearchSectionType::Songs);
    setup_sort_menu();

    // --- Scope Pills Row ---
    scope_pills_box_.reset(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6));
    g_object_ref_sink(scope_pills_box_.get());
    gtk_widget_add_css_class(scope_pills_box_.get(), "search-scope-pills");
    gtk_widget_set_margin_start(scope_pills_box_.get(), 24);
    gtk_widget_set_margin_end(scope_pills_box_.get(), 24);
    gtk_widget_set_margin_bottom(scope_pills_box_.get(), 8);
    gtk_widget_set_visible(scope_pills_box_.get(), TRUE);
    setup_scope_pills();
    gtk_box_append(GTK_BOX(header_hover_box_.get()), scope_pills_box_.get());

    // --- Query Label (shows "Results for 'query'") ---
    query_label_.reset(gtk_label_new(""));
    g_object_ref_sink(query_label_.get());
    gtk_widget_add_css_class(query_label_.get(), "search-query-label");
    gtk_label_set_xalign(GTK_LABEL(query_label_.get()), 0.0);
    gtk_widget_set_margin_start(query_label_.get(), 24);
    gtk_widget_set_margin_end(query_label_.get(), 24);
    gtk_widget_set_visible(query_label_.get(), TRUE);
    gtk_box_append(GTK_BOX(header_hover_box_.get()), query_label_.get());

    // --- Progress Wave Container (hidden until playing) ---
    progress_wave_container_.reset(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0));
    g_object_ref_sink(progress_wave_container_.get());
    gtk_widget_add_css_class(progress_wave_container_.get(), "search-progress-container");
    gtk_widget_set_margin_start(progress_wave_container_.get(), 24);
    gtk_widget_set_margin_end(progress_wave_container_.get(), 24);
    gtk_widget_set_margin_bottom(progress_wave_container_.get(), 8);
    gtk_widget_set_visible(progress_wave_container_.get(), FALSE);
    gtk_box_append(GTK_BOX(sticky_header_.get()), progress_wave_container_.get());

    // Start with the collapsed plain header until hovered.
    update_header_expansion();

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
