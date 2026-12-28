/**
 * Lollypop C++ - Storage Manager - Albums/artists (CRUD, queries, artwork, favourites)
 * Split from storage/src/manager.cpp; see storage/include/manager.hpp.
 */

#include "manager.hpp"
#include "manager_internal.hpp"
#include <unordered_map>

namespace lollypop {

std::vector<Album> StorageManager::get_all_albums() {
    std::vector<Album> albums;

    // Album membership is persisted in album_tracks when tracks are scanned.
    // Load it in one query (same join get_album() uses) instead of grouping by
    // album title: title-only grouping merges same-named albums from different
    // artists and disagrees with the album detail page.
    std::unordered_map<std::string, std::vector<std::string>> tracks_by_album_id;
    const char* track_sql =
        "SELECT at.album_id, at.track_id FROM album_tracks at "
        "JOIN tracks t ON t.id = at.track_id "
        "ORDER BY at.album_id, t.track_number;";
    sqlite3_stmt* track_stmt;
    if (sqlite3_prepare_v2(impl_->db, track_sql, -1, &track_stmt, nullptr) == SQLITE_OK) {
        while (sqlite3_step(track_stmt) == SQLITE_ROW) {
            tracks_by_album_id[column_text(track_stmt, 0)].push_back(
                column_text(track_stmt, 1));
        }
        sqlite3_finalize(track_stmt);
    }

    // Load all albums.
    const char* sql = "SELECT id, title, artist, year, artwork_path, date_added, favorite FROM albums ORDER BY title;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            Album album;
            album.id = column_text(stmt, 0);
            album.title = column_text(stmt, 1);
            album.artist = column_text(stmt, 2);
            album.year = sqlite3_column_int(stmt, 3);
            album.artwork_path = column_text(stmt, 4);
            album.date_added = sqlite3_column_int64(stmt, 5);
            album.favorite = sqlite3_column_int(stmt, 6) != 0;

            auto it = tracks_by_album_id.find(album.id);
            if (it != tracks_by_album_id.end()) {
                album.track_ids = it->second;
            }
            albums.push_back(std::move(album));
        }
        sqlite3_finalize(stmt);
    }
    return albums;
}

std::vector<Album> StorageManager::get_albums_by_artist(const std::string& artist_id) {
    std::vector<Album> albums;
    // Resolve artist id -> name first, then join artist_albums
    std::string artist_name;
    {
        const char* sql = "SELECT name FROM artists WHERE id = ?;";
        sqlite3_stmt* stmt;
        if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, artist_id.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(stmt) == SQLITE_ROW) {
                artist_name = column_text(stmt, 0);
            }
            sqlite3_finalize(stmt);
        }
    }
    if (artist_name.empty()) return albums;

    // Get albums via artist_albums join
    const char* sql = "SELECT a.id, a.title, a.artist, a.year, a.artwork_path, a.date_added "
                      "FROM albums a JOIN artist_albums aa ON a.id = aa.album_id "
                      "WHERE aa.artist_id = ? ORDER BY a.year, a.title;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, artist_id.c_str(), -1, SQLITE_TRANSIENT);
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            Album album;
            album.id = column_text(stmt, 0);
            album.title = column_text(stmt, 1);
            album.artist = column_text(stmt, 2);
            album.year = sqlite3_column_int(stmt, 3);
            album.artwork_path = column_text(stmt, 4);
            album.date_added = sqlite3_column_int64(stmt, 5);
            auto tracks = get_tracks_by_album(album.id);
            for (const auto& t : tracks) album.track_ids.push_back(t.id);
            albums.push_back(std::move(album));
        }
        sqlite3_finalize(stmt);
    }
    return albums;
}

