/**
 * Lollypop C++ - Search Results Page Implementation
 * Worker-thread search with generation checks and main-thread application.
 */

#include "ui/pages/SearchResultsPage.hpp"
#include "main_window.hpp"
#include "controller.hpp"
#include "services/IPlayerService.hpp"
#include "util/accessibility.hpp"
#include "util/safe_gtk.hpp"
#include "remote/cancellation.hpp"

#include <gtk/gtk.h>
#include <algorithm>
#include <cctype>
#include <iostream>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_set>

namespace lollypop {

namespace {

// SQLite storage is shared with the UI thread; serialising searches keeps
// concurrent queries from overlapping while still keeping the UI responsive.
std::mutex g_search_mutex;

struct SearchResultPayload {
    std::shared_ptr<bool> alive;
    SearchResultsPage* page;
    uint64_t generation;
    std::vector<Track> tracks;
};

void free_search_result(gpointer data) {
    delete static_cast<SearchResultPayload*>(data);
}

enum class UploadJobKind { Download };

struct UploadJobPayload {
    std::shared_ptr<bool> alive;
    SearchResultsPage* page;
    uint64_t job_generation;
    UploadJobKind kind;
    std::string out;
    std::string err;
    int exit_code = 0;
};

void free_upload_job(gpointer data) {
    delete static_cast<UploadJobPayload*>(data);
}

struct UploadLogPayload {
    std::shared_ptr<bool> alive;
    SearchResultsPage* page;
    uint64_t job_generation;
    std::string line;
};

void free_upload_log(gpointer data) {
    delete static_cast<UploadLogPayload*>(data);
}

} // namespace

SearchResultsPage::SearchResultsPage(MainWindow* main_window,
                                     ILibraryService* library_service,
                                     BackendController* backend_controller)
    : main_window_(main_window),
      library_service_(library_service),
      backend_controller_(backend_controller) {
    setup_ui();
}

SearchResultsPage::~SearchResultsPage() {
    cancel_debounce();
    // Invalidate in-flight cloud job; worker checks cloud_job_ under lock.
    cloud_job_.fetch_add(1);
    *alive_ = false;
    std::thread to_join;
    {
        std::lock_guard<std::mutex> lock(cloud_worker_mutex_);
        to_join = std::move(cloud_worker_);
    }
    if (to_join.joinable()) to_join.join();
    // FE-4: wait out any in-flight detached search (it holds g_search_mutex
    // while calling library_service_) so the service cannot be torn down
    // underneath it; later starts observe *alive_ == false and bail out.
    std::lock_guard<std::mutex> lock(g_search_mutex);
}

void SearchResultsPage::setup_ui() {
    GtkWidget* root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_hexpand(root, TRUE);
    gtk_widget_set_vexpand(root, TRUE);
    gtk_widget_add_css_class(root, "library-page");
    gtk_widget_add_css_class(root, "search-page");
    g_object_ref_sink(root);
    widget_.reset(root);

    header_box_.reset(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12));
    g_object_ref_sink(header_box_.get());
    gtk_widget_add_css_class(header_box_.get(), "search-header");
    gtk_widget_set_hexpand(header_box_.get(), TRUE);
    gtk_widget_set_margin_start(header_box_.get(), 24);
    gtk_widget_set_margin_end(header_box_.get(), 24);
    gtk_widget_set_margin_top(header_box_.get(), 8);
    gtk_widget_set_margin_bottom(header_box_.get(), 8);
    gtk_widget_set_visible(header_box_.get(), TRUE);

    GtkWidget* search_label = gtk_label_new("Search results");
    gtk_widget_add_css_class(search_label, "search-header-title");
    gtk_label_set_xalign(GTK_LABEL(search_label), 0.0);
    gtk_widget_set_visible(search_label, TRUE);
    gtk_box_append(GTK_BOX(header_box_.get()), search_label);

