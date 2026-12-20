/**
 * Lollypop C++ - Search Results Page Implementation
 * Worker-thread search with generation checks and main-thread application.
 */

#include "ui/pages/SearchResultsPage.hpp"
#include "main_window.hpp"
#include "services/IPlayerService.hpp"
#include "util/accessibility.hpp"
#include "util/safe_gtk.hpp"

#include <gtk/gtk.h>
#include <algorithm>
#include <iostream>
#include <mutex>
#include <thread>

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

} // namespace

SearchResultsPage::SearchResultsPage(MainWindow* main_window,
                                     ILibraryService* library_service)
    : main_window_(main_window), library_service_(library_service) {
    setup_ui();
}

SearchResultsPage::~SearchResultsPage() {
    *alive_ = false;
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
                         const char* text = gtk_editable_get_text(
                             GTK_EDITABLE(entry));
                         if (!text || *text == '\0') {
                             self->on_search_activated();
                         }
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

    GtkWidget* empty_title = gtk_label_new("No results found");
    gtk_widget_add_css_class(empty_title, "empty-state-title");
    gtk_label_set_xalign(GTK_LABEL(empty_title), 0.5);
    gtk_widget_set_halign(empty_title, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(empty_title, TRUE);
    gtk_box_append(GTK_BOX(empty_state_.get()), empty_title);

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

void SearchResultsPage::search(const std::string& query, uint64_t generation) {
    current_query_ = query;
    current_generation_ = generation;
    clear_rows();
    remaining_tracks_.clear();
    result_track_ids_.clear();
    loaded_count_ = 0;
    total_count_ = 0;

    // Keep the search entry in sync with the query being executed.
    if (search_entry_) {
        gtk_editable_set_text(GTK_EDITABLE(search_entry_.get()),
                                  query.c_str());
    }

    if (query_label_) {
        const std::string label = query.empty()
            ? std::string()
            : "Results for \"" + query + "\"";
        gtk_label_set_text(GTK_LABEL(query_label_.get()), label.c_str());
    }

    if (!library_service_) return;

    if (query.empty()) {
        show_empty_state("Enter a search term");
        return;
    }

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

    std::thread([service, alive, self, generation, query]() {
        std::vector<Track> tracks;
        {
            std::lock_guard<std::mutex> lock(g_search_mutex);
            if (!alive || !*alive) return;  // FE-4: page/service torn down
            tracks = service->search_tracks(query);
        }

        auto* payload = new SearchResultPayload{
            alive, self, generation, std::move(tracks)};
        g_idle_add_full(
            G_PRIORITY_DEFAULT_IDLE,
            [](gpointer data) -> gboolean {
                auto* p = static_cast<SearchResultPayload*>(data);
                if (p->alive && *p->alive && p->page) {
                    p->page->apply_search_results(p->generation,
                                                  std::move(p->tracks));
                }
                return G_SOURCE_REMOVE;
            },
            payload, free_search_result);
    }).detach();
}

void SearchResultsPage::apply_search_results(uint64_t generation,
                                             std::vector<Track>&& tracks) {
    if (generation != current_generation_) return;  // Stale result

    total_count_ = tracks.size();
    if (tracks.empty()) {
        show_empty_state("No results found for \"" + current_query_ + "\"");
        return;
    }

    // Keep the full result order, including pages not loaded yet, so any row
    // click seeds the queue with the rest of the search results.
    result_track_ids_.clear();
    result_track_ids_.reserve(tracks.size());
    for (const auto& track : tracks) result_track_ids_.push_back(track.id);

    size_t first = std::min(PAGE_SIZE, tracks.size());
    std::vector<Track> page(tracks.begin(), tracks.begin() + first);
    remaining_tracks_.assign(tracks.begin() + first, tracks.end());
    append_tracks(std::move(page));
}

void SearchResultsPage::append_tracks(std::vector<Track>&& tracks) {
    if (tracks.empty()) return;

    set_content(list_box_.get());

    for (size_t i = 0; i < tracks.size(); ++i) {
        const size_t index = loaded_count_ + i;
        auto row = std::make_unique<TrackRow>(
            main_window_, tracks[i], static_cast<int>(index + 1));
        row->set_play_callback(
            [this, index](const Track& t) { on_track_played(t, index); });
        row->set_like_callback(
            [this](const Track& t, bool liked) { on_track_liked(t, liked); });

        GtkWidget* w = row->get_widget();
        safe_list_box_append(GTK_LIST_BOX(list_box_.get()), w);
        track_rows_.push_back(std::move(row));
    }
    loaded_count_ += tracks.size();
}

void SearchResultsPage::clear_rows() {
    if (!list_box_) return;
    // Use safe helper to avoid invalid sibling pointers after unparenting
    safe_list_box_remove_all(GTK_LIST_BOX(list_box_.get()));
    track_rows_.clear();
}

void SearchResultsPage::show_empty_state(const std::string& message) {
    clear_rows();
    if (empty_desc_) {
        gtk_label_set_text(GTK_LABEL(empty_desc_.get()), message.c_str());
    }
    set_content(empty_state_.get());
}

void SearchResultsPage::load_more() {
    if (loaded_count_ >= total_count_ || remaining_tracks_.empty()) return;

    size_t take = std::min(PAGE_SIZE, remaining_tracks_.size());
    std::vector<Track> batch(remaining_tracks_.begin(),
                             remaining_tracks_.begin() + take);
    remaining_tracks_.erase(remaining_tracks_.begin(),
                            remaining_tracks_.begin() + take);
    append_tracks(std::move(batch));
}

void SearchResultsPage::handle_scroll(GtkAdjustment* adjustment) {
    if (!adjustment) return;
    double value = gtk_adjustment_get_value(adjustment);
    double upper = gtk_adjustment_get_upper(adjustment);
    double page_size = gtk_adjustment_get_page_size(adjustment);
    if (value + page_size >= upper - 240.0) {
        load_more();
    }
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

void SearchResultsPage::refresh() {
    if (!current_query_.empty()) {
        search(current_query_, ++current_generation_);
    }
}

// ---------------------------------------------------------------------------
// Upload to Cloud dialog
// ---------------------------------------------------------------------------

namespace {

std::string extension_dir() {
    if (const char* env = g_getenv("MUSIC_EXTENSION_DIR")) {
        return env;
    }
    const char* home = g_get_home_dir();
    return std::string(home) + "/Projects/lollypop-extension";
}

std::string venv_python() {
    return extension_dir() + "/.venv/bin/python";
}

std::string download_script() {
    return extension_dir() + "/backend/download.py";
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

    // --- Download button ---
    upload_download_btn_ = gtk_button_new_with_label("Download Locally");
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

    // --- Downloaded paths list ---
    GtkWidget* paths_label = gtk_label_new("Downloaded files");
    gtk_widget_add_css_class(paths_label, "caption");
    gtk_label_set_xalign(GTK_LABEL(paths_label), 0.0);
    gtk_widget_set_visible(paths_label, TRUE);
    gtk_box_append(GTK_BOX(content), paths_label);

    GtkWidget* scrolled = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scrolled),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_hexpand(scrolled, TRUE);
    gtk_widget_set_vexpand(scrolled, FALSE);
    gtk_widget_set_size_request(scrolled, -1, 120);
    gtk_widget_set_visible(scrolled, TRUE);
    gtk_box_append(GTK_BOX(content), scrolled);

    upload_path_list_ = gtk_list_box_new();
    gtk_widget_set_hexpand(upload_path_list_, TRUE);
    gtk_widget_set_visible(upload_path_list_, TRUE);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scrolled),
                                  upload_path_list_);

    // --- Publish button ---
    upload_publish_btn_ = gtk_button_new_with_label("Publish to Cloud");
    gtk_widget_add_css_class(upload_publish_btn_, "upload-publish-btn");
    gtk_widget_set_hexpand(upload_publish_btn_, TRUE);
    gtk_widget_set_sensitive(upload_publish_btn_, FALSE);
    gtk_widget_set_visible(upload_publish_btn_, TRUE);
    g_signal_connect(upload_publish_btn_, "clicked",
                     G_CALLBACK(+[](GtkButton*, gpointer user_data) {
                         auto* self = static_cast<SearchResultsPage*>(user_data);
                         self->on_upload_publish();
                     }),
                     this);
    gtk_box_append(GTK_BOX(content), upload_publish_btn_);

    // --- Status label ---
    upload_status_label_ = gtk_label_new("Ready");
    gtk_widget_add_css_class(upload_status_label_, "upload-status");
    gtk_label_set_xalign(GTK_LABEL(upload_status_label_), 0.0);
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
        upload_path_list_ = nullptr;
        upload_status_label_ = nullptr;
        upload_download_btn_ = nullptr;
        upload_publish_btn_ = nullptr;
        downloaded_paths_.clear();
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

    gboolean ok = g_spawn_sync(nullptr, argv.data(), nullptr,
                               static_cast<GSpawnFlags>(G_SPAWN_SEARCH_PATH | G_SPAWN_DO_NOT_REAP_CHILD),
                               nullptr, nullptr,
                               &stdout_str, &stderr_str, &status, nullptr);

    if (ok) {
        out = stdout_str ? stdout_str : "";
        err = stderr_str ? stderr_str : "";
        exit_code = g_spawn_check_wait_status(status, nullptr) ? 0 : 1;
        g_free(stdout_str);
        g_free(stderr_str);
    } else {
        out = "";
        err = "failed to spawn process";
        exit_code = 127;
    }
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

    gtk_widget_set_sensitive(upload_download_btn_, FALSE);
    append_upload_log("Downloading: " + query);

    // Run download in a background thread so the UI stays responsive.
    auto* self = this;
    std::string query_copy = query;
    bool album_mode = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(upload_album_check_));
    std::thread([self, query_copy, album_mode]() {
        std::vector<std::string> args;
        args.push_back(venv_python());
        args.push_back(download_script());
        if (album_mode) {
            args.push_back("--album");
        }
        args.push_back(query_copy);

        std::string out, err;
        int exit_code = 0;
        self->run_upload_command(args, out, err, exit_code);

        // Marshal back to the main thread to update the UI.
        self->idle_out_ = out;
        self->idle_err_ = err;
        self->idle_exit_code_ = exit_code;
        g_idle_add_full(G_PRIORITY_DEFAULT_IDLE,
            [](gpointer data) -> gboolean {
                auto* s = static_cast<SearchResultsPage*>(data);
                s->on_upload_download_finished(s->idle_out_, s->idle_err_,
                                                s->idle_exit_code_);
                return G_SOURCE_REMOVE;
            },
            self, nullptr);
    }).detach();
}

