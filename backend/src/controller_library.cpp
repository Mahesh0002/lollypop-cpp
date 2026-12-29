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
#include <unordered_map>
#include <unordered_set>

namespace lollypop {

namespace {
std::string default_music_directory() {
    const char* music_dir = g_get_user_special_dir(G_USER_DIRECTORY_MUSIC);
    if (music_dir && *music_dir) return music_dir;

    const char* home = g_get_home_dir();
    if (home && *home) return std::string(home) + "/Music";
    return {};
}

}  // namespace

void BackendController::scan_library(const std::string& path) {
    // Keep source compatibility while making the default scan nonblocking.
    start_scan_library(path);
}

bool BackendController::scan_default_music_library() {
    const std::string path = default_music_directory();
    if (path.empty()) {
        std::cerr << "BackendController: Could not resolve the Music folder"
                  << std::endl;
        return false;
    }

    std::error_code ec;
    if (!std::filesystem::is_directory(path, ec)) {
        std::cerr << "BackendController: Music folder does not exist: "
                  << path;
        if (ec) std::cerr << " (" << ec.message() << ")";
        std::cerr << std::endl;
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(storage_mutex_);
        if (!storage_) return false;
        // Persist the root so later launches and file-watcher reconciliation
        // know which directories make up the library.
        storage_->add_library_root(path);
    }

    std::cout << "BackendController: Scanning Music folder " << path
              << std::endl;
    return start_scan_library(path);
}

bool BackendController::start_scan_library(const std::string& path) {
    if (!library_manager_ || !storage_ || path.empty()) return false;

    timing::mark("scan_requested");

    {
        std::lock_guard<std::mutex> lock(scan_mutex_);
        scan_progress_ = ScanProgress{};
        pending_scan_path_ = path;
        pending_scan_result_.reset();
    }
    scan_cancel_requested_ = false;

    // Delegate to LibraryManager which runs the scan on its worker thread
    // with a unique work queue (no duplicate paths) and batch storage writes.
    library_manager_->set_scan_progress_callback([this](const ScanProgress& progress) {
        {
            std::lock_guard<std::mutex> lock(scan_mutex_);
            scan_progress_ = progress;
        }
        if (scan_dispatcher_) scan_dispatcher_->emit();
    });
    library_manager_->set_scan_finished_callback([this](bool success, bool cancelled) {
        timing::mark("scan_finished_callback_start");
        {
            std::lock_guard<std::mutex> lock(scan_mutex_);
            pending_scan_result_ = ScanResult{success, cancelled};
            pending_scan_result_->success = success;
            pending_scan_result_->cancelled = cancelled;
        }
        // SCN-2: this runs on the LibraryManager worker thread. Only record
        // the result and marshal to the GTK main context via the dispatcher;
        // post-scan work runs from dispatch_scan_updates() (main thread),
        // which spawns it onto a background worker.
        if (scan_dispatcher_) scan_dispatcher_->emit();
    });

    library_manager_->scan_directory(path, true);
    return true;
}

void BackendController::cancel_scan_library() {
    scan_cancel_requested_ = true;
    if (library_scanner_) {
        library_scanner_->cancel();
    }
    if (library_manager_) {
        library_manager_->cancel();
    }
}

bool BackendController::is_scan_running() const {
    return library_manager_ && library_manager_->is_scanning();
}

void BackendController::dispatch_scan_updates() {
    ScanProgress progress;
    std::optional<ScanResult> result;
    std::string path;
    {
        std::lock_guard<std::mutex> lock(scan_mutex_);
        progress = scan_progress_;
        result.swap(pending_scan_result_);
        // SCN-1: consume pending_scan_path_ only together with a finished
        // result; swapping it on every progress tick lost the path before
        // the scan completed, so the root was never registered/watched.
        if (result) path.swap(pending_scan_path_);
    }
    if (scan_progress_cb_) scan_progress_cb_(progress);
    if (result) {
        if (result->success) {
            // SCN-2: heavy post-scan work off both the scan worker and the
            // GTK thread, spawned from this main-context dispatch.
            spawn_background_worker([this](const WorkerAliveToken& alive) {
                if (!alive->load() || !storage_) return;
                {
                    std::lock_guard<std::mutex> lock(storage_mutex_);
                    storage_->rebuild_smart_playlists();
                }
                apply_local_metadata_pipeline();
                preload_common_queries();
                save_metadata_cache();
                fetch_missing_artist_artwork();
                timing::mark("postscan_scheduled");
                if (alive->load()) schedule_idle_library_changed();
            });
        }
        if (result->success && !path.empty()) {
            {
                std::lock_guard<std::mutex> lock(storage_mutex_);
                if (storage_) storage_->add_library_root(path);
            }
            add_watch_directory(path);
        }
        if (result->success || result->cancelled) emit_library_changed();
        if (scan_finished_cb_) scan_finished_cb_(result->success, result->cancelled);
    }
}

void BackendController::add_watch_directory(const std::string& path) {
    std::cout << "BackendController: Watching directory " << path << std::endl;
    if (!file_watcher_) {
        std::cerr << "BackendController: File watcher not initialized" << std::endl;
        return;
    }
    file_watcher_->add_watch(path, true);
    if (library_manager_) {
        library_manager_->add_library_root(path);
    }
}

void BackendController::remove_watch_directory(const std::string& path) {
    if (!file_watcher_) return;
    file_watcher_->remove_watch(path);
    if (library_manager_) {
        library_manager_->remove_library_root(path);
    }
}

void BackendController::open_uri(const std::string& uri) {
    if (!library_scanner_) return;
    if (!uri.starts_with("file://")) {
        std::cerr << "BackendController: Unsupported URI: " << uri << std::endl;
        return;
    }

    std::string path;
    try {
        path = Glib::filename_from_uri(uri);
    } catch (const Glib::Error& error) {
        std::cerr << "BackendController: Invalid URI " << uri << ": "
                  << error.what() << std::endl;
        return;
    }
    if (path.empty() || !LibraryScanner::is_audio_file(path)) return;

    Track track;
    {
        std::lock_guard<std::mutex> lock(storage_mutex_);
        track = storage_->get_track_by_path(path);
    }
    if (track.id.empty()) {
        library_scanner_->scan_file(path);
        std::lock_guard<std::mutex> lock(storage_mutex_);
        track = storage_->get_track_by_path(path);
    }
    if (!track.id.empty()) {
        play_tracks({track.id}, 0);
    }
}

void BackendController::handle_file_event(const FileEvent& event) {
    // Called on the FileWatcher thread. Never touch storage or UI here.
    {
        std::lock_guard<std::mutex> lock(file_events_mutex_);
        pending_file_events_.push_back(event);
    }
    if (file_event_dispatcher_) file_event_dispatcher_->emit();
}

void BackendController::dispatch_file_events() {
    std::vector<FileEvent> events;
    {
        std::lock_guard<std::mutex> lock(file_events_mutex_);
        events.swap(pending_file_events_);
    }
    for (const auto& event : events) {
        process_file_event(event);
    }
}

void BackendController::process_file_event(const FileEvent& event) {
    auto current_is_under = [this](const std::string& directory) {
        return !current_track_.file_path.empty() &&
               (current_track_.file_path == directory ||
                current_track_.file_path.starts_with(directory + "/"));
    };

    switch (event.type) {
        case FileEventType::Created:
            std::cout << "BackendController: File created: " << event.path << std::endl;
            // Route through LibraryManager so scans are coordinated on its
            // worker thread and never race the scanner directly.
            if (library_manager_ && event.is_dir) {
                library_manager_->scan_directory(event.path, true);
                emit_library_changed();
            } else if (library_manager_ &&
                       LibraryScanner::is_audio_file(event.path)) {
                library_manager_->scan_file(event.path);
                emit_library_changed();
            }
            break;
        case FileEventType::Modified:
            std::cout << "BackendController: File modified: " << event.path << std::endl;
            if (library_manager_ &&
                LibraryScanner::is_audio_file(event.path)) {
                library_manager_->scan_file(event.path);
                if (current_track_.file_path == event.path) {
                    std::lock_guard<std::mutex> lock(storage_mutex_);
                    Track updated = storage_->get_track_by_path(event.path);
                    if (!updated.id.empty()) {
                        current_track_ = updated;
                        duration_ = updated.duration;
                        emit_track_changed(current_track_);
                        if (mpris_server_) {
                            mpris_server_->update_track(current_track_);
                            mpris_server_->update_duration(duration_);
                        }
                    }
                }
                emit_library_changed();
            }
            break;
        case FileEventType::Deleted:
            std::cout << "BackendController: File deleted: " << event.path << std::endl;
            {
                std::lock_guard<std::mutex> lock(storage_mutex_);
                if (event.is_dir) storage_->delete_tracks_under_path(event.path);
                else storage_->delete_track_by_path(event.path);
                storage_->prune_orphaned_entities();
            }
            if (current_is_under(event.path)) {
                stop();
            }
            emit_library_changed();
            break;
        case FileEventType::Moved:
            std::cout << "BackendController: File moved: " << event.path
                      << " -> " << event.dest_path << std::endl;
            {
                std::lock_guard<std::mutex> lock(storage_mutex_);
                if (event.is_dir) storage_->delete_tracks_under_path(event.path);
                else storage_->delete_track_by_path(event.path);
                storage_->prune_orphaned_entities();
            }
            if (current_is_under(event.path)) {
                stop();
            }
            if (library_manager_ && !event.dest_path.empty()) {
                if (event.is_dir) {
                    library_manager_->scan_directory(event.dest_path, true);
                } else if (LibraryScanner::is_audio_file(event.dest_path)) {
                    library_manager_->scan_file(event.dest_path);
                }
            }
            emit_library_changed();
            break;
        case FileEventType::Rescan:
            std::cout << "BackendController: Inotify overflow - full rescan needed"
                      << std::endl;
            if (library_manager_) {
                // Trigger a full rescan through the library manager's unique
                // work queue. We don't know the roots here, so we just signal
                // the library changed and the UI can initiate a rescan.
            }
            emit_library_changed();
            break;
    }
}

std::vector<Track> BackendController::get_all_tracks() {
    std::lock_guard<std::mutex> lock(read_caches_mutex_);
    if (!tracks_cache_valid_) {
        if (!storage_) return {};
        tracks_cache_ = storage_->get_all_tracks();
        tracks_cache_valid_ = true;
    }
    return tracks_cache_;
}

std::vector<Track> BackendController::get_recently_added(int limit) {
    if (!storage_) return {};
    return storage_->get_recently_added(limit);
}

std::vector<Track> BackendController::get_recently_played(int limit) {
    if (!storage_) return {};
    return storage_->get_recently_played(limit);
}

std::vector<Track> BackendController::get_recently_played_page(int limit, int offset) {
    std::lock_guard<std::mutex> lock(storage_mutex_);
    return storage_ ? storage_->get_recently_played_page(limit, offset) : std::vector<Track>{};
}

std::vector<Album> BackendController::get_album_page(int limit, int offset, bool recently_played) {
    std::lock_guard<std::mutex> lock(storage_mutex_);
    return storage_ ? storage_->get_album_page(limit, offset, recently_played) : std::vector<Album>{};
}

std::vector<Track> BackendController::get_liked_tracks() {
    if (!storage_) return {};
    return storage_->get_liked_tracks();
}

std::vector<Track> BackendController::search_tracks(const std::string& query,
                                                    const CancellationToken& cancel) {
    std::vector<Track> results;
    if (storage_) results = storage_->search_tracks(query);
    // [NEW] Merge remote catalogue hits (encoded "remote:<id>" ids play
    // through the existing queue/start path unchanged). Limited to 50 results
    // per page so the UI never builds hundreds of rows at once.
    if (remote_service_ && remote_service_->enabled()) {
        for (auto& track : remote_service_->search_tracks(query, 50, 0, cancel))
            results.push_back(std::move(track));
    }
    return results;
}

Track BackendController::get_track(const std::string& track_id) {
    if (track_id.rfind("remote:", 0) == 0 && remote_service_ && remote_service_->catalogue()) {
        std::string remote_id = track_id.substr(7);
        if (auto info = remote_service_->catalogue()->get_track(remote_id)) {
            if (auto dto = remote_service_->remote_track_to_track(*info)) return *dto;
        }
        return {};
    }
    if (!storage_) return {};
    return storage_->get_track(track_id);
}

std::vector<Album> BackendController::get_all_albums() {
    std::lock_guard<std::mutex> lock(read_caches_mutex_);
    if (!albums_cache_valid_) {
        if (!storage_) return {};
        albums_cache_ = storage_->get_all_albums();
        albums_cache_valid_ = true;
    }
    return albums_cache_;
}

std::vector<Album> BackendController::get_albums_by_artist(const std::string& artist_id) {
    if (!storage_) return {};
    return storage_->get_albums_by_artist(artist_id);
}

Album BackendController::get_album(const std::string& album_id) {
    if (!storage_) return {};
    return storage_->get_album(album_id);
}

std::vector<Artist> BackendController::get_all_artists() {
    std::lock_guard<std::mutex> lock(read_caches_mutex_);
    if (!artists_cache_valid_) {
        if (!storage_) return {};
        artists_cache_ = storage_->get_all_artists();
        artists_cache_valid_ = true;
    }
    return artists_cache_;
}

Artist BackendController::get_artist(const std::string& artist_id) {
    if (!storage_) return {};
    return storage_->get_artist(artist_id);
}

std::vector<Track> BackendController::get_tracks_by_artist(
    const std::string& artist_name) {
    if (!storage_) return {};
    return storage_->get_tracks_by_artist(artist_name);
}

void BackendController::request_artist_info(
    const std::string& artist_name,
    ILibraryService::ArtistInfoCallback callback) {
    if (artist_name.empty() || !callback) return;

    const auto alive = workers_alive_;
    spawn_background_worker(
        [alive, artist_name, callback](const WorkerAliveToken& worker_alive) {
            if (!worker_alive || !worker_alive->load()) return;
            const auto result = ArtistInfoProvider::fetch_biography(artist_name);
            if (!worker_alive->load()) return;

            struct Dispatch {
                std::string name;
                ArtistInfo info;
                ILibraryService::ArtistInfoCallback callback;
                WorkerAliveToken alive;
            };
            auto* payload = new Dispatch{
                artist_name,
                ArtistInfo{result ? result->extract : "",
                           result ? "Wikipedia" : ""},
                callback,
                alive};

            g_idle_add_full(
                G_PRIORITY_DEFAULT_IDLE,
                [](gpointer data) -> gboolean {
                    auto* dispatch = static_cast<Dispatch*>(data);
                    if (dispatch->alive && dispatch->alive->load() &&
                        dispatch->callback) {
                        try {
                            dispatch->callback(dispatch->name,
                                               dispatch->info);
                        } catch (const std::exception& e) {
                            std::cerr
                                << "BackendController: artist info callback "
                                   "threw: "
                                << e.what() << std::endl;
                        } catch (...) {
                            std::cerr
                                << "BackendController: artist info callback "
                                   "threw unknown exception"
                                << std::endl;
                        }
                    }
                    return G_SOURCE_REMOVE;
                },
                payload,
                [](gpointer data) {
                    delete static_cast<Dispatch*>(data);
                });
        });
}

std::vector<Playlist> BackendController::get_all_playlists() {
    return storage_->get_all_playlists();
}

Playlist BackendController::get_playlist(const std::string& playlist_id) {
    return storage_->get_playlist(playlist_id);
}

bool BackendController::create_playlist(const std::string& name) {
    const bool ok = storage_->create_playlist(name);
    if (!ok) return false;
    invalidate_read_caches();
    emit_library_changed();
    return true;
}

bool BackendController::rename_playlist(const std::string& playlist_id,
                                        const std::string& name) {
    const bool ok = storage_->rename_playlist(playlist_id, name);
    if (!ok) return false;
    invalidate_read_caches();
    emit_library_changed();
    return true;
}

bool BackendController::delete_playlist(const std::string& playlist_id) {
    const bool ok = storage_->delete_playlist(playlist_id);
    if (!ok) return false;
    invalidate_read_caches();
    emit_library_changed();
    return true;
}

bool BackendController::add_tracks_to_playlist(
    const std::string& playlist_id,
    const std::vector<std::string>& track_ids) {
    bool ok = true;
    for (const auto& track_id : track_ids) {
        if (!storage_->add_track_to_playlist(playlist_id, track_id)) {
            ok = false;
        }
    }
    if (!ok) return false;
    invalidate_read_caches();
    emit_library_changed();
    return true;
}

void BackendController::add_track_to_playlist(const std::string& playlist_id, const std::string& track_id) {
    (void)add_tracks_to_playlist(playlist_id, {track_id});
}

void BackendController::remove_track_from_playlist(const std::string& playlist_id, const std::string& track_id) {
    std::lock_guard<std::mutex> lock(storage_mutex_);
    storage_->remove_track_from_playlist(playlist_id, track_id);
    invalidate_read_caches();
}

std::vector<Track> BackendController::get_smart_playlist_tracks(
    const std::string& playlist_id) {
    std::lock_guard<std::mutex> lock(storage_mutex_);
    return storage_->get_smart_playlist_tracks(playlist_id);
}

std::vector<Track> BackendController::get_playlist_tracks(
    const std::string& playlist_id) {
    std::lock_guard<std::mutex> lock(storage_mutex_);
    return storage_->get_smart_playlist_tracks(playlist_id);
}

void BackendController::create_smart_playlist(const std::string& name,
                                               const std::string& criteria) {
    {
        std::lock_guard<std::mutex> lock(storage_mutex_);
        if (!storage_->create_smart_playlist(name, criteria)) return;
    }
    {
        std::lock_guard<std::mutex> lock(storage_mutex_);
        storage_->rebuild_smart_playlists();
    }
    emit_library_changed();
}

void BackendController::update_smart_playlist(const std::string& id,
                                               const std::string& name,
                                               const std::string& criteria) {
    if (!storage_->update_smart_playlist(id, name, criteria)) return;
    {
        std::lock_guard<std::mutex> lock(storage_mutex_);
        storage_->rebuild_smart_playlists();
    }
    emit_library_changed();
}

std::vector<std::string> BackendController::get_all_genres() {
    return storage_->get_all_genres();
}

std::vector<Track> BackendController::get_tracks_by_genre(
    const std::string& genre) {
    return storage_->get_tracks_by_genre(genre);
}

std::vector<std::pair<std::string, int>> BackendController::get_genre_track_counts() {
    std::lock_guard<std::mutex> lock(read_caches_mutex_);
    // Revision-based cache: only re-query when the library has changed.
    if (genre_cache_revision_ != library_revision_) {
        if (storage_) {
            genre_counts_cache_ = storage_->get_genre_track_counts();
        } else {
            genre_counts_cache_.clear();
        }
        genre_cache_revision_ = library_revision_;
    }
    return genre_counts_cache_;
}

std::vector<std::string> BackendController::get_library_roots() {
    return storage_->get_library_roots();
}

bool BackendController::add_library_root(const std::string& path) {
    if (path.empty() || !storage_->add_library_root(path)) return false;
    start_scan_library(path);
    return true;
}

bool BackendController::remove_library_root(const std::string& path) {
    return storage_->remove_library_root(path);
}

void BackendController::rescan_library() {
    for (const auto& root : storage_->get_library_roots()) {
        if (is_scan_running()) break;
        start_scan_library(root);
    }
}

std::vector<Album> BackendController::get_favourite_albums() {
    if (!storage_) return {};
    auto all = storage_->get_all_albums();
    std::vector<Album> favourites;
    for (const auto& album : all) {
        if (album.favorite) favourites.push_back(album);
    }
    return favourites;
}

bool BackendController::is_track_liked(const std::string& track_id) {
    auto track = storage_->get_track(track_id);
    return track.liked;
}

bool BackendController::is_album_favorited(const std::string& album_id) {
    return storage_->is_album_favorited(album_id);
}

std::vector<std::string> BackendController::get_sorted_track_ids(
    const std::string& sort_column, bool ascending, const std::string& genre_filter) {
    // Negative limit maps to SQLite LIMIT -1: no artificial 10k truncation.
    std::vector<Track> tracks;
    {
        std::lock_guard<std::mutex> lock(storage_mutex_);
        tracks = storage_->get_tracks_paginated(
            -1, sort_column, "", "", genre_filter);
    }
    std::vector<std::string> ids;
    ids.reserve(tracks.size());
    for (const auto& t : tracks) ids.push_back(t.id);
    // Storage returns ascending order only; reverse for descending sorts.
    if (!ascending) std::reverse(ids.begin(), ids.end());
    return ids;
}

std::vector<Track> BackendController::get_tracks_by_ids(
    const std::vector<std::string>& track_ids) {
    // The playback queue mixes local IDs and "remote:<catalogue id>" IDs.
    // Resolve each namespace from its own store, then restore input order.
    std::vector<std::string> local_ids;
    std::vector<std::string> remote_ids;
    local_ids.reserve(track_ids.size());
    remote_ids.reserve(track_ids.size());
    for (const auto& id : track_ids) {
        if (id.rfind("remote:", 0) == 0) remote_ids.push_back(id);
        else local_ids.push_back(id);
    }

    std::unordered_map<std::string, Track> by_id;
    {
        std::lock_guard<std::mutex> lock(storage_mutex_);
        if (storage_ && !local_ids.empty()) {
            for (auto& track : storage_->get_tracks_by_ids(local_ids)) {
                by_id.emplace(track.id, std::move(track));
            }
        }
    }
    if (remote_service_ && !remote_ids.empty()) {
        for (auto& track : remote_service_->get_tracks_by_ids(remote_ids)) {
            by_id.emplace(track.id, std::move(track));
        }
    }

    std::vector<Track> tracks;
    tracks.reserve(by_id.size());
    for (const auto& id : track_ids) {
        auto it = by_id.find(id);
        if (it != by_id.end()) tracks.push_back(it->second);
    }
    return tracks;
}

TrackPage BackendController::get_track_page(
    const std::string& sort_column,
    bool ascending,
    const std::string& genre_filter,
    const std::string& last_sort_value,
    const std::string& last_id,
    int page_size) {
    std::lock_guard<std::mutex> lock(storage_mutex_);
    // Storage handles descending natively (DESC ordering + < cursor).
    return storage_->get_track_page(
        page_size, sort_column, !ascending, last_sort_value, last_id,
        genre_filter);
}

void BackendController::toggle_like(const std::string& track_id) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(storage_mutex_);
        changed = storage_->toggle_like(track_id);
    }
    if (!changed) return;

    // Let the clicked row's handler finish before pages refresh and destroy
    // the widget that emitted the change, just as for album favourites.
    schedule_idle_library_changed();
}

void BackendController::toggle_favorite_album(const std::string& album_id) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(storage_mutex_);
        changed = storage_->toggle_favorite_album(album_id);
    }
    if (!changed) return;

    // Defer the notification so the tile's clicked handler can finish before
    // pages refresh and destroy/recreate the widget that emitted the change.
    schedule_idle_library_changed();
}


} // namespace lollypop
