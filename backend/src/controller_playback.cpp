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

gboolean BackendController::seek_debounce_timeout(gpointer data) {
    auto* self = static_cast<BackendController*>(data);
    if (!self) return G_SOURCE_REMOVE;

    double seek_pos = self->pending_seek_position_;

    self->seek_debounce_timer_id_ = 0;
    self->seek_pending_ = false;

    // Commit the seek. The position_ was already updated immediately for
    // UI responsiveness during scrubbing.
    if (self->playback_source_manager_ && self->audio_engine_) {
        self->playback_source_manager_->seek(seek_pos);
    }
    return G_SOURCE_REMOVE;
}

void BackendController::setup_audio_callbacks() {
    // Position updates flow to UI and MPRIS server.
    audio_engine_->set_position_callback([this](double position, double duration) {
        if (duration > 0.0) duration_ = duration;
        if (!seek_pending_) {
            position_ = position;
        }
        // While a scrub is being debounced, keep reporting the requested
        // position instead of the stale pipeline position.
        emit_position_changed(position_, duration_);
        if (mpris_server_) {
            mpris_server_->update_position(position_);
            mpris_server_->update_duration(duration_);
        }
    });

    // Playback state changes: only PlaybackController updates playing_.
    audio_engine_->set_state_callback([this](AudioEngine::PlaybackState state) {
        // Buffering is orthogonal to playing/paused: surface it so the UI can
        // show progress that is waiting on data, then clear it on the next
        // real state.
        if (state == AudioEngine::PlaybackState::Buffering) {
            set_buffering(true);
            return;
        }
        set_buffering(false);
        // Ignore transient states right after we just started playback;
        // the GStreamer pipeline may report Stopped while transitioning
        // to Playing, which would override our playing_=true.
        if (just_started_) {
            just_started_ = false;
            return;
        }
        // Ignore transient Playing state during the PLAYING->PAUSED
        // transition triggered by pause(). Clear the flag once we reach
        // a terminal state (Paused/Stopped/Error).
        if (pausing_) {
            if (state == AudioEngine::PlaybackState::Paused ||
                state == AudioEngine::PlaybackState::Stopped ||
                state == AudioEngine::PlaybackState::Error) {
                pausing_ = false;
            }
            return;
        }
        if (state == AudioEngine::PlaybackState::Buffering) {
            return;
        }
        const bool playing = (state == AudioEngine::PlaybackState::Playing);
        if (playing) {
            was_playing_before_audio_error_ = true;
            audio_error_retry_count_.store(0);
        } else if (state == AudioEngine::PlaybackState::Stopped ||
                   state == AudioEngine::PlaybackState::Error) {
            // Preserve was_playing_before_audio_error_ on Error so recovery can resume.
            if (state == AudioEngine::PlaybackState::Stopped) {
                was_playing_before_audio_error_ = false;
            }
        }
        set_playing(playing);
        if (mpris_server_) {
            if (state == AudioEngine::PlaybackState::Stopped ||
                state == AudioEngine::PlaybackState::Error) {
                mpris_server_->update_stopped();
            } else {
                mpris_server_->update_playback_status(playing);
            }
        }
        sync_mpris_capabilities();
    });

    // End of stream - advance to next track.
    audio_engine_->set_eos_callback([this]() {
        std::cout << "BackendController: End of stream reached" << std::endl;
        const std::string ended_remote_id = current_remote_track_id_;
        if (queue_manager_->repeat_mode() == RepeatMode::Track) {
            // Repeat-track keeps the same song, so its chunks stay valid.
            position_ = 0.0;
            audio_engine_->seek(0.0);
            audio_engine_->play();
            set_playing(true);
            emit_position_changed(0.0, duration_);
            if (mpris_server_) {
                mpris_server_->update_position(0.0);
                mpris_server_->notify_seeked(0.0);
            }
        } else if (audio_engine_->is_gapless_enabled() &&
                   audio_engine_->has_preloaded_next() &&
                   audio_engine_->commit_next_track()) {
            // Gapless: the preloaded next track is now active. Refresh state
            // for the new current queue entry.
            const auto entry_id = queue_manager_->current_entry_id();
            const auto track_id = queue_manager_->track_id_at(
                queue_manager_->current_index());
            if (track_id.rfind("remote:", 0) == 0) {
                current_remote_track_id_ = track_id.substr(7);
                current_track_ = Track{};
                current_track_.id = track_id;
                duration_ = 0.0; // unknown until metadata resolves
            } else {
                std::lock_guard<std::mutex> lock(storage_mutex_);
                current_track_ = storage_->get_track(track_id);
                duration_ = current_track_.duration;
            }
            position_ = 0.0;
            stats_recorded_for_request_ = false;
            history_recorded_for_request_ = false;
            set_playing(true);
            emit_track_changed(current_track_);
            emit_position_changed(0.0, duration_);
            emit_queue_changed();
            if (mpris_server_) {
                mpris_server_->update_track(current_track_,
                                            std::to_string(queue_manager_->current_index()));
                mpris_server_->update_playback_status(true);
                mpris_server_->update_position(0.0);
                mpris_server_->update_duration(duration_);
            }
            sync_mpris_capabilities();
            // The ended song is no longer in the window; drop its RAM chunks
            // and refresh the window around the new current song.
            evict_remote_from_ram(ended_remote_id);
            refresh_remote_cache_window();
        } else {
            // Drop the ended song's RAM chunks before advancing; the new
            // window refresh evicts anything else outside the 3-song window.
            if (queue_manager_->repeat_mode() != RepeatMode::Track) {
                evict_remote_from_ram(ended_remote_id);
            }
            next_track();
        }
    });

    audio_engine_->set_load_state_callback(
        [this](uint64_t request_id, LoadState state, const std::string& error) {
            on_audio_load_state(request_id, state, error);
        });
    audio_engine_->set_buffering_progress_callback([this](int percent) {
        if (percent < 100) set_buffering(true);
        for (auto& cb : buffering_progress_callbacks_) {
            if (cb) cb(percent);
        }
    });

    // Audio engine errors.
    audio_engine_->set_error_callback([this](const std::string& error) {
        std::cerr << "BackendController: Audio engine error: " << error << std::endl;
        // Mark intent to resume if we were playing before the error.
        if (playing_) was_playing_before_audio_error_ = true;
        schedule_audio_error_recovery();
    });


}

