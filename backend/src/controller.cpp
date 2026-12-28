/**
 * Lollypop C++ - Backend Controller Implementation
 */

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

std::string default_music_directory() {
    const char* music_dir = g_get_user_special_dir(G_USER_DIRECTORY_MUSIC);
    if (music_dir && *music_dir) return music_dir;

    const char* home = g_get_home_dir();
    if (home && *home) return std::string(home) + "/Music";
    return {};
}

using json = nlohmann::json;

std::string metadata_cache_path() {
    const char* home = g_get_home_dir();
    const std::string base = home ? std::string(home) +
                                        "/.local/share/lollypop-cpp"
                                  : std::string("/tmp/lollypop-cpp");
    return base + "/metadata_cache.json";
}

// CTL-2: fingerprint covers mutable per-track/album/artist state, not just
// row counts/roots, so edits (liked, play_count, last_played, artwork,
// favourites) invalidate a stale on-disk snapshot instead of restoring it.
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

std::string artwork_data_dir() {
    const char* home = g_get_home_dir();
    const std::string base = home ? std::string(home) +
                                        "/.local/share/lollypop-cpp"
                                  : std::string("/tmp/lollypop-cpp");
    return base + "/artwork";
}

// Downloaded artwork is kept as a reference before local paths are restored.
bool looks_like_downloaded_artwork(const std::string& path) {
    const std::string name = std::filesystem::path(path).filename().string();
    return name.compare(0, 7, "itunes_") == 0;
}

// Local artwork first: a cover beside the audio file, then one level up.
std::string find_local_artwork(const std::string& file_path) {
    std::error_code ec;
    std::filesystem::path audio(file_path);
    if (!audio.has_parent_path()) return {};

    static const std::vector<std::string> names = {
        "cover.jpg", "cover.jpeg", "cover.png", "folder.jpg",
        "front.jpg", "front.png", "album.jpg", "album.png",
    };
    auto in_directory = [](const std::filesystem::path& dir) {
        std::error_code local_ec;
        if (!std::filesystem::is_directory(dir, local_ec)) return std::string{};
        for (const auto& name : names) {
            const auto candidate = dir / name;
            if (std::filesystem::is_regular_file(candidate, local_ec)) {
                return candidate.string();
            }
        }
        return std::string{};
    };

    if (auto found = in_directory(audio.parent_path()); !found.empty()) return found;
    return in_directory(audio.parent_path().parent_path());
}

// One-time copy of previously downloaded artwork into a reference folder.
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

BackendController::BackendController() {
    scan_dispatcher_ = std::make_unique<Glib::Dispatcher>();
    scan_dispatcher_->connect([this] { dispatch_scan_updates(); });
    file_event_dispatcher_ = std::make_unique<Glib::Dispatcher>();
    file_event_dispatcher_->connect([this] { dispatch_file_events(); });
    lyrics_dispatcher_ = std::make_unique<Glib::Dispatcher>();
    lyrics_dispatcher_->connect([this] { dispatch_lyrics_result(); });

    queue_manager_ = std::make_unique<QueueManager>();
    playback_source_manager_ = std::make_unique<PlaybackSourceManager>(
        audio_engine_, mpris_manager_);
}

BackendController::~BackendController() {
    shutdown();
}

bool BackendController::initialize() {
    std::cout << "BackendController: Initializing..." << std::endl;

    // --- Stage 1: storage ---
    storage_ = std::make_unique<StorageManager>();
    if (!storage_->initialize()) {
        std::cerr << "BackendController: Failed to initialize storage" << std::endl;
        return false;
    }

    // Populate read models from the last known-good snapshot before any page
    // asks for them. A fingerprint mismatch simply falls back to SQLite.
    load_metadata_cache();

    // Restore player preferences before the audio engine starts.
    auto load_bool = [this](const char* key, bool fallback) {
        const auto value = storage_->get_preference(key);
        return value ? (*value == "1") : fallback;
    };
    if (const auto value = storage_->get_preference("player.volume")) {
        try {
            const double restored = std::clamp(std::stod(*value), 0.0, 1.0);
            // A zero preference means the app was previously muted, but there
            // is no separate mute preference. Restoring it makes every new
            // session start silent, so keep the audible default instead.
            if (restored > 0.0) volume_ = restored;
        } catch (...) {
            // Ignore corrupt preference values.
        }
    }
    // Shuffle always starts disabled. Restoring it from the previous session
    // made every launch resume in a random order, which is surprising; the
    // setting is still persisted while the app is running.
    if (const auto value = storage_->get_preference("player.output_device")) {
        output_device_ = *value;
    }
    load_remote_settings();

    bool shuffle = false;
    bool repeat = load_bool("player.repeat", false);
    bool repeat_one = load_bool("player.repeat_one", false);
    if (repeat && repeat_one) repeat_one = false;

    // --- Stage 2: audio engine ---
    audio_engine_ = std::make_shared<AudioEngine>();
    if (!audio_engine_->initialize()) {
        std::cerr << "BackendController: Failed to initialize audio engine" << std::endl;
        // remote_service_ holds a raw StorageManager* obtained from storage_.
        remote_service_.reset();
        storage_.reset();
        return false;
    }
    audio_engine_->set_volume(volume_);
    audio_engine_->set_output_device(output_device_);
    setup_audio_callbacks();

    // --- Stage 2b: remote streaming cache/transport (spec 7/8) ---
    {
        // Disk cache under the user's cache directory (not /tmp).
        const char* cache_dir = g_get_user_cache_dir();
        std::string disk_root = cache_dir ? std::string(cache_dir) + "/lollypop"
                                          : "/tmp/lollypop-cache";
        remote_disk_cache_ = std::make_unique<RemoteMediaCache>(disk_root);
        remote_disk_cache_->set_cache_limit(1ULL * 1024 * 1024 * 1024); // 1 GiB
        remote_disk_cache_->set_ttl_seconds(604800); // 7-day expiry (spec 7.8)
        if (!remote_disk_cache_->initialize()) {
            std::cerr << "BackendController: Failed to initialize disk cache" << std::endl;
        }

        // Bounded RAM stream cache for the 3-song playback window.
        remote_ram_cache_ = std::make_unique<RemoteMediaRamCache>();

        // HTTP transport must allow the repository endpoint and its CDN
        // redirect hosts (HF bucket URLs 302 to *.hf.co CDN). An empty
        // allowlist rejects every redirect, so range streaming fails even
        // though whole-file downloads (which use the repository client's own
        // transport) succeed.
        std::vector<std::string> stream_allowlist;
        if (remote_service_) {
            if (remote_service_->settings().backend == RepositoryBackend::Bucket) {
                stream_allowlist = S3BucketRepositoryClient::default_host_allowlist();
            } else {
                stream_allowlist = HuggingFaceRepositoryClient::default_host_allowlist();
            }
        }
        if (stream_allowlist.empty()) {
            stream_allowlist = S3BucketRepositoryClient::default_host_allowlist();
        }
        remote_transport_ = std::make_unique<RemoteMediaTransport>(
            std::move(stream_allowlist));

        // Inject into the audio engine so cached-source playback works.
        audio_engine_->set_transport(remote_transport_.get());
        audio_engine_->set_disk_cache(remote_disk_cache_.get());
        audio_engine_->set_ram_cache(remote_ram_cache_.get());
    }

    // Expose a working internal source immediately. Deferred initialization
    // replaces this router once MPRIS becomes available.
    playback_source_manager_ = std::make_unique<PlaybackSourceManager>(
        audio_engine_, nullptr);

    // --- Stage 2b: visualizer engine ---
    visualizer_engine_ = std::make_unique<VisualizerEngine>();
    visualizer_engine_->set_audio_engine(audio_engine_.get());
    visualizer_engine_->set_band_count(64);
    visualizer_engine_->set_enabled(true);
    visualizer_engine_->start();

    // Subscribe to spectrum events on EventBus (published by VisualizerEngine).
    // The controller can re-publish or forward to its own visualization callbacks.
    spectrum_subscription_id_ = EventBus::instance().subscribe("spectrum",
        [this](const Event& event) {
            if (auto* frame = std::get_if<SpectrumFrame>(&event.payload)) {
                emit_visualization_changed(frame->magnitudes);
            }
        });

    // --- Stage 3: library scanner ---
    library_scanner_ = std::make_unique<LibraryScanner>();
    {
        const char* home_dir = g_get_home_dir();
        const std::string cache_root = home_dir
            ? std::string(home_dir) + "/.local/share/lollypop-cpp"
            : std::string("/tmp/lollypop-cpp");
        std::error_code ec;
        std::filesystem::create_directories(cache_root, ec);
        library_scanner_->set_incremental_cache_path(
            cache_root + "/scan_cache.bin");
    }

    // --- Stage 4: file watcher ---
    file_watcher_ = std::make_unique<FileWatcher>();
    file_watcher_->set_event_callback([this](const FileEvent& event) {
        handle_file_event(event);
    });

    // --- Stage 5: LibraryManager (scan coordination + unique work queue) ---
    library_manager_ = std::make_unique<LibraryManager>();
    if (!library_manager_->initialize(storage_.get(), library_scanner_.get())) {
        std::cerr << "BackendController: LibraryManager initialization failed"
                  << std::endl;
        library_manager_.reset();
    } else {
        library_manager_->set_track_found_with_cache_callback(
            [this](const Track& track, bool from_cache) {
            if (track.file_path.empty()) return;
            std::lock_guard<std::mutex> lock(storage_mutex_);

            // Restored metadata is only used to ensure the row still exists.
            // Re-upserting it would erase enrichment (genre, year, artwork)
            // written after the original scan.
            if (from_cache) {
                if (storage_ &&
                    storage_->get_track_by_path(track.file_path).id.empty()) {
                    storage_->add_track(track);
                }
                return;
            }

            if (storage_ && !storage_->add_track(track)) {
                std::cerr << "BackendController: Failed to store track "
                          << track.file_path << std::endl;
            }

            // Local-only enrichment: embedded artwork comes from the scanner.
            // Fall back to a cover file beside the audio; never fetch over the
            // network during a scan.
            if (storage_ && track.artwork_path.empty()) {
                const std::string local_art = find_local_artwork(track.file_path);
                if (!local_art.empty()) {
                    Track updated = track;
                    updated.artwork_path = local_art;
                    storage_->update_track_artwork(updated.id, local_art);
                }
            }
        });
        library_manager_->set_error_callback([](const std::string& file,
                                                 const std::string& error) {
            std::cerr << "LibraryScanner: error on " << file << ": "
                      << error << std::endl;
        });

        // Default periodic incremental scan settings (overridden by prefs in deferred init).
        library_manager_->set_periodic_scan_enabled(true);
        library_manager_->set_periodic_scan_interval(std::chrono::minutes(30));
    }

    // Apply queue modes. Deferred services below read these from the manager.
    queue_manager_->set_shuffle(shuffle);
    queue_manager_->set_repeat(repeat_one ? RepeatMode::Track :
                                           (repeat ? RepeatMode::Playlist :
                                                    RepeatMode::None));

    // MPRIS, cache, lyrics, the MPRIS server, and queue restoration are not
    // needed for the first frame. Schedule them after the main loop starts.
    schedule_deferred_initialization();

    std::cout << "BackendController: Initialized successfully" << std::endl;
    return true;
}

void BackendController::schedule_deferred_initialization() {
    cancel_deferred_initialization();
    startup_alive_ = std::make_shared<bool>(true);
    auto* context = new DeferredInitContext{this, startup_alive_};
    startup_idle_context_ = context;
    startup_idle_id_ = g_idle_add_full(
        G_PRIORITY_LOW,
        &BackendController::deferred_init_idle,
        context,
        &BackendController::deferred_init_destroy);
}

void BackendController::cancel_deferred_initialization() {
    if (startup_alive_) *startup_alive_ = false;
    if (startup_idle_id_ != 0) {
        g_source_remove(startup_idle_id_);
        startup_idle_id_ = 0;
    }
    // The destroy notify owns the context and clears startup_idle_context_.
}

void BackendController::deferred_init_destroy(gpointer data) {
    auto* context = static_cast<DeferredInitContext*>(data);
    if (!context) return;
    if (context->self) {
        context->self->startup_idle_id_ = 0;
        if (context->self->startup_idle_context_ == context) {
            context->self->startup_idle_context_ = nullptr;
        }
    }
    delete context;
}

gboolean BackendController::deferred_init_idle(gpointer data) {
    auto* context = static_cast<DeferredInitContext*>(data);
    if (!context || !context->self || !context->alive || !*context->alive) {
        return G_SOURCE_REMOVE;
    }
    // Never let an exception escape into GLib's C main loop: that would skip
    // the destroy notify and leak the idle context.
    try {
        context->self->initialize_deferred_services();
    } catch (const std::exception& e) {
        std::cerr << "BackendController: deferred initialization failed: "
                  << e.what() << std::endl;
    } catch (...) {
        std::cerr << "BackendController: deferred initialization failed"
                  << std::endl;
    }
    return G_SOURCE_REMOVE;
}

gboolean BackendController::seek_debounce_timeout(gpointer data) {
    auto* self = static_cast<BackendController*>(data);
    if (!self) return G_SOURCE_REMOVE;

    double seek_pos = self->pending_seek_position_;

    self->seek_debounce_timer_id_ = 0;
    self->seek_pending_ = false;

    // Commit the seek. The position_ was already updated immediately for
    // UI responsiveness during scrubbing.
    if (self->playback_source_manager_ && self->audio_engine_) {
        self->playback_source_manager_->seek(seek_pos);
    }
    return G_SOURCE_REMOVE;
}

