/**
 * Lollypop C++ - Backend Controller
 * Core logic: library scanning, playback coordination, queue management
 *
 * Architecture:
 *   - PlaybackController (this class) owns the authoritative playback state.
 *   - PlaybackSourceManager routes commands to the active source
 *     (internal AudioEngine or external MPRIS player).
 *   - QueueManager owns next/previous/shuffle/repeat decisions.
 *   - Only PlaybackController sets `playing_`.
 */

#pragma once

#include <string>
#include <utility>
#include <vector>
#include <functional>
#include <memory>
#include <mutex>
#include <atomic>
#include <thread>
#include <optional>
#include <cstddef>
#include <cstdint>
#include <chrono>
#include <unordered_map>

#include <glib.h>
#include <sigc++/sigc++.h>

#include "types.hpp"

#include "services/IPlayerService.hpp"

namespace Glib {
class Dispatcher;
}

#include "audio_engine.hpp"
#include "mpris_manager.hpp"
#include "mpris_server.hpp"
#include "kdeconnect_manager.hpp"
#include "library_scanner.hpp"
#include "library_manager.hpp"
#include "lyrics_manager.hpp"
#include "artwork_manager.hpp"
#include "file_watcher.hpp"
#include "cava_visualizer.hpp"
#include "visualizer_engine.hpp"
#include "cache_manager.hpp"
#include "queue_manager.hpp"
#include "playback_source_manager.hpp"

#include "services/ILibraryService.hpp"
#include "services/ILyricsService.hpp"
#include "remote/remote_library_service.hpp"

namespace lollypop {

enum class RemoteStartResult {
    Started,        // Sync path completed (local/remote cache)
    DeferredRemote, // Async resolution started for remote track
    Failed          // Cannot start (no service, cancelled, etc.)
};

class StorageManager;  // Forward declaration

class RemoteMediaTransport;  // Forward declaration
class RemoteMediaCache;      // Forward declaration
class RemoteMediaRamCache;   // Forward declaration

class BackendController : public IPlayerService, public ILibraryService, public ILyricsService {
public:
    BackendController();
    virtual ~BackendController();

    // Staged initialization: returns false if any stage fails, with rollback.
    bool initialize();
    void shutdown();

    // Library management
    using ScanProgressCallback = LibraryScanner::ProgressCallback;
    using ScanFinishedCallback = std::function<void(bool success, bool cancelled)>;
    void scan_library(const std::string& path);
    bool start_scan_library(const std::string& path);
    // Scan the user's XDG Music directory (falling back to ~/Music) and
    // persist it as a library root.
    bool scan_default_music_library();
    void cancel_scan_library();
    bool is_scan_running() const;
    void set_scan_progress_callback(ScanProgressCallback cb) {
        scan_progress_cb_ = std::move(cb);
    }
    void set_scan_finished_callback(ScanFinishedCallback cb) {
        scan_finished_cb_ = std::move(cb);
    }
    void add_watch_directory(const std::string& path);
    void remove_watch_directory(const std::string& path);
    void open_uri(const std::string& uri);

    // Track queries
    std::vector<Track> get_all_tracks();
    std::vector<Track> get_recently_added(int limit = 20);
    std::vector<Track> get_recently_played(int limit = 20);
    std::vector<Track> get_recently_played_page(int limit, int offset) override;
    std::vector<Track> get_liked_tracks();
    std::vector<Track> search_tracks(const std::string& query,
                                     const CancellationToken& cancel = {});
    Track get_track(const std::string& track_id);

    // Album queries
    std::vector<Album> get_all_albums();
    std::vector<Album> get_album_page(int limit, int offset, bool recently_played) override;
    std::vector<Album> get_albums_by_artist(const std::string& artist_id);
    Album get_album(const std::string& album_id);

    // Artist queries
    std::vector<Artist> get_all_artists();
    Artist get_artist(const std::string& artist_id);
    std::vector<Track> get_tracks_by_artist(const std::string& artist_name);

