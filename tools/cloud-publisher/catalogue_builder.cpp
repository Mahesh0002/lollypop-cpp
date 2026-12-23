#include "catalogue_builder.hpp"

#include <glib.h>
#include <json.hpp>
#include <sqlite3.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <utility>

namespace cloud_publisher {

std::string sha256_hex(const void* data, unsigned long len) {
    GChecksum* cs = g_checksum_new(G_CHECKSUM_SHA256);
    g_checksum_update(cs, static_cast<const unsigned char*>(data), len);
    unsigned char digest[32];
    gsize digest_len = sizeof(digest);
    g_checksum_get_digest(cs, digest, &digest_len);
    g_checksum_free(cs);
    static constexpr char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(digest_len * 2);
    for (gsize i = 0; i < digest_len; ++i) {
        out += hex[digest[i] >> 4];
        out += hex[digest[i] & 0xF];
    }
    return out;
}

// SHA-256 of a file's contents, streaming in 64 KiB chunks.
std::optional<std::string> sha256_file(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::nullopt;
    GChecksum* cs = g_checksum_new(G_CHECKSUM_SHA256);
    constexpr std::size_t kChunk = 64 * 1024;
    std::vector<unsigned char> buf(kChunk);
    while (in) {
        in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(kChunk));
        std::streamsize got = in.gcount();
        if (got > 0) {
            g_checksum_update(cs, buf.data(), static_cast<unsigned long>(got));
        }
    }
    bool ok = in.eof();
    unsigned char digest[32];
    gsize digest_len = sizeof(digest);
    g_checksum_get_digest(cs, digest, &digest_len);
    g_checksum_free(cs);
    if (!ok) return std::nullopt;
    static constexpr char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(digest_len * 2);
    for (gsize i = 0; i < digest_len; ++i) {
        out += hex[digest[i] >> 4];
        out += hex[digest[i] & 0xF];
    }
    return out;
}

namespace {
std::string now_iso8601() {
    auto now = std::chrono::system_clock::now();
    std::time_t now_t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
    gmtime_r(&now_t, &tm);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return std::string(buf);
}

bool exec_sql(sqlite3* db, const char* sql, std::string& error) {
    char* err = nullptr;
    int rc = sqlite3_exec(db, sql, nullptr, nullptr, &err);
    if (err) {
        error = err;
        sqlite3_free(err);
    }
    return rc == SQLITE_OK;
}

}  // namespace