gboolean BackendController::audio_error_retry_timeout(gpointer data) {
    auto* self = static_cast<BackendController*>(data);
    self->audio_error_retry_timer_id_ = 0;
    self->execute_audio_error_recovery();
    return G_SOURCE_REMOVE;
}

void BackendController::schedule_audio_error_recovery() {
    if (audio_error_recovery_scheduled_.exchange(true)) return;
    if (shutdown_complete_ || !audio_engine_) {
        audio_error_recovery_scheduled_.store(false);
        return;
    }

    const int attempt = audio_error_retry_count_.load();
    if (attempt >= kMaxAudioErrorRetries) {
        std::cerr << "BackendController: Audio recovery gave up after "
                  << attempt << " attempts" << std::endl;
        audio_error_recovery_scheduled_.store(false);
        audio_error_retry_count_.store(0);
        const bool should_skip = was_playing_before_audio_error_;
        was_playing_before_audio_error_ = false;
        // Unrecoverable: try skipping to next track (bounded) to avoid getting stuck.
        if (should_skip && is_playback_source_internal() &&
            queue_manager_->repeat_mode() != RepeatMode::Track &&
            consecutive_error_skips_ < kMaxConsecutiveErrorSkips) {
            auto next_idx = queue_manager_->next_index();
            if (next_idx.has_value()) {
                ++consecutive_error_skips_;
                std::cerr << "BackendController: Skipping to next track after unrecoverable error ("
                          << consecutive_error_skips_ << "/" << kMaxConsecutiveErrorSkips << ")" << std::endl;
                start_queue_index(*next_idx);
                return;
            }
        }
        consecutive_error_skips_ = 0;
        set_playing(false);
        if (mpris_server_) mpris_server_->update_stopped();
        return;
    }

    // Exponential backoff: 0s, 1s, 2s, 4s (capped).
    const unsigned delay_sec = (attempt == 0) ? 0u : std::min(4u, (1u << (attempt - 1)));
    if (delay_sec == 0) {
        // Run on next idle-ish tick to avoid re-entrancy inside GStreamer callback.
        audio_error_retry_timer_id_ = g_timeout_add(0, &BackendController::audio_error_retry_timeout, this);
    } else {
        std::cerr << "BackendController: Scheduling audio recovery attempt "
                  << (attempt + 1) << "/" << kMaxAudioErrorRetries
                  << " in " << delay_sec << "s" << std::endl;
        audio_error_retry_timer_id_ = g_timeout_add_seconds(delay_sec, &BackendController::audio_error_retry_timeout, this);
    }
}

