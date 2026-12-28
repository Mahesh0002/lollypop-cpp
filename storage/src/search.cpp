/**
 * Lollypop C++ - Storage Manager - FTS5 search and keyset pagination
 * Split from storage/src/manager.cpp; see storage/include/manager.hpp.
 */

#include "manager.hpp"
#include "manager_internal.hpp"
#include <iostream>
#include <unordered_map>

namespace lollypop {

std::vector<Track> StorageManager::search_tracks_fts(const std::string& query) {
    std::vector<Track> tracks;
    std::string fts_query = build_fts_query(query);
    if (fts_query.empty()) return tracks;

    // Join FTS table explicitly: tracks.rowid = tracks_fts.rowid
    // Use alias for MATCH and bm25() to avoid "no such column" error
    std::string sql_str = std::string("SELECT ") + kTrackColumnsQualified +
        " FROM tracks JOIN tracks_fts ON tracks.rowid = tracks_fts.rowid "
        "WHERE tracks_fts MATCH ? ORDER BY bm25(tracks_fts);";
    const char* sql = sql_str.c_str();
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, fts_query.c_str(), -1, SQLITE_TRANSIENT);
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            tracks.push_back(row_to_track(stmt));
        }
        sqlite3_finalize(stmt);
    }
    return tracks;
}

std::vector<Track> StorageManager::get_tracks_paginated(int limit,
                                                         const std::string& sort_key,
                                                         const std::string& last_sort_value,
                                                         const std::string& last_id,
                                                         const std::string& genre_filter) {
    static const std::unordered_map<std::string, std::string> valid_sort_keys = {
        {"date_added", "date_added"},
        {"title", "title"},
        {"artist", "artist"},
        {"album", "album"},
        {"duration", "duration"},
        {"play_count", "play_count"},
        {"last_played", "last_played"},
        {"year", "year"},
        {"track_number", "track_number"},
        {"genre", "genre"},
        {"liked", "liked"},
    };

    auto it = valid_sort_keys.find(sort_key);
    if (it == valid_sort_keys.end()) {
        it = valid_sort_keys.find("date_added");
    }
    const std::string sort_column = it->second;
    const bool is_numeric =
        (sort_column == "date_added" || sort_column == "duration" ||
         sort_column == "play_count" || sort_column == "last_played" ||
         sort_column == "year" || sort_column == "track_number" ||
         sort_column == "liked");
    const std::string column = "tracks." + sort_column;

    std::vector<Track> tracks;
    // limit == 0 returns nothing; a negative limit maps to SQLite's LIMIT -1
    // (unbounded), which callers use for full-library sorted ID lists.
    if (limit == 0) return tracks;

    const std::string cols = kTrackColumnsQualified;
    std::string sql;

    if (last_id.empty()) {
        sql = "SELECT " + cols + " FROM tracks";
        if (!genre_filter.empty()) {
            sql += " WHERE LOWER(TRIM(tracks.genre)) = LOWER(TRIM(?))";
        }
        sql += " ORDER BY " + column + ", id LIMIT ?;";
    } else {
        std::string where_clause;
        if (!genre_filter.empty()) {
            where_clause = "WHERE LOWER(TRIM(tracks.genre)) = LOWER(TRIM(?)) AND (";
        } else {
            where_clause = "WHERE (";
        }
        where_clause += column + " > ? OR (" + column + " = ? AND id > ?))";

        sql = "SELECT " + cols + " FROM tracks " + where_clause +
              " ORDER BY " + column + ", id LIMIT ?;";
    }

    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        std::cerr << "StorageManager: paginated query failed: "
                  << sqlite3_errmsg(impl_->db) << std::endl;
        return tracks;
    }

    int bind_idx = 1;
    if (!genre_filter.empty()) {
        sqlite3_bind_text(stmt, bind_idx++, genre_filter.c_str(), -1, SQLITE_TRANSIENT);
    }
    if (!last_id.empty()) {
        if (is_numeric) {
            long long sort_val = 0;
            try {
                sort_val = std::stoll(last_sort_value);
            } catch (...) {
                sort_val = 0;
            }
            sqlite3_bind_int64(stmt, bind_idx++, sort_val);
            sqlite3_bind_int64(stmt, bind_idx++, sort_val);
        } else {
            sqlite3_bind_text(stmt, bind_idx++, last_sort_value.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, bind_idx++, last_sort_value.c_str(), -1, SQLITE_TRANSIENT);
        }
        sqlite3_bind_text(stmt, bind_idx++, last_id.c_str(), -1, SQLITE_TRANSIENT);
    }
    sqlite3_bind_int(stmt, bind_idx, limit);

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        tracks.push_back(row_to_track(stmt));
    }
    sqlite3_finalize(stmt);
    return tracks;
}

