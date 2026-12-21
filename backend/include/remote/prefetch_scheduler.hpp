/**
 * Lollypop C++ - Prefetch Scheduler (spec 7.5)
 *
 * Queue-aware prefetcher for remote streaming. Maintains a bounded number of
 * concurrent chunk fetches (initial policy: 1 active-track fetch + 1
 * prefetch fetch) and recomputes priorities on queue changes, skips, and
 * seeks. Stale requests are cancelled via CancellationToken.
 *
 * Thread-safe.
 */

#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace lollypop {

class CachedCloudSource;
class RemoteMediaRamCache;
class RemoteMediaTransport;
struct CancellationToken;

// A single chunk prefetch job. Lower priority value = fetched first.
struct PrefetchJob {
    std::string content_id;
    std::string stream_url;
    uint64_t total_size = 0;
    size_t chunk_index = 0;
    int priority = 0;   // lower = more urgent
    uint64_t enqueue_ms = 0;
};

// Result of a prefetch operation.
struct PrefetchResult {
    std::string content_id;
    size_t chunk_index = 0;
    bool ok = false;
    bool cancelled = false;
};

class PrefetchScheduler {
public:
    using JobDoneCallback = std::function<void(const PrefetchResult&)>;

    PrefetchScheduler(RemoteMediaRamCache* ram_cache,
                      RemoteMediaTransport* transport,
                      JobDoneCallback on_job_done = {});
    ~PrefetchScheduler();

    PrefetchScheduler(const PrefetchScheduler&) = delete;
    PrefetchScheduler& operator=(const PrefetchScheduler&) = delete;

    // Register a track's stream URL so its chunks can be prefetched.
    // total_size may be 0 (unknown).
    void register_track(const std::string& content_id,
                        const std::string& stream_url,
                        uint64_t total_size);

    // Unregister a track and cancel any in-flight prefetch for it.
    void unregister_track(const std::string& content_id);

    // Prefetch a specific chunk of a registered track. Priority 0 = active
    // track, 1 = next-in-queue, etc. Duplicate requests are coalesced.
    void prefetch_chunk(const std::string& content_id, size_t chunk_index,
                        int priority);

    // Cancel all in-flight and queued prefetch work.
    void cancel_all();

    // Maximum concurrent fetches (initial policy: 2).
    void set_max_concurrency(int n);

    int max_concurrency() const { return max_concurrency_.load(); }

    // Number of in-flight + queued jobs (for diagnostics).
    size_t pending_jobs() const;

private:
    void worker_loop();
    void enqueue_job(const PrefetchJob& job);
    bool fetch_chunk(const PrefetchJob& job, std::vector<uint8_t>& out);

    RemoteMediaRamCache* ram_cache_ = nullptr;
    RemoteMediaTransport* transport_ = nullptr;
    JobDoneCallback on_job_done_;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::thread worker_;
    std::atomic<bool> running_{false};

    // Priority queue: lower priority value first, then earlier enqueue time.
    struct JobCompare {
        bool operator()(const PrefetchJob& a, const PrefetchJob& b) const {
            if (a.priority != b.priority) return a.priority > b.priority;
            return a.enqueue_ms > b.enqueue_ms;
        }
    };
    std::priority_queue<PrefetchJob, std::vector<PrefetchJob>, JobCompare> job_queue_;

    // Set of (content_id, chunk_index) currently queued (for dedup).
    std::set<std::pair<std::string, size_t>> queued_jobs_;

    // In-flight jobs: content_id + chunk_index -> cancel token.
    struct InFlight {
        std::shared_ptr<CancellationToken> token;
        uint64_t priority;
    };
    std::map<std::pair<std::string, size_t>, InFlight> in_flight_;

    // Registered tracks: content_id -> stream_url + total_size.
    struct TrackInfo {
        std::string stream_url;
        uint64_t total_size = 0;
    };
    std::unordered_map<std::string, TrackInfo> tracks_;

    std::atomic<int> max_concurrency_{2};
    std::atomic<int> active_fetches_{0};
};

} // namespace lollypop
