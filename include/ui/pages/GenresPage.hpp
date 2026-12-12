/**
 * Lollypop C++ - Genres Page
 *
 * Grid of genres derived from actual library metadata (plan Section 5.6).
 * Each tile shows the genre, its album/song counts, and can play the genre or
 * open the genre detail page. Selecting a genre opens its albums and songs.
 */

#pragma once

#include <gtk/gtk.h>

#include <memory>
#include <string>
#include <vector>

#include "services/ILibraryService.hpp"
#include "types.hpp"
#include "ui/components/AppleAlbumTile.hpp"
#include "ui/components/LibraryPage.hpp"
#include "ui/components/PageStateHost.hpp"

namespace lollypop {

class MainWindow;

class GenresPage : public LibraryPage {
public:
    GenresPage(MainWindow* main_window, ILibraryService* library_service);
    ~GenresPage();

    GenresPage(const GenresPage&) = delete;
    GenresPage& operator=(const GenresPage&) = delete;

    GtkWidget* get_widget() const override { return host_.get_widget(); }
    void refresh() override;
    std::string get_page_id() const override { return "genres"; }

private:
    struct WidgetDeleter {
        void operator()(GtkWidget* w) const {
            if (w) g_object_unref(w);
        }
    };

    PageStateHost host_;
    std::unique_ptr<GtkWidget, WidgetDeleter> content_box_;
    std::unique_ptr<GtkWidget, WidgetDeleter> subtitle_label_;
    std::unique_ptr<GtkWidget, WidgetDeleter> grid_;
    std::vector<std::unique_ptr<AppleAlbumTile>> tiles_;

    MainWindow* main_window_;
    ILibraryService* library_service_;

    void setup_ui();
    void populate(const std::vector<Album>& genres);
    void on_genre_played(const Album& genre);
    void on_genre_play_toggled(const Album& genre);
    void on_genre_clicked(const Album& genre);
};

} // namespace lollypop