    // Genre queries
    std::vector<std::string> get_all_genres();
    std::vector<Track> get_tracks_by_genre(const std::string& genre);
    std::vector<std::pair<std::string, int>> get_genre_track_counts() override;
    std::vector<std::string> get_library_roots() override;
    bool add_library_root(const std::string& path) override;
    bool remove_library_root(const std::string& path) override;
    void rescan_library() override;

    // Artwork paths
    std::string get_artwork_path_for_track(const std::string& track_id);
    std::string get_artwork_path_for_album(const std::string& album_id);
    std::string get_artwork_path_for_artist(const std::string& artist_id);

    // Favourite albums
    std::vector<Album> get_favourite_albums();
    bool is_track_liked(const std::string& track_id);
    bool is_album_favorited(const std::string& album_id);

    // Database-backed sorting (keyset pagination)
    std::vector<std::string> get_sorted_track_ids(
        const std::string& sort_column, bool ascending, const std::string& genre_filter = "");
    std::vector<Track> get_tracks_by_ids(
        const std::vector<std::string>& track_ids);

    // Keyset pagination page: returns a page of tracks plus the cursor
    // needed to fetch the next page. Uses lollypop::TrackPage from types.hpp.
    TrackPage get_track_page(
        const std::string& sort_column,
        bool ascending,
        const std::string& genre_filter,
        const std::string& last_sort_value,
        const std::string& last_id,
        int page_size);

    // Playlist queries
    std::vector<Playlist> get_all_playlists();
    Playlist get_playlist(const std::string& playlist_id);
    std::vector<Track> get_playlist_tracks(const std::string& playlist_id);
    std::vector<Track> get_smart_playlist_tracks(const std::string& playlist_id);
    bool create_playlist(const std::string& name) override;
    bool rename_playlist(const std::string& playlist_id,
                         const std::string& name) override;
    bool delete_playlist(const std::string& playlist_id) override;
    bool add_tracks_to_playlist(
        const std::string& playlist_id,
        const std::vector<std::string>& track_ids) override;
    void create_smart_playlist(const std::string& name, const std::string& criteria);
    void update_smart_playlist(const std::string& id, const std::string& name,
                               const std::string& criteria);
    void add_track_to_playlist(const std::string& playlist_id, const std::string& track_id);
    void remove_track_from_playlist(const std::string& playlist_id, const std::string& track_id);

    // Lyrics
    std::optional<Lyrics> get_lyrics(const std::string& track_id);
    bool set_lyrics(const std::string& track_id, const std::string& text,
                    bool synced = false, const std::string& source = {});
    // Legacy method for IPlayerService interface
    void request_lyrics(const std::string& track_id,
                        std::function<void(const std::string& track_id,
                                           const std::optional<Lyrics>&)> callback);

    // Synced Lyrics (LRC format) - ILyricsService interface
    bool has_synced_lyrics(const std::string& track_id) override;
    std::string get_synced_lyrics(const std::string& track_id) override;
    std::string get_plain_lyrics(const std::string& track_id) override;
    void request_synced_lyrics(const std::string& track_id,
                               ILyricsService::SyncedLyricsReadyCallback cb) override;
    void request_plain_lyrics(const std::string& track_id,
                              ILyricsService::LyricsReadyCallback cb) override;
    bool save_synced_lyrics(const std::string& track_id, const std::string& lrc_text) override;
    bool save_plain_lyrics(const std::string& track_id, const std::string& lyrics) override;
    std::string get_embedded_synced_lyrics(const std::string& track_id) override;
    std::string get_embedded_plain_lyrics(const std::string& track_id) override;
    std::vector<std::string> get_lyrics_providers() override;

    // Artist information - ILibraryService interface
    void request_artist_info(const std::string& artist_name,
                             ILibraryService::ArtistInfoCallback callback) override;

    // Artist artwork
    void fetch_artist_artwork(const std::string& artist_id,
                               std::function<void(bool success)> callback);
    void fetch_missing_artist_artwork();

    // Local-first metadata pipeline. Rebuilds artwork, tags and sidecar lyrics
    // from the files under the Music folder, backing up any previously
    // downloaded artwork for reference. Runs after a library scan; no network.
    void apply_local_metadata_pipeline();

