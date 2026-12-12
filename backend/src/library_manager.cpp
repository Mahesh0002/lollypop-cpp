/**
 * Lollypop C++ - LibraryManager Implementation
 */

#include "library_manager.hpp"

#include "manager.hpp"
#include "timing.hpp"

#include <chrono>
#include <iostream>

namespace lollypop {

LibraryManager::LibraryManager() {
    periodic_ = std::make_unique<PeriodicScanState>();
}

LibraryManager::~LibraryManager() {
    shutdown();
}

bool LibraryManager::initialize(StorageManager* storage,
                                 LibraryScanner* scanner,
                                 std::size_t max_pending_jobs) {
    storage_ = storage;
    scanner_ = scanner;
    max_pending_jobs_ = max_pending_jobs;

    if (!scanner_) {
        std::cerr << "LibraryManager: no scanner provided" << std::endl;
        return false;
    }

    scanner_->set_track_found_with_cache_callback(
        [this](const Track& track, bool from_cache) {
            // CTL-4: short per-batch transactions around the forwarded
            // writes, instead of one transaction spanning the whole scan;
            // SQL errors are propagated via error_cb_.
            if (storage_ && !batch_transaction_open_) {
                if (storage_->begin_transaction()) {
                    batch_transaction_open_ = true;
                    batch_track_count_ = 0;
                } else if (error_cb_) {
                    error_cb_(track.file_path, "begin scan batch failed");
                }
            }
            if (track_with_cache_cb_) {
                track_with_cache_cb_(track, from_cache);
            } else if (track_cb_) {
                track_cb_(track);
            }
            if (batch_transaction_open_ &&
                ++batch_track_count_ >= kBatchSize) {
                if (!storage_->commit_transaction()) {
                    if (error_cb_)
                        error_cb_(track.file_path, "commit scan batch failed");
                    storage_->rollback_transaction();
                }
                batch_transaction_open_ = false;
                batch_track_count_ = 0;
            }
        });
    scanner_->set_error_callback([this](const std::string& file,
                                         const std::string& error) {
        if (error_cb_) error_cb_(file, error);
    });

    running_ = true;
    worker_thread_ = std::thread(&LibraryManager::worker_loop, this);

    // Start periodic scan timer if enabled
    if (periodic_->enabled.load()) {
        start_periodic_scan_timer();
    }
    return true;
}

void LibraryManager::shutdown() {
    if (!running_) return;
    running_ = false;
    cancel_requested_ = true;
    // Stop periodic scan timer
    stop_periodic_scan_timer();
    // Scanner cancellation is handled by the owner (BackendController)
    // to avoid raw-pointer lifetime issues.
    queue_cv_.notify_all();
    if (worker_thread_.joinable()) worker_thread_.join();
}

void LibraryManager::set_scan_progress_callback(ScanProgressCallback cb) {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    progress_cb_ = std::move(cb);
    scanner_->set_progress_callback(progress_cb_);
}

void LibraryManager::set_scan_finished_callback(ScanFinishedCallback cb) {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    finished_cb_ = std::move(cb);
}

void LibraryManager::set_track_found_callback(TrackFoundCallback cb) {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    track_cb_ = std::move(cb);
}

void LibraryManager::set_track_found_with_cache_callback(
    TrackFoundWithCacheCallback cb) {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    track_with_cache_cb_ = std::move(cb);
}

void LibraryManager::set_error_callback(ErrorCallback cb) {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    error_cb_ = std::move(cb);
}

bool LibraryManager::scan_directory(const std::string& path, bool recursive) {
    if (path.empty()) return false;

    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (!running_) return false;

    // A new scan request clears any prior cancellation state.
    cancel_requested_ = false;

    // Coalesce duplicates: one pending job per path.
    if (pending_paths_.count(path)) return true;
    if (queue_.size() >= max_pending_jobs_) return false;

    pending_paths_.insert(path);
    queue_.push(ScanJob{ScanJob::Type::Directory, path, recursive});
    queue_cv_.notify_one();
    return true;
}

bool LibraryManager::scan_file(const std::string& path) {
    if (path.empty()) return false;

    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (!running_) return false;

    cancel_requested_ = false;

    if (pending_paths_.count(path)) return true;
    if (queue_.size() >= max_pending_jobs_) return false;

    pending_paths_.insert(path);
    queue_.push(ScanJob{ScanJob::Type::File, path, false});
    queue_cv_.notify_one();
    return true;
}

bool LibraryManager::reconcile(const std::string& path) {
    if (path.empty()) return false;

    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (!running_) return false;

    cancel_requested_ = false;

    // Reconciliation is a full rescan; coalesce too.
    if (pending_paths_.count(path)) return true;
    if (queue_.size() >= max_pending_jobs_) return false;

    pending_paths_.insert(path);
    queue_.push(ScanJob{ScanJob::Type::Reconcile, path, true});
    queue_cv_.notify_one();
    return true;
}

void LibraryManager::cancel() {
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        cancel_requested_ = true;
        // Drop pending jobs as well: the worker skips them, but leaving them
        // queued would make the next scan process stale jobs and could hit
        // max_pending_jobs_.
        while (!queue_.empty()) queue_.pop();
        pending_paths_.clear();
    }
    queue_cv_.notify_all();
    // Scanner cancellation is handled by the owner (BackendController)
    // to avoid raw-pointer lifetime issues.
}

bool LibraryManager::is_scanning() const {
    return scanning_;
}

