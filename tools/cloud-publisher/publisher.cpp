// cloud-publisher — standalone tool to publish a local music library to the
// Hugging Face Storage Bucket.
//
// It scans a local music folder, extracts metadata (TagLib), computes SHA-256
// and FLAC STREAMINFO audio MD5, assigns stable remote track IDs, builds a
// read-only catalogue SQLite snapshot and writes manifests/current.json.
// New and changed FLAC objects are uploaded to the bucket via the AWS CLI
// (configured profile, SigV4 handled by the CLI). Dry-run by default.
//
// See cloudside.md Part 3 (publisher) and Phase 2.

#include "catalogue_builder.hpp"

#include <taglib/fileref.h>
#include <taglib/tag.h>
#include <taglib/audioproperties.h>
#include <taglib/flacfile.h>
#include <taglib/flacmetadatablock.h>
#include <taglib/attachedpictureframe.h>

#include <glib.h>
#include <json.hpp>
#include <sqlite3.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <random>
#include <fstream>
#include <iostream>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <sys/stat.h>
#include <vector>

namespace cloud_publisher {

constexpr int kCatalogueUserVersion = 1;
constexpr const char* kBucketEndpoint = "https://Lord731095.s3.hf.co";
constexpr const char* kBucketName = "lollypop-cloud";

const std::set<std::string>& audio_extensions() {
    static const std::set<std::string> exts = {
        ".flac", ".mp3", ".ogg", ".opus", ".wav", ".m4a", ".aac",
        ".wv", ".ape", ".mpc", ".wma", ".alac", ".aiff", ".au"
    };
    return exts;
}

std::string lower_ext(const std::filesystem::path& p) {
    std::string ext = p.extension().string();
    for (auto& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return ext;
}

// Publisher state database: maps a source file to its stable remote track ID.
//
//   CREATE TABLE IF NOT EXISTS published_files (
//       source_path   TEXT NOT NULL,
//       source_inode  INTEGER NOT NULL,
//       source_device INTEGER NOT NULL,
//       remote_track_id TEXT PRIMARY KEY,
//       object_key    TEXT NOT NULL,
//       sha256        TEXT NOT NULL,
//       audio_md5     TEXT,
//       generation    INTEGER NOT NULL,
//       updated_at    INTEGER NOT NULL
//   );
//
// Keyed by remote_track_id; lookups happen by source_path (+inode/device) and
// by sha256 (content identity) so renamed files keep their ID.
class PublisherState {
public:
    explicit PublisherState(std::filesystem::path db_path) : db_path_(std::move(db_path)) {}

    bool open() {
        std::error_code ec;
        std::filesystem::create_directories(db_path_.parent_path(), ec);
        if (sqlite3_open_v2(db_path_.string().c_str(), &db_,
                            SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) != SQLITE_OK) {
            std::cerr << "cloud-publisher: cannot open state DB " << db_path_
                      << ": " << sqlite3_errmsg(db_) << std::endl;
            if (db_) sqlite3_close(db_);
            db_ = nullptr;
            return false;
        }
        return exec(
            "CREATE TABLE IF NOT EXISTS published_files ("
            "source_path   TEXT NOT NULL,"
            "source_inode  INTEGER NOT NULL,"
            "source_device INTEGER NOT NULL,"
            "remote_track_id TEXT PRIMARY KEY,"
            "object_key    TEXT NOT NULL,"
            "sha256        TEXT NOT NULL,"
            "audio_md5     TEXT,"
            "generation    INTEGER NOT NULL,"
            "updated_at    INTEGER NOT NULL"
            ");"
            "CREATE INDEX IF NOT EXISTS idx_published_path ON published_files(source_path);"
            "CREATE INDEX IF NOT EXISTS idx_published_sha ON published_files(sha256);");
    }

    ~PublisherState() { if (db_) sqlite3_close(db_); }

    // Returns the previously published remote_track_id for a source path, or
    // nullopt when never published. Also fills existing_sha/audio_md5 when
    // the file content matches (so the ID is preserved across renames).
    std::optional<std::string> lookup(const std::string& path, int64_t inode,
                                      int64_t device, std::string& existing_sha,
                                      std::string& existing_audio_md5) {
        if (!db_) return std::nullopt;
        existing_sha.clear();
        existing_audio_md5.clear();
        sqlite3_stmt* stmt = nullptr;
        const char* sql =
            "SELECT remote_track_id, sha256, audio_md5 FROM published_files "
            "WHERE source_path = ? AND source_inode = ? AND source_device = ? LIMIT 1;";
        if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return std::nullopt;
        sqlite3_bind_text(stmt, 1, path.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 2, inode);
        sqlite3_bind_int64(stmt, 3, device);
        std::optional<std::string> id;
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            id = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
            if (sqlite3_column_text(stmt, 1))
                existing_sha = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
            if (sqlite3_column_text(stmt, 2))
                existing_audio_md5 = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
        }
        sqlite3_finalize(stmt);
        return id;
    }

    // Find a remote_track_id already assigned to identical content (by SHA-256),
    // so a renamed/re-moved file keeps its ID.
    std::optional<std::string> find_by_sha256(const std::string& sha256) {
        if (!db_) return std::nullopt;
        sqlite3_stmt* stmt = nullptr;
        const char* sql =
            "SELECT remote_track_id FROM published_files WHERE sha256 = ? LIMIT 1;";
        if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return std::nullopt;
        sqlite3_bind_text(stmt, 1, sha256.c_str(), -1, SQLITE_TRANSIENT);
        std::optional<std::string> id;
        if (sqlite3_step(stmt) == SQLITE_ROW)
            id = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        sqlite3_finalize(stmt);
        return id;
    }

    // Insert or update the state row for a published file.
    bool upsert(const std::string& path, int64_t inode, int64_t device,
                const std::string& remote_track_id, const std::string& object_key,
                const std::string& sha256, const std::string& audio_md5,
                int64_t generation) {
        if (!db_) return false;
        auto now = static_cast<int64_t>(
            std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count());
        sqlite3_stmt* stmt = nullptr;
        const char* sql =
            "INSERT INTO published_files "
            "(source_path, source_inode, source_device, remote_track_id, object_key, "
            " sha256, audio_md5, generation, updated_at) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?) "
            "ON CONFLICT(remote_track_id) DO UPDATE SET "
            "source_path=excluded.source_path, source_inode=excluded.source_inode, "
            "source_device=excluded.source_device, object_key=excluded.object_key, "
            "sha256=excluded.sha256, audio_md5=excluded.audio_md5, "
            "generation=excluded.generation, updated_at=excluded.updated_at;";
        if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
        sqlite3_bind_text(stmt, 1, path.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 2, inode);
        sqlite3_bind_int64(stmt, 3, device);
        sqlite3_bind_text(stmt, 4, remote_track_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 5, object_key.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 6, sha256.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 7, audio_md5.empty() ? nullptr : audio_md5.c_str(), -1,
                          SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 8, generation);
        sqlite3_bind_int64(stmt, 9, now);
        bool ok = sqlite3_step(stmt) == SQLITE_DONE;
        sqlite3_finalize(stmt);
        return ok;
    }

private:
    bool exec(const char* sql) {
        char* err = nullptr;
        int rc = sqlite3_exec(db_, sql, nullptr, nullptr, &err);
        if (err) { sqlite3_free(err); err = nullptr; }
        return rc == SQLITE_OK;
    }
    std::filesystem::path db_path_;
    sqlite3* db_ = nullptr;
};

// Read a uint32 big-endian value.
uint32_t be32(const unsigned char* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

// Parse the FLAC STREAMINFO block from the raw bytes.
struct FlacStreamInfo {
    std::string audio_md5;
    int sample_rate = 0;
    int bit_depth = 0;
    int channels = 0;
    uint64_t total_samples = 0;
    bool has_seektable = false;
};

std::optional<FlacStreamInfo> read_flac_streaminfo(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::nullopt;

    char sig[4];
    if (!in.read(sig, 4) || std::memcmp(sig, "fLaC", 4) != 0) return std::nullopt;

    FlacStreamInfo info;
    while (in) {
        unsigned char header[4];
        if (!in.read(reinterpret_cast<char*>(header), 4)) break;
        bool last = (header[0] & 0x80) != 0;
        uint32_t block_type = header[0] & 0x7F;
        // FLAC block length is a 24-bit big-endian value (header[1..3]).
        uint32_t length = (static_cast<uint32_t>(header[1]) << 16) |
                          (static_cast<uint32_t>(header[2]) << 8) |
                          static_cast<uint32_t>(header[3]);

        if (block_type == 0) {  // STREAMINFO
            std::vector<unsigned char> data(length);
            if (!in.read(reinterpret_cast<char*>(data.data()),
                         static_cast<std::streamsize>(length)))
                break;
            const unsigned char* p = data.data();
            if (length < 18 + 16) break;
            info.sample_rate = static_cast<int>((be32(p + 10) >> 12) & 0xFFFFF);
            info.bit_depth = static_cast<int>(((be32(p + 12) >> 4) & 0x1F) + 1);
            info.channels = static_cast<int>(((be32(p + 12) >> 1) & 0x07) + 1);
            info.total_samples =
                ((static_cast<uint64_t>(be32(p + 13) & 0x0FFFFFFF) << 8) | p[16]);
            std::string md5 = sha256_hex(p + 18, 16);  // MD5 is 16 raw bytes -> hex
            info.audio_md5 = md5;
            break;
        } else if (block_type == 3) {  // SEEKTABLE
            info.has_seektable = true;
        }
        in.seekg(static_cast<std::streamsize>(length), std::ios::cur);
        if (last) break;
    }
    return info;
}

std::string generate_uuid() {
    static std::random_device rd;
    static std::mt19937_64 rng(rd());
    unsigned char bytes[16];
    for (auto& b : bytes) b = static_cast<unsigned char>(rng() & 0xFF);
    bytes[6] = (bytes[6] & 0x0F) | 0x40;  // version 4
    bytes[8] = (bytes[8] & 0x3F) | 0x80;  // variant 10xx
    static constexpr char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(36);
    for (int i = 0; i < 16; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out += '-';
        out += hex[bytes[i] >> 4];
        out += hex[bytes[i] & 0xF];
    }
    return out;
}

std::string object_key_for(const std::string& remote_track_id) {
    return "media/" + remote_track_id + "/original.flac";
}

int file_duration_seconds(TagLib::AudioProperties* props) {
    if (!props) return 0;
    return static_cast<int>(props->length());  // seconds
}

// Upload a local file to the HF Storage Bucket via the AWS CLI.
// The CLI handles SigV4 signing using the configured profile.
// Returns true on success.
bool upload_file(const std::filesystem::path& local_path,
                 const std::string& object_key,
                 const std::string& profile,
                 const std::string& endpoint) {
    std::string s3_uri = std::string("s3://") + kBucketName + "/" + object_key;
    std::string cmd = "aws --profile " + profile +
                      " --endpoint-url " + endpoint +
                      " s3 cp \"" + local_path.string() + "\" \"" + s3_uri + "\" " +
                      "--content-type audio/x-flac --quiet 2>&1";

    std::unique_ptr<FILE, decltype(&pclose)> pipe(popen(cmd.c_str(), "r"), pclose);
    if (!pipe) {
        std::cerr << "cloud-publisher: failed to run aws CLI for " << local_path << std::endl;
        return false;
    }
    char buffer[256];
    while (fgets(buffer, sizeof(buffer), pipe.get()) != nullptr) {
        // CLI output intentionally not logged.
    }
    int rc = pclose(pipe.release());
    if (rc != 0) {
        std::cerr << "cloud-publisher: aws CLI failed for " << local_path
                  << " (exit " << rc << ")" << std::endl;
        return false;
    }
    return true;
}

}  // namespace cloud_publisher

int main(int argc, char** argv) {
    using namespace cloud_publisher;

    // ---- argument parsing ----
    std::string music_dir;
    std::string state_dir;
    std::string catalogue_dir;
    std::string manifest_dir;
    std::string profile = "hf-write";
    std::string endpoint = kBucketEndpoint;
    int64_t generation = 1;
    bool dry_run = true;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--music-dir" && i + 1 < argc) music_dir = argv[++i];
        else if (arg == "--state-dir" && i + 1 < argc) state_dir = argv[++i];
        else if (arg == "--catalogue-dir" && i + 1 < argc) catalogue_dir = argv[++i];
        else if (arg == "--manifest-dir" && i + 1 < argc) manifest_dir = argv[++i];
        else if (arg == "--profile" && i + 1 < argc) profile = argv[++i];
        else if (arg == "--endpoint" && i + 1 < argc) endpoint = argv[++i];
        else if (arg == "--generation" && i + 1 < argc) generation = std::stoll(argv[++i]);
        else if (arg == "--dry-run") dry_run = true;
        else if (arg == "--upload") dry_run = false;
        else if (arg == "--help" || arg == "-h") {
            std::cout <<
"Usage: cloud-publisher --music-dir DIR --state-dir DIR --catalogue-dir DIR --manifest-dir DIR\n"
"  [--profile PROFILE] [--endpoint URL] [--generation N] [--dry-run|--upload]\n"
"  Default profile: hf-write (uploads), hf-readonly (client reads).\n";
            return 0;
        } else {
            std::cerr << "cloud-publisher: unknown argument: " << arg << std::endl;
            return 2;
        }
    }

