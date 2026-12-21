#include "remote/remote_catalogue.hpp"
#include <algorithm>
#include <atomic>
#include <set>
namespace lollypop {
namespace {
std::string col_text(sqlite3_stmt* stmt, int col) {
    const unsigned char* t = sqlite3_column_text(stmt, col);
    return t ? std::string(reinterpret_cast<const char*>(t)) : std::string{};
}
bool table_exists(sqlite3* db, const char* name) {
    const char* sql = "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, name, -1, SQLITE_TRANSIENT);
    bool ok = sqlite3_step(stmt) == SQLITE_ROW;
    sqlite3_finalize(stmt);
    return ok;
}
bool pragma_ok(sqlite3* db) {
    const char* sql = "PRAGMA quick_check;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    bool ok = false;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        ok = col_text(stmt, 0) == "ok";
    }
    sqlite3_finalize(stmt);
    return ok;
}
int read_user_version(sqlite3* db) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, "PRAGMA user_version;", -1, &stmt, nullptr) != SQLITE_OK)
        return -1;
    int v = -1;
    if (sqlite3_step(stmt) == SQLITE_ROW) v = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
    return v;
}
RemoteTrackInfo row_to_track(sqlite3_stmt* stmt) {
    RemoteTrackInfo t;
    t.id = col_text(stmt, 0);
    t.file_sha256 = col_text(stmt, 1);
    t.title = col_text(stmt, 2);
    t.artist = col_text(stmt, 3);
    t.album = col_text(stmt, 4);
    t.album_artist = col_text(stmt, 5);
    t.genre = col_text(stmt, 6);
    t.track_no = sqlite3_column_int(stmt, 7);
    t.disc_no = sqlite3_column_int(stmt, 8);
    t.year = sqlite3_column_int(stmt, 9);
    t.artwork_sha256 = col_text(stmt, 10);
    return t;
}
constexpr const char* kTrackColumns =
    "t.id, t.file_sha256, t.title, t.artist, t.album, t.album_artist, t.genre, "
    "t.track_no, t.disc_no, t.year, t.artwork_sha256";
}  // namespace
CatalogueSnapshot::~CatalogueSnapshot() {
    std::error_code ec;
    std::filesystem::remove(path_, ec);
}
sqlite3* CatalogueSnapshot::open_read_only() const {
    sqlite3* db = nullptr;
    std::string uri = "file:" + path_.string() + "?mode=ro";
    if (sqlite3_open_v2(uri.c_str(), &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return nullptr;
    }
    sqlite3_exec(db, "PRAGMA query_only = ON;", nullptr, nullptr, nullptr);
    sqlite3_exec(db, "PRAGMA foreign_keys = ON;", nullptr, nullptr, nullptr);
    return db;
}
CatalogueReader::CatalogueReader(std::shared_ptr<const CatalogueSnapshot> snapshot)
    : snapshot_(std::move(snapshot)) {
    if (snapshot_) db_ = snapshot_->open_read_only();
}
CatalogueReader::~CatalogueReader() {
    if (db_) sqlite3_close(db_);
}
RemoteCatalogueManager::RemoteCatalogueManager(std::filesystem::path storage_dir)
    : storage_dir_(std::move(storage_dir)) {}
std::filesystem::path RemoteCatalogueManager::last_good_path() const {
    return storage_dir_ / "catalogue-active.sqlite";
}
Result<int> RemoteCatalogueManager::validate_database(const std::filesystem::path& path) {
    sqlite3* db = nullptr;
    std::string uri = "file:" + path.string() + "?mode=ro";
    if (sqlite3_open_v2(uri.c_str(), &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return Result<int>::fail(RemoteErrorCode::InvalidCatalogue, "unreadable catalogue");
    }
    auto done = [&](Result<int> r) { sqlite3_close(db); return r; };
    if (!pragma_ok(db))
        return done(Result<int>::fail(RemoteErrorCode::InvalidCatalogue, "integrity check failed"));
    int version = read_user_version(db);
    if (version < 1)
        return done(Result<int>::fail(RemoteErrorCode::InvalidCatalogue, "unsupported catalogue version"));
    if (!table_exists(db, "files") || !table_exists(db, "tracks"))
        return done(Result<int>::fail(RemoteErrorCode::InvalidCatalogue, "missing catalogue tables"));
    // Foreign-key violations indicate a corrupt or hand-edited snapshot.
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, "PRAGMA foreign_key_check;", -1, &stmt, nullptr) == SQLITE_OK) {
        bool violations = sqlite3_step(stmt) == SQLITE_ROW;
        sqlite3_finalize(stmt);
        if (violations)
            return done(Result<int>::fail(RemoteErrorCode::InvalidCatalogue, "foreign key violations"));
    }
    return done(Result<int>::ok(version));
}
Result<std::shared_ptr<const CatalogueSnapshot>> RemoteCatalogueManager::activate_snapshot(
    const std::filesystem::path& downloaded_file, const std::string& revision) {
    auto validated = validate_database(downloaded_file);
    if (!validated)
        return Result<std::shared_ptr<const CatalogueSnapshot>>::fail(validated.error);
    std::error_code ec;
    std::filesystem::create_directories(storage_dir_, ec);
    // Versioned snapshot file: never replace the active file underneath
    // readers (spec 7.3). Use revision + random suffix, keep last-good copy.
    static std::atomic<uint64_t> counter{0};
    std::string name = "catalogue-" +
                       std::to_string(counter.fetch_add(1)) + ".sqlite";
    auto destination = storage_dir_ / name;
    std::filesystem::copy_file(downloaded_file, destination,
                               std::filesystem::copy_options::overwrite_existing, ec);
    if (ec)
        return Result<std::shared_ptr<const CatalogueSnapshot>>::fail(
            RemoteErrorCode::DiskFull, "cannot store catalogue snapshot");
    auto snapshot = std::make_shared<const CatalogueSnapshot>(destination, revision,
                                                              validated.value.value());
    {
        std::lock_guard<std::mutex> lock(mutex_);
        active_ = snapshot;
    }
    // Refresh the last-known-good marker for the next startup. Best effort:
    // a copy failure must not fail activation.
    std::filesystem::copy_file(destination, last_good_path(),
                               std::filesystem::copy_options::overwrite_existing, ec);
    return Result<std::shared_ptr<const CatalogueSnapshot>>::ok(snapshot);
}
std::shared_ptr<const CatalogueSnapshot> RemoteCatalogueManager::active_snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_;
}
bool RemoteCatalogueManager::has_snapshot() const { return active_snapshot() != nullptr; }
void RemoteCatalogueManager::set_active_from_disk() {
    auto path = last_good_path();
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return;
    auto validated = validate_database(path);
    if (!validated) return;
    static std::atomic<uint64_t> counter{1000000};
    auto destination = storage_dir_ / ("catalogue-boot-" +
                                       std::to_string(counter.fetch_add(1)) + ".sqlite");
    std::filesystem::copy_file(path, destination,
                               std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) return;
    auto snapshot = std::make_shared<const CatalogueSnapshot>(destination, "last-good",
                                                              validated.value.value());
    std::lock_guard<std::mutex> lock(mutex_);
    active_ = snapshot;
}
std::optional<RemoteTrackInfo> RemoteCatalogueManager::get_track(
    const std::string& remote_track_id) const {
    CatalogueReader reader(active_snapshot());
    if (!reader.db()) return std::nullopt;
    std::string sql = std::string("SELECT ") + kTrackColumns +
                      " FROM tracks t WHERE t.id = ? LIMIT 1;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(reader.db(), sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK)
        return std::nullopt;
    sqlite3_bind_text(stmt, 1, remote_track_id.c_str(), -1, SQLITE_TRANSIENT);
    std::optional<RemoteTrackInfo> out;
    if (sqlite3_step(stmt) == SQLITE_ROW) out = row_to_track(stmt);
    sqlite3_finalize(stmt);
    return out;
}
std::optional<RemoteFileInfo> RemoteCatalogueManager::get_file(const std::string& sha256) const {
    CatalogueReader reader(active_snapshot());
    if (!reader.db()) return std::nullopt;
    // Tolerate catalogues published before repository_path existed.
    const char* sql_with_path =
        "SELECT sha256, size, audio_md5, duration_ms, sample_rate, "
        "bit_depth, channels, has_seektable, repository_path FROM files WHERE sha256 = ? LIMIT 1;";
    const char* sql_without_path =
        "SELECT sha256, size, audio_md5, duration_ms, sample_rate, "
        "bit_depth, channels, has_seektable FROM files WHERE sha256 = ? LIMIT 1;";
    sqlite3_stmt* stmt = nullptr;
    bool with_path = sqlite3_prepare_v2(reader.db(), sql_with_path, -1, &stmt, nullptr) == SQLITE_OK;
    if (!with_path &&
        sqlite3_prepare_v2(reader.db(), sql_without_path, -1, &stmt, nullptr) != SQLITE_OK)
        return std::nullopt;
    sqlite3_bind_text(stmt, 1, sha256.c_str(), -1, SQLITE_TRANSIENT);
    std::optional<RemoteFileInfo> out;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        RemoteFileInfo f;
        f.sha256 = col_text(stmt, 0);
        f.size = static_cast<uint64_t>(sqlite3_column_int64(stmt, 1));
        f.audio_md5 = col_text(stmt, 2);
        f.duration_ms = sqlite3_column_int64(stmt, 3);
        f.sample_rate = sqlite3_column_int(stmt, 4);
        f.bit_depth = sqlite3_column_int(stmt, 5);
        f.channels = sqlite3_column_int(stmt, 6);
        f.has_seektable = sqlite3_column_int(stmt, 7) != 0;
        if (with_path) f.repository_path = col_text(stmt, 8);
        out = f;
    }
    sqlite3_finalize(stmt);
    return out;
}
std::vector<RemoteTrackInfo> RemoteCatalogueManager::find_tracks_by_sha256(
    const std::string& sha256) const {
    std::vector<RemoteTrackInfo> out;
    CatalogueReader reader(active_snapshot());
    if (!reader.db()) return out;
    std::string sql = std::string("SELECT ") + kTrackColumns +
                      " FROM tracks t WHERE t.file_sha256 = ?;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(reader.db(), sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) return out;
    sqlite3_bind_text(stmt, 1, sha256.c_str(), -1, SQLITE_TRANSIENT);
    while (sqlite3_step(stmt) == SQLITE_ROW) out.push_back(row_to_track(stmt));
    sqlite3_finalize(stmt);
    return out;
}
std::vector<RemoteTrackInfo> RemoteCatalogueManager::search_tracks(
    const std::string& query) const {
    std::vector<RemoteTrackInfo> out;
    CatalogueReader reader(active_snapshot());
    if (!reader.db()) return out;
    std::string sql = std::string("SELECT ") + kTrackColumns +
                      " FROM tracks t WHERE t.title LIKE ? OR t.artist LIKE ? OR t.album LIKE ? LIMIT 200;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(reader.db(), sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) return out;
    std::string pattern = "%" + query + "%";
    for (int i = 1; i <= 3; ++i)
        sqlite3_bind_text(stmt, i, pattern.c_str(), -1, SQLITE_TRANSIENT);
    while (sqlite3_step(stmt) == SQLITE_ROW) out.push_back(row_to_track(stmt));
    sqlite3_finalize(stmt);
    return out;
}
std::vector<RemoteTrackInfo> RemoteCatalogueManager::get_all_tracks(int limit) const {
    std::vector<RemoteTrackInfo> out;
    CatalogueReader reader(active_snapshot());
    if (!reader.db()) return out;
    std::string sql = std::string("SELECT ") + kTrackColumns +
                      " FROM tracks t ORDER BY t.artist, t.album, t.track_no LIMIT ?;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(reader.db(), sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) return out;
    sqlite3_bind_int(stmt, 1, limit);
    while (sqlite3_step(stmt) == SQLITE_ROW) out.push_back(row_to_track(stmt));
    sqlite3_finalize(stmt);
    return out;
}
}  // namespace lollypop