void BackendController::initialize_deferred_services() {
    if (!storage_ || !audio_engine_) return;

    // External MPRIS players and source routing.
    mpris_manager_ = std::make_shared<MprisManager>();
    if (!mpris_manager_->initialize()) {
        std::cerr << "BackendController: MPRIS unavailable, continuing without it"
                  << std::endl;
        mpris_manager_.reset();
    }
    playback_source_manager_ = std::make_unique<PlaybackSourceManager>(
        audio_engine_, mpris_manager_);
    if (mpris_manager_) setup_mpris_callbacks();

    // Cache and lyrics. Cache must exist before LyricsManager.
    cache_manager_ = std::make_unique<CacheManager>();
    if (!cache_manager_->initialize(
            "/tmp/lollypop-cpp-cache", 64ull * 1024 * 1024)) {
        std::cerr << "BackendController: CacheManager initialization failed"
                  << std::endl;
        cache_manager_.reset();
    }

    // Artwork manager (uses same cache)
    artwork_manager_ = std::make_unique<ArtworkManager>();
    if (!artwork_manager_->initialize(
            "/tmp/lollypop-cpp-cache/artwork", 64ull * 1024 * 1024)) {
        std::cerr << "BackendController: ArtworkManager initialization failed"
                  << std::endl;
        artwork_manager_.reset();
    } else {
        // Set up external artwork fetching
        artwork_manager_->set_extract_fn(make_artwork_extract_fn());
    }

    // Artwork, tags and lyrics come from the local Music folder. iTunes is
    // available only as an explicit fallback (refresh_album_artwork_from_itunes).

    lyrics_manager_ = std::make_unique<LyricsManager>();
    if (!lyrics_manager_->initialize(
            storage_.get(), cache_manager_.get(),
            "/tmp/lollypop-cpp-cache/lyrics")) {
        std::cerr << "BackendController: LyricsManager initialization failed"
                  << std::endl;
        lyrics_manager_.reset();
    } else {
        // Set up external lyrics fetching (LRCLIB)
        lyrics_manager_->set_fetch_fn(make_lyrics_fetch_fn());
    }

    // Export Lollypop as an MPRIS player.
    mpris_server_ = std::make_unique<MprisServer>();
    if (!mpris_server_->initialize()) {
        std::cerr << "BackendController: MPRIS server unavailable" << std::endl;
        mpris_server_.reset();
    } else {
        setup_mpris_server_callbacks();
        mpris_server_->update_volume(volume_);
        mpris_server_->update_shuffle(get_shuffle());
        mpris_server_->update_loop_state(
            get_repeat_one() ? 2 : (get_repeat() ? 1 : 0));
        sync_mpris_capabilities();
    }

    // KDE Connect devices (optional): phone pairing/reachability only.
    // Playback control from the phone already flows through the MPRIS
    // server above; KDE Connect provides no audio sink to route to.
    kdeconnect_manager_ = std::make_unique<KdeConnectManager>();
    if (kdeconnect_manager_->start()) {
        kdeconnect_manager_->set_devices_changed_callback(
            [this](const std::vector<KdeDeviceInfo>& devices) {
                emit_kde_devices_changed(devices);
            });
        kdeconnect_manager_->refresh();
    } else {
        kdeconnect_manager_.reset();
    }


    // CAVA visualizer for external/system audio capture (optional).
    cava_visualizer_ = std::make_unique<CavaVisualizer>();
    if (cava_visualizer_->start()) {
        cava_visualizer_->set_points_callback([this](const std::vector<float>& points) {
            emit_visualization_changed(points);
        });
    } else {
        std::cerr << "BackendController: CAVA visualizer unavailable, using internal visualizer only"
                  << std::endl;
        cava_visualizer_.reset();
    }

    // Periodic incremental scanning: restore prefs and ensure roots are watched.
    {
        bool periodic_enabled = true;
        int periodic_minutes = 30;
        std::vector<std::string> roots;
        {
            std::lock_guard<std::mutex> lock(storage_mutex_);
            if (storage_) {
                if (auto v = storage_->get_preference("library.periodic_scan_enabled")) {
                    periodic_enabled = (*v != "0" && *v != "false");
                }
                if (auto v = storage_->get_preference("library.periodic_scan_interval_min")) {
                    try {
                        periodic_minutes = std::max(1, std::min(1440, std::stoi(*v)));
                    } catch (...) {}
                }
                roots = storage_->get_library_roots();
            }
        }
        if (library_manager_) {
            library_manager_->set_periodic_scan_interval(std::chrono::minutes(periodic_minutes));
            library_manager_->set_periodic_scan_enabled(periodic_enabled);
            for (const auto& root : roots) {
                library_manager_->add_library_root(root);
                add_watch_directory(root);
            }
            if (!roots.empty()) {
                std::cout << "BackendController: Periodic scan "
                          << (periodic_enabled ? "enabled" : "disabled")
                          << " (" << periodic_minutes << " min), roots="
                          << roots.size() << std::endl;
            }
        }
    }

    // Warm the read models and write a snapshot for the next launch. This runs
    // on a low-priority idle callback, after the first frame is on screen.
    preload_common_queries();
    save_metadata_cache();
    // Backfill artist artwork from local folders/album covers. This is fast
    // and offline; the explicit fetch_artist_artwork() API remains the
    // network-backed path.
    fetch_missing_artist_artwork();

    restore_saved_queue();
    if (remote_service_ && remote_service_->enabled()) refresh_remote_catalogue();
}

void BackendController::restore_saved_queue() {
    // CTL-5: never clobber a queue/playback the user already started while
    // deferred initialization was pending.
    if (user_started_playback_ || !queue_manager_->entries().empty() ||
        playing_ || !current_track_.id.empty()) {
        return;
    }
    // [NEW] Queue v2 restore (spec 6.5). Falls through to the legacy v1
    // path below when no valid v2 document exists.
    {
        std::optional<std::string> saved_v2;
        {
            std::lock_guard<std::mutex> lock(storage_mutex_);
            if (storage_) saved_v2 = storage_->get_preference("player.queue.v2");
        }
        if (saved_v2) {
            try {
                json doc = json::parse(*saved_v2);
                if (doc.value("version", 0) == 2 && doc.contains("entries") &&
                    doc["entries"].is_array() && !doc["entries"].empty()) {
                    std::vector<QueueEntry> queue_entries;
                    std::vector<RemoteQueueMeta> metas;
                    std::vector<std::string> local_ids;
                    auto entries = doc["entries"];
                    for (auto& e : entries) {
                        std::string kind = e.value("kind", std::string{});
                        if (kind == "local") {
                            local_ids.push_back(e.value("track_id", std::string{}));
                        }
                    }
                    std::unordered_set<std::string> existing_local;
                    {
                        std::lock_guard<std::mutex> lock(storage_mutex_);
                        if (storage_ && !local_ids.empty()) {
                            for (auto& t : storage_->get_tracks_by_ids(local_ids))
                                existing_local.insert(t.id);
                        }
                    }
                    size_t restored = 0;
                    size_t requested = doc.value("current_index", size_t{0});
                    std::unordered_set<std::string> seen_entry_ids;
                    for (size_t i = 0; i < entries.size(); ++i) {
                        auto& e = entries[i];
                        std::string kind = e.value("kind", std::string{});
                        std::string entry_id = e.value("entry_id", std::string{});
                        if (entry_id.empty() || !seen_entry_ids.insert(entry_id).second) {
                            // Ensure restored queue has stable unique entry IDs.
                            entry_id = "qe-restored-" + std::to_string(i) + "-" +
                                       std::to_string(reinterpret_cast<uintptr_t>(this) & 0xffff);
                            if (!seen_entry_ids.insert(entry_id).second) {
                                entry_id = "qe-restored-" + std::to_string(i);
                            }
                        }
                        if (kind == "local") {
                            std::string tid = e.value("track_id", std::string{});
                            if (tid.empty() || !existing_local.count(tid)) continue;
                            queue_entries.push_back(QueueEntry{std::move(entry_id), std::move(tid)});
                        } else if (kind == "remote") {
                            RemoteQueueMeta meta;
                            meta.remote_track_id = e.value("remote_track_id", std::string{});
                            meta.sha256 = e.value("sha256", std::string{});
                            meta.preference = parse_source_preference(
                                e.value("source_preference", std::string{"automatic"}));
                            meta.local_track_id = e.value("local_track_id", std::string{});
                            meta.title = e.value("title", std::string{});
                            meta.artist = e.value("artist", std::string{});
                            std::string effective_id = meta.remote_track_id;
                            meta.availability = "unavailable";
                            if (remote_service_ && remote_service_->catalogue()) {
                                auto* catalogue = remote_service_->catalogue();
                                if (!effective_id.empty() && catalogue->get_track(effective_id)) {
                                    meta.availability = "available";
                                } else if (!meta.sha256.empty()) {
                                    auto matches = catalogue->find_tracks_by_sha256(meta.sha256);
                                    if (matches.size() == 1) {
                                        effective_id = matches[0].id;
                                        meta.remote_track_id = effective_id;
                                        meta.availability = "available";
                                    }
                                }
                            }
                            if (effective_id.empty()) continue;
                            queue_entries.push_back(QueueEntry{std::move(entry_id), "remote:" + effective_id});
                            metas.push_back(meta);
                        } else {
                            continue;
                        }
                        if (i < requested) ++restored;
                    }
                    if (!queue_entries.empty()) {
                        for (auto& meta : metas) remote_meta_[meta.remote_track_id] = meta;
                        // restored counts surviving entries that preceded the
                        // saved current index; clamp to the last valid entry.
                        if (restored >= queue_entries.size()) restored = queue_entries.size() - 1;
                        queue_manager_->set_queue_entries(queue_entries, restored);
                        emit_queue_changed();
                        return;
                    }
                }
            } catch (...) {
                // Corrupt v2 falls back to the legacy v1 document.
            }
        }
    }

    std::vector<std::string> valid_ids;
    size_t restored_index = 0;

    {
        std::lock_guard<std::mutex> lock(storage_mutex_);
        if (!storage_) return;

        const auto saved_queue = storage_->get_preference("player.queue");
        if (!saved_queue) return;

        std::vector<std::string> ids;
        std::string buf;
        for (char c : *saved_queue) {
            if (c == '\n') {
                if (!buf.empty()) { ids.push_back(buf); buf.clear(); }
            } else {
                buf += c;
            }
        }
        if (!buf.empty()) ids.push_back(buf);
        if (ids.empty()) return;

        size_t requested_index = 0;
        if (const auto saved_index = storage_->get_preference("player.queue_index")) {
            try {
                requested_index = static_cast<size_t>(std::stoul(*saved_index));
            } catch (...) {
                // Ignore corrupt preference values.
            }
        }

        // One batched lookup instead of one query per saved track ID.
        const auto tracks = storage_->get_tracks_by_ids(ids);
        size_t matched = 0;
        for (size_t i = 0; i < ids.size() && matched < tracks.size(); ++i) {
            if (tracks[matched].id != ids[i]) continue;
            if (i < requested_index) ++restored_index;
            valid_ids.push_back(ids[i]);
            ++matched;
        }
    }

    if (valid_ids.empty()) return;
    if (restored_index >= valid_ids.size()) {
        restored_index = valid_ids.size() - 1;
    }
    queue_manager_->set_queue(valid_ids, restored_index);
    emit_queue_changed();
}

void BackendController::shutdown() {
    if (shutdown_complete_) return;
    shutdown_complete_ = true;
    std::cout << "BackendController: Shutting down..." << std::endl;

    // Ask every ad-hoc worker to finish before tearing down their dependencies.
    {
        std::lock_guard<std::mutex> lock(workers_mutex_);
        if (workers_alive_) workers_alive_->store(false);
    }
    // CTL-1: wake lyrics-fetch waits promptly instead of letting them sit
    // out the full 30 s timeout; CTL-3: drop tracked idle sources that
    // capture `this` before any further teardown.
    load_request_generation_.fetch_add(1);
    {
        std::lock_guard<std::mutex> lock(remote_cancel_mutex_);
        current_remote_cancel_.request_cancel();
        current_window_cancel_.request_cancel();
    }
    notify_lyrics_waits();
    // Reset the dispatcher so queued lyrics callbacks cannot fire after
    // storage_ / audio_engine_ teardown.
    lyrics_dispatcher_.reset();
    // Detach the artwork-ready callback before removing tracked idle sources so
    // no new idle can be scheduled during teardown.
    if (remote_service_) remote_service_->set_artwork_ready_callback(nullptr);
    remove_tracked_idle_sources();

    // Cancel pending audio recovery retry.
    if (audio_error_retry_timer_id_ != 0) {
        g_source_remove(audio_error_retry_timer_id_);
        audio_error_retry_timer_id_ = 0;
    }
    audio_error_recovery_scheduled_.store(false);

    // Cancel sleep timer.
    if (sleep_timer_id_ != 0) {
        g_source_remove(sleep_timer_id_);
        sleep_timer_id_ = 0;
    }
    sleep_deadline_ = {};

    // Detach callbacks that capture this before any subsystem can invoke them.
    if (audio_engine_) {
        audio_engine_->set_position_callback(nullptr);
        audio_engine_->set_state_callback(nullptr);
        audio_engine_->set_eos_callback(nullptr);
        audio_engine_->set_error_callback(nullptr);
        audio_engine_->set_load_state_callback(nullptr);
        audio_engine_->set_buffering_progress_callback(nullptr);
    }
    if (mpris_server_) {
        mpris_server_->set_playback_state_changed_callback(nullptr);
        mpris_server_->set_track_changed_callback(nullptr);
        mpris_server_->set_seek_callback(nullptr);
        mpris_server_->set_set_position_callback(nullptr);
        mpris_server_->set_volume_changed_callback(nullptr);
        mpris_server_->set_loop_state_changed_callback(nullptr);
        mpris_server_->set_shuffle_changed_callback(nullptr);
        mpris_server_->set_next_callback(nullptr);
        mpris_server_->set_previous_callback(nullptr);
        mpris_server_->set_play_pause_callback(nullptr);
        mpris_server_->set_stop_callback(nullptr);
        mpris_server_->set_open_uri_callback(nullptr);
        mpris_server_->set_raise_callback(nullptr);
    }
    if (mpris_manager_) {
        mpris_manager_->set_active_player_changed_callback(nullptr);
        mpris_manager_->set_playback_state_changed_callback(nullptr);
        mpris_manager_->set_position_changed_callback(nullptr);
    }
    if (library_manager_) {
        library_manager_->set_track_found_callback(nullptr);
        library_manager_->set_track_found_with_cache_callback(nullptr);
        library_manager_->set_scan_progress_callback(nullptr);
        library_manager_->set_scan_finished_callback(nullptr);
        library_manager_->set_error_callback(nullptr);
    }
    if (kdeconnect_manager_) {
        kdeconnect_manager_->set_devices_changed_callback(nullptr);
        kdeconnect_manager_->stop();
        kdeconnect_manager_.reset();
    }
    if (file_watcher_) file_watcher_->set_event_callback(nullptr);
    if (cava_visualizer_) cava_visualizer_->set_points_callback(nullptr);

    cancel_deferred_initialization();
    cancel_scan_library();
    if (scan_thread_.joinable()) scan_thread_.join();
    join_background_workers();

    // Cancel any pending seek debounce timer.
    if (seek_debounce_timer_id_ != 0) {
        g_source_remove(seek_debounce_timer_id_);
        seek_debounce_timer_id_ = 0;
    }

    // Stop playback first.
    if (visualizer_engine_) {
        visualizer_engine_->stop();
    }
    // Unsubscribe from EventBus spectrum events before destroying subsystems.
    if (spectrum_subscription_id_ != 0) {
        EventBus::instance().unsubscribe(spectrum_subscription_id_);
        spectrum_subscription_id_ = 0;
    }
    if (audio_engine_) {
        audio_engine_->set_transport(nullptr);
        audio_engine_->set_disk_cache(nullptr);
        audio_engine_->set_ram_cache(nullptr);
        audio_engine_->stop();
    }
    release_current_remote_pin();
    if (remote_service_) {
        remote_service_->shutdown();
        remote_service_.reset();
    }
    if (cava_visualizer_) {
        cava_visualizer_->stop();
    }
    if (cache_manager_) {
        cache_manager_->shutdown();
    }
    if (mpris_server_) {
        mpris_server_->shutdown();
    }
    if (mpris_manager_) {
        mpris_manager_->shutdown();
    }
    if (artwork_manager_) {
        artwork_manager_->shutdown();
    }
    // Stop the file watcher before the dispatcher is destroyed.
    if (file_watcher_) {
        file_watcher_.reset();
    }
    if (library_manager_) {
        library_manager_->shutdown();
    }
    if (lyrics_manager_) {
        lyrics_manager_->shutdown();
    }
    active_scan_scanner_.reset();
    library_scanner_.reset();
    scan_dispatcher_.reset();
    file_event_dispatcher_.reset();
    storage_.reset();
    audio_engine_.reset();
}

