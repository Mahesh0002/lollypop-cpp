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
std::string artwork_data_dir() {
    const char* home = g_get_home_dir();
    const std::string base = home ? std::string(home) +
                                        "/.local/share/lollypop-cpp"
                                  : std::string("/tmp/lollypop-cpp");
    return base + "/artwork";
}

bool looks_like_downloaded_artwork(const std::string& path) {
    const std::string name = std::filesystem::path(path).filename().string();
    return name.compare(0, 7, "itunes_") == 0;
}

void backup_downloaded_artwork(const std::string& art_dir) {
    std::error_code ec;
    std::filesystem::create_directories(art_dir + "/itunes-reference", ec);
    for (std::filesystem::directory_iterator it(art_dir, ec), end;
         !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        const std::string name = it->path().filename().string();
        if (!looks_like_downloaded_artwork(name)) continue;
        const auto destination =
            std::filesystem::path(art_dir) / "itunes-reference" / name;
        if (!std::filesystem::exists(destination, ec)) {
            std::filesystem::copy_file(it->path(), destination, ec);
        }
    }
}

}  // namespace

std::string BackendController::get_artwork_path_for_track(
    const std::string& track_id) {
    auto track = storage_->get_track(track_id);
    return track.artwork_path;
}

std::string BackendController::get_artwork_path_for_album(
    const std::string& album_id) {
    auto album = storage_->get_album(album_id);
    return album.artwork_path;
}

std::string BackendController::get_artwork_path_for_artist(
    const std::string& artist_id) {
    auto artist = storage_->get_artist(artist_id);
    return artist.artwork_path;
}

std::string BackendController::find_local_artist_artwork(
    const Artist& artist, bool ignore_stored) {
    if (!ignore_stored && !artist.artwork_path.empty()) {
        return artist.artwork_path;
    }
    if (!storage_ || artist.name.empty()) return "";

    const std::vector<std::string> names = {
        "artist.jpg", "artist.jpeg", "artist.png",
        "cover.jpg", "cover.jpeg", "cover.png", "folder.jpg",
    };

    auto in_directory = [&names](const std::filesystem::path& dir) -> std::string {
        std::error_code ec;
        if (!std::filesystem::is_directory(dir, ec)) return "";
        for (const auto& name : names) {
            const auto candidate = dir / name;
            if (std::filesystem::is_regular_file(candidate, ec)) {
                return candidate.string();
            }
        }
        return "";
    };

    // Prefer art next to the artist's tracks, then one folder level up.
    for (const auto& track : storage_->get_tracks_by_artist(artist.name)) {
        if (track.file_path.empty()) continue;
        const std::filesystem::path file(track.file_path);
        if (!file.has_parent_path()) continue;
        if (auto found = in_directory(file.parent_path()); !found.empty()) return found;
        if (auto found = in_directory(file.parent_path().parent_path()); !found.empty()) return found;
    }

    // Fall back to the first local album cover associated with this artist.
    for (const auto& album : storage_->get_albums_by_artist(artist.id)) {
        if (album.artwork_path.empty() ||
            looks_like_downloaded_artwork(album.artwork_path)) {
            continue;
        }
        std::error_code ec;
        if (std::filesystem::exists(album.artwork_path, ec)) {
            return album.artwork_path;
        }
    }

    return "";
}

void BackendController::fetch_artist_artwork(
    const std::string& artist_id,
    std::function<void(bool success)> callback) {
    // Run on a tracked background worker to avoid blocking the main thread.
    spawn_background_worker(
        [this, artist_id, callback = std::move(callback)](
            const WorkerAliveToken& alive) mutable {
            if (!alive->load() || !storage_) return;

            Artist artist = storage_->get_artist(artist_id);
            if (artist.name.empty()) {
                if (callback && alive->load()) callback(false);
                return;
            }

            // Local folder/album art resolves instantly and works offline.
            if (auto local = find_local_artist_artwork(artist); !local.empty()) {
                const bool ok = storage_->update_artist_artwork(artist_id, local);
                if (ok) {
                    schedule_idle_library_changed();
                    save_metadata_cache();
                }
                if (callback && alive->load()) callback(ok);
                return;
            }

            auto result = ArtworkProvider::fetch_artist_artwork_by_name(artist.name);
            if (!alive->load() || !result) {
                if (callback && alive->load()) callback(false);
                return;
            }

            std::string cache_dir;
            if (const char* home = std::getenv("HOME")) {
                cache_dir = std::string(home) + "/.local/share/lollypop-cpp/artwork";
            } else {
                cache_dir = "/tmp/lollypop-cpp/artwork";
            }

            std::string key = "artist_" + artist.name;
            std::replace(key.begin(), key.end(), '/', '_');
            std::replace(key.begin(), key.end(), ':', '_');

            std::string local_path =
                ArtworkProvider::download_artwork(result->url, cache_dir, key);
            if (!alive->load()) return;
            if (local_path.empty()) {
                if (callback) callback(false);
                return;
            }

            bool success = storage_->update_artist_artwork(artist_id, local_path);
            if (success) {
                schedule_idle_library_changed();
                save_metadata_cache();
                if (artwork_manager_) {
                    artwork_manager_->invalidate(ArtworkManager::make_key("", artist.name));
                }
            }

            if (callback && alive->load()) callback(success);
        });
}

