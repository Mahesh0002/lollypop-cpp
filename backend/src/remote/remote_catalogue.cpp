#include "remote/remote_catalogue.hpp"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <map>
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
// Best-effort index creation for search queries (title/artist/album LIKE).
// Called on the writable copy after activation; failures are non-fatal.
void ensure_search_indexes(sqlite3* db) {
    static const char* kIndexSql[] = {
        "CREATE INDEX IF NOT EXISTS idx_tracks_title ON tracks(title)",
        "CREATE INDEX IF NOT EXISTS idx_tracks_artist ON tracks(artist)",
        "CREATE INDEX IF NOT EXISTS idx_tracks_album ON tracks(album)",
    };
    for (const auto* sql : kIndexSql) {
        char* err = nullptr;
        if (sqlite3_exec(db, sql, nullptr, nullptr, &err) != SQLITE_OK) {
            if (err) sqlite3_free(err);
        }
    }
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
    // Best effort: create search indexes on the writable copy before the
    // snapshot becomes read-only. A failure here must not fail activation.
    {
        sqlite3* db = nullptr;
        if (sqlite3_open_v2(destination.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) ==
            SQLITE_OK) {
            ensure_search_indexes(db);
            sqlite3_close(db);
        }
    }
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
std::unordered_map<std::string, RemoteFileInfo> RemoteCatalogueManager::get_files(
    const std::vector<std::string>& shas) const {
    std::unordered_map<std::string, RemoteFileInfo> out;
    if (shas.empty()) return out;
    // One connection for the whole batch (get_file() opens/closes one per call).
    CatalogueReader reader(active_snapshot());
    if (!reader.db()) return out;
    // Stay well under SQLite's default SQLITE_LIMIT_VARIABLE_NUMBER (999).
    constexpr int kMaxVariables = 500;
    const char* sql_with_path =
        "SELECT sha256, size, audio_md5, duration_ms, sample_rate, "
        "bit_depth, channels, has_seektable, repository_path "
        "FROM files WHERE sha256 IN (%s);";
    const char* sql_without_path =
        "SELECT sha256, size, audio_md5, duration_ms, sample_rate, "
        "bit_depth, channels, has_seektable "
        "FROM files WHERE sha256 IN (%s);";
    for (size_t base = 0; base < shas.size(); base += kMaxVariables) {
        size_t end = std::min(base + kMaxVariables, shas.size());
        size_t n = end - base;
        std::string placeholders;
        placeholders.reserve(n * 2);
        for (size_t i = 0; i < n; ++i) {
            if (i) placeholders += ", ";
            placeholders += "?";
        }
        std::string sql;
        bool with_path = false;
        sql = std::string(sql_with_path);
        size_t pos = sql.find("%s");
        sql.replace(pos, 2, placeholders);
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(reader.db(), sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
            // Older catalogues have no repository_path column; retry without it.
            sql = std::string(sql_without_path);
            pos = sql.find("%s");
            sql.replace(pos, 2, placeholders);
            if (sqlite3_prepare_v2(reader.db(), sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
                sqlite3_finalize(stmt);
                continue;
            }
        } else {
            with_path = true;
        }
        for (size_t i = 0; i < n; ++i)
            sqlite3_bind_text(stmt, static_cast<int>(i) + 1, shas[base + i].c_str(), -1, SQLITE_TRANSIENT);
        while (sqlite3_step(stmt) == SQLITE_ROW) {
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
            out.emplace(f.sha256, std::move(f));
        }
        sqlite3_finalize(stmt);
    }
    return out;
}
std::unordered_map<std::string, RemoteTrackInfo> RemoteCatalogueManager::get_tracks(
    const std::vector<std::string>& ids) const {
    std::unordered_map<std::string, RemoteTrackInfo> out;
    if (ids.empty()) return out;
    CatalogueReader reader(active_snapshot());
    if (!reader.db()) return out;
    constexpr int kMaxVariables = 500;
    const std::string sql = std::string("SELECT ") + kTrackColumns +
                            " FROM tracks t WHERE t.id IN (%s);";
    for (size_t base = 0; base < ids.size(); base += kMaxVariables) {
        size_t end = std::min(base + kMaxVariables, ids.size());
        size_t n = end - base;
        std::string placeholders;
        placeholders.reserve(n * 2);
        for (size_t i = 0; i < n; ++i) {
            if (i) placeholders += ", ";
            placeholders += "?";
        }
        std::string chunk = sql;
        chunk.replace(chunk.find("%s"), 2, placeholders);
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(reader.db(), chunk.c_str(), -1, &stmt, nullptr) != SQLITE_OK)
            continue;
        for (size_t i = 0; i < n; ++i)
            sqlite3_bind_text(stmt, static_cast<int>(i) + 1, ids[base + i].c_str(),
                              -1, SQLITE_TRANSIENT);
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            auto info = row_to_track(stmt);
            out.emplace(info.id, std::move(info));
        }
        sqlite3_finalize(stmt);
    }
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
    return search_tracks(query, 200, 0);
}

