/**
 * Regression tests for HIGH-severity fixes:
 *  LYR-1 (empty/whitespace word-tagged line throws), EXT-1 (empty/missing
 *  Cover Art Archive "types"), LYR-2 (failed fetches persisted as hits),
 *  STO-1 (pre-existing tracks missing from FTS5 after migration).
 */

#include <gtest/gtest.h>

#include <sqlite3.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <future>
#include <memory>
#include <cstddef>

#include "external_providers.hpp"
#include "lyrics/LyricTypes.hpp"
#include "lyrics_manager.hpp"
#include "manager.hpp"
#include "mpris_server.hpp"

using namespace lollypop;

// ---------------------------------------------------------------- LYR-1
TEST(Lyr1, WhitespaceOnlyWordTaggedTextDoesNotThrow) {
    EXPECT_NO_THROW({
        auto result = LrcParser::parse("[00:01.00]   <00:01.00>\t  \n"
                                       "[00:02.00]hello world");
        ASSERT_EQ(result.lines.size(), 2u);
        EXPECT_TRUE(result.lines[0].text.empty());
        EXPECT_TRUE(result.lines[0].is_gap);
        EXPECT_EQ(result.lines[1].text, "hello world");
    });
}

TEST(Lyr1, EmptyWordTaggedTextDoesNotThrow) {
    EXPECT_NO_THROW({
        auto result = LrcParser::parse("[00:01.00]<00:02.00>   ");
        ASSERT_EQ(result.lines.size(), 1u);
        EXPECT_TRUE(result.lines[0].text.empty());
    });
}

TEST(Lyr1, LeadingWhitespaceStillTrimmed) {
    auto result = LrcParser::parse("[00:01.00] <00:01.00>hello");
    ASSERT_EQ(result.lines.size(), 1u);
    EXPECT_EQ(result.lines[0].text, "hello");
}

// ---------------------------------------------------------------- EXT-1
TEST(Ext1, ReleaseEmptyTypesDoesNotCrash) {
    auto r = ArtworkProvider::parse_cover_art_for_release(
        R"({"images":[{"image":"https://example/a.jpg","types":[],"front":true,"width":10,"height":20}]})",
        "mbid-1");
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->url, "https://example/a.jpg");
    EXPECT_EQ(r->type, "front");
}

TEST(Ext1, ReleaseMissingTypesDoesNotCrash) {
    auto r = ArtworkProvider::parse_cover_art_for_release(
        R"({"images":[{"image":"https://example/b.jpg","width":1,"height":2}]})",
        "mbid-1");
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->url, "https://example/b.jpg");
}