TrackPage StorageManager::get_track_page(
    int page_size,
    const std::string& sort_key,
    bool descending,
    const std::string& last_sort_value,
    const std::string& last_id,
    const std::string& genre_filter) {
    TrackPage page;

    static const std::unordered_map<std::string, std::string> valid_sort_keys = {
        {"date_added", "date_added"},
        {"title", "title"},
        {"artist", "artist"},
        {"album", "album"},
        {"duration", "duration"},
        {"play_count", "play_count"},
        {"last_played", "last_played"},
        {"year", "year"},
        {"track_number", "track_number"},
        {"genre", "genre"},
        {"liked", "liked"},
    };

    auto it = valid_sort_keys.find(sort_key);
    if (it == valid_sort_keys.end()) {
        it = valid_sort_keys.find("date_added");
    }
    const std::string sort_column = it->second;
    const bool is_numeric =
        (sort_column == "date_added" || sort_column == "duration" ||
         sort_column == "play_count" || sort_column == "last_played" ||
         sort_column == "year" || sort_column == "track_number" ||
         sort_column == "liked");
    const std::string column = "tracks." + sort_column;
    const std::string order_dir = descending ? "DESC" : "ASC";
    const std::string cmp_op = descending ? "<" : ">";

    if (page_size <= 0) return page;

    const std::string cols = kTrackColumnsQualified;
    std::string sql;

    // Fetch page_size + 1 rows so we can detect whether there are more pages.
    const int fetch_limit = page_size + 1;

    if (last_id.empty()) {
        sql = "SELECT " + cols + " FROM tracks";
        if (!genre_filter.empty()) {
            sql += " WHERE LOWER(TRIM(tracks.genre)) = LOWER(TRIM(?))";
        }
        sql += " ORDER BY " + column + " " + order_dir + ", id " + order_dir +
               " LIMIT ?;";
    } else {
        std::string where_clause;
        if (!genre_filter.empty()) {
            where_clause = "WHERE LOWER(TRIM(tracks.genre)) = LOWER(TRIM(?)) AND (";
        } else {
            where_clause = "WHERE (";
        }
        where_clause += column + " " + cmp_op + " ? OR (" + column +
                        " = ? AND id " + cmp_op + " ?))";

        sql = "SELECT " + cols + " FROM tracks " + where_clause +
              " ORDER BY " + column + " " + order_dir + ", id " + order_dir +
              " LIMIT ?;";
    }

    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        std::cerr << "StorageManager: get_track_page() prepare failed: "
                  << sqlite3_errmsg(impl_->db) << std::endl;
        return page;
    }

    int bind_idx = 1;
    if (!genre_filter.empty()) {
        sqlite3_bind_text(stmt, bind_idx++, genre_filter.c_str(), -1, SQLITE_TRANSIENT);
    }
    if (!last_id.empty()) {
        if (is_numeric) {
            long long sort_val = 0;
            try {
                sort_val = std::stoll(last_sort_value);
            } catch (...) {
                sort_val = 0;
            }
            sqlite3_bind_int64(stmt, bind_idx++, sort_val);
            sqlite3_bind_int64(stmt, bind_idx++, sort_val);
        } else {
            sqlite3_bind_text(stmt, bind_idx++, last_sort_value.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, bind_idx++, last_sort_value.c_str(), -1, SQLITE_TRANSIENT);
        }
        sqlite3_bind_text(stmt, bind_idx++, last_id.c_str(), -1, SQLITE_TRANSIENT);
    }
    sqlite3_bind_int(stmt, bind_idx, fetch_limit);

    std::vector<Track> tracks;
    tracks.reserve(static_cast<size_t>(page_size));
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        if (static_cast<int>(tracks.size()) < page_size) {
            tracks.push_back(row_to_track(stmt));
        } else {
            // Extra row proves there is another page; cursor must come from the
            // last returned row (tracks.back()), not this skipped row.
            page.has_more = true;
            break;
        }
    }
    sqlite3_finalize(stmt);

    if (page.has_more && !tracks.empty()) {
        const Track& last = tracks.back();
        page.next_id = last.id;
        if (sort_column == "date_added") page.next_sort_value = std::to_string(last.date_added);
        else if (sort_column == "title") page.next_sort_value = last.title;
        else if (sort_column == "artist") page.next_sort_value = last.artist;
        else if (sort_column == "album") page.next_sort_value = last.album;
        else if (sort_column == "duration") page.next_sort_value = std::to_string(last.duration);
        else if (sort_column == "play_count") page.next_sort_value = std::to_string(last.play_count);
        else if (sort_column == "last_played") page.next_sort_value = std::to_string(last.last_played);
        else if (sort_column == "year") page.next_sort_value = std::to_string(last.year);
        else if (sort_column == "track_number") page.next_sort_value = std::to_string(last.track_number);
        else if (sort_column == "genre") page.next_sort_value = last.genre;
        else if (sort_column == "liked") page.next_sort_value = std::to_string(last.liked ? 1 : 0);
        else page.next_sort_value.clear();
    }

    page.tracks = std::move(tracks);
    return page;
}

} // namespace lollypop
