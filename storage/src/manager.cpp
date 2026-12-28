/**
 * Lollypop C++ - Storage Manager Implementation
 * SQLite database for local music library persistence
 *
 * Referenced files (kept as comments so other models can follow the wiring):
 *   storage/include/manager.hpp
 *   backend/src/controller.cpp
 *   backend/src/library_manager.cpp
 *   backend/src/library_scanner.cpp
 *   frontend/src/ui/pages/AlbumDetailPage.cpp
 */

#include "manager.hpp"
#include "manager_internal.hpp"
#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <sqlite3.h>
#include <unordered_map>

namespace lollypop {

StorageManager::Impl::~Impl() {
    std::lock_guard<std::mutex> lock(ro_mutex);
    for (sqlite3* ro_db : read_only_connections) {
        if (ro_db) sqlite3_close(ro_db);
    }
    read_only_connections.clear();
    if (db) {
        sqlite3_close(db);
    }
}

StorageManager::StorageManager() : impl_(std::make_unique<Impl>()) {}

StorageManager::~StorageManager() {
    shutdown();
}

bool StorageManager::initialize(const std::string& db_path) {
    if (db_path.empty()) {
        const char* home = getenv("HOME");
        std::string base = home ? home : ".";
        impl_->db_path = base + "/.local/share/lollypop-cpp/library.db";
    } else {
        impl_->db_path = db_path;
    }

    if (impl_->db_path != ":memory:") {
        std::filesystem::path dir = std::filesystem::path(impl_->db_path).parent_path();
        std::filesystem::create_directories(dir);
    }

    int rc = sqlite3_open(impl_->db_path.c_str(), &impl_->db);
    if (rc != SQLITE_OK) {
        std::cerr << "Cannot open database: " << sqlite3_errmsg(impl_->db) << std::endl;
        return false;
    }

    sqlite3_exec(impl_->db, "PRAGMA foreign_keys = ON;", nullptr, nullptr, nullptr);
    sqlite3_exec(impl_->db, "PRAGMA journal_mode = WAL;", nullptr, nullptr, nullptr);

    sqlite3_stmt* version_stmt = nullptr;
    int current_version = 0;
    if (sqlite3_prepare_v2(impl_->db, "PRAGMA user_version;", -1,
                           &version_stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(version_stmt) == SQLITE_ROW) {
            current_version = sqlite3_column_int(version_stmt, 0);
        }
        sqlite3_finalize(version_stmt);
    }
    const bool schema_changed = current_version != impl_->schema_version;
    if (!migrate_schema(current_version, impl_->schema_version)) return false;
    if (!create_schema()) return false;
    if (!create_fts5_index()) return false;
    if (!create_triggers()) return false;

    // Rebuilding the FTS index is only needed after a schema change; doing it
    // on every launch makes startup scale with library size.
    if (schema_changed) {
        backfill_library_index(impl_->db);
    }

    return true;
}

void StorageManager::shutdown() {
    if (impl_->db) {
        sqlite3_close(impl_->db);
        impl_->db = nullptr;
    }
    std::lock_guard<std::mutex> lock(impl_->ro_mutex);
    for (sqlite3* ro_db : impl_->read_only_connections) {
        if (ro_db) sqlite3_close(ro_db);
    }
    impl_->read_only_connections.clear();
}

Track StorageManager::row_to_track(sqlite3_stmt* stmt) {
    Track track;
    track.id = column_text(stmt, 0);
    track.title = column_text(stmt, 1);
    track.artist = column_text(stmt, 2);
    track.album = column_text(stmt, 3);
    track.album_artist = column_text(stmt, 4);
    track.genre = column_text(stmt, 5);
    track.track_number = sqlite3_column_int(stmt, 6);
    track.disc_number = sqlite3_column_int(stmt, 7);
    track.year = sqlite3_column_int(stmt, 8);
    track.duration = sqlite3_column_double(stmt, 9);
    track.file_path = column_text(stmt, 10);
    track.artwork_path = column_text(stmt, 11);
    track.embedded_lyrics = column_text(stmt, 12);
    track.liked = sqlite3_column_int(stmt, 13) != 0;
    track.play_count = sqlite3_column_int64(stmt, 14);
    track.last_played = sqlite3_column_int64(stmt, 15);
    track.date_added = sqlite3_column_int64(stmt, 16);
    return track;
}

namespace {
StorageManager::TrackAssociation row_to_association(sqlite3_stmt* stmt) {
    StorageManager::TrackAssociation a;
    auto txt = [](sqlite3_stmt* s, int col) {
        const unsigned char* t = sqlite3_column_text(s, col);
        return t ? std::string(reinterpret_cast<const char*>(t)) : std::string{};
    };
    a.local_track_id = txt(stmt, 0);
    a.remote_track_id = txt(stmt, 1);
    a.remote_sha256 = txt(stmt, 2);
    a.match_method = txt(stmt, 3);
    a.confidence = sqlite3_column_double(stmt, 4);
    a.created_at = sqlite3_column_int64(stmt, 5);
    return a;
}
constexpr const char* kAssocColumns =
    "local_track_id, remote_track_id, remote_sha256, match_method, confidence, created_at";
}  // namespace

bool StorageManager::upsert_track_association(const TrackAssociation& assoc) {
    if (!impl_->db || assoc.local_track_id.empty() || assoc.remote_track_id.empty())
        return false;
    const char* sql =
        "INSERT OR REPLACE INTO track_associations "
        "(local_track_id, remote_track_id, remote_sha256, match_method, confidence, created_at) "
        "VALUES (?, ?, ?, ?, ?, ?);";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, assoc.local_track_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, assoc.remote_track_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, assoc.remote_sha256.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, assoc.match_method.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_double(stmt, 5, assoc.confidence);
    sqlite3_bind_int64(stmt, 6, assoc.created_at != 0 ? assoc.created_at
                                                     : static_cast<sqlite3_int64>(std::time(nullptr)));
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}

std::optional<StorageManager::TrackAssociation>
StorageManager::get_association_for_local(const std::string& local_track_id) const {
    if (!impl_->db) return std::nullopt;
    std::string sql = std::string("SELECT ") + kAssocColumns +
                      " FROM track_associations WHERE local_track_id = ? LIMIT 1;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK)
        return std::nullopt;
    sqlite3_bind_text(stmt, 1, local_track_id.c_str(), -1, SQLITE_TRANSIENT);
    std::optional<TrackAssociation> result;
    if (sqlite3_step(stmt) == SQLITE_ROW) result = row_to_association(stmt);
    sqlite3_finalize(stmt);
    return result;
}

std::optional<StorageManager::TrackAssociation>
StorageManager::get_association_for_remote(const std::string& remote_track_id) const {
    if (!impl_->db) return std::nullopt;
    std::string sql = std::string("SELECT ") + kAssocColumns +
                      " FROM track_associations WHERE remote_track_id = ? LIMIT 1;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK)
        return std::nullopt;
    sqlite3_bind_text(stmt, 1, remote_track_id.c_str(), -1, SQLITE_TRANSIENT);
    std::optional<TrackAssociation> result;
    if (sqlite3_step(stmt) == SQLITE_ROW) result = row_to_association(stmt);
    sqlite3_finalize(stmt);
    return result;
}

std::vector<StorageManager::TrackAssociation>
StorageManager::get_associations_for_sha256(const std::string& sha256) const {
    std::vector<TrackAssociation> out;
    if (!impl_->db) return out;
    std::string sql = std::string("SELECT ") + kAssocColumns +
                      " FROM track_associations WHERE remote_sha256 = ?;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    sqlite3_bind_text(stmt, 1, sha256.c_str(), -1, SQLITE_TRANSIENT);
    while (sqlite3_step(stmt) == SQLITE_ROW) out.push_back(row_to_association(stmt));
    sqlite3_finalize(stmt);
    return out;
}

bool StorageManager::delete_track_association(const std::string& local_track_id,
                                              const std::string& remote_track_id) {
    if (!impl_->db) return false;
    const char* sql = "DELETE FROM track_associations WHERE local_track_id = ? AND remote_track_id = ?;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, local_track_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, remote_track_id.c_str(), -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}

sqlite3* StorageManager::open_read_only() {
    sqlite3* ro_db = nullptr;
    int rc = sqlite3_open_v2(impl_->db_path.c_str(), &ro_db,
                             SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr);
    if (rc != SQLITE_OK) {
        if (ro_db) sqlite3_close(ro_db);
        return nullptr;
    }
    sqlite3_exec(ro_db, "PRAGMA query_only = ON;", nullptr, nullptr, nullptr);
    std::lock_guard<std::mutex> lock(impl_->ro_mutex);
    impl_->read_only_connections.push_back(ro_db);
    return ro_db;
}

void StorageManager::close_read_only(sqlite3* ro_db) {
    if (!ro_db) return;
    std::lock_guard<std::mutex> lock(impl_->ro_mutex);
    auto it = std::find(impl_->read_only_connections.begin(), impl_->read_only_connections.end(), ro_db);
    if (it != impl_->read_only_connections.end()) {
        impl_->read_only_connections.erase(it);
        sqlite3_close(ro_db);
    }
}

StorageManager::ReadOnlyConnection StorageManager::open_read_only_connection() {
    return ReadOnlyConnection(this, open_read_only());
}

bool StorageManager::set_lyrics(const std::string& track_id, const std::string& text, bool synced, const std::string& source) {
    // Empty text is an explicit clear, not a cacheable entry: remove any row
    // so a later lookup misses instead of treating "" as permanent lyrics.
    if (text.empty()) return delete_lyrics(track_id);
    // Remote tracks have no local tracks(id) row, so they use a separate
    // table without the local-track foreign key.
    const bool is_remote = track_id.rfind("remote:", 0) == 0;
    const char* sql = is_remote
        ? "INSERT OR REPLACE INTO remote_lyrics (track_id, text, synced, source) VALUES (?, ?, ?, ?);"
        : "INSERT OR REPLACE INTO lyrics (track_id, text, synced, source) VALUES (?, ?, ?, ?);";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, track_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, text.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 3, synced ? 1 : 0);
    sqlite3_bind_text(stmt, 4, source.c_str(), -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}

std::optional<Lyrics> StorageManager::get_lyrics(const std::string& track_id) const {
    const bool is_remote = track_id.rfind("remote:", 0) == 0;
    const char* sql = is_remote
        ? "SELECT track_id, text, synced, source FROM remote_lyrics WHERE track_id = ?;"
        : "SELECT track_id, text, synced, source FROM lyrics WHERE track_id = ?;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) return std::nullopt;
    sqlite3_bind_text(stmt, 1, track_id.c_str(), -1, SQLITE_TRANSIENT);
    std::optional<Lyrics> result;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        Lyrics lyrics;
        lyrics.track_id = column_text(stmt, 0);
        lyrics.text = column_text(stmt, 1);
        lyrics.synced = sqlite3_column_int(stmt, 2) != 0;
        lyrics.source = column_text(stmt, 3);
        result = lyrics;
    }
    sqlite3_finalize(stmt);
    return result;
}

bool StorageManager::delete_lyrics(const std::string& track_id) {
    const bool is_remote = track_id.rfind("remote:", 0) == 0;
    const char* sql = is_remote
        ? "DELETE FROM remote_lyrics WHERE track_id = ?;"
        : "DELETE FROM lyrics WHERE track_id = ?;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, track_id.c_str(), -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}

// --- Missing methods for BackendController compatibility ---

bool StorageManager::add_track(const Track& track) {
    return insert_track(track);
}

// Declared in manager.hpp but previously unimplemented, which kept
// tests/test_storage.cpp disabled; implementing it lets the storage
// suite (incl. STO-2 genre-DAG tests) register in CTest.
bool StorageManager::update_track(const Track& track) {
    if (track.id.empty() || get_track(track.id).id.empty()) return false;
    return insert_track(track);
}

bool StorageManager::begin_transaction() {
    return sqlite3_exec(impl_->db, "BEGIN TRANSACTION;", nullptr, nullptr, nullptr) == SQLITE_OK;
}

bool StorageManager::commit_transaction() {
    return sqlite3_exec(impl_->db, "COMMIT;", nullptr, nullptr, nullptr) == SQLITE_OK;
}

bool StorageManager::rollback_transaction() {
    return sqlite3_exec(impl_->db, "ROLLBACK;", nullptr, nullptr, nullptr) == SQLITE_OK;
}

// Helper for generating random IDs
std::string StorageManager::lower_hex_randomblob(int bytes) {
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, "SELECT lower(hex(randomblob(?)))", -1, &stmt, nullptr) != SQLITE_OK) return "";
    sqlite3_bind_int(stmt, 1, bytes);
    std::string result;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        result = column_text(stmt, 0);
    }
    sqlite3_finalize(stmt);
    return result;
}

} // namespace lollypop
