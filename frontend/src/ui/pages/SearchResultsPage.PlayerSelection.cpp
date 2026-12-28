/**
 * Lollypop C++ - SearchResultsPage.PlayerSelection.cpp
 * Playback callbacks (track/album/artist/playlist/genre) & track ID/index helpers.
 */

#include "ui/pages/SearchResultsPage.hpp"
#include "SearchResultsPage.PlayerSelection.hpp"
#include "main_window.hpp"
#include "panels/middle_library.hpp"
#include "services/IPlayerService.hpp"

#include <algorithm>
#include <random>
#include <string>
#include <vector>

namespace lollypop {

// ============================================================================
// ARTIST CALLBACKS
// ============================================================================
void SearchResultsPage::on_artist_played(const Artist& artist) {
    // Use tracks from search results (cloud-safe) instead of local DB (#29).
    std::vector<std::string> track_ids;
    for (const auto& t : songs_) {
        if (t.artist == artist.name) track_ids.push_back(t.id);
    }
    if (track_ids.empty()) return;

    if (auto* backend = main_window_->get_backend()) {
        if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
            player->play_tracks(track_ids, 0);
        }
    }
}

void SearchResultsPage::on_artist_play_toggled(const Artist& artist) {
    if (!main_window_) return;
    auto* player = dynamic_cast<IPlayerService*>(main_window_->get_backend());
    if (!player) return;

    const Track current = player->get_current_track();
    // Check if current track is from this artist using search results (#29).
    bool same_artist = false;
    for (const auto& t : songs_) {
        if (t.artist == artist.name && t.id == current.id) { same_artist = true; break; }
    }
    if (same_artist) {
        player->toggle_play_pause();
    } else {
        on_artist_played(artist);
    }
}

void SearchResultsPage::on_artist_clicked(const Artist& artist) {
    if (main_window_) {
        MiddleLibrary* middle = main_window_->get_middle_library();
        if (middle) middle->open_artist_detail(artist.id);
    }
}

// ============================================================================
// PLAYLIST CALLBACKS
// ============================================================================
void SearchResultsPage::on_playlist_clicked(const Playlist& playlist) {
    if (main_window_) {
        MiddleLibrary* middle = main_window_->get_middle_library();
        if (middle) middle->open_playlist_detail(playlist.id);
    }
}

void SearchResultsPage::on_playlist_played(const Playlist& playlist) {
    if (auto* backend = main_window_->get_backend()) {
        if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
            player->play_tracks(playlist.track_ids, 0);
        }
    }
}

// ============================================================================
// GENRE CALLBACKS
// ============================================================================
void SearchResultsPage::on_genre_played(const Album& genre) {
    if (genre.track_ids.empty()) return;
    if (auto* backend = main_window_->get_backend()) {
        if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
            player->play_tracks(genre.track_ids, 0);
        }
    }
}

void SearchResultsPage::on_genre_play_toggled(const Album& genre) {
    if (!main_window_) return;
    auto* player = dynamic_cast<IPlayerService*>(main_window_->get_backend());
    if (!player) return;

    const Track current = player->get_current_track();
    bool same_genre = std::find(genre.track_ids.begin(), genre.track_ids.end(), current.id) != genre.track_ids.end();
    if (same_genre) {
        player->toggle_play_pause();
    } else {
        on_genre_played(genre);
    }
}

void SearchResultsPage::on_genre_clicked(const Album& genre) {
    // Show every remote track carrying this genre metadata inline.
    show_genre_tracks(genre.title);
}

void SearchResultsPage::on_track_played_shuffled(const Track& track) {
    if (result_track_ids_.empty()) return;
    std::vector<std::string> shuffled = result_track_ids_;
    std::random_device rd;
    std::mt19937 g(rd());
    std::shuffle(shuffled.begin(), shuffled.end(), g);
    if (auto* backend = main_window_->get_backend()) {
        if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
            player->play_tracks(shuffled, 0);
        }
    }
}

// ============================================================================
// PLAYBACK CALLBACKS
// ============================================================================
void SearchResultsPage::on_track_played(const Track& track, size_t /*index*/) {
    if (result_track_ids_.empty()) return;
    if (auto* backend = main_window_->get_backend()) {
        if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
            // Locate the track's position in result_track_ids_ by ID so the
            // correct track plays even if get_tracks_by_ids reordered them (#28).
            size_t start = 0;
            auto it = std::find(result_track_ids_.begin(), result_track_ids_.end(), track.id);
            if (it != result_track_ids_.end())
                start = static_cast<size_t>(it - result_track_ids_.begin());
            player->play_tracks(result_track_ids_, start);
        }
    }
}

void SearchResultsPage::on_track_liked(const Track& track, bool liked) {
    if (library_service_) {
        library_service_->toggle_like(track.id);
    }
}

void SearchResultsPage::on_album_played(const Album& album) {
    if (auto* backend = main_window_->get_backend()) {
        if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
            player->play_tracks(album.track_ids, 0);
        }
    }
}

void SearchResultsPage::on_album_play_toggled(const Album& album) {
    if (!main_window_) return;
    auto* player = dynamic_cast<IPlayerService*>(main_window_->get_backend());
    if (!player) return;

    const Track current = player->get_current_track();
    bool same_album = std::find(album.track_ids.begin(), album.track_ids.end(), current.id) != album.track_ids.end();
    if (same_album) {
        player->toggle_play_pause();
    } else {
        on_album_played(album);
    }
}

void SearchResultsPage::on_album_clicked(const Album& album) {
    // Show the album's tracks inline on the search page instead of
    // navigating away to AlbumDetailPage. A Back button returns to results.
    show_album_tracks(album);
}

// ============================================================================
// HELPERS
// ============================================================================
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

size_t SearchResultsPage::track_index_of(const std::string& track_id) const {
    for (size_t i = 0; i < songs_.size(); ++i) {
        if (songs_[i].id == track_id) return i;
    }
    return 0;
}

} // namespace lollypop
