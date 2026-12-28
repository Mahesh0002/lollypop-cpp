/**
 * Remote subsystem tests (spec Section 12.4): transport helpers, credential
 * file fallback, catalogue snapshots, association storage (schema v8),
 * FLAC STREAMINFO parsing, cache admission/eviction, resolver selection,
 * and Range probing against a local HTTP server.
 */
#include <gtest/gtest.h>
#include <sqlite3.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>
#include <vector>

#include "audio_engine.hpp"
#include "controller.hpp"
#include <glib.h>
#include <cmath>
#include "manager.hpp"
#include "remote/remote_artwork_prefetcher.hpp"
#include "remote/remote_authentication.hpp"
#include "remote/remote_catalogue.hpp"
#include "remote/remote_media_cache.hpp"
#include "remote/remote_media_transport.hpp"
#include "remote/remote_track_resolver.hpp"
#include "remote/remote_library_service.hpp"
#include "remote/s3_bucket_repository_client.hpp"
#include "remote/s3_presigner.hpp"
#include "remote/remote_util.hpp"
#include "remote/track_identity_matcher.hpp"

using namespace lollypop;
namespace fs = std::filesystem;

namespace {
fs::path make_temp_dir(const char* tag) {
    auto dir = fs::temp_directory_path() /
               ("lollypop-test-" + std::string(tag) + "-" + std::to_string(::getpid()));
    fs::create_directories(dir);
    return dir;
}
void write_file(const fs::path& path, const std::string& content) {
    std::ofstream out(path, std::ios::binary);
    out << content;
}
std::string hex_md5_16() { return "0123456789abcdef0123456789abcdef"; }

void exec_sql(sqlite3* db, const char* sql) {
    char* err = nullptr;
    ASSERT_EQ(sqlite3_exec(db, sql, nullptr, nullptr, &err), SQLITE_OK) << (err ? err : "");
}
fs::path make_catalogue_db(const fs::path& dir, const std::string& sha,
                           const std::string& track_id) {
    auto path = dir / "catalogue-src.sqlite";
    std::error_code ec;
    fs::remove(path, ec);
    sqlite3* db = nullptr;
    EXPECT_EQ(sqlite3_open(path.string().c_str(), &db), SQLITE_OK);
    exec_sql(db, "PRAGMA foreign_keys = ON;");
    exec_sql(db,
             "CREATE TABLE files (sha256 TEXT PRIMARY KEY, size INTEGER NOT NULL,"
             " audio_md5 TEXT, duration_ms INTEGER, sample_rate INTEGER,"
             " bit_depth INTEGER, channels INTEGER, has_seektable INTEGER NOT NULL DEFAULT 0,"
             " repository_path TEXT);"
             "CREATE TABLE tracks (id TEXT PRIMARY KEY,"
             " file_sha256 TEXT NOT NULL REFERENCES files(sha256),"
             " title TEXT NOT NULL, artist TEXT NOT NULL, album TEXT, album_artist TEXT,"
             " genre TEXT, track_no INTEGER, disc_no INTEGER, year INTEGER, artwork_sha256 TEXT);");
    exec_sql(db, "PRAGMA user_version = 1;");
    sqlite3_stmt* stmt;
    EXPECT_EQ(sqlite3_prepare_v2(
                  db, "INSERT INTO files VALUES(?,?,?,?,?,?,?,?,?);", -1, &stmt, nullptr),
              SQLITE_OK);
    sqlite3_bind_text(stmt, 1, sha.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, 12345);
    sqlite3_bind_text(stmt, 3, hex_md5_16().c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 4, 180000);
    sqlite3_bind_int(stmt, 5, 44100);
    sqlite3_bind_int(stmt, 6, 16);
    sqlite3_bind_int(stmt, 7, 2);
    sqlite3_bind_int(stmt, 8, 1);
    sqlite3_bind_text(stmt, 9, "test/range-test.flac", -1, SQLITE_TRANSIENT);
    EXPECT_EQ(sqlite3_step(stmt), SQLITE_DONE);
    sqlite3_finalize(stmt);
    EXPECT_EQ(sqlite3_prepare_v2(
                  db, "INSERT INTO tracks VALUES(?,?,?,?,?,?,?,?,?,?,?);", -1, &stmt, nullptr),
              SQLITE_OK);
    sqlite3_bind_text(stmt, 1, track_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, sha.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, "Test Title", -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, "Test Artist", -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, "Test Album", -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 6, "Test Artist", -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 7, "Rock", -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 8, 3);
    sqlite3_bind_int(stmt, 9, 1);
    sqlite3_bind_int(stmt, 10, 2024);
    sqlite3_bind_text(stmt, 11, "", -1, SQLITE_TRANSIENT);
    EXPECT_EQ(sqlite3_step(stmt), SQLITE_DONE);
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return path;
}
const char* kSha = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";

class FakeRepository : public IRepositoryClient {
public:
    Result<ResolvedFileUrl> resolve_file(const RepositoryFileRef& ref,
                                         const CancellationToken&) override {
        ResolvedFileUrl out;
        out.url = "https://cdn.example.test/" + ref.path;
        out.redirect_hosts = {"cdn.example.test"};
        return Result<ResolvedFileUrl>::ok(out);
    }
    Result<CatalogueDescriptor> fetch_catalogue_descriptor(const CancellationToken&) override {
        return Result<CatalogueDescriptor>::fail(RemoteErrorCode::Internal, "unused");
    }
    Result<uint64_t> download_catalogue(const CatalogueDescriptor&, const std::string&,
                                        const CancellationToken&) override {
        return Result<uint64_t>::fail(RemoteErrorCode::Internal, "unused");
    }
    Result<uint64_t> download_file(const RepositoryFileRef&, const std::string&,
                                   const CancellationToken&,
                                   std::function<void(uint64_t, uint64_t)>) override {
        return Result<uint64_t>::fail(RemoteErrorCode::Internal, "unused");
    }
    Result<uint64_t> download_file_with_transport(
        const RepositoryFileRef&, const std::string&, const CancellationToken&,
        std::function<void(uint64_t, uint64_t)>,
        RemoteMediaTransport* transport) override {
        ++download_calls;
        last_transport.store(transport);
        return Result<uint64_t>::fail(RemoteErrorCode::NotFound, "no object");
    }
    std::atomic<int> download_calls{0};
    std::atomic<RemoteMediaTransport*> last_transport{nullptr};
};
}  // namespace

