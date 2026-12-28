/**
 * Lollypop C++ - Storage Manager Internal Helpers
 * Private header for storage/src/ only. Defines StorageManager::Impl so every
 * partial-class translation unit sees the complete pimpl, and holds the
 * shared helpers column_text, now_epoch_seconds, build_fts_query,
 * count_table_rows plus the kTrackColumns* SQL column lists.
 *
 * Do not include from outside storage/src/.
 */

#pragma once

#include "manager.hpp"

#include <mutex>
#include <unordered_map>
#include <vector>

namespace lollypop {

struct StorageManager::Impl {
    sqlite3* db = nullptr;
    std::string db_path;
    int schema_version = 10;

    std::mutex ro_mutex;
    std::vector<sqlite3*> read_only_connections;

    std::unordered_map<std::string, std::string> artist_name_to_id;
    std::unordered_map<std::string, std::string> album_key_to_id;

    Impl() = default;
    ~Impl();
};

constexpr const char* kTrackColumns =
    "id, title, artist, album, album_artist, genre, track_number, disc_number, "
    "year, duration, file_path, artwork_path, liked, play_count, last_played, "
    "date_added";

constexpr const char* kTrackColumnsAliasedT =
    "t.id, t.title, t.artist, t.album, "
    "t.album_artist, t.genre, t.track_number, "
    "t.disc_number, t.year, t.duration, t.file_path, "
    "t.artwork_path, t.embedded_lyrics, t.liked, t.play_count, t.last_played, "
    "t.date_added";

constexpr const char* kTrackColumnsQualified =
    "tracks.id, tracks.title, tracks.artist, tracks.album, "
    "tracks.album_artist, tracks.genre, tracks.track_number, "
    "tracks.disc_number, tracks.year, tracks.duration, tracks.file_path, "
    "tracks.artwork_path, tracks.embedded_lyrics, tracks.liked, tracks.play_count, tracks.last_played, "
    "tracks.date_added";

// sqlite3_column_text() returns nullptr for SQL NULL columns. Constructing a
// std::string from nullptr is undefined behaviour, so always go through this.
inline std::string column_text(sqlite3_stmt* stmt, int column) {
    const unsigned char* text = sqlite3_column_text(stmt, column);
    return text ? reinterpret_cast<const char*>(text) : std::string{};
}

inline int64_t now_epoch_seconds() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

inline std::string build_fts_query(const std::string& input) {
    std::string result;
    std::string token;
    auto flush = [&]() {
        if (token.empty()) return;
        std::string escaped;
        escaped.reserve(token.size());
        for (char c : token) {
            if (c == '"') escaped += "\"\"";
            else escaped += c;
        }
        if (!result.empty()) result += ' ';
        result += '"' + escaped + "\"*";
        token.clear();
    };

    for (char c : input) {
        if (std::isspace(static_cast<unsigned char>(c))) {
            flush();
        } else {
            token += c;
        }
    }
    flush();
    return result;
}

// Shared by the per-table stat getters. inline keeps one definition across
// all partial-class translation units without unused-function warnings.
inline int count_table_rows(sqlite3* db, const char* sql) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) return 0;
    int count = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        count = sqlite3_column_int(stmt, 0);
    }
    sqlite3_finalize(stmt);
    return count;
}

} // namespace lollypop