void BackendController::fetch_missing_artist_artwork() {
    spawn_background_worker([this](const WorkerAliveToken& alive) {
        if (!alive->load() || !storage_) return;

        bool changed = false;
        for (const auto& artist : storage_->get_all_artists()) {
            if (!alive->load()) return;
            if (!artist.artwork_path.empty()) continue;

            const std::string local_path = find_local_artist_artwork(artist);
            if (local_path.empty()) continue;

            if (storage_->update_artist_artwork(artist.id, local_path)) {
                changed = true;
            }
        }

        if (changed && alive->load()) {
            // Refresh both the in-memory read model and the on-disk snapshot
            // so a restart cannot restore stale empty artwork paths.
            schedule_idle_library_changed();
            save_metadata_cache();
        }
    });
}

void BackendController::apply_local_metadata_pipeline() {
    if (!storage_ || !library_scanner_) return;

    // Keep the downloaded images for reference before any DB path is replaced.
    backup_downloaded_artwork(artwork_data_dir());

    std::vector<Track> tracks;
    std::vector<Album> albums;
    std::vector<Artist> artists;
    {
        std::lock_guard<std::mutex> lock(storage_mutex_);
        tracks = storage_->get_all_tracks();
        albums = storage_->get_all_albums();
        artists = storage_->get_all_artists();
    }

    const auto album_key = [](const std::string& artist,
                              const std::string& album) {
        return artist.empty() ? album : artist + "|" + album;
    };

    std::unordered_map<std::string, std::string> local_art_by_album;
    std::unordered_map<std::string, std::string> local_art_by_title;
    bool metadata_changed = false;
    int lyrics_imported = 0;

    for (const auto& stored : tracks) {
        if (stored.file_path.empty()) continue;

        const auto cached = library_scanner_->get_cached_track(stored.file_path);
        Track local = cached ? *cached : stored;

        // Embedded artwork extracted by the scanner wins; sidecar folder art is
        // the fallback. A downloaded path is never treated as local artwork.
        std::string art;
        if (!local.artwork_path.empty() &&
            !looks_like_downloaded_artwork(local.artwork_path)) {
            std::error_code ec;
            if (std::filesystem::exists(local.artwork_path, ec)) {
                art = local.artwork_path;
            }
        }
        if (art.empty()) art = find_local_artwork(stored.file_path);
        local.artwork_path = art;

        const bool track_changed =
            local.title != stored.title || local.artist != stored.artist ||
            local.album != stored.album ||
            local.album_artist != stored.album_artist ||
            local.genre != stored.genre ||
            local.track_number != stored.track_number ||
            local.disc_number != stored.disc_number ||
            local.year != stored.year || local.duration != stored.duration ||
            local.embedded_lyrics != stored.embedded_lyrics ||
            local.artwork_path != stored.artwork_path;

        if (cached && track_changed) {
            // insert_track() upserts on file_path and preserves user data such
            // as liked/play counts while refreshing tags from the local files.
            std::lock_guard<std::mutex> lock(storage_mutex_);
            storage_->add_track(local);
        } else if (!cached && track_changed) {
            std::lock_guard<std::mutex> lock(storage_mutex_);
            storage_->update_track_artwork(stored.id, art);
        }
        metadata_changed = metadata_changed || track_changed;

        if (!art.empty()) {
            local_art_by_album.emplace(
                album_key(local.album_artist, local.album), art);
            local_art_by_title.emplace(local.album, art);
        }

        // Sidecar .lrc takes precedence over embedded lyrics; both are local.
        const std::string lrc =
            LyricsManager::read_local_lrc_file(stored.file_path);
        std::string text;
        bool synced = false;
        std::string source;
        if (!lrc.empty()) {
            text = lrc;
            synced = !LyricsManager::parse_lrc(lrc).empty();
            source = "local";
        } else if (!local.embedded_lyrics.empty()) {
            text = local.embedded_lyrics;
            synced = !LyricsManager::parse_lrc(text).empty();
            source = "embedded";
        }
        if (text.empty()) continue;

        std::lock_guard<std::mutex> lock(storage_mutex_);
        const auto existing = storage_->get_lyrics(stored.id);
        if (!existing || existing->text != text || existing->synced != synced) {
            storage_->set_lyrics(stored.id, text, synced, source);
            ++lyrics_imported;
        }
    }

    for (auto& album : albums) {
        std::string art;
        if (auto it = local_art_by_album.find(album_key(album.artist, album.title));
            it != local_art_by_album.end()) {
            art = it->second;
        } else if (auto title_it = local_art_by_title.find(album.title);
                   title_it != local_art_by_title.end()) {
            art = title_it->second;
        }
        if (album.artwork_path == art) continue;

        {
            std::lock_guard<std::mutex> lock(storage_mutex_);
            storage_->update_album_artwork(album.id, art);
        }
        album.artwork_path = art;
        metadata_changed = true;
        if (artwork_manager_) {
            artwork_manager_->invalidate(
                ArtworkManager::make_key(album.artist, album.title));
        }
    }

    for (auto& artist : artists) {
        bool stale = artist.artwork_path.empty() ||
                     looks_like_downloaded_artwork(artist.artwork_path);
        if (!stale) {
            std::error_code ec;
            stale = !std::filesystem::exists(artist.artwork_path, ec);
        }
        if (!stale) continue;

        const std::string art = find_local_artist_artwork(artist, true);
        if (artist.artwork_path == art) continue;

        {
            std::lock_guard<std::mutex> lock(storage_mutex_);
            storage_->update_artist_artwork(artist.id, art);
        }
        artist.artwork_path = art;
        metadata_changed = true;
        if (artwork_manager_) {
            artwork_manager_->invalidate(
                ArtworkManager::make_key("", artist.name));
        }
    }

    if (lyrics_imported > 0) {
        std::cout << "BackendController: imported " << lyrics_imported
                  << " local lyrics entries" << std::endl;
    }
    if (metadata_changed) schedule_idle_library_changed();
}