    // Explicit, user-triggered iTunes fallback. No longer called at startup.
    void refresh_album_artwork_from_itunes(bool force = false);

    // Lyrics batch operations
    void fetch_missing_lyrics(
        std::function<void(int fetched, int total)> progress_callback = {});
    void fetch_all_lyrics(
        std::function<void(int fetched, int total)> progress_callback = {});

    // Library changed notification
    // (overrides both IPlayerService and ILibraryService, defined below)

    // Queue editing (all indices refer to the live queue).
    bool enqueue_track(const std::string& track_id, bool next = false);
    bool insert_into_queue(const std::string& track_id, size_t index);
    bool remove_from_queue(size_t index);
    bool move_queue_item(size_t from, size_t to);
    bool play_queue_index(size_t index);
    void clear_queue();

    // Playback control (routed through the active playback source).
    void play_track(const std::string& track_id);
    void play_tracks(const std::vector<std::string>& track_ids, size_t start_index = 0);
    void toggle_play_pause();
    void pause();
    void stop();
    void next_track();
    void previous_track();
    void seek(double position_seconds);
    void set_volume(double volume);  // 0.0 - 1.0
    double get_volume() const;

    // Sleep timer
    void set_sleep_timer(int seconds) override;
    void cancel_sleep_timer() override;
    int sleep_timer_remaining() const override;

    // Playback state - `playing_` is the single authoritative source of truth.
    bool is_playing() const;
    Track get_current_track() const;
    double get_position() const;
    double get_duration() const;
    std::vector<std::string> get_queue() const;
    std::vector<std::string> get_queue_view() const;
    size_t get_queue_index() const;

    // Diagnostics (spec 9.2).
    IPlayerService::Diagnostics get_diagnostics() const;
    void set_bit_perfect_mode(bool enabled);
    bool is_bit_perfect_mode() const;

    // KDE Connect devices (phone paired via kdeconnectd, if running).
    std::vector<KdeDeviceInfo> get_kde_devices() const override;
    bool kde_ping_device(const std::string& device_id) override;
    bool kde_ring_device(const std::string& device_id) override;
    bool kde_send_media_action(const std::string& device_id,
                               const std::string& action) override;
    bool kde_seek_media(const std::string& device_id, int position_ms) override;
    bool kde_set_media_volume(const std::string& device_id, int percent) override;
    bool kde_set_media_player(const std::string& device_id,
                              const std::string& player) override;

    // Audio output device routing (persisted as player.output_device).
    std::vector<AudioOutputDevice> get_output_devices() const override;
    std::string get_output_device() const override;
    bool set_output_device(const std::string& sink_name) override;

    // Playback source selection
    void set_playback_source_internal();
    void set_playback_source_external();
    bool is_playback_source_internal() const;

    // Playback modes
    void set_shuffle(bool enabled);
    void set_repeat(bool enabled);
    void set_repeat_one(bool enabled);
    bool get_shuffle() const;
    bool get_repeat() const;
    bool get_repeat_one() const;

    // Capability queries
    bool can_seek() const;
    bool is_buffering() const override;

    // Favorites / Likes
    void toggle_like(const std::string& track_id);
    void toggle_favorite_album(const std::string& album_id);

    // Subsystem access
    AudioEngine* get_audio_engine() const { return audio_engine_.get(); }
    MprisManager* get_mpris_manager() const { return mpris_manager_.get(); }
    MprisServer* get_mpris_server() const { return mpris_server_.get(); }
    LibraryScanner* get_library_scanner() const { return library_scanner_.get(); }
    LibraryManager* get_library_manager() const { return library_manager_.get(); }
    LyricsManager* get_lyrics_manager() const { return lyrics_manager_.get(); }
    FileWatcher* get_file_watcher() const { return file_watcher_.get(); }
    CavaVisualizer* get_cava_visualizer() const { return cava_visualizer_.get(); }
    VisualizerEngine* get_visualizer_engine() const { return visualizer_engine_.get(); }
    CacheManager* get_cache_manager() const { return cache_manager_.get(); }
    ArtworkManager* get_artwork_manager() const { return artwork_manager_.get(); }
    QueueManager* get_queue_manager() const { return queue_manager_.get(); }
    PlaybackSourceManager* get_playback_source_manager() const { return playback_source_manager_.get(); }
    RemoteLibraryService* get_remote_service() const { return remote_service_.get(); }

