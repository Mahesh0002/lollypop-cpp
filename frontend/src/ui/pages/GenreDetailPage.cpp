/**
 * Lollypop C++ - Genre Detail Page Implementation
 */

#include "ui/pages/GenreDetailPage.hpp"
#include "main_window.hpp"
#include "panels/middle_library.hpp"
#include "services/IPlayerService.hpp"
#include "ui/components/AppleAlbumTile.hpp"
#include "ui/components/ArtworkView.hpp"
#include "ui/components/TrackRow.hpp"
#include "ui/theme/ThemeManager.hpp"
#include "util/safe_gtk.hpp"

#include <gtk/gtk.h>

#include <algorithm>
#include <random>
#include <string>
#include <unordered_map>

namespace lollypop {

namespace {

constexpr int kDetailArtworkSize = 500;
constexpr int kDetailHeaderHeight = 500;
constexpr int kAlbumTileSize = 180;
constexpr int kMinColumns = 3;
constexpr int kMaxColumns = 8;
constexpr int kRowGap = 20;
constexpr int kColumnGap = 12;

std::string album_artist_for(const Track& track) {
    return track.album_artist.empty() ? track.artist : track.album_artist;
}

} // namespace

GenreDetailPage::GenreDetailPage(MainWindow* main_window,
                                 ILibraryService* library_service)
    : host_("audio-x-generic-symbolic", "Genre not found",
            "This genre is no longer in your library.",
            "Genre unavailable",
            "The library could not be loaded. Try again.",
            [this] { refresh(); }),
      main_window_(main_window),
      library_service_(library_service) {
    setup_ui();
}

GenreDetailPage::~GenreDetailPage() = default;

void GenreDetailPage::setup_ui() {
    widget_.reset(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0));
    g_object_ref_sink(widget_.get());
    gtk_widget_set_vexpand(widget_.get(), TRUE);
    gtk_widget_set_hexpand(widget_.get(), TRUE);
    gtk_widget_add_css_class(widget_.get(), "album-detail-page");
    gtk_widget_add_css_class(widget_.get(), "genre-detail-page");
    gtk_widget_set_visible(widget_.get(), TRUE);

    content_box_.reset(gtk_box_new(GTK_ORIENTATION_VERTICAL, 24));
    g_object_ref_sink(content_box_.get());
    gtk_widget_add_css_class(content_box_.get(), "album-detail-content");
    gtk_widget_add_css_class(content_box_.get(), "genre-detail-content");
    gtk_widget_set_vexpand(content_box_.get(), FALSE);
    gtk_widget_set_margin_top(content_box_.get(), 50);
    gtk_widget_set_margin_bottom(content_box_.get(), 24);
    gtk_widget_set_margin_start(content_box_.get(), 24);
    gtk_widget_set_margin_end(content_box_.get(), 24);
    gtk_widget_set_visible(content_box_.get(), TRUE);

