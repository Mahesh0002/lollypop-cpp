/**
 * Lollypop C++ - External Providers Implementation
 *
 * LRCLIB for lyrics: https://lrclib.net/api
 * Cover Art Archive for artwork: https://coverartarchive.org/
 * MusicBrainz for metadata: https://musicbrainz.org/doc/Development/XML_Web_Service/Version_2
 */

#include "external_providers.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace lollypop {

std::function<std::string(const std::string&, const std::string&, const std::string&)>
make_lyrics_fetch_fn() {
    return [](const std::string& track_id, const std::string& artist, const std::string& title) -> std::string {
        // Note: track_id is not used by LRCLIB, but we accept it for interface compatibility
        return LyricsProvider::fetch_lyrics(artist, title);
    };
}

std::function<std::string(const std::string&, const std::string&, int)>
make_artwork_extract_fn() {
    // Artwork extraction is local-only. Embedded pictures are extracted by the
    // library scanner; this callback resolves sidecar folder art when the
    // scanner did not find an embedded picture. Network providers (iTunes,
    // MusicBrainz) are available only through explicit fetch APIs.
    return [](const std::string& file_path, const std::string& /*key*/,
              int /*max_size*/) -> std::string {
        if (file_path.empty()) return "";

        static const std::vector<std::string> candidates = {
            "cover.jpg", "cover.jpeg", "cover.png", "folder.jpg",
            "front.jpg", "front.png", "album.jpg", "album.png",
        };
        auto in_directory = [](const std::filesystem::path& dir) {
            std::error_code ec;
            if (!std::filesystem::is_directory(dir, ec)) return std::string{};
            for (const auto& name : candidates) {
                const auto candidate = dir / name;
                if (std::filesystem::is_regular_file(candidate, ec)) {
                    return candidate.string();
                }
            }
            return std::string{};
        };

        const std::filesystem::path audio(file_path);
        std::error_code ec;
        const std::string name = audio.filename().string();
        if (std::find(candidates.begin(), candidates.end(), name) !=
                candidates.end() &&
            std::filesystem::is_regular_file(audio, ec)) {
            return file_path;
        }
        if (!audio.has_parent_path()) return "";

        if (auto found = in_directory(audio.parent_path()); !found.empty()) {
            return found;
        }
        return in_directory(audio.parent_path().parent_path());
    };
}

std::function<std::string(const std::string&)>
make_artist_artwork_fetch_fn() {
    return [](const std::string& artist_name) -> std::string {
        if (artist_name.empty()) return "";

        // Fetch artist artwork from Cover Art Archive
        auto result = ArtworkProvider::fetch_artist_artwork_by_name(artist_name);
        if (!result) return "";

        // Download to cache
        std::string cache_dir;
        if (const char* home = std::getenv("HOME")) {
            cache_dir = std::string(home) + "/.local/share/lollypop-cpp/artwork";
        } else {
            cache_dir = "/tmp/lollypop-cpp/artwork";
        }

        std::string key = "artist_" + artist_name;
        std::replace(key.begin(), key.end(), '/', '_');
        std::replace(key.begin(), key.end(), ':', '_');

        return ArtworkProvider::download_artwork(result->url, cache_dir, key);
    };
}

std::function<std::string(const std::string&, const std::string&, int)>
make_itunes_artwork_fn() {
    return [](const std::string& file_path, const std::string& key, int /*max_size*/) -> std::string {
        // Parse key to extract artist and album.
        // Format: "album_artist|album" or just "album".
        std::string album_artist;
        std::string album;
        size_t pos = key.find('|');
        if (pos != std::string::npos) {
            album_artist = key.substr(0, pos);
            album = key.substr(pos + 1);
        } else {
            album = key;
        }

        if (album.empty()) return "";

        std::string artist = album_artist;

        // Search iTunes for the album and use its highest-resolution artwork
        // (Apple CDN clamps to the source max; we request a very large size).
        auto result = iTunesProvider::search_album(artist, album);
        if (!result || result->artwork_url.empty()) return "";

        // Download artwork to cache.
        std::string cache_dir;
        if (const char* home = std::getenv("HOME")) {
            cache_dir = std::string(home) + "/.local/share/lollypop-cpp/artwork";
        } else {
            cache_dir = "/tmp/lollypop-cpp/artwork";
        }

        std::string cache_key = key;
        std::replace(cache_key.begin(), cache_key.end(), '/', '_');
        std::replace(cache_key.begin(), cache_key.end(), ':', '_');

        return iTunesProvider::download_artwork(result->artwork_url, cache_dir, cache_key);
    };
}

std::optional<iTunesProvider::MetadataResult> fetch_itunes_metadata(
    const std::string& artist, const std::string& title,
    const std::string& /*album*/) {
    return iTunesProvider::search_track(artist, title);
}

} // namespace lollypop