    // Remote library (spec Sections 6, 9). Identifiers are remote catalogue
    // track IDs; they are never written into local storage as local IDs.
    void play_remote_track(const std::string& remote_track_id);
    bool enqueue_remote_track(const std::string& remote_track_id, bool next = false);
    bool insert_remote_into_queue(const std::string& remote_track_id, size_t index);
    void refresh_remote_catalogue();
    void set_remote_source_preference(SourcePreference preference);
    SourcePreference get_remote_source_preference() const { return remote_mode_; }

    // Emitted on the GTK main thread when remote artwork becomes available.
    // Payload: (artwork_sha256, cached_path). Observers (e.g. search results)
    // refresh stale rows without requiring a re-search.
    sigc::signal<void(const std::string& artwork_sha256, const std::string& cached_path)>
        artwork_ready;
    void add_buffering_progress_callback(BufferingProgressCallback cb) override {
        buffering_progress_callbacks_.push_back(std::move(cb));
    }

    // Callbacks for UI updates (multicast - multiple observers supported)
    using TrackChangedCallback = std::function<void(const Track&)>;
    using PositionChangedCallback = std::function<void(double position, double duration)>;
    using PlaybackStateChangedCallback = std::function<void(bool playing)>;
    using QueueChangedCallback = std::function<void(const std::vector<std::string>&)>;
    using VisualizationCallback = std::function<void(const std::vector<float>&)>;
    using ShuffleChangedCallback = std::function<void(bool enabled)>;
    using RepeatChangedCallback = std::function<void(bool enabled)>;
    using RepeatOneChangedCallback = std::function<void(bool enabled)>;

    void add_track_changed_callback(TrackChangedCallback cb) {
        track_changed_callbacks_.push_back(std::move(cb));
    }
    void add_position_changed_callback(PositionChangedCallback cb) {
        position_changed_callbacks_.push_back(std::move(cb));
    }
    void add_playback_state_changed_callback(PlaybackStateChangedCallback cb) {
        playback_state_changed_callbacks_.push_back(std::move(cb));
    }
    void add_buffering_changed_callback(BufferingChangedCallback cb) override {
        buffering_changed_callbacks_.push_back(std::move(cb));
    }
    void add_queue_changed_callback(QueueChangedCallback cb) {
        queue_changed_callbacks_.push_back(std::move(cb));
    }
    void add_kde_devices_changed_callback(KdeDevicesChangedCallback cb) override {
        kde_devices_changed_callbacks_.push_back(std::move(cb));
    }
    void add_output_device_changed_callback(OutputDeviceChangedCallback cb) override {
        output_device_changed_callbacks_.push_back(std::move(cb));
    }
    void add_visualization_changed_callback(VisualizationCallback cb) {
        visualization_callbacks_.push_back(std::move(cb));
    }
    void add_library_changed_callback(std::function<void()> cb) {
        std::lock_guard<std::mutex> lock(library_changed_mutex_);
        library_changed_callbacks_.push_back(std::move(cb));
    }
    void add_shuffle_changed_callback(ShuffleChangedCallback cb) override {
        shuffle_changed_callbacks_.push_back(std::move(cb));
    }
    void add_repeat_changed_callback(RepeatChangedCallback cb) override {
        repeat_changed_callbacks_.push_back(std::move(cb));
    }
    void add_repeat_one_changed_callback(RepeatOneChangedCallback cb) override {
        repeat_one_changed_callbacks_.push_back(std::move(cb));
    }

