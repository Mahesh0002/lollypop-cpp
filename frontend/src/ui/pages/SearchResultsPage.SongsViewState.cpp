/**
 * Lollypop C++ - SearchResultsPage.SongsViewState.cpp
 * Extraction helpers, query highlighting, cache, filtering/sorting & sectioned result application.
 */

#include "ui/pages/SearchResultsPage.hpp"
#include "SearchResultsPage.SongsViewState.hpp"
#include "SearchResultsPage.ScopeFilter.hpp"
#include "SearchResultsPage.SortColumns.hpp"

#include <algorithm>
#include <cstdint>
#include <gtk/gtk.h>
#include <map>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lollypop {

using namespace search_detail;

// ============================================================================
// EXTRACTION HELPERS
// ============================================================================
std::vector<Album> SearchResultsPage::extract_albums_from_tracks(const std::vector<Track>& tracks) {
    std::vector<Album> albums;
    std::unordered_map<std::string, size_t> album_index; // key -> index in albums vector

    for (const auto& track : tracks) {
        if (track.album.empty()) continue;
        std::string key = track.album + "||" + track.artist;
        
        auto it = album_index.find(key);
        if (it == album_index.end()) {
            // New album
            Album album;
            album.id = key;
            album.title = track.album;
            album.artist = track.artist;
            album.year = track.year;
            album.artwork_path = track.artwork_path;
            album.track_ids.push_back(track.id);
            album_index[key] = albums.size();
            albums.push_back(std::move(album));
        } else {
            // Existing album - add track_id
            albums[it->second].track_ids.push_back(track.id);
        }
    }
    
    return albums;
}

std::vector<Artist> SearchResultsPage::extract_artists_from_tracks(const std::vector<Track>& tracks) {
    std::vector<Artist> artists;
    std::unordered_map<std::string, size_t> artist_index; // name -> index in artists vector

    for (const auto& track : tracks) {
        if (track.artist.empty()) continue;
        
        auto it = artist_index.find(track.artist);
        if (it == artist_index.end()) {
            // New artist
            Artist artist;
            artist.id = track.artist;
            artist.name = track.artist;
            artist.artwork_path = track.artwork_path;
            artist.album_ids.push_back(track.album);
            artist_index[track.artist] = artists.size();
            artists.push_back(std::move(artist));
        } else {
            // Existing artist - add album if not already present
            if (!track.album.empty() && 
                std::find(artists[it->second].album_ids.begin(), 
                         artists[it->second].album_ids.end(), track.album) == artists[it->second].album_ids.end()) {
                artists[it->second].album_ids.push_back(track.album);
            }
        }
    }

    return artists;
}

std::vector<Playlist> SearchResultsPage::extract_playlists_from_tracks(const std::vector<Track>& tracks) {
    // Search results are cloud-only; playlists are a local-library concept.
    // Do not mix local playlists into cloud results (#23). Return empty so
    // the Playlists section shows no results for cloud searches.
    (void)tracks;
    return {};
}

std::vector<SearchResultsPage::GenreEntry> SearchResultsPage::extract_genres_from_tracks(const std::vector<Track>& tracks) {
    std::map<std::string, GenreEntry> genre_map;

    for (const auto& track : tracks) {
        std::string label = track.genre;
        trim_genre_label(label);
        if (label.empty()) continue;
        const std::string key = normalize_genre_key(label);
        auto& entry = genre_map[key];
        if (entry.name.empty()) entry.name = label;
        entry.track_count++;
        entry.track_ids.push_back(track.id);
        if (entry.artwork_path.empty()) entry.artwork_path = track.artwork_path;
        if (!track.album.empty()) {
            entry.albums.insert(track.album);
        }
    }

    std::vector<GenreEntry> genres;
    for (auto& [_, entry] : genre_map) {
        entry.album_count = entry.albums.size();
        genres.push_back(std::move(entry));
    }

    return genres;
}

