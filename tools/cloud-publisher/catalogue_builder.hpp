#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace cloud_publisher {

// One track to be published. Remote track IDs are stable, opaque identifiers
// assigned by the publisher (never derived from filenames or object paths).
struct CloudTrack {
    std::string remote_track_id;   // stable opaque ID
    std::string sha256;            // file SHA-256 (lowercase hex)
    std::string audio_md5;         // FLAC STREAMINFO audio MD5 (hex; empty when unavailable)
    std::string source_path;       // local file that was published
    int64_t source_inode = 0;      // for publisher-state lookup
    int64_t source_device = 0;
    std::string title;
    std::string artist;
    std::string album;
    std::string album_artist;
    std::string genre;
    int track_no = 0;
    int disc_no = 0;
    int year = 0;
    int sample_rate = 0;
    int bit_depth = 0;
    int channels = 0;
    int64_t duration_ms = 0;
    uint64_t size = 0;
    bool has_seektable = false;
    std::string object_key;        // bucket object key, e.g. "media/<id>/original.flac"
    std::string artwork_sha256;    // SHA-256 of embedded artwork (empty when none)
    std::string artwork_object_key; // bucket object key of the extracted artwork, e.g. "artwork/<sha256>.jpg"
    uint64_t artwork_size = 0;     // byte size of the extracted artwork object
    bool needs_upload = true;      // set false when already in bucket (unchanged)
};

// Result of building a catalogue database.
struct CatalogueArtifact {
    std::filesystem::path db_path;
    std::string sha256;            // SHA-256 of the catalogue file
    uint64_t size = 0;             // byte size of the catalogue file
};

// SHA-256 helpers (used by both catalogue_builder and publisher).
std::string sha256_hex(const void* data, unsigned long len);
std::optional<std::string> sha256_file(const std::filesystem::path& path);

// Build a read-only catalogue SQLite database at out_db_path from tracks.
//
// Schema (compatible with RemoteCatalogueManager in backend/src/remote/):
//
//   CREATE TABLE files (
//       sha256       TEXT PRIMARY KEY,
//       size         INTEGER NOT NULL,
//       audio_md5    TEXT,
//       duration_ms  INTEGER,
//       sample_rate  INTEGER,
//       bit_depth    INTEGER,
//       channels     INTEGER,
//       has_seektable INTEGER NOT NULL DEFAULT 0,
//       repository_path TEXT
//   );
//
//   CREATE TABLE tracks (
//       id              TEXT PRIMARY KEY,
//       file_sha256     TEXT NOT NULL REFERENCES files(sha256),
//       title           TEXT NOT NULL,
//       artist          TEXT NOT NULL,
//       album           TEXT,
//       album_artist    TEXT,
//       genre           TEXT,
//       track_no        INTEGER,
//       disc_no         INTEGER,
//       year            INTEGER,
//       artwork_sha256  TEXT
//   );
//
//   PRAGMA user_version = 1;
//
// Returns the catalogue artifact (path + SHA-256 + size) used by the manifest.
bool build_catalogue_db(const std::vector<CloudTrack>& tracks,
                        const std::filesystem::path& out_db_path,
                        CatalogueArtifact& out);

// Write a publication manifest (manifests/current.json) identifying the
// active catalogue snapshot.
//
// {
//   "format_version": 1,
//   "generation": 42,
//   "catalogue_key": "catalogues/catalogue-42.sqlite",
//   "catalogue_sha256": "<hex>",
//   "catalogue_size": 1234567,
//   "generated_at": "2026-12-20T00:00:00Z"
// }
//
// The publisher must publish media objects first, then the catalogue, then
// the manifest last (so a client never sees a manifest referencing a missing
// catalogue).
bool write_manifest(const std::filesystem::path& manifest_path,
                    int64_t generation,
                    const std::string& catalogue_key,
                    const std::string& catalogue_sha256,
                    uint64_t catalogue_size);

}  // namespace cloud_publisher