    // Legacy single-callback setters (for backward compatibility with IPlayerService)
    void set_track_changed_callback(TrackChangedCallback cb) override {
        track_changed_callbacks_.clear();
        if (cb) track_changed_callbacks_.push_back(std::move(cb));
    }
    void set_position_changed_callback(PositionChangedCallback cb) override {
        position_changed_callbacks_.clear();
        if (cb) position_changed_callbacks_.push_back(std::move(cb));
    }
    void set_playback_state_changed_callback(PlaybackStateChangedCallback cb) override {
        playback_state_changed_callbacks_.clear();
        if (cb) playback_state_changed_callbacks_.push_back(std::move(cb));
    }
    void set_buffering_changed_callback(BufferingChangedCallback cb) override {
        buffering_changed_callbacks_.clear();
        if (cb) buffering_changed_callbacks_.push_back(std::move(cb));
    }
    void set_queue_changed_callback(QueueChangedCallback cb) override {
        queue_changed_callbacks_.clear();
        if (cb) queue_changed_callbacks_.push_back(std::move(cb));
    }
    void set_visualization_changed_callback(VisualizationCallback cb) override {
        visualization_callbacks_.clear();
        if (cb) visualization_callbacks_.push_back(std::move(cb));
    }
    void set_library_changed_callback(std::function<void()> cb) override {
        std::lock_guard<std::mutex> lock(library_changed_mutex_);
        library_changed_callbacks_.clear();
        if (cb) library_changed_callbacks_.push_back(std::move(cb));
    }
    void set_shuffle_changed_callback(ShuffleChangedCallback cb) {
        shuffle_changed_callbacks_.clear();
        if (cb) shuffle_changed_callbacks_.push_back(std::move(cb));
    }
    void set_repeat_changed_callback(RepeatChangedCallback cb) {
        repeat_changed_callbacks_.clear();
        if (cb) repeat_changed_callbacks_.push_back(std::move(cb));
    }
    void set_repeat_one_changed_callback(RepeatOneChangedCallback cb) {
        repeat_one_changed_callbacks_.clear();
        if (cb) repeat_one_changed_callbacks_.push_back(std::move(cb));
    }

    // Legacy lyrics callback type (for IPlayerService interface)
    using LegacyLyricsCallback = std::function<void(const std::string& track_id,
                                                     const std::optional<Lyrics>&)>;

private:
    using WorkerAliveToken = std::shared_ptr<std::atomic<bool>>;

    struct PendingLyricsDispatch {
        std::string track_id;
        std::optional<Lyrics> result;
        LegacyLyricsCallback callback;
    };

    std::unique_ptr<StorageManager> storage_;
    std::shared_ptr<AudioEngine> audio_engine_;
    std::shared_ptr<MprisManager> mpris_manager_;
    std::unique_ptr<MprisServer> mpris_server_;
    std::unique_ptr<KdeConnectManager> kdeconnect_manager_;

    // Remote streaming cache/transport (spec 7/8). Owned by the controller
    // and injected into the audio engine for cached-source playback.
    std::unique_ptr<RemoteMediaTransport> remote_transport_;
    std::unique_ptr<RemoteMediaCache> remote_disk_cache_;
    std::unique_ptr<RemoteMediaRamCache> remote_ram_cache_;
    std::unique_ptr<LibraryScanner> library_scanner_;
    std::unique_ptr<FileWatcher> file_watcher_;
    std::unique_ptr<CavaVisualizer> cava_visualizer_;
    std::unique_ptr<VisualizerEngine> visualizer_engine_;
    std::unique_ptr<CacheManager> cache_manager_;
    std::unique_ptr<LibraryManager> library_manager_;
    std::unique_ptr<LyricsManager> lyrics_manager_;
    std::unique_ptr<ArtworkManager> artwork_manager_;

    // EventBus subscription ID for spectrum events (unsubscribed on shutdown).
    uint64_t spectrum_subscription_id_ = 0;

    // Non-essential startup work is scheduled on the GLib main loop so the
    // first window frame is not blocked by D-Bus, cache, or queue validation.
    struct DeferredInitContext {
        BackendController* self = nullptr;
        std::shared_ptr<bool> alive;
    };
    unsigned int startup_idle_id_ = 0;
    // CTL-3: g_idle_add sources that capture `this`; tracked so shutdown()
    // can remove them before teardown instead of firing into a dead object.
    std::mutex idle_sources_mutex_;
    std::vector<guint> idle_source_ids_;