void BackendController::set_playing(bool playing) {
    if (playing == playing_) return;
    changing_playback_state_ = true;
    playing_ = playing;
    if (playing) just_started_ = true;
    else just_started_ = false;
    if (mpris_server_) {
        if (playing) {
            mpris_server_->update_playback_status(true);
        } else {
            mpris_server_->update_playback_status(false);
        }
    }
    changing_playback_state_ = false;
    sync_mpris_capabilities();
    emit_playback_state_changed(playing);
}

void BackendController::set_buffering(bool buffering) {
    if (buffering == buffering_) return;
    buffering_ = buffering;
    for (auto& cb : buffering_changed_callbacks_) {
        if (cb) cb(buffering);
    }
}


void BackendController::load_remote_settings() {
    RemoteLibrarySettings settings;
    auto pref = [this](const char* key) {
        return storage_ ? storage_->get_preference(key) : std::nullopt;
    };
    if (auto v = pref("remote.enabled")) settings.enabled = (*v == "1");
    if (auto v = pref("remote.repository"); v && !v->empty()) settings.repository = *v;
    if (auto v = pref("remote.backend"))
        settings.backend = (*v == "dataset") ? RepositoryBackend::Dataset : RepositoryBackend::Bucket;
    if (auto v = pref("remote.bucket.endpoint"); v && !v->empty()) settings.bucket.endpoint = *v;
    if (auto v = pref("remote.bucket.name"); v && !v->empty()) settings.bucket.bucket = *v;
    if (auto v = pref("remote.bucket.region")) settings.bucket.region = *v;
    if (auto v = pref("remote.bucket.key_prefix")) settings.bucket.key_prefix = *v;
    if (auto v = pref("remote.mode")) settings.mode = parse_source_preference(*v);
    if (auto v = pref("remote.cache.limit_bytes")) {
        try { settings.cache_limit_bytes = std::stoull(*v); } catch (...) {}
    }
    if (auto v = pref("remote.auth.file_fallback")) settings.file_fallback_consent = (*v == "1");
    if (auto v = pref("remote.catalogue.revision_pin")) settings.catalogue_revision_pin = *v;
    remote_mode_ = settings.mode;
    if (auto v = pref("remote.audio_source.enabled")) audio_source_enabled_ = (*v == "1");

    const char* data_dir = g_get_user_data_dir();
    const char* config_dir = g_get_user_config_dir();
    std::filesystem::path data_root = std::string(data_dir ? data_dir : g_get_home_dir()) +
                                      "/lollypop-cpp/remote";
    std::filesystem::path config_root = std::string(config_dir ? config_dir : g_get_home_dir()) +
                                        "/lollypop-cpp";
    remote_service_ = std::make_unique<RemoteLibraryService>(storage_.get(), data_root, config_root);
    if (!remote_service_->initialize(settings)) {
        std::cerr << "BackendController: remote subsystem failed to initialize; local playback unaffected" << std::endl;
        remote_service_.reset();
    } else {
        // Deliver asynchronously-warmed artwork back to the currently playing
        // track without blocking the worker that fetched it.
        remote_service_->set_artwork_ready_callback(
            [this](std::string artwork_sha256, std::string cached_path) {
                if (shutdown_complete_) return;
                std::string path_copy;
                {
                    std::lock_guard<std::mutex> lock(remote_artwork_mutex_);
                    if (remote_artwork_cache_.size() > 256 &&
                        !remote_artwork_cache_.count(artwork_sha256)) {
                        remote_artwork_cache_.clear();
                    }
                    remote_artwork_cache_[artwork_sha256] =
                        std::move(cached_path);
                    path_copy = remote_artwork_cache_[artwork_sha256];
                }
                // Marshals to the GTK main thread; never blocks the worker.
                struct ArtworkIdlePayload {
                    BackendController* self;
                    WorkerAliveToken alive;
                    std::shared_ptr<IdleSourceState> state;
                    std::string sha;
                    std::string path;
                };
                auto state = std::make_shared<IdleSourceState>();
                auto* payload = new ArtworkIdlePayload{
                    this, workers_alive_, state, std::move(artwork_sha256),
                    std::move(path_copy)};
                const guint source_id = g_idle_add_full(G_PRIORITY_DEFAULT_IDLE,
                    +[](gpointer data) -> gboolean {
                        auto* p = static_cast<ArtworkIdlePayload*>(data);
                        if (p->self && p->alive && p->alive->load() &&
                            !p->self->shutdown_complete_) {
                            // Notify listeners (search/browse rows) that
                            // artwork is ready, on the main thread.
                            p->self->artwork_ready.emit(p->sha, p->path);
                            // Only refresh the playing track when this cover
                            // belongs to it; unrelated prefetches must not
                            // re-emit track_changed.
                            if (!p->path.empty()) {
                                Track updated;
                                bool have_artwork = false;
                                {
                                    std::lock_guard<std::mutex> lock(
                                        p->self->remote_artwork_mutex_);
                                    if (!p->self->current_remote_artwork_sha256_
                                             .empty() &&
                                        p->sha == p->self->current_remote_artwork_sha256_) {
                                        auto it =
                                            p->self->remote_artwork_cache_.find(p->sha);
                                        if (it != p->self->remote_artwork_cache_.end() &&
                                            !it->second.empty()) {
                                            updated = p->self->current_track_;
                                            updated.artwork_path = it->second;
                                            p->self->current_track_ = updated;
                                            have_artwork = true;
                                        }
                                    }
                                }
                                if (have_artwork)
                                    p->self->emit_track_changed(updated);
                            }
                        }
                        return G_SOURCE_REMOVE;
                    },
                    payload,
                    +[](gpointer data) {
                        auto* p = static_cast<ArtworkIdlePayload*>(data);
                        if (p->self) p->self->finish_idle_source(p->state);
                        delete p;
                    });
                // The artwork callback runs on a prefetcher worker, so the idle
                // can fire before g_idle_add_full() returns. The shared state
                // stays alive for both threads even if payload is freed first.
                publish_idle_source(state, source_id);
            });
    }
}

BackendController::RemoteQueueMeta& BackendController::remote_meta_for(
    const std::string& remote_track_id) {
    auto& meta = remote_meta_[remote_track_id];
    if (meta.remote_track_id.empty()) meta.remote_track_id = remote_track_id;
    return meta;
}

void BackendController::remember_remote_meta(const RemoteTrackInfo& info,
                                             SourcePreference preference) {
    auto& meta = remote_meta_for(info.id);
    meta.remote_track_id = info.id;
    meta.sha256 = info.file_sha256;
    meta.preference = preference;
    meta.title = info.title;
    meta.artist = info.artist;
}

void BackendController::release_current_remote_pin() {
    if (current_pinned_sha256_.empty()) return;
    if (remote_service_ && remote_service_->cache()) {
        remote_service_->cache()->unpin(current_pinned_sha256_, "playback", "controller");
    }
    current_pinned_sha256_.clear();
}

void BackendController::on_audio_load_state(uint64_t request_id, LoadState state,
                                            const std::string& error) {
    if (request_id == 0 || request_id != active_engine_request_) return;
    switch (state) {
        case LoadState::Ready:
            if (audio_engine_) {
                audio_engine_->set_volume(volume_);
                audio_engine_->play();
            }
            break;
        case LoadState::Playing:
            if (!stats_recorded_for_request_ && !current_track_.id.empty()) {
                stats_recorded_for_request_ = true;
                update_play_statistics();
            }
            if (!history_recorded_for_request_) {
                const std::string entry_id = queue_manager_->current_entry_id();
                if (!entry_id.empty()) {
                    history_recorded_for_request_ = true;
                    if (!current_remote_track_id_.empty()) {
                        record_history_entry("remote:" + current_remote_track_id_,
                                             entry_id, "cloud");
                    } else if (!current_track_.id.empty()) {
                        record_history_entry(current_track_.id, entry_id,
                                             "local");
                    }
                }
            }
            if (stats_recorded_for_request_ || history_recorded_for_request_) {
                auto* payload = new std::pair<BackendController*, WorkerAliveToken>(this, workers_alive_);
                g_idle_add_full(G_PRIORITY_DEFAULT_IDLE,
                    [](gpointer data) -> gboolean {
                        auto* p = static_cast<std::pair<BackendController*, WorkerAliveToken>*>(data);
                        if (p->second && p->second->load() && p->first) {
                            p->first->schedule_idle_library_changed();
                        }
                        return G_SOURCE_REMOVE;
                    },
                    payload,
                    [](gpointer data) { delete static_cast<std::pair<BackendController*, WorkerAliveToken>*>(data); });
            }
            consecutive_error_skips_ = 0;
            if (visualizer_engine_ && audio_engine_) {
                visualizer_engine_->set_sample_rate(audio_engine_->get_viz_sample_rate());
            }
            set_playing(true);
            break;
        case LoadState::Failed: {
            set_buffering(false);
            if (!current_remote_track_id_.empty()) {
                auto& meta = remote_meta_for(current_remote_track_id_);
                meta.availability = "unavailable";
                Event event;
                event.type = "remote_availability";
                event.payload = RemoteAvailability{current_remote_track_id_, false};
                EventBus::instance().publish_fifo(event);
            }
            EventBus::instance().publish_fifo(
                Event{"error", EventClass::Fifo, ErrorEvent{error}});
            set_playing(false);
            break;
        }
        case LoadState::Cancelled:
            break;
        default:
            break;
    }
}

RemoteStartResult BackendController::start_remote_queue_entry(const std::string& remote_track_id,
                                                              uint64_t generation) {
    if (remote_track_id.empty() || !remote_service_) {
        return RemoteStartResult::Failed;
    }
    if (generation != load_request_generation_.load()) {
        return RemoteStartResult::Failed;
    }

    stats_recorded_for_request_ = false;
    history_recorded_for_request_ = false;

    current_remote_track_id_ = remote_track_id;
    release_current_remote_pin();
    // Never leak previous track metadata into a newly started remote track.
    current_track_ = Track{};
    duration_ = 0.0;

    auto* catalogue = remote_service_->catalogue();
    auto* resolver = remote_service_->resolver();
    auto& meta = remote_meta_for(remote_track_id);
    meta.preference = remote_mode_;
    meta.availability = "resolving";

    std::string effective_id = remote_track_id;
    std::optional<RemoteTrackInfo> info;
    if (catalogue) {
        info = catalogue->get_track(effective_id);
        if (!info && !meta.sha256.empty()) {
            auto matches = catalogue->find_tracks_by_sha256(meta.sha256);
            if (matches.size() == 1) {
                effective_id = matches[0].id;
                info = matches[0];
                meta.remote_track_id = effective_id;
            }
        }
    }
    if (info) remember_remote_meta(*info, remote_mode_);
    {
        std::lock_guard<std::mutex> lock(remote_artwork_mutex_);
        current_remote_artwork_sha256_ = info ? info->artwork_sha256 : std::string{};
    }

    ResolveRequest request;
    request.remote_track_id = effective_id;
    request.preference = remote_mode_;
    request.request_generation = generation;
    if (storage_) {
        std::optional<StorageManager::TrackAssociation> assoc;
        {
            std::lock_guard<std::mutex> lock(storage_mutex_);
            assoc = storage_->get_association_for_remote(effective_id);
        }
        if (assoc) {
            request.local_track_id = assoc->local_track_id;
            meta.local_track_id = assoc->local_track_id;
            std::lock_guard<std::mutex> lock(storage_mutex_);
            Track local = storage_->get_track(assoc->local_track_id);
            if (!local.id.empty()) request.local_file_path = local.file_path;
        }
    }

    auto resolved = resolver ? resolver->resolve_metadata(request)
                             : Result<ResolveResult>::fail(RemoteErrorCode::Internal, "no resolver");
    if (!resolved) {
        meta.availability = "unavailable";
        Event event;
        event.type = "remote_availability";
        event.payload = RemoteAvailability{remote_track_id, false};
        EventBus::instance().publish_fifo(event);
        if (info && remote_service_) {
            if (auto dto = remote_service_->remote_track_to_track(*info)) current_track_ = *dto;
        } else {
            current_track_ = Track{};
        }
        if (current_track_.id.empty()) current_track_.id = "remote:" + effective_id;
        current_remote_track_id_ = effective_id;
        duration_ = current_track_.duration;
        set_buffering(false);
        return RemoteStartResult::Failed;
    }

    ResolveResult result = resolved.value.value();
    current_remote_track_id_ = effective_id;
    current_media_source_ = result.source;
    meta.remote_track_id = effective_id;
    meta.sha256 = result.content_sha256;
    meta.availability = "available";
    meta.title = result.display_title;
    meta.artist = result.display_artist;
    if (info && remote_service_) {
        if (auto dto = remote_service_->remote_track_to_track(*info)) current_track_ = *dto;
    }
    if (current_track_.title.empty()) current_track_.title = result.display_title;
    if (current_track_.artist.empty()) current_track_.artist = result.display_artist;
    if (current_track_.album.empty()) current_track_.album = result.display_album;
    if (result.duration_seconds > 0)
        current_track_.duration = static_cast<int>(result.duration_seconds);
    if (info && remote_service_ && !info->artwork_sha256.empty()) {
        CancellationToken cancel;
        current_track_.artwork_path =
            remote_service_->prefetch_artwork(*info, cancel);
    }
    if (result.origin == MediaOrigin::Local) current_track_.file_path = request.local_file_path;
    if (result.origin == MediaOrigin::RemoteCache) current_track_.file_path = result.source.uri;
    if (result.origin == MediaOrigin::Remote) current_track_.file_path.clear();
    if (result.origin == MediaOrigin::Local) {
        if (!request.local_track_id.empty()) current_track_.id = request.local_track_id;
    } else {
        current_track_.id = "remote:" + effective_id;
    }
    duration_ = current_track_.duration > 0 ? current_track_.duration : result.duration_seconds;

    if (result.origin != MediaOrigin::Remote) {
        if (result.origin == MediaOrigin::RemoteCache && remote_service_->cache() &&
            !result.content_sha256.empty()) {
            remote_service_->cache()->pin(result.content_sha256, "playback", "controller");
            current_pinned_sha256_ = result.content_sha256;
        }
        LoadOptions options;
        options.load_generation = generation;
        options.expected_duration = duration_ > 0 ? std::optional<double>(duration_) : std::nullopt;
        active_engine_request_ = audio_engine_->load_source(result.source, options);
        set_buffering(active_engine_request_ != 0);
        return RemoteStartResult::Started;
    }

    // Remote track: async stream URL resolution. Return DeferredRemote.
    CancellationToken token;
    {
        std::lock_guard<std::mutex> lock(remote_cancel_mutex_);
        token = current_remote_cancel_;
    }
    set_buffering(true);
    Event load_event;
    load_event.type = "remote_load";
    load_event.payload = RemoteLoadState{generation, static_cast<int>(LoadState::Resolving), {}};
    EventBus::instance().publish_fifo(load_event);

    // Transfer ownership of result to main thread via payload (no shared mutable state).
    struct ResolvePayload {
        std::shared_ptr<std::atomic<bool>> alive;
        BackendController* self;
        uint64_t generation;
        ResolveRequest request;
        Result<ResolveResult> result;
        std::shared_ptr<IdleSourceState> state;
    };
    auto payload = new ResolvePayload{
        workers_alive_, this, generation, request,
        Result<ResolveResult>::fail(RemoteErrorCode::Internal, "pending"),
        std::make_shared<IdleSourceState>()
    };

    if (!spawn_background_worker([this, token, payload, generation](const WorkerAliveToken& alive) {
        if (!alive->load() || generation != load_request_generation_.load()) {
            delete payload;
            return;
        }
        auto* resolver_ptr = remote_service_ ? remote_service_->resolver() : nullptr;
        payload->result = resolver_ptr ? resolver_ptr->resolve_full(payload->request, token)
                                       : Result<ResolveResult>::fail(
                                             RemoteErrorCode::RepositoryUnavailable,
                                             "resolver unavailable");
        if (generation != load_request_generation_.load() || !alive->load()) {
            delete payload;
            return;
        }

        const guint id = g_idle_add_full(G_PRIORITY_DEFAULT,
            [](gpointer data) -> gboolean {
                auto* p = static_cast<ResolvePayload*>(data);
                if (p->alive && *p->alive && p->self && !p->self->shutdown_complete_) {
                    p->self->apply_remote_resolved(p->generation, std::move(p->result));
                }
                return G_SOURCE_REMOVE;
            }, payload,
            +[](gpointer data) {
                auto* p = static_cast<ResolvePayload*>(data);
                if (p->self) p->self->finish_idle_source(p->state);
                delete p;
            });
        if (payload->self) payload->self->publish_idle_source(payload->state, id);
    })) {
        delete payload;
        return RemoteStartResult::Failed;
    }

    return RemoteStartResult::DeferredRemote;
}