Album StorageManager::get_album(const std::string& album_id) {
    Album album;
    const char* sql = "SELECT id, title, artist, year, artwork_path, date_added, favorite FROM albums WHERE id = ?;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, album_id.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            album.id = column_text(stmt, 0);
            album.title = column_text(stmt, 1);
            album.artist = column_text(stmt, 2);
            album.year = sqlite3_column_int(stmt, 3);
            album.artwork_path = column_text(stmt, 4);
            album.date_added = sqlite3_column_int64(stmt, 5);
            album.favorite = sqlite3_column_int(stmt, 6) != 0;
            auto tracks = get_tracks_by_album(album_id);
            for (const auto& t : tracks) album.track_ids.push_back(t.id);
        }
        sqlite3_finalize(stmt);
    }
    return album;
}

std::vector<Album> StorageManager::get_favourite_albums() {
    std::vector<Album> albums;
    const char* sql = "SELECT a.id, a.title, a.artist, a.year, a.artwork_path, a.date_added FROM albums a WHERE a.favorite = 1 ORDER BY a.title;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            Album album;
            album.id = column_text(stmt, 0);
            album.title = column_text(stmt, 1);
            album.artist = column_text(stmt, 2);
            album.year = sqlite3_column_int(stmt, 3);
            album.artwork_path = column_text(stmt, 4);
            album.date_added = sqlite3_column_int64(stmt, 5);
            album.favorite = true;
            auto tracks = get_tracks_by_album(album.id);
            for (const auto& t : tracks) album.track_ids.push_back(t.id);
            albums.push_back(std::move(album));
        }
        sqlite3_finalize(stmt);
    }
    return albums;
}

std::vector<Track> StorageManager::get_tracks_by_album(const std::string& album_id) {
    std::vector<Track> tracks;
    // Join album_tracks to get tracks for this album_id (not just by title)
    std::string sql_str = std::string("SELECT ") + kTrackColumnsAliasedT +
        " FROM tracks t JOIN album_tracks at ON t.id = at.track_id "
        "WHERE at.album_id = ? ORDER BY t.track_number;";
    const char* sql = sql_str.c_str();
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, album_id.c_str(), -1, SQLITE_TRANSIENT);
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            tracks.push_back(row_to_track(stmt));
        }
        sqlite3_finalize(stmt);
    }
    return tracks;
}

std::vector<Artist> StorageManager::get_all_artists() {
    std::vector<Artist> artists;

    // Load all albums once and group by artist name to avoid N+1 queries.
    // Previously we called get_albums_by_artist() per artist (N extra queries),
    // which itself called get_tracks_by_album() per album (N*N extra queries).
    std::unordered_map<std::string, std::vector<std::string>> albums_by_artist_name;
    const char* album_sql = "SELECT id, title, artist FROM albums ORDER BY title;";
    sqlite3_stmt* album_stmt;
    if (sqlite3_prepare_v2(impl_->db, album_sql, -1, &album_stmt, nullptr) == SQLITE_OK) {
        while (sqlite3_step(album_stmt) == SQLITE_ROW) {
            std::string album_id = column_text(album_stmt, 0);
            std::string artist_name = column_text(album_stmt, 2);
            albums_by_artist_name[artist_name].push_back(album_id);
        }
        sqlite3_finalize(album_stmt);
    }

    // Load all artists.
    const char* sql = "SELECT id, name, artwork_path, date_added FROM artists ORDER BY name;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            Artist artist;
            artist.id = column_text(stmt, 0);
            artist.name = column_text(stmt, 1);
            artist.artwork_path = column_text(stmt, 2);
            artist.date_added = sqlite3_column_int64(stmt, 3);

            // Look up albums already loaded in memory (matched by artist name).
            auto it = albums_by_artist_name.find(artist.name);
            if (it != albums_by_artist_name.end()) {
                for (const auto& aid : it->second) {
                    artist.album_ids.push_back(aid);
                }
            }
            artists.push_back(std::move(artist));
        }
        sqlite3_finalize(stmt);
    }
    return artists;
}

