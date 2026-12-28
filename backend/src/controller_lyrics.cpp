#include "controller_internal.hpp"
#include "controller.hpp"
#include "manager.hpp"
#include "event_bus.hpp"
#include "timing.hpp"
#include "external_providers.hpp"
#include <json.hpp>

#include <glib.h>

#include "remote/cached_cloud_source.hpp"
#include "remote/remote_catalogue.hpp"
#include "remote/remote_media_cache.hpp"
#include "remote/remote_media_ram_cache.hpp"
#include "remote/remote_media_transport.hpp"

#include <glib.h>
#include <glibmm/convert.h>
#include <glibmm/dispatcher.h>

#include <fstream>
#include <iostream>
#include <algorithm>
#include <random>
#include <chrono>
#include <condition_variable>
#include <ctime>
#include <filesystem>
#include <optional>
#include <thread>
#include <unordered_set>

namespace lollypop {

namespace {
struct LyricsFetchWait {
    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;
    bool success = false;
};

}  // namespace

void BackendController::dispatch_lyrics_result() {
    std::vector<PendingLyricsDispatch> dispatches;
    {
        std::lock_guard<std::mutex> lock(pending_lyrics_mutex_);
        dispatches.swap(pending_lyrics_dispatches_);
    }
    for (auto& pending : dispatches) {
        if (!pending.callback) continue;
        try {
            pending.callback(pending.track_id, pending.result);
        } catch (const std::exception& e) {
            std::cerr << "BackendController: lyrics callback threw: "
                      << e.what() << std::endl;
        } catch (...) {
            std::cerr << "BackendController: lyrics callback threw unknown exception"
                      << std::endl;
        }
    }
}

uint64_t BackendController::register_lyrics_wait(std::function<void()> notify) {
    const uint64_t id = ++next_lyrics_wait_id_;
    std::lock_guard<std::mutex> lock(lyrics_waits_mutex_);
    lyrics_wait_notifiers_.emplace_back(id, std::move(notify));
    return id;
}

void BackendController::unregister_lyrics_wait(uint64_t id) {
    std::lock_guard<std::mutex> lock(lyrics_waits_mutex_);
    auto it = std::remove_if(lyrics_wait_notifiers_.begin(),
                             lyrics_wait_notifiers_.end(),
                             [id](const auto& entry) { return entry.first == id; });
    lyrics_wait_notifiers_.erase(it, lyrics_wait_notifiers_.end());
}

void BackendController::notify_lyrics_waits() {
    std::vector<std::function<void()>> notifiers;
    {
        std::lock_guard<std::mutex> lock(lyrics_waits_mutex_);
        notifiers.reserve(lyrics_wait_notifiers_.size());
        for (auto& entry : lyrics_wait_notifiers_) notifiers.push_back(entry.second);
    }
    for (auto& notify : notifiers) notify();
}

std::optional<Lyrics> BackendController::get_lyrics(const std::string& track_id) {
    if (!storage_) return std::nullopt;
    return storage_->get_lyrics(track_id);
}

bool BackendController::set_lyrics(const std::string& track_id,
                                   const std::string& text, bool synced,
                                   const std::string& source) {
    if (!storage_) return false;
    bool result = storage_->set_lyrics(track_id, text, synced, source);
    if (result) emit_library_changed();
    return result;
}

void BackendController::request_lyrics(
    const std::string& track_id,
    LegacyLyricsCallback callback) {
    if (!callback) return;

    // Every request owns its callback; results are queued independently so a
    // concurrent request cannot overwrite an earlier one.
    const auto alive = workers_alive_;
    auto enqueue = [this, alive](const std::string& id, const Lyrics& lyrics,
                                 LegacyLyricsCallback cb) {
        if (!alive || !alive->load()) return;
        {
            std::lock_guard<std::mutex> lock(pending_lyrics_mutex_);
            pending_lyrics_dispatches_.push_back(
                PendingLyricsDispatch{id, lyrics, std::move(cb)});
        }
        if (lyrics_dispatcher_) lyrics_dispatcher_->emit();
    };

    if (lyrics_manager_) {
        // Look up the track for artist/title/file_path/embedded_lyrics.
        Track track;
        {
            std::lock_guard<std::mutex> lock(storage_mutex_);
            track = storage_->get_track(track_id);
        }

        // Remote tracks live in the cloud catalogue, not local storage.
        // Resolve their artist/title so external lyrics providers can match.
        if (track_id.rfind("remote:", 0) == 0) {
            const std::string remote_id = track_id.substr(7);
            if (remote_service_ && remote_service_->catalogue()) {
                if (auto info = remote_service_->catalogue()->get_track(remote_id)) {
                    if (track.artist.empty()) track.artist = info->artist;
                    if (track.title.empty()) track.title = info->title;
                }
            }
            if ((track.artist.empty() || track.title.empty()) &&
                current_remote_track_id_ == remote_id) {
                if (track.artist.empty()) track.artist = current_track_.artist;
                if (track.title.empty()) track.title = current_track_.title;
            }
        }

        // The callback may run synchronously from cache or later on the lyrics
        // worker. The alive token prevents teardown races in both cases.
        lyrics_manager_->request_lyrics(
            track_id,
            track.artist,
            track.title,
            track.file_path,
            track.embedded_lyrics,
            [this, alive, enqueue, cb = std::move(callback)](
                const std::string& fetched_id, const Lyrics& lyrics) mutable {
                if (alive && alive->load() && storage_) {
                    std::lock_guard<std::mutex> lock(storage_mutex_);
                    // Never persist a failed/empty fetch (""" would become
                    // a permanent hit). Explicit clears go via set_lyrics().
                    if (alive->load() && storage_ && !lyrics.text.empty()) {
                        storage_->set_lyrics(fetched_id, lyrics.text,
                                             lyrics.synced, lyrics.source);
                    }
                }
                enqueue(fetched_id, lyrics, std::move(cb));
            });
    } else {
        enqueue(track_id, Lyrics{track_id, "", false, "", 0}, std::move(callback));
    }
}

bool BackendController::has_synced_lyrics(const std::string& track_id) {
    if (lyrics_manager_) {
        auto lyrics = lyrics_manager_->get_lyrics(track_id);
        if (lyrics && lyrics->synced && !lyrics->text.empty()) {
            return true;
        }
    }
    // Fallback: check storage directly
    auto opt = storage_->get_lyrics(track_id);
    return opt && opt->synced && !opt->text.empty();
}

std::string BackendController::get_synced_lyrics(const std::string& track_id) {
    if (lyrics_manager_) {
        auto lyrics = lyrics_manager_->get_lyrics(track_id);
        if (lyrics && lyrics->synced) {
            return lyrics->text;
        }
    }
    auto opt = storage_->get_lyrics(track_id);
    if (opt && opt->synced) {
        return opt->text;
    }
    return "";
}

std::string BackendController::get_plain_lyrics(const std::string& track_id) {
    if (lyrics_manager_) {
        auto lyrics = lyrics_manager_->get_lyrics(track_id);
        if (lyrics && !lyrics->synced) {
            return lyrics->text;
        }
    }
    auto opt = storage_->get_lyrics(track_id);
    if (opt && !opt->synced) {
        return opt->text;
    }
    return "";
}

void BackendController::request_synced_lyrics(const std::string& track_id,
                                              ILyricsService::SyncedLyricsReadyCallback cb) {
    // Reuse the existing lyrics request mechanism
    request_lyrics(track_id, [this, track_id, cb = std::move(cb)](
        const std::string& id, const std::optional<Lyrics>& lyrics) {
        if (cb && lyrics) cb(id, lyrics->text);
        else if (cb) cb(id, "");
    });
}

void BackendController::request_plain_lyrics(const std::string& track_id,
                                             ILyricsService::LyricsReadyCallback cb) {
    request_lyrics(track_id, [this, track_id, cb = std::move(cb)](
        const std::string& id, const std::optional<Lyrics>& lyrics) {
        if (cb && lyrics) cb(id, lyrics->text);
        else if (cb) cb(id, "");
    });
}

bool BackendController::save_synced_lyrics(const std::string& track_id, const std::string& lrc_text) {
    return set_lyrics(track_id, lrc_text, true, "user");
}

bool BackendController::save_plain_lyrics(const std::string& track_id, const std::string& lyrics) {
    return set_lyrics(track_id, lyrics, false, "user");
}

std::string BackendController::get_embedded_synced_lyrics(const std::string& track_id) {
    auto track = storage_->get_track(track_id);
    if (!track.embedded_lyrics.empty()) {
        // Check if embedded lyrics are synced (contain LRC timestamps)
        if (track.embedded_lyrics.find('[') != std::string::npos &&
            track.embedded_lyrics.find(']') != std::string::npos) {
            return track.embedded_lyrics;
        }
    }
    return "";
}

std::string BackendController::get_embedded_plain_lyrics(const std::string& track_id) {
    auto track = storage_->get_track(track_id);
    if (!track.embedded_lyrics.empty()) {
        // Return embedded lyrics as plain text (strip timestamps if present)
        if (track.embedded_lyrics.find('[') != std::string::npos) {
            // Simple strip - the LyricsManager can do better parsing
            return track.embedded_lyrics;
        }
        return track.embedded_lyrics;
    }
    return "";
}

std::vector<std::string> BackendController::get_lyrics_providers() {
    return {"lrclib", "embedded", "local"};
}

void BackendController::fetch_missing_lyrics(
    std::function<void(int fetched, int total)> progress_callback) {
    spawn_background_worker(
        [this, progress_callback = std::move(progress_callback)](
            const WorkerAliveToken& alive) mutable {
            if (!alive->load() || !storage_ || !lyrics_manager_) {
                if (progress_callback && alive->load()) progress_callback(0, 0);
                return;
            }

            std::vector<Track> tracks;
            {
                std::lock_guard<std::mutex> lock(storage_mutex_);
                tracks = storage_->get_all_tracks();
            }
            const int total = static_cast<int>(tracks.size());
            int fetched = 0;
            if (total == 0) {
                if (progress_callback && alive->load()) progress_callback(0, 0);
                return;
            }

            for (const auto& track : tracks) {
                if (!alive->load()) return;

                bool has_lyrics = false;
                {
                    std::lock_guard<std::mutex> lock(storage_mutex_);
                    auto existing = storage_->get_lyrics(track.id);
                    has_lyrics = existing && !existing->text.empty();
                }
                if (has_lyrics) continue;

                // Shared wait state outlives this worker if shutdown cancels it
                // before the lyrics manager invokes the callback.
                auto wait = std::make_shared<LyricsFetchWait>();
                const uint64_t lyrics_wait_id = register_lyrics_wait(
                    [wait] { wait->cv.notify_all(); });
                lyrics_manager_->request_lyrics(
                    track.id, track.artist, track.title, track.file_path,
                    track.embedded_lyrics,
                    [alive, wait](const std::string&, const Lyrics& lyrics) {
                        {
                            std::lock_guard<std::mutex> lock(wait->mutex);
                            wait->done = true;
                            wait->success = !lyrics.text.empty();
                        }
                        wait->cv.notify_one();
                    });

                bool success = false;
                {
                    std::unique_lock<std::mutex> lock(wait->mutex);
                    wait->cv.wait_for(lock, std::chrono::seconds(30), [&] {
                        return !alive->load() || wait->done;
                    });
                    unregister_lyrics_wait(lyrics_wait_id);
                    if (!alive->load()) return;
                    success = wait->success;
                }
                if (success) ++fetched;

                if (progress_callback && alive->load()) {
                    progress_callback(fetched, total);
                }
                sleep_alive(alive, 200);   // B138
            }
        });
}

void BackendController::fetch_all_lyrics(
    std::function<void(int fetched, int total)> progress_callback) {
    spawn_background_worker(
        [this, progress_callback = std::move(progress_callback)](
            const WorkerAliveToken& alive) mutable {
            if (!alive->load() || !storage_ || !lyrics_manager_) {
                if (progress_callback && alive->load()) progress_callback(0, 0);
                return;
            }

            std::vector<Track> tracks;
            {
                std::lock_guard<std::mutex> lock(storage_mutex_);
                tracks = storage_->get_all_tracks();
            }
            const int total = static_cast<int>(tracks.size());
            int fetched = 0;
            if (total == 0) {
                if (progress_callback && alive->load()) progress_callback(0, 0);
                return;
            }

            for (const auto& track : tracks) {
                if (!alive->load()) return;

                auto wait = std::make_shared<LyricsFetchWait>();
                const uint64_t lyrics_wait_id = register_lyrics_wait(
                    [wait] { wait->cv.notify_all(); });
                lyrics_manager_->request_lyrics(
                    track.id, track.artist, track.title, track.file_path,
                    track.embedded_lyrics,
                    [alive, wait](const std::string&, const Lyrics& lyrics) {
                        {
                            std::lock_guard<std::mutex> lock(wait->mutex);
                            wait->done = true;
                            wait->success = !lyrics.text.empty();
                        }
                        wait->cv.notify_one();
                    });

                bool success = false;
                {
                    std::unique_lock<std::mutex> lock(wait->mutex);
                    wait->cv.wait_for(lock, std::chrono::seconds(30), [&] {
                        return !alive->load() || wait->done;
                    });
                    unregister_lyrics_wait(lyrics_wait_id);
                    if (!alive->load()) return;
                    success = wait->success;
                }
                if (success) ++fetched;

                if (progress_callback && alive->load()) {
                    progress_callback(fetched, total);
                }
                sleep_alive(alive, 200);   // B138
            }
        });
}


} // namespace lollypop
