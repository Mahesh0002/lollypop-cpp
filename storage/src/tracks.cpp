/**
 * Lollypop C++ - Storage Manager - Tracks (CRUD, likes, recents, queries, prune)
 * Split from storage/src/manager.cpp; see storage/include/manager.hpp.
 */

#include "manager.hpp"
#include "manager_internal.hpp"
#include <algorithm>
#include <iostream>
#include <unordered_map>

namespace lollypop {

bool StorageManager::insert_track(const Track& track) {
    const char* sql = R"(
        INSERT INTO tracks (id, title, artist, album, album_artist, genre,
                            track_number, disc_number, year, duration,
                            file_path, artwork_path, embedded_lyrics, liked, play_count,
                            last_played, date_added)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
        ON CONFLICT(file_path) DO UPDATE SET
            title=excluded.title,
            artist=excluded.artist,
            album=excluded.album,
            album_artist=excluded.album_artist,
            genre=excluded.genre,
            track_number=excluded.track_number,
            disc_number=excluded.disc_number,
            year=excluded.year,
            duration=excluded.duration,
            artwork_path=excluded.artwork_path,
            embedded_lyrics=excluded.embedded_lyrics
        -- Do NOT update: id, liked, play_count, last_played, date_added
        ;
    )";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;

    sqlite3_bind_text(stmt, 1, track.id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, track.title.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, track.artist.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, track.album.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, track.album_artist.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 6, track.genre.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 7, track.track_number);
    sqlite3_bind_int(stmt, 8, track.disc_number);
    sqlite3_bind_int(stmt, 9, track.year);
    sqlite3_bind_double(stmt, 10, track.duration);
    sqlite3_bind_text(stmt, 11, track.file_path.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 12, track.artwork_path.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 13, track.embedded_lyrics.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 14, track.liked ? 1 : 0);
    sqlite3_bind_int64(stmt, 15, track.play_count);
    sqlite3_bind_int64(stmt, 16, track.last_played);
    sqlite3_bind_int64(stmt, 17, track.date_added);

    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc == SQLITE_DONE) {
        ensure_album_artist_relationships(track);
    }
    return rc == SQLITE_DONE;
}

bool StorageManager::insert_tracks_batch(const std::vector<Track>& tracks) {
    if (tracks.empty()) return true;

    const char* sql = R"(
        INSERT INTO tracks (id, title, artist, album, album_artist, genre,
                            track_number, disc_number, year, duration,
                            file_path, artwork_path, embedded_lyrics, liked, play_count,
                            last_played, date_added)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
        ON CONFLICT(file_path) DO UPDATE SET
            title=excluded.title,
            artist=excluded.artist,
            album=excluded.album,
            album_artist=excluded.album_artist,
            genre=excluded.genre,
            track_number=excluded.track_number,
            disc_number=excluded.disc_number,
            year=excluded.year,
            duration=excluded.duration,
            artwork_path=excluded.artwork_path,
            embedded_lyrics=excluded.embedded_lyrics
        -- Do NOT update: id, liked, play_count, last_played, date_added
        ;
    )";

    sqlite3_exec(impl_->db, "BEGIN TRANSACTION;", nullptr, nullptr, nullptr);

    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        sqlite3_exec(impl_->db, "ROLLBACK;", nullptr, nullptr, nullptr);
        return false;
    }

    bool success = true;
    for (const auto& track : tracks) {
        sqlite3_reset(stmt);
        sqlite3_clear_bindings(stmt);

        sqlite3_bind_text(stmt, 1, track.id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, track.title.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 3, track.artist.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 4, track.album.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 5, track.album_artist.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 6, track.genre.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt, 7, track.track_number);
        sqlite3_bind_int(stmt, 8, track.disc_number);
        sqlite3_bind_int(stmt, 9, track.year);
        sqlite3_bind_double(stmt, 10, track.duration);
        sqlite3_bind_text(stmt, 11, track.file_path.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 12, track.artwork_path.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 13, track.embedded_lyrics.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt, 14, track.liked ? 1 : 0);
        sqlite3_bind_int64(stmt, 15, track.play_count);
        sqlite3_bind_int64(stmt, 16, track.last_played);
        sqlite3_bind_int64(stmt, 17, track.date_added);

        if (sqlite3_step(stmt) != SQLITE_DONE) {
            success = false;
            break;
        }
    }

    sqlite3_finalize(stmt);
    sqlite3_exec(impl_->db, success ? "COMMIT;" : "ROLLBACK;", nullptr, nullptr, nullptr);
    if (success) {
        for (const auto& track : tracks) {
            ensure_album_artist_relationships(track);
        }
    }
    return success;
}

