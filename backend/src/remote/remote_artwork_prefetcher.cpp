#include "remote/remote_artwork_prefetcher.hpp"

#include <array>
#include <chrono>
#include <ctime>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <utility>
#include <vector>

#include "remote/remote_catalogue.hpp"
#include "remote/remote_media_cache.hpp"
#include "remote/remote_media_transport.hpp"
#include "remote/repository_client.hpp"

namespace lollypop {

namespace {
// Detect an allowlisted image extension from magic bytes. Returns ".jpg",
// ".png", ".webp", or empty when the file is not a recognized image.
std::string detect_image_ext(const std::filesystem::path& p) {
    std::error_code ec;
    auto size = std::filesystem::file_size(p, ec);
    if (ec || size < 16) return std::string();
    std::ifstream in(p, std::ios::binary);
    if (!in) return std::string();
    std::array<unsigned char, 16> buf{};
    in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
    std::streamsize n = in.gcount();
    if (n >= 3 && buf[0] == 0xFF && buf[1] == 0xD8 && buf[2] == 0xFF)
        return ".jpg";  // JPEG
    if (n >= 8 && buf[0] == 0x89 && buf[1] == 0x50 && buf[2] == 0x4E && buf[3] == 0x47 &&
        buf[4] == 0x0D && buf[5] == 0x0A && buf[6] == 0x1A && buf[7] == 0x0A)
        return ".png";  // PNG
    if (n >= 12 && buf[0] == 'R' && buf[1] == 'I' && buf[2] == 'F' && buf[3] == 'F' &&
        buf[8] == 'W' && buf[9] == 'E' && buf[10] == 'B' && buf[11] == 'P')
        return ".webp";  // WEBP
    return std::string();
}
int64_t now_s() { return static_cast<int64_t>(std::time(nullptr)); }
}  // namespace

RemoteArtworkPrefetcher::RemoteArtworkPrefetcher(
    IRepositoryClient* repository, RemoteCatalogueManager* catalogue,
    RemoteMediaCache* cache, RemoteMediaTransport* transport,
    ResultCallback on_result)
    : repository_(repository), catalogue_(catalogue), cache_(cache),
      transport_(transport), on_result_(std::move(on_result)) {}

RemoteArtworkPrefetcher::~RemoteArtworkPrefetcher() { shutdown(); }

void RemoteArtworkPrefetcher::start() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_) return;
    running_ = true;
    generation_cancel_ = std::make_shared<std::atomic<bool>>(false);
    const int n = std::max(1, max_concurrency_.load());
    workers_.reserve(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) {
        workers_.emplace_back([this] { worker_loop(); });
    }
}

void RemoteArtworkPrefetcher::shutdown() {
    std::vector<std::thread> to_join;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_) return;
        running_ = false;
        if (generation_cancel_) generation_cancel_->store(true, std::memory_order_release);
        std::priority_queue<ArtworkPrefetchJob, std::vector<ArtworkPrefetchJob>,
                            JobCompare> empty;
        job_queue_ = std::move(empty);
        queued_.clear();
        to_join.swap(workers_);
    }
    cv_.notify_all();
    for (auto& w : to_join) {
        if (w.joinable()) w.join();
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        in_flight_.clear();
    }
}

bool RemoteArtworkPrefetcher::enqueue(const std::string& artwork_sha256,
                                      int priority) {
    if (artwork_sha256.empty()) return false;

    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_) return false;

    // Definitive misses are cooled down; don't re-enqueue during cooldown.
    if (is_negatively_cached_locked(artwork_sha256)) return false;

    // Already cached: nothing to do.
    if (cache_ && cache_->cached_path(artwork_sha256)) return false;
    if (queued_.count(artwork_sha256) || in_flight_.count(artwork_sha256)) {
        return false;
    }
    if (static_cast<int>(job_queue_.size() + in_flight_.size()) >=
        max_pending_jobs_.load(std::memory_order_relaxed)) {
        return false;
    }

    ArtworkPrefetchJob job;
    job.artwork_sha256 = artwork_sha256;
    job.priority = priority;
    job.enqueue_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    job_queue_.push(std::move(job));
    queued_.emplace(artwork_sha256);
    cv_.notify_one();
    return true;
}

bool RemoteArtworkPrefetcher::is_negatively_cached_locked(
    const std::string& artwork_sha256) {
    auto it = negative_cache_.find(artwork_sha256);
    if (it == negative_cache_.end()) return false;
    if (now_s() >= it->second) {
        negative_cache_.erase(it);
        return false;
    }
    return true;
}

void RemoteArtworkPrefetcher::record_negative_locked(
    const std::string& artwork_sha256, int64_t ttl_seconds) {
    negative_cache_[artwork_sha256] = now_s() + ttl_seconds;
}

bool RemoteArtworkPrefetcher::is_negatively_cached(const std::string& artwork_sha256) {
    std::lock_guard<std::mutex> lock(mutex_);
    return is_negatively_cached_locked(artwork_sha256);
}

void RemoteArtworkPrefetcher::record_negative(const std::string& artwork_sha256,
                                              int64_t ttl_seconds) {
    std::lock_guard<std::mutex> lock(mutex_);
    record_negative_locked(artwork_sha256, ttl_seconds);
}

std::optional<std::string> RemoteArtworkPrefetcher::cached_path(
    const std::string& artwork_sha256) const {
    if (!cache_) return std::nullopt;
    return cache_->cached_path(artwork_sha256);
}