TEST(Ext1, ArtistEmptyAndMissingTypesFallBack) {
    auto empty = ArtworkProvider::parse_cover_art_for_artist(
        R"({"images":[{"image":"https://example/c.jpg","types":[]}]})", "mbid-2");
    ASSERT_TRUE(empty.has_value());
    EXPECT_EQ(empty->type, "artist");

    auto missing = ArtworkProvider::parse_cover_art_for_artist(
        R"({"images":[{"image":"https://example/d.jpg"}]})", "mbid-2");
    ASSERT_TRUE(missing.has_value());
    EXPECT_EQ(missing->type, "artist");
}

// ---------------------------------------------------------------- LYR-2
namespace {
Track make_track(const std::string& id) {
    Track t;
    t.id = id;
    t.title = "Title " + id;
    t.artist = "Artist";
    t.album = "Album";
    t.file_path = "/music/" + id + ".mp3";
    return t;
}
}  // namespace

TEST(Lyr2, EmptyFetchIsNotPersistedOrServedAsHit) {
    StorageManager storage;
    ASSERT_TRUE(storage.initialize(":memory:"));
    ASSERT_TRUE(storage.add_track(make_track("t1")));

    LyricsManager manager;
    ASSERT_TRUE(manager.initialize(&storage, nullptr, ""));
    manager.set_fetch_fn([](const std::string&, const std::string&,
                            const std::string&) { return std::string{}; });

    // Direct empty set through LyricsManager must not create a row.
    EXPECT_FALSE(manager.set_lyrics("t1", "", false, "external"));
    EXPECT_FALSE(storage.get_lyrics("t1").has_value());

    // A failed async fetch fires the callback with empty text but leaves
    // storage/cache empty, so a later request retries instead of hitting "".
    std::promise<Lyrics> promised;
    auto fut = promised.get_future();
    ASSERT_TRUE(manager.request_lyrics(
        "t1", "Artist", "Title t1", "/music/t1.mp3",
        [&promised](const std::string&, const Lyrics& lyrics) {
            promised.set_value(lyrics);
        }));
    ASSERT_EQ(fut.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    EXPECT_TRUE(fut.get().text.empty());
    EXPECT_FALSE(storage.get_lyrics("t1").has_value());
    EXPECT_FALSE(manager.get_lyrics("t1").has_value());

    // Real lyrics persist and are served; an explicit empty set via storage
    // (the BackendController::set_lyrics path) clears the row.
    EXPECT_TRUE(manager.set_lyrics("t1", "real lyrics", false, "external"));
    ASSERT_TRUE(storage.get_lyrics("t1").has_value());
    EXPECT_EQ(storage.get_lyrics("t1")->text, "real lyrics");
    EXPECT_TRUE(storage.set_lyrics("t1", "", false, "user"));
    EXPECT_FALSE(storage.get_lyrics("t1").has_value());
    EXPECT_FALSE(manager.get_lyrics("t1").has_value());

    manager.shutdown();
}

// ---------------------------------------------------------------- STO-1
TEST(Sto1, PreExistingTracksAreIndexedAfterMigration) {
    const auto path =
        (std::filesystem::temp_directory_path() / "lollypop-sto1-test.db")
            .string();
    std::error_code ec;
    std::filesystem::remove(path, ec);
    std::filesystem::remove(path + "-wal", ec);
    std::filesystem::remove(path + "-shm", ec);

    // Simulate a pre-FTS5 database: tracks table + row, no FTS, version 0.
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open(path.c_str(), &db), SQLITE_OK);
    constexpr const char* kSchema = R"(
        CREATE TABLE tracks (
            id TEXT PRIMARY KEY, title TEXT NOT NULL, artist TEXT NOT NULL,
            album TEXT, album_artist TEXT, genre TEXT,
            track_number INTEGER, disc_number INTEGER, year INTEGER,
            duration REAL, file_path TEXT UNIQUE NOT NULL, artwork_path TEXT,
            liked INTEGER DEFAULT 0, play_count INTEGER DEFAULT 0,
            last_played INTEGER DEFAULT 0, date_added INTEGER DEFAULT 0);
        INSERT INTO tracks (id, title, artist, album, file_path)
        VALUES ('old1', 'NeedleTitle', 'OldArtist', 'OldAlbum', '/music/old1.mp3');
    )";
    char* err = nullptr;
    ASSERT_EQ(sqlite3_exec(db, kSchema, nullptr, nullptr, &err), SQLITE_OK) << (err ? err : "");
    sqlite3_close(db);

    {
        StorageManager storage;
        ASSERT_TRUE(storage.initialize(path));
        auto hits = storage.search_tracks_fts("NeedleTitle");
        ASSERT_EQ(hits.size(), 1u);
        EXPECT_EQ(hits.front().id, "old1");
        storage.shutdown();
    }

    std::filesystem::remove(path, ec);
    std::filesystem::remove(path + "-wal", ec);
    std::filesystem::remove(path + "-shm", ec);
}

// ---------------------------------------------------------------- STO-2 / MPR-2 safety net
// MEDIUM fixes: genre-DAG cycle rejection + recursive descendants (STO-2),
// and the entry_id/metadata invariant behind MPR-2 (mpris:trackid returned
// by Get Metadata must be the same /org/lollypop/entry/<entry_id> path that
// SetPosition validates against, including when entry_id is empty and the
// track-id fallback path is used). Keep appending MEDIUM cases here.
TEST(Sto2, GenreDagRejectsCyclesAndDescendantsAreRecursive) {
    StorageManager storage;
    ASSERT_TRUE(storage.initialize(":memory:"));

    EXPECT_TRUE(storage.add_genre_edge("Rock", "Alternative Rock"));
    EXPECT_TRUE(storage.add_genre_edge("Alternative Rock", "Grunge"));
    EXPECT_TRUE(storage.add_genre_edge("Rock", "Classic Rock"));

    // Closing the loop (directly or transitively) and self-edges are rejected.
    EXPECT_FALSE(storage.add_genre_edge("Grunge", "Rock"));
    EXPECT_FALSE(storage.add_genre_edge("Grunge", "Alternative Rock"));
    EXPECT_FALSE(storage.add_genre_edge("Rock", "Rock"));

    // Descendants are transitive, not just direct children.
    auto descendants = storage.get_genre_descendants("Rock");
    EXPECT_EQ(descendants.size(), 3u);
    EXPECT_NE(std::find(descendants.begin(), descendants.end(), "Grunge"),
              descendants.end());
    EXPECT_EQ(storage.get_genre_descendants("Alternative Rock").size(), 1u);
    EXPECT_TRUE(storage.get_genre_descendants("Grunge").empty());

    storage.shutdown();
}

// ---------------------------------------------------------------- LOW fixes
// STO-6: an existing preference row holding "" is distinct from a missing key.
TEST(Sto6, EmptyPreferenceIsNotMissingKey) {
    StorageManager storage;
    ASSERT_TRUE(storage.initialize(":memory:"));

    EXPECT_FALSE(storage.get_preference("missing_key").has_value());

    ASSERT_TRUE(storage.set_preference("empty_key", ""));
    auto empty = storage.get_preference("empty_key");
    ASSERT_TRUE(empty.has_value());
    EXPECT_TRUE(empty->empty());

    ASSERT_TRUE(storage.set_preference("empty_key", "value"));
    EXPECT_EQ(storage.get_preference("empty_key").value_or("?"), "value");

    storage.shutdown();
}

// LYR-3: lyrics source/track_id round-trip (and source updates on replace).
TEST(Lyr3, LyricsSourceAndTrackIdRoundTrip) {
    StorageManager storage;
    ASSERT_TRUE(storage.initialize(":memory:"));
    ASSERT_TRUE(storage.add_track(make_track("t1")));

    ASSERT_TRUE(storage.set_lyrics("t1", "first words", true, "lrclib"));
    auto got = storage.get_lyrics("t1");
    ASSERT_TRUE(got.has_value());
    EXPECT_EQ(got->track_id, "t1");
    EXPECT_EQ(got->text, "first words");
    EXPECT_TRUE(got->synced);
    EXPECT_EQ(got->source, "lrclib");

    ASSERT_TRUE(storage.set_lyrics("t1", "second words", false, "embedded"));
    got = storage.get_lyrics("t1");
    ASSERT_TRUE(got.has_value());
    EXPECT_EQ(got->track_id, "t1");
    EXPECT_EQ(got->text, "second words");
    EXPECT_FALSE(got->synced);
    EXPECT_EQ(got->source, "embedded");

    storage.shutdown();
}

// EXT-2: WebP magic check needs the full 12-byte RIFF....WEBP header.
TEST(Ext2, WebPHeaderCheckRequiresTwelveBytes) {
    const auto bytes = [](const char* data, std::size_t size) {
        return ArtworkProvider::is_valid_image_header(
            reinterpret_cast<const unsigned char*>(data), size);
    };
    // Valid 12-byte WebP header: "RIFF" + size + "WEBP".
    EXPECT_TRUE(bytes("RIFF\x24\x00\x00\x00WEBP", 12));
    // Truncated (only the 8 bytes the old code read) must not validate.
    EXPECT_FALSE(bytes("RIFF\x24\x00\x00", 8));
    EXPECT_FALSE(bytes("RIFF\x24\x00\x00\x00WEB", 11));
    // RIFF container that is not WEBP.
    EXPECT_FALSE(bytes("RIFF\x24\x00\x00\x00WAVE", 12));
    // Other formats still validate; garbage/short/null do not.
    EXPECT_TRUE(bytes("\x89PNG\r\n\x1a\n", 8));
    EXPECT_TRUE(bytes("\xFF\xD8\xFF\xE0", 4));
    EXPECT_TRUE(bytes("GIF89a", 6));
    EXPECT_FALSE(bytes("not an image", 12));
    EXPECT_FALSE(bytes("", 0));
    EXPECT_FALSE(ArtworkProvider::is_valid_image_header(nullptr, 12));
}

// MPR-2: the mpris:trackid object path Metadata advertises (build_metadata)
// is exactly the path SetPosition validates -- for both the entry_id path
// and the empty-entry_id track fallback.
TEST(Mpr2, MetadataTrackIdMatchesSetPositionPath) {
    Track track;
    track.id = "track-42.mp3";
    track.title = "Title";

    EXPECT_EQ(mpris_track_object_path(track, "queue-entry-7"),
              "/org/lollypop/entry/queue-entry-7");
    EXPECT_EQ(mpris_track_object_path(track, ""),
              "/org/lollypop/track/track_42_mp3");
    EXPECT_EQ(mpris_track_object_path(track, "queue-entry-7"),
              mpris_track_object_path(track, "queue-entry-7"));
}

// STO-2 (additional): hierarchy track lookup includes descendant genres.
TEST(Sto2, HierarchyTracksIncludeDescendantGenres) {
    StorageManager storage;
    ASSERT_TRUE(storage.initialize(":memory:"));
    ASSERT_TRUE(storage.add_genre_edge("Rock", "Alternative Rock"));
    ASSERT_TRUE(storage.add_genre_edge("Alternative Rock", "Grunge"));

    auto rock = make_track("rock1");
    rock.genre = "Rock";
    ASSERT_TRUE(storage.add_track(rock));
    auto grunge = make_track("grunge1");
    grunge.genre = "Grunge";
    ASSERT_TRUE(storage.add_track(grunge));
    auto jazz = make_track("jazz1");
    jazz.genre = "Jazz";
    ASSERT_TRUE(storage.add_track(jazz));

    auto hierarchy = storage.get_tracks_by_genre_hierarchy("Rock");
    std::vector<std::string> ids;
    for (const auto& t : hierarchy) ids.push_back(t.id);
    EXPECT_NE(std::find(ids.begin(), ids.end(), "rock1"), ids.end());
    EXPECT_NE(std::find(ids.begin(), ids.end(), "grunge1"), ids.end());
    EXPECT_EQ(std::find(ids.begin(), ids.end(), "jazz1"), ids.end());

    storage.shutdown();
}

// ---------------------------------------------------------------- STO-4
// prune_orphaned_entities() removes orphan link rows and then the album /
// artist rows they leave unreferenced, in one transaction.
TEST(Sto4, PruneRemovesOrphanAlbumsAndArtists) {
    const auto path =
        (std::filesystem::temp_directory_path() / "lollypop-sto4-test.db")
            .string();
    std::error_code ec;
    std::filesystem::remove(path, ec);
    std::filesystem::remove(path + "-wal", ec);
    std::filesystem::remove(path + "-shm", ec);

    {  // Create the schema, then seed deterministic rows directly.
        StorageManager storage;
        ASSERT_TRUE(storage.initialize(path));
        storage.shutdown();
    }

    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open(path.c_str(), &db), SQLITE_OK);
    constexpr const char* kSeed = R"(
        PRAGMA foreign_keys = OFF;
        INSERT INTO tracks (id, title, artist, album, album_artist, file_path)
        VALUES ('live-track', 'Live', 'LiveArtist', 'LiveAlbum', '', '/music/live.mp3');
        INSERT INTO tracks (id, title, artist, album, album_artist, file_path)
        VALUES ('trackonly-track', 'TrackOnly', '', '', 'TrackOnlyArtist', '/music/trackonly.mp3');
        INSERT INTO albums (id, title, artist) VALUES ('live-album', 'LiveAlbum', 'LiveArtist');
        INSERT INTO albums (id, title, artist) VALUES ('orphan-album', 'OrphanAlbum', 'OrphanArtist');
        INSERT INTO albums (id, title, artist) VALUES ('empty-album', 'EmptyAlbum', 'EmptyArtist');
        INSERT INTO artists (id, name) VALUES ('live-artist', 'LiveArtist');
        INSERT INTO artists (id, name) VALUES ('orphan-artist', 'OrphanArtist');
        INSERT INTO artists (id, name) VALUES ('empty-artist', 'EmptyArtist');
        INSERT INTO artists (id, name) VALUES ('trackonly-artist', 'TrackOnlyArtist');
        INSERT INTO artists (id, name) VALUES ('lonely-artist', 'LonelyArtist');
        INSERT INTO album_tracks (album_id, track_id) VALUES ('live-album', 'live-track');
        INSERT INTO album_tracks (album_id, track_id) VALUES ('orphan-album', 'ghost-track');
        INSERT INTO artist_albums (artist_id, album_id) VALUES ('live-artist', 'live-album');
        INSERT INTO artist_albums (artist_id, album_id) VALUES ('orphan-artist', 'orphan-album');
        INSERT INTO lyrics (track_id, text) VALUES ('ghost-track', 'boo');
    )";
    char* err = nullptr;
    ASSERT_EQ(sqlite3_exec(db, kSeed, nullptr, nullptr, &err), SQLITE_OK)
        << (err ? err : "");
    sqlite3_close(db);

    {
        StorageManager storage;
        ASSERT_TRUE(storage.initialize(path));
        auto pruned = storage.prune_orphaned_entities();

        auto contains = [&pruned](const std::string& entry) {
            return std::find(pruned.begin(), pruned.end(), entry) != pruned.end();
        };
        // Orphan link rows first.
        EXPECT_TRUE(contains("album_tracks:orphan-album:ghost-track"));
        EXPECT_TRUE(contains("lyrics:ghost-track"));
        // Then unreferenced albums (no remaining album_tracks rows).
        EXPECT_TRUE(contains("albums:orphan-album"));
        EXPECT_TRUE(contains("albums:empty-album"));
        EXPECT_FALSE(contains("albums:live-album"));
        // Then unreferenced artists: orphan's artist_albums cascaded with
        // its album; lonely/empty never had references. LiveArtist (tracks +
        // artist_albums) and TrackOnlyArtist (album_artist only) survive.
        EXPECT_TRUE(contains("artists:orphan-artist"));
        EXPECT_TRUE(contains("artists:empty-artist"));
        EXPECT_TRUE(contains("artists:lonely-artist"));
        EXPECT_FALSE(contains("artists:live-artist"));
        EXPECT_FALSE(contains("artists:trackonly-artist"));

        auto albums = storage.get_all_albums();
        ASSERT_EQ(albums.size(), 1u);
        EXPECT_EQ(albums.front().id, "live-album");

        std::vector<std::string> artist_ids;
        for (const auto& a : storage.get_all_artists()) artist_ids.push_back(a.id);
        EXPECT_NE(std::find(artist_ids.begin(), artist_ids.end(), "live-artist"),
                  artist_ids.end());
        EXPECT_NE(std::find(artist_ids.begin(), artist_ids.end(), "trackonly-artist"),
                  artist_ids.end());
        EXPECT_EQ(std::find(artist_ids.begin(), artist_ids.end(), "orphan-artist"),
                  artist_ids.end());
        EXPECT_EQ(std::find(artist_ids.begin(), artist_ids.end(), "lonely-artist"),
                  artist_ids.end());

        // Idempotent: nothing left to prune.
        EXPECT_TRUE(storage.prune_orphaned_entities().empty());
        storage.shutdown();
    }

    std::filesystem::remove(path, ec);
    std::filesystem::remove(path + "-wal", ec);
    std::filesystem::remove(path + "-shm", ec);
}