// ============================================================================
// QUERY HIGHLIGHTING
// ============================================================================
std::string SearchResultsPage::highlight_query_in_text(const std::string& text) const {
    if (current_query_.empty() || text.empty()) return text;

    // Build a casefolded copy of the text together with a map from each folded
    // byte offset back to the original UTF-8 offset. Folding per character keeps
    // offsets valid even when casefolding changes a character's byte length
    // (e.g. "ß" -> "ss"), and avoids corrupting non-ASCII labels.
    std::string folded;
    std::vector<size_t> folded_to_orig;
    folded_to_orig.reserve(text.size() + 1);
    for (const char* p = text.c_str(); *p != '\0'; ) {
        const size_t orig_offset = static_cast<size_t>(p - text.c_str());
        const char* next = g_utf8_next_char(p);
        const std::string character(p, next);
        gchar* folded_char = g_utf8_casefold(character.c_str(), -1);
        if (folded_char) {
            for (size_t i = 0; folded_char[i] != '\0'; ++i) {
                folded_to_orig.push_back(orig_offset);
            }
            folded += folded_char;
            g_free(folded_char);
        }
        p = next;
    }
    folded_to_orig.push_back(text.size());

    gchar* folded_query = g_utf8_casefold(current_query_.c_str(), -1);
    if (!folded_query || *folded_query == '\0') {
        g_free(folded_query);
        return text;
    }
    const std::string needle(folded_query);
    g_free(folded_query);

    std::string result;
    size_t folded_pos = 0;
    size_t orig_cursor = 0;
    bool found = false;
    while (folded_pos < folded.size()) {
        const size_t hit = folded.find(needle, folded_pos);
        if (hit == std::string::npos) break;
        const size_t match_start = folded_to_orig[hit];
        if (hit + needle.size() >= folded_to_orig.size()) break;
        const size_t match_end = folded_to_orig[hit + needle.size()];
        if (match_end <= match_start) {
            folded_pos = hit + needle.size();
            continue;
        }
        if (match_start < orig_cursor) {
            folded_pos = hit + 1;
            continue;
        }
        found = true;
        gchar* before = g_markup_escape_text(
            text.substr(orig_cursor, match_start - orig_cursor).c_str(), -1);
        gchar* matched = g_markup_escape_text(
            text.substr(match_start, match_end - match_start).c_str(), -1);
        result += before;
        result += "<span weight=\"bold\">";
        result += matched;
        result += "</span>";
        g_free(before);
        g_free(matched);
        orig_cursor = match_end;
        folded_pos = hit + needle.size();
    }
    if (!found) return text;  // Let callers keep plain text when nothing matched.

    gchar* tail = g_markup_escape_text(text.substr(orig_cursor).c_str(), -1);
    result += tail;
    g_free(tail);
    return result;
}

// ============================================================================
// ENHANCED RESULTS PROCESSING
// ============================================================================
void SearchResultsPage::populate_result_cache(const std::vector<Track>& tracks) {
    songs_ = tracks;
    albums_ = extract_albums_from_tracks(tracks);
    artists_ = extract_artists_from_tracks(tracks);
    playlists_ = extract_playlists_from_tracks(tracks);
    genres_ = extract_genres_from_tracks(tracks);
}

std::vector<Track> SearchResultsPage::filtered_and_sorted_tracks() const {
    std::vector<Track> filtered;
    if (config_.source_filter == "cloud") {
        for (const auto& t : all_tracks_) {
            if (g_str_has_prefix(t.id.c_str(), "remote:")) filtered.push_back(t);
        }
    } else if (config_.source_filter == "local") {
        for (const auto& t : all_tracks_) {
            if (!g_str_has_prefix(t.id.c_str(), "remote:")) filtered.push_back(t);
        }
    } else {
        filtered = all_tracks_;
    }
    if (!config_.genre_filter.empty()) {
        const std::string key = normalize_genre_key(config_.genre_filter);
        std::vector<Track> genre_filtered;
        genre_filtered.reserve(filtered.size());
        for (const auto& t : filtered) {
            if (normalize_genre_key(t.genre) == key) {
                genre_filtered.push_back(t);
            }
        }
        filtered = std::move(genre_filtered);
    }
    sort_tracks_for_column(filtered, config_.sort_column,
                           config_.sort_ascending);
    return filtered;
}