void BackendController::refresh_album_artwork_from_itunes(bool force) {
    if (!storage_) return;

    constexpr const char* kPrefKey = "metadata.itunes_album_artwork_v3_max";
    if (!force) {
        const auto refresh_done = storage_->get_preference(kPrefKey);
        if (refresh_done && *refresh_done == "1") return;
    }

    std::vector<Album> albums;
    {
        std::lock_guard<std::mutex> lock(storage_mutex_);
        albums = storage_->get_all_albums();
    }
    if (albums.empty()) return;

    spawn_background_worker(
        [this, albums = std::move(albums), kPrefKey](const WorkerAliveToken& alive) mutable {
            std::string cache_dir;
            if (const char* home = std::getenv("HOME")) {
                cache_dir = std::string(home) + "/.local/share/lollypop-cpp/artwork";
            } else {
                cache_dir = "/tmp/lollypop-cpp/artwork";
            }

            int refreshed = 0;
            for (const auto& album : albums) {
                if (!alive->load()) return;
                auto result = iTunesProvider::search_album(album.artist, album.title);
                sleep_alive(alive, 100);   // B138
                if (!alive->load()) return;
                if (!result || result->artwork_url.empty()) continue;

                // Include the requested size in the cache key so the one-time
                // refresh replaces 600px files cached by older builds.
                std::string key = "itunes_album_max_" + album.id;
                std::replace(key.begin(), key.end(), '/', '_');
                std::replace(key.begin(), key.end(), ':', '_');

                const std::string local_path =
                    iTunesProvider::download_artwork(result->artwork_url, cache_dir, key);
                if (!alive->load()) return;
                if (local_path.empty()) continue;

                {
                    std::lock_guard<std::mutex> lock(storage_mutex_);
                    if (!alive->load() || !storage_) return;
                    if (!storage_->update_album_artwork(album.id, local_path)) continue;

                    for (const auto& track : storage_->get_tracks_by_album(album.id)) {
                        if (track.artwork_path != local_path) {
                            storage_->update_track_artwork(track.id, local_path);
                        }
                    }
                }
                ++refreshed;
            }

            if (!alive->load()) return;
            {
                std::lock_guard<std::mutex> lock(storage_mutex_);
                if (!alive->load() || !storage_) return;
                storage_->set_preference(kPrefKey, "1");
            }
            if (refreshed > 0 && alive->load()) schedule_idle_library_changed();
        });
}


} // namespace lollypop