bool build_catalogue_db(const std::vector<CloudTrack>& tracks,
                        const std::filesystem::path& out_db_path,
                        CatalogueArtifact& out) {
    std::error_code ec;
    std::filesystem::create_directories(out_db_path.parent_path(), ec);

    // Always start from a fresh catalogue file so snapshots are immutable
    // and versioned (never mutate a catalogue clients may be reading).
    std::filesystem::remove(out_db_path, ec);

    sqlite3* db = nullptr;
    if (sqlite3_open(out_db_path.string().c_str(), &db) != SQLITE_OK) {
        std::cerr << "cloud-publisher: cannot open catalogue " << out_db_path
                  << ": " << sqlite3_errmsg(db) << std::endl;
        if (db) sqlite3_close(db);
        return false;
    }
    auto close_db = [&]() { sqlite3_close(db); };

    std::string error;
    if (!exec_sql(db,
                  "PRAGMA foreign_keys = ON;"
                  "CREATE TABLE files ("
                  "sha256       TEXT PRIMARY KEY,"
                  "size         INTEGER NOT NULL,"
                  "audio_md5    TEXT,"
                  "duration_ms  INTEGER,"
                  "sample_rate  INTEGER,"
                  "bit_depth    INTEGER,"
                  "channels     INTEGER,"
                  "has_seektable INTEGER NOT NULL DEFAULT 0,"
                  "repository_path TEXT"
                  ");"
                  "CREATE TABLE tracks ("
                  "id              TEXT PRIMARY KEY,"
                  "file_sha256     TEXT NOT NULL REFERENCES files(sha256),"
                  "title           TEXT NOT NULL,"
                  "artist          TEXT NOT NULL,"
                  "album           TEXT,"
                  "album_artist    TEXT,"
                  "genre           TEXT,"
                  "track_no        INTEGER,"
                  "disc_no         INTEGER,"
                  "year            INTEGER,"
                  "artwork_sha256  TEXT"
                  ");"
                  "CREATE INDEX idx_tracks_artist ON tracks(artist);"
                  "CREATE INDEX idx_tracks_album  ON tracks(album);"
                  "CREATE INDEX idx_tracks_file   ON tracks(file_sha256);"
                  "PRAGMA user_version = 1;",
                  error)) {
        std::cerr << "cloud-publisher: catalogue schema failed: " << error << std::endl;
        close_db();
        return false;
    }

    // Insert files first (tracks reference them), deduplicating by SHA-256
    // since multiple tracks may reference one audio file. Artwork objects are
    // also stored here keyed by their own SHA-256 so clients can resolve an
    // artwork URL from RemoteTrackInfo.artwork_sha256 via get_file().
    sqlite3_stmt* file_stmt = nullptr;
    if (sqlite3_prepare_v2(db,
                           "INSERT OR IGNORE INTO files "
                           "(sha256, size, audio_md5, duration_ms, sample_rate, "
                           "bit_depth, channels, has_seektable, repository_path) "
                           "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?);",
                           -1, &file_stmt, nullptr) != SQLITE_OK) {
        std::cerr << "cloud-publisher: cannot prepare files insert: "
                  << sqlite3_errmsg(db) << std::endl;
        close_db();
        return false;
    }

    sqlite3_stmt* track_stmt = nullptr;
    if (sqlite3_prepare_v2(db,
                           "INSERT INTO tracks "
                           "(id, file_sha256, title, artist, album, album_artist, genre, "
                           "track_no, disc_no, year, artwork_sha256) "
                           "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);",
                           -1, &track_stmt, nullptr) != SQLITE_OK) {
        std::cerr << "cloud-publisher: cannot prepare tracks insert: "
                  << sqlite3_errmsg(db) << std::endl;
        sqlite3_finalize(file_stmt);
        close_db();
        return false;
    }

    auto insert_file_row = [&](const CloudTrack& t, const std::string& sha256,
                               uint64_t size, const std::string& repository_path) -> bool {
        (void)t;
        if (sha256.empty() || repository_path.empty()) return true;
        sqlite3_bind_text(file_stmt, 1, sha256.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(file_stmt, 2, static_cast<sqlite3_int64>(size));
        sqlite3_bind_text(file_stmt, 3, nullptr, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(file_stmt, 4, 0);
        sqlite3_bind_int(file_stmt, 5, 0);
        sqlite3_bind_int(file_stmt, 6, 0);
        sqlite3_bind_int(file_stmt, 7, 0);
        sqlite3_bind_int(file_stmt, 8, 0);
        sqlite3_bind_text(file_stmt, 9, repository_path.c_str(), -1, SQLITE_TRANSIENT);
        int rc = sqlite3_step(file_stmt);
        sqlite3_reset(file_stmt);
        if (rc != SQLITE_DONE) {
            std::cerr << "cloud-publisher: file insert failed for " << sha256 << ": "
                      << sqlite3_errmsg(db) << std::endl;
            return false;
        }
        return true;
    };

    for (const auto& t : tracks) {
        // Audio file row (ignored if already present from another track).
        if (!insert_file_row(t, t.sha256, t.size, t.object_key)) {
            sqlite3_finalize(file_stmt);
            sqlite3_finalize(track_stmt);
            close_db();
            return false;
        }

        // Artwork file row: keyed by artwork_sha256 so the client can resolve
        // the artwork object from the catalogue.
        if (!insert_file_row(t, t.artwork_sha256, t.artwork_size, t.artwork_object_key)) {
            sqlite3_finalize(file_stmt);
            sqlite3_finalize(track_stmt);
            close_db();
            return false;
        }

        // Track row.
        sqlite3_bind_text(track_stmt, 1, t.remote_track_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(track_stmt, 2, t.sha256.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(track_stmt, 3, t.title.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(track_stmt, 4, t.artist.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(track_stmt, 5, t.album.empty() ? nullptr : t.album.c_str(), -1,
                          SQLITE_TRANSIENT);
        sqlite3_bind_text(track_stmt, 6, t.album_artist.empty() ? nullptr : t.album_artist.c_str(),
                          -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(track_stmt, 7, t.genre.empty() ? nullptr : t.genre.c_str(), -1,
                          SQLITE_TRANSIENT);
        sqlite3_bind_int(track_stmt, 8, t.track_no);
        sqlite3_bind_int(track_stmt, 9, t.disc_no);
        sqlite3_bind_int(track_stmt, 10, t.year);
        sqlite3_bind_text(track_stmt, 11, t.artwork_sha256.empty() ? nullptr : t.artwork_sha256.c_str(),
                          -1, SQLITE_TRANSIENT);
        if (sqlite3_step(track_stmt) != SQLITE_DONE) {
            std::cerr << "cloud-publisher: track insert failed for " << t.remote_track_id << ": "
                      << sqlite3_errmsg(db) << std::endl;
            sqlite3_reset(track_stmt);
            sqlite3_finalize(file_stmt);
            sqlite3_finalize(track_stmt);
            close_db();
            return false;
        }
        sqlite3_reset(track_stmt);
    }

    sqlite3_finalize(file_stmt);
    sqlite3_finalize(track_stmt);
    close_db();

    // Compute the catalogue's SHA-256 and size for the manifest.
    auto hash = sha256_file(out_db_path);
    if (!hash) {
        std::cerr << "cloud-publisher: cannot hash catalogue " << out_db_path << std::endl;
        return false;
    }
    std::error_code ec2;
    uint64_t size = std::filesystem::file_size(out_db_path, ec2);
    if (ec2) size = 0;

    out.db_path = out_db_path;
    out.sha256 = *hash;
    out.size = size;
    return true;
}

bool write_manifest(const std::filesystem::path& manifest_path,
                    int64_t generation,
                    const std::string& catalogue_key,
                    const std::string& catalogue_sha256,
                    uint64_t catalogue_size) {
    std::error_code ec;
    std::filesystem::create_directories(manifest_path.parent_path(), ec);

    nlohmann::json manifest;
    manifest["format_version"] = 1;
    manifest["generation"] = generation;
    manifest["catalogue_key"] = catalogue_key;
    manifest["catalogue_sha256"] = catalogue_sha256;
    manifest["catalogue_size"] = static_cast<uint64_t>(catalogue_size);
    manifest["generated_at"] = now_iso8601();

    // Write to a temp file then atomically rename so clients never see a
    // partially written manifest.
    auto tmp = manifest_path;
    tmp += ".tmp";
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) {
        std::cerr << "cloud-publisher: cannot write manifest " << tmp << std::endl;
        return false;
    }
    out << manifest.dump(2) << "\n";
    out.close();
    if (!out) {
        std::cerr << "cloud-publisher: failed writing manifest " << tmp << std::endl;
        return false;
    }
    std::error_code ec2;
    std::filesystem::rename(tmp, manifest_path, ec2);
    if (ec2) {
        std::cerr << "cloud-publisher: cannot rename manifest: " << ec2.message() << std::endl;
        return false;
    }
    return true;
}

}  // namespace cloud_publisher