void BackendController::execute_audio_error_recovery() {
    audio_error_recovery_scheduled_.store(false);
    if (shutdown_complete_ || !audio_engine_) return;
    // Remote failures are handled by the resolver path (re-resolve once,
    // otherwise mark unavailable); the local pipeline rebuild cannot help.
    if (!current_remote_track_id_.empty()) return;

    const int attempt = audio_error_retry_count_.fetch_add(1) + 1;
    std::cerr << "BackendController: Audio recovery attempt " << attempt
              << "/" << kMaxAudioErrorRetries << std::endl;

    if (audio_engine_->recover_from_error()) {
        std::cerr << "BackendController: Error recovery succeeded" << std::endl;
        audio_engine_->set_volume(volume_);
        // Pipeline was rebuilt; re-sync visualizer to negotiated caps.
        if (visualizer_engine_ && audio_engine_) {
            visualizer_engine_->set_sample_rate(audio_engine_->get_viz_sample_rate());
        }
        if (was_playing_before_audio_error_) {
            audio_engine_->play();
            set_playing(true);
            if (mpris_server_) {
                mpris_server_->update_playback_status(true);
                mpris_server_->update_track(current_track_);
            }
        } else {
            // Recovered pipeline but don't auto-play if user wasn't playing.
            if (mpris_server_) mpris_server_->update_track(current_track_);
        }
        audio_error_retry_count_.store(0);
        consecutive_error_skips_ = 0;
        return;
    }

    std::cerr << "BackendController: Error recovery failed (attempt " << attempt << ")" << std::endl;
    // Retry (bounded).
    schedule_audio_error_recovery();
}

void BackendController::play_track(const std::string& track_id) {
    std::cerr << "BackendController: play_track(" << track_id << ")" << std::endl;
    play_tracks({track_id}, 0);
}

void BackendController::play_tracks(const std::vector<std::string>& track_ids, size_t start_index) {
    if (track_ids.empty()) return;

    user_started_playback_ = true;
    queue_manager_->set_queue(track_ids, start_index);
    persist_queue();
    // set_queue() clamps start_index into range; use the clamped cursor so
    // start_queue_index() validates the value that was actually set.
    start_queue_index(queue_manager_->current_index());
}