    // Search input: the user types here to search local + remote (cloud)
    // library tracks through BackendController::search_tracks().
    search_entry_.reset(gtk_search_entry_new());
    g_object_ref_sink(search_entry_.get());
    gtk_widget_add_css_class(search_entry_.get(), "search-header-entry");
    gtk_search_entry_set_placeholder_text(
        GTK_SEARCH_ENTRY(search_entry_.get()), "Search artists, albums, tracks...");
    gtk_widget_set_hexpand(search_entry_.get(), TRUE);
    gtk_widget_set_valign(search_entry_.get(), GTK_ALIGN_CENTER);
    gtk_widget_set_visible(search_entry_.get(), TRUE);
    g_signal_connect(search_entry_.get(), "activate",
                     G_CALLBACK(+[](GtkSearchEntry* entry, gpointer user_data) {
                         auto* self = static_cast<SearchResultsPage*>(user_data);
                         self->on_search_activated();
                     }),
                     this);
    g_signal_connect(search_entry_.get(), "search-changed",
                     G_CALLBACK(+[](GtkSearchEntry* entry, gpointer user_data) {
                         auto* self = static_cast<SearchResultsPage*>(user_data);
                         self->cancel_debounce();
                         const char* text = gtk_editable_get_text(
                             GTK_EDITABLE(entry));
                         self->pending_query_ = text ? text : "";
                         // Debounce: avoid launching a search on every keystroke.
                         self->debounce_source_id_ = g_timeout_add(
                             250, on_debounce_timeout, self);
                     }),
                     this);
    gtk_box_append(GTK_BOX(header_box_.get()), search_entry_.get());

    // Upload to Cloud button: downloads tracks/playlists locally via the
    // `music` script, then publishes them to the Hugging Face bucket.
    upload_button_.reset(gtk_button_new());
    g_object_ref_sink(upload_button_.get());
    gtk_button_set_has_frame(GTK_BUTTON(upload_button_.get()), FALSE);
    gtk_widget_add_css_class(upload_button_.get(), "search-header-upload");
    gtk_widget_set_tooltip_text(upload_button_.get(),
                                "Download and publish tracks to the cloud library");
    accessibility::set_label(upload_button_.get(),
                             "Upload to Cloud Library");
    GtkWidget* upload_icon = gtk_image_new_from_icon_name("cloud-upload-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(upload_icon), 18);
    gtk_button_set_child(GTK_BUTTON(upload_button_.get()), upload_icon);
    g_signal_connect(upload_button_.get(), "clicked",
                     G_CALLBACK(+[](GtkButton*, gpointer user_data) {
                         auto* self = static_cast<SearchResultsPage*>(user_data);
                         self->on_upload_clicked();
                     }),
                     this);
    gtk_widget_set_visible(upload_button_.get(), TRUE);
    gtk_box_append(GTK_BOX(header_box_.get()), upload_button_.get());

    query_label_.reset(gtk_label_new(""));
    g_object_ref_sink(query_label_.get());
    gtk_widget_add_css_class(query_label_.get(), "search-header-query");
    gtk_label_set_xalign(GTK_LABEL(query_label_.get()), 0.0);
    gtk_widget_set_visible(query_label_.get(), TRUE);
    gtk_box_append(GTK_BOX(header_box_.get()), query_label_.get());

    setup_search_header();

    safe_box_append(GTK_BOX(root), header_box_.get());

    content_area_.reset(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0));
    g_object_ref_sink(content_area_.get());
    gtk_widget_set_hexpand(content_area_.get(), TRUE);
    gtk_widget_set_vexpand(content_area_.get(), TRUE);
    gtk_widget_set_visible(content_area_.get(), TRUE);
    safe_box_append(GTK_BOX(root), content_area_.get());

    list_box_.reset(gtk_list_box_new());
    g_object_ref_sink(list_box_.get());
    gtk_widget_add_css_class(list_box_.get(), "search-results-list");
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(list_box_.get()),
                                    GTK_SELECTION_NONE);
    gtk_widget_set_hexpand(list_box_.get(), TRUE);
    gtk_widget_set_visible(list_box_.get(), TRUE);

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

    set_content(empty_state_.get());
}

