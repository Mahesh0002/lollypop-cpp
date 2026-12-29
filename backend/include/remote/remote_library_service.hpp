#pragma once
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include "remote/cancellation.hpp"
#include "remote/huggingface_repository_client.hpp"
#include "remote/s3_bucket_repository_client.hpp"
#include "remote/remote_authentication.hpp"
#include "remote/remote_catalogue.hpp"
#include "remote/remote_media_cache.hpp"
#include "remote/remote_track_resolver.hpp"
#include "manager.hpp"
namespace lollypop {
class RemoteArtworkPrefetcher;
// [NEW] Facade for the remote subsystem (spec 4). Owned by BackendController.
// All network work runs on caller-provided worker threads; this class never
// touches GTK.
enum class RepositoryBackend { Dataset, Bucket };
struct RemoteLibrarySettings {
    bool enabled = false;
    RepositoryBackend backend = RepositoryBackend::Bucket;
    std::string repository = "lollypop/cloud-library";
    BucketSettings bucket;
    SourcePreference mode = SourcePreference::Automatic;
    uint64_t cache_limit_bytes = 2ULL * 1024 * 1024 * 1024;
    bool file_fallback_consent = false;
    std::string catalogue_revision_pin;
};
class RemoteLibraryService {
public:
    RemoteLibraryService(StorageManager* storage, std::filesystem::path data_root,
                         std::filesystem::path config_dir);
    ~RemoteLibraryService();
    RemoteLibraryService(const RemoteLibraryService&) = delete;
    bool initialize(const RemoteLibrarySettings& settings);
    void shutdown();
    const RemoteLibrarySettings& settings() const { return settings_; }
    void set_settings(const RemoteLibrarySettings& settings);
    RemoteAuthenticationManager* auth() { return auth_.get(); }
    RemoteCatalogueManager* catalogue() { return catalogue_.get(); }
    RemoteMediaCache* cache() { return cache_.get(); }
    RemoteTrackResolver* resolver() { return resolver_.get(); }
    IRepositoryClient* repository() { return repository_.get(); }
    bool enabled() const { return settings_.enabled; }
    // Downloads and activates a fresh catalogue snapshot. Worker thread only.
    Result<std::shared_ptr<const CatalogueSnapshot>> refresh_catalogue(
        const CancellationToken& cancel);
    // Downloads a remote file completely into the cache (explicit policy).
    Result<std::string> download_to_cache(const std::string& sha256,
                                          const CancellationToken& cancel,
                                          std::function<void(uint64_t, uint64_t)> progress = {});
    std::optional<Track> remote_track_to_track(const RemoteTrackInfo& info,
                                               const RemoteFileInfo* file = nullptr) const;
    // Search the active remote snapshot. Returned tracks carry encoded
    // "remote:<id>" ids so existing UI play paths work unchanged. Remote
    // artwork is prefetched here so the UI shows cover art immediately while
    // the actual audio stays lazy (resolved at play time).
    // Cancellation token is optional (default-constructed = no cancellation).
    std::vector<Track> search_tracks(const std::string& query,
                                     const CancellationToken& cancel = {});
    // Pagination-aware search returning at most `limit` tracks starting at
    // `offset`. Defaults to one page of 50 rows so the UI never builds
    // hundreds of rows at once.
    std::vector<Track> search_tracks(const std::string& query,
                                     int limit = 50,
                                     int offset = 0,
                                     const CancellationToken& cancel = {});
    // When prefetch_art is false, only artwork already present in the local
    // media cache is attached (no network requests); used for fast catalogue
    // browsing of the full cloud library.
    // Cancellation token is optional (default-constructed = no cancellation).
    std::vector<Track> get_all_remote_tracks(int limit = 1000,
                                             bool prefetch_art = true,
                                             const CancellationToken& cancel = {},
                                             int offset = 0);
    // Recently played tracks from the cloud library (listening history),
    // most recent first. Tracks carry "remote:<id>" ids.
    std::vector<Track> get_recently_played_remote_tracks(
        int limit = 50, int offset = 0, bool prefetch_art = false,
        const CancellationToken& cancel = {});
    // Cloud albums grouped from the active catalogue snapshot.
    std::vector<Album> get_remote_album_page(
        int limit, int offset, const CancellationToken& cancel = {});
    // Cloud albums represented by recently played remote tracks, most recent
    // album first.
    std::vector<Album> get_recently_played_remote_album_page(
        int limit, int offset, const CancellationToken& cancel = {});
    // Cloud artists grouped from the active catalogue snapshot.
    std::vector<Artist> get_remote_artist_page(
        int limit, int offset, const CancellationToken& cancel = {});
    // Genre cards derived from remote track genre metadata. Returned Album
    // objects carry "genre:<name>" ids, song/album counts in artist, cached
    // artwork when available, and every remote track id in that genre.
    std::vector<Album> get_remote_genre_page(
        int limit, int offset, const CancellationToken& cancel = {});
    // Remote tracks matching one genre exactly, page-by-page.
    std::vector<Track> get_remote_tracks_by_genre(
        const std::string& genre, int limit = 50, int offset = 0,
        bool prefetch_art = false, const CancellationToken& cancel = {});
    // Hydrate full "remote:<id>" track IDs (e.g. the playback queue) from the
    // active catalogue snapshot in input order. Missing IDs are skipped. When
    // prefetch_art is true, uncached cover art is enqueued asynchronously and
    // delivered via on_artwork_ready_callback.
    std::vector<Track> get_tracks_by_ids(const std::vector<std::string>& track_ids,
                                         bool prefetch_art = true);
    // Prefetch and cache a remote track's artwork object (keyed by artwork
    // sha256). Returns the local cached artwork path, or empty when
    // unavailable. Public so playback initiation can also warm the cache.
    // Non-blocking: a cache miss enqueues an async fetch and returns empty;
    // the result is delivered via on_artwork_ready_callback.
    std::string prefetch_artwork(const RemoteTrackInfo& info,
                                 const CancellationToken& cancel);
    // Same as prefetch_artwork(), keyed by artwork sha256 alone. Returns a
    // cached path on hit; on miss enqueues an async fetch and returns empty.
    std::string request_artwork(const std::string& artwork_sha256);
    // Play counts for cloud tracks read from listening history.
    std::unordered_map<std::string, int> get_remote_play_counts() const;

