/**
 * Lollypop C++ - Storage Manager - Schema (DDL, migrations, triggers, integrity/backup/vacuum)
 * Split from storage/src/manager.cpp; see storage/include/manager.hpp.
 */

#include "manager.hpp"
#include "manager_internal.hpp"
#include <cstdlib>
#include <iostream>

namespace lollypop {

bool StorageManager::migrate_schema(int from_version, int to_version) {
    if (from_version >= to_version) return true;

    if (from_version < 1) {
        const char* sql = R"(
            CREATE TABLE IF NOT EXISTS tracks (
                id TEXT PRIMARY KEY,
                title TEXT NOT NULL,
                artist TEXT NOT NULL,
                album TEXT,
                album_artist TEXT,
                genre TEXT,
                track_number INTEGER,
                disc_number INTEGER,
                year INTEGER,
                duration REAL,
                file_path TEXT UNIQUE NOT NULL,
                artwork_path TEXT,
                liked INTEGER DEFAULT 0,
                play_count INTEGER DEFAULT 0,
                last_played INTEGER DEFAULT 0,
                date_added INTEGER DEFAULT 0
            );
            CREATE TABLE IF NOT EXISTS albums (
                id TEXT PRIMARY KEY,
                title TEXT NOT NULL,
                artist TEXT NOT NULL,
                year INTEGER,
                artwork_path TEXT,
                date_added INTEGER DEFAULT 0
            );
            CREATE TABLE IF NOT EXISTS artists (
                id TEXT PRIMARY KEY,
                name TEXT NOT NULL UNIQUE,
                artwork_path TEXT,
                date_added INTEGER DEFAULT 0
            );
            CREATE TABLE IF NOT EXISTS playlists (
                id TEXT PRIMARY KEY,
                name TEXT NOT NULL,
                date_created INTEGER DEFAULT 0,
                date_modified INTEGER DEFAULT 0
            );
            CREATE TABLE IF NOT EXISTS playlist_tracks (
                playlist_id TEXT NOT NULL,
                track_id TEXT NOT NULL,
                position INTEGER NOT NULL,
                PRIMARY KEY (playlist_id, track_id),
                FOREIGN KEY (playlist_id) REFERENCES playlists(id) ON DELETE CASCADE,
                FOREIGN KEY (track_id) REFERENCES tracks(id) ON DELETE CASCADE
            );
            CREATE TABLE IF NOT EXISTS album_tracks (
                album_id TEXT NOT NULL,
                track_id TEXT NOT NULL,
                PRIMARY KEY (album_id, track_id),
                FOREIGN KEY (album_id) REFERENCES albums(id) ON DELETE CASCADE,
                FOREIGN KEY (track_id) REFERENCES tracks(id) ON DELETE CASCADE
            );
            CREATE TABLE IF NOT EXISTS artist_albums (
                artist_id TEXT NOT NULL,
                album_id TEXT NOT NULL,
                PRIMARY KEY (artist_id, album_id),
                FOREIGN KEY (artist_id) REFERENCES artists(id) ON DELETE CASCADE,
                FOREIGN KEY (album_id) REFERENCES albums(id) ON DELETE CASCADE
            );
            CREATE TABLE IF NOT EXISTS track_genres (
                track_id TEXT NOT NULL,
                genre TEXT NOT NULL,
                PRIMARY KEY (track_id, genre),
                FOREIGN KEY (track_id) REFERENCES tracks(id) ON DELETE CASCADE
            );
            CREATE TABLE IF NOT EXISTS genre_edges (
                parent TEXT NOT NULL,
                child TEXT NOT NULL,
                PRIMARY KEY (parent, child)
            );
            CREATE TABLE IF NOT EXISTS lyrics (
                track_id TEXT PRIMARY KEY,
                text TEXT NOT NULL,
                synced INTEGER DEFAULT 0,
                source TEXT DEFAULT '',
                FOREIGN KEY (track_id) REFERENCES tracks(id) ON DELETE CASCADE
            );
            CREATE TABLE IF NOT EXISTS preferences (
                key TEXT PRIMARY KEY,
                value TEXT NOT NULL
            );
            CREATE INDEX IF NOT EXISTS idx_tracks_artist ON tracks(artist);
            CREATE INDEX IF NOT EXISTS idx_tracks_album ON tracks(album);
            CREATE INDEX IF NOT EXISTS idx_tracks_genre ON tracks(genre);
            CREATE INDEX IF NOT EXISTS idx_tracks_date_added ON tracks(date_added);
            CREATE INDEX IF NOT EXISTS idx_tracks_liked ON tracks(liked);
            CREATE INDEX IF NOT EXISTS idx_tracks_album_artist ON tracks(album_artist);
            CREATE INDEX IF NOT EXISTS idx_playlist_tracks_position ON playlist_tracks(playlist_id, position);
        )";
        char* error = nullptr;
        if (sqlite3_exec(impl_->db, sql, nullptr, nullptr, &error) != SQLITE_OK) {
            std::cerr << "Schema migration failed: " << (error ? error : "unknown") << std::endl;
            sqlite3_free(error);
            return false;
        }
    }