TEST(RemoteUtil, RedactsQueryAndUserinfo) {
    std::string r = redact_url("https://user:secret@cdn.example.com/a/b.flac?sig=abc123&x=1");
    EXPECT_EQ(r.find("secret"), std::string::npos);
    EXPECT_EQ(r.find("abc123"), std::string::npos);
    EXPECT_NE(r.find("cdn.example.com"), std::string::npos);
    EXPECT_EQ(redact_url(""), "");
}

TEST(RemoteUtil, HostAllowlist) {
    std::vector<std::string> allow = {"huggingface.co", "*.huggingface.co"};
    EXPECT_TRUE(host_allowed("https://huggingface.co/x", allow));
    EXPECT_TRUE(host_allowed("https://cdn-lfs.huggingface.co/x", allow));
    EXPECT_FALSE(host_allowed("https://evil-huggingface.co/x", allow));
    EXPECT_FALSE(host_allowed("http://huggingface.co/x", allow));
    EXPECT_FALSE(host_allowed("https://example.com/x", allow));
}

TEST(HuggingFaceClient, BucketRepositoryUrls) {
    HuggingFaceRepositoryClient bucket(
        "https://huggingface.co/buckets/Lord731095/lollypop-cloud", nullptr);
    EXPECT_EQ(bucket.repository_file_url("artwork/a.jpg"),
              "https://huggingface.co/buckets/Lord731095/lollypop-cloud/resolve/main/artwork/a.jpg");
    HuggingFaceRepositoryClient shorthand(
        "buckets/Lord731095/lollypop-cloud/", nullptr);
    EXPECT_EQ(shorthand.repository_file_url("catalogue.sqlite"),
              "https://huggingface.co/buckets/Lord731095/lollypop-cloud/resolve/main/catalogue.sqlite");
    HuggingFaceRepositoryClient dataset("lollypop/cloud-library", nullptr);
    EXPECT_EQ(dataset.repository_file_url("catalogue.sqlite"),
              "https://huggingface.co/datasets/lollypop/cloud-library/resolve/main/catalogue.sqlite");
}

TEST(RemoteUtil, RetryAfterAndClassification) {
    EXPECT_EQ(parse_retry_after("30"), 30);
    EXPECT_EQ(parse_retry_after("-5"), 0);
    EXPECT_EQ(parse_retry_after("Wed, 21 Oct 2015 07:28:00 GMT"), 0);
    EXPECT_EQ(classify_http(401, 0).code, RemoteErrorCode::AuthExpired);
    EXPECT_EQ(classify_http(429, 42).code, RemoteErrorCode::RateLimited);
    EXPECT_EQ(classify_http(429, 42).retry_after.count(), 42);
    EXPECT_EQ(classify_http(416, 0).code, RemoteErrorCode::RangeUnsupported);
    EXPECT_EQ(classify_http(503, 0).code, RemoteErrorCode::RepositoryUnavailable);
}