void SearchResultsPage::setup_search_header() {
    scope_box_.reset(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6));
    g_object_ref_sink(scope_box_.get());
    gtk_widget_add_css_class(scope_box_.get(), "search-scope-box");
    gtk_widget_set_halign(scope_box_.get(), GTK_ALIGN_START);
    gtk_widget_set_valign(scope_box_.get(), GTK_ALIGN_CENTER);
    gtk_widget_set_visible(scope_box_.get(), TRUE);

    auto make_scope_btn = [this](const char* label, bool active)
        -> GtkWidget* {
        auto* btn = gtk_toggle_button_new_with_label(label);
        gtk_widget_add_css_class(btn, "pill");
        gtk_widget_add_css_class(btn, "search-scope-chip");
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(btn), active);
        gtk_widget_set_visible(btn, TRUE);
        return btn;
    };

    scope_all_btn_ = std::unique_ptr<GtkWidget, WidgetDeleter>(
        make_scope_btn("All", true));
    scope_songs_btn_ = std::unique_ptr<GtkWidget, WidgetDeleter>(
        make_scope_btn("Songs", false));
    scope_albums_btn_ = std::unique_ptr<GtkWidget, WidgetDeleter>(
        make_scope_btn("Albums", false));
    scope_artists_btn_ = std::unique_ptr<GtkWidget, WidgetDeleter>(
        make_scope_btn("Artists", false));

    gtk_box_append(GTK_BOX(scope_box_.get()), scope_all_btn_.get());
    gtk_box_append(GTK_BOX(scope_box_.get()), scope_songs_btn_.get());
    gtk_box_append(GTK_BOX(scope_box_.get()), scope_albums_btn_.get());
    gtk_box_append(GTK_BOX(scope_box_.get()), scope_artists_btn_.get());

    // Wire toggled signals to scope handlers (active-only to avoid firing on
    // deactivate when another chip is pressed).
    g_signal_connect(scope_all_btn_.get(), "toggled",
                     G_CALLBACK(+[](GtkToggleButton* b, gpointer user_data) {
                         if (!gtk_toggle_button_get_active(b)) return;
                         auto* self = static_cast<SearchResultsPage*>(user_data);
                         self->on_scope_all();
                     }),
                     this);
    g_signal_connect(scope_songs_btn_.get(), "toggled",
                     G_CALLBACK(+[](GtkToggleButton* b, gpointer user_data) {
                         if (!gtk_toggle_button_get_active(b)) return;
                         auto* self = static_cast<SearchResultsPage*>(user_data);
                         self->on_scope_songs();
                     }),
                     this);
    g_signal_connect(scope_albums_btn_.get(), "toggled",
                     G_CALLBACK(+[](GtkToggleButton* b, gpointer user_data) {
                         if (!gtk_toggle_button_get_active(b)) return;
                         auto* self = static_cast<SearchResultsPage*>(user_data);
                         self->on_scope_albums();
                     }),
                     this);
    g_signal_connect(scope_artists_btn_.get(), "toggled",
                     G_CALLBACK(+[](GtkToggleButton* b, gpointer user_data) {
                         if (!gtk_toggle_button_get_active(b)) return;
                         auto* self = static_cast<SearchResultsPage*>(user_data);
                         self->on_scope_artists();
                     }),
                     this);

    gtk_box_append(GTK_BOX(header_box_.get()), scope_box_.get());
}

void SearchResultsPage::set_content(GtkWidget* child) {
    if (!content_area_ || !child) return;

    GtkWidget* current = gtk_widget_get_first_child(content_area_.get());
    while (current) {
        GtkWidget* next = gtk_widget_get_next_sibling(current);
        if (current != child) {
            gtk_box_remove(GTK_BOX(content_area_.get()), current);
        }
        current = next;
    }

    if (gtk_widget_get_parent(child) != content_area_.get()) {
        gtk_box_append(GTK_BOX(content_area_.get()), child);
    }
}