void SearchResultsPage::apply_sectioned_results_enhanced(uint64_t generation, std::vector<Track>&& tracks) {
    if (generation != current_generation_) return;

    is_searching_ = false;
    active_search_cancel_flag_.reset();
    set_search_spinner(false);

    // Clear all sections
    for (auto& section : sections_) {
        clear_section(section.type);
    }

    if (tracks.empty()) {
        result_track_ids_.clear();
        all_tracks_.clear();
        top_results_.clear();
        genres_.clear();
        songs_.clear();
        rebuild_genre_filter(SearchSectionType::Songs);
        for (auto& section : sections_) {
            if (section.visible) {
                if (section.loading_skeleton) gtk_widget_set_visible(section.loading_skeleton, FALSE);
                gtk_widget_set_visible(section.empty_state, TRUE);
                gtk_widget_set_visible(section.container, FALSE);
            }
        }
        show_empty_state("No results found for \"" + current_query_ + "\"");
        update_scope_pill_counts();
        return;
    }

    // Keep the unfiltered result set; displayed tracks apply source, genre
    // and sort config through one shared path.
    all_tracks_ = tracks;
    std::vector<Track> displayed = filtered_and_sorted_tracks();

    // Store displayed track IDs in order for playback.
    result_track_ids_.clear();
    result_track_ids_.reserve(displayed.size());
    for (const auto& track : displayed) result_track_ids_.push_back(track.id);

    // Cache derived sections from the displayed set, but build the genre
    // picker from all_tracks_ so filtering does not hide other genres.
    populate_result_cache(displayed);
    rebuild_genre_filter(SearchSectionType::Songs);
    const auto& albums = albums_;
    const auto& artists = artists_;
    const auto& playlists = playlists_;
    const auto& genres = genres_;

    if (displayed.empty()) {
        top_results_.clear();
        for (auto& section : sections_) {
            if (section.visible) {
                if (section.loading_skeleton) gtk_widget_set_visible(section.loading_skeleton, FALSE);
                gtk_widget_set_visible(section.empty_state, TRUE);
                gtk_widget_set_visible(section.container, FALSE);
            }
        }
        show_empty_state("No results match the current filters");
        update_scope_pill_counts();
        update_header_expansion();
        return;
    }

    // Populate favourite album IDs so heart icons reflect local favourites.
    favourite_album_ids_.clear();
    if (library_service_) {
        auto fav_albums = library_service_->get_favourite_albums();
        for (const auto& fa : fav_albums) favourite_album_ids_.insert(fa.id);
    }

    // Top Results (first 5 tracks)
    const auto top_count = std::min<size_t>(5, displayed.size());
    top_results_.assign(displayed.begin(), displayed.begin() + static_cast<std::vector<Track>::difference_type>(top_count));

    // Render per section based on scope
    switch (config_.scope) {
        case SearchScope::All:
            render_songs_section(displayed);
            render_albums_section(displayed);
            render_artists_section(displayed);
            render_playlists_section(playlists);
            render_genres_section(genres);
            show_section(SearchSectionType::Songs); // combined "All" view: show songs first
            break;
        case SearchScope::Songs:
            render_songs_section(displayed);
            show_section(SearchSectionType::Songs);
            break;
        case SearchScope::Albums:
            render_albums_section(displayed);
            show_section(SearchSectionType::Albums);
            break;
        case SearchScope::Artists:
            render_artists_section(displayed);
            show_section(SearchSectionType::Artists);
            break;
        case SearchScope::Playlists:
            render_playlists_section(playlists);
            show_section(SearchSectionType::Playlists);
            break;
        case SearchScope::Genres:
            render_genres_section(genres);
            show_section(SearchSectionType::Genres);
            break;
    }

    // Update palette from top result
    update_palette_from_top_result(displayed);

    // Update scope pill counts
    update_scope_pill_counts();

    // Show the results stack (may be hidden by empty state).
    set_content(stack_.get());

    // Push history with scroll
    push_history(current_query_, config_.scope, 0.0);
    
    // Keep header expanded when there are results
    update_header_expansion();
}

// Legacy methods (kept for compatibility)
void SearchResultsPage::apply_sectioned_results(uint64_t generation,
                                                std::vector<Track>&& tracks) {
    // Delegate to enhanced version
    apply_sectioned_results_enhanced(generation, std::move(tracks));
}

void SearchResultsPage::rebuild_list() {
    // Legacy - no longer used with stack-based sections
}

void SearchResultsPage::clear_rows() {
    // Legacy - no longer used with stack-based sections
}

void SearchResultsPage::refresh() {
    // Called on library_changed (play statistics, history, likes, scan events).
    // Rebuilding the current view here caused every click or like to reset the
    // page, even jumping out of a genre/album track view back to the browse
    // page. Search rows, browse rows, likes and artwork all update in place via
    // on_artwork_ready and row callbacks, so no rebuild is needed.
    if (!current_query_.empty()) return;
    if (viewing_album_ || gtk_widget_get_visible(album_tracks_page_.get())) return;
    if (cloud_browse_mode_) {
        load_cloud_library();
        return;
    }
}

} // namespace lollypop