    // Hero: artwork on the left, genre information and actions on the right.
    GtkWidget* artwork_data_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 24);
    gtk_widget_set_halign(artwork_data_box, GTK_ALIGN_FILL);
    gtk_widget_set_valign(artwork_data_box, GTK_ALIGN_START);
    gtk_widget_set_hexpand(artwork_data_box, TRUE);
    gtk_widget_set_vexpand(artwork_data_box, FALSE);
    gtk_widget_set_size_request(artwork_data_box, -1, kDetailHeaderHeight);
    gtk_widget_set_visible(artwork_data_box, TRUE);
    safe_box_append(GTK_BOX(content_box_.get()), artwork_data_box);

    GtkWidget* artwork_wrapper = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    g_object_ref_sink(artwork_wrapper);
    gtk_widget_add_css_class(artwork_wrapper, "detail-artwork");
    gtk_widget_set_size_request(artwork_wrapper, kDetailArtworkSize,
                                kDetailArtworkSize);
    gtk_widget_set_overflow(artwork_wrapper, GTK_OVERFLOW_HIDDEN);
    gtk_widget_set_hexpand(artwork_wrapper, FALSE);
    gtk_widget_set_vexpand(artwork_wrapper, FALSE);
    gtk_widget_set_halign(artwork_wrapper, GTK_ALIGN_START);
    gtk_widget_set_valign(artwork_wrapper, GTK_ALIGN_START);
    gtk_widget_set_visible(artwork_wrapper, TRUE);
    safe_box_append(GTK_BOX(artwork_data_box), artwork_wrapper);

    artwork_view_ = std::make_unique<ArtworkView>();
    artwork_view_->set_preferred_size(kDetailArtworkSize, kDetailArtworkSize);
    artwork_view_->set_corner_radius(12.0);
    GtkWidget* artwork = artwork_view_->get_widget();
    gtk_widget_add_css_class(artwork, "detail-artwork-image");
    gtk_widget_set_visible(artwork, TRUE);
    safe_box_append(GTK_BOX(artwork_wrapper), artwork);

    GtkWidget* data_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_halign(data_box, GTK_ALIGN_START);
    gtk_widget_set_valign(data_box, GTK_ALIGN_FILL);
    gtk_widget_set_hexpand(data_box, TRUE);
    gtk_widget_set_vexpand(data_box, FALSE);
    gtk_widget_set_size_request(data_box, -1, kDetailHeaderHeight);
    gtk_widget_set_visible(data_box, TRUE);
    safe_box_append(GTK_BOX(artwork_data_box), data_box);

    GtkWidget* metadata_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_halign(metadata_box, GTK_ALIGN_START);
    gtk_widget_set_valign(metadata_box, GTK_ALIGN_CENTER);
    gtk_widget_set_hexpand(metadata_box, TRUE);
    gtk_widget_set_vexpand(metadata_box, TRUE);
    gtk_widget_set_visible(metadata_box, TRUE);
    safe_box_append(GTK_BOX(data_box), metadata_box);

    title_label_.reset(gtk_label_new(""));
    g_object_ref_sink(title_label_.get());
    gtk_widget_add_css_class(title_label_.get(), "detail-title");
    gtk_label_set_xalign(GTK_LABEL(title_label_.get()), 0.0);
    gtk_label_set_ellipsize(GTK_LABEL(title_label_.get()), PANGO_ELLIPSIZE_END);
    gtk_widget_set_halign(title_label_.get(), GTK_ALIGN_START);
    gtk_widget_set_visible(title_label_.get(), TRUE);
    safe_box_append(GTK_BOX(metadata_box), title_label_.get());

    meta_label_.reset(gtk_label_new(""));
    g_object_ref_sink(meta_label_.get());
    gtk_widget_add_css_class(meta_label_.get(), "caption");
    gtk_widget_add_css_class(meta_label_.get(), "detail-meta");
    gtk_label_set_xalign(GTK_LABEL(meta_label_.get()), 0.0);
    gtk_label_set_ellipsize(GTK_LABEL(meta_label_.get()), PANGO_ELLIPSIZE_END);
    gtk_widget_set_halign(meta_label_.get(), GTK_ALIGN_START);
    gtk_widget_set_visible(meta_label_.get(), TRUE);
    safe_box_append(GTK_BOX(metadata_box), meta_label_.get());

    GtkWidget* actions = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_add_css_class(actions, "album-detail-actions");
    gtk_box_set_homogeneous(GTK_BOX(actions), TRUE);
    gtk_widget_set_halign(actions, GTK_ALIGN_START);
    gtk_widget_set_valign(actions, GTK_ALIGN_END);
    gtk_widget_set_visible(actions, TRUE);
    safe_box_append(GTK_BOX(data_box), actions);

    GtkWidget* play_btn = gtk_button_new_with_label("Play Genre");
    gtk_widget_add_css_class(play_btn, "album-detail-action-button");
    gtk_widget_add_css_class(play_btn, "album-detail-play-button");
    if (ThemeManager* theme =
            main_window_ ? main_window_->get_theme_manager() : nullptr) {
        theme->apply_detail_action_style(play_btn);
    }
    g_signal_connect(play_btn, "clicked", G_CALLBACK(on_play_trampoline), this);
    gtk_widget_set_visible(play_btn, TRUE);
    safe_box_append(GTK_BOX(actions), play_btn);

    GtkWidget* shuffle_btn = gtk_button_new_with_label("Shuffle");
    gtk_widget_add_css_class(shuffle_btn, "album-detail-action-button");
    if (ThemeManager* theme =
            main_window_ ? main_window_->get_theme_manager() : nullptr) {
        theme->apply_detail_action_style(shuffle_btn);
    }
    g_signal_connect(shuffle_btn, "clicked",
                     G_CALLBACK(on_shuffle_trampoline), this);
    gtk_widget_set_visible(shuffle_btn, TRUE);
    safe_box_append(GTK_BOX(actions), shuffle_btn);

    // Albums in this genre.
    GtkWidget* albums_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_add_css_class(albums_box, "artist-detail-section");
    gtk_widget_add_css_class(albums_box, "genre-detail-section");
    gtk_widget_set_hexpand(albums_box, TRUE);
    gtk_widget_set_visible(albums_box, TRUE);
    safe_box_append(GTK_BOX(content_box_.get()), albums_box);

    GtkWidget* albums_title = gtk_label_new("Albums");
    gtk_widget_add_css_class(albums_title, "section-title");
    gtk_label_set_xalign(GTK_LABEL(albums_title), 0.0);
    gtk_widget_set_halign(albums_title, GTK_ALIGN_START);
    gtk_widget_set_visible(albums_title, TRUE);
    safe_box_append(GTK_BOX(albums_box), albums_title);

    albums_flow_box_.reset(gtk_flow_box_new());
    g_object_ref_sink(albums_flow_box_.get());
    gtk_widget_add_css_class(albums_flow_box_.get(), "genre-detail-albums-grid");
    gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(albums_flow_box_.get()), FALSE);
    gtk_flow_box_set_min_children_per_line(
        GTK_FLOW_BOX(albums_flow_box_.get()), kMinColumns);
    gtk_flow_box_set_max_children_per_line(
        GTK_FLOW_BOX(albums_flow_box_.get()), kMaxColumns);
    gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(albums_flow_box_.get()), kRowGap);
    gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(albums_flow_box_.get()),
                                    kColumnGap);
    gtk_widget_set_hexpand(albums_flow_box_.get(), TRUE);
    gtk_widget_set_halign(albums_flow_box_.get(), GTK_ALIGN_FILL);
    gtk_widget_set_vexpand(albums_flow_box_.get(), FALSE);
    gtk_widget_set_visible(albums_flow_box_.get(), TRUE);
    safe_box_append(GTK_BOX(albums_box), albums_flow_box_.get());

    no_albums_label_.reset(
        gtk_label_new("No albums available for this genre."));
    g_object_ref_sink(no_albums_label_.get());
    gtk_widget_add_css_class(no_albums_label_.get(),
                             "empty-state-description");
    gtk_label_set_wrap(GTK_LABEL(no_albums_label_.get()), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(no_albums_label_.get()), 40);
    gtk_label_set_xalign(GTK_LABEL(no_albums_label_.get()), 0.5);
    gtk_widget_set_halign(no_albums_label_.get(), GTK_ALIGN_CENTER);
    gtk_widget_set_margin_top(no_albums_label_.get(), 12);
    gtk_widget_set_margin_bottom(no_albums_label_.get(), 12);
    gtk_widget_set_visible(no_albums_label_.get(), FALSE);
    safe_box_append(GTK_BOX(albums_box), no_albums_label_.get());

    // Songs in this genre.
    GtkWidget* music_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 16);
    gtk_widget_set_halign(music_box, GTK_ALIGN_FILL);
    gtk_widget_set_valign(music_box, GTK_ALIGN_START);
    gtk_widget_set_hexpand(music_box, TRUE);
    gtk_widget_set_vexpand(music_box, FALSE);
    gtk_widget_set_visible(music_box, TRUE);
    safe_box_append(GTK_BOX(content_box_.get()), music_box);

    GtkWidget* songs_header = gtk_label_new("Songs");
    gtk_widget_add_css_class(songs_header, "section-title");
    gtk_widget_add_css_class(songs_header, "album-detail-songs-title");
    gtk_label_set_xalign(GTK_LABEL(songs_header), 0.0);
    gtk_widget_set_halign(songs_header, GTK_ALIGN_START);
    gtk_widget_set_visible(songs_header, TRUE);
    safe_box_append(GTK_BOX(music_box), songs_header);

    track_list_box_.reset(gtk_list_box_new());
    g_object_ref_sink(track_list_box_.get());
    gtk_widget_add_css_class(track_list_box_.get(),
                             "album-detail-track-list");
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(track_list_box_.get()),
                                    GTK_SELECTION_NONE);
    gtk_widget_set_hexpand(track_list_box_.get(), TRUE);
    gtk_widget_set_visible(track_list_box_.get(), TRUE);
    safe_box_append(GTK_BOX(music_box), track_list_box_.get());

    no_tracks_label_.reset(
        gtk_label_new("No songs available for this genre."));
    g_object_ref_sink(no_tracks_label_.get());
    gtk_widget_add_css_class(no_tracks_label_.get(),
                             "empty-state-description");
    gtk_label_set_wrap(GTK_LABEL(no_tracks_label_.get()), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(no_tracks_label_.get()), 40);
    gtk_label_set_xalign(GTK_LABEL(no_tracks_label_.get()), 0.5);
    gtk_widget_set_halign(no_tracks_label_.get(), GTK_ALIGN_CENTER);
    gtk_widget_set_margin_top(no_tracks_label_.get(), 24);
    gtk_widget_set_margin_bottom(no_tracks_label_.get(), 24);
    gtk_widget_set_visible(no_tracks_label_.get(), FALSE);
    safe_box_append(GTK_BOX(music_box), no_tracks_label_.get());

    safe_box_append(GTK_BOX(widget_.get()), content_box_.get());
    host_.set_content(widget_.get());
}

