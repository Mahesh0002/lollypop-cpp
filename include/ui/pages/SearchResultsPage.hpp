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
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "ui/components/LibraryPage.hpp"
#include "ui/components/TrackListMetrics.hpp"
#include "ui/components/TrackRow.hpp"
#include "services/ILibraryService.hpp"

namespace lollypop {

class MainWindow;
class BackendController;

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

    void search(const std::string& query);
    // Called by MiddleLibrary when the shared scroller moves.
    void handle_scroll(GtkAdjustment* adjustment);
    // Load cloud library content (shown when search query is empty).
    void load_cloud_library();

private:
    enum class SearchScope { All, Songs, Albums, Artists };

    struct AlbumSectionEntry {
        std::string album;
        std::string artist;
        int track_count = 0;
    };

    struct ArtistSectionEntry {
        std::string artist;
        int track_count = 0;
    };

    struct WidgetDeleter {
        void operator()(GtkWidget* w) const {
            if (w) g_object_unref(w);
        }
    };

    std::unique_ptr<GtkWidget, WidgetDeleter> widget_;
    std::unique_ptr<GtkWidget, WidgetDeleter> header_box_;
    std::unique_ptr<GtkWidget, WidgetDeleter> content_area_;
    std::unique_ptr<GtkWidget, WidgetDeleter> list_box_;
    std::unique_ptr<GtkWidget, WidgetDeleter> search_entry_;
    std::unique_ptr<GtkWidget, WidgetDeleter> query_label_;
    std::unique_ptr<GtkWidget, WidgetDeleter> upload_button_;
    std::unique_ptr<GtkWidget, WidgetDeleter> empty_state_;
    std::unique_ptr<GtkWidget, WidgetDeleter> empty_title_;
    std::unique_ptr<GtkWidget, WidgetDeleter> empty_desc_;

    // Scope filter chips (All / Songs / Albums / Artists).
    std::unique_ptr<GtkWidget, WidgetDeleter> scope_box_;
    std::unique_ptr<GtkWidget, WidgetDeleter> scope_all_btn_;
    std::unique_ptr<GtkWidget, WidgetDeleter> scope_songs_btn_;
    std::unique_ptr<GtkWidget, WidgetDeleter> scope_albums_btn_;
    std::unique_ptr<GtkWidget, WidgetDeleter> scope_artists_btn_;

    // Upload dialog widgets
    GtkWidget* upload_dialog_ = nullptr;
    GtkWidget* upload_url_entry_ = nullptr;
    GtkWidget* upload_album_check_ = nullptr;
    GtkWidget* upload_status_label_ = nullptr;
    GtkWidget* upload_download_btn_ = nullptr;
    GtkWidget* upload_publish_btn_ = nullptr;

    std::string pending_upload_query_;
    bool pending_upload_album_ = false;

    // Upload job generation: lets a stale idle callback (from a job started
    // before the dialog was closed/re-opened) detect that it no longer
    // applies to the current dialog.
    std::atomic<uint64_t> upload_job_generation_{0};
    guint upload_idle_source_id_ = 0;

    MainWindow* main_window_;
    ILibraryService* library_service_;
    BackendController* backend_controller_ = nullptr;
    std::vector<std::unique_ptr<TrackRow>> track_rows_;
    std::vector<std::string> result_track_ids_;
    std::string current_query_;
    uint64_t current_generation_ = 0;

    // Sectioned result data (populated by apply_sectioned_results).
    std::vector<Track> top_results_;   // first N most-relevant tracks
    std::vector<Track> songs_;         // all tracks
    std::vector<AlbumSectionEntry> albums_;   // unique (album, artist) pairs
    std::vector<ArtistSectionEntry> artists_; // unique artists + track count
    SearchScope scope_ = SearchScope::All;

    // Debounce: pending query text and the GLib timeout source id.
    std::string pending_query_;
    guint debounce_source_id_ = 0;

    // Plain C++ object: GWeakRef must not be used on `this`. Main-thread
    // callbacks test the token before touching the page.
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
    guint idle_source_id_ = 0;

    // Cloud library browse: owned joinable worker (never detached).
    std::mutex cloud_worker_mutex_;
    std::thread cloud_worker_;
    std::atomic<uint64_t> cloud_job_{0};
    bool cloud_browse_mode_ = false;

    void setup_ui();
    void setup_search_header();
    void set_content(GtkWidget* child);
    void apply_sectioned_results(uint64_t generation, std::vector<Track>&& tracks);
    void rebuild_list();
    void clear_rows();
    size_t track_index_of(const std::string& track_id) const;
    void show_empty_state(const std::string& message);

    void on_track_played(const Track& track, size_t index);
    void on_track_liked(const Track& track, bool liked);
    void on_album_played(const AlbumSectionEntry& entry);
    void on_artist_played(const ArtistSectionEntry& entry);
    void on_search_activated();
    void on_scope_all();
    void on_scope_songs();
    void on_scope_albums();
    void on_scope_artists();
    void set_scope(SearchScope scope);
    void update_scope_buttons();

    // Debounce: returns G_SOURCE_REMOVE after firing a single search.
    static gboolean on_debounce_timeout(gpointer data);
    void cancel_debounce();

    std::vector<std::string> track_ids_for_album(
        const std::string& album_name) const;
    std::vector<std::string> track_ids_for_artist(
        const std::string& artist_name) const;

    void on_upload_clicked();
    void on_upload_download();
    void on_upload_download_finished(const std::string& out,
                                     const std::string& err, int exit_code);
    void on_upload_response(int response_id);
    void run_upload_command(const std::vector<std::string>& args,
                            std::string& out, std::string& err, int& exit_code);
    void run_upload_command_popen(
        const std::vector<std::string>& args,
        std::string& out, std::string& err, int& exit_code,
        const std::function<void(const std::string&)>& on_output = {});
    void append_upload_log(const std::string& text);

    // Cloud library browsing (shown when search query is empty).
    void apply_cloud_library_results(uint64_t generation,
                                     std::vector<Track>&& tracks);
    void show_cloud_empty_state(const std::string& message);
};

} // namespace lollypop
