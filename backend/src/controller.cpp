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


} // namespace lollypop