void RemoteArtworkPrefetcher::cancel_all() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (generation_cancel_)
            generation_cancel_->store(true, std::memory_order_release);
        generation_cancel_ = std::make_shared<std::atomic<bool>>(false);
        std::priority_queue<ArtworkPrefetchJob, std::vector<ArtworkPrefetchJob>,
                            JobCompare> empty;
        job_queue_ = std::move(empty);
        queued_.clear();
    }
    cv_.notify_all();
}

size_t RemoteArtworkPrefetcher::pending_jobs() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return job_queue_.size() + in_flight_.size();
}

Result<std::string> RemoteArtworkPrefetcher::fetch_one(
    const std::string& artwork_sha256, const CancellationToken& cancel) {
    if (!repository_) {
        return Result<std::string>::fail(RemoteErrorCode::RepositoryUnavailable,
                                         "repository unavailable");
    }
    if (cancel.cancelled()) {
        return Result<std::string>::fail(RemoteErrorCode::Cancelled,
                                         "prefetcher cancelled");
    }

    // Resolve the canonical repository path for this artwork SHA, then fall
    // back to conventional artwork object keys (older catalogues have no files
    // row). admit_file() verifies SHA-256 for every candidate.
    std::vector<std::pair<std::string, uint64_t>> candidates;
    if (catalogue_) {
        if (auto file = catalogue_->get_file(artwork_sha256);
            file && !file->repository_path.empty()) {
            candidates.emplace_back(file->repository_path, file->size);
        }
    }
    candidates.emplace_back("artwork/" + artwork_sha256 + ".jpg", 0);
    candidates.emplace_back("artwork/" + artwork_sha256 + ".png", 0);
    candidates.emplace_back("artwork/" + artwork_sha256 + ".webp", 0);

    auto temp = cache_ ? cache_->temp_path_for(artwork_sha256)
                       : std::filesystem::temp_directory_path() /
                             ("lollypop-artwork-" + artwork_sha256);
    RemoteError last_error{RemoteErrorCode::NotFound, "artwork not found"};
    bool last_was_not_found = false;

    for (const auto& [path, expected_size] : candidates) {
        if (cancel.cancelled()) {
            std::error_code ec;
            std::filesystem::remove(temp, ec);
            return Result<std::string>::fail(RemoteErrorCode::Cancelled,
                                             "prefetcher cancelled");
        }
        RepositoryFileRef ref;
        ref.path = path;
        ref.sha256 = artwork_sha256;

        std::error_code ec;
        std::filesystem::remove(temp, ec);
        auto downloaded = repository_->download_file_with_transport(
            ref, temp.string(), cancel, {}, transport_);
        if (!downloaded) {
            std::filesystem::remove(temp, ec);
            if (downloaded.error.code == RemoteErrorCode::Cancelled) {
                return Result<std::string>::fail(downloaded.error);
            }
            last_error = downloaded.error;
            last_was_not_found = (downloaded.error.code == RemoteErrorCode::NotFound);
            continue;
        }

        // Only accept recognized images; reject anything else before touching
        // the cache so a corrupt/non-image object never gets admitted.
        std::string ext = detect_image_ext(temp);
        if (ext.empty()) {
            std::filesystem::remove(temp, ec);
            last_error = Result<std::string>::fail(RemoteErrorCode::CorruptMedia,
                                                   "not a recognized image").error;
            last_was_not_found = false;
            continue;
        }

        if (cache_) {
            auto admitted = cache_->admit_file(temp.string(), artwork_sha256,
                                               expected_size, -1, Kind::Artwork, ext);
            if (admitted) return Result<std::string>::ok(*admitted.value);
            std::filesystem::remove(temp, ec);
            last_error = admitted.error;
            last_was_not_found = false;
            if (last_error.code == RemoteErrorCode::Cancelled) break;
            continue;
        }
        return Result<std::string>::ok(temp.string());
    }

    // Record a definitive-miss cooldown so we don't hammer a missing artwork.
    // 404/410 => 24 h. Rate-limited => short cooldown. Everything else => none.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (last_was_not_found) {
            record_negative_locked(artwork_sha256, 24 * 60 * 60);
        } else if (last_error.code == RemoteErrorCode::RateLimited) {
            record_negative_locked(artwork_sha256, 60 * 60);
        }
    }
    return Result<std::string>::fail(last_error);
}

void RemoteArtworkPrefetcher::worker_loop() {
    while (true) {
        ArtworkPrefetchJob job;
        CancellationToken cancel;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this] {
                return !running_ || !job_queue_.empty();
            });
            if (!running_) return;
            job = std::move(job_queue_.top());
            job_queue_.pop();
            queued_.erase(job.artwork_sha256);
            in_flight_.emplace(job.artwork_sha256);
            cancel = CancellationToken(generation_cancel_);
            active_fetches_.fetch_add(1, std::memory_order_relaxed);
        }

        Result<std::string> res = fetch_one(job.artwork_sha256, cancel);

        active_fetches_.fetch_sub(1, std::memory_order_relaxed);

        ArtworkPrefetchResult result;
        result.artwork_sha256 = job.artwork_sha256;
        if (res) {
            result.cached_path = *res.value;
            result.ok = true;
        } else {
            result.ok = false;
            result.cancelled = (res.error.code == RemoteErrorCode::Cancelled);
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);
            in_flight_.erase(job.artwork_sha256);
        }

        if (on_result_ && !result.cancelled) {
            try {
                on_result_(result);
            } catch (const std::exception& e) {
                std::cerr << "RemoteArtworkPrefetcher: callback threw: "
                          << e.what() << std::endl;
            } catch (...) {
                std::cerr << "RemoteArtworkPrefetcher: callback threw unknown "
                             "exception"
                          << std::endl;
            }
        }
    }
}

} // namespace lollypop