bool BackendController::start_queue_index(size_t index) {
    if (!queue_manager_->validate_index(index)) return false;

    // Sync the queue manager cursor to the requested index.
    queue_manager_->set_current_index(index);

    const std::string track_id = queue_manager_->track_id_at(index);
    const uint64_t generation = load_request_generation_.fetch_add(1) + 1;
    {
        std::lock_guard<std::mutex> lock(remote_cancel_mutex_);
        current_remote_cancel_.request_cancel();
        current_remote_cancel_ = CancellationToken();
    }
    if (active_engine_request_ != 0 && audio_engine_) {
        audio_engine_->cancel_load(active_engine_request_);
        active_engine_request_ = 0;
    }
    release_current_remote_pin();
    current_remote_track_id_.clear();
    {
        std::lock_guard<std::mutex> lock(remote_artwork_mutex_);
        current_remote_artwork_sha256_.clear();
    }
    current_media_source_ = MediaSource{};
    stats_recorded_for_request_ = false;
    history_recorded_for_request_ = false;

    audio_error_retry_count_.store(0);
    was_playing_before_audio_error_ = false;
    if (audio_error_retry_timer_id_ != 0) {
        g_source_remove(audio_error_retry_timer_id_);
        audio_error_retry_timer_id_ = 0;
    }
    audio_error_recovery_scheduled_.store(false);

    if (track_id.rfind("remote:", 0) == 0) {
        const std::string remote_id = track_id.substr(7);
        auto r = start_remote_queue_entry(remote_id, generation);
        if (r == RemoteStartResult::Failed) {
            std::cerr << "BackendController: Failed to start remote track: " << remote_id << std::endl;
        }
        position_ = 0.0;
    } else {
        {
            std::lock_guard<std::mutex> lock(storage_mutex_);
            current_track_ = storage_->get_track(track_id);
        }
        duration_ = current_track_.duration;
        position_ = 0.0;

        if (current_track_.id.empty()) {
            std::cerr << "BackendController: Track not found in queue" << std::endl;
            set_buffering(false);
            set_playing(false);
            return false;
        } else if (current_track_.file_path.empty()) {
            std::cerr << "BackendController: Track has no file path: "
                      << current_track_.title << std::endl;
            set_buffering(false);
            set_playing(false);
            return false;
        } else if (audio_source_enabled_) {
            MediaSource source{MediaTransport::LocalFile, current_track_.file_path,
                               "local", {}, 0};
            LoadOptions options;
            options.load_generation = generation;
            options.expected_duration = duration_ > 0 ? std::optional<double>(duration_)
                                                      : std::nullopt;
            active_engine_request_ = audio_engine_->load_source(source, options);
            set_buffering(active_engine_request_ != 0);
            if (active_engine_request_ == 0)
                std::cerr << "BackendController: async load rejected: "
                          << current_track_.file_path << std::endl;
        } else {
            std::cerr << "BackendController: Loading track: " << current_track_.file_path << std::endl;
            active_engine_request_ = audio_engine_->load_track(current_track_.file_path);
            set_buffering(active_engine_request_ != 0);
            if (active_engine_request_ == 0) {
                std::cerr << "BackendController: async load rejected: "
                          << current_track_.file_path << std::endl;
            }
            // Playback will start via on_audio_load_state callback (LoadState::Ready -> play, LoadState::Playing -> set_playing)
        }
    }

    refresh_remote_cache_window();
    emit_track_changed(current_track_);
    emit_position_changed(0.0, duration_);
    emit_queue_changed();

    if (mpris_server_) {
        mpris_server_->update_track(current_track_,
                                    std::to_string(queue_manager_->current_index()));
        if (playing_) {
            mpris_server_->update_playback_status(true);
        } else {
            mpris_server_->update_stopped();
        }
        mpris_server_->update_position(0.0);
        mpris_server_->update_duration(duration_);
    }
    sync_mpris_capabilities();

    return playing_;
}

void BackendController::update_play_statistics() {
    if (current_track_.id.empty()) return;
    // Remote IDs are not rows in local SQLite; recording them violates the
    // local-storage invariant and pollutes play counts.
    if (current_track_.id.rfind("remote:", 0) == 0) return;
    {
        std::lock_guard<std::mutex> lock(storage_mutex_);
        if (storage_) {
            storage_->update_play_count(current_track_.id);
            storage_->update_last_played(current_track_.id);
        }
    }
    invalidate_read_caches();
    current_track_.play_count++;
    current_track_.last_played = static_cast<int64_t>(std::time(nullptr));
}

void BackendController::record_history_entry(const std::string& track_id,
                                             const std::string& entry_id,
                                             const std::string& source) {
    if (track_id.empty()) return;
    HistoryEntry entry{track_id, entry_id, source, std::time(nullptr)};
    {
        std::lock_guard<std::mutex> lock(history_mutex_);
        auto existing = std::find_if(
            history_stack_.begin(), history_stack_.end(),
            [&entry_id](const HistoryEntry& e) { return e.entry_id == entry_id; });
        if (existing != history_stack_.end()) {
            // Revisited entry: refresh its timestamp and move it to the back
            // so history reflects recency without accumulating duplicates.
            *existing = entry;
            if (existing != history_stack_.end() - 1) {
                history_stack_.erase(existing);
                history_stack_.push_back(entry);
            }
        } else {
            history_stack_.push_back(entry);
            if (history_stack_.size() > kMaxHistorySize)
                history_stack_.erase(history_stack_.begin());
        }
    }
    if (storage_) {
        std::lock_guard<std::mutex> slock(storage_mutex_);
        StorageManager::ListeningHistoryEntry e;
        e.track_id = entry.track_id;
        e.entry_id = entry.entry_id;
        e.source = entry.source;
        e.started_at = entry.started_at;
        storage_->record_listening_history(e);
    }
}