void SearchResultsPage::search(const std::string& query) {
    const uint64_t generation = ++current_generation_;
    current_query_ = query;
    cloud_browse_mode_ = false;  // Explicit search clears cloud browse mode

    // This call is authoritative: cancel any pending debounced search.
    cancel_debounce();

    // Sync the search entry with the query being executed.
    if (search_entry_) {
        gtk_editable_set_text(GTK_EDITABLE(search_entry_.get()),
                              query.c_str());
    }

    if (query.empty()) {
        load_cloud_library();
        return;
    }

    if (query_label_) {
        gtk_label_set_text(GTK_LABEL(query_label_.get()),
                           ("Results for \"" + query + "\"").c_str());
    }

    if (!library_service_) return;

    // Show a stable placeholder while the worker runs. Results are applied
    // only if this generation is still current when the idle fires.
    set_content(empty_state_.get());
    if (empty_desc_) {
        gtk_label_set_text(GTK_LABEL(empty_desc_.get()),
                           "Searching your library...");
    }

    ILibraryService* service = library_service_;
    std::shared_ptr<bool> alive = alive_;
    SearchResultsPage* self = this;

    // Create cancellation token sharing the alive flag
    auto cancel_flag = std::make_shared<std::atomic<bool>>(false);
    CancellationToken cancel_token(cancel_flag);

    std::thread([service, alive, self, generation, query, cancel_token]() {
        std::vector<Track> tracks;
        {
            std::lock_guard<std::mutex> lock(g_search_mutex);
            if (!alive || !*alive) return;  // FE-4: page/service torn down
            tracks = service->search_tracks(query, cancel_token);
        }

        auto* payload = new SearchResultPayload{
            alive, self, generation, std::move(tracks)};
        g_idle_add_full(
            G_PRIORITY_DEFAULT_IDLE,
            [](gpointer data) -> gboolean {
                auto* p = static_cast<SearchResultPayload*>(data);
                if (p->alive && *p->alive && p->page) {
                    p->page->apply_sectioned_results(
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

void SearchResultsPage::apply_sectioned_results(uint64_t generation,
                                                std::vector<Track>&& tracks) {
    if (generation != current_generation_) return;  // Stale result

    // Clear prior section data.
    top_results_.clear();
    songs_.clear();
    albums_.clear();
    artists_.clear();
    result_track_ids_.clear();

    if (tracks.empty()) {
        show_empty_state("No results found for \"" + current_query_ + "\"");
        return;
    }

    // Full ordered result set (relevance order from FTS).
    result_track_ids_.reserve(tracks.size());
    for (const auto& track : tracks) result_track_ids_.push_back(track.id);

    // Top Results: first 5 most relevant tracks.
    const auto top_count = std::min<size_t>(5, tracks.size());
    top_results_.assign(tracks.begin(), tracks.begin() + static_cast<std::vector<Track>::difference_type>(top_count));

    // Songs: all tracks.
    songs_ = tracks;

    // Albums: unique (album, artist) pairs, in first-appearance order.
    {
        std::unordered_set<std::string> seen_albums;
        for (const auto& track : tracks) {
            if (track.album.empty()) continue;
            std::string key = track.album + "||" + track.artist;
            if (!seen_albums.insert(key).second) continue;
            albums_.push_back(AlbumSectionEntry{track.album, track.artist, 0});
        }
        // Count tracks per album.
        for (auto& a : albums_) {
            a.track_count = static_cast<int>(
                std::count_if(tracks.begin(), tracks.end(),
                              [&a](const Track& t) { return t.album == a.album; }));
        }
    }

    // Artists: unique artists, in first-appearance order, with track count.
    {
        std::unordered_set<std::string> seen_artists;
        for (const auto& track : tracks) {
            if (track.artist.empty()) continue;
            if (!seen_artists.insert(track.artist).second) continue;
            artists_.push_back(ArtistSectionEntry{track.artist, 0});
        }
        for (auto& ar : artists_) {
            ar.track_count = static_cast<int>(
                std::count_if(tracks.begin(), tracks.end(),
                              [&ar](const Track& t) { return t.artist == ar.artist; }));
        }
    }

    rebuild_list();
}

void SearchResultsPage::rebuild_list() {
    clear_rows();

    bool has_results = !top_results_.empty() || !songs_.empty() ||
                       !albums_.empty() || !artists_.empty();
    if (!has_results) {
        if (current_query_.empty()) {
            show_cloud_empty_state("No tracks in cloud library");
        } else {
            show_empty_state("No results found for \"" + current_query_ + "\"");
        }
        return;
    }

    set_content(list_box_.get());

    auto add_section = [this](const char* title, bool visible) {
        if (!visible) return;
        GtkWidget* header = gtk_label_new(title);
        gtk_widget_add_css_class(header, "search-section-header");
        gtk_label_set_xalign(GTK_LABEL(header), 0.0);
        gtk_widget_set_hexpand(header, TRUE);
        gtk_widget_set_margin_start(header, 24);
        gtk_widget_set_margin_end(header, 24);
        gtk_widget_set_margin_top(header, 12);
        gtk_widget_set_margin_bottom(header, 6);
        gtk_widget_set_visible(header, TRUE);
        safe_list_box_append(GTK_LIST_BOX(list_box_.get()), header);
    };

    auto add_track_row = [this](const Track& track, int number) {
        auto row = std::make_unique<TrackRow>(
            main_window_, track, number);
        const std::string track_id = track.id;
        row->set_play_callback(
            [this, track_id](const Track& t) {
                on_track_played(t, track_index_of(track_id));
            });
        row->set_like_callback(
            [this](const Track& t, bool liked) { on_track_liked(t, liked); });
        GtkWidget* w = row->get_widget();
        safe_list_box_append(GTK_LIST_BOX(list_box_.get()), w);
        track_rows_.push_back(std::move(row));
    };

    // Top Results section.
    add_section("Top Results",
                scope_ == SearchScope::All || scope_ == SearchScope::Songs);
    int number = 1;
    if (scope_ == SearchScope::All || scope_ == SearchScope::Songs) {
        for (const auto& track : top_results_) {
            add_track_row(track, number++);
        }
    }

    // Songs section.
    add_section("Songs",
                scope_ == SearchScope::All || scope_ == SearchScope::Songs);
    if (scope_ == SearchScope::All || scope_ == SearchScope::Songs) {
        for (const auto& track : songs_) {
            add_track_row(track, number++);
        }
    }

    // Albums section.
    add_section("Albums",
                scope_ == SearchScope::All || scope_ == SearchScope::Albums);
    if (scope_ == SearchScope::All || scope_ == SearchScope::Albums) {
        for (const auto& entry : albums_) {
            auto* row = gtk_list_box_row_new();
            gtk_widget_add_css_class(row, "search-section-row");
            auto* box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
            gtk_widget_set_hexpand(box, TRUE);
            auto* label = gtk_label_new(
                (entry.album + " — " + entry.artist).c_str());
            gtk_label_set_xalign(GTK_LABEL(label), 0.0);
            gtk_widget_set_hexpand(label, TRUE);
            auto* count_label = gtk_label_new(
                (std::to_string(entry.track_count) + " tracks").c_str());
            gtk_label_set_xalign(GTK_LABEL(count_label), 1.0);
            gtk_box_append(GTK_BOX(box), label);
            gtk_box_append(GTK_BOX(box), count_label);
            gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), box);
            // Page pointer retrieved by the click handler from row data.
            g_object_set_data(G_OBJECT(row), "search-page", this);
            auto* entry_copy = new AlbumSectionEntry(entry);
            g_object_set_data_full(G_OBJECT(row), "section-entry", entry_copy,
                                   [](gpointer d) {
                                       delete static_cast<AlbumSectionEntry*>(d);
                                   });
            auto* gesture = gtk_gesture_click_new();
            gtk_widget_add_controller(row, GTK_EVENT_CONTROLLER(gesture));
            g_signal_connect(gesture, "pressed", G_CALLBACK(
                +[](GtkGestureClick* gesture, int /*n_press*/, double /*x*/,
                     double /*y*/, gpointer user_data) {
                    auto* self = static_cast<SearchResultsPage*>(user_data);
                    GtkWidget* row = gtk_event_controller_get_widget(
                        GTK_EVENT_CONTROLLER(gesture));
                    auto* entry = static_cast<AlbumSectionEntry*>(
                        g_object_get_data(G_OBJECT(row), "section-entry"));
                    if (entry) self->on_album_played(*entry);
                }),
                this);
            gtk_widget_set_visible(row, TRUE);
            gtk_widget_set_visible(box, TRUE);
            gtk_widget_set_visible(label, TRUE);
            gtk_widget_set_visible(count_label, TRUE);
            gtk_list_box_append(GTK_LIST_BOX(list_box_.get()), row);
        }
    }

    // Artists section.
    add_section("Artists",
                scope_ == SearchScope::All || scope_ == SearchScope::Artists);
    if (scope_ == SearchScope::All || scope_ == SearchScope::Artists) {
        for (const auto& entry : artists_) {
            auto* row = gtk_list_box_row_new();
            gtk_widget_add_css_class(row, "search-section-row");
            auto* box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
            gtk_widget_set_hexpand(box, TRUE);
            auto* label = gtk_label_new(entry.artist.c_str());
            gtk_label_set_xalign(GTK_LABEL(label), 0.0);
            gtk_widget_set_hexpand(label, TRUE);
            auto* count_label = gtk_label_new(
                (std::to_string(entry.track_count) + " tracks").c_str());
            gtk_label_set_xalign(GTK_LABEL(count_label), 1.0);
            gtk_box_append(GTK_BOX(box), label);
            gtk_box_append(GTK_BOX(box), count_label);
            gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), box);
            g_object_set_data(G_OBJECT(row), "search-page", this);
            auto* entry_copy = new ArtistSectionEntry(entry);
            g_object_set_data_full(G_OBJECT(row), "section-entry", entry_copy,
                                   [](gpointer d) {
                                       delete static_cast<ArtistSectionEntry*>(d);
                                   });
            auto* gesture = gtk_gesture_click_new();
            gtk_widget_add_controller(row, GTK_EVENT_CONTROLLER(gesture));
            g_signal_connect(gesture, "pressed", G_CALLBACK(
                +[](GtkGestureClick* gesture, int /*n_press*/, double /*x*/,
                     double /*y*/, gpointer user_data) {
                    auto* self = static_cast<SearchResultsPage*>(user_data);
                    GtkWidget* row = gtk_event_controller_get_widget(
                        GTK_EVENT_CONTROLLER(gesture));
                    auto* entry = static_cast<ArtistSectionEntry*>(
                        g_object_get_data(G_OBJECT(row), "section-entry"));
                    if (entry) self->on_artist_played(*entry);
                }),
                this);
            gtk_widget_set_visible(row, TRUE);
            gtk_widget_set_visible(box, TRUE);
            gtk_widget_set_visible(label, TRUE);
            gtk_widget_set_visible(count_label, TRUE);
            gtk_list_box_append(GTK_LIST_BOX(list_box_.get()), row);
        }
    }
}

void SearchResultsPage::clear_rows() {
    if (!list_box_) return;
    // Use safe helper to avoid invalid sibling pointers after unparenting
    safe_list_box_remove_all(GTK_LIST_BOX(list_box_.get()));
    track_rows_.clear();
}

void SearchResultsPage::show_empty_state(const std::string& message) {
    clear_rows();
    if (empty_title_) {
        gtk_label_set_text(GTK_LABEL(empty_title_.get()), "No results found");
    }
    if (empty_desc_) {
        gtk_label_set_text(GTK_LABEL(empty_desc_.get()), message.c_str());
    }
    set_content(empty_state_.get());
}

void SearchResultsPage::handle_scroll(GtkAdjustment* /*adjustment*/) {
    // All results are loaded up front; no lazy-loading scroll handling needed.
}

size_t SearchResultsPage::track_index_of(const std::string& track_id) const {
    for (size_t i = 0; i < songs_.size(); ++i) {
        if (songs_[i].id == track_id) return i;
    }
    return 0;
}

void SearchResultsPage::on_track_played(const Track& /*track*/, size_t index) {
    if (result_track_ids_.empty()) return;
    if (auto* backend = main_window_->get_backend()) {
        if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
            player->play_tracks(result_track_ids_, index);
        }
    }
}

void SearchResultsPage::on_track_liked(const Track& track, bool /*liked*/) {
    if (library_service_) {
        library_service_->toggle_like(track.id);
    }
}

void SearchResultsPage::set_scope(SearchScope scope) {
    scope_ = scope;
    update_scope_buttons();
    rebuild_list();
}

void SearchResultsPage::update_scope_buttons() {
    auto set_active = [](GtkWidget* btn, bool active) {
        if (!btn) return;
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(btn), active);
    };
    set_active(scope_all_btn_.get(), scope_ == SearchScope::All);
    set_active(scope_songs_btn_.get(), scope_ == SearchScope::Songs);
    set_active(scope_albums_btn_.get(), scope_ == SearchScope::Albums);
    set_active(scope_artists_btn_.get(), scope_ == SearchScope::Artists);
}

void SearchResultsPage::on_scope_all() { set_scope(SearchScope::All); }
void SearchResultsPage::on_scope_songs() { set_scope(SearchScope::Songs); }
void SearchResultsPage::on_scope_albums() { set_scope(SearchScope::Albums); }
void SearchResultsPage::on_scope_artists() { set_scope(SearchScope::Artists); }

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

void SearchResultsPage::on_album_played(const AlbumSectionEntry& entry) {
    auto ids = track_ids_for_album(entry.album);
    if (ids.empty()) return;
    if (auto* backend = main_window_->get_backend()) {
        if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
            player->play_tracks(ids, 0);
        }
    }
}