void LibraryManager::worker_loop() {
    while (running_) {
        ScanJob job;
        {
            std::unique_lock<std::mutex> lock(queue_mutex_);
            queue_cv_.wait(lock, [this] {
                return !running_ || !queue_.empty();
            });
            if (!running_ && queue_.empty()) return;
            if (queue_.empty()) continue;
            job = std::move(queue_.front());
            queue_.pop();
            pending_paths_.erase(job.path);
        }

        if (cancel_requested_.load()) {
            // Cancelled: drain (skip) all remaining jobs without processing,
            // then exit. Do not clear cancel_requested_ here; a new scan
            // request (scan_directory/scan_file) resets it.
            continue;
        }

        scanning_ = true;
        process_job(job);
        scanning_ = false;
    }
}

void LibraryManager::process_job(const ScanJob& job) {
    if (!scanner_) return;

    bool cancelled = false;

    timing::mark("scan_worker_start");

    switch (job.type) {
        case ScanJob::Type::Directory: {
            std::cout << "LibraryManager: scanning directory " << job.path
                      << " (recursive=" << job.recursive << ")" << std::endl;
            scanner_->scan_directory(job.path, job.recursive);
            cancelled = scanner_->is_cancelled();
            break;
        }
        case ScanJob::Type::File: {
            std::cout << "LibraryManager: scanning file " << job.path
                      << std::endl;
            scanner_->scan_file(job.path);
            cancelled = scanner_->is_cancelled();
            break;
        }
        case ScanJob::Type::Reconcile: {
            std::cout << "LibraryManager: reconciling " << job.path << std::endl;
            // Reconciliation is a full rescan of the library root.
            scanner_->scan_directory(job.path, true);
            cancelled = scanner_->is_cancelled();
            break;
        }
    }

    timing::mark("scan_traversal_done");

    if (storage_ && batch_transaction_open_) {
        batch_transaction_open_ = false;
        batch_track_count_ = 0;
        const bool ok = cancelled ? storage_->rollback_transaction()
                                  : storage_->commit_transaction();
        if (!ok) {
            std::cerr << "LibraryManager: final scan batch "
                      << (cancelled ? "rollback" : "commit") << " failed for "
                      << job.path << std::endl;
            if (error_cb_)
                error_cb_(job.path, "scan batch transaction failed");
            cancelled = true;
        }
    }

    timing::mark("scan_commit_done");

    scanner_->reset_cancellation();

    if (finished_cb_) {
        finished_cb_(!cancelled, cancelled);
    }
}

void LibraryManager::set_periodic_scan_enabled(bool enabled) {
    bool was_enabled = periodic_->enabled.exchange(enabled);
    if (enabled && !was_enabled) {
        if (running_) start_periodic_scan_timer();
    } else if (!enabled && was_enabled) {
        stop_periodic_scan_timer();
    }
}

bool LibraryManager::is_periodic_scan_enabled() const {
    return periodic_->enabled.load();
}

void LibraryManager::set_periodic_scan_interval(std::chrono::minutes interval) {
    if (interval.count() < 1) interval = std::chrono::minutes(1);
    if (interval.count() > 1440) interval = std::chrono::minutes(1440);  // Max 24 hours
    periodic_->interval = interval;
    // Restart timer with new interval if running
    if (periodic_->enabled.load() && running_) {
        stop_periodic_scan_timer();
        start_periodic_scan_timer();
    }
}

std::chrono::minutes LibraryManager::get_periodic_scan_interval() const {
    return periodic_->interval;
}

void LibraryManager::add_library_root(const std::string& path) {
    if (path.empty()) return;
    std::lock_guard<std::mutex> lock(periodic_->roots_mutex);
    periodic_->roots.insert(path);
}

void LibraryManager::remove_library_root(const std::string& path) {
    if (path.empty()) return;
    std::lock_guard<std::mutex> lock(periodic_->roots_mutex);
    periodic_->roots.erase(path);
}

std::vector<std::string> LibraryManager::get_library_roots() const {
    std::lock_guard<std::mutex> lock(periodic_->roots_mutex);
    return std::vector<std::string>(periodic_->roots.begin(), periodic_->roots.end());
}

void LibraryManager::start_periodic_scan_timer() {
    if (periodic_->timer_running.exchange(true)) return;

    // A previously stopped timer may still be joinable.
    if (periodic_->timer_thread.joinable()) {
        periodic_->timer_thread.join();
    }

    periodic_->timer_thread = std::thread([this] {
        std::unique_lock<std::mutex> lock(periodic_->timer_mutex);
        while (periodic_->timer_running.load()) {
            // Wait for the interval or until notified to stop
            periodic_->timer_cv.wait_for(lock, periodic_->interval, [this] {
                return !periodic_->timer_running.load();
            });

            if (!periodic_->timer_running.load()) break;
            if (!running_) break;

            // Get library roots and schedule scans
            std::vector<std::string> roots = get_library_roots();
            for (const auto& root : roots) {
                if (!running_ || !periodic_->timer_running.load()) break;
                scan_directory(root, true);  // Incremental scan (uses mtime cache)
            }
        }
    });
}

void LibraryManager::stop_periodic_scan_timer() {
    if (!periodic_->timer_running.exchange(false)) return;
    periodic_->timer_cv.notify_all();
    if (periodic_->timer_thread.joinable()) {
        periodic_->timer_thread.join();
    }
}

}  // namespace lollypop