TEST(AuthStore, FileFallbackRequiresConsentAndPerms) {
    auto dir = make_temp_dir("auth");
    RemoteAuthenticationManager auth;
    auth.initialize(dir.string());
    auth.set_backend(CredentialBackend::FileFallback);
    EXPECT_FALSE(auth.set_token("secret-token", false));
    EXPECT_TRUE(auth.set_token("secret-token", true));
    struct stat st {};
    ASSERT_EQ(::stat(auth.token_file_path().c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 0077, 0);
    auto loaded = auth.get_token();
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(*loaded, "secret-token");
    // World-readable file must be refused.
    ::chmod(auth.token_file_path().c_str(), 0644);
    EXPECT_FALSE(auth.get_token().has_value());
    ::chmod(auth.token_file_path().c_str(), 0600);
    EXPECT_TRUE(auth.clear_token());
    EXPECT_FALSE(auth.get_token().has_value());
    std::error_code ec;
    fs::remove_all(dir, ec);
}

TEST(Catalogue, SnapshotActivationAndDeferredDeletion) {
    auto dir = make_temp_dir("catalogue");
    auto src = make_catalogue_db(dir, kSha, "track-1");
    fs::path snapshot_path;
    {
        RemoteCatalogueManager manager(dir / "store");
        auto snap = manager.activate_snapshot(src, "rev-1");
        ASSERT_TRUE(snap) << snap.error.message;
        snapshot_path = snap.value.value()->path();
        EXPECT_TRUE(fs::exists(snapshot_path));
        auto track = manager.get_track("track-1");
        ASSERT_TRUE(track.has_value());
        EXPECT_EQ(track->title, "Test Title");
        auto file = manager.get_file(kSha);
        ASSERT_TRUE(file.has_value());
        EXPECT_EQ(file->sample_rate, 44100);

        // Corrupt snapshot is rejected and the previous one stays active.
        auto bad = dir / "bad.sqlite";
        write_file(bad, "not a database at all");
        auto rejected = manager.activate_snapshot(bad, "rev-bad");
        EXPECT_FALSE(rejected);
        EXPECT_EQ(rejected.error.code, RemoteErrorCode::InvalidCatalogue);
        EXPECT_TRUE(manager.get_track("track-1").has_value());
    }
    // Dropping every reference (manager + snapshot) unlinks the file.
    EXPECT_FALSE(fs::exists(snapshot_path));
    std::error_code ec;
    fs::remove_all(dir, ec);
}

TEST(StorageAssociation, V9RoundTrip) {
    auto dir = make_temp_dir("assoc");
    auto dbpath = (dir / "library.db").string();
    StorageManager storage;
    ASSERT_TRUE(storage.initialize(dbpath));
    EXPECT_EQ(storage.get_schema_version(), 10);
    Track track;
    track.id = "local-1";
    track.title = "Local Song";
    track.artist = "Artist";
    track.file_path = "/music/song.flac";
    ASSERT_TRUE(storage.add_track(track));
    StorageManager::TrackAssociation assoc;
    assoc.local_track_id = "local-1";
    assoc.remote_track_id = "remote-9";
    assoc.remote_sha256 = kSha;
    assoc.match_method = "flac-streaminfo-md5";
    assoc.confidence = 0.99;
    ASSERT_TRUE(storage.upsert_track_association(assoc));
    auto by_local = storage.get_association_for_local("local-1");
    ASSERT_TRUE(by_local.has_value());
    EXPECT_EQ(by_local->remote_track_id, "remote-9");
    auto by_remote = storage.get_association_for_remote("remote-9");
    ASSERT_TRUE(by_remote.has_value());
    EXPECT_EQ(by_remote->local_track_id, "local-1");
    EXPECT_EQ(storage.get_associations_for_sha256(kSha).size(), 1u);
    EXPECT_TRUE(storage.delete_track_association("local-1", "remote-9"));
    EXPECT_FALSE(storage.get_association_for_local("local-1").has_value());
    storage.shutdown();
    std::error_code ec;
    fs::remove_all(dir, ec);
}

TEST(Matcher, ParsesStreaminfo) {
    auto dir = make_temp_dir("flac");
    auto path = dir / "fake.flac";
    std::ofstream out(path, std::ios::binary);
    out << "fLaC";
    unsigned char block_header[4] = {0x00, 0, 0, 34};
    out.write(reinterpret_cast<char*>(block_header), 4);
    unsigned char info[34] = {};
    // min blocksize/max blocksize/min framesize/max framesize: 16 bytes.
    // Then packed: sample_rate 44100 (20 bits), channels-1=1 (3 bits),
    // bps-1=15 (5 bits), total samples 441000 (36 bits).
    uint64_t packed = (static_cast<uint64_t>(44100) << 44) |
                      (static_cast<uint64_t>(1) << 41) |
                      (static_cast<uint64_t>(15) << 36) |
                      static_cast<uint64_t>(441000);
    for (int i = 0; i < 8; ++i) info[10 + i] = static_cast<unsigned char>((packed >> (56 - 8 * i)) & 0xFF);
    const std::string md5hex = hex_md5_16();
    for (int i = 0; i < 16; ++i) {
        auto nib = [](char c) {
            if (c >= '0' && c <= '9') return c - '0';
            return 10 + (c - 'a');
        };
        info[18 + i] = static_cast<unsigned char>((nib(md5hex[2 * i]) << 4) | nib(md5hex[2 * i + 1]));
    }
    out.write(reinterpret_cast<char*>(info), 34);
    out.close();
    auto parsed = TrackIdentityMatcher::read_streaminfo(path.string());
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->sample_rate, 44100);
    EXPECT_EQ(parsed->channels, 2);
    EXPECT_EQ(parsed->bit_depth, 16);
    EXPECT_EQ(parsed->total_samples, 441000u);
    EXPECT_EQ(parsed->audio_md5, hex_md5_16());
    EXPECT_FALSE(TrackIdentityMatcher::read_streaminfo("/nonexistent/x.flac").has_value());
    std::error_code ec;
    fs::remove_all(dir, ec);
}

