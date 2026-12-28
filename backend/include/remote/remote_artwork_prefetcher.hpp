#pragma once
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "remote/cancellation.hpp"
#include "remote/remote_error.hpp"

namespace lollypop {

class IRepositoryClient;
class RemoteCatalogueManager;
class RemoteMediaCache;
class RemoteMediaTransport;

// A single artwork prefetch job. Lower priority value = fetched first.
struct ArtworkPrefetchJob {
    std::string artwork_sha256;
    int priority = 0;          // lower = more urgent
    uint64_t enqueue_ms = 0;
};

// Result of an artwork prefetch attempt. Fired on a worker thread; the caller
// is responsible for dispatching to the GTK main context if it touches UI.
struct ArtworkPrefetchResult {
    std::string artwork_sha256;
    std::string cached_path;   // empty when unavailable / cancelled
    bool ok = false;
    bool cancelled = false;
};

// Bounded, priority-aware, cancellable async artwork prefetcher.
// Runs a small pool of worker threads that download artwork objects using a
// dedicated (short-timeout) transport and admit them into RemoteMediaCache.
// Metadata queries (catalogue reads) are never network-blocking; only the
// object download uses HTTP. Thread-safe. Does not touch GTK or the audio thread.
class RemoteArtworkPrefetcher {
public:
    using ResultCallback = std::function<void(const ArtworkPrefetchResult&)>;

    RemoteArtworkPrefetcher(IRepositoryClient* repository,
                            RemoteCatalogueManager* catalogue,
                            RemoteMediaCache* cache,
                            RemoteMediaTransport* transport,
                            ResultCallback on_result);
    ~RemoteArtworkPrefetcher();

    RemoteArtworkPrefetcher(const RemoteArtworkPrefetcher&) = delete;
    RemoteArtworkPrefetcher& operator=(const RemoteArtworkPrefetcher&) = delete;

    void start();
    void shutdown();

    // Enqueue artwork SHA for prefetch. Returns false when already cached,
    // already queued, or already in flight. Deduplicated by artwork_sha256.
    bool enqueue(const std::string& artwork_sha256, int priority);

    // Return the locally cached artwork path, or nullopt when not cached.
    std::optional<std::string> cached_path(const std::string& artwork_sha256) const;

    // Cancel all queued and in-flight artwork fetches. New jobs may be enqueued
    // afterwards under a fresh cancellation generation.
    void cancel_all();

    // Return true when `artwork_sha256` is under a definitive-miss cooldown
    // (e.g. 24 h for a 404/410). Expired entries are dropped on check.
    bool is_negatively_cached(const std::string& artwork_sha256);
    // Record a definitive-miss cooldown for `artwork_sha256`.
    void record_negative(const std::string& artwork_sha256, int64_t ttl_seconds);

    void set_max_concurrency(int n) { max_concurrency_.store(std::max(1, n)); }
    // Bound the queued + in-flight job count so a large page cannot flood the
    // prefetcher. Excess enqueues return false and can be retried on demand.
    void set_max_pending_jobs(int n) { max_pending_jobs_.store(std::max(1, n)); }
    size_t pending_jobs() const;

private:
    void worker_loop();
    Result<std::string> fetch_one(const std::string& artwork_sha256,
                                  const CancellationToken& cancel);

    // Unlocked variants; the caller must hold mutex_.
    bool is_negatively_cached_locked(const std::string& artwork_sha256);
    void record_negative_locked(const std::string& artwork_sha256,
                                int64_t ttl_seconds);

    IRepositoryClient* repository_ = nullptr;
    RemoteCatalogueManager* catalogue_ = nullptr;
    RemoteMediaCache* cache_ = nullptr;
    RemoteMediaTransport* transport_ = nullptr;
    ResultCallback on_result_;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    bool running_ = false;
    // Shared cancellation flag for all in-flight fetches of the current
    // generation; replaced by cancel_all() so future enqueues still work.
    std::shared_ptr<std::atomic<bool>> generation_cancel_;
    std::vector<std::thread> workers_;

    struct JobCompare {
        bool operator()(const ArtworkPrefetchJob& a,
                        const ArtworkPrefetchJob& b) const {
            if (a.priority != b.priority) return a.priority > b.priority;
            return a.enqueue_ms > b.enqueue_ms;
        }
    };
    std::priority_queue<ArtworkPrefetchJob, std::vector<ArtworkPrefetchJob>, JobCompare> job_queue_;
    std::set<std::string> queued_;
    std::unordered_set<std::string> in_flight_;
    // Definitive-miss cooldowns: artwork_sha256 -> expiry (epoch seconds).
    // Only 404/410 responses enter this map (24 h); transient failures do not.
    std::unordered_map<std::string, int64_t> negative_cache_;

    std::atomic<int> max_concurrency_{2};
    std::atomic<int> max_pending_jobs_{32};
    std::atomic<int> active_fetches_{0};
};

} // namespace lollypop