bool StorageManager::delete_track(const std::string& track_id) {
    const char* sql = "DELETE FROM tracks WHERE id = ?;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, track_id.c_str(), -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}

std::vector<Track> StorageManager::get_all_tracks() {
    std::vector<Track> tracks;
    std::string sql_str = std::string("SELECT ") + kTrackColumnsQualified + " FROM tracks ORDER BY date_added DESC;";
    const char* sql = sql_str.c_str();
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            tracks.push_back(row_to_track(stmt));
        }
        sqlite3_finalize(stmt);
    }
    return tracks;
}

std::vector<Track> StorageManager::get_liked_tracks() {
    std::vector<Track> tracks;
    std::string sql_str = std::string("SELECT ") + kTrackColumnsQualified + " FROM tracks WHERE liked = 1 ORDER BY date_added DESC;";
    const char* sql = sql_str.c_str();
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            tracks.push_back(row_to_track(stmt));
        }
        sqlite3_finalize(stmt);
    }
    return tracks;
}

std::vector<Track> StorageManager::get_recently_added(int limit) {
    std::vector<Track> tracks;
    std::string sql_str = std::string("SELECT ") + kTrackColumnsQualified + " FROM tracks ORDER BY date_added DESC LIMIT ?;";
    const char* sql = sql_str.c_str();
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_int(stmt, 1, limit);
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            tracks.push_back(row_to_track(stmt));
        }
        sqlite3_finalize(stmt);
    }
    return tracks;
}

std::vector<Track> StorageManager::get_recently_played(int limit) {
    std::vector<Track> tracks;
    std::string sql_str = std::string("SELECT ") + kTrackColumnsQualified + " FROM tracks WHERE last_played > 0 ORDER BY last_played DESC LIMIT ?;";
    const char* sql = sql_str.c_str();
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_int(stmt, 1, limit);
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            tracks.push_back(row_to_track(stmt));
        }
        sqlite3_finalize(stmt);
    }
    return tracks;
}

Track StorageManager::get_track(const std::string& track_id) {
    Track track;
    std::string sql_str = std::string("SELECT ") + kTrackColumnsQualified + " FROM tracks WHERE id = ?;";
    const char* sql = sql_str.c_str();
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, track_id.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            track = row_to_track(stmt);
        }
        sqlite3_finalize(stmt);
    }
    return track;
}

Track StorageManager::get_track_by_path(const std::string& file_path) {
    Track track;
    std::string sql_str = std::string("SELECT ") + kTrackColumnsQualified + " FROM tracks WHERE file_path = ?;";
    const char* sql = sql_str.c_str();
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, file_path.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            track = row_to_track(stmt);
        }
        sqlite3_finalize(stmt);
    }
    return track;
}

std::vector<Track> StorageManager::get_tracks_by_artist(const std::string& artist_name) {
    std::vector<Track> tracks;
    std::string sql_str = std::string("SELECT ") + kTrackColumnsQualified + " FROM tracks WHERE artist = ? OR album_artist = ? ORDER BY album, track_number;";
    const char* sql = sql_str.c_str();
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, artist_name.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, artist_name.c_str(), -1, SQLITE_TRANSIENT);
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            tracks.push_back(row_to_track(stmt));
        }
        sqlite3_finalize(stmt);
    }
    return tracks;
}

std::vector<Track> StorageManager::get_tracks_by_genre(const std::string& genre) {
    std::vector<Track> tracks;
    std::string sql_str = std::string("SELECT ") + kTrackColumnsQualified +
        " FROM tracks WHERE LOWER(TRIM(tracks.genre)) = LOWER(TRIM(?)) "
        "ORDER BY tracks.artist, tracks.album, tracks.track_number;";
    const char* sql = sql_str.c_str();
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, genre.c_str(), -1, SQLITE_TRANSIENT);
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            tracks.push_back(row_to_track(stmt));
        }
        sqlite3_finalize(stmt);
    }
    return tracks;
}

