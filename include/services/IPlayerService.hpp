/**
 * Lollypop C++ - IPlayerService Interface
 *
 * Single authoritative playback-state interface. The UI depends on this
 * interface, not on the concrete BackendController. All playback mutations
 * originate from the shell via MPRIS; the GTK panels observe state through
 * callbacks.
 *
 * Shell → MPRIS D-Bus → MprisServer → BackendController (implements this
 * interface) → callbacks → GTK UI (read-only observers).
 */

#pragma once

#include <functional>
#include <string>
#include <vector>

#include "types.hpp"

namespace lollypop {

struct Track;

// A paired KDE Connect device (phone), as reported by kdeconnectd.
// KDE Connect remote-controls players; it does not stream audio and
// creates no audio sink, so there is deliberately no output field here.
struct KdeDeviceInfo {
    std::string id;
    std::string name;
    std::string type;  // "phone", "tablet", "desktop", ...
    bool paired = false;
    bool reachable = false;
    // This machine can control the device's media player.
    bool media_control = false;
    // Now-playing mirrored from the device (mprisremote plugin); empty
    // when the device Exposes no player or is unreachable.
    std::string now_title;
    std::string now_artist;
    std::string now_album;
    std::string now_art_url;      // local file:// cache path on this host
    std::string now_player;       // active player name on the device
    bool now_is_playing = false;
    bool now_can_seek = false;
    int now_length_ms = 0;
    int now_position_ms = 0;
    int now_volume = -1;          // 0-100, -1 unknown
    std::vector<std::string> now_player_list;
    // The device can control this application's playback (via MPRIS).
    bool media_remote = false;
};

class IPlayerService {
public:
    virtual ~IPlayerService() = default;

    // --- Playback state queries ---
    virtual bool is_playing() const = 0;
    virtual Track get_current_track() const = 0;
    virtual double get_position() const = 0;
    virtual double get_duration() const = 0;
    virtual double get_volume() const = 0;
    virtual std::vector<std::string> get_queue() const = 0;
    virtual std::vector<std::string> get_queue_view() const = 0;
    virtual size_t get_queue_index() const = 0;

    // --- KDE Connect devices (default: none; kdeconnectd optional) ---
    virtual std::vector<KdeDeviceInfo> get_kde_devices() const { return {}; }
    virtual bool kde_ping_device(const std::string& /*device_id*/) {
        return false;
    }
    virtual bool kde_ring_device(const std::string& /*device_id*/) {
        return false;
    }
    // Remote media control (KDE Connect mprisremote); defaults: unsupported.
    virtual bool kde_send_media_action(const std::string& /*device_id*/,
                                       const std::string& /*action*/) {
        return false;
    }
    virtual bool kde_seek_media(const std::string& /*device_id*/, int /*position_ms*/) {
        return false;
    }
    virtual bool kde_set_media_volume(const std::string& /*device_id*/, int /*percent*/) {
        return false;
    }
    virtual bool kde_set_media_player(const std::string& /*device_id*/,
                                      const std::string& /*player*/) {
        return false;
    }

    // --- Audio output device (default: system sink) ---
    virtual std::vector<AudioOutputDevice> get_output_devices() const {
        return {};
    }
    virtual std::string get_output_device() const { return {}; }
    virtual bool set_output_device(const std::string& /*sink_name*/) {
        return false;
    }

    virtual bool get_shuffle() const = 0;
    virtual bool get_repeat() const = 0;          // repeat-all
    virtual bool get_repeat_one() const = 0;      // repeat-one

    // --- Playback control (write path: shell via MPRIS is the authority) ---
    virtual void play_track(const std::string& track_id) = 0;
    virtual void play_tracks(const std::vector<std::string>& track_ids,
                             size_t start_index = 0) = 0;
    virtual void toggle_play_pause() = 0;
    virtual void pause() = 0;
    virtual void stop() = 0;
    virtual void next_track() = 0;
    virtual void previous_track() = 0;
    virtual void seek(double position_seconds) = 0;
    virtual void set_volume(double volume) = 0;  // 0.0 - 1.0

    // Capability queries
    virtual bool can_seek() const = 0;
    virtual bool is_buffering() const = 0;

    virtual void set_shuffle(bool enabled) = 0;
    virtual void set_repeat(bool enabled) = 0;          // repeat-all
    virtual void set_repeat_one(bool enabled) = 0;      // repeat-one