    // Serializes publishing an idle source ID with its destroy notify so a
    // fast idle can never race the worker that created it.
    struct IdleSourceState {
        std::mutex mutex;
        guint id = 0;
        bool done = false;
    };
    void publish_idle_source(const std::shared_ptr<IdleSourceState>& state, guint id);
    void finish_idle_source(const std::shared_ptr<IdleSourceState>& state);

    struct BackgroundWorker {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> done;
    };
    bool idle_sources_closed_ = false;
    // CTL-1: notifiers for in-flight LyricsFetchWait condition variables,
    // woken when workers_alive_ is cleared so shutdown does not stall.
    std::mutex lyrics_waits_mutex_;
    std::vector<std::pair<uint64_t, std::function<void()>>> lyrics_wait_notifiers_;
    std::atomic<uint64_t> next_lyrics_wait_id_{0};
    DeferredInitContext* startup_idle_context_ = nullptr;
    std::shared_ptr<bool> startup_alive_;

    std::unique_ptr<QueueManager> queue_manager_;
    std::unique_ptr<PlaybackSourceManager> playback_source_manager_;
    std::unique_ptr<RemoteLibraryService> remote_service_;
    SourcePreference remote_mode_ = SourcePreference::Automatic;
    bool audio_source_enabled_ = false;

    // [NEW] Remote playback state (spec 6.3). Signed URIs live only here and
    // in the engine load context; Track::file_path stays URL-free.
    struct RemoteQueueMeta {
        std::string remote_track_id;
        std::string sha256;
        SourcePreference preference = SourcePreference::Automatic;
        std::string availability = "available";  // available|unavailable|resolving
        std::string local_track_id;
        std::string title;
        std::string artist;
    };
    std::unordered_map<std::string, RemoteQueueMeta> remote_meta_;
    MediaSource current_media_source_;
    std::string current_remote_track_id_;
    std::string current_remote_artwork_sha256_;
    std::string current_pinned_sha256_;
    // Artwork paths warmed asynchronously by the remote artwork prefetcher,
    // keyed by artwork sha256. Guarded by remote_artwork_mutex_.
    std::unordered_map<std::string, std::string> remote_artwork_cache_;
    mutable std::mutex remote_artwork_mutex_;
    std::atomic<uint64_t> load_request_generation_{0};
    uint64_t active_engine_request_ = 0;
    bool stats_recorded_for_request_ = false;
    bool history_recorded_for_request_ = false;
    mutable std::mutex remote_cancel_mutex_;
    CancellationToken current_remote_cancel_;
    CancellationToken current_window_cancel_;
    std::atomic<uint64_t> cache_window_generation_{0};
    std::vector<BufferingProgressCallback> buffering_progress_callbacks_;

    std::vector<TrackChangedCallback> track_changed_callbacks_;
    std::vector<PositionChangedCallback> position_changed_callbacks_;
    std::vector<PlaybackStateChangedCallback> playback_state_changed_callbacks_;
    std::vector<BufferingChangedCallback> buffering_changed_callbacks_;
    std::vector<QueueChangedCallback> queue_changed_callbacks_;
    std::vector<KdeDevicesChangedCallback> kde_devices_changed_callbacks_;
    std::vector<OutputDeviceChangedCallback> output_device_changed_callbacks_;
    std::string output_device_;
    std::vector<VisualizationCallback> visualization_callbacks_;
    std::mutex library_changed_mutex_;
    std::vector<std::function<void()>> library_changed_callbacks_;
    std::vector<ShuffleChangedCallback> shuffle_changed_callbacks_;
    std::vector<RepeatChangedCallback> repeat_changed_callbacks_;
    std::vector<RepeatOneChangedCallback> repeat_one_changed_callbacks_;

    // Each legacy lyrics request keeps its own callback. Completed requests
    // are queued and drained on the main loop, so concurrent requests cannot
    // overwrite one another.
    std::mutex pending_lyrics_mutex_;
    std::vector<PendingLyricsDispatch> pending_lyrics_dispatches_;