std::vector<Track> StorageManager::get_tracks_by_ids(const std::vector<std::string>& track_ids) {
    std::vector<Track> tracks;
    if (track_ids.empty()) return tracks;

    // Stay well below the smallest historical SQLite bind limit (999). The
    // effective limit is queried at runtime so unusual builds are safe too.
    const int variable_limit = sqlite3_limit(impl_->db, SQLITE_LIMIT_VARIABLE_NUMBER, -1);
    const size_t chunk_size = static_cast<size_t>(
        std::max(1, std::min(variable_limit, 500)));

    // Query in chunks, then reassemble in input order. Duplicate and missing
    // IDs behave exactly as before: duplicates repeat, missing IDs are skipped.
    std::unordered_map<std::string, Track> by_id;
    for (size_t offset = 0; offset < track_ids.size(); offset += chunk_size) {
        const size_t end = std::min(offset + chunk_size, track_ids.size());

        std::string sql = "WITH input_ids(id, ord) AS (VALUES ";
        for (size_t i = offset; i < end; ++i) {
            if (i > offset) sql += ", ";
            sql += "(?, " + std::to_string(i - offset) + ")";
        }
        // kTrackColumnsQualified prefixes columns with `tracks`, so do not
        // alias the table here.
        sql += ") SELECT " + std::string(kTrackColumnsQualified) +
               " FROM tracks JOIN input_ids i ON tracks.id = i.id ORDER BY i.ord;";

        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(impl_->db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
            std::cerr << "StorageManager: get_tracks_by_ids() prepare failed for "
                      << (end - offset) << " ids: "
                      << sqlite3_errmsg(impl_->db) << std::endl;
            continue;
        }

        int rc = SQLITE_OK;
        for (size_t i = offset; i < end && rc == SQLITE_OK; ++i) {
            rc = sqlite3_bind_text(stmt, static_cast<int>(i - offset + 1),
                                   track_ids[i].c_str(), -1, SQLITE_TRANSIENT);
        }
        if (rc != SQLITE_OK) {
            std::cerr << "StorageManager: get_tracks_by_ids() bind failed: "
                      << sqlite3_errmsg(impl_->db) << std::endl;
        } else {
            while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
                Track track = row_to_track(stmt);
                const std::string id = track.id;
                by_id[id] = std::move(track);
            }
            if (rc != SQLITE_DONE) {
                std::cerr << "StorageManager: get_tracks_by_ids() step failed: "
                          << sqlite3_errmsg(impl_->db) << std::endl;
            }
        }
        sqlite3_finalize(stmt);
    }

    tracks.reserve(track_ids.size());
    for (const auto& id : track_ids) {
        auto it = by_id.find(id);
        if (it != by_id.end()) tracks.push_back(it->second);
    }
    return tracks;
}

bool StorageManager::toggle_like(const std::string& track_id) {
    const char* sql = "UPDATE tracks SET liked = NOT liked WHERE id = ?;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, track_id.c_str(), -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}

bool StorageManager::is_track_liked(const std::string& track_id) {
    const char* sql = "SELECT liked FROM tracks WHERE id = ?;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, track_id.c_str(), -1, SQLITE_TRANSIENT);
    bool liked = false;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        liked = sqlite3_column_int(stmt, 0) != 0;
    }
    sqlite3_finalize(stmt);
    return liked;
}