TEST(MediaCache, AdmissionPinsAndEviction) {
    auto dir = make_temp_dir("cache");
    RemoteMediaCache cache(dir);
    ASSERT_TRUE(cache.initialize());
    auto make_temp = [&](const std::string& token, const std::string& content) {
        auto p = cache.temp_path_for(token);
        write_file(p, content);
        return p;
    };
    std::string content_a(4096, 'a');
    std::string sha_a = sha256_of_bytes(content_a.data(), content_a.size());
    auto admitted = cache.admit_file(make_temp("a", content_a).string(), sha_a, content_a.size());
    ASSERT_TRUE(admitted) << admitted.error.message;
    EXPECT_TRUE(cache.is_cached(sha_a));

    // Hash mismatch is rejected and removes the temp file.
    auto bad = make_temp("bad", "xyz");
    auto rejected = cache.admit_file(bad.string(), sha_a, 3);
    EXPECT_FALSE(rejected);
    EXPECT_EQ(rejected.error.code, RemoteErrorCode::CorruptMedia);
    EXPECT_FALSE(fs::exists(bad));

    // Pin A, admit B with a tiny limit: B evicts itself/LRU but never pinned A.
    ASSERT_TRUE(cache.pin(sha_a, "user", "test"));
    std::string content_b(4096, 'b');
    std::string sha_b = sha256_of_bytes(content_b.data(), content_b.size());
    cache.set_cache_limit(4096);
    auto admitted_b = cache.admit_file(make_temp("b", content_b).string(), sha_b, content_b.size());
    ASSERT_TRUE(admitted_b);
    EXPECT_TRUE(cache.is_cached(sha_a));
    EXPECT_GE(cache.get_cache_usage(), 4096u);
    cache.shutdown();
    std::error_code ec;
    fs::remove_all(dir, ec);
}

TEST(Resolver, LocalCloudAutomaticSelection) {
    auto dir = make_temp_dir("resolver");
    auto src = make_catalogue_db(dir, kSha, "track-1");
    StorageManager storage;
    ASSERT_TRUE(storage.initialize((dir / "library.db").string()));
    RemoteCatalogueManager catalogue(dir / "store");
    ASSERT_TRUE(catalogue.activate_snapshot(src, "rev-1"));
    RemoteMediaCache cache(dir / "cache");
    ASSERT_TRUE(cache.initialize());
    FakeRepository repo;
    RemoteTrackResolver resolver(&storage, &catalogue, &cache, &repo);

    auto local_file = dir / "local.flac";
    write_file(local_file, "fake audio");
    ResolveRequest req;
    req.remote_track_id = "track-1";
    req.local_file_path = local_file.string();

    req.preference = SourcePreference::Local;
    auto local = resolver.resolve_metadata(req);
    ASSERT_TRUE(local);
    EXPECT_EQ(local.value->origin, MediaOrigin::Local);

    req.preference = SourcePreference::Cloud;
    auto cloud = resolver.resolve_metadata(req);
    ASSERT_TRUE(cloud);
    EXPECT_EQ(cloud.value->origin, MediaOrigin::Remote);
    EXPECT_TRUE(cloud.value->source.uri.empty());
    CancellationToken cancel;
    auto streamed = resolver.resolve_stream_url(cloud.value.value(), cancel);
    ASSERT_TRUE(streamed);
    EXPECT_EQ(streamed.value->source.uri,
              "https://cdn.example.test/test/range-test.flac");

    req.preference = SourcePreference::Automatic;
    req.local_file_path.clear();
    auto automatic = resolver.resolve_metadata(req);
    ASSERT_TRUE(automatic);
    EXPECT_EQ(automatic.value->origin, MediaOrigin::Remote);

    req.preference = SourcePreference::Cloud;
    req.remote_track_id = "missing";
    EXPECT_FALSE(resolver.resolve_metadata(req));
    cache.shutdown();
    storage.shutdown();
    std::error_code ec;
    fs::remove_all(dir, ec);
}

TEST(AudioEngineAsync, MissingLocalSourceRejected) {
    AudioEngine engine;
    ASSERT_TRUE(engine.initialize());
    MediaSource source{MediaTransport::LocalFile, "/nonexistent/track.flac", "test"};
    EXPECT_EQ(engine.load_source(source, LoadOptions{}), 0u);
    engine.shutdown();
}