    if (from_version < 2) {
        const char* sql = R"(
            CREATE INDEX IF NOT EXISTS idx_tracks_artist ON tracks(artist);
            CREATE INDEX IF NOT EXISTS idx_tracks_album ON tracks(album);
            CREATE INDEX IF NOT EXISTS idx_tracks_genre ON tracks(genre);
            CREATE INDEX IF NOT EXISTS idx_tracks_date_added ON tracks(date_added);
            CREATE INDEX IF NOT EXISTS idx_tracks_liked ON tracks(liked);
            CREATE INDEX IF NOT EXISTS idx_tracks_album_artist ON tracks(album_artist);
            CREATE INDEX IF NOT EXISTS idx_playlist_tracks_position ON playlist_tracks(playlist_id, position);
        )";
        char* error = nullptr;
        if (sqlite3_exec(impl_->db, sql, nullptr, nullptr, &error) != SQLITE_OK) {
            std::cerr << "Schema migration v2 failed: " << (error ? error : "unknown") << std::endl;
            sqlite3_free(error);
            return false;
        }
    }

    if (from_version < 3) {
        const char* sql = R"(
            CREATE TABLE IF NOT EXISTS genre_edges (
                parent TEXT NOT NULL,
                child TEXT NOT NULL,
                PRIMARY KEY (parent, child)
            );
            CREATE INDEX IF NOT EXISTS idx_genre_edges_parent ON genre_edges(parent);
            CREATE INDEX IF NOT EXISTS idx_genre_edges_child ON genre_edges(child);
        )";
        char* error = nullptr;
        if (sqlite3_exec(impl_->db, sql, nullptr, nullptr, &error) != SQLITE_OK) {
            std::cerr << "Schema migration v3 failed: " << (error ? error : "unknown") << std::endl;
            sqlite3_free(error);
            return false;
        }
    }

    // Column-existence check shared by the ALTER migrations below (v6 style):
    // a column may already exist (created by the v1 schema on fresh DBs), and
    // a duplicate ADD COLUMN would fail the whole migration (STO-5).
    auto has_column = [](sqlite3* db, const char* table, const char* column) {
        const std::string pragma = std::string("PRAGMA table_info(") + table + ");";
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db, pragma.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
            return false;
        }
        bool found = false;
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const unsigned char* name = sqlite3_column_text(stmt, 1);
            if (name && std::string(reinterpret_cast<const char*>(name)) == column) {
                found = true;
                break;
            }
        }
        sqlite3_finalize(stmt);
        return found;
    };

    if (from_version < 4 && !has_column(impl_->db, "tracks", "embedded_lyrics")) {
        const char* sql = R"(
            ALTER TABLE tracks ADD COLUMN embedded_lyrics TEXT;
        )";
        char* error = nullptr;
        if (sqlite3_exec(impl_->db, sql, nullptr, nullptr, &error) != SQLITE_OK) {
            std::cerr << "Schema migration v4 failed: " << (error ? error : "unknown") << std::endl;
            sqlite3_free(error);
            return false;
        }
    }

    if (from_version < 5) {
        struct ColumnAddition { const char* table; const char* column; const char* sql; };
        const ColumnAddition additions[] = {
            {"albums", "favorite",
             "ALTER TABLE albums ADD COLUMN favorite INTEGER DEFAULT 0;"},
            {"playlists", "is_smart",
             "ALTER TABLE playlists ADD COLUMN is_smart INTEGER DEFAULT 0;"},
            {"playlists", "smart_criteria",
             "ALTER TABLE playlists ADD COLUMN smart_criteria TEXT DEFAULT '';"},
        };
        for (const auto& addition : additions) {
            if (has_column(impl_->db, addition.table, addition.column)) continue;
            char* error = nullptr;
            if (sqlite3_exec(impl_->db, addition.sql, nullptr, nullptr, &error) != SQLITE_OK) {
                std::cerr << "Schema migration v5 failed: "
                          << (error ? error : "unknown") << std::endl;
                sqlite3_free(error);
                return false;
            }
        }
    }

    if (from_version < 6) {
        // v1 already creates artists.artwork_path. Adding it unconditionally
        // breaks fresh databases, so only migrate older schemas that need it.

        if (!has_column(impl_->db, "artists", "artwork_path")) {
            const char* sql = R"(
                ALTER TABLE artists ADD COLUMN artwork_path TEXT;
            )";
            char* error = nullptr;
            if (sqlite3_exec(impl_->db, sql, nullptr, nullptr, &error) != SQLITE_OK) {
                std::cerr << "Schema migration v6 failed: "
                          << (error ? error : "unknown") << std::endl;
                sqlite3_free(error);
                return false;
            }
        }
    }

    if (from_version < 8) {
        // [NEW] Local/remote association (spec 6.6). Additive only: local
        // track IDs and playlists are never rewritten.
        const char* sql = R"(
            CREATE TABLE IF NOT EXISTS track_associations (
                local_track_id   TEXT NOT NULL REFERENCES tracks(id) ON DELETE CASCADE,
                remote_track_id  TEXT NOT NULL,
                remote_sha256    TEXT,
                match_method     TEXT NOT NULL,
                confidence       REAL NOT NULL DEFAULT 0.0,
                created_at       INTEGER NOT NULL DEFAULT 0,
                PRIMARY KEY (local_track_id, remote_track_id)
            );
            CREATE INDEX IF NOT EXISTS idx_track_associations_remote
                ON track_associations(remote_track_id);
            CREATE INDEX IF NOT EXISTS idx_track_associations_sha
                ON track_associations(remote_sha256);
        )";
        char* error = nullptr;
        if (sqlite3_exec(impl_->db, sql, nullptr, nullptr, &error) != SQLITE_OK) {
            std::cerr << "Schema migration v8 failed: " << (error ? error : "unknown") << std::endl;
            sqlite3_free(error);
            return false;
        }
    }

    if (from_version < 9) {
        // [NEW] Listening history (spec 4.3). Tracks what was played, when,
        // and from which source, to support Previous/history navigation and
        // diagnostics. Additive only.
        const char* sql = R"(
            CREATE TABLE IF NOT EXISTS listening_history (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                track_id TEXT NOT NULL,
                entry_id TEXT DEFAULT '',
                source TEXT NOT NULL DEFAULT 'local',
                started_at INTEGER NOT NULL DEFAULT 0,
                played_ms INTEGER NOT NULL DEFAULT 0,
                completed INTEGER NOT NULL DEFAULT 0,
                position_seconds REAL NOT NULL DEFAULT 0
            );
            CREATE INDEX IF NOT EXISTS idx_listening_history_track
                ON listening_history(track_id);
            CREATE INDEX IF NOT EXISTS idx_listening_history_started
                ON listening_history(started_at DESC);
        )";
        char* error = nullptr;
        if (sqlite3_exec(impl_->db, sql, nullptr, nullptr, &error) != SQLITE_OK) {
            std::cerr << "Schema migration v9 failed: " << (error ? error : "unknown") << std::endl;
            sqlite3_free(error);
            return false;
        }
    }

    if (from_version < 7 && !has_column(impl_->db, "lyrics", "source")) {
        const char* sql = R"(
            ALTER TABLE lyrics ADD COLUMN source TEXT DEFAULT '';
        )";
        char* error = nullptr;
        if (sqlite3_exec(impl_->db, sql, nullptr, nullptr, &error) != SQLITE_OK) {
            std::cerr << "Schema migration v7 failed: " << (error ? error : "unknown") << std::endl;
            sqlite3_free(error);
            return false;
        }
    }

    if (from_version < 10) {
        const char* sql = R"(
            CREATE TABLE IF NOT EXISTS remote_lyrics (
                track_id TEXT PRIMARY KEY,
                text TEXT NOT NULL,
                synced INTEGER DEFAULT 0,
                source TEXT DEFAULT ''
            );
        )";
        char* error = nullptr;
        if (sqlite3_exec(impl_->db, sql, nullptr, nullptr, &error) != SQLITE_OK) {
            std::cerr << "Schema migration v10 failed: " << (error ? error : "unknown") << std::endl;
            sqlite3_free(error);
            return false;
        }
    }

    if (sqlite3_exec(impl_->db,
                     ("PRAGMA user_version = " + std::to_string(to_version) + ";").c_str(),
                     nullptr, nullptr, nullptr) != SQLITE_OK) {
        return false;
    }
    impl_->schema_version = to_version;
    return true;
}