void BackendController::apply_remote_resolved(uint64_t generation,
                                              Result<ResolveResult> result) {
    if (shutdown_complete_ || generation != load_request_generation_.load()) return;
    if (!result) {
        set_buffering(false);
        auto& meta = remote_meta_for(current_remote_track_id_);
        meta.availability = "unavailable";
        Event avail;
        avail.type = "remote_availability";
        avail.payload = RemoteAvailability{current_remote_track_id_, false};
        EventBus::instance().publish_fifo(avail);
        EventBus::instance().publish_fifo(
            Event{"error", EventClass::Fifo, ErrorEvent{result.error.message}});
        set_playing(false);
        emit_track_changed(current_track_);
        return;
    }
    ResolveResult resolved = result.value.value();
    // Guard against a stale async completion overwriting a newer track.
    if (current_remote_track_id_.empty() ||
        resolved.remote_track_id != current_remote_track_id_) {
        return;
    }
    // For cloud remote tracks, wrap in a cached-stream source so the audio
    // engine reads through the RAM/disk cache (appsrc) instead of direct HTTP.
    if (resolved.origin == MediaOrigin::Remote &&
        resolved.source.transport == MediaTransport::HttpStream &&
        !resolved.source.uri.empty() && !resolved.content_sha256.empty()) {
        resolved.source.transport = MediaTransport::CachedStream;
        resolved.source.content_id = resolved.content_sha256;
        // total_size unknown (0): CachedCloudSource streams until EOF.
        resolved.source.total_size = 0;
    }
    current_media_source_ = resolved.source;
    // Local playback resolved through the remote resolver is an ordinary local
    // track; leaving current_remote_track_id_ set disables error recovery and
    // mislabels listening history as cloud.
    current_remote_track_id_ = resolved.origin == MediaOrigin::Local
                                   ? std::string{}
                                   : resolved.remote_track_id;
    auto& meta = remote_meta_for(resolved.remote_track_id);
    meta.availability = "available";
    LoadOptions options;
    options.load_generation = generation;
    options.expected_duration =
        duration_ > 0 ? std::optional<double>(duration_) : std::nullopt;
    active_engine_request_ = audio_engine_->load_source(resolved.source, options);
    if (active_engine_request_ == 0) {
        set_buffering(false);
        meta.availability = "unavailable";
        set_playing(false);
        return;
    }
    set_buffering(true);
}

void BackendController::setup_audio_callbacks() {
    // Position updates flow to UI and MPRIS server.
    audio_engine_->set_position_callback([this](double position, double duration) {
        if (duration > 0.0) duration_ = duration;
        if (!seek_pending_) {
            position_ = position;
        }
        // While a scrub is being debounced, keep reporting the requested
        // position instead of the stale pipeline position.
        emit_position_changed(position_, duration_);
        if (mpris_server_) {
            mpris_server_->update_position(position_);
            mpris_server_->update_duration(duration_);
        }
    });

    // Playback state changes: only PlaybackController updates playing_.
    audio_engine_->set_state_callback([this](AudioEngine::PlaybackState state) {
        // Buffering is orthogonal to playing/paused: surface it so the UI can
        // show progress that is waiting on data, then clear it on the next
        // real state.
        if (state == AudioEngine::PlaybackState::Buffering) {
            set_buffering(true);
            return;
        }
        set_buffering(false);
        // Ignore transient states right after we just started playback;
        // the GStreamer pipeline may report Stopped while transitioning
        // to Playing, which would override our playing_=true.
        if (just_started_) {
            just_started_ = false;
            return;
        }
        // Ignore transient Playing state during the PLAYING->PAUSED
        // transition triggered by pause(). Clear the flag once we reach
        // a terminal state (Paused/Stopped/Error).
        if (pausing_) {
            if (state == AudioEngine::PlaybackState::Paused ||
                state == AudioEngine::PlaybackState::Stopped ||
                state == AudioEngine::PlaybackState::Error) {
                pausing_ = false;
            }
            return;
        }
        if (state == AudioEngine::PlaybackState::Buffering) {
            return;
        }
        const bool playing = (state == AudioEngine::PlaybackState::Playing);
        if (playing) {
            was_playing_before_audio_error_ = true;
            audio_error_retry_count_.store(0);
        } else if (state == AudioEngine::PlaybackState::Stopped ||
                   state == AudioEngine::PlaybackState::Error) {
            // Preserve was_playing_before_audio_error_ on Error so recovery can resume.
            if (state == AudioEngine::PlaybackState::Stopped) {
                was_playing_before_audio_error_ = false;
            }
        }
        set_playing(playing);
        if (mpris_server_) {
            if (state == AudioEngine::PlaybackState::Stopped ||
                state == AudioEngine::PlaybackState::Error) {
                mpris_server_->update_stopped();
            } else {
                mpris_server_->update_playback_status(playing);
            }
        }
        sync_mpris_capabilities();
    });

    // End of stream - advance to next track.
    audio_engine_->set_eos_callback([this]() {
        std::cout << "BackendController: End of stream reached" << std::endl;
        const std::string ended_remote_id = current_remote_track_id_;
        if (queue_manager_->repeat_mode() == RepeatMode::Track) {
            // Repeat-track keeps the same song, so its chunks stay valid.
            position_ = 0.0;
            audio_engine_->seek(0.0);
            audio_engine_->play();
            set_playing(true);
            emit_position_changed(0.0, duration_);
            if (mpris_server_) {
                mpris_server_->update_position(0.0);
                mpris_server_->notify_seeked(0.0);
            }
        } else if (audio_engine_->is_gapless_enabled() &&
                   audio_engine_->has_preloaded_next() &&
                   audio_engine_->commit_next_track()) {
            // Gapless: the preloaded next track is now active. Refresh state
            // for the new current queue entry.
            const auto entry_id = queue_manager_->current_entry_id();
            const auto track_id = queue_manager_->track_id_at(
                queue_manager_->current_index());
            if (track_id.rfind("remote:", 0) == 0) {
                current_remote_track_id_ = track_id.substr(7);
                current_track_ = Track{};
                current_track_.id = track_id;
                duration_ = 0.0; // unknown until metadata resolves
            } else {
                std::lock_guard<std::mutex> lock(storage_mutex_);
                current_track_ = storage_->get_track(track_id);
                duration_ = current_track_.duration;
            }
            position_ = 0.0;
            stats_recorded_for_request_ = false;
            history_recorded_for_request_ = false;
            set_playing(true);
            emit_track_changed(current_track_);
            emit_position_changed(0.0, duration_);
            emit_queue_changed();
            if (mpris_server_) {
                mpris_server_->update_track(current_track_,
                                            std::to_string(queue_manager_->current_index()));
                mpris_server_->update_playback_status(true);
                mpris_server_->update_position(0.0);
                mpris_server_->update_duration(duration_);
            }
            sync_mpris_capabilities();
            // The ended song is no longer in the window; drop its RAM chunks
            // and refresh the window around the new current song.
            evict_remote_from_ram(ended_remote_id);
            refresh_remote_cache_window();
        } else {
            // Drop the ended song's RAM chunks before advancing; the new
            // window refresh evicts anything else outside the 3-song window.
            if (queue_manager_->repeat_mode() != RepeatMode::Track) {
                evict_remote_from_ram(ended_remote_id);
            }
            next_track();
        }
    });

    audio_engine_->set_load_state_callback(
        [this](uint64_t request_id, LoadState state, const std::string& error) {
            on_audio_load_state(request_id, state, error);
        });
    audio_engine_->set_buffering_progress_callback([this](int percent) {
        if (percent < 100) set_buffering(true);
        for (auto& cb : buffering_progress_callbacks_) {
            if (cb) cb(percent);
        }
    });

    // Audio engine errors.
    audio_engine_->set_error_callback([this](const std::string& error) {
        std::cerr << "BackendController: Audio engine error: " << error << std::endl;
        // Mark intent to resume if we were playing before the error.
        if (playing_) was_playing_before_audio_error_ = true;
        schedule_audio_error_recovery();
    });


}

gboolean BackendController::audio_error_retry_timeout(gpointer data) {
    auto* self = static_cast<BackendController*>(data);
    self->audio_error_retry_timer_id_ = 0;
    self->execute_audio_error_recovery();
    return G_SOURCE_REMOVE;
}

void BackendController::schedule_audio_error_recovery() {
    if (audio_error_recovery_scheduled_.exchange(true)) return;
    if (shutdown_complete_ || !audio_engine_) {
        audio_error_recovery_scheduled_.store(false);
        return;
    }

    const int attempt = audio_error_retry_count_.load();
    if (attempt >= kMaxAudioErrorRetries) {
        std::cerr << "BackendController: Audio recovery gave up after "
                  << attempt << " attempts" << std::endl;
        audio_error_recovery_scheduled_.store(false);
        audio_error_retry_count_.store(0);
        const bool should_skip = was_playing_before_audio_error_;
        was_playing_before_audio_error_ = false;
        // Unrecoverable: try skipping to next track (bounded) to avoid getting stuck.
        if (should_skip && is_playback_source_internal() &&
            queue_manager_->repeat_mode() != RepeatMode::Track &&
            consecutive_error_skips_ < kMaxConsecutiveErrorSkips) {
            auto next_idx = queue_manager_->next_index();
            if (next_idx.has_value()) {
                ++consecutive_error_skips_;
                std::cerr << "BackendController: Skipping to next track after unrecoverable error ("
                          << consecutive_error_skips_ << "/" << kMaxConsecutiveErrorSkips << ")" << std::endl;
                start_queue_index(*next_idx);
                return;
            }
        }
        consecutive_error_skips_ = 0;
        set_playing(false);
        if (mpris_server_) mpris_server_->update_stopped();
        return;
    }

    // Exponential backoff: 0s, 1s, 2s, 4s (capped).
    const unsigned delay_sec = (attempt == 0) ? 0u : std::min(4u, (1u << (attempt - 1)));
    if (delay_sec == 0) {
        // Run on next idle-ish tick to avoid re-entrancy inside GStreamer callback.
        audio_error_retry_timer_id_ = g_timeout_add(0, &BackendController::audio_error_retry_timeout, this);
    } else {
        std::cerr << "BackendController: Scheduling audio recovery attempt "
                  << (attempt + 1) << "/" << kMaxAudioErrorRetries
                  << " in " << delay_sec << "s" << std::endl;
        audio_error_retry_timer_id_ = g_timeout_add_seconds(delay_sec, &BackendController::audio_error_retry_timeout, this);
    }
}

void BackendController::execute_audio_error_recovery() {
    audio_error_recovery_scheduled_.store(false);
    if (shutdown_complete_ || !audio_engine_) return;
    // Remote failures are handled by the resolver path (re-resolve once,
    // otherwise mark unavailable); the local pipeline rebuild cannot help.
    if (!current_remote_track_id_.empty()) return;

    const int attempt = audio_error_retry_count_.fetch_add(1) + 1;
    std::cerr << "BackendController: Audio recovery attempt " << attempt
              << "/" << kMaxAudioErrorRetries << std::endl;

    if (audio_engine_->recover_from_error()) {
        std::cerr << "BackendController: Error recovery succeeded" << std::endl;
        audio_engine_->set_volume(volume_);
        // Pipeline was rebuilt; re-sync visualizer to negotiated caps.
        if (visualizer_engine_ && audio_engine_) {
            visualizer_engine_->set_sample_rate(audio_engine_->get_viz_sample_rate());
        }
        if (was_playing_before_audio_error_) {
            audio_engine_->play();
            set_playing(true);
            if (mpris_server_) {
                mpris_server_->update_playback_status(true);
                mpris_server_->update_track(current_track_);
            }
        } else {
            // Recovered pipeline but don't auto-play if user wasn't playing.
            if (mpris_server_) mpris_server_->update_track(current_track_);
        }
        audio_error_retry_count_.store(0);
        consecutive_error_skips_ = 0;
        return;
    }

    std::cerr << "BackendController: Error recovery failed (attempt " << attempt << ")" << std::endl;
    // Retry (bounded).
    schedule_audio_error_recovery();
}