Artist StorageManager::get_artist(const std::string& artist_id) {
    Artist artist;
    const char* sql = "SELECT id, name, artwork_path, date_added FROM artists WHERE id = ?;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, artist_id.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            artist.id = column_text(stmt, 0);
            artist.name = column_text(stmt, 1);
            artist.artwork_path = column_text(stmt, 2);
            artist.date_added = sqlite3_column_int64(stmt, 3);
            auto albums = get_albums_by_artist(artist.id);
            for (const auto& a : albums) artist.album_ids.push_back(a.id);
        }
        sqlite3_finalize(stmt);
    }
    return artist;
}

bool StorageManager::update_artist_artwork(const std::string& artist_id, const std::string& artwork_path) {
    const char* sql = "UPDATE artists SET artwork_path = ? WHERE id = ?;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, artwork_path.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, artist_id.c_str(), -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}

bool StorageManager::update_track_artwork(const std::string& track_id,
                                          const std::string& artwork_path) {
    const char* sql = "UPDATE tracks SET artwork_path = ? WHERE id = ?;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, artwork_path.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, track_id.c_str(), -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}

bool StorageManager::update_album_artwork(const std::string& album_id,
                                          const std::string& artwork_path) {
    const char* sql = "UPDATE albums SET artwork_path = ? WHERE id = ?;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, artwork_path.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, album_id.c_str(), -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}

bool StorageManager::toggle_favorite_album(const std::string& album_id) {
    const char* sql = "UPDATE albums SET favorite = NOT favorite WHERE id = ?;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, album_id.c_str(), -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}

bool StorageManager::is_album_favorited(const std::string& album_id) {
    const char* sql = "SELECT favorite FROM albums WHERE id = ?;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, album_id.c_str(), -1, SQLITE_TRANSIENT);
    bool favorite = false;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        favorite = sqlite3_column_int(stmt, 0) != 0;
    }
    sqlite3_finalize(stmt);
    return favorite;
}

std::vector<Album> StorageManager::get_album_page(int limit, int offset, bool recently_played) {
    std::vector<Album> albums;
    if (limit <= 0 || offset < 0) return albums;
    const char* sql = recently_played
        ? "SELECT a.id, a.title, a.artist, a.year, a.artwork_path, a.date_added, a.favorite "
          "FROM albums a JOIN album_tracks at ON at.album_id = a.id "
          "JOIN tracks t ON t.id = at.track_id WHERE t.last_played > 0 "
          "GROUP BY a.id ORDER BY MAX(t.last_played) DESC, a.id LIMIT ? OFFSET ?;"
        : "SELECT id, title, artist, year, artwork_path, date_added, favorite "
          "FROM albums ORDER BY title COLLATE NOCASE, id LIMIT ? OFFSET ?;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) return albums;
    sqlite3_bind_int(stmt, 1, limit);
    sqlite3_bind_int(stmt, 2, offset);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        Album album;
        album.id = column_text(stmt, 0);
        album.title = column_text(stmt, 1);
        album.artist = column_text(stmt, 2);
        album.year = sqlite3_column_int(stmt, 3);
        album.artwork_path = column_text(stmt, 4);
        album.date_added = sqlite3_column_int64(stmt, 5);
        album.favorite = sqlite3_column_int(stmt, 6) != 0;
        albums.push_back(std::move(album));
    }
    sqlite3_finalize(stmt);
    // Fetch only the selected albums' playback IDs, not full Track records.
    const char* ids_sql = "SELECT t.id FROM tracks t JOIN album_tracks at ON at.track_id = t.id "
                          "WHERE at.album_id = ? ORDER BY t.disc_number, t.track_number, t.id;";
    if (sqlite3_prepare_v2(impl_->db, ids_sql, -1, &stmt, nullptr) == SQLITE_OK) {
        for (auto& album : albums) {
            sqlite3_bind_text(stmt, 1, album.id.c_str(), -1, SQLITE_TRANSIENT);
            while (sqlite3_step(stmt) == SQLITE_ROW) album.track_ids.push_back(column_text(stmt, 0));
            sqlite3_reset(stmt);
            sqlite3_clear_bindings(stmt);
        }
        sqlite3_finalize(stmt);
    }
    return albums;
}

} // namespace lollypop