void SearchResultsPage::on_upload_download_finished(const std::string& out,
                                                     const std::string& err,
                                                     int exit_code) {
    append_upload_log("Exit code: " + std::to_string(exit_code));
    if (!out.empty()) append_upload_log("STDOUT:\n" + out);
    if (!err.empty()) append_upload_log("STDERR:\n" + err);

    // Parse downloaded paths from output: look for .flac paths
    downloaded_paths_.clear();
    size_t pos = 0;
    while ((pos = out.find(".flac", pos)) != std::string::npos) {
        size_t path_start = out.rfind("/", pos);
        if (path_start != std::string::npos) {
            std::string path = out.substr(path_start, pos - path_start + 5);
            bool found = false;
            for (const auto& p : downloaded_paths_) {
                if (p == path) { found = true; break; }
            }
            if (!found) downloaded_paths_.push_back(path);
        }
        pos += 5;
    }

    // Refresh the path list
    gtk_list_box_remove_all(GTK_LIST_BOX(upload_path_list_));
    for (const auto& path : downloaded_paths_) {
        GtkWidget* row = gtk_list_box_row_new();
        gtk_widget_set_hexpand(row, TRUE);
        gtk_widget_set_visible(row, TRUE);
        GtkWidget* label = gtk_label_new(path.c_str());
        gtk_widget_set_hexpand(label, TRUE);
        gtk_label_set_xalign(GTK_LABEL(label), 0.0);
        gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_MIDDLE);
        gtk_widget_set_visible(label, TRUE);
        gtk_box_append(GTK_BOX(row), label);
        gtk_list_box_append(GTK_LIST_BOX(upload_path_list_), row);
    }

    gtk_widget_set_sensitive(upload_publish_btn_, !downloaded_paths_.empty());
    gtk_widget_set_sensitive(upload_download_btn_, TRUE);

    if (exit_code == 0 && !downloaded_paths_.empty()) {
        append_upload_log("Download complete. " +
                          std::to_string(downloaded_paths_.size()) +
                          " file(s) ready to publish.");
    } else if (exit_code != 0) {
        append_upload_log("Download failed or produced no files.");
    }
}