void BackendController::setup_mpris_callbacks() {
    if (!mpris_manager_) return;

    // External player events must never overwrite the state exported for our
    // own internal AudioEngine. Otherwise the shell sees a stale "Paused"
    // status and its next PlayPause toggles us in the wrong direction.
    mpris_manager_->set_playback_state_changed_callback([this](bool playing) {
        if (is_playback_source_internal()) return;
        set_playing(playing);
    });

    mpris_manager_->set_position_changed_callback([this](double position, double duration) {
        if (is_playback_source_internal()) return;
        position_ = position;
        duration_ = duration;
        emit_position_changed(position_, duration_);
        if (mpris_server_) {
            mpris_server_->update_position(position_);
            mpris_server_->update_duration(duration_);
        }
    });

    mpris_manager_->set_active_player_changed_callback([this](const MprisPlayerInfo& info) {
        if (is_playback_source_internal()) return;
        set_playing(info.is_playing);
        if (mpris_server_) {
            mpris_server_->update_playback_status(info.is_playing);
        }
    });
}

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

void BackendController::dispatch_lyrics_result() {
    std::vector<PendingLyricsDispatch> dispatches;
    {
        std::lock_guard<std::mutex> lock(pending_lyrics_mutex_);
        dispatches.swap(pending_lyrics_dispatches_);
    }
    for (auto& pending : dispatches) {
        if (!pending.callback) continue;
        try {
            pending.callback(pending.track_id, pending.result);
        } catch (const std::exception& e) {
            std::cerr << "BackendController: lyrics callback threw: "
                      << e.what() << std::endl;
        } catch (...) {
            std::cerr << "BackendController: lyrics callback threw unknown exception"
                      << std::endl;
        }
    }
}

void BackendController::track_idle_source(guint id) {
    if (id == 0) return;
    bool closed = false;
    {
        std::lock_guard<std::mutex> lock(idle_sources_mutex_);
        closed = idle_sources_closed_;
        if (!closed) idle_source_ids_.push_back(id);
    }
    if (closed && g_main_context_find_source_by_id(nullptr, id)) {
        g_source_remove(id);
    }
}

void BackendController::publish_idle_source(
    const std::shared_ptr<IdleSourceState>& state, guint id) {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->done) return;
    state->id = id;
    track_idle_source(id);
}

void BackendController::finish_idle_source(
    const std::shared_ptr<IdleSourceState>& state) {
    guint id = 0;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->done = true;
        id = state->id;
        state->id = 0;
    }
    if (id != 0) untrack_idle_source(id);
}

void BackendController::untrack_idle_source(guint id) {
    std::lock_guard<std::mutex> lock(idle_sources_mutex_);
    auto it = std::find(idle_source_ids_.begin(), idle_source_ids_.end(), id);
    if (it != idle_source_ids_.end()) idle_source_ids_.erase(it);
}

void BackendController::remove_tracked_idle_sources() {
    std::vector<guint> ids;
    {
        std::lock_guard<std::mutex> lock(idle_sources_mutex_);
        idle_sources_closed_ = true;
        ids.swap(idle_source_ids_);
    }
    for (guint id : ids) {
        if (g_main_context_find_source_by_id(nullptr, id)) g_source_remove(id);
    }
}

void BackendController::schedule_idle_library_changed() {
    struct Payload {
        BackendController* self;
        WorkerAliveToken alive;
        std::shared_ptr<IdleSourceState> state;
    };
    auto state = std::make_shared<IdleSourceState>();
    auto* payload = new Payload{this, workers_alive_, state};
    const guint id = g_idle_add_full(
        G_PRIORITY_DEFAULT_IDLE,
        [](gpointer data) -> gboolean {
            auto* p = static_cast<Payload*>(data);
            if (p->alive && p->alive->load() && p->self) {
                try { p->self->emit_library_changed(); } catch (...) {}
            }
            return G_SOURCE_REMOVE;
        },
        payload,
        [](gpointer data) {
            auto* p = static_cast<Payload*>(data);
            if (p->self) p->self->finish_idle_source(p->state);
            delete p;
        });
    publish_idle_source(state, id);
}

uint64_t BackendController::register_lyrics_wait(std::function<void()> notify) {
    const uint64_t id = ++next_lyrics_wait_id_;
    std::lock_guard<std::mutex> lock(lyrics_waits_mutex_);
    lyrics_wait_notifiers_.emplace_back(id, std::move(notify));
    return id;
}

void BackendController::unregister_lyrics_wait(uint64_t id) {
    std::lock_guard<std::mutex> lock(lyrics_waits_mutex_);
    auto it = std::remove_if(lyrics_wait_notifiers_.begin(),
                             lyrics_wait_notifiers_.end(),
                             [id](const auto& entry) { return entry.first == id; });
    lyrics_wait_notifiers_.erase(it, lyrics_wait_notifiers_.end());
}

void BackendController::notify_lyrics_waits() {
    std::vector<std::function<void()>> notifiers;
    {
        std::lock_guard<std::mutex> lock(lyrics_waits_mutex_);
        notifiers.reserve(lyrics_wait_notifiers_.size());
        for (auto& entry : lyrics_wait_notifiers_) notifiers.push_back(entry.second);
    }
    for (auto& notify : notifiers) notify();
}