    // Read-through library models. Invalidated by library mutations so page
    // switches never re-run SQLite queries for unchanged data.
    std::mutex read_caches_mutex_;
    bool tracks_cache_valid_ = false;
    std::vector<Track> tracks_cache_;
    bool albums_cache_valid_ = false;
    std::vector<Album> albums_cache_;
    bool artists_cache_valid_ = false;
    std::vector<Artist> artists_cache_;

    // Library revision counter for cache invalidation. Increments on every
    // library mutation (track added/removed, genre changed, etc.).
    uint64_t library_revision_ = 0;

    // Genre count cache with revision-based invalidation. Avoids re-running
    // the GROUP BY query every time the genre picker is rebuilt.
    uint64_t genre_cache_revision_ = UINT64_MAX;
    std::vector<std::pair<std::string, int>> genre_counts_cache_;

    // Lyrics result dispatcher (marshals async lyrics to GTK main thread).
    std::unique_ptr<Glib::Dispatcher> lyrics_dispatcher_;

    // File watcher events arrive on its own thread; queue them and hand them
    // to the GLib main loop where storage and UI callbacks are safe to touch.
    std::unique_ptr<Glib::Dispatcher> file_event_dispatcher_;
    std::mutex file_events_mutex_;
    std::vector<FileEvent> pending_file_events_;

    struct ScanResult { bool success = false; bool cancelled = false; };
    std::thread scan_thread_;
    std::unique_ptr<LibraryScanner> active_scan_scanner_;
    std::atomic<bool> scan_running_{false};
    mutable std::mutex scan_mutex_;
    std::vector<Track> scan_tracks_;
    std::vector<Track> pending_scan_tracks_;
    std::string pending_scan_path_;
    std::atomic<bool> scan_cancel_requested_{false};
    ScanProgress scan_progress_;
    ScanProgressCallback scan_progress_cb_;
    ScanFinishedCallback scan_finished_cb_;
    std::unique_ptr<Glib::Dispatcher> scan_dispatcher_;
    std::optional<ScanResult> pending_scan_result_;

    // Serialize storage operations across the scan worker and GLib thread.
    mutable std::mutex storage_mutex_;
    std::vector<std::string> shuffle_history_;
    size_t shuffle_history_index_ = 0;
    bool restoring_playback_ = false;
    // CTL-5: set once the user starts playback / sets a queue, so the
    // deferred saved-queue restore never clobbers their choice.
    bool user_started_playback_ = false;
    // shutdown() can be invoked explicitly and again from the destructor.
    std::atomic<bool> shutdown_complete_{false};

    // All ad-hoc background workers are tracked and joined during shutdown.
    // The token is cleared before teardown so workers can exit before their
    // blocking network/lyrics waits complete.
    std::mutex workers_mutex_;
    std::vector<BackgroundWorker> background_workers_;
    WorkerAliveToken workers_alive_ = std::make_shared<std::atomic<bool>>(true);

    // Current playback state - owned solely by PlaybackController (this class).
    // AudioEngine and MPRISManager callbacks must NOT write to this directly;
    // they inform the controller, which updates playing_ through set_playing().
    bool playing_ = false;
    bool buffering_ = false;
    // Guard against re-entrancy: set when BackendController itself changes
    // playing_ (via set_playing), so the MPRIS callback doesn't toggle it back.
    bool changing_playback_state_ = false;
    // Set to true when set_playing(true) is called, so toggle_play_pause()
    // knows not to pause immediately after start_queue_index() started playback.
    bool just_started_ = false;
    // Set to true during pause() to prevent the audio engine state callback
    // from re-setting playing_=true on a transient Playing state during the
    // PLAYING->PAUSED pipeline transition.
    bool pausing_ = false;
    double volume_ = 0.7;
    Track current_track_;
    double position_ = 0.0;
    double duration_ = 0.0;

    // Listening history stack (most recent entry at the back). Used by the
    // 3-second Previous rule: going back to a prior history entry must not
    // reorder the queue. Capped at kMaxHistorySize.
    static constexpr size_t kMaxHistorySize = 200;
    struct HistoryEntry {
        std::string track_id;
        std::string entry_id;
        std::string source;      // local / cloud / ram / disk
        int64_t started_at = 0;  // unix seconds
    };
    std::vector<HistoryEntry> history_stack_;
    std::mutex history_mutex_;

