/**
 * Lollypop C++ - Storage Manager - Genres (flat list, counts, DAG edges, hierarchy)
 * Split from storage/src/manager.cpp; see storage/include/manager.hpp.
 */

#include "manager.hpp"
#include "manager_internal.hpp"

namespace lollypop {

std::vector<std::string> StorageManager::get_all_genres() {
    std::vector<std::string> genres;
    const char* sql =
        "SELECT DISTINCT TRIM(genre) FROM tracks "
        "WHERE genre IS NOT NULL AND TRIM(genre) <> '' ORDER BY LOWER(genre);";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            genres.push_back(column_text(stmt, 0));
        }
        sqlite3_finalize(stmt);
    }
    return genres;
}

std::vector<std::pair<std::string, int>> StorageManager::get_genre_track_counts() {
    std::vector<std::pair<std::string, int>> counts;
    // Case/whitespace variants of one genre merge into a single picker entry.
    const char* sql =
        "SELECT TRIM(genre) AS g, COUNT(*) FROM tracks "
        "WHERE genre IS NOT NULL AND TRIM(genre) <> '' "
        "GROUP BY LOWER(TRIM(genre)) ORDER BY LOWER(g);";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            counts.emplace_back(column_text(stmt, 0),
                                static_cast<int>(sqlite3_column_int(stmt, 1)));
        }
        sqlite3_finalize(stmt);
    }
    return counts;
}

std::vector<std::string> StorageManager::get_genre_descendants(const std::string& genre) {
    std::vector<std::string> descendants;
    // Recursive, cycle-safe (UNION dedups) descendant walk (STO-2).
    const char* sql =
        "WITH RECURSIVE reach(node) AS ("
        " SELECT child FROM genre_edges WHERE parent = ?"
        " UNION"
        " SELECT e.child FROM genre_edges e JOIN reach r ON e.parent = r.node)"
        " SELECT node FROM reach;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, genre.c_str(), -1, SQLITE_TRANSIENT);
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            descendants.push_back(column_text(stmt, 0));
        }
        sqlite3_finalize(stmt);
    }
    return descendants;
}

bool StorageManager::add_genre_edge(const std::string& parent, const std::string& child) {
    if (parent == child) return false;
    // Reject edges that would close a cycle: child must not already reach
    // parent through existing edges (STO-2).
    {
        const char* cycle_sql =
            "WITH RECURSIVE reach(node) AS ("
            " SELECT child FROM genre_edges WHERE parent = ?"
            " UNION"
            " SELECT e.child FROM genre_edges e JOIN reach r ON e.parent = r.node)"
            " SELECT COUNT(*) FROM reach WHERE node = ?;";
        sqlite3_stmt* stmt;
        if (sqlite3_prepare_v2(impl_->db, cycle_sql, -1, &stmt, nullptr) != SQLITE_OK)
            return false;
        sqlite3_bind_text(stmt, 1, child.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, parent.c_str(), -1, SQLITE_TRANSIENT);
        bool reaches = false;
        if (sqlite3_step(stmt) == SQLITE_ROW)
            reaches = sqlite3_column_int(stmt, 0) > 0;
        sqlite3_finalize(stmt);
        if (reaches) return false;
    }
    const char* sql = "INSERT OR IGNORE INTO genre_edges (parent, child) VALUES (?, ?);";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, parent.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, child.c_str(), -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}

std::vector<Track> StorageManager::get_tracks_by_genre_hierarchy(const std::string& genre) {
    std::vector<std::string> genres = get_genre_descendants(genre);
    genres.push_back(genre);
    
    std::vector<Track> all_tracks;
    for (const auto& g : genres) {
        auto tracks = get_tracks_by_genre(g);
        all_tracks.insert(all_tracks.end(), tracks.begin(), tracks.end());
    }
    return all_tracks;
}

} // namespace lollypop