void SearchResultsPage::on_artist_played(const ArtistSectionEntry& entry) {
    auto ids = track_ids_for_artist(entry.artist);
    if (ids.empty()) return;
    if (auto* backend = main_window_->get_backend()) {
        if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
            player->play_tracks(ids, 0);
        }
    }
}

void SearchResultsPage::refresh() {
    if (!current_query_.empty()) {
        search(current_query_);
    }
}

// ---------------------------------------------------------------------------
// Upload to Cloud dialog
// ---------------------------------------------------------------------------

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

    upload_dialog_ = gtk_dialog_new_with_buttons(
        "Upload to Cloud Library",
        nullptr,
        static_cast<GtkDialogFlags>(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT),
        "_Close", GTK_RESPONSE_CLOSE,
        nullptr);
    gtk_window_set_default_size(GTK_WINDOW(upload_dialog_), 600, 500);
    g_signal_connect(upload_dialog_, "response",
                     G_CALLBACK(+[](GtkDialog*, int response_id,
                                    gpointer user_data) {
                         auto* self = static_cast<SearchResultsPage*>(user_data);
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

    // --- Publish button (no-op now: upload publishes directly) ---
    upload_publish_btn_ = gtk_button_new_with_label("Published to Cloud");
    gtk_widget_add_css_class(upload_publish_btn_, "upload-publish-btn");
    gtk_widget_set_hexpand(upload_publish_btn_, TRUE);
    gtk_widget_set_sensitive(upload_publish_btn_, FALSE);
    gtk_widget_set_visible(upload_publish_btn_, TRUE);
    gtk_box_append(GTK_BOX(content), upload_publish_btn_);

    // --- Status label ---
    upload_status_label_ = gtk_label_new("Ready — nothing saved locally");
    gtk_widget_add_css_class(upload_status_label_, "upload-status");
    gtk_label_set_xalign(GTK_LABEL(upload_status_label_), 0.0);
    gtk_label_set_wrap(GTK_LABEL(upload_status_label_), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(upload_status_label_), PANGO_WRAP_WORD_CHAR);
    gtk_widget_set_hexpand(upload_status_label_, TRUE);
    gtk_widget_set_visible(upload_status_label_, TRUE);
    gtk_box_append(GTK_BOX(content), upload_status_label_);

    gtk_widget_show(upload_dialog_);
}

void SearchResultsPage::on_upload_response(int response_id) {
    if (response_id == GTK_RESPONSE_CLOSE || response_id == GTK_RESPONSE_DELETE_EVENT) {
        gtk_window_close(GTK_WINDOW(upload_dialog_));
        upload_dialog_ = nullptr;
        upload_url_entry_ = nullptr;
        upload_album_check_ = nullptr;
        upload_status_label_ = nullptr;
        upload_download_btn_ = nullptr;
        upload_publish_btn_ = nullptr;
        pending_upload_query_.clear();
        pending_upload_album_ = false;
        // Invalidate any in-flight upload job so its queued log/finish
        // callbacks cannot touch a later dialog instance.
        ++upload_job_generation_;
        // A stale upload idle must not run against the (now-null) dialog
        // widgets once the dialog is closed.
        if (upload_idle_source_id_ != 0) {
            g_source_remove(upload_idle_source_id_);
            upload_idle_source_id_ = 0;
        }
    }
}

void SearchResultsPage::append_upload_log(const std::string& text) {
    if (!upload_status_label_) return;
    std::string current = gtk_label_get_text(GTK_LABEL(upload_status_label_));
    std::string updated = current.empty() ? text : current + "\n" + text;
    // Keep the log from growing without bound
    if (updated.size() > 2000) updated = updated.substr(updated.size() - 2000);
    gtk_label_set_text(GTK_LABEL(upload_status_label_), updated.c_str());
    // Scroll to bottom of the dialog
    if (upload_dialog_) gtk_window_present(GTK_WINDOW(upload_dialog_));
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
        append_upload_log("Error: please enter a URL or search text");
        return;
    }
    size_t end = query.find_last_not_of(" \t\r\n");
    query = query.substr(start, end - start + 1);

    // Remember the query for publishing later
    pending_upload_query_ = query;
    pending_upload_album_ = gtk_toggle_button_get_active(
        GTK_TOGGLE_BUTTON(upload_album_check_));

    gtk_widget_set_sensitive(upload_download_btn_, FALSE);
    gtk_widget_set_sensitive(upload_publish_btn_, FALSE);
    append_upload_log("Uploading to cloud (RAM-only): " + query);

    // Run upload in a background thread so the UI stays responsive.
    // push_media_check --rm stages one FLAC at a time in RAM (/tmp on Arch),
    // uploads it with a hash-verified key, then deletes that track's staging
    // dir immediately — peak RAM is one track, not the whole playlist.
    auto* self = this;
    std::string query_copy = query;
    bool album_mode = pending_upload_album_;
    std::shared_ptr<bool> alive = alive_;
    uint64_t job_generation = ++upload_job_generation_;
    std::thread([self, query_copy, album_mode, alive, job_generation]() {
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
        self->run_upload_command_popen(args, out, err, exit_code, on_output);

        // Marshal results into a heap payload (copied by value) so the idle
        // callback never races on shared members or touches a torn-down page.
        auto* payload = new UploadJobPayload{
            alive, self, job_generation, UploadJobKind::Download,
            std::move(out), std::move(err), exit_code};
        self->upload_idle_source_id_ = g_idle_add_full(
            G_PRIORITY_DEFAULT_IDLE,
            [](gpointer data) -> gboolean {
                auto* p = static_cast<UploadJobPayload*>(data);
                if (!p->alive || !*p->alive ||
                    p->job_generation != p->page->upload_job_generation_) {
                    return G_SOURCE_REMOVE;
                }
                p->page->upload_idle_source_id_ = 0;
                p->page->on_upload_download_finished(p->out, p->err,
                                                     p->exit_code);
                return G_SOURCE_REMOVE;
            },
            payload, free_upload_job);
    }).detach();
}

void SearchResultsPage::on_upload_download_finished(const std::string& out,
                                                     const std::string& err,
                                                     int exit_code) {
    (void)out;
    (void)err; // output was streamed to the dialog as it arrived
    append_upload_log("Upload exit code: " + std::to_string(exit_code));

    // push_media_check --rm streams each track: RAM staging, hash-verified
    // upload, immediate cleanup — nothing saved locally.
    if (exit_code == 0) {
        append_upload_log("Upload complete! File(s) uploaded directly to HF bucket.");
        append_upload_log("Temp staging cleaned up — nothing saved locally.");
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
    if (upload_download_btn_) {
        gtk_widget_set_sensitive(upload_download_btn_, TRUE);
    }
}

void SearchResultsPage::on_search_activated() {
    // Enter/Activate is an explicit search: cancel any pending debounce first.
    cancel_debounce();
    if (!library_service_) return;
    const char* text = gtk_editable_get_text(
        GTK_EDITABLE(search_entry_.get()));
    std::string query = text ? text : "";
    // Trim whitespace; ignore empty queries.
    size_t start = query.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) {
        show_empty_state("Enter a search term");
        return;
    }
    size_t end = query.find_last_not_of(" \t\r\n");
    query = query.substr(start, end - start + 1);
    // Always (re)search on explicit activation: clearing and retyping the same
    // term must run the query again instead of leaving a stale empty state.
    search(query);
}

// ---------------------------------------------------------------------------
// Cloud library browsing (shown when search query is empty)
// ---------------------------------------------------------------------------

void SearchResultsPage::load_cloud_library() {
    if (!backend_controller_) {
        show_cloud_empty_state("Cloud library not configured");
        return;
    }

    auto* remote_service = backend_controller_->get_remote_service();
    if (!remote_service) {
        show_cloud_empty_state("Cloud library not available");
        return;
    }

    // Show loading state immediately (non-blocking).
    clear_rows();
    if (empty_title_) {
        gtk_label_set_text(GTK_LABEL(empty_title_.get()), "Cloud Library");
    }
    if (empty_desc_) {
        gtk_label_set_text(GTK_LABEL(empty_desc_.get()),
                           "Loading cloud library...");
    }
    set_content(empty_state_.get());
    if (query_label_) {
        gtk_label_set_text(GTK_LABEL(query_label_.get()), "Cloud Library");
    }

    std::shared_ptr<bool> alive = alive_;
    const uint64_t generation = ++current_generation_;
    const uint64_t job = ++cloud_job_;
    current_query_.clear();
    cloud_browse_mode_ = true;

    // Create a cancellation token that shares the alive flag.
    auto cancel_flag = std::make_shared<std::atomic<bool>>(false);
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
                // MUST stay local-only (prefetch_art=false). No network on browse path.
                tracks = remote_service->get_all_remote_tracks(500, false, cancel_token);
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

    // Clear prior section data.
    top_results_.clear();
    songs_.clear();
    albums_.clear();
    artists_.clear();
    result_track_ids_.clear();

    if (tracks.empty()) {
        show_cloud_empty_state("No tracks in cloud library");
        return;
    }

    // Full ordered result set.
    result_track_ids_.reserve(tracks.size());
    for (const auto& track : tracks) result_track_ids_.push_back(track.id);

    // Top Results: first 5 most relevant tracks.
    const auto top_count = std::min<size_t>(5, tracks.size());
    top_results_.assign(tracks.begin(), tracks.begin() + static_cast<std::vector<Track>::difference_type>(top_count));

    // Songs: all tracks.
    songs_ = tracks;

    // Albums: unique (album, artist) pairs, in first-appearance order.
    {
        std::unordered_set<std::string> seen_albums;
        for (const auto& track : tracks) {
            if (track.album.empty()) continue;
            std::string key = track.album + "||" + track.artist;
            if (!seen_albums.insert(key).second) continue;
            albums_.push_back(AlbumSectionEntry{track.album, track.artist, 0});
        }
        // Count tracks per album.
        for (auto& a : albums_) {
            a.track_count = static_cast<int>(
                std::count_if(tracks.begin(), tracks.end(),
                              [&a](const Track& t) { return t.album == a.album; }));
        }
    }

    // Artists: unique artists, in first-appearance order, with track count.
    {
        std::unordered_set<std::string> seen_artists;
        for (const auto& track : tracks) {
            if (track.artist.empty()) continue;
            if (!seen_artists.insert(track.artist).second) continue;
            artists_.push_back(ArtistSectionEntry{track.artist, 0});
        }
        for (auto& ar : artists_) {
            ar.track_count = static_cast<int>(
                std::count_if(tracks.begin(), tracks.end(),
                              [&ar](const Track& t) { return t.artist == ar.artist; }));
        }
    }

    rebuild_list();
}

void SearchResultsPage::show_cloud_empty_state(const std::string& message) {
    clear_rows();
    if (empty_title_) {
        gtk_label_set_text(GTK_LABEL(empty_title_.get()), "Cloud Library");
    }
    if (empty_desc_) {
        gtk_label_set_text(GTK_LABEL(empty_desc_.get()), message.c_str());
    }
    set_content(empty_state_.get());
}

} // namespace lollypop