    // Set a callback fired (on a worker thread) when artwork becomes
    // available. The caller must dispatch to GTK if it touches the UI.
    void set_artwork_ready_callback(
        std::function<void(std::string artwork_sha256,
                           std::string cached_path)> cb);
    // Local/remote association (spec 6.6/6.7). Creates an association only
    // on an unambiguous FLAC audio-MD5 match with compatible properties.
    Result<StorageManager::TrackAssociation> associate_local_file(
        const std::string& local_track_id, const std::string& local_path,
        const RemoteFileInfo& remote, const std::string& remote_track_id);
private:
    StorageManager* storage_ = nullptr;
    std::filesystem::path data_root_;
    std::filesystem::path config_dir_;
    RemoteLibrarySettings settings_;
    std::unique_ptr<RemoteAuthenticationManager> auth_;
    // mutable: repository resolution performs network I/O but does not change
    // the logical state of this service, so const query methods may use it.
    mutable std::unique_ptr<IRepositoryClient> repository_;
    std::unique_ptr<RemoteCatalogueManager> catalogue_;
    std::unique_ptr<RemoteMediaCache> cache_;
    std::unique_ptr<RemoteTrackResolver> resolver_;
    mutable std::mutex download_mutex_;
    // Bounded async artwork warmer (2 workers, priority-ordered). Owns its own
    // short-timeout transport so artwork fetches cannot stall playback.
    std::unique_ptr<RemoteArtworkPrefetcher> artwork_prefetcher_;
    std::unique_ptr<RemoteMediaTransport> artwork_transport_;
    mutable std::mutex artwork_callback_mutex_;
    std::function<void(std::string artwork_sha256, std::string cached_path)>
        on_artwork_ready_;
    void bootstrap_memory_credentials();
    Track make_remote_track(const RemoteTrackInfo& info, bool prefetch_art,
                            const CancellationToken& cancel,
                            const RemoteFileInfo* file = nullptr,
                            int* prefetch_budget = nullptr,
                            const std::unordered_map<std::string, int>* play_counts = nullptr);
};
}  // namespace lollypop
