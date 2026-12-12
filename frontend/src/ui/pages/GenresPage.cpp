/**
 * Lollypop C++ - Genres Page Implementation
 */

#include "ui/pages/GenresPage.hpp"
#include "main_window.hpp"
#include "panels/middle_library.hpp"
#include "services/IPlayerService.hpp"
#include "util/safe_gtk.hpp"

#include <gtk/gtk.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <unordered_set>

namespace lollypop {

namespace {

constexpr int kTileSize = 180;
constexpr int kMinColumns = 3;
constexpr int kMaxColumns = 8;
constexpr int kRowGap = 20;
constexpr int kColumnGap = 12;

std::string album_artist_for(const Track& track) {
    return track.album_artist.empty() ? track.artist : track.album_artist;
}

} // namespace

GenresPage::GenresPage(MainWindow* main_window, ILibraryService* library_service)
    : host_("view-list-symbolic", "No genres yet",
            "Add music with genre tags to see genres here.",
            "Genres unavailable",
            "The library could not be loaded. Try again.",
            [this] { refresh(); }),
      main_window_(main_window), library_service_(library_service) {
    setup_ui();
}

GenresPage::~GenresPage() = default;

void GenresPage::setup_ui() {
    content_box_.reset(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0));
    g_object_ref_sink(content_box_.get());
    gtk_widget_add_css_class(content_box_.get(), "genres-page");
    gtk_widget_set_hexpand(content_box_.get(), TRUE);
    gtk_widget_set_vexpand(content_box_.get(), FALSE);
    gtk_widget_set_visible(content_box_.get(), TRUE);

    GtkWidget* header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 16);
    gtk_widget_add_css_class(header, "genres-page-header");
    gtk_widget_set_hexpand(header, TRUE);
    gtk_widget_set_visible(header, TRUE);

    GtkWidget* title_block = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_hexpand(title_block, TRUE);
    gtk_widget_set_halign(title_block, GTK_ALIGN_FILL);
    gtk_widget_set_valign(title_block, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(title_block, TRUE);

    GtkWidget* title = gtk_label_new("Genres");
    gtk_widget_add_css_class(title, "page-title");
    gtk_label_set_xalign(GTK_LABEL(title), 0.0);
    gtk_widget_set_halign(title, GTK_ALIGN_START);
    gtk_widget_set_visible(title, TRUE);
    gtk_box_append(GTK_BOX(title_block), title);

    subtitle_label_.reset(gtk_label_new(""));
    g_object_ref_sink(subtitle_label_.get());
    gtk_widget_add_css_class(subtitle_label_.get(), "page-subtitle");
    gtk_label_set_xalign(GTK_LABEL(subtitle_label_.get()), 0.0);
    gtk_widget_set_halign(subtitle_label_.get(), GTK_ALIGN_START);
    gtk_widget_set_visible(subtitle_label_.get(), TRUE);
    gtk_box_append(GTK_BOX(title_block), subtitle_label_.get());

    gtk_box_append(GTK_BOX(header), title_block);
    gtk_box_append(GTK_BOX(content_box_.get()), header);

    grid_.reset(gtk_flow_box_new());
    g_object_ref_sink(grid_.get());
    gtk_widget_add_css_class(grid_.get(), "genres-grid");
    // Fixed-size tiles; the grid cell matches the artwork instead of
    // stretching it to an equal column width.
    gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(grid_.get()), FALSE);
    gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(grid_.get()),
                                           kMinColumns);
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(grid_.get()),
                                           kMaxColumns);
    gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(grid_.get()), kRowGap);
    gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(grid_.get()), kColumnGap);
    gtk_widget_set_hexpand(grid_.get(), TRUE);
    gtk_widget_set_halign(grid_.get(), GTK_ALIGN_FILL);
    gtk_widget_set_vexpand(grid_.get(), FALSE);
    gtk_widget_set_visible(grid_.get(), TRUE);
    gtk_box_append(GTK_BOX(content_box_.get()), grid_.get());

    host_.set_content(content_box_.get());
}

void GenresPage::refresh() {
    safe_flow_box_remove_all(GTK_FLOW_BOX(grid_.get()));
    tiles_.clear();

    if (!library_service_) {
        host_.show_error();
        return;
    }

    const auto genres = library_service_->get_all_genres();
    if (genres.empty()) {
        host_.show_empty();
        return;
    }

    std::vector<Album> entries;
    entries.reserve(genres.size());
    for (const auto& genre : genres) {
        const auto tracks = library_service_->get_tracks_by_genre(genre);
        if (tracks.empty()) continue;

        std::unordered_set<std::string> albums;
        std::string artwork_path;
        Album entry;
        entry.id = "genre:" + genre;
        entry.title = genre;
        entry.track_ids.reserve(tracks.size());

        for (const auto& track : tracks) {
            albums.insert(track.album + '\x1f' + album_artist_for(track));
            entry.track_ids.push_back(track.id);
            if (artwork_path.empty()) artwork_path = track.artwork_path;
        }

        char meta[96];
        std::snprintf(meta, sizeof(meta), "%zu album%s  •  %zu song%s",
                      albums.size(), albums.size() == 1 ? "" : "s",
                      tracks.size(), tracks.size() == 1 ? "" : "s");
        entry.artist = meta;
        entry.artwork_path = artwork_path;
        entries.push_back(std::move(entry));
    }

    if (entries.empty()) {
        host_.show_empty();
        return;
    }

    char subtitle[48];
    std::snprintf(subtitle, sizeof(subtitle), "%zu genre%s", entries.size(),
                  entries.size() == 1 ? "" : "s");
    gtk_label_set_text(GTK_LABEL(subtitle_label_.get()), subtitle);

    host_.show_content();
    populate(entries);
}

void GenresPage::populate(const std::vector<Album>& genres) {
    tiles_.reserve(genres.size());
    for (const auto& genre : genres) {
        auto tile = std::make_unique<AppleAlbumTile>(genre, kTileSize);
        tile->set_play_callback([this](const Album& a) { on_genre_played(a); });
        tile->set_click_callback([this](const Album& a) { on_genre_clicked(a); });
        tile->set_play_toggle_callback(
            [this](const Album& a) { on_genre_play_toggled(a); });

        GtkWidget* w = tile->get_widget();
        safe_flow_box_append(GTK_FLOW_BOX(grid_.get()), w);
        tiles_.push_back(std::move(tile));
    }
}

void GenresPage::on_genre_played(const Album& genre) {
    if (genre.track_ids.empty() || !main_window_) return;
    if (auto* player = dynamic_cast<IPlayerService*>(main_window_->get_backend())) {
        player->play_tracks(genre.track_ids, 0);
    }
}

void GenresPage::on_genre_play_toggled(const Album& genre) {
    if (genre.track_ids.empty() || !main_window_) return;
    auto* player = dynamic_cast<IPlayerService*>(main_window_->get_backend());
    if (!player) return;

    const Track current = player->get_current_track();
    const bool same_genre =
        std::find(genre.track_ids.begin(), genre.track_ids.end(), current.id) !=
        genre.track_ids.end();
    if (same_genre) {
        player->toggle_play_pause();
    } else {
        on_genre_played(genre);
    }
}

void GenresPage::on_genre_clicked(const Album& genre) {
    if (!main_window_) return;
    if (MiddleLibrary* middle = main_window_->get_middle_library()) {
        middle->open_genre_detail(genre.title);
    }
}

} // namespace lollypop
