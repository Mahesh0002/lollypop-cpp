/**
 * Lollypop C++ - Storage Manager - Listening history, preferences, stats
 * Split from storage/src/manager.cpp; see storage/include/manager.hpp.
 */

#include "manager.hpp"
#include "manager_internal.hpp"
#include <algorithm>

namespace lollypop {

int StorageManager::get_track_count() const {
    return count_table_rows(impl_->db, "SELECT COUNT(*) FROM tracks;");
}

int StorageManager::get_album_count() const {
    return count_table_rows(impl_->db, "SELECT COUNT(*) FROM albums;");
}

int StorageManager::get_artist_count() const {
    return count_table_rows(impl_->db, "SELECT COUNT(*) FROM artists;");
}


bool StorageManager::set_preference(const std::string& key, const std::string& value) {
    const char* sql = "INSERT OR REPLACE INTO preferences (key, value) VALUES (?, ?);";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, key.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, value.c_str(), -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}

std::optional<std::string> StorageManager::get_preference(const std::string& key) const {
    const char* sql = "SELECT value FROM preferences WHERE key = ?;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) return std::nullopt;
    sqlite3_bind_text(stmt, 1, key.c_str(), -1, SQLITE_TRANSIENT);
    std::optional<std::string> result;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        // An existing row with "" is a stored empty value, distinct from a
        // missing key (nullopt above). (STO-6; unrelated to set_lyrics("")
        // which deletes the lyrics row.)
        result = column_text(stmt, 0);
    }
    sqlite3_finalize(stmt);
    return result;
}

bool StorageManager::add_library_root(const std::string& path) {
    if (path.empty()) return false;
    // Store library root in preferences
    std::string key = "library_root_" + path;
    return set_preference(key, path);
}

bool StorageManager::remove_library_root(const std::string& path) {
    std::string key = "library_root_" + path;
    const char* sql = "DELETE FROM preferences WHERE key = ?;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, key.c_str(), -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}

bool StorageManager::is_library_root(const std::string& path) const {
    std::string key = "library_root_" + path;
    const char* sql = "SELECT 1 FROM preferences WHERE key = ?;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, key.c_str(), -1, SQLITE_TRANSIENT);
    bool exists = (sqlite3_step(stmt) == SQLITE_ROW);
    sqlite3_finalize(stmt);
    return exists;
}

std::vector<std::string> StorageManager::get_library_roots() const {
    std::vector<std::string> roots;
    // First, try to get stored library roots from preferences
    const char* sql = "SELECT value FROM preferences WHERE key LIKE 'library_root_%' ORDER BY key;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            std::string path = column_text(stmt, 0);
            if (!path.empty() &&
                std::find(roots.begin(), roots.end(), path) == roots.end()) {
                roots.push_back(path);
            }
        }
        sqlite3_finalize(stmt);
    }

    // Fallback: derive from tracks if no stored roots
    if (roots.empty()) {
        const char* fallback_sql = "SELECT DISTINCT file_path FROM tracks;";
        if (sqlite3_prepare_v2(impl_->db, fallback_sql, -1, &stmt, nullptr) == SQLITE_OK) {
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                std::string path = column_text(stmt, 0);
                auto pos = path.find_last_of('/');
                if (pos != std::string::npos) {
                    path = path.substr(0, pos);
                }
                if (!path.empty() &&
                    std::find(roots.begin(), roots.end(), path) == roots.end()) {
                    roots.push_back(path);
                }
            }
            sqlite3_finalize(stmt);
        }
    }
    return roots;
}

bool StorageManager::record_listening_history(
    const ListeningHistoryEntry& entry) {
    const char* sql = R"(
        INSERT INTO listening_history
            (track_id, entry_id, source, started_at, played_ms, completed,
             position_seconds)
        VALUES (?, ?, ?, ?, ?, ?, ?);)";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_text(stmt, 1, entry.track_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, entry.entry_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, entry.source.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 4, entry.started_at);
    sqlite3_bind_int64(stmt, 5, entry.played_ms);
    sqlite3_bind_int(stmt, 6, entry.completed ? 1 : 0);
    sqlite3_bind_double(stmt, 7, entry.position_seconds);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}

std::vector<StorageManager::ListeningHistoryEntry>
StorageManager::get_recent_listening_history(int limit) const {
    std::vector<ListeningHistoryEntry> out;
    if (limit <= 0) return out;
    const char* sql = R"(
        SELECT id, track_id, entry_id, source, started_at, played_ms,
               completed, position_seconds
        FROM listening_history
        ORDER BY started_at DESC, id DESC
        LIMIT ?;)";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    sqlite3_bind_int(stmt, 1, limit);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        ListeningHistoryEntry e;
        e.id = sqlite3_column_int64(stmt, 0);
        e.track_id =
            reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        e.entry_id =
            reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
        e.source =
            reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
        e.started_at = sqlite3_column_int64(stmt, 4);
        e.played_ms = sqlite3_column_int64(stmt, 5);
        e.completed = sqlite3_column_int(stmt, 6) != 0;
        e.position_seconds = sqlite3_column_double(stmt, 7);
        out.push_back(std::move(e));
    }
    sqlite3_finalize(stmt);
    return out;
}

std::vector<std::string>
StorageManager::get_recently_played_remote_track_ids(int limit,
                                                     int offset) const {
    std::vector<std::string> ids;
    if (limit <= 0 || offset < 0) return ids;
    const char* sql = R"(
        SELECT track_id, MAX(started_at) AS last_at
        FROM listening_history
        WHERE track_id LIKE 'remote:%'
        GROUP BY track_id
        ORDER BY last_at DESC, track_id
        LIMIT ? OFFSET ?;)";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return ids;
    sqlite3_bind_int(stmt, 1, limit);
    sqlite3_bind_int(stmt, 2, offset);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const unsigned char* text = sqlite3_column_text(stmt, 0);
        if (text) ids.emplace_back(reinterpret_cast<const char*>(text));
    }
    sqlite3_finalize(stmt);
    return ids;
}

std::unordered_map<std::string, int> StorageManager::get_remote_play_counts() const {
    std::unordered_map<std::string, int> out;
    const char* sql = R"(
        SELECT track_id, COUNT(*)
        FROM listening_history
        WHERE track_id LIKE 'remote:%'
        GROUP BY track_id;)";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const unsigned char* text = sqlite3_column_text(stmt, 0);
        if (text)
            out.emplace(reinterpret_cast<const char*>(text),
                        sqlite3_column_int(stmt, 1));
    }
    sqlite3_finalize(stmt);
    return out;
}

} // namespace lollypop