// Pagination-aware search with limit/offset.
std::vector<RemoteTrackInfo> RemoteCatalogueManager::search_tracks(
    const std::string& query, int limit, int offset) const {
    std::vector<RemoteTrackInfo> out;
    if (limit <= 0 || offset < 0) return out;
    CatalogueReader reader(active_snapshot());
    if (!reader.db()) return out;
    // Use LIKE with bound limit/offset instead of hardcoded 200.
    // Match genre as well so "rock" / "jazz" finds songs by genre.
    std::string sql = std::string("SELECT ") + kTrackColumns +
                      " FROM tracks t WHERE t.title LIKE ? OR t.artist LIKE ? OR t.album LIKE ? OR t.genre LIKE ? LIMIT ? OFFSET ?;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(reader.db(), sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) return out;
    std::string pattern = "%" + query + "%";
    sqlite3_bind_text(stmt, 1, pattern.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, pattern.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, pattern.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, pattern.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 5, limit);
    sqlite3_bind_int(stmt, 6, offset);
    while (sqlite3_step(stmt) == SQLITE_ROW) out.push_back(row_to_track(stmt));
    sqlite3_finalize(stmt);
    return out;
}
std::vector<RemoteTrackInfo> RemoteCatalogueManager::get_all_tracks(int limit,
                                                                    int offset) const {
    std::vector<RemoteTrackInfo> out;
    if (limit <= 0 || offset < 0) return out;
    CatalogueReader reader(active_snapshot());
    if (!reader.db()) return out;
    std::string sql = std::string("SELECT ") + kTrackColumns +
                      " FROM tracks t ORDER BY t.artist COLLATE NOCASE, "
                      "t.album COLLATE NOCASE, t.disc_no, t.track_no "
                      "LIMIT ? OFFSET ?;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(reader.db(), sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) return out;
    sqlite3_bind_int(stmt, 1, limit);
    sqlite3_bind_int(stmt, 2, offset);
    while (sqlite3_step(stmt) == SQLITE_ROW) out.push_back(row_to_track(stmt));
    sqlite3_finalize(stmt);
    return out;
}

std::vector<RemoteAlbumInfo> RemoteCatalogueManager::get_all_albums(int limit,
                                                                    int offset) const {
    std::vector<RemoteAlbumInfo> out;
    if (limit <= 0 || offset < 0) return out;
    CatalogueReader reader(active_snapshot());
    if (!reader.db()) return out;

    const char* sql =
        "SELECT t.album, t.artist, MAX(t.album_artist), MAX(t.year), "
        "MAX(t.artwork_sha256) "
        "FROM tracks t WHERE t.album IS NOT NULL AND t.album != '' "
        "GROUP BY t.album, t.artist "
        "ORDER BY t.artist COLLATE NOCASE, t.album COLLATE NOCASE "
        "LIMIT ? OFFSET ?;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(reader.db(), sql, -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    sqlite3_bind_int(stmt, 1, limit);
    sqlite3_bind_int(stmt, 2, offset);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        RemoteAlbumInfo album;
        album.title = col_text(stmt, 0);
        album.artist = col_text(stmt, 1);
        album.album_artist = col_text(stmt, 2);
        album.year = sqlite3_column_int(stmt, 3);
        album.artwork_sha256 = col_text(stmt, 4);
        out.push_back(std::move(album));
    }
    sqlite3_finalize(stmt);

    // Resolve each album's track ids in disc/track order.
    const char* tsql =
        "SELECT id FROM tracks WHERE album = ? AND artist = ? "
        "ORDER BY disc_no, track_no, id;";
    for (auto& album : out) {
        sqlite3_stmt* ts = nullptr;
        if (sqlite3_prepare_v2(reader.db(), tsql, -1, &ts, nullptr) != SQLITE_OK)
            continue;
        sqlite3_bind_text(ts, 1, album.title.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(ts, 2, album.artist.c_str(), -1, SQLITE_TRANSIENT);
        while (sqlite3_step(ts) == SQLITE_ROW) {
            album.track_ids.push_back(col_text(ts, 0));
        }
        sqlite3_finalize(ts);
    }
    return out;
}