void GenreDetailPage::set_genre(const std::string& genre) {
    current_genre_ = genre;
    refresh();
}

void GenreDetailPage::refresh() {
    if (!library_service_) {
        host_.show_error();
        return;
    }
    if (current_genre_.empty()) {
        host_.show_empty();
        return;
    }

    const auto tracks = library_service_->get_tracks_by_genre(current_genre_);
    if (tracks.empty()) {
        host_.show_empty();
        return;
    }

    // Resolve the albums represented by the genre's tracks. Prefer the
    // library's album records so artwork, dates, and full track lists stay
    // authoritative; synthesize a record only when the album is missing.
    const auto all_albums = library_service_->get_all_albums();
    std::unordered_map<std::string, std::vector<const Album*>> by_title;
    by_title.reserve(all_albums.size());
    for (const auto& album : all_albums) by_title[album.title].push_back(&album);

    std::vector<Album> albums;
    std::unordered_map<std::string, size_t> album_index;
    for (const auto& track : tracks) {
        const Album* match = nullptr;
        auto it = by_title.find(track.album);
        if (it != by_title.end()) {
            const std::string track_artist = album_artist_for(track);
            for (const Album* candidate : it->second) {
                if (candidate->artist.empty() ||
                    track_artist.empty() ||
                    candidate->artist == track_artist ||
                    candidate->artist == track.artist) {
                    match = candidate;
                    break;
                }
            }
            if (!match && !it->second.empty()) match = it->second.front();
        }

        const std::string key = match
            ? "album:" + match->id
            : "album:" + track.album + "|" + album_artist_for(track);
        auto [index_it, inserted] = album_index.emplace(key, albums.size());
        if (inserted) {
            Album album;
            if (match) {
                album = *match;
            } else {
                album.id = key;
                album.title = track.album;
                album.artist = album_artist_for(track);
                album.year = track.year;
                album.artwork_path = track.artwork_path;
                album.date_added = track.date_added;
            }
            if (album.artwork_path.empty()) album.artwork_path = track.artwork_path;
            if (album.track_ids.empty()) album.track_ids.push_back(track.id);
            albums.push_back(std::move(album));
        } else if (!match) {
            auto& ids = albums[index_it->second].track_ids;
            if (std::find(ids.begin(), ids.end(), track.id) == ids.end()) {
                ids.push_back(track.id);
            }
        }
    }

    std::string artwork_path;
    for (const auto& album : albums) {
        if (!album.artwork_path.empty()) {
            artwork_path = album.artwork_path;
            break;
        }
    }
    if (artwork_path.empty()) {
        for (const auto& track : tracks) {
            if (!track.artwork_path.empty()) {
                artwork_path = track.artwork_path;
                break;
            }
        }
    }

    gtk_label_set_text(GTK_LABEL(title_label_.get()), current_genre_.c_str());
    artwork_view_->set_artwork_path(artwork_path);

    std::string meta = std::to_string(albums.size()) +
                       (albums.size() == 1 ? " album" : " albums");
    meta += "  •  ";
    meta += std::to_string(tracks.size()) +
            (tracks.size() == 1 ? " song" : " songs");
    gtk_label_set_text(GTK_LABEL(meta_label_.get()), meta.c_str());

    host_.show_content();
    populate(tracks, albums);
}