void SearchResultsPage::on_upload_publish() {
    if (downloaded_paths_.empty()) return;

    gtk_widget_set_sensitive(upload_publish_btn_, FALSE);
    append_upload_log("Publishing " +
                      std::to_string(downloaded_paths_.size()) +
                      " file(s) to cloud...");

    // Run publish in a background thread so the UI stays responsive.
    auto* self = this;
    std::vector<std::string> paths_copy = downloaded_paths_;
    std::thread([self, paths_copy]() {
        std::vector<std::string> args;
        args.push_back(venv_python());
        args.push_back(download_script());
        args.push_back("publish");
        args.push_back("--publish");
        for (const auto& p : paths_copy) {
            args.push_back(p);
        }

        std::string out, err;
        int exit_code = 0;
        self->run_upload_command(args, out, err, exit_code);

        self->idle_out_ = out;
        self->idle_err_ = err;
        self->idle_exit_code_ = exit_code;
        g_idle_add_full(G_PRIORITY_DEFAULT_IDLE,
            [](gpointer data) -> gboolean {
                auto* s = static_cast<SearchResultsPage*>(data);
                s->on_upload_publish_finished(s->idle_out_, s->idle_err_,
                                               s->idle_exit_code_);
                return G_SOURCE_REMOVE;
            },
            self, nullptr);
    }).detach();
}

void SearchResultsPage::on_upload_publish_finished(const std::string& out,
                                                    const std::string& err,
                                                    int exit_code) {
    append_upload_log("Publish exit code: " + std::to_string(exit_code));
    if (!out.empty()) append_upload_log("STDOUT:\n" + out);
    if (!err.empty()) append_upload_log("STDERR:\n" + err);

    if (exit_code == 0) {
        append_upload_log("Publish complete! Refreshing search results...");
        // Refresh the current search to show newly published cloud tracks
        if (!current_query_.empty()) {
            search(current_query_, ++current_generation_);
        }
        // Clear the download list after successful publish
        downloaded_paths_.clear();
        gtk_list_box_remove_all(GTK_LIST_BOX(upload_path_list_));
        gtk_widget_set_sensitive(upload_publish_btn_, FALSE);
    } else {
        append_upload_log("Publish failed.");
        gtk_widget_set_sensitive(upload_publish_btn_, TRUE);
    }
}

void SearchResultsPage::on_search_activated() {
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
    if (query == current_query_) return;
    search(query, ++current_generation_);
}

} // namespace lollypop