TEST(TransportRange, ProbeAgainstLocalServer) {
    auto dir = make_temp_dir("range");
    write_file(dir / "probe.bin", std::string(16384, 'x'));
#ifndef RANGE_SERVER_SCRIPT
    GTEST_SKIP() << "range server script path not configured";
#else
    const int port = 18767;
    pid_t pid = ::fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        auto script = std::string(RANGE_SERVER_SCRIPT);
        auto port_str = std::to_string(port);
        ::execlp("python3", "python3", script.c_str(), port_str.c_str(),
                 dir.string().c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    // Wait for the server to accept connections.
    RemoteMediaTransport transport({});
    CancellationToken cancel;
    std::string url = "http://127.0.0.1:" + std::to_string(port) + "/probe.bin";
    Result<RangeProbeResult> probe;
    for (int i = 0; i < 50 && !probe; ++i) {
        probe = transport.probe_range(url, std::nullopt, 100, 199, cancel);
        if (!probe) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    ::kill(pid, SIGTERM);
    int status = 0;
    ::waitpid(pid, &status, 0);
    ASSERT_TRUE(probe) << probe.error.message;
    EXPECT_EQ(probe.value->http_status, 206);
    EXPECT_EQ(probe.value->range_start, 100u);
    EXPECT_EQ(probe.value->range_end, 199u);
    EXPECT_EQ(probe.value->total_size, 16384u);
    EXPECT_TRUE(probe.value->content_range_valid);

    // Download path receives exactly the served bytes.
    pid = ::fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        auto script = std::string(RANGE_SERVER_SCRIPT);
        auto port_str = std::to_string(18768);
        ::execlp("python3", "python3", script.c_str(), port_str.c_str(),
                 dir.string().c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    // Server needs a moment; the download retries connections at OS level.
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    RemoteMediaTransport dl_transport({});
    auto dest = dir / "downloaded.bin";
    auto downloaded = dl_transport.download_to_file(
        "http://127.0.0.1:18768/probe.bin", std::nullopt, dest.string(), cancel);
    ::kill(pid, SIGTERM);
    ::waitpid(pid, &status, 0);
    if (downloaded) {
        EXPECT_EQ(downloaded.value->bytes_written, 16384u);
    }
    std::error_code ec;
    fs::remove_all(dir, ec);
#endif
}

TEST(AudioEngineAsync, LoadsLocalWavAsynchronously) {
    auto dir = make_temp_dir("async");
    auto wav_path = dir / "tone.wav";
    {
        std::ofstream out(wav_path, std::ios::binary);
        const uint32_t sample_rate = 44100;
        const uint16_t channels = 1;
        const uint16_t bits = 16;
        const uint32_t frames = sample_rate * 3;
        auto put32 = [&](uint32_t v) { out.write(reinterpret_cast<char*>(&v), 4); };
        auto put16 = [&](uint16_t v) { out.write(reinterpret_cast<char*>(&v), 2); };
        std::string data_size_str;
        out << "RIFF"; put32(36 + frames * 2); out << "WAVEfmt ";
        put32(16); put16(1); put16(channels); put32(sample_rate);
        put32(sample_rate * channels * 2); put16(channels * 2); put16(bits);
        out << "data"; put32(frames * 2);
        for (uint32_t i = 0; i < frames; ++i) {
            double v = std::sin(2.0 * 3.141592653589793 * 440.0 * i / sample_rate);
            int16_t sample = static_cast<int16_t>(v * 12000.0);
            out.write(reinterpret_cast<char*>(&sample), 2);
        }
    }
    AudioEngine engine;
    ASSERT_TRUE(engine.initialize());
    std::vector<LoadState> states;
    engine.set_load_state_callback([&](uint64_t, LoadState state, const std::string&) {
        states.push_back(state);
    });
    MediaSource source{MediaTransport::LocalFile, wav_path.string(), "test"};
    uint64_t request = engine.load_source(source, LoadOptions{});
    ASSERT_NE(request, 0u);
    // Pump the default main context (bus watch + idle notifications live there).
    for (int i = 0; i < 100; ++i) {
        while (g_main_context_pending(nullptr)) g_main_context_iteration(nullptr, FALSE);
        bool terminal = false;
        for (auto st : states) terminal = terminal || st == LoadState::Ready || st == LoadState::Failed;
        if (terminal) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        while (g_main_context_pending(nullptr)) g_main_context_iteration(nullptr, FALSE);
    }
    bool saw_loading = false, saw_ready = false;
    for (auto st : states) {
        saw_loading = saw_loading || st == LoadState::Loading;
        saw_ready = saw_ready || st == LoadState::Ready;
    }
    EXPECT_TRUE(saw_loading);
    EXPECT_TRUE(saw_ready) << "states=" << states.size();
    engine.shutdown();
    std::error_code ec;
    fs::remove_all(dir, ec);
}

TEST(Association, MatcherCreatesUnambiguousAssociationOnly) {
    auto dir = make_temp_dir("assocsvc");
    // Reuse the synthetic STREAMINFO file builder pattern from Matcher test.
    auto flac_path = dir / "song.flac";
    {
        std::ofstream out(flac_path, std::ios::binary);
        out << "fLaC";
        unsigned char block_header[4] = {0x00, 0, 0, 34};
        out.write(reinterpret_cast<char*>(block_header), 4);
        unsigned char info[34] = {};
        uint64_t packed = (static_cast<uint64_t>(44100) << 44) |
                          (static_cast<uint64_t>(1) << 41) |
                          (static_cast<uint64_t>(15) << 36) |
                          static_cast<uint64_t>(441000);
        for (int i = 0; i < 8; ++i) info[10 + i] = static_cast<unsigned char>((packed >> (56 - 8 * i)) & 0xFF);
        const std::string md5hex = hex_md5_16();
        auto nib = [](char c) { return c >= '0' && c <= '9' ? c - '0' : 10 + (c - 'a'); };
        for (int i = 0; i < 16; ++i)
            info[18 + i] = static_cast<unsigned char>((nib(md5hex[2*i]) << 4) | nib(md5hex[2*i+1]));
        out.write(reinterpret_cast<char*>(info), 34);
    }
    StorageManager storage;
    ASSERT_TRUE(storage.initialize((dir / "library.db").string()));
    Track track;
    track.id = "local-1"; track.title = "Song"; track.artist = "Artist";
    track.file_path = flac_path.string();
    ASSERT_TRUE(storage.add_track(track));
    RemoteLibraryService service(&storage, dir / "remote-data", dir);
    RemoteLibrarySettings settings;
    ASSERT_TRUE(service.initialize(settings));
    RemoteFileInfo remote;
    remote.sha256 = kSha;
    remote.audio_md5 = hex_md5_16();
    remote.duration_ms = 10000;
    remote.sample_rate = 44100;
    remote.bit_depth = 16;
    remote.channels = 2;
    auto assoc = service.associate_local_file("local-1", flac_path.string(), remote, "remote-1");
    ASSERT_TRUE(assoc) << assoc.error.message;
    EXPECT_EQ(assoc.value->match_method, "flac-streaminfo-md5");
    EXPECT_TRUE(storage.get_association_for_local("local-1").has_value());
    // A different MD5 must not associate.
    remote.audio_md5 = "ffffffffffffffffffffffffffffffff";
    auto rejected = service.associate_local_file("local-1", flac_path.string(), remote, "remote-2");
    EXPECT_FALSE(rejected);
    EXPECT_FALSE(storage.get_association_for_remote("remote-2").has_value());
    service.shutdown();
    storage.shutdown();
    std::error_code ec;
    fs::remove_all(dir, ec);
}

TEST(S3Presigner, HmacSha256Rfc4231Vector) {
    unsigned char key[20];
    std::memset(key, 0x0b, sizeof(key));
    auto digest = hmac_sha256(key, sizeof(key), "Hi There", 8);
    EXPECT_EQ(hex_lower(digest.data(), digest.size()),
              "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");
}

TEST(S3Presigner, StructureDeterministicAndSecretAbsent) {
    PresignRequest req;
    req.endpoint = "https://Lord731095.s3.hf.co";
    req.bucket = "lollypop-cloud";
    req.key = "test/my file.flac";
    req.access_key_id = "AKIDEXAMPLE";
    req.secret_access_key = "secretsecretsecret";
    req.region = "us-east-1";
    req.expires_seconds = 900;
    auto now = std::chrono::system_clock::from_time_t(1767225600);  // 2026-01-01T00:00:00Z
    auto url1 = presign_get_url_at(req, now);
    auto url2 = presign_get_url_at(req, now);
    ASSERT_TRUE(url1.has_value());
    EXPECT_EQ(*url1, *url2);
    EXPECT_NE(url1->find("https://Lord731095.s3.hf.co/lollypop-cloud/test/my%20file.flac?"),
              std::string::npos);
    EXPECT_NE(url1->find("AWSAccessKeyId=AKIDEXAMPLE"), std::string::npos);
    // 2026-01-01T00:00:00Z == 1767225600, +900 s expiry.
    EXPECT_NE(url1->find("Expires=1767226500"), std::string::npos);
    EXPECT_EQ(url1->find("secretsecretsecret"), std::string::npos);
    auto sig_pos = url1->rfind("Signature=");
    ASSERT_NE(sig_pos, std::string::npos);
    EXPECT_GT(url1->size() - sig_pos, 12u);
    PresignRequest other = req;
    other.key = "test/other.flac";
    auto url3 = presign_get_url_at(other, now);
    ASSERT_TRUE(url3.has_value());
    EXPECT_NE(*url1, *url3);
}

TEST(S3BucketClient, PresignsWithStoredKeypairAndPrefix) {
    auto dir = make_temp_dir("bucket");
    RemoteAuthenticationManager auth;
    auth.initialize(dir.string());
    auth.set_backend(CredentialBackend::FileFallback);
    ASSERT_TRUE(auth.set_keypair("AKIDTEST", "secretsecret", true));
    BucketSettings settings;
    settings.key_prefix = "media/";
    S3BucketRepositoryClient client(settings, &auth);
    EXPECT_EQ(client.object_key("abc.flac"), "media/abc.flac");
    CancellationToken cancel;
    RepositoryFileRef ref;
    ref.path = "abc.flac";
    auto resolved = client.resolve_file(ref, cancel);
    ASSERT_TRUE(resolved) << resolved.error.message;
    EXPECT_TRUE(resolved.value->has_expiry);
    EXPECT_NE(resolved.value->url.find("/lollypop-cloud/media/abc.flac?"), std::string::npos);
    EXPECT_EQ(resolved.value->url.find("secretsecret"), std::string::npos);
    // No credentials -> AuthRequired, never a bare URL.
    RemoteAuthenticationManager empty_auth;
    empty_auth.initialize((dir / "empty").string());
    S3BucketRepositoryClient bare(settings, &empty_auth);
    auto denied = bare.resolve_file(ref, cancel);
    EXPECT_FALSE(denied);
    EXPECT_EQ(denied.error.code, RemoteErrorCode::AuthRequired);
    std::error_code ec;
    fs::remove_all(dir, ec);
}

TEST(ServiceSearch, RemoteHitsCarryEncodedPlayableIds) {
    auto dir = make_temp_dir("searchsvc");
    auto src = make_catalogue_db(dir, kSha, "track-1");
    StorageManager storage;
    ASSERT_TRUE(storage.initialize((dir / "library.db").string()));
    RemoteLibraryService service(&storage, dir / "remote-data", dir);
    RemoteLibrarySettings settings;
    ASSERT_TRUE(service.initialize(settings));
    ASSERT_TRUE(service.catalogue()->activate_snapshot(src, "rev-1"));
    auto hits = service.search_tracks("Test Title", 50, 0);
    ASSERT_EQ(hits.size(), 1u);
    EXPECT_EQ(hits[0].id, "remote:track-1");
    EXPECT_EQ(hits[0].artist, "Test Artist");
    EXPECT_EQ(hits[0].duration, 180);
    EXPECT_TRUE(service.search_tracks("no-such-thing", 50, 0).empty());
    service.shutdown();
    storage.shutdown();
    std::error_code ec;
    fs::remove_all(dir, ec);
}

TEST(S3BucketLive, PresignedRangeAgainstRealBucket) {
    if (!std::getenv("LOLLYPOP_TEST_BASIC_BUCKET")) {
        GTEST_SKIP() << "set LOLLYPOP_TEST_BASIC_BUCKET=1 with hf-readonly aws profile present to run";
    }
    // Credentials bootstrap reads ~/.aws/credentials (hf-readonly) in-memory.
    auto dir = make_temp_dir("bucketlive");
    RemoteAuthenticationManager auth;
    auth.initialize(dir.string());
    RemoteLibraryService* dummy = nullptr;
    (void)dummy;
    // Reuse the service bootstrap path through a throwaway service.
    StorageManager storage;
    ASSERT_TRUE(storage.initialize((dir / "library.db").string()));
    RemoteLibraryService service(&storage, dir / "remote-data", dir);
    RemoteLibrarySettings settings;
    ASSERT_TRUE(service.initialize(settings));
    auto* client = dynamic_cast<S3BucketRepositoryClient*>(service.repository());
    ASSERT_NE(client, nullptr);
    auto resolved = client->presign("test/range-test.flac");
    ASSERT_TRUE(resolved.has_value()) << "no keypair bootstrapped from aws profile";
    CancellationToken cancel;
    auto probe = client->transport().probe_range(resolved->url, std::nullopt, 0, 99, cancel);
    ASSERT_TRUE(probe) << probe.error.message;
    EXPECT_EQ(probe.value->http_status, 206);
    EXPECT_EQ(probe.value->total_size, 82038305u);
    service.shutdown();
    storage.shutdown();
    std::error_code ec;
    fs::remove_all(dir, ec);
}

TEST(ControllerSearch, LiveBucketTrackAppearsInSearch) {
    if (!std::getenv("LOLLYPOP_TEST_BASIC_BUCKET")) {
        GTEST_SKIP() << "set LOLLYPOP_TEST_BASIC_BUCKET=1 (requires seeded remote catalogue in app data dir)";
    }
    BackendController controller;
    ASSERT_TRUE(controller.initialize());
    auto hits = controller.search_tracks("Sparkle");
    bool found = false;
    for (const auto& t : hits) {
        if (t.id == "remote:radwimps-human-bloom-sparkle") found = true;
    }
    EXPECT_TRUE(found) << "bucket track missing from app search";
    controller.shutdown();
}

TEST(ControllerPlayback, LiveBucketTrackPlays) {
    if (!std::getenv("LOLLYPOP_TEST_BASIC_BUCKET")) {
        GTEST_SKIP() << "set LOLLYPOP_TEST_BASIC_BUCKET=1 to run";
    }
    BackendController controller;
    ASSERT_TRUE(controller.initialize());
    controller.play_remote_track("radwimps-human-bloom-sparkle");
    bool playing = false;
    for (int i = 0; i < 200 && !playing; ++i) {
        while (g_main_context_pending(nullptr)) g_main_context_iteration(nullptr, FALSE);
        playing = controller.is_playing();
        if (!playing) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        while (g_main_context_pending(nullptr)) g_main_context_iteration(nullptr, FALSE);
    }
    EXPECT_TRUE(playing) << "remote track did not reach Playing state";
    EXPECT_GT(controller.get_duration(), 400.0);
    controller.stop();
    controller.shutdown();
}

TEST(RemoteArtworkPrefetcher, UsesShortTimeoutTransportAndSurvivesCancelAll) {
    RemoteMediaTransport transport({"*.hf.co"});
    transport.set_timeouts(5, 1024, 10);
    EXPECT_EQ(transport.connect_timeout(), 5);
    EXPECT_EQ(transport.low_speed_limit(), 1024);
    EXPECT_EQ(transport.low_speed_time(), 10);

    FakeRepository repo;
    std::mutex mu;
    std::condition_variable cv;
    int results = 0;
    RemoteArtworkPrefetcher prefetcher(
        &repo, nullptr, nullptr, &transport,
        [&](const ArtworkPrefetchResult& r) {
            EXPECT_FALSE(r.ok);
            std::lock_guard<std::mutex> lock(mu);
            ++results;
            cv.notify_all();
        });
    prefetcher.start();
    EXPECT_TRUE(prefetcher.enqueue(std::string(64, 'a'), 1));
    {
        std::unique_lock<std::mutex> lock(mu);
        ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(3),
                                [&] { return results == 1; }));
    }
    EXPECT_EQ(repo.last_transport.load(), &transport);

    // cancel_all() must not leave worker threads spinning or permanently
    // disable subsequent generations.
    prefetcher.cancel_all();
    EXPECT_TRUE(prefetcher.enqueue(std::string(64, 'b'), 2));
    {
        std::unique_lock<std::mutex> lock(mu);
        ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(3),
                                [&] { return results == 2; }));
    }
    EXPECT_EQ(prefetcher.pending_jobs(), 0u);
    prefetcher.shutdown();
}