bool StorageManager::create_schema() {
    return true;
}

bool StorageManager::create_fts5_index() {
    // FTS5 tokenizer configuration - use default tokenizer with prefix support.
    // unicode61/porter may not be available on all SQLite builds.
    const char* sql = R"(
        CREATE VIRTUAL TABLE IF NOT EXISTS tracks_fts USING fts5(
            title, artist, album, album_artist, genre,
            content='tracks', content_rowid='rowid',
            prefix='2 3'
        );
    )";
    char* error = nullptr;
    if (sqlite3_exec(impl_->db, sql, nullptr, nullptr, &error) != SQLITE_OK) {
        std::cerr << "FTS5 index creation failed: " << (error ? error : "unknown") << std::endl;
        sqlite3_free(error);
        return false;
    }
    return true;
}

bool StorageManager::create_triggers() {
    const char* sql = R"(
        CREATE TRIGGER IF NOT EXISTS tracks_ai AFTER INSERT ON tracks BEGIN
            INSERT INTO tracks_fts(rowid, title, artist, album, album_artist, genre)
            VALUES (new.rowid, new.title, new.artist, new.album, new.album_artist, new.genre);
        END;
        CREATE TRIGGER IF NOT EXISTS tracks_ad AFTER DELETE ON tracks BEGIN
            INSERT INTO tracks_fts(tracks_fts, rowid, title, artist, album, album_artist, genre)
            VALUES ('delete', old.rowid, old.title, old.artist, old.album, old.album_artist, old.genre);
        END;
        CREATE TRIGGER IF NOT EXISTS tracks_au AFTER UPDATE ON tracks BEGIN
            INSERT INTO tracks_fts(tracks_fts, rowid, title, artist, album, album_artist, genre)
            VALUES ('delete', old.rowid, old.title, old.artist, old.album, old.album_artist, old.genre);
            INSERT INTO tracks_fts(rowid, title, artist, album, album_artist, genre)
            VALUES (new.rowid, new.title, new.artist, new.album, new.album_artist, new.genre);
        END;
    )";
    char* error = nullptr;
    if (sqlite3_exec(impl_->db, sql, nullptr, nullptr, &error) != SQLITE_OK) {
        std::cerr << "Trigger creation failed: " << (error ? error : "unknown") << std::endl;
        sqlite3_free(error);
        return false;
    }
    return true;
}

