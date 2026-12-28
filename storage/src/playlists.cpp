/**
 * Lollypop C++ - Storage Manager - Playlists (CRUD, smart playlists)
 * Split from storage/src/manager.cpp; see storage/include/manager.hpp.
 */

#include "manager.hpp"
#include "manager_internal.hpp"
#include <algorithm>
#include <cctype>
#include <sstream>

namespace lollypop {

std::vector<Track> StorageManager::get_smart_playlist_tracks(const std::string& playlist_id) {
    std::vector<Track> tracks;
    // Join playlist_tracks and ORDER BY playlist_tracks.position
    // NOTE: columns must be t.* here, not tracks.*: once the table is
    // aliased to `t`, the original name no longer resolves ("no such
    // column: tracks.id") and the prepare silently returned zero rows.
    std::string sql_str = std::string("SELECT ") + kTrackColumnsAliasedT +
        " FROM tracks t JOIN playlist_tracks pt ON t.id = pt.track_id "
        "WHERE pt.playlist_id = ? ORDER BY pt.position;";
    const char* sql = sql_str.c_str();
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, playlist_id.c_str(), -1, SQLITE_TRANSIENT);
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            tracks.push_back(row_to_track(stmt));
        }
        sqlite3_finalize(stmt);
    }
    return tracks;
}

std::vector<Playlist> StorageManager::get_all_playlists() {
    std::vector<Playlist> playlists;
    const char* sql = "SELECT id, name, date_created, date_modified FROM playlists ORDER BY name;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            Playlist pl;
            pl.id = column_text(stmt, 0);
            pl.name = column_text(stmt, 1);
            pl.date_created = sqlite3_column_int64(stmt, 2);
            pl.date_modified = sqlite3_column_int64(stmt, 3);
            playlists.push_back(std::move(pl));
        }
        sqlite3_finalize(stmt);
        // Fill track ids only after the outer statement is finalized:
        // nesting a query on the same connection mid-step fails (STO-2
        // suite prerequisite fix in PlaylistOperations).
        for (auto& pl : playlists) {
            pl.track_ids.clear();
            for (const auto& tr : get_smart_playlist_tracks(pl.id))
                pl.track_ids.push_back(tr.id);
        }
    }
    return playlists;
}

Playlist StorageManager::get_playlist(const std::string& playlist_id) {
    Playlist pl;
    const char* sql = "SELECT id, name, date_created, date_modified FROM playlists WHERE id = ?;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, playlist_id.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            pl.id = column_text(stmt, 0);
            pl.name = column_text(stmt, 1);
            pl.date_created = sqlite3_column_int64(stmt, 2);
            pl.date_modified = sqlite3_column_int64(stmt, 3);
        }
        sqlite3_finalize(stmt);
        const auto tracks = get_smart_playlist_tracks(pl.id);
        for (const auto& tr : tracks) pl.track_ids.push_back(tr.id);
    }
    return pl;
}

bool StorageManager::create_playlist(const std::string& name) {
    const char* sql = "INSERT INTO playlists (id, name, date_created, date_modified) VALUES (?, ?, ?, ?);";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    
    std::string id = lower_hex_randomblob(16);
    int64_t now = now_epoch_seconds();
    sqlite3_bind_text(stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, now);
    sqlite3_bind_int64(stmt, 4, now);
    
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}

bool StorageManager::rename_playlist(const std::string& playlist_id,
                                     const std::string& name) {
    if (name.empty()) return false;
    const char* sql =
        "UPDATE playlists SET name = ?, date_modified = ? WHERE id = ?;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    sqlite3_bind_text(stmt, 1, name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, now_epoch_seconds());
    sqlite3_bind_text(stmt, 3, playlist_id.c_str(), -1, SQLITE_TRANSIENT);
    const int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE && sqlite3_changes(impl_->db) > 0;
}