    // Seek debounce and generation tracking.
    std::atomic<uint64_t> seek_generation_{0};
    guint seek_debounce_timer_id_ = 0;
    double pending_seek_position_ = 0.0;
    bool seek_pending_ = false;

    // Audio error recovery (bounded retries with backoff).
    std::atomic<int> audio_error_retry_count_{0};
    std::atomic<bool> audio_error_recovery_scheduled_{false};
    bool was_playing_before_audio_error_ = false;
    static constexpr int kMaxAudioErrorRetries = 3;
    static constexpr int kMaxConsecutiveErrorSkips = 3;
    int consecutive_error_skips_ = 0;
    guint audio_error_retry_timer_id_ = 0;

    // Sleep timer: pauses playback when deadline is reached.
    guint sleep_timer_id_ = 0;
    std::chrono::steady_clock::time_point sleep_deadline_{};

    // Gapless: reserved (disabled until pipeline natively supports it).

    static gboolean seek_debounce_timeout(gpointer data);
    static gboolean audio_error_retry_timeout(gpointer data);
    static gboolean sleep_timer_timeout(gpointer data);
    void schedule_audio_error_recovery();
    void execute_audio_error_recovery();

    void set_playing(bool playing);
    void set_buffering(bool buffering);

    void schedule_deferred_initialization();
    void cancel_deferred_initialization();
    std::string find_local_artist_artwork(const Artist& artist,
                                          bool ignore_stored = false);

    void initialize_deferred_services();
    void restore_saved_queue();
    static gboolean deferred_init_idle(gpointer data);
    static void deferred_init_destroy(gpointer data);

    void setup_audio_callbacks();
    void setup_mpris_callbacks();

    void handle_file_event(const FileEvent& event);
    void dispatch_file_events();
    void dispatch_scan_updates();
    void dispatch_lyrics_result();

    bool spawn_background_worker(std::function<void(const WorkerAliveToken&)> work);
    void track_idle_source(guint id);
    void untrack_idle_source(guint id);
    void remove_tracked_idle_sources();
    void schedule_idle_library_changed();
    uint64_t register_lyrics_wait(std::function<void()> notify);
    void unregister_lyrics_wait(uint64_t id);
    void notify_lyrics_waits();
    void join_background_workers();

    void process_file_event(const FileEvent& event);

    void setup_cava_callbacks();

    void setup_mpris_server_callbacks();
    void sync_mpris_capabilities();

    bool start_queue_index(size_t index);
    RemoteStartResult start_remote_queue_entry(const std::string& remote_track_id,
                                           uint64_t generation);
    void apply_remote_resolved(uint64_t generation, Result<ResolveResult> result);
    void on_audio_load_state(uint64_t request_id, LoadState state, const std::string& error);
    void release_current_remote_pin();
    void remember_remote_meta(const RemoteTrackInfo& info, SourcePreference preference);
    RemoteQueueMeta& remote_meta_for(const std::string& remote_track_id);
    void load_remote_settings();
    void persist_queue_v2();
    void update_play_statistics();
    void persist_queue();
    void record_history_entry(const std::string& track_id,
                              const std::string& entry_id,
                              const std::string& source);
    void refresh_remote_cache_window();
    void evict_remote_from_ram(const std::string& remote_track_id);
    void evict_current_remote_from_ram();

    bool load_metadata_cache();
    void save_metadata_cache();
    void preload_common_queries();

    void emit_track_changed(const Track& track);
    void emit_position_changed(double position, double duration);
    void emit_playback_state_changed(bool playing);
    void emit_queue_changed();
    void emit_kde_devices_changed(const std::vector<KdeDeviceInfo>& devices);
    void emit_output_device_changed(const std::string& sink_name);
    void emit_visualization_changed(const std::vector<float>& points);
    void emit_library_changed();
    void invalidate_read_caches();
    void emit_shuffle_changed(bool enabled);
    void emit_repeat_changed(bool enabled);
    void emit_repeat_one_changed(bool enabled);
};

} // namespace lollypop