    if (music_dir.empty() || state_dir.empty() || catalogue_dir.empty() ||
        manifest_dir.empty()) {
        std::cerr <<
"cloud-publisher: --music-dir, --state-dir, --catalogue-dir and --manifest-dir are required.\n"
"Run with --help for usage.\n";
        return 2;
    }

    std::error_code ec;
    if (!std::filesystem::is_directory(music_dir, ec)) {
        std::cerr << "cloud-publisher: music dir not found: " << music_dir << std::endl;
        return 1;
    }

    // ---- open publisher state (stable remote IDs) ----
    PublisherState state(std::filesystem::path(state_dir) / "publisher-state.sqlite");
    if (!state.open()) return 1;

    // Temp artwork files awaiting upload (remote_track_id -> temp path).
    std::unordered_map<std::string, std::filesystem::path> artwork_tmp_files;

    // ---- scan + extract metadata ----
    std::vector<CloudTrack> tracks;
    int scanned = 0, skipped = 0, unchanged = 0, changed = 0, new_tracks = 0;

    for (const auto& entry :
         std::filesystem::recursive_directory_iterator(music_dir,
                                                       std::filesystem::directory_options::skip_permission_denied)) {
        std::error_code e;
        if (!entry.is_regular_file(e)) continue;
        if (!audio_extensions().count(lower_ext(entry.path()))) continue;

        std::error_code st_ec;
        auto fstatus = std::filesystem::status(entry.path(), st_ec);
        if (st_ec) { ++skipped; continue; }
        auto perms = std::filesystem::status(entry.path()).permissions();
        if ((perms & std::filesystem::perms::owner_read) == std::filesystem::perms::none) {
            ++skipped;
            continue;
        }
        uintmax_t fsize = std::filesystem::file_size(entry.path(), e);
        if (e || fsize == 0) { ++skipped; continue; }

        struct stat st{};
        if (::stat(entry.path().c_str(), &st) != 0) { ++skipped; continue; }

        ++scanned;

        // SHA-256 of the file (content identity).
        std::string sha = sha256_file(entry.path()).value_or(std::string{});
        if (sha.empty()) { ++skipped; continue; }

        // Determine remote track ID: preserve existing, else reuse by SHA-256
        // (renamed file), else generate a new stable ID.
        std::string existing_sha, existing_audio_md5;
        std::optional<std::string> id = state.lookup(entry.path().string(), st.st_ino, st.st_dev,
                                                     existing_sha, existing_audio_md5);
        if (!id) id = state.find_by_sha256(sha);
        bool is_new = !id.has_value();
        if (!id) id = generate_uuid();

        // TagLib metadata.
        TagLib::FileRef ref(entry.path().string().c_str());
        if (!ref.file() || ref.isNull()) { ++skipped; continue; }

        TagLib::Tag* tag = ref.tag();
        TagLib::AudioProperties* props = ref.audioProperties();

        CloudTrack ct;
        ct.remote_track_id = *id;
        ct.source_path = entry.path().string();
        ct.source_inode = static_cast<int64_t>(st.st_ino);
        ct.source_device = static_cast<int64_t>(st.st_dev);
        ct.sha256 = sha;
        ct.size = static_cast<uint64_t>(fsize);
        ct.title = tag->title().to8Bit(true);
        ct.artist = tag->artist().to8Bit(true);
        ct.album = tag->album().to8Bit(true);
        ct.album_artist = std::string{};  // TagLib::Tag has no albumArtist()
        ct.genre = tag->genre().to8Bit(true);
        ct.track_no = static_cast<int>(tag->track());
        ct.disc_no = 0;  // TagLib::Tag has no disc()
        ct.year = static_cast<int>(tag->year());
        ct.duration_ms = static_cast<int64_t>(file_duration_seconds(props)) * 1000;
        ct.object_key = object_key_for(*id);

        // FLAC streaminfo: audio MD5, sample rate, bit depth, channels, seektable.
        if (lower_ext(entry.path()) == ".flac") {
            if (auto si = read_flac_streaminfo(entry.path())) {
                ct.audio_md5 = si->audio_md5;
                ct.sample_rate = si->sample_rate;
                ct.bit_depth = si->bit_depth;
                ct.channels = si->channels;
                ct.duration_ms = static_cast<int64_t>(si->total_samples) * 1000 /
                                 (si->sample_rate ? si->sample_rate : 1);
                ct.has_seektable = si->has_seektable;
            }
        }

        // Embedded artwork: SHA-256 + extracted object (for cloud artwork URL).
        if (auto* flac = dynamic_cast<TagLib::FLAC::File*>(ref.file())) {
            TagLib::String picture_key("PICTURE");
            if (flac->complexPropertyKeys().contains(picture_key)) {
                TagLib::List<TagLib::VariantMap> pictures =
                    flac->complexProperties(picture_key);
                if (!pictures.isEmpty()) {
                    const TagLib::VariantMap& vm = pictures.front();
                    TagLib::ByteVector data = vm[TagLib::String("data")].toByteVector();
                    ct.artwork_sha256 = sha256_hex(
                        reinterpret_cast<const unsigned char*>(data.data()),
                        static_cast<unsigned long>(data.size()));

                    // Determine file extension from the picture MIME type.
                    std::string ext = ".jpg";
                    if (vm.contains(TagLib::String("mimeType"))) {
                        TagLib::String mime = vm[TagLib::String("mimeType")].toString();
                        std::string mime_str = mime.to8Bit(true);
                        if (mime_str.find("image/png") != std::string::npos) ext = ".png";
                        else if (mime_str.find("image/jpeg") != std::string::npos) ext = ".jpg";
                        else if (mime_str.find("image/webp") != std::string::npos) ext = ".webp";
                        else if (mime_str.find("image/gif") != std::string::npos) ext = ".gif";
                    }

                    // Write extracted artwork to a temp file for later upload.
                    std::error_code rm_ec;
                    auto art_tmp = std::filesystem::temp_directory_path() /
                                   ("lollypop-artwork-" + *id + ext);
                    std::ofstream out(art_tmp, std::ios::binary);
                    if (out) {
                        out.write(reinterpret_cast<const char*>(data.data()),
                                  static_cast<std::streamsize>(data.size()));
                        out.close();
                        ct.artwork_object_key = "artwork/" + ct.artwork_sha256 + ext;
                        ct.artwork_size = static_cast<uint64_t>(data.size());
                        artwork_tmp_files[*id] = art_tmp;
                    } else {
                        std::filesystem::remove(art_tmp, rm_ec);
                    }
                }
            }
        }

        // Change detection: same source path + same SHA-256 => unchanged.
        if (!is_new && existing_sha == sha && existing_audio_md5 == ct.audio_md5) {
            ++unchanged;
            ct.needs_upload = false;
        } else if (is_new) {
            ++new_tracks;
        } else {
            ++changed;
        }

        tracks.push_back(std::move(ct));
    }