void StorageManager::backfill_library_index(sqlite3* db) {
    auto run = [db](const char* sql) {
        char* error = nullptr;
        if (sqlite3_exec(db, sql, nullptr, nullptr, &error) != SQLITE_OK) {
            std::cerr << "StorageManager: backfill failed: "
                      << (error ? error : "unknown") << std::endl;
            sqlite3_free(error);
        }
    };

    run(R"(
        INSERT OR IGNORE INTO artists (id, name, date_added)
        SELECT lower(hex(randomblob(16))), artist, strftime('%s','now')
        FROM tracks WHERE artist IS NOT NULL AND artist != '';
    )");
    run(R"(
        INSERT OR IGNORE INTO artists (id, name, date_added)
        SELECT lower(hex(randomblob(16))), album_artist, strftime('%s','now')
        FROM tracks WHERE album_artist IS NOT NULL AND album_artist != '';
    )");
    run(R"(
        INSERT INTO albums (id, title, artist, year, artwork_path, date_added)
        SELECT lower(hex(randomblob(16))), t.album,
               COALESCE(NULLIF(t.album_artist, ''), t.artist),
               MAX(t.year), MAX(t.artwork_path), strftime('%s','now')
        FROM tracks t
        WHERE t.album IS NOT NULL AND t.album != ''
          AND NOT EXISTS (
              SELECT 1 FROM albums a
              WHERE a.title = t.album
                AND a.artist = COALESCE(NULLIF(t.album_artist, ''), t.artist))
        GROUP BY t.album, COALESCE(NULLIF(t.album_artist, ''), t.artist);
    )");
    run(R"(
        INSERT OR IGNORE INTO album_tracks (album_id, track_id)
        SELECT a.id, t.id FROM tracks t
        JOIN albums a
          ON a.title = t.album
         AND a.artist = COALESCE(NULLIF(t.album_artist, ''), t.artist)
        WHERE t.album IS NOT NULL AND t.album != '';
    )");
    // Index tracks that predated the FTS5 table/triggers in existing DBs.
    run("INSERT INTO tracks_fts(tracks_fts) VALUES('rebuild');");
    run(R"(
        INSERT OR IGNORE INTO artist_albums (artist_id, album_id)
        SELECT ar.id, a.id FROM albums a
        JOIN artists ar ON ar.name = a.artist;
    )");
}

