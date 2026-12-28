/**
 * Lollypop C++ - Common Types
 * Shared data structures used across frontend, backend, and storage
 */

#pragma once

#include <string>
#include <vector>
#include <optional>

namespace lollypop {

struct Track {
    std::string id;
    std::string title;
    std::string artist;
    std::string album;
    std::string album_artist;
    std::string genre;
    int track_number = 0;
    int disc_number = 0;
    int year = 0;
    int duration = 0;  // seconds
    std::string file_path;
    std::string artwork_path;
    std::string artwork_sha256;   // Content hash of the artwork (remote tracks)
    std::string embedded_lyrics;  // Raw lyrics text from audio file tags
    bool liked = false;
    int play_count = 0;
    int64_t last_played = 0;
    int64_t date_added = 0;
};

struct Album {
    std::string id;
    std::string title;
    std::string artist;
    int year = 0;
    std::string artwork_path;
    std::string artwork_sha256;  // remote artwork cache key (empty for local albums)
    bool favorite = false;
    int64_t date_added = 0;
    std::vector<std::string> track_ids;
};

struct Artist {
    std::string id;
    std::string name;
    std::string artwork_path;
    int64_t date_added = 0;
    std::vector<std::string> album_ids;
};

struct ArtistInfo {
    std::string biography;
    std::string source;
};

struct Playlist {
    std::string id;
    std::string name;
    bool is_smart = false;
    std::string smart_criteria;
    int64_t date_created = 0;
    int64_t date_modified = 0;
    std::vector<std::string> track_ids;
};

struct Lyrics {
    std::string track_id;
    std::string text;
    bool synced = false;
    std::string source;
    int64_t updated_at = 0;
};

// Keyset pagination result for track listings.
// next_sort_value / next_id form the cursor for fetching the next page.
// has_more is true when additional pages exist beyond this one.
struct TrackPage {
    std::vector<Track> tracks;
    std::string next_sort_value;
    std::string next_id;
    bool has_more = false;
};

// One PulseAudio/PipeWire output sink. `name` is the sink name passed to
// pulsesink's "device" property (e.g. a Snapcast null sink); the system
// default has name "" and is not listed here.
struct AudioOutputDevice {
    std::string name;
    std::string description;
    bool is_default = false;
};

} // namespace lollypop