void BackendController::toggle_play_pause() {
    if (changing_playback_state_) {
        return;
    }

    // Route through PlaybackSourceManager for source-aware behavior.
    // For internal source with no current track, try to start queue.
    if (!playing_ && current_track_.id.empty() && is_playback_source_internal()) {
        if (!queue_manager_->entries().empty()) {
            start_queue_index(queue_manager_->current_index());
            return;
        }
    }

    // For internal playback, playing_ is authoritative. Drive the engine to
    // the chosen state instead of asking play_pause() to infer it from a
    // possibly stale GStreamer state left by an interrupted pause.
    if (is_playback_source_internal()) {
        if (playing_) {
            pause();
            return;
        }
        pausing_ = false;
        set_playing(true);
        playback_source_manager_->play();
        sync_mpris_capabilities();
        return;
    }

    // External players own their state; delegate the toggle to them.
    playback_source_manager_->play_pause();
    sync_mpris_capabilities();
}

void BackendController::pause() {
    // Route through PlaybackSourceManager for source-aware behavior.
    // The pausing_ flag is still needed for internal audio engine state handling.
    if (is_playback_source_internal()) {
        pausing_ = true;
    }
    set_playing(false);
    set_buffering(false);
    playback_source_manager_->pause();
    sync_mpris_capabilities();
}

gboolean BackendController::sleep_timer_timeout(gpointer data) {
    auto* self = static_cast<BackendController*>(data);
    self->sleep_timer_id_ = 0;
    self->sleep_deadline_ = {};
    if (self->shutdown_complete_) return G_SOURCE_REMOVE;
    std::cout << "BackendController: Sleep timer fired, pausing playback" << std::endl;
    if (self->is_playing()) {
        self->pause();
    }
    return G_SOURCE_REMOVE;
}

void BackendController::set_sleep_timer(int seconds) {
    if (seconds <= 0) {
        cancel_sleep_timer();
        return;
    }
    if (sleep_timer_id_ != 0) {
        g_source_remove(sleep_timer_id_);
        sleep_timer_id_ = 0;
    }
    sleep_deadline_ = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    sleep_timer_id_ = g_timeout_add_seconds(static_cast<guint>(seconds),
                                            &BackendController::sleep_timer_timeout, this);
    std::cout << "BackendController: Sleep timer set for " << seconds << "s" << std::endl;
}

void BackendController::cancel_sleep_timer() {
    if (sleep_timer_id_ != 0) {
        g_source_remove(sleep_timer_id_);
        sleep_timer_id_ = 0;
    }
    sleep_deadline_ = {};
}

int BackendController::sleep_timer_remaining() const {
    if (sleep_timer_id_ == 0) return 0;
    const auto now = std::chrono::steady_clock::now();
    if (now >= sleep_deadline_) return 0;
    const auto remaining = std::chrono::duration_cast<std::chrono::seconds>(sleep_deadline_ - now).count();
    return remaining > 0 ? static_cast<int>(remaining) : 0;
}

IPlayerService::Diagnostics BackendController::get_diagnostics() const {
    IPlayerService::Diagnostics d;
    if (audio_engine_) {
        d.source_sample_rate = audio_engine_->get_source_sample_rate();
        d.source_channels = audio_engine_->get_source_channels();
        d.source_format = audio_engine_->get_source_format();
        d.output_sample_rate = audio_engine_->get_output_sample_rate();
        d.output_channels = audio_engine_->get_output_channels();
        d.output_format = audio_engine_->get_output_format();
        d.bit_perfect_mode = audio_engine_->is_bit_perfect_mode();
        d.bit_perfect_verified = audio_engine_->is_bit_perfect_verified();
    }
    // Determine current source from the media source.
    if (current_media_source_.transport == MediaTransport::LocalFile) {
        d.source = current_media_source_.origin_label.empty()
                       ? "local"
                       : current_media_source_.origin_label;
    } else if (current_media_source_.transport == MediaTransport::CachedStream) {
        d.source = "ram";
    } else if (current_media_source_.transport == MediaTransport::HttpStream) {
        d.source = "cloud";
    } else {
        d.source = "unknown";
    }
    if (remote_ram_cache_) {
        auto stats = remote_ram_cache_->stats();
        d.ram_cache_bytes = stats.bytes_used;
        d.ram_cache_limit = stats.bytes_limit;
        d.ram_cache_chunks = stats.chunks_cached;
        d.ram_cache_hits = stats.hits;
        d.ram_cache_misses = stats.misses;
    }
    if (remote_disk_cache_) {
        d.disk_cache_bytes = remote_disk_cache_->get_cache_usage();
        d.disk_cache_limit = remote_disk_cache_->cache_limit();
    }
    return d;
}

