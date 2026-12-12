/**
 * Lollypop C++ - Playlist Detail Page
 *
 * One playlist: name/count header, Play/Shuffle/Rename actions, and its
 * tracks as TrackRows with the playlist as the playback queue.
 */

#pragma once

#include <gtk/gtk.h>
#include <memory>
#include <string>
#include <vector>

#include "ui/components/LibraryPage.hpp"
#include "ui/components/TrackRow.hpp"
#include "services/ILibraryService.hpp"
#include "types.hpp"

namespace lollypop {

class MainWindow;

class PlaylistDetailPage : public LibraryPage {
public:
    PlaylistDetailPage(MainWindow* main_window, ILibraryService* library_service);
    ~PlaylistDetailPage() override = default;

    PlaylistDetailPage(const PlaylistDetailPage&) = delete;
    PlaylistDetailPage& operator=(const PlaylistDetailPage&) = delete;

    GtkWidget* get_widget() const override { return root_.get(); }
    void refresh() override;
    std::string get_page_id() const override { return "playlist_detail"; }

    void set_playlist(const std::string& playlist_id);

private:
    struct WidgetDeleter {
        void operator()(GtkWidget* w) const {
            if (w) g_object_unref(w);
        }
    };

    std::unique_ptr<GtkWidget, WidgetDeleter> root_;
    std::unique_ptr<GtkWidget, WidgetDeleter> title_label_;
    std::unique_ptr<GtkWidget, WidgetDeleter> subtitle_label_;
    std::unique_ptr<GtkWidget, WidgetDeleter> actions_box_;
    std::unique_ptr<GtkWidget, WidgetDeleter> list_box_;
    std::unique_ptr<GtkWidget, WidgetDeleter> empty_label_;

    MainWindow* main_window_;
    ILibraryService* library_service_;
    std::string playlist_id_;
    Playlist playlist_;
    std::vector<std::string> track_ids_;
    std::vector<std::unique_ptr<TrackRow>> track_rows_;

    void setup_ui();
    void populate(const std::vector<Track>& tracks);
    void on_play_clicked();
    void on_shuffle_clicked();
    void on_track_played(const Track& track, size_t index);
    void on_track_liked(const Track& track, bool liked);

    static void on_play_button_clicked(GtkButton* button, gpointer user_data);
    static void on_shuffle_button_clicked(GtkButton* button, gpointer user_data);
    static void on_rename_button_clicked(GtkButton* button, gpointer user_data);
};

} // namespace lollypop