std::vector<std::string> StorageManager::prune_orphaned_entities() {
    // Delete junction/child rows referencing missing tracks/albums/artists/
    // playlists (e.g. left behind by deletions while FK enforcement was off).
    // Returns "<table>:<key>" for each removed row. (STO-4)
    std::vector<std::string> pruned;
    if (!impl_->db) return pruned;
    struct PruneRule { const char* label; const char* select_sql; const char* delete_sql; };
    const PruneRule rules[] = {
        {"lyrics",
         "SELECT track_id FROM lyrics WHERE track_id NOT IN (SELECT id FROM tracks);",
         "DELETE FROM lyrics WHERE track_id NOT IN (SELECT id FROM tracks);"},
        {"track_genres",
         "SELECT track_id FROM track_genres WHERE track_id NOT IN (SELECT id FROM tracks);",
         "DELETE FROM track_genres WHERE track_id NOT IN (SELECT id FROM tracks);"},
        {"playlist_tracks",
         "SELECT playlist_id || ':' || track_id FROM playlist_tracks"
         " WHERE track_id NOT IN (SELECT id FROM tracks)"
         " OR playlist_id NOT IN (SELECT id FROM playlists);",
         "DELETE FROM playlist_tracks"
         " WHERE track_id NOT IN (SELECT id FROM tracks)"
         " OR playlist_id NOT IN (SELECT id FROM playlists);"},
        {"album_tracks",
         "SELECT album_id || ':' || track_id FROM album_tracks"
         " WHERE track_id NOT IN (SELECT id FROM tracks)"
         " OR album_id NOT IN (SELECT id FROM albums);",
         "DELETE FROM album_tracks"
         " WHERE track_id NOT IN (SELECT id FROM tracks)"
         " OR album_id NOT IN (SELECT id FROM albums);"},
        {"artist_albums",
         "SELECT artist_id || ':' || album_id FROM artist_albums"
         " WHERE artist_id NOT IN (SELECT id FROM artists)"
         " OR album_id NOT IN (SELECT id FROM albums);",
         "DELETE FROM artist_albums"
         " WHERE artist_id NOT IN (SELECT id FROM artists)"
         " OR album_id NOT IN (SELECT id FROM albums);"},
        // STO-4 (remaining): drop album/artist rows orphaned by the link
        // cleanup above. Albums first: deleting an album cascades its
        // artist_albums rows, which may leave its artist unreferenced.
        // An artist survives while any artist_albums row or any track
        // (artist or album_artist, matched by name) still references it.
        {"albums",
         "SELECT id FROM albums"
         " WHERE NOT EXISTS (SELECT 1 FROM album_tracks at"
         " WHERE at.album_id = albums.id);",
         "DELETE FROM albums"
         " WHERE NOT EXISTS (SELECT 1 FROM album_tracks at"
         " WHERE at.album_id = albums.id);"},
        {"artists",
         "SELECT id FROM artists a"
         " WHERE NOT EXISTS (SELECT 1 FROM artist_albums aa"
         " WHERE aa.artist_id = a.id)"
         " AND NOT EXISTS (SELECT 1 FROM tracks t"
         " WHERE t.artist = a.name OR t.album_artist = a.name);",
         "DELETE FROM artists"
         " WHERE NOT EXISTS (SELECT 1 FROM artist_albums aa"
         " WHERE aa.artist_id = artists.id)"
         " AND NOT EXISTS (SELECT 1 FROM tracks t"
         " WHERE t.artist = artists.name OR t.album_artist = artists.name);"},
    };
    sqlite3_exec(impl_->db, "BEGIN;", nullptr, nullptr, nullptr);
    for (const auto& rule : rules) {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(impl_->db, rule.select_sql, -1, &stmt, nullptr) == SQLITE_OK) {
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                pruned.push_back(std::string(rule.label) + ":" + column_text(stmt, 0));
            }
            sqlite3_finalize(stmt);
        }
        char* error = nullptr;
        if (sqlite3_exec(impl_->db, rule.delete_sql, nullptr, nullptr, &error) != SQLITE_OK) {
            std::cerr << "prune_orphaned_entities: " << rule.label << " failed: "
                      << (error ? error : "unknown") << std::endl;
            sqlite3_free(error);
        }
    }
    sqlite3_exec(impl_->db, "COMMIT;", nullptr, nullptr, nullptr);
    return pruned;
}

bool StorageManager::delete_tracks_under_path(const std::string& directory_path) {
    // Normalize path: ensure it ends with a separator
    std::string normalized = directory_path;
    if (!normalized.empty() && normalized.back() != '/') {
        normalized += '/';
    }
    
    // Escape special LIKE characters (% and _)
    std::string pattern;
    pattern.reserve(normalized.size() + 2);
    for (char c : normalized) {
        if (c == '%' || c == '_' || c == '\\') {
            pattern += '\\';
        }
        pattern += c;
    }
    pattern += '%';

    const char* sql = "DELETE FROM tracks WHERE file_path LIKE ? ESCAPE '\\';";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, pattern.c_str(), -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}

bool StorageManager::delete_track_by_path(const std::string& file_path) {
    const char* sql = "DELETE FROM tracks WHERE file_path = ?;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, file_path.c_str(), -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}

std::vector<Track> StorageManager::search_tracks(const std::string& query) {
    return search_tracks_fts(query);
}

void StorageManager::update_play_count(const std::string& track_id) {
    const char* sql = "UPDATE tracks SET play_count = play_count + 1 WHERE id = ?;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) return;
    sqlite3_bind_text(stmt, 1, track_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
}

void StorageManager::update_last_played(const std::string& track_id) {
    const char* sql = "UPDATE tracks SET last_played = ? WHERE id = ?;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) return;
    int64_t now = now_epoch_seconds();
    sqlite3_bind_int64(stmt, 1, now);
    sqlite3_bind_text(stmt, 2, track_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
}

std::vector<Track> StorageManager::get_recently_played_page(int limit, int offset) {
    std::vector<Track> tracks;
    if (limit <= 0 || offset < 0) return tracks;
    const std::string sql = std::string("SELECT ") + kTrackColumnsQualified +
        " FROM tracks WHERE last_played > 0 ORDER BY last_played DESC, id LIMIT ? OFFSET ?;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(impl_->db, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_int(stmt, 1, limit);
        sqlite3_bind_int(stmt, 2, offset);
        while (sqlite3_step(stmt) == SQLITE_ROW) tracks.push_back(row_to_track(stmt));
        sqlite3_finalize(stmt);
    }
    return tracks;
}

} // namespace lollypop