    // ---- upload new/changed FLAC objects to the bucket ----
    int uploaded = 0, upload_failed = 0;
    if (!dry_run) {
        std::cout << "cloud-publisher: uploading " << (new_tracks + changed)
                  << " object(s) to " << endpoint << " bucket " << kBucketName << "\n";
        for (const auto& t : tracks) {
            if (!t.needs_upload) continue;
            if (upload_file(std::filesystem::path(t.source_path), t.object_key, profile, endpoint)) {
                ++uploaded;
            } else {
                ++upload_failed;
            }
        }

        // ---- upload extracted artwork objects to the bucket ----
        int artwork_uploaded = 0, artwork_failed = 0;
        for (const auto& t : tracks) {
            if (t.artwork_object_key.empty()) continue;
            auto it = artwork_tmp_files.find(t.remote_track_id);
            if (it == artwork_tmp_files.end()) continue;
            if (upload_file(it->second, t.artwork_object_key, profile, endpoint)) {
                ++artwork_uploaded;
            } else {
                ++artwork_failed;
            }
        }
        if (artwork_uploaded > 0 || artwork_failed > 0) {
            std::cout << "cloud-publisher: uploaded " << artwork_uploaded
                      << " artwork object(s) (" << artwork_failed << " failed)\n";
        }
    }