void GenreDetailPage::populate(const std::vector<Track>& tracks,
                               const std::vector<Album>& albums) {
    populate_albums(albums);
    populate_tracks(tracks);
}

void GenreDetailPage::populate_albums(const std::vector<Album>& albums) {
    safe_flow_box_remove_all(GTK_FLOW_BOX(albums_flow_box_.get()));
    album_tiles_.clear();

    const bool has_albums = !albums.empty();
    gtk_widget_set_visible(albums_flow_box_.get(), has_albums);
    gtk_widget_set_visible(no_albums_label_.get(), !has_albums);
    if (!has_albums) return;

    album_tiles_.reserve(albums.size());
    for (const auto& album : albums) {
        auto tile = std::make_unique<AppleAlbumTile>(album, kAlbumTileSize);
        tile->set_play_callback([this](const Album& a) { on_album_played(a); });
        tile->set_click_callback([this](const Album& a) { on_album_clicked(a); });
        tile->set_play_toggle_callback(
            [this](const Album& a) { on_album_play_toggled(a); });

        GtkWidget* w = tile->get_widget();
        safe_flow_box_append(GTK_FLOW_BOX(albums_flow_box_.get()), w);
        album_tiles_.push_back(std::move(tile));
    }
}

void GenreDetailPage::populate_tracks(const std::vector<Track>& tracks) {
    safe_list_box_remove_all(GTK_LIST_BOX(track_list_box_.get()));
    track_rows_.clear();

    current_track_ids_.clear();
    current_track_ids_.reserve(tracks.size());

    TrackRowOptions options;
    options.show_track_number = false;
    options.show_album = true;

    const bool has_tracks = !tracks.empty();
    gtk_widget_set_visible(track_list_box_.get(), has_tracks);
    gtk_widget_set_visible(no_tracks_label_.get(), !has_tracks);
    if (!has_tracks) return;

    for (size_t i = 0; i < tracks.size(); ++i) {
        current_track_ids_.push_back(tracks[i].id);
        auto row = std::make_unique<TrackRow>(main_window_, tracks[i],
                                              static_cast<int>(i + 1),
                                              options);
        row->set_play_callback(
            [this, i](const Track& t) { on_track_played(t, i); });
        row->set_like_callback(
            [this](const Track& t, bool liked) { on_track_liked(t, liked); });

        GtkWidget* w = row->get_widget();
        safe_list_box_append(GTK_LIST_BOX(track_list_box_.get()), w);
        track_rows_.push_back(std::move(row));
    }
}