// Helper to ensure artist, album, and junction tables are updated for a track
// Returns the album ID (existing or newly created)
std::string StorageManager::ensure_album_artist_relationships(const Track& track) {
    if (track.album.empty()) return "";

    // Determine album artist: use album_artist if set, otherwise track artist
    std::string album_artist = track.album_artist.empty() ? track.artist : track.album_artist;
    if (album_artist.empty()) return "";

    sqlite3* db = impl_->db;
    std::string album_id;
    int64_t now = now_epoch_seconds();

    // 1. Ensure artist exists
    std::string artist_id;
    {
        const char* sql = "SELECT id FROM artists WHERE name = ?;";
        sqlite3_stmt* stmt;
        if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, album_artist.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(stmt) == SQLITE_ROW) {
                artist_id = column_text(stmt, 0);
            }
            sqlite3_finalize(stmt);
        }
        if (artist_id.empty()) {
            // Create new artist
            artist_id = "art_" + std::to_string(now) + "_" + std::to_string(rand());
            const char* sql = "INSERT INTO artists (id, name, date_added) VALUES (?, ?, ?);";
            sqlite3_stmt* stmt;
            if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
                sqlite3_bind_text(stmt, 1, artist_id.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(stmt, 2, album_artist.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_int64(stmt, 3, now);
                sqlite3_step(stmt);
                sqlite3_finalize(stmt);
            }
        }
    }

    // 1c. Ensure the track artist also has a row when it differs from the
    // album artist (various-artists albums).
    if (!track.artist.empty() && track.artist != album_artist) {
        const char* sql = "SELECT id FROM artists WHERE name = ?;";
        sqlite3_stmt* stmt;
        bool exists = false;
        if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, track.artist.c_str(), -1, SQLITE_TRANSIENT);
            exists = sqlite3_step(stmt) == SQLITE_ROW;
            sqlite3_finalize(stmt);
        }
        if (!exists) {
            const char* ins = "INSERT INTO artists (id, name, date_added) VALUES (?, ?, ?);";
            if (sqlite3_prepare_v2(db, ins, -1, &stmt, nullptr) == SQLITE_OK) {
                sqlite3_bind_text(stmt, 1, lower_hex_randomblob(8).c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(stmt, 2, track.artist.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_int64(stmt, 3, now);
                sqlite3_step(stmt);
                sqlite3_finalize(stmt);
            }
        }
    }

    // 2. Ensure album exists (match by title + artist)
    {
        const char* sql = "SELECT id FROM albums WHERE title = ? AND artist = ?;";
        sqlite3_stmt* stmt;
        if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, track.album.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 2, album_artist.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(stmt) == SQLITE_ROW) {
                album_id = column_text(stmt, 0);
            }
            sqlite3_finalize(stmt);
        }
        if (album_id.empty()) {
            // Create new album
            album_id = "alb_" + std::to_string(now) + "_" + std::to_string(rand());
            const char* sql = "INSERT INTO albums (id, title, artist, year, artwork_path, date_added) VALUES (?, ?, ?, ?, ?, ?);";
            sqlite3_stmt* stmt;
            if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
                sqlite3_bind_text(stmt, 1, album_id.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(stmt, 2, track.album.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(stmt, 3, album_artist.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_int(stmt, 4, track.year);
                sqlite3_bind_text(stmt, 5, track.artwork_path.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_int64(stmt, 6, now);
                sqlite3_step(stmt);
                sqlite3_finalize(stmt);
            }
        }
    }

    if (album_id.empty()) return "";

    // 3. Link track to album in album_tracks
    {
        const char* sql = "INSERT OR IGNORE INTO album_tracks (album_id, track_id) VALUES (?, ?);";
        sqlite3_stmt* stmt;
        if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, album_id.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 2, track.id.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_step(stmt);
            sqlite3_finalize(stmt);
        }
    }

    // 4. Link album to artist in artist_albums
    if (!artist_id.empty()) {
        const char* sql = "INSERT OR IGNORE INTO artist_albums (artist_id, album_id) VALUES (?, ?);";
        sqlite3_stmt* stmt;
        if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, artist_id.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 2, album_id.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_step(stmt);
            sqlite3_finalize(stmt);
        }
    }

    return album_id;
}