    // Clean up temp artwork files now that uploads are done (or skipped in dry-run).
    for (auto& [id, tmp_path] : artwork_tmp_files) {
        std::error_code rm_ec;
        std::filesystem::remove(tmp_path, rm_ec);
    }
    artwork_tmp_files.clear();

    // ---- build catalogue + manifest ----
    std::filesystem::create_directories(catalogue_dir, ec);
    std::filesystem::create_directories(manifest_dir, ec);

    std::string catalogue_name = "catalogue-" + std::to_string(generation) + ".sqlite";
    auto catalogue_path = std::filesystem::path(catalogue_dir) / catalogue_name;

    CatalogueArtifact artifact;
    if (!build_catalogue_db(tracks, catalogue_path, artifact)) {
        std::cerr << "cloud-publisher: failed to build catalogue database" << std::endl;
        return 1;
    }

    auto manifest_path = std::filesystem::path(manifest_dir) / "current.json";
    if (!write_manifest(manifest_path, generation, catalogue_name,
                        artifact.sha256, artifact.size)) {
        std::cerr << "cloud-publisher: failed to write manifest" << std::endl;
        return 1;
    }

    // ---- upload catalogue snapshot and manifest ----
    if (!dry_run) {
        if (upload_file(catalogue_path, "catalogues/" + catalogue_name, profile, endpoint)) {
            std::cout << "cloud-publisher: catalogue uploaded to catalogues/" << catalogue_name
                      << "\n";
        } else {
            ++upload_failed;
            std::cerr << "cloud-publisher: failed to upload catalogue snapshot\n";
        }
        if (upload_file(manifest_path, "manifests/current.json", profile, endpoint)) {
            std::cout << "cloud-publisher: manifest uploaded to manifests/current.json\n";
        } else {
            ++upload_failed;
            std::cerr << "cloud-publisher: failed to upload manifest\n";
        }
    }