void BackendController::set_bit_perfect_mode(bool enabled) {
    if (audio_engine_) audio_engine_->set_bit_perfect_mode(enabled);
    sync_mpris_capabilities();
}

bool BackendController::is_bit_perfect_mode() const {
    return audio_engine_ && audio_engine_->is_bit_perfect_mode();
}

void BackendController::stop() {
    cancel_sleep_timer();
    load_request_generation_.fetch_add(1);
    active_engine_request_ = 0;
    if (seek_debounce_timer_id_ != 0) {
        g_source_remove(seek_debounce_timer_id_);
        seek_debounce_timer_id_ = 0;
    }
    if (audio_error_retry_timer_id_ != 0) {
        g_source_remove(audio_error_retry_timer_id_);
        audio_error_retry_timer_id_ = 0;
    }
    audio_error_recovery_scheduled_.store(false);
    current_remote_track_id_.clear();
    current_media_source_ = MediaSource{};
    duration_ = 0.0;
    {
        std::lock_guard<std::mutex> lock(remote_artwork_mutex_);
        current_remote_artwork_sha256_.clear();
    }
    {
        std::lock_guard<std::mutex> lock(remote_cancel_mutex_);
        current_remote_cancel_.request_cancel();
        current_window_cancel_.request_cancel();
        current_window_cancel_ = CancellationToken();
        ++cache_window_generation_;
    }
    release_current_remote_pin();
    evict_current_remote_from_ram();
    if (remote_ram_cache_) remote_ram_cache_->set_priority_window({});
    if (audio_engine_) audio_engine_->clear_preloaded_next_track();
    // Route through PlaybackSourceManager for source-aware behavior.
    playback_source_manager_->stop();
    set_buffering(false);

    if (is_playback_source_internal()) {
        position_ = 0.0;
        current_track_ = Track{};
        set_playing(false);
        just_started_ = false;
        pausing_ = false;
        emit_track_changed(current_track_);
        emit_position_changed(0, 0);
        if (mpris_server_) {
            mpris_server_->update_stopped();
            mpris_server_->update_track(Track{});
        }
    }
    // For external source, MPRIS manager callbacks will handle state updates.
    sync_mpris_capabilities();
}

void BackendController::next_track() {
    if (!is_playback_source_internal()) {
        // External source: delegate to MPRIS player.
        playback_source_manager_->next();
        return;
    }

    // Internal source: use queue manager.
    auto next_idx = queue_manager_->next_index();
    if (!next_idx.has_value()) {
        // End of queue with repeat disabled.
        stop();
        return;
    }
    start_queue_index(*next_idx);
}

void BackendController::previous_track() {
    if (!is_playback_source_internal()) {
        // External source: delegate to MPRIS player.
        playback_source_manager_->previous();
        return;
    }

    // Internal source: 3-second Previous rule.
    if (position_ > 3.0) {
        // Restart current track if more than 3 seconds in.
        seek(0.0);
        return;
    }

    // Within the first 3 seconds, go to the most recent prior history entry
    // without reordering the queue (spec 3.6). Fall back to restarting the
    // current track when there is no prior history entry or it is no longer
    // in the queue.
    const std::string current_entry = queue_manager_->current_entry_id();
    std::string prev_entry_id;
    {
        std::lock_guard<std::mutex> lock(history_mutex_);
        for (auto it = history_stack_.rbegin();
             it != history_stack_.rend(); ++it) {
            if (it->entry_id == current_entry) continue;
            prev_entry_id = it->entry_id;
            break;
        }
    }
    if (!prev_entry_id.empty()) {
        const size_t prev_index = queue_manager_->index_of(prev_entry_id);
        if (prev_index < queue_manager_->entries().size()) {
            start_queue_index(prev_index);
            return;
        }
    }
    // No usable prior history entry: restart the current track.
    seek(0.0);
}