void GenreDetailPage::on_track_played(const Track& /*track*/, size_t index) {
    if (current_track_ids_.empty()) return;
    if (auto* backend = main_window_ ? main_window_->get_backend() : nullptr) {
        if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
            player->play_tracks(current_track_ids_, index);
        }
    }
}

void GenreDetailPage::on_track_liked(const Track& track, bool /*liked*/) {
    if (library_service_) library_service_->toggle_like(track.id);
}

void GenreDetailPage::on_play_genre() {
    if (current_track_ids_.empty()) return;
    if (auto* backend = main_window_ ? main_window_->get_backend() : nullptr) {
        if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
            player->play_tracks(current_track_ids_, 0);
        }
    }
}

void GenreDetailPage::on_shuffle_genre() {
    if (current_track_ids_.empty()) return;
    std::vector<std::string> shuffled = current_track_ids_;
    std::random_device rd;
    std::mt19937 g(rd());
    std::shuffle(shuffled.begin(), shuffled.end(), g);

    if (auto* backend = main_window_ ? main_window_->get_backend() : nullptr) {
        if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
            player->play_tracks(shuffled, 0);
        }
    }
}

void GenreDetailPage::on_album_played(const Album& album) {
    if (album.track_ids.empty()) return;
    if (auto* backend = main_window_ ? main_window_->get_backend() : nullptr) {
        if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
            player->play_tracks(album.track_ids, 0);
        }
    }
}

void GenreDetailPage::on_album_play_toggled(const Album& album) {
    if (album.track_ids.empty() || !main_window_) return;
    auto* player = dynamic_cast<IPlayerService*>(main_window_->get_backend());
    if (!player) return;

    const Track current = player->get_current_track();
    const bool same_album =
        std::find(album.track_ids.begin(), album.track_ids.end(), current.id) !=
        album.track_ids.end();
    if (same_album) {
        player->toggle_play_pause();
    } else {
        on_album_played(album);
    }
}

void GenreDetailPage::on_album_clicked(const Album& album) {
    if (!main_window_) return;
    if (MiddleLibrary* middle = main_window_->get_middle_library()) {
        middle->open_album_detail(album.id);
    }
}

void GenreDetailPage::on_play_trampoline(GtkButton*, gpointer user_data) {
    if (auto* self = static_cast<GenreDetailPage*>(user_data)) self->on_play_genre();
}

void GenreDetailPage::on_shuffle_trampoline(GtkButton*, gpointer user_data) {
    if (auto* self = static_cast<GenreDetailPage*>(user_data)) self->on_shuffle_genre();
}

} // namespace lollypop