bool StorageManager::delete_playlist(const std::string& playlist_id) {
    const char* sql = "DELETE FROM playlists WHERE id = ?;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, playlist_id.c_str(), -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}

bool StorageManager::add_track_to_playlist(const std::string& playlist_id, const std::string& track_id) {
    const char* sql = "INSERT OR IGNORE INTO playlist_tracks (playlist_id, track_id, position) VALUES (?, ?, (SELECT COALESCE(MAX(position), -1) + 1 FROM playlist_tracks WHERE playlist_id = ?));";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, playlist_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, track_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, playlist_id.c_str(), -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}

bool StorageManager::remove_track_from_playlist(const std::string& playlist_id, const std::string& track_id) {
    const char* sql = "DELETE FROM playlist_tracks WHERE playlist_id = ? AND track_id = ?;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, playlist_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, track_id.c_str(), -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}

bool StorageManager::create_smart_playlist(const std::string& name, const std::string& criteria) {
    const char* sql = "INSERT INTO playlists (id, name, is_smart, smart_criteria, date_created, date_modified) VALUES (?, ?, 1, ?, ?, ?);";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    
    std::string id = lower_hex_randomblob(16);
    int64_t now = now_epoch_seconds();
    sqlite3_bind_text(stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, criteria.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 4, now);
    sqlite3_bind_int64(stmt, 5, now);
    
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}

bool StorageManager::update_smart_playlist(const std::string& playlist_id, const std::string& name, const std::string& criteria) {
    const char* sql = "UPDATE playlists SET name = ?, smart_criteria = ?, date_modified = ? WHERE id = ?;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    
    int64_t now = now_epoch_seconds();
    sqlite3_bind_text(stmt, 1, name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, criteria.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, now);
    sqlite3_bind_text(stmt, 4, playlist_id.c_str(), -1, SQLITE_TRANSIENT);
    
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}

bool StorageManager::rebuild_smart_playlists() {
    auto trim = [](std::string value) {
        const auto first = value.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) return std::string{};
        const auto last = value.find_last_not_of(" \t\r\n");
        return value.substr(first, last - first + 1);
    };
    auto lower = [](std::string value) {
        std::transform(value.begin(), value.end(), value.begin(),
                       [](unsigned char c) {
                           return static_cast<char>(std::tolower(c));
                       });
        return value;
    };

    struct Rule {
        std::string sql;
        std::string value;
        bool bind = true;
    };

    std::vector<std::pair<std::string, std::string>> smart_playlists;
    sqlite3_stmt* list_stmt = nullptr;
    if (sqlite3_prepare_v2(impl_->db,
                           "SELECT id, smart_criteria FROM playlists "
                           "WHERE is_smart = 1;",
                           -1, &list_stmt, nullptr) == SQLITE_OK) {
        while (sqlite3_step(list_stmt) == SQLITE_ROW) {
            smart_playlists.emplace_back(column_text(list_stmt, 0),
                                          column_text(list_stmt, 1));
        }
        sqlite3_finalize(list_stmt);
    }
    if (smart_playlists.empty()) return true;

    if (sqlite3_exec(impl_->db, "BEGIN TRANSACTION;", nullptr, nullptr,
                     nullptr) != SQLITE_OK) {
        return false;
    }

    bool success = true;
    for (const auto& [playlist_id, criteria] : smart_playlists) {
        std::vector<Rule> rules;
        int limit = 100000;

        std::stringstream criteria_stream(criteria);
        std::string item;
        while (std::getline(criteria_stream, item, ';')) {
            const auto equals = item.find('=');
            if (equals == std::string::npos) continue;
            const std::string key = lower(trim(item.substr(0, equals)));
            const std::string value = trim(item.substr(equals + 1));
            if (value.empty()) continue;

            if (key == "genre") {
                rules.push_back({"tracks.genre = ?", value, true});
            } else if (key == "artist") {
                rules.push_back({"tracks.artist = ?", value, true});
            } else if (key == "album") {
                rules.push_back({"tracks.album = ?", value, true});
            } else if (key == "title") {
                rules.push_back({"tracks.title LIKE ?", "%" + value + "%", true});
            } else if (key == "liked") {
                rules.push_back({lower(value) == "true" || value == "1"
                                     ? "tracks.liked = 1"
                                     : "tracks.liked = 0",
                                     {}, false});
            } else if (key == "min_year") {
                try {
                    rules.push_back({"tracks.year >= ?", value, true});
                } catch (...) {}
            } else if (key == "max_year") {
                rules.push_back({"tracks.year <= ?", value, true});
            } else if (key == "min_play_count") {
                rules.push_back({"tracks.play_count >= ?", value, true});
            } else if (key == "limit") {
                try {
                    limit = std::clamp(std::stoi(value), 1, 100000);
                } catch (...) {}
            }
        }

        {
            sqlite3_stmt* stmt = nullptr;
            if (sqlite3_prepare_v2(impl_->db,
                                   "DELETE FROM playlist_tracks WHERE playlist_id = ?;",
                                   -1, &stmt, nullptr) == SQLITE_OK) {
                sqlite3_bind_text(stmt, 1, playlist_id.c_str(), -1,
                                  SQLITE_TRANSIENT);
                if (sqlite3_step(stmt) != SQLITE_DONE) success = false;
                sqlite3_finalize(stmt);
            } else {
                success = false;
            }
        }
        if (!success) break;

        std::string select_sql = "SELECT t.id FROM tracks t";
        if (!rules.empty()) {
            select_sql += " WHERE ";
            for (size_t i = 0; i < rules.size(); ++i) {
                if (i > 0) select_sql += " AND ";
                select_sql += rules[i].sql;
            }
        }
        select_sql += " ORDER BY t.date_added DESC LIMIT " +
                      std::to_string(limit) + ";";

        std::vector<std::string> track_ids;
        sqlite3_stmt* select_stmt = nullptr;
        if (sqlite3_prepare_v2(impl_->db, select_sql.c_str(), -1, &select_stmt,
                               nullptr) == SQLITE_OK) {
            int bind_index = 1;
            for (const auto& rule : rules) {
                if (!rule.bind) continue;
                sqlite3_bind_text(select_stmt, bind_index++, rule.value.c_str(),
                                  -1, SQLITE_TRANSIENT);
            }
            while (sqlite3_step(select_stmt) == SQLITE_ROW) {
                track_ids.push_back(column_text(select_stmt, 0));
            }
            sqlite3_finalize(select_stmt);
        } else {
            success = false;
        }
        if (!success) break;

        for (size_t position = 0; position < track_ids.size(); ++position) {
            sqlite3_stmt* insert_stmt = nullptr;
            if (sqlite3_prepare_v2(
                    impl_->db,
                    "INSERT INTO playlist_tracks (playlist_id, track_id, position) "
                    "VALUES (?, ?, ?);",
                    -1, &insert_stmt, nullptr) != SQLITE_OK) {
                success = false;
                break;
            }
            sqlite3_bind_text(insert_stmt, 1, playlist_id.c_str(), -1,
                              SQLITE_TRANSIENT);
            sqlite3_bind_text(insert_stmt, 2, track_ids[position].c_str(), -1,
                              SQLITE_TRANSIENT);
            sqlite3_bind_int64(insert_stmt, 3,
                               static_cast<int64_t>(position));
            if (sqlite3_step(insert_stmt) != SQLITE_DONE) success = false;
            sqlite3_finalize(insert_stmt);
            if (!success) break;
        }
        if (!success) break;
    }

    sqlite3_exec(impl_->db, success ? "COMMIT;" : "ROLLBACK;", nullptr,
                 nullptr, nullptr);
    return success;
}

} // namespace lollypop
