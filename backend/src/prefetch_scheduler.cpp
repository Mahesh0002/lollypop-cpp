/**
 * Lollypop C++ - Prefetch Scheduler Implementation (spec 7.5)
 */

#include "remote/prefetch_scheduler.hpp"

#include <algorithm>
#include <chrono>
#include <iostream>
#include <utility>

#include "remote/cancellation.hpp"
#include "remote/cached_cloud_source.hpp"
#include "remote/remote_media_ram_cache.hpp"
#include "remote/remote_media_transport.hpp"

namespace lollypop {

PrefetchScheduler::PrefetchScheduler(
    RemoteMediaRamCache* ram_cache, RemoteMediaTransport* transport,
    JobDoneCallback on_job_done)
    : ram_cache_(ram_cache), transport_(transport),
      on_job_done_(std::move(on_job_done)) {
    running_ = true;
    worker_ = std::thread([this] { worker_loop(); });
}

PrefetchScheduler::~PrefetchScheduler() {
    cancel_all();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        running_ = false;
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

void PrefetchScheduler::register_track(const std::string& content_id,
                                       const std::string& stream_url,
                                       uint64_t total_size) {
    std::lock_guard<std::mutex> lock(mutex_);
    tracks_[content_id] = TrackInfo{stream_url, total_size};
}

void PrefetchScheduler::unregister_track(const std::string& content_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    tracks_.erase(content_id);

    // Cancel in-flight fetches for this track.
    for (auto it = in_flight_.begin(); it != in_flight_.end();) {
        if (it->first.first == content_id) {
            if (it->second.token) it->second.token->request_cancel();
            it = in_flight_.erase(it);
        } else {
            ++it;
        }
    }

    // Remove queued jobs for this track by rebuilding the queue.
    std::vector<PrefetchJob> remaining;
    while (!job_queue_.empty()) {
        PrefetchJob job = job_queue_.top();
        job_queue_.pop();
        if (job.content_id != content_id) {
            remaining.push_back(std::move(job));
        } else {
            queued_jobs_.erase({job.content_id, job.chunk_index});
        }
    }
    for (auto& job : remaining) job_queue_.push(std::move(job));
}

void PrefetchScheduler::prefetch_chunk(const std::string& content_id,
                                       size_t chunk_index, int priority) {
    std::lock_guard<std::mutex> lock(mutex_);
    // Coalesce: skip if already in flight or queued.
    if (in_flight_.count({content_id, chunk_index})) return;
    if (queued_jobs_.count({content_id, chunk_index})) return;

    auto tit = tracks_.find(content_id);
    if (tit == tracks_.end()) return;  // unknown track

    PrefetchJob job;
    job.content_id = content_id;
    job.stream_url = tit->second.stream_url;
    job.total_size = tit->second.total_size;
    job.chunk_index = chunk_index;
    job.priority = priority;
    job.enqueue_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now().time_since_epoch())
                         .count();

    job_queue_.push(job);
    queued_jobs_.emplace(content_id, chunk_index);
    cv_.notify_one();
}

void PrefetchScheduler::cancel_all() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& [key, inf] : in_flight_) {
        if (inf.token) inf.token->request_cancel();
    }
    in_flight_.clear();
    queued_jobs_.clear();
    std::priority_queue<PrefetchJob, std::vector<PrefetchJob>, JobCompare> empty;
    job_queue_ = std::move(empty);
}

void PrefetchScheduler::set_max_concurrency(int n) {
    max_concurrency_.store(std::max(1, n));
}

size_t PrefetchScheduler::pending_jobs() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return job_queue_.size() + in_flight_.size();
}

bool PrefetchScheduler::fetch_chunk(const PrefetchJob& job,
                                    std::vector<uint8_t>& out) {
    if (job.stream_url.empty()) return false;

    size_t chunk_size = RemoteMediaRamCache::kDefaultChunkSize;
    uint64_t start = static_cast<uint64_t>(job.chunk_index) * chunk_size;
    uint64_t end = start + chunk_size - 1;
    if (job.total_size > 0 && end >= job.total_size) end = job.total_size - 1;

    auto token = std::make_shared<CancellationToken>();

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_) return false;
        in_flight_[{job.content_id, job.chunk_index}] = InFlight{token,
                                                                  job.priority};
    }

    auto res = transport_->download_range(job.stream_url, std::nullopt, start,
                                          end, *token);

    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = in_flight_.find({job.content_id, job.chunk_index});
        if (it != in_flight_.end()) in_flight_.erase(it);
    }

    if (!res) return false;
    out = std::move(res.value.value());
    return true;
}

void PrefetchScheduler::worker_loop() {
    while (true) {
        PrefetchJob job;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this] {
                return !running_ || !job_queue_.empty();
            });
            if (!running_ && job_queue_.empty()) return;
            if (job_queue_.empty()) continue;

            // Check concurrency limit.
            if (active_fetches_.load() >= max_concurrency_.load()) continue;

            job = job_queue_.top();
            job_queue_.pop();
            queued_jobs_.erase({job.content_id, job.chunk_index});
            active_fetches_.fetch_add(1, std::memory_order_relaxed);
        }

        // Skip jobs for unregistered tracks.
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (tracks_.find(job.content_id) == tracks_.end()) {
                active_fetches_.fetch_sub(1, std::memory_order_relaxed);
                continue;
            }
        }

        std::vector<uint8_t> data;
        bool ok = fetch_chunk(job, data);

        // Store in RAM cache on success.
        if (ok && !data.empty() && ram_cache_) {
            ram_cache_->put(job.content_id, job.chunk_index,
                            std::vector<uint8_t>(data));
        }

        PrefetchResult result;
        result.content_id = job.content_id;
        result.chunk_index = job.chunk_index;
        result.ok = ok;
        result.cancelled = !ok;

        if (on_job_done_) {
            on_job_done_(result);
        }

        active_fetches_.fetch_sub(1, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            cv_.notify_all();
        }
    }
}

} // namespace lollypop
