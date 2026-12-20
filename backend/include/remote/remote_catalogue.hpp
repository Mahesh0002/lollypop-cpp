#pragma once
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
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
    std::vector<RemoteTrackInfo> find_tracks_by_sha256(const std::string& sha256) const;
    std::vector<RemoteTrackInfo> search_tracks(const std::string& query) const;
    std::vector<RemoteTrackInfo> get_all_tracks(int limit = 1000) const;
private:
    std::filesystem::path storage_dir_;
    mutable std::mutex mutex_;
    std::shared_ptr<const CatalogueSnapshot> active_;
    std::filesystem::path last_good_path() const;
    Result<int> validate_database(const std::filesystem::path& path);
};
}  // namespace lollypop
