/**
 * Lollypop C++ - Songs Page
 *
 * Sortable multi-column song table using GtkListBox with TrackRow components.
 * Sorting is database-backed via ILibraryService (plan Section 5.7).
 * Lazy loading with batched retrieval for large libraries.
 */

#pragma once

#include <gtk/gtk.h>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include <mutex>

#include "ui/components/LibraryPage.hpp"
#include "ui/components/PageStateHost.hpp"
#include "ui/components/TrackListMetrics.hpp"
#include "ui/components/TrackRow.hpp"
#include "services/ILibraryService.hpp"

namespace lollypop {

class MainWindow;

class SongsPage : public LibraryPage {
public:
    SongsPage(MainWindow* main_window, ILibraryService* library_service);
    ~SongsPage();

    SongsPage(const SongsPage&) = delete;
    SongsPage& operator=(const SongsPage&) = delete;

    GtkWidget* get_widget() const override { return host_.get_widget(); }
    GtkWidget* get_header_widget() const { return header_box_.get(); }
    void reattach_header();
    void refresh() override;
    std::string get_page_id() const override { return "songs"; }
    void set_genre_filter(const std::string& genre);
    void handle_scroll(GtkAdjustment* adjustment);

private:
    struct WidgetDeleter {
        void operator()(GtkWidget* w) const {
            if (w) g_object_unref(w);
        }
    };

    // Optional table columns; Title is always shown.
    struct ColumnVisibility {
        bool artist = true;
        bool album = true;
        bool year = false;
        bool genre = false;
        bool date_added = true;
        bool duration = false;
        bool play_count = true;
        bool favourite = true;
    };

    enum class ColumnToggle {
        Artist,
        Album,
        Year,
        Genre,
        DateAdded,
        Duration,
        PlayCount,
        Favourite,
    };

    PageStateHost host_;
    std::unique_ptr<GtkWidget, WidgetDeleter> widget_;  // Box (content: header + ListBox)
    std::unique_ptr<GtkWidget, WidgetDeleter> header_box_;  // sticky: filter row + sort row
    std::unique_ptr<GtkWidget, WidgetDeleter> filter_box_;  // inside header_box_ (sticky)
    std::unique_ptr<GtkWidget, WidgetDeleter> columns_box_;  // sortable column labels
    // Resizable sort-header buttons in display order (owned by columns_box_).
    std::vector<std::pair<GtkWidget*, TrackColumnRole>> header_columns_;
    std::unique_ptr<GtkWidget, WidgetDeleter> list_box_;

    MainWindow* main_window_;
    ILibraryService* library_service_;
    std::vector<std::unique_ptr<TrackRow>> track_rows_;
    std::vector<std::string> sorted_ids_;
    std::string sort_column_ = "title";
    bool sort_ascending_ = true;
    std::string genre_filter_;
    ColumnVisibility visible_columns_;
    // Genre picker: menu button + popover (search entry + counted rows).
    // All owned by filter_box_/the popover, hence raw pointers.
    GtkWidget* genre_button_ = nullptr;
    GtkWidget* genre_button_label_ = nullptr;
    GtkWidget* genre_popover_ = nullptr;
    GtkWidget* genre_search_ = nullptr;
    GtkWidget* genre_list_ = nullptr;
    GtkWidget* genre_clear_button_ = nullptr;
    GtkWidget* genre_count_label_ = nullptr;
    GSimpleActionGroup* columns_group_ = nullptr;  // owned by column menu button
    int genre_total_tracks_ = 0;
    uint64_t generation_ = 0;
    bool loading_ = false;
    size_t loaded_count_ = 0;
    size_t total_count_ = 0;
    static constexpr size_t PAGE_SIZE = track_list_metrics::kPageSize;

    // reload() calls load_page(); both take this lock, so it must be recursive.
    std::recursive_mutex load_mutex_;
    std::mutex ids_mutex_;

    void setup_ui();
    void create_header();
    void rebuild_genre_filter();
    void refresh_genre_rows();
    void apply_genre_search();
    GtkWidget* make_genre_row(const std::string& value, const std::string& label,
                              int count);
    void update_filter_controls();
    void load_songs_state();
    void save_songs_state();
    void rebuild_header_columns();
    void add_column_menu_button(GtkWidget* box);
    TrackRowOptions row_options() const;
    void reload();
    void load_page(size_t start);
    void append_tracks(std::vector<Track>&& tracks);
    void sort_by_field(const char* field);

    void on_track_played(const Track& track);
    void on_track_liked(const Track& track, bool liked);

    static void on_sort_column_clicked(GtkButton* button, gpointer user_data);
    static void on_column_resize_begin(GtkGestureDrag* gesture, double start_x,
                                       double start_y, gpointer user_data);
    static void on_column_resize_update(GtkGestureDrag* gesture,
                                        double offset_x, double offset_y,
                                        gpointer user_data);
    static void on_column_resize_end(GtkGestureDrag* gesture, double offset_x,
                                     double offset_y, gpointer user_data);
    static void on_column_resize_motion(GtkEventControllerMotion* controller,
                                        double x, double y, gpointer user_data);
    static void on_column_action(GSimpleAction* action, GVariant* parameter,
                                 gpointer user_data);
    static void on_scroll_changed(GtkAdjustment* adjustment, gpointer user_data);
    static void on_genre_row_clicked(GtkButton* button, gpointer user_data);
    static void on_genre_search_changed(GtkSearchEntry* entry, gpointer user_data);
    static void on_genre_popover_shown(GtkWidget* widget, gpointer user_data);
    static void on_genre_clear_clicked(GtkButton* button, gpointer user_data);
};

} // namespace lollypop