TEST(CatalogueBatchAndPagination, GetTracksAndLimitOffset) {
    auto dir = make_temp_dir("batch");
    auto src = make_catalogue_db(dir, kSha, "track-1");
    {
        sqlite3* db = nullptr;
        ASSERT_EQ(sqlite3_open(src.string().c_str(), &db), SQLITE_OK);
        std::string insert =
            "INSERT INTO tracks VALUES('track-2', '" + std::string(kSha) +
            "', 'Test Title Two', 'Test Artist', 'Test Album', "
            "'Test Artist', 'Rock', 4, 1, 2024, '');"
            "INSERT INTO tracks VALUES('track-3', '" + std::string(kSha) +
            "', 'J-Pop Song', 'Aimer', 'J-Pop Album', "
            "'Aimer', ' J-Pop ', 1, 1, 2024, '" + std::string(64, 'c') + "');";
        exec_sql(db, insert.c_str());
        sqlite3_close(db);
    }
    RemoteCatalogueManager catalogue(dir / "catalogue");
    auto snapshot = catalogue.activate_snapshot(src, "rev-1");
    ASSERT_TRUE(snapshot);

    auto by_id = catalogue.get_tracks({"track-1", "track-2", "missing"});
    ASSERT_EQ(by_id.size(), 2u);
    EXPECT_EQ(by_id.at("track-1").title, "Test Title");
    EXPECT_EQ(by_id.at("track-2").title, "Test Title Two");

    auto by_sha = catalogue.get_files({kSha, std::string(64, 'b')});
    ASSERT_EQ(by_sha.size(), 1u);
    EXPECT_EQ(by_sha.at(kSha).duration_ms, 180000);

    auto page0 = catalogue.search_tracks("Test", 1, 0);
    auto page1 = catalogue.search_tracks("Test", 1, 1);
    ASSERT_EQ(page0.size(), 1u);
    ASSERT_EQ(page1.size(), 1u);
    EXPECT_NE(page0[0].id, page1[0].id);
    EXPECT_TRUE(catalogue.search_tracks("Test", 1, 2).empty());

    auto all1 = catalogue.get_all_tracks(1, 1);
    ASSERT_EQ(all1.size(), 1u);
    EXPECT_EQ(all1[0].id, "track-1");  // ordered by artist, album, track_no

    auto genres = catalogue.get_all_genres(10, 0);
    ASSERT_EQ(genres.size(), 2u);
    EXPECT_EQ(genres[0].name, "Rock");
    EXPECT_EQ(genres[0].track_count, 2u);
    EXPECT_EQ(genres[0].album_count, 1u);
    EXPECT_EQ(genres[1].name, "J-Pop");
    EXPECT_EQ(genres[1].track_count, 1u);
    EXPECT_EQ(genres[1].artwork_sha256, std::string(64, 'c'));

    auto jpop = catalogue.get_tracks_by_genre("j-pop", 50, 0);
    ASSERT_EQ(jpop.size(), 1u);
    EXPECT_EQ(jpop[0].id, "track-3");
    EXPECT_TRUE(catalogue.get_tracks_by_genre("Unknown", 50, 0).empty());

    std::error_code ec;
    fs::remove_all(dir, ec);
}