// B138: interruptible rate-limit sleep for background workers.  The plain
// sleep_for() calls it replaces were API throttles (iTunes/lyrics fetches),
// not busy-polls - but worker shutdown had to wait out the full delay.
template <typename Alive>
void sleep_alive(const Alive& alive, int ms) {
    for (int waited = 0; waited < ms && alive->load(); waited += 10) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

bool BackendController::spawn_background_worker(
    std::function<void(const WorkerAliveToken&)> work) {
    const auto alive = workers_alive_;
    if (!alive || !alive->load()) return false;

    std::lock_guard<std::mutex> lock(workers_mutex_);
    if (!alive->load()) return false;
    // Reap finished workers at runtime so the handle vector stays bounded.
    for (auto it = background_workers_.begin(); it != background_workers_.end(); ) {
        if (it->done->load(std::memory_order_acquire) && it->thread.joinable()) {
            it->thread.join();
            it = background_workers_.erase(it);
        } else {
            ++it;
        }
    }
    auto done = std::make_shared<std::atomic<bool>>(false);
    background_workers_.push_back({
        std::thread([alive, done, work = std::move(work)]() mutable {
            try {
                work(alive);
            } catch (const std::exception& e) {
                std::cerr << "BackendController: background worker threw: "
                          << e.what() << std::endl;
            } catch (...) {
                std::cerr << "BackendController: background worker threw unknown exception"
                          << std::endl;
            }
            done->store(true, std::memory_order_release);
        }),
        done
    });
    return true;
}

void BackendController::join_background_workers() {
    std::vector<BackgroundWorker> workers;
    {
        std::lock_guard<std::mutex> lock(workers_mutex_);
        workers.swap(background_workers_);
    }
    for (auto& worker : workers) {
        if (worker.thread.joinable()) worker.thread.join();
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

std::optional<Lyrics> BackendController::get_lyrics(const std::string& track_id) {
    if (!storage_) return std::nullopt;
    return storage_->get_lyrics(track_id);
}

bool BackendController::set_lyrics(const std::string& track_id,
                                   const std::string& text, bool synced,
                                   const std::string& source) {
    if (!storage_) return false;
    bool result = storage_->set_lyrics(track_id, text, synced, source);
    if (result) emit_library_changed();
    return result;
}

void BackendController::request_lyrics(
    const std::string& track_id,
    LegacyLyricsCallback callback) {
    if (!callback) return;

    // Every request owns its callback; results are queued independently so a
    // concurrent request cannot overwrite an earlier one.
    const auto alive = workers_alive_;
    auto enqueue = [this, alive](const std::string& id, const Lyrics& lyrics,
                                 LegacyLyricsCallback cb) {
        if (!alive || !alive->load()) return;
        {
            std::lock_guard<std::mutex> lock(pending_lyrics_mutex_);
            pending_lyrics_dispatches_.push_back(
                PendingLyricsDispatch{id, lyrics, std::move(cb)});
        }
        if (lyrics_dispatcher_) lyrics_dispatcher_->emit();
    };

    if (lyrics_manager_) {
        // Look up the track for artist/title/file_path/embedded_lyrics.
        Track track;
        {
            std::lock_guard<std::mutex> lock(storage_mutex_);
            track = storage_->get_track(track_id);
        }

        // Remote tracks live in the cloud catalogue, not local storage.
        // Resolve their artist/title so external lyrics providers can match.
        if (track_id.rfind("remote:", 0) == 0) {
            const std::string remote_id = track_id.substr(7);
            if (remote_service_ && remote_service_->catalogue()) {
                if (auto info = remote_service_->catalogue()->get_track(remote_id)) {
                    if (track.artist.empty()) track.artist = info->artist;
                    if (track.title.empty()) track.title = info->title;
                }
            }
            if ((track.artist.empty() || track.title.empty()) &&
                current_remote_track_id_ == remote_id) {
                if (track.artist.empty()) track.artist = current_track_.artist;
                if (track.title.empty()) track.title = current_track_.title;
            }
        }

        // The callback may run synchronously from cache or later on the lyrics
        // worker. The alive token prevents teardown races in both cases.
        lyrics_manager_->request_lyrics(
            track_id,
            track.artist,
            track.title,
            track.file_path,
            track.embedded_lyrics,
            [this, alive, enqueue, cb = std::move(callback)](
                const std::string& fetched_id, const Lyrics& lyrics) mutable {
                if (alive && alive->load() && storage_) {
                    std::lock_guard<std::mutex> lock(storage_mutex_);
                    // Never persist a failed/empty fetch (""" would become
                    // a permanent hit). Explicit clears go via set_lyrics().
                    if (alive->load() && storage_ && !lyrics.text.empty()) {
                        storage_->set_lyrics(fetched_id, lyrics.text,
                                             lyrics.synced, lyrics.source);
                    }
                }
                enqueue(fetched_id, lyrics, std::move(cb));
            });
    } else {
        enqueue(track_id, Lyrics{track_id, "", false, "", 0}, std::move(callback));
    }
}

bool BackendController::has_synced_lyrics(const std::string& track_id) {
    if (lyrics_manager_) {
        auto lyrics = lyrics_manager_->get_lyrics(track_id);
        if (lyrics && lyrics->synced && !lyrics->text.empty()) {
            return true;
        }
    }
    // Fallback: check storage directly
    auto opt = storage_->get_lyrics(track_id);
    return opt && opt->synced && !opt->text.empty();
}

std::string BackendController::get_synced_lyrics(const std::string& track_id) {
    if (lyrics_manager_) {
        auto lyrics = lyrics_manager_->get_lyrics(track_id);
        if (lyrics && lyrics->synced) {
            return lyrics->text;
        }
    }
    auto opt = storage_->get_lyrics(track_id);
    if (opt && opt->synced) {
        return opt->text;
    }
    return "";
}

std::string BackendController::get_plain_lyrics(const std::string& track_id) {
    if (lyrics_manager_) {
        auto lyrics = lyrics_manager_->get_lyrics(track_id);
        if (lyrics && !lyrics->synced) {
            return lyrics->text;
        }
    }
    auto opt = storage_->get_lyrics(track_id);
    if (opt && !opt->synced) {
        return opt->text;
    }
    return "";
}

void BackendController::request_synced_lyrics(const std::string& track_id,
                                              ILyricsService::SyncedLyricsReadyCallback cb) {
    // Reuse the existing lyrics request mechanism
    request_lyrics(track_id, [this, track_id, cb = std::move(cb)](
        const std::string& id, const std::optional<Lyrics>& lyrics) {
        if (cb && lyrics) cb(id, lyrics->text);
        else if (cb) cb(id, "");
    });
}

void BackendController::request_plain_lyrics(const std::string& track_id,
                                             ILyricsService::LyricsReadyCallback cb) {
    request_lyrics(track_id, [this, track_id, cb = std::move(cb)](
        const std::string& id, const std::optional<Lyrics>& lyrics) {
        if (cb && lyrics) cb(id, lyrics->text);
        else if (cb) cb(id, "");
    });
}

bool BackendController::save_synced_lyrics(const std::string& track_id, const std::string& lrc_text) {
    return set_lyrics(track_id, lrc_text, true, "user");
}

bool BackendController::save_plain_lyrics(const std::string& track_id, const std::string& lyrics) {
    return set_lyrics(track_id, lyrics, false, "user");
}

std::string BackendController::get_embedded_synced_lyrics(const std::string& track_id) {
    auto track = storage_->get_track(track_id);
    if (!track.embedded_lyrics.empty()) {
        // Check if embedded lyrics are synced (contain LRC timestamps)
        if (track.embedded_lyrics.find('[') != std::string::npos &&
            track.embedded_lyrics.find(']') != std::string::npos) {
            return track.embedded_lyrics;
        }
    }
    return "";
}

std::string BackendController::get_embedded_plain_lyrics(const std::string& track_id) {
    auto track = storage_->get_track(track_id);
    if (!track.embedded_lyrics.empty()) {
        // Return embedded lyrics as plain text (strip timestamps if present)
        if (track.embedded_lyrics.find('[') != std::string::npos) {
            // Simple strip - the LyricsManager can do better parsing
            return track.embedded_lyrics;
        }
        return track.embedded_lyrics;
    }
    return "";
}

std::vector<std::string> BackendController::get_lyrics_providers() {
    return {"lrclib", "embedded", "local"};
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

namespace {

struct LyricsFetchWait {
    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;
    bool success = false;
};

}  // namespace

void BackendController::fetch_missing_lyrics(
    std::function<void(int fetched, int total)> progress_callback) {
    spawn_background_worker(
        [this, progress_callback = std::move(progress_callback)](
            const WorkerAliveToken& alive) mutable {
            if (!alive->load() || !storage_ || !lyrics_manager_) {
                if (progress_callback && alive->load()) progress_callback(0, 0);
                return;
            }

            std::vector<Track> tracks;
            {
                std::lock_guard<std::mutex> lock(storage_mutex_);
                tracks = storage_->get_all_tracks();
            }
            const int total = static_cast<int>(tracks.size());
            int fetched = 0;
            if (total == 0) {
                if (progress_callback && alive->load()) progress_callback(0, 0);
                return;
            }

            for (const auto& track : tracks) {
                if (!alive->load()) return;

                bool has_lyrics = false;
                {
                    std::lock_guard<std::mutex> lock(storage_mutex_);
                    auto existing = storage_->get_lyrics(track.id);
                    has_lyrics = existing && !existing->text.empty();
                }
                if (has_lyrics) continue;

                // Shared wait state outlives this worker if shutdown cancels it
                // before the lyrics manager invokes the callback.
                auto wait = std::make_shared<LyricsFetchWait>();
                const uint64_t lyrics_wait_id = register_lyrics_wait(
                    [wait] { wait->cv.notify_all(); });
                lyrics_manager_->request_lyrics(
                    track.id, track.artist, track.title, track.file_path,
                    track.embedded_lyrics,
                    [alive, wait](const std::string&, const Lyrics& lyrics) {
                        {
                            std::lock_guard<std::mutex> lock(wait->mutex);
                            wait->done = true;
                            wait->success = !lyrics.text.empty();
                        }
                        wait->cv.notify_one();
                    });

                bool success = false;
                {
                    std::unique_lock<std::mutex> lock(wait->mutex);
                    wait->cv.wait_for(lock, std::chrono::seconds(30), [&] {
                        return !alive->load() || wait->done;
                    });
                    unregister_lyrics_wait(lyrics_wait_id);
                    if (!alive->load()) return;
                    success = wait->success;
                }
                if (success) ++fetched;

                if (progress_callback && alive->load()) {
                    progress_callback(fetched, total);
                }
                sleep_alive(alive, 200);   // B138
            }
        });
}

void BackendController::fetch_all_lyrics(
    std::function<void(int fetched, int total)> progress_callback) {
    spawn_background_worker(
        [this, progress_callback = std::move(progress_callback)](
            const WorkerAliveToken& alive) mutable {
            if (!alive->load() || !storage_ || !lyrics_manager_) {
                if (progress_callback && alive->load()) progress_callback(0, 0);
                return;
            }

            std::vector<Track> tracks;
            {
                std::lock_guard<std::mutex> lock(storage_mutex_);
                tracks = storage_->get_all_tracks();
            }
            const int total = static_cast<int>(tracks.size());
            int fetched = 0;
            if (total == 0) {
                if (progress_callback && alive->load()) progress_callback(0, 0);
                return;
            }

            for (const auto& track : tracks) {
                if (!alive->load()) return;

                auto wait = std::make_shared<LyricsFetchWait>();
                const uint64_t lyrics_wait_id = register_lyrics_wait(
                    [wait] { wait->cv.notify_all(); });
                lyrics_manager_->request_lyrics(
                    track.id, track.artist, track.title, track.file_path,
                    track.embedded_lyrics,
                    [alive, wait](const std::string&, const Lyrics& lyrics) {
                        {
                            std::lock_guard<std::mutex> lock(wait->mutex);
                            wait->done = true;
                            wait->success = !lyrics.text.empty();
                        }
                        wait->cv.notify_one();
                    });

                bool success = false;
                {
                    std::unique_lock<std::mutex> lock(wait->mutex);
                    wait->cv.wait_for(lock, std::chrono::seconds(30), [&] {
                        return !alive->load() || wait->done;
                    });
                    unregister_lyrics_wait(lyrics_wait_id);
                    if (!alive->load()) return;
                    success = wait->success;
                }
                if (success) ++fetched;

                if (progress_callback && alive->load()) {
                    progress_callback(fetched, total);
                }
                sleep_alive(alive, 200);   // B138
            }
        });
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
    std::lock_guard<std::mutex> lock(storage_mutex_);
    return storage_->get_tracks_by_ids(track_ids);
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

void BackendController::play_track(const std::string& track_id) {
    std::cerr << "BackendController: play_track(" << track_id << ")" << std::endl;
    play_tracks({track_id}, 0);
}

void BackendController::play_tracks(const std::vector<std::string>& track_ids, size_t start_index) {
    if (track_ids.empty()) return;

    user_started_playback_ = true;
    queue_manager_->set_queue(track_ids, start_index);
    persist_queue();
    // set_queue() clamps start_index into range; use the clamped cursor so
    // start_queue_index() validates the value that was actually set.
    start_queue_index(queue_manager_->current_index());
}


void BackendController::play_remote_track(const std::string& remote_track_id) {
    if (remote_track_id.empty()) return;
    if (remote_service_ && remote_service_->catalogue()) {
        if (auto info = remote_service_->catalogue()->get_track(remote_track_id))
            remember_remote_meta(*info, remote_mode_);
    }
    play_tracks({"remote:" + remote_track_id}, 0);
}

bool BackendController::enqueue_remote_track(const std::string& remote_track_id, bool next) {
    if (remote_track_id.empty()) return false;
    if (remote_service_ && remote_service_->catalogue()) {
        if (auto info = remote_service_->catalogue()->get_track(remote_track_id))
            remember_remote_meta(*info, remote_mode_);
    }
    remote_meta_for(remote_track_id);
    if (queue_manager_->enqueue("remote:" + remote_track_id, next).empty()) return false;
    user_started_playback_ = true;
    persist_queue();
    emit_queue_changed();
    refresh_remote_cache_window();
    return true;
}

bool BackendController::insert_remote_into_queue(const std::string& remote_track_id,
                                                 size_t index) {
    if (remote_track_id.empty()) return false;
    if (remote_service_ && remote_service_->catalogue()) {
        if (auto info = remote_service_->catalogue()->get_track(remote_track_id))
            remember_remote_meta(*info, remote_mode_);
    }
    remote_meta_for(remote_track_id);
    if (!queue_manager_->insert("remote:" + remote_track_id, index)) return false;
    user_started_playback_ = true;
    persist_queue();
    emit_queue_changed();
    refresh_remote_cache_window();
    return true;
}

void BackendController::set_remote_source_preference(SourcePreference preference) {
    remote_mode_ = preference;
    if (storage_) {
        std::lock_guard<std::mutex> lock(storage_mutex_);
        storage_->set_preference("remote.mode", source_preference_name(preference));
    }
}

void BackendController::refresh_remote_catalogue() {
    if (!remote_service_ || !remote_service_->enabled()) return;
    // Catalogue refresh must not be cancelled by playback starting a new track.
    CancellationToken token;
    auto* service = remote_service_.get();
    spawn_background_worker([this, service, token](const WorkerAliveToken& alive) {
        if (!alive->load()) return;
        auto result = service->refresh_catalogue(token);
        Event event;
        event.type = "remote_catalogue";
        if (result) {
            event.payload = RemoteCatalogueState{result.value.value()->revision(), true, {}};
        } else {
            std::cerr << "BackendController: remote catalogue refresh failed: "
                      << result.error.message << std::endl;
            event.payload = RemoteCatalogueState{{}, false, result.error.message};
        }
        EventBus::instance().publish_fifo(event);
    });
}

bool BackendController::start_queue_index(size_t index) {
    if (!queue_manager_->validate_index(index)) return false;

    // Sync the queue manager cursor to the requested index.
    queue_manager_->set_current_index(index);

    const std::string track_id = queue_manager_->track_id_at(index);
    const uint64_t generation = load_request_generation_.fetch_add(1) + 1;
    {
        std::lock_guard<std::mutex> lock(remote_cancel_mutex_);
        current_remote_cancel_.request_cancel();
        current_remote_cancel_ = CancellationToken();
    }
    if (active_engine_request_ != 0 && audio_engine_) {
        audio_engine_->cancel_load(active_engine_request_);
        active_engine_request_ = 0;
    }
    release_current_remote_pin();
    current_remote_track_id_.clear();
    {
        std::lock_guard<std::mutex> lock(remote_artwork_mutex_);
        current_remote_artwork_sha256_.clear();
    }
    current_media_source_ = MediaSource{};
    stats_recorded_for_request_ = false;
    history_recorded_for_request_ = false;

    audio_error_retry_count_.store(0);
    was_playing_before_audio_error_ = false;
    if (audio_error_retry_timer_id_ != 0) {
        g_source_remove(audio_error_retry_timer_id_);
        audio_error_retry_timer_id_ = 0;
    }
    audio_error_recovery_scheduled_.store(false);

    if (track_id.rfind("remote:", 0) == 0) {
        const std::string remote_id = track_id.substr(7);
        auto r = start_remote_queue_entry(remote_id, generation);
        if (r == RemoteStartResult::Failed) {
            std::cerr << "BackendController: Failed to start remote track: " << remote_id << std::endl;
        }
        position_ = 0.0;
    } else {
        {
            std::lock_guard<std::mutex> lock(storage_mutex_);
            current_track_ = storage_->get_track(track_id);
        }
        duration_ = current_track_.duration;
        position_ = 0.0;

        if (current_track_.id.empty()) {
            std::cerr << "BackendController: Track not found in queue" << std::endl;
            set_buffering(false);
            set_playing(false);
            return false;
        } else if (current_track_.file_path.empty()) {
            std::cerr << "BackendController: Track has no file path: "
                      << current_track_.title << std::endl;
            set_buffering(false);
            set_playing(false);
            return false;
        } else if (audio_source_enabled_) {
            MediaSource source{MediaTransport::LocalFile, current_track_.file_path,
                               "local", {}, 0};
            LoadOptions options;
            options.load_generation = generation;
            options.expected_duration = duration_ > 0 ? std::optional<double>(duration_)
                                                      : std::nullopt;
            active_engine_request_ = audio_engine_->load_source(source, options);
            set_buffering(active_engine_request_ != 0);
            if (active_engine_request_ == 0)
                std::cerr << "BackendController: async load rejected: "
                          << current_track_.file_path << std::endl;
        } else {
            std::cerr << "BackendController: Loading track: " << current_track_.file_path << std::endl;
            active_engine_request_ = audio_engine_->load_track(current_track_.file_path);
            set_buffering(active_engine_request_ != 0);
            if (active_engine_request_ == 0) {
                std::cerr << "BackendController: async load rejected: "
                          << current_track_.file_path << std::endl;
            }
            // Playback will start via on_audio_load_state callback (LoadState::Ready -> play, LoadState::Playing -> set_playing)
        }
    }

    refresh_remote_cache_window();
    emit_track_changed(current_track_);
    emit_position_changed(0.0, duration_);
    emit_queue_changed();

    if (mpris_server_) {
        mpris_server_->update_track(current_track_,
                                    std::to_string(queue_manager_->current_index()));
        if (playing_) {
            mpris_server_->update_playback_status(true);
        } else {
            mpris_server_->update_stopped();
        }
        mpris_server_->update_position(0.0);
        mpris_server_->update_duration(duration_);
    }
    sync_mpris_capabilities();

    return playing_;
}

void BackendController::evict_remote_from_ram(const std::string& remote_track_id) {
    if (!remote_ram_cache_ || remote_track_id.empty()) return;
    std::string sha;
    if (remote_track_id == current_remote_track_id_) {
        sha = current_media_source_.content_id;
    }
    if (sha.empty()) {
        auto it = remote_meta_.find(remote_track_id);
        if (it != remote_meta_.end()) sha = it->second.sha256;
    }
    if (!sha.empty()) remote_ram_cache_->evict_content(sha);
}

void BackendController::evict_current_remote_from_ram() {
    evict_remote_from_ram(current_remote_track_id_);
}

void BackendController::refresh_remote_cache_window() {
    if (!queue_manager_ || !remote_service_ || !remote_service_->enabled() ||
        !remote_ram_cache_ || !remote_disk_cache_ || !remote_transport_) {
        return;
    }
    auto* resolver = remote_service_->resolver();
    if (!resolver) return;

    // Cancel the previous window job and claim a new generation atomically.
    CancellationToken token;
    uint64_t window_gen = 0;
    {
        std::lock_guard<std::mutex> lock(remote_cancel_mutex_);
        current_window_cancel_.request_cancel();
        current_window_cancel_ = CancellationToken();
        token = current_window_cancel_;
        window_gen = ++cache_window_generation_;
    }

    const auto indices = queue_manager_->peek_upcoming_indices(3);
    if (indices.empty()) {
        remote_ram_cache_->set_priority_window({});
        return;
    }

    struct WindowEntry {
        std::string remote_track_id;
    };
    std::vector<WindowEntry> entries;
    for (size_t idx : indices) {
        const std::string track_id = queue_manager_->track_id_at(idx);
        if (track_id.rfind("remote:", 0) != 0) continue;
        entries.push_back({track_id.substr(7)});
    }
    if (entries.empty()) {
        remote_ram_cache_->set_priority_window({});
        return;
    }

    auto* ram_cache = remote_ram_cache_.get();
    auto* disk_cache = remote_disk_cache_.get();
    auto* transport = remote_transport_.get();
    const SourcePreference preference = remote_mode_;
    const size_t chunk_size = RemoteMediaRamCache::kDefaultChunkSize;

    spawn_background_worker([this, resolver, ram_cache, disk_cache, transport,
                             entries, preference, token, window_gen,
                             chunk_size](const WorkerAliveToken& alive) {
        struct ResolvedSong {
            std::string sha256;
            std::string url;
        };
        std::vector<ResolvedSong> songs;
        songs.reserve(entries.size());
        for (const auto& entry : entries) {
            if (!alive->load() || token.cancelled() ||
                window_gen != cache_window_generation_.load()) {
                return;
            }
            ResolveRequest request;
            request.remote_track_id = entry.remote_track_id;
            request.preference = preference;
            request.request_generation = window_gen;
            if (this->storage_) {
                std::optional<StorageManager::TrackAssociation> assoc;
                {
                    std::lock_guard<std::mutex> slock(this->storage_mutex_);
                    assoc = this->storage_->get_association_for_remote(
                        entry.remote_track_id);
                }
                if (assoc) {
                    request.local_track_id = assoc->local_track_id;
                    std::lock_guard<std::mutex> slock(this->storage_mutex_);
                    Track local = this->storage_->get_track(assoc->local_track_id);
                    if (!local.id.empty()) request.local_file_path = local.file_path;
                }
            }
            auto meta = resolver->resolve_metadata(request);
            if (!meta || token.cancelled()) continue;
            auto stream = resolver->resolve_stream_url(
                std::move(meta.value.value()), token);
            if (!stream || token.cancelled()) continue;
            const auto& final_result = stream.value.value();
            if (final_result.origin != MediaOrigin::Remote ||
                final_result.source.transport != MediaTransport::HttpStream ||
                final_result.source.uri.empty() ||
                final_result.content_sha256.empty()) {
                continue;
            }
            songs.push_back({final_result.content_sha256,
                             final_result.source.uri});
        }
        if (!alive->load() || token.cancelled() ||
            window_gen != cache_window_generation_.load()) {
            return;
        }

        // Apply the priority window (current > next > next-next). This evicts
        // the previous song and any chunks outside the window immediately.
        // Guard generation + application with the same mutex used to bump the
        // generation so a newer track switch cannot be overwritten by a stale
        // window job.
        std::vector<std::string> ordered_ids;
        ordered_ids.reserve(songs.size());
        for (const auto& s : songs) ordered_ids.push_back(s.sha256);
        {
            std::lock_guard<std::mutex> lock(remote_cancel_mutex_);
            if (!alive->load() || token.cancelled() ||
                window_gen != cache_window_generation_.load()) {
                return;
            }
            ram_cache->set_priority_window(ordered_ids);
        }

        // Prefetch full songs in priority order, chunk by chunk. Each read_at
        // promotes chunks from disk/cloud into the bounded RAM cache.
        for (const auto& s : songs) {
            // Window worker drives reads itself; no separate prefetch thread.
            CachedCloudSource source(s.sha256, s.url, /*total_size=*/0,
                                     chunk_size, ram_cache, disk_cache,
                                     transport, /*start_prefetch_worker=*/false);
            std::vector<uint8_t> chunk;
            for (uint64_t offset = 0;; offset += chunk_size) {
                if (!alive->load() || token.cancelled() ||
                    window_gen != cache_window_generation_.load()) {
                    return;
                }
                auto res = source.read_at(offset, chunk_size, chunk);
                if (res.bytes_read == 0 || res.eof) break;
            }
        }
    });
}

void BackendController::update_play_statistics() {
    if (current_track_.id.empty()) return;
    // Remote IDs are not rows in local SQLite; recording them violates the
    // local-storage invariant and pollutes play counts.
    if (current_track_.id.rfind("remote:", 0) == 0) return;
    {
        std::lock_guard<std::mutex> lock(storage_mutex_);
        if (storage_) {
            storage_->update_play_count(current_track_.id);
            storage_->update_last_played(current_track_.id);
        }
    }
    invalidate_read_caches();
    current_track_.play_count++;
    current_track_.last_played = static_cast<int64_t>(std::time(nullptr));
}

void BackendController::record_history_entry(const std::string& track_id,
                                             const std::string& entry_id,
                                             const std::string& source) {
    if (track_id.empty()) return;
    HistoryEntry entry{track_id, entry_id, source, std::time(nullptr)};
    {
        std::lock_guard<std::mutex> lock(history_mutex_);
        auto existing = std::find_if(
            history_stack_.begin(), history_stack_.end(),
            [&entry_id](const HistoryEntry& e) { return e.entry_id == entry_id; });
        if (existing != history_stack_.end()) {
            // Revisited entry: refresh its timestamp and move it to the back
            // so history reflects recency without accumulating duplicates.
            *existing = entry;
            if (existing != history_stack_.end() - 1) {
                history_stack_.erase(existing);
                history_stack_.push_back(entry);
            }
        } else {
            history_stack_.push_back(entry);
            if (history_stack_.size() > kMaxHistorySize)
                history_stack_.erase(history_stack_.begin());
        }
    }
    if (storage_) {
        std::lock_guard<std::mutex> slock(storage_mutex_);
        StorageManager::ListeningHistoryEntry e;
        e.track_id = entry.track_id;
        e.entry_id = entry.entry_id;
        e.source = entry.source;
        e.started_at = entry.started_at;
        storage_->record_listening_history(e);
    }
}

void BackendController::toggle_play_pause() {
    if (changing_playback_state_) {
        return;
    }

    // Route through PlaybackSourceManager for source-aware behavior.
    // For internal source with no current track, try to start queue.
    if (!playing_ && current_track_.id.empty() && is_playback_source_internal()) {
        if (!queue_manager_->entries().empty()) {
            start_queue_index(queue_manager_->current_index());
            return;
        }
    }

    // For internal playback, playing_ is authoritative. Drive the engine to
    // the chosen state instead of asking play_pause() to infer it from a
    // possibly stale GStreamer state left by an interrupted pause.
    if (is_playback_source_internal()) {
        if (playing_) {
            pause();
            return;
        }
        pausing_ = false;
        set_playing(true);
        playback_source_manager_->play();
        sync_mpris_capabilities();
        return;
    }

    // External players own their state; delegate the toggle to them.
    playback_source_manager_->play_pause();
    sync_mpris_capabilities();
}

void BackendController::pause() {
    // Route through PlaybackSourceManager for source-aware behavior.
    // The pausing_ flag is still needed for internal audio engine state handling.
    if (is_playback_source_internal()) {
        pausing_ = true;
    }
    set_playing(false);
    set_buffering(false);
    playback_source_manager_->pause();
    sync_mpris_capabilities();
}


gboolean BackendController::sleep_timer_timeout(gpointer data) {
    auto* self = static_cast<BackendController*>(data);
    self->sleep_timer_id_ = 0;
    self->sleep_deadline_ = {};
    if (self->shutdown_complete_) return G_SOURCE_REMOVE;
    std::cout << "BackendController: Sleep timer fired, pausing playback" << std::endl;
    if (self->is_playing()) {
        self->pause();
    }
    return G_SOURCE_REMOVE;
}

void BackendController::set_sleep_timer(int seconds) {
    if (seconds <= 0) {
        cancel_sleep_timer();
        return;
    }
    if (sleep_timer_id_ != 0) {
        g_source_remove(sleep_timer_id_);
        sleep_timer_id_ = 0;
    }
    sleep_deadline_ = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    sleep_timer_id_ = g_timeout_add_seconds(static_cast<guint>(seconds),
                                            &BackendController::sleep_timer_timeout, this);
    std::cout << "BackendController: Sleep timer set for " << seconds << "s" << std::endl;
}

void BackendController::cancel_sleep_timer() {
    if (sleep_timer_id_ != 0) {
        g_source_remove(sleep_timer_id_);
        sleep_timer_id_ = 0;
    }
    sleep_deadline_ = {};
}

int BackendController::sleep_timer_remaining() const {
    if (sleep_timer_id_ == 0) return 0;
    const auto now = std::chrono::steady_clock::now();
    if (now >= sleep_deadline_) return 0;
    const auto remaining = std::chrono::duration_cast<std::chrono::seconds>(sleep_deadline_ - now).count();
    return remaining > 0 ? static_cast<int>(remaining) : 0;
}

IPlayerService::Diagnostics BackendController::get_diagnostics() const {
    IPlayerService::Diagnostics d;
    if (audio_engine_) {
        d.source_sample_rate = audio_engine_->get_source_sample_rate();
        d.source_channels = audio_engine_->get_source_channels();
        d.source_format = audio_engine_->get_source_format();
        d.output_sample_rate = audio_engine_->get_output_sample_rate();
        d.output_channels = audio_engine_->get_output_channels();
        d.output_format = audio_engine_->get_output_format();
        d.bit_perfect_mode = audio_engine_->is_bit_perfect_mode();
        d.bit_perfect_verified = audio_engine_->is_bit_perfect_verified();
    }
    // Determine current source from the media source.
    if (current_media_source_.transport == MediaTransport::LocalFile) {
        d.source = current_media_source_.origin_label.empty()
                       ? "local"
                       : current_media_source_.origin_label;
    } else if (current_media_source_.transport == MediaTransport::CachedStream) {
        d.source = "ram";
    } else if (current_media_source_.transport == MediaTransport::HttpStream) {
        d.source = "cloud";
    } else {
        d.source = "unknown";
    }
    if (remote_ram_cache_) {
        auto stats = remote_ram_cache_->stats();
        d.ram_cache_bytes = stats.bytes_used;
        d.ram_cache_limit = stats.bytes_limit;
        d.ram_cache_chunks = stats.chunks_cached;
        d.ram_cache_hits = stats.hits;
        d.ram_cache_misses = stats.misses;
    }
    if (remote_disk_cache_) {
        d.disk_cache_bytes = remote_disk_cache_->get_cache_usage();
        d.disk_cache_limit = remote_disk_cache_->cache_limit();
    }
    return d;
}

void BackendController::set_bit_perfect_mode(bool enabled) {
    if (audio_engine_) audio_engine_->set_bit_perfect_mode(enabled);
    sync_mpris_capabilities();
}

bool BackendController::is_bit_perfect_mode() const {
    return audio_engine_ && audio_engine_->is_bit_perfect_mode();
}

void BackendController::stop() {
    cancel_sleep_timer();
    load_request_generation_.fetch_add(1);
    active_engine_request_ = 0;
    if (seek_debounce_timer_id_ != 0) {
        g_source_remove(seek_debounce_timer_id_);
        seek_debounce_timer_id_ = 0;
    }
    if (audio_error_retry_timer_id_ != 0) {
        g_source_remove(audio_error_retry_timer_id_);
        audio_error_retry_timer_id_ = 0;
    }
    audio_error_recovery_scheduled_.store(false);
    current_remote_track_id_.clear();
    current_media_source_ = MediaSource{};
    duration_ = 0.0;
    {
        std::lock_guard<std::mutex> lock(remote_artwork_mutex_);
        current_remote_artwork_sha256_.clear();
    }
    {
        std::lock_guard<std::mutex> lock(remote_cancel_mutex_);
        current_remote_cancel_.request_cancel();
        current_window_cancel_.request_cancel();
        current_window_cancel_ = CancellationToken();
        ++cache_window_generation_;
    }
    release_current_remote_pin();
    evict_current_remote_from_ram();
    if (remote_ram_cache_) remote_ram_cache_->set_priority_window({});
    if (audio_engine_) audio_engine_->clear_preloaded_next_track();
    // Route through PlaybackSourceManager for source-aware behavior.
    playback_source_manager_->stop();
    set_buffering(false);

    if (is_playback_source_internal()) {
        position_ = 0.0;
        current_track_ = Track{};
        set_playing(false);
        just_started_ = false;
        pausing_ = false;
        emit_track_changed(current_track_);
        emit_position_changed(0, 0);
        if (mpris_server_) {
            mpris_server_->update_stopped();
            mpris_server_->update_track(Track{});
        }
    }
    // For external source, MPRIS manager callbacks will handle state updates.
    sync_mpris_capabilities();
}

void BackendController::next_track() {
    if (!is_playback_source_internal()) {
        // External source: delegate to MPRIS player.
        playback_source_manager_->next();
        return;
    }

    // Internal source: use queue manager.
    auto next_idx = queue_manager_->next_index();
    if (!next_idx.has_value()) {
        // End of queue with repeat disabled.
        stop();
        return;
    }
    start_queue_index(*next_idx);
}

void BackendController::previous_track() {
    if (!is_playback_source_internal()) {
        // External source: delegate to MPRIS player.
        playback_source_manager_->previous();
        return;
    }

    // Internal source: 3-second Previous rule.
    if (position_ > 3.0) {
        // Restart current track if more than 3 seconds in.
        seek(0.0);
        return;
    }

    // Within the first 3 seconds, go to the most recent prior history entry
    // without reordering the queue (spec 3.6). Fall back to restarting the
    // current track when there is no prior history entry or it is no longer
    // in the queue.
    const std::string current_entry = queue_manager_->current_entry_id();
    std::string prev_entry_id;
    {
        std::lock_guard<std::mutex> lock(history_mutex_);
        for (auto it = history_stack_.rbegin();
             it != history_stack_.rend(); ++it) {
            if (it->entry_id == current_entry) continue;
            prev_entry_id = it->entry_id;
            break;
        }
    }
    if (!prev_entry_id.empty()) {
        const size_t prev_index = queue_manager_->index_of(prev_entry_id);
        if (prev_index < queue_manager_->entries().size()) {
            start_queue_index(prev_index);
            return;
        }
    }
    // No usable prior history entry: restart the current track.
    seek(0.0);
}

void BackendController::seek(double position_seconds) {
    const double max_position = duration_ > 0.0 ? duration_ : 0.0;
    // Check if the active source can seek; if not, clamp to current position
    // and emit the update without issuing a real seek.
    if (!playback_source_manager_->can_seek()) {
        position_ = std::clamp(position_seconds, 0.0, max_position);
        emit_position_changed(position_, duration_);
        if (mpris_server_) {
            mpris_server_->update_position(position_);
            mpris_server_->notify_seeked(position_);
        }
        return;
    }

    // Debounce: store the pending seek and schedule a timer.
    // 200ms debounce window (within the 150-250ms requirement).
    pending_seek_position_ = std::clamp(position_seconds, 0.0, max_position);

    // Mark a seek as in flight so periodic position callbacks do not
    // overwrite the optimistic scrub position before the debounce commits.
    seek_pending_ = true;

    // Increment generation so any in-flight seek responses are ignored.
    ++seek_generation_;

    // Immediately emit the position update for responsive UI scrubbing.
    position_ = pending_seek_position_;
    emit_position_changed(position_, duration_);
    if (mpris_server_) {
        mpris_server_->update_position(position_);
        mpris_server_->notify_seeked(position_);
    }

    // Schedule the actual seek commit.
    if (seek_debounce_timer_id_ != 0) {
        g_source_remove(seek_debounce_timer_id_);
    }
    seek_debounce_timer_id_ = g_timeout_add(200, &BackendController::seek_debounce_timeout, this);
}

void BackendController::set_volume(double volume) {
    volume_ = std::clamp(volume, 0.0, 1.0);
    playback_source_manager_->set_volume(volume_);
    if (storage_ && volume_ > 0.0) {
        // Do not persist mute as a permanent volume of zero; the next session
        // would otherwise start completely silent.
        std::lock_guard<std::mutex> lock(storage_mutex_);
        storage_->set_preference("player.volume", std::to_string(volume_));
    }
    if (mpris_server_) {
        mpris_server_->update_volume(volume_);
    }
}

double BackendController::get_volume() const {
    return volume_;
}

bool BackendController::is_playing() const {
    return playing_;
}

Track BackendController::get_current_track() const {
    return current_track_;
}

double BackendController::get_position() const {
    return position_;
}

double BackendController::get_duration() const {
    return duration_;
}

    std::vector<std::string> BackendController::get_queue() const {
    std::vector<std::string> ids;
    ids.reserve(queue_manager_->entries().size());
    for (const auto& e : queue_manager_->entries()) ids.push_back(e.track_id);
    return ids;
}

std::vector<std::string> BackendController::get_queue_view() const {
    return queue_manager_->playback_order();
}

size_t BackendController::get_queue_index() const {
    return queue_manager_->current_index();
}

std::vector<KdeDeviceInfo> BackendController::get_kde_devices() const {
    if (!kdeconnect_manager_) return {};
    return kdeconnect_manager_->devices();
}

bool BackendController::kde_ping_device(const std::string& device_id) {
    if (!kdeconnect_manager_) return false;
    return kdeconnect_manager_->ping_device(device_id);
}

bool BackendController::kde_ring_device(const std::string& device_id) {
    if (!kdeconnect_manager_) return false;
    return kdeconnect_manager_->ring_device(device_id);
}

bool BackendController::kde_send_media_action(const std::string& device_id,
                                              const std::string& action) {
    if (!kdeconnect_manager_) return false;
    return kdeconnect_manager_->send_media_action(device_id, action);
}

bool BackendController::kde_seek_media(const std::string& device_id,
                                       int position_ms) {
    if (!kdeconnect_manager_) return false;
    return kdeconnect_manager_->seek_media(device_id, position_ms);
}

bool BackendController::kde_set_media_volume(const std::string& device_id,
                                             int percent) {
    if (!kdeconnect_manager_) return false;
    return kdeconnect_manager_->set_media_volume(device_id, percent);
}

bool BackendController::kde_set_media_player(const std::string& device_id,
                                             const std::string& player) {
    if (!kdeconnect_manager_) return false;
    return kdeconnect_manager_->set_media_player(device_id, player);
}

std::vector<AudioOutputDevice> BackendController::get_output_devices() const {
    if (!audio_engine_) return {};
    return audio_engine_->list_output_devices();
}

std::string BackendController::get_output_device() const {
    return output_device_;
}

bool BackendController::set_output_device(const std::string& sink_name) {
    if (sink_name == output_device_) return true;
    if (!sink_name.empty() && audio_engine_) {
        const auto devices = audio_engine_->list_output_devices();
        const bool found =
            std::any_of(devices.begin(), devices.end(),
                        [&sink_name](const AudioOutputDevice& device) {
                            return device.name == sink_name;
                        });
        if (!devices.empty() && !found) {
            std::cerr << "BackendController: unknown output device: "
                      << sink_name << std::endl;
            return false;
        }
    }

    output_device_ = sink_name;
    if (audio_engine_) {
        audio_engine_->set_output_device(sink_name);
    }
    if (storage_) {
        std::lock_guard<std::mutex> lock(storage_mutex_);
        storage_->set_preference("player.output_device", sink_name);
    }
    emit_output_device_changed(sink_name);
    return true;
}

void BackendController::persist_queue_v2() {
    if (!storage_) return;
    json doc;
    doc["version"] = 2;
    json entries = json::array();
    for (size_t i = 0; i < queue_manager_->entries().size(); ++i) {
        const QueueEntry& entry = queue_manager_->entries()[i];
        const std::string& id = entry.track_id;
        json json_entry;
        json_entry["entry_id"] = entry.entry_id;
        if (id.rfind("remote:", 0) == 0) {
            std::string remote_id = id.substr(7);
            const RemoteQueueMeta& meta = remote_meta_for(remote_id);
            json_entry["kind"] = "remote";
            json_entry["remote_track_id"] = meta.remote_track_id.empty() ? remote_id : meta.remote_track_id;
            json_entry["sha256"] = meta.sha256;
            json_entry["source_preference"] = source_preference_name(meta.preference);
            json_entry["availability"] = meta.availability;
            json_entry["local_track_id"] = meta.local_track_id;
            json_entry["title"] = meta.title;
            json_entry["artist"] = meta.artist;
        } else {
            json_entry["kind"] = "local";
            json_entry["track_id"] = id;
        }
        entries.push_back(json_entry);
    }
    doc["entries"] = entries;
    doc["current_index"] = queue_manager_->current_index();
    std::lock_guard<std::mutex> lock(storage_mutex_);
    storage_->set_preference("player.queue.v2", doc.dump());
}

void BackendController::persist_queue() {
    if (!storage_) return;
    // v1 projection: local entries only, preserving the legacy format.
    std::string encoded;
    size_t v1_index = 0;
    size_t local_seen = 0;
    for (size_t i = 0; i < queue_manager_->entries().size(); ++i) {
        const std::string& id = queue_manager_->entries()[i].track_id;
        bool is_remote = id.rfind("remote:", 0) == 0;
        if (i == queue_manager_->current_index() && !is_remote) v1_index = local_seen;
        if (is_remote) continue;
        if (id.find_first_of("\n\r") != std::string::npos) continue;
        if (!encoded.empty()) encoded += '\n';
        encoded += id;
        ++local_seen;
    }
    if (local_seen > 0 && v1_index >= local_seen) v1_index = local_seen - 1;
    // Only overwrite the legacy v1 queue when there are local entries to
    // preserve: an all-remote queue must not clobber a previously-valid v1
    // queue (restore would then lose every local track).
    if (local_seen > 0) {
        std::lock_guard<std::mutex> lock(storage_mutex_);
        storage_->set_preference("player.queue", encoded);
        storage_->set_preference("player.queue_index", std::to_string(v1_index));
    }
    persist_queue_v2();
}

bool BackendController::enqueue_track(const std::string& track_id, bool next) {
    if (track_id.empty()) return false;
    if (track_id.rfind("remote:", 0) == 0)
        return enqueue_remote_track(track_id.substr(7), next);
    Track track;
    {
        std::lock_guard<std::mutex> lock(storage_mutex_);
        track = storage_->get_track(track_id);
    }
    if (track.id.empty()) return false;
    if (queue_manager_->enqueue(track_id, next).empty()) return false;
    user_started_playback_ = true;
    persist_queue();
    refresh_remote_cache_window();
    emit_queue_changed();

    return true;
}

bool BackendController::insert_into_queue(const std::string& track_id,
                                          size_t index) {
    if (track_id.empty()) return false;
    if (track_id.rfind("remote:", 0) == 0)
        return insert_remote_into_queue(track_id.substr(7), index);
    Track track;
    {
        std::lock_guard<std::mutex> lock(storage_mutex_);
        track = storage_->get_track(track_id);
    }
    if (track.id.empty()) return false;
    if (!queue_manager_->insert(track_id, index)) return false;
    user_started_playback_ = true;
    persist_queue();
    refresh_remote_cache_window();
    emit_queue_changed();
    return true;
}

bool BackendController::remove_from_queue(size_t index) {
    const size_t old_current = queue_manager_->current_index();
    if (!queue_manager_->remove(index)) return false;
    if (queue_manager_->is_empty()) {
        stop();
    } else if (index == old_current) {
        // Removing the playing entry makes the entry that shifted into
        // old_current the new current track.
        start_queue_index(queue_manager_->current_index());
    } else {
        refresh_remote_cache_window();
    }
    persist_queue();
    emit_queue_changed();
    sync_mpris_capabilities();
    return true;
}

bool BackendController::move_queue_item(size_t from, size_t to) {
    if (!queue_manager_->move(from, to)) return false;
    persist_queue();
    refresh_remote_cache_window();
    emit_queue_changed();
    sync_mpris_capabilities();
    return true;
}

bool BackendController::play_queue_index(size_t index) {
    return start_queue_index(index);
}

void BackendController::clear_queue() {
    queue_manager_->clear();
    // Clear the legacy v1 queue too; persist_queue() intentionally skips it
    // when no local entries remain, which would resurrect the old queue.
    if (storage_) {
        std::lock_guard<std::mutex> lock(storage_mutex_);
        storage_->set_preference("player.queue", "");
        storage_->set_preference("player.queue_index", "0");
    }
    persist_queue();
    stop();
    emit_queue_changed();
}

void BackendController::set_playback_source_internal() {
    playback_source_manager_->set_source(PlaybackSource::Internal);
}

void BackendController::set_playback_source_external() {
    playback_source_manager_->set_source(PlaybackSource::External);
}

bool BackendController::is_playback_source_internal() const {
    return playback_source_manager_->source() == PlaybackSource::Internal;
}

void BackendController::set_shuffle(bool enabled) {
    queue_manager_->set_shuffle(enabled);
    if (storage_) {
        std::lock_guard<std::mutex> lock(storage_mutex_);
        storage_->set_preference("player.shuffle", enabled ? "1" : "0");
    }
    if (mpris_server_) {
        mpris_server_->update_shuffle(enabled);
    }
    sync_mpris_capabilities();
    emit_shuffle_changed(enabled);
    refresh_remote_cache_window();
    // The queue view follows the shuffle permutation, so rebuild it too.
    emit_queue_changed();
}

void BackendController::set_repeat(bool enabled) {
    // Tri-state repeat mode: "enable repeat-all" and "disable repeat-one" are
    // different operations. Disabling repeat-all must leave an active
    // repeat-one mode untouched (and vice versa), otherwise remote clients
    // that send both flags in sequence silently clear the mode they just set.
    if (enabled) {
        queue_manager_->set_repeat(RepeatMode::Playlist);
    } else if (queue_manager_->repeat_mode() == RepeatMode::Playlist) {
        queue_manager_->set_repeat(RepeatMode::None);
    }

    const bool repeat_on =
        queue_manager_->repeat_mode() == RepeatMode::Playlist;
    const bool repeat_one_on =
        queue_manager_->repeat_mode() == RepeatMode::Track;

    if (storage_) {
        std::lock_guard<std::mutex> lock(storage_mutex_);
        storage_->set_preference("player.repeat", repeat_on ? "1" : "0");
        storage_->set_preference("player.repeat_one",
                                 repeat_one_on ? "1" : "0");
    }
    if (mpris_server_) {
        mpris_server_->update_loop_state(repeat_one_on ? 2
                                         : (repeat_on ? 1 : 0));
    }
    sync_mpris_capabilities();
    emit_repeat_changed(repeat_on);
    emit_repeat_one_changed(repeat_one_on);
    refresh_remote_cache_window();
}

void BackendController::set_repeat_one(bool enabled) {
    if (enabled) {
        queue_manager_->set_repeat(RepeatMode::Track);
    } else if (queue_manager_->repeat_mode() == RepeatMode::Track) {
        queue_manager_->set_repeat(RepeatMode::None);
    }

    const bool repeat_on =
        queue_manager_->repeat_mode() == RepeatMode::Playlist;
    const bool repeat_one_on =
        queue_manager_->repeat_mode() == RepeatMode::Track;

    if (storage_) {
        std::lock_guard<std::mutex> lock(storage_mutex_);
        storage_->set_preference("player.repeat", repeat_on ? "1" : "0");
        storage_->set_preference("player.repeat_one",
                                 repeat_one_on ? "1" : "0");
    }
    if (mpris_server_) {
        mpris_server_->update_loop_state(repeat_one_on ? 2
                                         : (repeat_on ? 1 : 0));
    }
    sync_mpris_capabilities();
    emit_repeat_changed(repeat_on);
    emit_repeat_one_changed(repeat_one_on);
    refresh_remote_cache_window();
}

bool BackendController::get_shuffle() const {
    return queue_manager_->shuffle();
}

bool BackendController::get_repeat() const {
    return queue_manager_->repeat_mode() == RepeatMode::Playlist;
}

bool BackendController::get_repeat_one() const {
    return queue_manager_->repeat_mode() == RepeatMode::Track;
}

bool BackendController::can_seek() const {
    if (!playback_source_manager_) return false;
    return playback_source_manager_->can_seek();
}

bool BackendController::is_buffering() const {
    return buffering_;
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

void BackendController::sync_mpris_capabilities() {
    if (!mpris_server_) return;

    const bool has_track = !current_track_.id.empty();
    const bool has_queue = !queue_manager_->entries().empty();
    const bool can_play = has_track || has_queue;
    const bool can_go_next =
        has_queue && (queue_manager_->shuffle() ||
                      queue_manager_->repeat_mode() != RepeatMode::None ||
                      queue_manager_->current_index() + 1 < queue_manager_->entries().size());
    const bool can_go_previous =
        has_queue && (queue_manager_->shuffle() ||
                      queue_manager_->repeat_mode() != RepeatMode::None ||
                      queue_manager_->current_index() > 0);
    const bool can_control = has_track || has_queue;  // Can control if there's something to play
    mpris_server_->update_capabilities(can_go_next, can_go_previous, can_play,
                                       has_track, has_track && duration_ > 0,
                                       can_control);
}

void BackendController::setup_cava_callbacks() {
    cava_visualizer_->set_points_callback([this](const std::vector<float>& points) {
        emit_visualization_changed(points);
    });
}

void BackendController::setup_mpris_server_callbacks() {
    // Remote MPRIS client (media keys, sound menu) wants to play/pause.
    mpris_server_->set_playback_state_changed_callback([this](bool playing) {
        if (!playing) {
            pause();
            return;
        }

        if (!is_playback_source_internal()) {
            set_playing(true);
            playback_source_manager_->play();
            return;
        }

        if (playing_) {
            // Keep the engine aligned with the authoritative state without
            // treating this as a toggle.
            pausing_ = false;
            set_playing(true);
            playback_source_manager_->play();
            return;
        }

        if (current_track_.id.empty()) {
            if (!queue_manager_->entries().empty()) {
                start_queue_index(queue_manager_->current_index());
            }
            return;
        }
        if (audio_engine_->get_state() == AudioEngine::PlaybackState::Stopped ||
            audio_engine_->get_state() == AudioEngine::PlaybackState::Error) {
            start_queue_index(queue_manager_->current_index());
            return;
        }
        pausing_ = false;
        set_playing(true);
        playback_source_manager_->play();
    });
    mpris_server_->set_play_pause_callback([this] { toggle_play_pause(); });
    mpris_server_->set_volume_changed_callback([this](double volume) {
        set_volume(volume);
    });

    // MPRIS Seek is a relative offset in seconds.
    mpris_server_->set_seek_callback([this](double offset_seconds) {
        seek(position_ + offset_seconds);
    });

    // Remote client requests SetPosition (track_id + absolute position)
    mpris_server_->set_set_position_callback(
        [this](const std::string& /*track_id*/, double position_seconds) {
            seek(position_seconds);
        });

    mpris_server_->set_next_callback([this] { next_track(); });
    mpris_server_->set_previous_callback([this] { previous_track(); });
    mpris_server_->set_stop_callback([this] { stop(); });
    mpris_server_->set_open_uri_callback(
        [this](const std::string& uri) { open_uri(uri); });

    // Remote client requests loop/shuffle change
    mpris_server_->set_loop_state_changed_callback([this](int loop_state) {
        if (loop_state == 1) {
            set_repeat(true);
        } else if (loop_state == 2) {
            set_repeat_one(true);
        } else {
            set_repeat(false);
            set_repeat_one(false);
        }
    });
    mpris_server_->set_shuffle_changed_callback([this](bool shuffle) {
        set_shuffle(shuffle);
    });
}

void BackendController::emit_track_changed(const Track& track) {
    for (auto& cb : track_changed_callbacks_) {
        if (cb) cb(track);
    }
}

void BackendController::emit_position_changed(double position, double duration) {
    for (auto& cb : position_changed_callbacks_) {
        if (cb) cb(position, duration);
    }
}

void BackendController::emit_playback_state_changed(bool playing) {
    for (auto& cb : playback_state_changed_callbacks_) {
        if (cb) cb(playing);
    }
}

void BackendController::emit_queue_changed() {
    std::vector<std::string> queue_ids;
    queue_ids.reserve(queue_manager_->entries().size());
    for (const auto& e : queue_manager_->entries()) queue_ids.push_back(e.track_id);
    for (auto& cb : queue_changed_callbacks_) {
        if (cb) cb(queue_ids);
    }
}

void BackendController::emit_kde_devices_changed(
    const std::vector<KdeDeviceInfo>& devices) {
    for (auto& cb : kde_devices_changed_callbacks_) {
        if (cb) cb(devices);
    }
}

void BackendController::emit_output_device_changed(const std::string& sink_name) {
    for (auto& cb : output_device_changed_callbacks_) {
        if (cb) cb(sink_name);
    }
}

void BackendController::emit_visualization_changed(const std::vector<float>& points) {
    for (auto& cb : visualization_callbacks_) {
        if (cb) cb(points);
    }
}

void BackendController::emit_library_changed() {
    invalidate_read_caches();
    std::vector<std::function<void()>> callbacks;
    {
        std::lock_guard<std::mutex> lock(library_changed_mutex_);
        callbacks = library_changed_callbacks_;
    }
    for (auto& cb : callbacks) {
        if (cb) cb();
    }
}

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

void BackendController::emit_shuffle_changed(bool enabled) {
    for (auto& cb : shuffle_changed_callbacks_) {
        if (cb) cb(enabled);
    }
}

void BackendController::emit_repeat_changed(bool enabled) {
    for (auto& cb : repeat_changed_callbacks_) {
        if (cb) cb(enabled);
    }
}

void BackendController::emit_repeat_one_changed(bool enabled) {
    for (auto& cb : repeat_one_changed_callbacks_) {
        if (cb) cb(enabled);
    }
}

} // namespace lollypop

