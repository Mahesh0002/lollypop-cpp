/**
 * Lollypop C++ - SearchResultsPage.TrackRowRegistry.cpp
 * Songs section track-row rendering, artwork updates & progress wave integration.
 */

#include "ui/pages/SearchResultsPage.hpp"
#include "SearchResultsPage.TrackRowRegistry.hpp"
#include "main_window.hpp"
#include "controller.hpp"
#include "services/IPlayerService.hpp"
#include "ui/components/TrackRow.hpp"
#include "ui/components/PlaylistDialogs.hpp"
#include "panels/progress_wave.hpp"
#include "util/safe_gtk.hpp"

#include <cstring>
#include <gtk/gtk.h>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace lollypop {

// ============================================================================
// SONGS SECTION (Simple TrackRow list)
// ============================================================================
void SearchResultsPage::render_songs_section(const std::vector<Track>& tracks) {
    SectionData& section = sections_[static_cast<int>(SearchSectionType::Songs)];
    if (!section.visible) return;

    clear_section(SearchSectionType::Songs);

    if (tracks.empty()) {
        gtk_widget_set_visible(section.empty_state, TRUE);
        gtk_widget_set_visible(section.container, FALSE);
        return;
    }

    gtk_widget_set_visible(section.container, TRUE);
    gtk_widget_set_visible(section.empty_state, FALSE);

    // Section header with count + View All
    create_section_header(SearchSectionType::Songs, "Songs", tracks.size());

    // Sortable column headers (adopted from SongsPage).
    setup_track_columns_header(SearchSectionType::Songs);

    // Populate track rows
    populate_track_rows(SearchSectionType::Songs, tracks);

    // Store track IDs for playback queue
    section.track_ids.clear();
    section.track_ids.reserve(tracks.size());
    for (const auto& track : tracks) section.track_ids.push_back(track.id);

    section.has_results = true;
}

void SearchResultsPage::populate_track_rows(SearchSectionType type, const std::vector<Track>& tracks) {
    SectionData& section = sections_[static_cast<int>(type)];
    auto* list_box = GTK_LIST_BOX(section.container);

    safe_list_box_remove_all(list_box);
    section.track_rows.clear();
    section.track_rows.reserve(tracks.size());

    TrackRowOptions options = make_track_row_options();
    options.show_track_number = true;
    options.enable_queue_actions = true;

    for (size_t i = 0; i < tracks.size(); ++i) {
        const Track& track = tracks[i];

        auto row = std::make_unique<TrackRow>(main_window_, track,
                                               static_cast<int>(i + 1), options);

        // Highlight query in title/artist/album
        std::string highlighted_title = highlight_query_in_text(track.title);
        std::string highlighted_artist = highlight_query_in_text(track.artist);
        std::string highlighted_album = highlight_query_in_text(track.album);

        if (highlighted_title != track.title) {
            gtk_label_set_markup(GTK_LABEL(row->get_title_label()), highlighted_title.c_str());
        }
        if (highlighted_artist != track.artist) {
            gtk_label_set_markup(GTK_LABEL(row->get_artist_label()), highlighted_artist.c_str());
        }
        if (highlighted_album != track.album) {
            gtk_label_set_markup(GTK_LABEL(row->get_album_label()), highlighted_album.c_str());
        }

        row->set_play_callback([this, i](const Track& t) {
            on_track_played(t, i);
        });
        row->set_like_callback([this](const Track& t, bool liked) {
            on_track_liked(t, liked);
        });

        row->set_queue_action_callback([this, track](const Track&, const char* action) {
            const std::string action_track_id = track.id;
            if (!main_window_) return;
            IPlayerService* backend = main_window_->get_backend();
            if (!backend) return;

            if (std::strcmp(action, "play_next") == 0) {
                backend->enqueue_track(action_track_id, true);
            } else if (std::strcmp(action, "add_to_queue") == 0 ||
                       std::strcmp(action, "play_last") == 0) {
                backend->enqueue_track(action_track_id, false);
            } else if (std::strcmp(action, "remove_from_queue") == 0) {
                const auto queue = backend->get_queue();
                for (size_t j = 0; j < queue.size(); ++j) {
                    if (queue[j] == action_track_id) {
                        backend->remove_from_queue(j);
                        return;
                    }
                }
            } else if (std::strcmp(action, "add_to_playlist") == 0) {
                playlist_dialogs::show_add_to_playlist_dialog(
                    main_window_->get_window(), library_service_,
                    {action_track_id});
            }
        });

        // Insert-time cache check: if remote artwork is already cached (fetched
        // by a previous search or prefetch) but not yet attached to this track,
        // show it immediately instead of leaving the row empty.
        if (backend_controller_ && !track.artwork_sha256.empty() && track.artwork_path.empty()) {
            if (auto* rs = backend_controller_->get_remote_service()) {
                if (auto* cache = rs->cache()) {
                    if (auto p = cache->cached_path(track.artwork_sha256)) {
                        row->refresh_artwork(track.artwork_sha256, *p);
                    }
                }
            }
        }

        // Set playing state so the row shows active for the currently playing track (#25).
        if (auto* backend = main_window_->get_backend()) {
            if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
                if (player->is_playing() && player->get_current_track().id == track.id) {
                    row->set_playing(true);
                }
            }
        }

        GtkWidget* w = row->get_widget();
        safe_list_box_append(list_box, w);
        section.track_rows.push_back(std::move(row));
    }
}