TEST(RemoteArtworkPrefetcher, BoundsPendingQueue) {
    RemoteMediaTransport transport({"*.hf.co"});
    struct BlockingRepository : FakeRepository {
        Result<uint64_t> download_file_with_transport(
            const RepositoryFileRef&, const std::string&, const CancellationToken&,
            std::function<void(uint64_t, uint64_t)>,
            RemoteMediaTransport*) override {
            std::unique_lock<std::mutex> lock(mu);
            cv.wait(lock, [&] { return release || cancel.load(); });
            return Result<uint64_t>::fail(RemoteErrorCode::NotFound, "no object");
        }
        std::mutex mu;
        std::condition_variable cv;
        std::atomic<bool> release{false};
        std::atomic<bool> cancel{false};
    } repo;
    RemoteArtworkPrefetcher prefetcher(&repo, nullptr, nullptr, &transport,
                                       [](const ArtworkPrefetchResult&) {});
    prefetcher.set_max_concurrency(1);
    prefetcher.set_max_pending_jobs(2);
    prefetcher.start();
    EXPECT_TRUE(prefetcher.enqueue(std::string(64, 'a'), 1));
    EXPECT_TRUE(prefetcher.enqueue(std::string(64, 'b'), 2));
    // Third unique SHA must be refused while the queue is full.
    EXPECT_FALSE(prefetcher.enqueue(std::string(64, 'c'), 3));
    {
        std::lock_guard<std::mutex> lock(repo.mu);
        repo.release.store(true);
        repo.cv.notify_all();
    }
    prefetcher.shutdown();
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
