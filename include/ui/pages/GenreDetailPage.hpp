/**
 * Lollypop C++ - Genre Detail Page
 *
 * Genre hero with the albums and songs that belong to the genre. Mirrors the
 * album/artist detail layout so Play, Shuffle, album tiles, and track rows all
 * share the same interaction model.
 */

#pragma once

#include <gtk/gtk.h>

#include <memory>
#include <string>
#include <vector>

#include "services/ILibraryService.hpp"
#include "types.hpp"
#include "ui/components/LibraryPage.hpp"
#include "ui/components/PageStateHost.hpp"
#include "ui/components/TrackRow.hpp"

namespace lollypop {

class AppleAlbumTile;
class ArtworkView;
class MainWindow;

class GenreDetailPage : public LibraryPage {
public:
    GenreDetailPage(MainWindow* main_window, ILibraryService* library_service);
    ~GenreDetailPage();

    GenreDetailPage(const GenreDetailPage&) = delete;
    GenreDetailPage& operator=(const GenreDetailPage&) = delete;

    GtkWidget* get_widget() const override { return host_.get_widget(); }
    void refresh() override;
    std::string get_page_id() const override { return "genre_detail"; }

    void set_genre(const std::string& genre);

private:
    struct WidgetDeleter {
        void operator()(GtkWidget* w) const {
            if (w) g_object_unref(w);
        }
    };

    PageStateHost host_;
    std::unique_ptr<GtkWidget, WidgetDeleter> widget_;
    std::unique_ptr<GtkWidget, WidgetDeleter> content_box_;
    std::unique_ptr<ArtworkView> artwork_view_;
    std::unique_ptr<GtkWidget, WidgetDeleter> title_label_;
    std::unique_ptr<GtkWidget, WidgetDeleter> meta_label_;
    std::unique_ptr<GtkWidget, WidgetDeleter> albums_flow_box_;
    std::unique_ptr<GtkWidget, WidgetDeleter> no_albums_label_;
    std::unique_ptr<GtkWidget, WidgetDeleter> track_list_box_;
    std::unique_ptr<GtkWidget, WidgetDeleter> no_tracks_label_;

    MainWindow* main_window_;
    ILibraryService* library_service_;
    std::string current_genre_;
    std::vector<std::string> current_track_ids_;
    std::vector<std::unique_ptr<AppleAlbumTile>> album_tiles_;
    std::vector<std::unique_ptr<TrackRow>> track_rows_;

    void setup_ui();
    void populate(const std::vector<Track>& tracks,
                  const std::vector<Album>& albums);
    void populate_albums(const std::vector<Album>& albums);
    void populate_tracks(const std::vector<Track>& tracks);
    void on_track_played(const Track& track, size_t index);
    void on_track_liked(const Track& track, bool liked);
    void on_play_genre();
    void on_shuffle_genre();
    void on_album_played(const Album& album);
    void on_album_play_toggled(const Album& album);
    void on_album_clicked(const Album& album);

    static void on_play_trampoline(GtkButton* button, gpointer user_data);
    static void on_shuffle_trampoline(GtkButton* button, gpointer user_data);
};

} // namespace lollypop
