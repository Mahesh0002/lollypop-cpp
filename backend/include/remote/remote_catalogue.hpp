#pragma once
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>
#include <sqlite3.h>
#include "remote/remote_error.hpp"
namespace lollypop {
// [NEW] Remote catalogue data (spec 7.2). Separate SQLite database, never
// merged into the local library database.
struct RemoteFileInfo {
    std::string sha256;
    // Publisher contract: object key in the repository. Empty means the
    // conventional "media/<sha256>.flac" path.
    std::string repository_path;
    uint64_t size = 0;
    std::string audio_md5;
    int64_t duration_ms = 0;
    int sample_rate = 0;
    int bit_depth = 0;
    int channels = 0;
    bool has_seektable = false;
};
struct RemoteTrackInfo {
    std::string id;
    std::string file_sha256;
    std::string title;
    std::string artist;
    std::string album;
    std::string album_artist;
    std::string genre;
    int track_no = 0;
    int disc_no = 0;
    int year = 0;
    std::string artwork_sha256;
};

// Albums are derived from the catalogue's tracks grouped by (album, artist).
struct RemoteAlbumInfo {
    std::string title;
    std::string artist;
    std::string album_artist;
    int year = 0;
    std::string artwork_sha256;
    std::vector<std::string> track_ids;  // remote track ids (without prefix)
};

// Artists are derived from the catalogue's tracks grouped by artist.
struct RemoteArtistInfo {
    std::string name;
    std::string artwork_sha256;
    std::vector<std::string> albums;
};

// Genres are derived from the catalogue's track genre metadata.
struct RemoteGenreInfo {
    std::string name;
    size_t track_count = 0;
    size_t album_count = 0;
    std::string artwork_sha256;  // representative cover (first non-empty)
    std::vector<std::string> artwork_candidates;  // for cache-aware cover pick
    std::vector<std::string> track_ids;  // remote track ids (without prefix)
    std::set<std::string> albums;        // temporary while grouping
};
// [NEW] Immutable snapshot. Owns the database file lifetime; readers open
// their own read-only connections (spec 7.3). Deleting the last shared_ptr
// unlinks the file.
class CatalogueSnapshot {
public:
    CatalogueSnapshot(std::filesystem::path path, std::string revision, int user_version)
        : path_(std::move(path)), revision_(std::move(revision)),
          user_version_(user_version) {}
    ~CatalogueSnapshot();
    CatalogueSnapshot(const CatalogueSnapshot&) = delete;
    CatalogueSnapshot& operator=(const CatalogueSnapshot&) = delete;
    const std::filesystem::path& path() const { return path_; }
    const std::string& revision() const { return revision_; }
    int user_version() const { return user_version_; }
    // Opens a fresh read-only connection; caller owns and closes it.
    sqlite3* open_read_only() const;
private:
    std::filesystem::path path_;
    std::string revision_;
    int user_version_ = 0;
};
// RAII read-only connection scoped to a snapshot. Must be released (close)
// before the snapshot reference is dropped.
class CatalogueReader {
public:
    CatalogueReader() = default;
    explicit CatalogueReader(std::shared_ptr<const CatalogueSnapshot> snapshot);
    ~CatalogueReader();
    CatalogueReader(const CatalogueReader&) = delete;
    CatalogueReader& operator=(const CatalogueReader&) = delete;
    sqlite3* db() const { return db_; }
    explicit operator bool() const { return db_ != nullptr; }
private:
    std::shared_ptr<const CatalogueSnapshot> snapshot_;
    sqlite3* db_ = nullptr;
};
class RemoteCatalogueManager {
public:
    explicit RemoteCatalogueManager(std::filesystem::path storage_dir);
    // Promotes a downloaded file to the active snapshot after validation.
    // On failure the previous snapshot stays active.
    Result<std::shared_ptr<const CatalogueSnapshot>> activate_snapshot(
        const std::filesystem::path& downloaded_file, const std::string& revision);
    std::shared_ptr<const CatalogueSnapshot> active_snapshot() const;
    bool has_snapshot() const;
    void set_active_from_disk();  // reopen last-known-good on startup, if valid
    // Queries (each opens its own reader connection).
    std::optional<RemoteTrackInfo> get_track(const std::string& remote_track_id) const;
    std::optional<RemoteFileInfo> get_file(const std::string& sha256) const;
    // Batch lookup of many files over a single read-only connection (one
    // WHERE sha256 IN (...) query). Returns only the rows that exist. Use this
    // instead of N get_file() calls when hydrating a page of tracks.
    std::unordered_map<std::string, RemoteFileInfo> get_files(
        const std::vector<std::string>& shas) const;
    // Batch lookup of tracks by remote id over a single read-only connection.
    std::unordered_map<std::string, RemoteTrackInfo> get_tracks(
        const std::vector<std::string>& ids) const;
    std::vector<RemoteTrackInfo> find_tracks_by_sha256(const std::string& sha256) const;
    std::vector<RemoteTrackInfo> search_tracks(const std::string& query) const;
    std::vector<RemoteTrackInfo> search_tracks(const std::string& query,
                                               int limit, int offset) const;
    std::vector<RemoteTrackInfo> get_all_tracks(int limit = 1000, int offset = 0) const;
    std::vector<RemoteAlbumInfo> get_all_albums(int limit = 1000, int offset = 0) const;
    std::vector<RemoteArtistInfo> get_all_artists(int limit = 1000, int offset = 0) const;
    std::vector<RemoteGenreInfo> get_all_genres(int limit = 1000, int offset = 0) const;
    std::vector<RemoteTrackInfo> get_tracks_by_genre(const std::string& genre,
                                                     int limit = 1000,
                                                     int offset = 0) const;
private:
    std::filesystem::path storage_dir_;
    mutable std::mutex mutex_;
    std::shared_ptr<const CatalogueSnapshot> active_;
    std::filesystem::path last_good_path() const;
    Result<int> validate_database(const std::filesystem::path& path);
};
}  // namespace lollypop