    // --- Queue operations ---
    virtual bool enqueue_track(const std::string& track_id, bool next = false) = 0;
    virtual bool insert_into_queue(const std::string& track_id, size_t index) = 0;
    virtual bool remove_from_queue(size_t index) = 0;
    virtual bool move_queue_item(size_t from, size_t to) = 0;
    virtual bool play_queue_index(size_t index) = 0;
    virtual void clear_queue() = 0;

    // --- Sleep timer ---
    virtual void set_sleep_timer(int seconds) = 0;
    virtual void cancel_sleep_timer() = 0;
    virtual int sleep_timer_remaining() const = 0;

    // --- Diagnostics (spec 9.2) ---
    struct Diagnostics {
        std::string source;           // local / cloud / ram / disk
        std::string source_format;    // e.g. "audio/x-raw, S16LE, 44100, 2ch"
        int source_sample_rate = 0;
        int source_channels = 0;
        std::string output_format;    // negotiated output sink format
        int output_sample_rate = 0;
        int output_channels = 0;
        bool bit_perfect_mode = false;
        bool bit_perfect_verified = false;
        uint64_t ram_cache_bytes = 0;
        uint64_t ram_cache_limit = 0;
        size_t ram_cache_chunks = 0;
        uint64_t ram_cache_hits = 0;
        uint64_t ram_cache_misses = 0;
        uint64_t disk_cache_bytes = 0;
        uint64_t disk_cache_limit = 0;
    };
    virtual Diagnostics get_diagnostics() const { return {}; }
    virtual void set_bit_perfect_mode(bool enabled) {}
    virtual bool is_bit_perfect_mode() const { return false; }

    // --- Callbacks for UI updates (marshalled to GTK main context) ---
    using TrackChangedCallback = std::function<void(const Track&)>;
    using PositionChangedCallback = std::function<void(double position, double duration)>;
    using PlaybackStateChangedCallback = std::function<void(bool playing)>;
    using BufferingChangedCallback = std::function<void(bool buffering)>;
    using QueueChangedCallback = std::function<void(const std::vector<std::string>&)>;
    using VisualizationCallback = std::function<void(const std::vector<float>&)>;
    using LibraryChangedCallback = std::function<void()>;
    using ShuffleChangedCallback = std::function<void(bool enabled)>;
    using RepeatChangedCallback = std::function<void(bool enabled)>;
    using RepeatOneChangedCallback = std::function<void(bool enabled)>;
    using KdeDevicesChangedCallback =
        std::function<void(const std::vector<KdeDeviceInfo>&)>;
    using OutputDeviceChangedCallback =
        std::function<void(const std::string& sink_name)>;

    virtual void set_track_changed_callback(TrackChangedCallback cb) = 0;
    virtual void set_position_changed_callback(PositionChangedCallback cb) = 0;
    virtual void set_playback_state_changed_callback(PlaybackStateChangedCallback cb) = 0;
    virtual void set_buffering_changed_callback(BufferingChangedCallback cb) = 0;
    virtual void set_queue_changed_callback(QueueChangedCallback cb) = 0;
    virtual void set_visualization_changed_callback(VisualizationCallback cb) = 0;
    virtual void set_library_changed_callback(LibraryChangedCallback cb) = 0;

    // Multicast variants: register an additional observer without replacing
    // callbacks already installed by other panels.
    virtual void add_track_changed_callback(TrackChangedCallback cb) = 0;
    virtual void add_position_changed_callback(PositionChangedCallback cb) = 0;
    virtual void add_playback_state_changed_callback(PlaybackStateChangedCallback cb) = 0;
    virtual void add_buffering_changed_callback(BufferingChangedCallback cb) = 0;
    virtual void add_queue_changed_callback(QueueChangedCallback cb) = 0;
    virtual void add_visualization_changed_callback(VisualizationCallback cb) = 0;
    virtual void add_library_changed_callback(LibraryChangedCallback cb) = 0;
    virtual void add_shuffle_changed_callback(ShuffleChangedCallback cb) = 0;
    virtual void add_repeat_changed_callback(RepeatChangedCallback cb) = 0;
    virtual void add_repeat_one_changed_callback(RepeatOneChangedCallback cb) = 0;
    virtual void add_kde_devices_changed_callback(
        KdeDevicesChangedCallback /*cb*/) {}
    virtual void add_output_device_changed_callback(
        OutputDeviceChangedCallback /*cb*/) {}
    // [NEW] Buffering progress percentage (0-100). Default: unsupported.
    using BufferingProgressCallback = std::function<void(int percent)>;
    virtual void add_buffering_progress_callback(
        BufferingProgressCallback /*cb*/) {}
};

} // namespace lollypop