int StorageManager::get_schema_version() const { return impl_->schema_version; }


bool StorageManager::integrity_check() {
    const char* sql = "PRAGMA integrity_check;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    bool ok = false;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const char* result = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        ok = result && std::string(result) == "ok";
    }
    sqlite3_finalize(stmt);
    return ok;
}

bool StorageManager::quick_check() {
    const char* sql = "PRAGMA quick_check;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    bool ok = false;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const char* result = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        ok = result && std::string(result) == "ok";
    }
    sqlite3_finalize(stmt);
    return ok;
}

bool StorageManager::backup_database(const std::string& backup_path) {
    sqlite3* dest = nullptr;
    int rc = sqlite3_open(backup_path.c_str(), &dest);
    if (rc != SQLITE_OK) return false;
    sqlite3_backup* backup = sqlite3_backup_init(dest, "main", impl_->db, "main");
    if (!backup) {
        sqlite3_close(dest);
        return false;
    }
    sqlite3_backup_step(backup, -1);
    rc = sqlite3_backup_finish(backup);
    sqlite3_close(dest);
    return rc == SQLITE_OK;
}

bool StorageManager::vacuum() {
    const char* sql = "VACUUM;";
    char* error = nullptr;
    int rc = sqlite3_exec(impl_->db, sql, nullptr, nullptr, &error);
    if (rc != SQLITE_OK) {
        std::cerr << "VACUUM failed: " << (error ? error : "unknown") << std::endl;
        sqlite3_free(error);
        return false;
    }
    return true;
}

} // namespace lollypop