void SearchResultsPage::on_artwork_ready(const std::string& sha,
                                         const std::string& path) {
    if (*alive_ == false || sha.empty() || path.empty()) return;

    auto refresh_container = [this, &sha, &path](
        const std::vector<std::unique_ptr<TrackRow>>& rows) {
        for (auto& row : rows) {
            if (row) row->refresh_artwork(sha, path);
        }
    };

    // Search results track rows.
    for (auto& section : sections_) refresh_container(section.track_rows);
    // Cloud browse rows are indexed by artwork SHA so updates are O(matches).
    auto it = browse_artwork_index_.find(sha);
    if (it != browse_artwork_index_.end()) {
        for (TrackRow* row : it->second) {
            if (row) row->refresh_artwork(sha, path);
        }
    }
    for (auto& track : all_music_tracks_) {
        if (track.artwork_sha256 == sha) track.artwork_path = path;
    }
    refresh_container(album_track_rows_);
    // Cloud browse tiles (genre cards prefetch their cover art asynchronously).
    for (auto& tile : browse_tiles_) {
        if (!tile) continue;
        const Album& album = tile->get_album();
        if (album.artwork_sha256 == sha && album.artwork_path.empty()) {
            Album updated = album;
            updated.artwork_path = path;
            tile->update_album(updated, true);
        }
    }
    // Top-result hero (shown for the most relevant track).
    if (!hero_artwork_sha256_.empty() && sha == hero_artwork_sha256_ &&
        hero_artwork_view_) {
        hero_artwork_view_->set_artwork_path(path);
    }
}

// ============================================================================
// PROGRESS WAVE INTEGRATION
// ============================================================================
void SearchResultsPage::setup_progress_wave() {
    progress_wave_ = std::make_unique<ProgressWave>();

    // Configure for search page
    progress_wave_->set_seek_callback([this](double seconds) {
        if (auto* backend = main_window_->get_backend()) {
            if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
                player->seek(seconds);
            }
        }
    });

    GtkWidget* wave_widget = progress_wave_->get_widget();
    gtk_widget_set_visible(wave_widget, TRUE);
    gtk_box_append(GTK_BOX(progress_wave_container_.get()), wave_widget);
}

void SearchResultsPage::show_progress_wave_for_track(const Track& track) {
    if (!progress_wave_) setup_progress_wave();

    if (auto* backend = main_window_->get_backend()) {
        if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
            if (player->is_playing() && player->get_current_track().id == track.id) {
                gtk_widget_set_visible(progress_wave_container_.get(), TRUE);

                double duration = player->get_duration();
                double position = player->get_position();

                progress_wave_->set_duration(duration);
                progress_wave_->set_progress(duration > 0 ? position / duration : 0);
                progress_wave_->set_playing(true);
                progress_wave_->set_can_seek(player->can_seek() && duration > 0);

                // Update accent color from theme
                GdkRGBA accent;
                GtkWidget* wave_widget = progress_wave_->get_widget();
                gtk_widget_get_color(wave_widget, &accent);
                progress_wave_->set_accent_color(accent.red, accent.green, accent.blue, accent.alpha);
            }
        }
    }
}

void SearchResultsPage::hide_progress_wave() {
    gtk_widget_set_visible(progress_wave_container_.get(), FALSE);
    if (progress_wave_) {
        progress_wave_->set_playing(false);
    }
}

void SearchResultsPage::set_progress_wave_visible(bool visible) {
    if (visible) {
        // Show progress wave for current track if playing
        if (auto* backend = main_window_->get_backend()) {
            if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
                if (player->is_playing()) {
                    show_progress_wave_for_track(player->get_current_track());
                }
            }
        }
    } else {
        hide_progress_wave();
    }
}

void SearchResultsPage::update_progress_wave(const Track& current_track) {
    show_progress_wave_for_track(current_track);
}

} // namespace lollypop