std::vector<RemoteArtistInfo> RemoteCatalogueManager::get_all_artists(int limit,
                                                                      int offset) const {
    std::vector<RemoteArtistInfo> out;
    if (limit <= 0 || offset < 0) return out;
    CatalogueReader reader(active_snapshot());
    if (!reader.db()) return out;

    const char* sql =
        "SELECT t.artist, MAX(t.artwork_sha256) "
        "FROM tracks t WHERE t.artist IS NOT NULL AND t.artist != '' "
        "GROUP BY t.artist "
        "ORDER BY t.artist COLLATE NOCASE "
        "LIMIT ? OFFSET ?;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(reader.db(), sql, -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    sqlite3_bind_int(stmt, 1, limit);
    sqlite3_bind_int(stmt, 2, offset);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        RemoteArtistInfo artist;
        artist.name = col_text(stmt, 0);
        artist.artwork_sha256 = col_text(stmt, 1);
        out.push_back(std::move(artist));
    }
    sqlite3_finalize(stmt);

    const char* asql =
        "SELECT DISTINCT album FROM tracks "
        "WHERE artist = ? AND album IS NOT NULL AND album != '' "
        "ORDER BY album COLLATE NOCASE;";
    for (auto& artist : out) {
        sqlite3_stmt* as = nullptr;
        if (sqlite3_prepare_v2(reader.db(), asql, -1, &as, nullptr) != SQLITE_OK)
            continue;
        sqlite3_bind_text(as, 1, artist.name.c_str(), -1, SQLITE_TRANSIENT);
        while (sqlite3_step(as) == SQLITE_ROW)
            artist.albums.push_back(col_text(as, 0));
        sqlite3_finalize(as);
    }
    return out;
}

std::vector<RemoteGenreInfo> RemoteCatalogueManager::get_all_genres(int limit,
                                                                    int offset) const {
    std::vector<RemoteGenreInfo> out;
    if (limit <= 0 || offset < 0) return out;
    CatalogueReader reader(active_snapshot());
    if (!reader.db()) return out;

    // One connection, one pass over the catalogue: group by trimmed genre
    // (case-insensitive) and collect ordered track ids and cover candidates.
    const std::string sql = std::string("SELECT ") + kTrackColumns +
                            " FROM tracks t "
                            "ORDER BY t.artist COLLATE NOCASE, t.album COLLATE NOCASE, "
                            "t.disc_no, t.track_no, t.id;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(reader.db(), sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK)
        return out;

    std::map<std::string, size_t, std::less<>> by_key;
    std::vector<RemoteGenreInfo> genres;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        auto info = row_to_track(stmt);
        std::string label = info.genre;
        // Match the UI's genre key normalization: trim and casefold.
        while (!label.empty() && (label.front() == ' ' || label.front() == '\t'))
            label.erase(label.begin());
        while (!label.empty() && (label.back() == ' ' || label.back() == '\t'))
            label.pop_back();
        if (label.empty()) continue;
        std::string key;
        for (char ch : label)
            key += static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        auto it = by_key.find(key);
        if (it == by_key.end()) {
            RemoteGenreInfo genre;
            genre.name = label;
            it = by_key.emplace(key, genres.size()).first;
            genres.push_back(std::move(genre));
        }
        auto& genre = genres[it->second];
        ++genre.track_count;
        genre.track_ids.push_back(info.id);
        if (!info.album.empty()) genre.albums.insert(info.album);
        if (!info.artwork_sha256.empty()) {
            if (genre.artwork_sha256.empty()) genre.artwork_sha256 = info.artwork_sha256;
            if (genre.artwork_candidates.size() < 16 &&
                std::find(genre.artwork_candidates.begin(),
                          genre.artwork_candidates.end(),
                          info.artwork_sha256) == genre.artwork_candidates.end()) {
                genre.artwork_candidates.push_back(info.artwork_sha256);
            }
        }
    }
    sqlite3_finalize(stmt);

    // Most music first, then alphabetical; J-Pop and Anime land near the top.
    std::sort(genres.begin(), genres.end(), [](const RemoteGenreInfo& a, const RemoteGenreInfo& b) {
        if (a.track_count != b.track_count) return a.track_count > b.track_count;
        return a.name < b.name;
    });
    const size_t start = static_cast<size_t>(offset);
    if (start >= genres.size()) return out;
    const size_t end = std::min(genres.size(), start + static_cast<size_t>(limit));
    out.reserve(end - start);
    for (size_t i = start; i < end; ++i) {
        genres[i].album_count = genres[i].albums.size();
        genres[i].albums.clear();
        out.push_back(std::move(genres[i]));
    }
    return out;
}

std::vector<RemoteTrackInfo> RemoteCatalogueManager::get_tracks_by_genre(
    const std::string& genre, int limit, int offset) const {
    std::vector<RemoteTrackInfo> out;
    if (genre.empty() || limit <= 0 || offset < 0) return out;
    CatalogueReader reader(active_snapshot());
    if (!reader.db()) return out;
    const std::string sql = std::string("SELECT ") + kTrackColumns +
                            " FROM tracks t WHERE TRIM(t.genre) = ? COLLATE NOCASE "
                            "ORDER BY t.artist COLLATE NOCASE, t.album COLLATE NOCASE, "
                            "t.disc_no, t.track_no, t.id LIMIT ? OFFSET ?;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(reader.db(), sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    sqlite3_bind_text(stmt, 1, genre.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 2, limit);
    sqlite3_bind_int(stmt, 3, offset);
    while (sqlite3_step(stmt) == SQLITE_ROW) out.push_back(row_to_track(stmt));
    sqlite3_finalize(stmt);
    return out;
}
}  // namespace lollypop
