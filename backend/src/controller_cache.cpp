#include "controller_internal.hpp"
#include "controller.hpp"
#include "manager.hpp"
#include "event_bus.hpp"
#include "timing.hpp"
#include "external_providers.hpp"
#include <json.hpp>

#include <glib.h>

#include "remote/cached_cloud_source.hpp"
#include "remote/remote_catalogue.hpp"
#include "remote/remote_media_cache.hpp"
#include "remote/remote_media_ram_cache.hpp"
#include "remote/remote_media_transport.hpp"

#include <glib.h>
#include <glibmm/convert.h>
#include <glibmm/dispatcher.h>

#include <fstream>
#include <iostream>
#include <algorithm>
#include <random>
#include <chrono>
#include <condition_variable>
#include <ctime>
#include <filesystem>
#include <optional>
#include <thread>
#include <unordered_set>

namespace lollypop {

namespace {
std::string metadata_cache_path() {
    const char* home = g_get_home_dir();
    const std::string base = home ? std::string(home) +
                                        "/.local/share/lollypop-cpp"
                                  : std::string("/tmp/lollypop-cpp");
    return base + "/metadata_cache.json";
}

json metadata_fingerprint(StorageManager* storage) {
    int64_t play_count = 0, liked = 0, max_last_played = 0, max_date_added = 0;
    int64_t track_artwork = 0, album_artwork = 0, artist_artwork = 0;
    int64_t album_favourites = 0;
    for (const auto& t : storage->get_all_tracks()) {
        play_count += t.play_count;
        liked += t.liked ? 1 : 0;
        max_last_played = std::max(max_last_played, t.last_played);
        max_date_added = std::max(max_date_added, t.date_added);
        track_artwork += t.artwork_path.empty() ? 0 : 1;
    }
    for (const auto& a : storage->get_all_albums()) {
        album_artwork += a.artwork_path.empty() ? 0 : 1;
        album_favourites += a.favorite ? 1 : 0;
    }
    for (const auto& a : storage->get_all_artists()) {
        artist_artwork += a.artwork_path.empty() ? 0 : 1;
    }
    return {{"tracks", storage->get_track_count()},
            {"albums", storage->get_album_count()},
            {"artists", storage->get_artist_count()},
            {"roots", storage->get_library_roots()},
            {"play_count", play_count},
            {"liked", liked},
            {"max_last_played", max_last_played},
            {"max_date_added", max_date_added},
            {"track_artwork", track_artwork},
            {"album_artwork", album_artwork},
            {"artist_artwork", artist_artwork},
            {"album_favourites", album_favourites}};
}

template <typename T>
T json_value(const json& object, const char* key, T fallback) {
    return object.contains(key) ? object.at(key).get<T>() : fallback;
}

json track_to_json(const Track& track) {
    return {
        {"id", track.id},
        {"title", track.title},
        {"artist", track.artist},
        {"album", track.album},
        {"album_artist", track.album_artist},
        {"genre", track.genre},
        {"track_number", track.track_number},
        {"disc_number", track.disc_number},
        {"year", track.year},
        {"duration", track.duration},
        {"file_path", track.file_path},
        {"artwork_path", track.artwork_path},
        {"embedded_lyrics", track.embedded_lyrics},
        {"liked", track.liked},
        {"play_count", track.play_count},
        {"last_played", track.last_played},
        {"date_added", track.date_added},
    };
}

Track track_from_json(const json& value) {
    Track track;
    track.id = json_value<std::string>(value, "id", {});
    track.title = json_value<std::string>(value, "title", {});
    track.artist = json_value<std::string>(value, "artist", {});
    track.album = json_value<std::string>(value, "album", {});
    track.album_artist = json_value<std::string>(value, "album_artist", {});
    track.genre = json_value<std::string>(value, "genre", {});
    track.track_number = json_value<int>(value, "track_number", 0);
    track.disc_number = json_value<int>(value, "disc_number", 0);
    track.year = json_value<int>(value, "year", 0);
    track.duration = json_value<int>(value, "duration", 0);
    track.file_path = json_value<std::string>(value, "file_path", {});
    track.artwork_path = json_value<std::string>(value, "artwork_path", {});
    track.embedded_lyrics = json_value<std::string>(value, "embedded_lyrics", {});
    track.liked = json_value<bool>(value, "liked", false);
    track.play_count = json_value<int>(value, "play_count", 0);
    track.last_played = json_value<int64_t>(value, "last_played", 0);
    track.date_added = json_value<int64_t>(value, "date_added", 0);
    return track;
}

json album_to_json(const Album& album) {
    return {
        {"id", album.id},
        {"title", album.title},
        {"artist", album.artist},
        {"year", album.year},
        {"artwork_path", album.artwork_path},
        {"favorite", album.favorite},
        {"date_added", album.date_added},
        {"track_ids", album.track_ids},
    };
}

Album album_from_json(const json& value) {
    Album album;
    album.id = json_value<std::string>(value, "id", {});
    album.title = json_value<std::string>(value, "title", {});
    album.artist = json_value<std::string>(value, "artist", {});
    album.year = json_value<int>(value, "year", 0);
    album.artwork_path = json_value<std::string>(value, "artwork_path", {});
    album.favorite = json_value<bool>(value, "favorite", false);
    album.date_added = json_value<int64_t>(value, "date_added", 0);
    album.track_ids = json_value<std::vector<std::string>>(value, "track_ids", {});
    return album;
}

json artist_to_json(const Artist& artist) {
    return {
        {"id", artist.id},
        {"name", artist.name},
        {"artwork_path", artist.artwork_path},
        {"date_added", artist.date_added},
        {"album_ids", artist.album_ids},
    };
}

Artist artist_from_json(const json& value) {
    Artist artist;
    artist.id = json_value<std::string>(value, "id", {});
    artist.name = json_value<std::string>(value, "name", {});
    artist.artwork_path = json_value<std::string>(value, "artwork_path", {});
    artist.date_added = json_value<int64_t>(value, "date_added", 0);
    artist.album_ids = json_value<std::vector<std::string>>(value, "album_ids", {});
    return artist;
}

}  // namespace

void BackendController::invalidate_read_caches() {
    std::lock_guard<std::mutex> lock(read_caches_mutex_);
    tracks_cache_valid_ = false;
    tracks_cache_.clear();
    albums_cache_valid_ = false;
    albums_cache_.clear();
    artists_cache_valid_ = false;
    artists_cache_.clear();
    // Increment revision so all revision-based caches (genre counts, etc.)
    // are invalidated on the next read.
    ++library_revision_;
}

bool BackendController::load_metadata_cache() {
    if (!storage_) return false;

    std::ifstream in(metadata_cache_path());
    if (!in) return false;

    json cache;
    try {
        in >> cache;
    } catch (const std::exception&) {
        return false;
    }
    if (cache.value("version", 0) != 1 || !cache.contains("tracks") ||
        !cache.contains("albums") || !cache.contains("artists") ||
        !cache.at("tracks").is_array() || !cache.at("albums").is_array() ||
        !cache.at("artists").is_array()) {
        return false;
    }

    const json fingerprint = metadata_fingerprint(storage_.get());
    if (!cache.contains("fingerprint") || cache.at("fingerprint") != fingerprint) {
        return false;
    }

    std::vector<Track> tracks;
    std::vector<Album> albums;
    std::vector<Artist> artists;
    tracks.reserve(cache.at("tracks").size());
    albums.reserve(cache.at("albums").size());
    artists.reserve(cache.at("artists").size());
    try {
        for (const auto& item : cache.at("tracks")) {
            tracks.push_back(track_from_json(item));
        }
        for (const auto& item : cache.at("albums")) {
            albums.push_back(album_from_json(item));
        }
        for (const auto& item : cache.at("artists")) {
            artists.push_back(artist_from_json(item));
        }
    } catch (const std::exception&) {
        return false;
    }

    std::lock_guard<std::mutex> lock(read_caches_mutex_);
    tracks_cache_ = std::move(tracks);
    albums_cache_ = std::move(albums);
    artists_cache_ = std::move(artists);
    tracks_cache_valid_ = true;
    albums_cache_valid_ = true;
    artists_cache_valid_ = true;
    return true;
}

void BackendController::save_metadata_cache() {
    if (!storage_) return;
    preload_common_queries();

    std::vector<Track> tracks;
    std::vector<Album> albums;
    std::vector<Artist> artists;
    {
        std::lock_guard<std::mutex> lock(read_caches_mutex_);
        tracks = tracks_cache_;
        albums = albums_cache_;
        artists = artists_cache_;
    }

    json serialized_tracks = json::array();
    json serialized_albums = json::array();
    json serialized_artists = json::array();
    for (const auto& track : tracks) serialized_tracks.push_back(track_to_json(track));
    for (const auto& album : albums) serialized_albums.push_back(album_to_json(album));
    for (const auto& artist : artists) serialized_artists.push_back(artist_to_json(artist));

    const json cache = {
        {"version", 1},
        {"generated_at", static_cast<int64_t>(std::time(nullptr))},
        {"fingerprint", metadata_fingerprint(storage_.get())},
        {"tracks", std::move(serialized_tracks)},
        {"albums", std::move(serialized_albums)},
        {"artists", std::move(serialized_artists)},
    };

    const std::string path = metadata_cache_path();
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    // SCN-2: serialize writers and give each call its own temp file so
    // concurrent savers (scan worker, background workers) cannot truncate
    // or rename each other's half-written snapshot.
    static std::mutex metadata_cache_write_mutex;
    std::lock_guard<std::mutex> write_lock(metadata_cache_write_mutex);
    const std::string tmp_path = path + ".tmp." +
        std::to_string(std::hash<std::thread::id>{}(
            std::this_thread::get_id()));
    std::ofstream out(tmp_path, std::ios::trunc);
    if (!out) return;
    out << cache.dump();
    out.close();
    if (!out) { std::filesystem::remove(tmp_path, ec); return; }
    std::filesystem::rename(tmp_path, path, ec);
    if (ec) std::filesystem::remove(tmp_path, ec);
}

void BackendController::preload_common_queries() {
    if (!storage_) return;
    std::lock_guard<std::mutex> lock(read_caches_mutex_);
    if (!tracks_cache_valid_) {
        tracks_cache_ = storage_->get_all_tracks();
        tracks_cache_valid_ = true;
    }
    if (!albums_cache_valid_) {
        albums_cache_ = storage_->get_all_albums();
        albums_cache_valid_ = true;
    }
    if (!artists_cache_valid_) {
        artists_cache_ = storage_->get_all_artists();
        artists_cache_valid_ = true;
    }
}


} // namespace lollypop
