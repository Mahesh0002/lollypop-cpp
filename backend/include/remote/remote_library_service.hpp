#pragma once
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include "remote/cancellation.hpp"
#include "remote/huggingface_repository_client.hpp"
#include "remote/s3_bucket_repository_client.hpp"
#include "remote/remote_authentication.hpp"
#include "remote/remote_catalogue.hpp"
#include "remote/remote_media_cache.hpp"
#include "remote/remote_track_resolver.hpp"
#include "manager.hpp"
namespace lollypop {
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
    std::optional<Track> remote_track_to_track(const RemoteTrackInfo& info) const;
    // Search the active remote snapshot. Returned tracks carry encoded
    // "remote:<id>" ids so existing UI play paths work unchanged. Remote
    // artwork is prefetched here so the UI shows cover art immediately while
    // the actual audio stays lazy (resolved at play time).
    // Cancellation token is optional (default-constructed = no cancellation).
    std::vector<Track> search_tracks(const std::string& query,
                                     const CancellationToken& cancel = {});
    // When prefetch_art is false, only artwork already present in the local
    // media cache is attached (no network requests); used for fast catalogue
    // browsing of the full cloud library.
    // Cancellation token is optional (default-constructed = no cancellation).
    std::vector<Track> get_all_remote_tracks(int limit = 1000,
                                             bool prefetch_art = true,
                                             const CancellationToken& cancel = {});
    // Prefetch and cache a remote track's artwork object (keyed by artwork
    // sha256). Returns the local cached artwork path, or empty when
    // unavailable. Public so playback initiation can also warm the cache.
    std::string prefetch_artwork(const RemoteTrackInfo& info,
                                 const CancellationToken& cancel);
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
    void bootstrap_memory_credentials();
};
}  // namespace lollypop
