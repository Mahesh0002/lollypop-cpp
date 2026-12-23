/**
 * Lollypop C++ - MPRIS Manager
 * Discovers and controls MPRIS2 media players on the session bus.
 */

#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>
#include <optional>

namespace lollypop {

struct MprisTrackEntry {
    std::string id;           // mpris:trackid (object path)
    std::string title;
    std::string artist;
    std::string album;
    std::string art_url;
    double duration = 0.0;    // seconds
};

struct MprisPlayerInfo {
    std::string identity;
    std::string desktop_entry;
    std::string dbus_name;        // well-known name (e.g. org.mpris.MediaPlayer2.spotify)
    std::string unique_name;      // unique bus name (e.g. :1.123)

    bool is_playing = false;
    std::string playback_status;  // Playing, Paused, Stopped

    std::string track_id;
    std::string track_title;
    std::string track_artist;
    std::string track_album_artist;
    std::string track_album;
    std::string track_art_url;
    double position = 0.0;  // seconds
    double duration = 0.0;  // seconds

    double volume = 1.0;
    bool can_seek = false;
    bool can_control = false;
    bool can_go_next = false;
    bool can_go_previous = false;
    bool can_play = false;
    bool can_pause = false;

    int loop_state = 0;  // 0 = None, 1 = Playlist, 2 = Track
    bool shuffle = false;
};

class MprisManager {
public:
    using PlayerListChangedCallback = std::function<void()>;
    using ActivePlayerChangedCallback = std::function<void(const MprisPlayerInfo&)>;
    using PlaybackStateChangedCallback = std::function<void(bool playing)>;
    using TrackChangedCallback = std::function<void(const MprisPlayerInfo&)>;
    using PositionChangedCallback = std::function<void(double position, double duration)>;
    using VolumeChangedCallback = std::function<void(double volume)>;
    using LoopStateChangedCallback = std::function<void(int loop_state)>;
    using ShuffleChangedCallback = std::function<void(bool shuffle)>;

    MprisManager();
    ~MprisManager();

    MprisManager(const MprisManager&) = delete;
    MprisManager& operator=(const MprisManager&) = delete;

    bool initialize();
    void shutdown();
    bool is_initialized() const;

    // Player discovery
    std::vector<MprisPlayerInfo> get_players() const;
    // Returns std::nullopt when no player is active.
    std::optional<MprisPlayerInfo> get_active_player() const;
    std::string get_active_player_name() const;
    void set_active_player(const std::string& dbus_name);
    void set_preferred_player(const std::string& name);
    void set_filter_duplicates(bool enabled);

    // Playback control (forwarded to the active player)
    void play_pause();
    void play();
    void pause();
    void stop();
    void next();
    void previous();
    // TrackList interface (org.mpris.MediaPlayer2.TrackList), when the
    // active player implements it. Empty/false otherwise (most remote
    // players, incl. KDE Connect's bridge, do not expose a queue).
    bool active_supports_tracklist() const;
    std::vector<MprisTrackEntry> get_active_tracklist() const;
    bool goto_track(const std::string& track_id);

    // Absolute seek via MPRIS SetPosition(track_id, position_us).
    void seek(double position_seconds);
    // Relative seek via MPRIS Seek(offset_us).
    void seek_by(double offset_seconds);
    void set_volume(double volume);
    void set_loop_state(int state);          // 0 = None, 1 = Playlist, 2 = Track
    void set_shuffle(bool shuffle);

    // Capability queries for the active player
    bool can_control() const;
    bool can_go_next() const;
    bool can_go_previous() const;
    bool can_seek() const;

    // State queries for the active player
    double get_volume() const;
    double get_position() const;
    double get_duration() const;

    // Callbacks
    void set_player_list_changed_callback(PlayerListChangedCallback cb);
    void set_active_player_changed_callback(ActivePlayerChangedCallback cb);
    void set_playback_state_changed_callback(PlaybackStateChangedCallback cb);
    void set_track_changed_callback(TrackChangedCallback cb);
    void set_position_changed_callback(PositionChangedCallback cb);
    void set_volume_changed_callback(VolumeChangedCallback cb);
    void set_loop_state_changed_callback(LoopStateChangedCallback cb);
    void set_shuffle_changed_callback(ShuffleChangedCallback cb);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace lollypop