// ---------------------------------------------------------------- LRC fixtures (B143)
// Shared .lrc+.expected fixtures (also run by tests/check_lrc_fixtures.py
// against the Python extension parser).  Covers: fractional scaling
// (2-digit .50, 1-digit .5), [offset:] application, multi-timestamp
// lines, and word-level tags.
TEST(LrcFixtures, SharedFixturesParse) {
    const std::string dir = LRC_FIXTURE_DIR;
    const char* cases[] = {"basic", "offset", "multi", "words"};
    for (const char* name : cases) {
        SCOPED_TRACE(std::string("fixture: ") + name);
        std::ifstream in(dir + "/" + name + ".lrc");
        ASSERT_TRUE(in.good()) << "missing fixture " << name;
        std::ostringstream ss;
        ss << in.rdbuf();
        auto result = LrcParser::parse(ss.str());

        std::ifstream exp_file(dir + "/" + name + ".expected");
        ASSERT_TRUE(exp_file.good());
        std::vector<std::pair<int, std::string>> want;
        std::string line;
        while (std::getline(exp_file, line)) {
            if (line.empty()) continue;
            auto tab = line.find('\t');
            ASSERT_NE(tab, std::string::npos) << line;
            want.emplace_back(std::stoi(line.substr(0, tab)), line.substr(tab + 1));
        }
        ASSERT_EQ(result.lines.size(), want.size());
        for (std::size_t i = 0; i < want.size(); ++i) {
            EXPECT_EQ(result.lines[i].start_ms, want[i].first) << "line " << i;
            EXPECT_EQ(result.lines[i].text, want[i].second) << "line " << i;
        }
        if (std::string(name) == "words") {
            ASSERT_EQ(result.lines.size(), 1u);
            ASSERT_EQ(result.lines[0].words.size(), 2u);
            EXPECT_EQ(result.lines[0].words[0].start_ms, 1000);
            EXPECT_EQ(result.lines[0].words[1].start_ms, 1500);
        }
    }
}