void BackendController::seek(double position_seconds) {
    const double max_position = duration_ > 0.0 ? duration_ : 0.0;
    // Check if the active source can seek; if not, clamp to current position
    // and emit the update without issuing a real seek.
    if (!playback_source_manager_->can_seek()) {
        position_ = std::clamp(position_seconds, 0.0, max_position);
        emit_position_changed(position_, duration_);
        if (mpris_server_) {
            mpris_server_->update_position(position_);
            mpris_server_->notify_seeked(position_);
        }
        return;
    }

    // Debounce: store the pending seek and schedule a timer.
    // 200ms debounce window (within the 150-250ms requirement).
    pending_seek_position_ = std::clamp(position_seconds, 0.0, max_position);

    // Mark a seek as in flight so periodic position callbacks do not
    // overwrite the optimistic scrub position before the debounce commits.
    seek_pending_ = true;

    // Increment generation so any in-flight seek responses are ignored.
    ++seek_generation_;

    // Immediately emit the position update for responsive UI scrubbing.
    position_ = pending_seek_position_;
    emit_position_changed(position_, duration_);
    if (mpris_server_) {
        mpris_server_->update_position(position_);
        mpris_server_->notify_seeked(position_);
    }

    // Schedule the actual seek commit.
    if (seek_debounce_timer_id_ != 0) {
        g_source_remove(seek_debounce_timer_id_);
    }
    seek_debounce_timer_id_ = g_timeout_add(200, &BackendController::seek_debounce_timeout, this);
}

void BackendController::set_volume(double volume) {
    volume_ = std::clamp(volume, 0.0, 1.0);
    playback_source_manager_->set_volume(volume_);
    if (storage_ && volume_ > 0.0) {
        // Do not persist mute as a permanent volume of zero; the next session
        // would otherwise start completely silent.
        std::lock_guard<std::mutex> lock(storage_mutex_);
        storage_->set_preference("player.volume", std::to_string(volume_));
    }
    if (mpris_server_) {
        mpris_server_->update_volume(volume_);
    }
}

double BackendController::get_volume() const {
    return volume_;
}

bool BackendController::is_playing() const {
    return playing_;
}

Track BackendController::get_current_track() const {
    return current_track_;
}

double BackendController::get_position() const {
    return position_;
}

double BackendController::get_duration() const {
    return duration_;
}

std::vector<AudioOutputDevice> BackendController::get_output_devices() const {
    if (!audio_engine_) return {};
    return audio_engine_->list_output_devices();
}

std::string BackendController::get_output_device() const {
    return output_device_;
}

bool BackendController::set_output_device(const std::string& sink_name) {
    if (sink_name == output_device_) return true;
    if (!sink_name.empty() && audio_engine_) {
        const auto devices = audio_engine_->list_output_devices();
        const bool found =
            std::any_of(devices.begin(), devices.end(),
                        [&sink_name](const AudioOutputDevice& device) {
                            return device.name == sink_name;
                        });
        if (!devices.empty() && !found) {
            std::cerr << "BackendController: unknown output device: "
                      << sink_name << std::endl;
            return false;
        }
    }

    output_device_ = sink_name;
    if (audio_engine_) {
        audio_engine_->set_output_device(sink_name);
    }
    if (storage_) {
        std::lock_guard<std::mutex> lock(storage_mutex_);
        storage_->set_preference("player.output_device", sink_name);
    }
    emit_output_device_changed(sink_name);
    return true;
}

bool BackendController::can_seek() const {
    if (!playback_source_manager_) return false;
    return playback_source_manager_->can_seek();
}

bool BackendController::is_buffering() const {
    return buffering_;
}


} // namespace lollypop