    // ---- persist publisher state (stable IDs) ----
    for (const auto& t : tracks) {
        if (!state.upsert(t.source_path, t.source_inode, t.source_device,
                          t.remote_track_id, t.object_key, t.sha256, t.audio_md5,
                          generation)) {
            std::cerr << "cloud-publisher: warning: state upsert failed for " << t.remote_track_id
                      << std::endl;
        }
    }

    // ---- report ----
    std::cout << "cloud-publisher: scan complete\n"
              << "  scanned:     " << scanned << "\n"
              << "  new:         " << new_tracks << "\n"
              << "  changed:     " << changed << "\n"
              << "  unchanged:   " << unchanged << "\n"
              << "  skipped:     " << skipped << "\n"
              << "  uploaded:    " << uploaded << "\n"
              << "  upload_fail: " << upload_failed << "\n"
              << "  catalogue:   " << catalogue_path << " (" << artifact.size << " bytes, "
              << artifact.sha256 << ")\n"
              << "  manifest:    " << manifest_path << "\n"
              << "  mode:        " << (dry_run ? "dry-run (no upload)" : "upload") << "\n";

    if (dry_run) {
        std::cout << "cloud-publisher: dry-run only; no objects uploaded. Re-run with --upload "
                     "to push to the bucket.\n";
    } else if (upload_failed > 0) {
        std::cerr << "cloud-publisher: completed with " << upload_failed
                  << " upload failure(s).\n";
        return 1;
    }

    return 0;
}
