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

void BackendController::setup_mpris_callbacks() {
    if (!mpris_manager_) return;

    // External player events must never overwrite the state exported for our
    // own internal AudioEngine. Otherwise the shell sees a stale "Paused"
    // status and its next PlayPause toggles us in the wrong direction.
    mpris_manager_->set_playback_state_changed_callback([this](bool playing) {
        if (is_playback_source_internal()) return;
        set_playing(playing);
    });

    mpris_manager_->set_position_changed_callback([this](double position, double duration) {
        if (is_playback_source_internal()) return;
        position_ = position;
        duration_ = duration;
        emit_position_changed(position_, duration_);
        if (mpris_server_) {
            mpris_server_->update_position(position_);
            mpris_server_->update_duration(duration_);
        }
    });

    mpris_manager_->set_active_player_changed_callback([this](const MprisPlayerInfo& info) {
        if (is_playback_source_internal()) return;
        set_playing(info.is_playing);
        if (mpris_server_) {
            mpris_server_->update_playback_status(info.is_playing);
        }
    });
}

void BackendController::track_idle_source(guint id) {
    if (id == 0) return;
    bool closed = false;
    {
        std::lock_guard<std::mutex> lock(idle_sources_mutex_);
        closed = idle_sources_closed_;
        if (!closed) idle_source_ids_.push_back(id);
    }
    if (closed && g_main_context_find_source_by_id(nullptr, id)) {
        g_source_remove(id);
    }
}

void BackendController::publish_idle_source(
    const std::shared_ptr<IdleSourceState>& state, guint id) {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->done) return;
    state->id = id;
    track_idle_source(id);
}

void BackendController::finish_idle_source(
    const std::shared_ptr<IdleSourceState>& state) {
    guint id = 0;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->done = true;
        id = state->id;
        state->id = 0;
    }
    if (id != 0) untrack_idle_source(id);
}

void BackendController::untrack_idle_source(guint id) {
    std::lock_guard<std::mutex> lock(idle_sources_mutex_);
    auto it = std::find(idle_source_ids_.begin(), idle_source_ids_.end(), id);
    if (it != idle_source_ids_.end()) idle_source_ids_.erase(it);
}

void BackendController::remove_tracked_idle_sources() {
    std::vector<guint> ids;
    {
        std::lock_guard<std::mutex> lock(idle_sources_mutex_);
        idle_sources_closed_ = true;
        ids.swap(idle_source_ids_);
    }
    for (guint id : ids) {
        if (g_main_context_find_source_by_id(nullptr, id)) g_source_remove(id);
    }
}

void BackendController::schedule_idle_library_changed() {
    struct Payload {
        BackendController* self;
        WorkerAliveToken alive;
        std::shared_ptr<IdleSourceState> state;
    };
    auto state = std::make_shared<IdleSourceState>();
    auto* payload = new Payload{this, workers_alive_, state};
    const guint id = g_idle_add_full(
        G_PRIORITY_DEFAULT_IDLE,
        [](gpointer data) -> gboolean {
            auto* p = static_cast<Payload*>(data);
            if (p->alive && p->alive->load() && p->self) {
                try { p->self->emit_library_changed(); } catch (...) {}
            }
            return G_SOURCE_REMOVE;
        },
        payload,
        [](gpointer data) {
            auto* p = static_cast<Payload*>(data);
            if (p->self) p->self->finish_idle_source(p->state);
            delete p;
        });
    publish_idle_source(state, id);
}

bool BackendController::spawn_background_worker(
    std::function<void(const WorkerAliveToken&)> work) {
    const auto alive = workers_alive_;
    if (!alive || !alive->load()) return false;

    std::lock_guard<std::mutex> lock(workers_mutex_);
    if (!alive->load()) return false;
    // Reap finished workers at runtime so the handle vector stays bounded.
    for (auto it = background_workers_.begin(); it != background_workers_.end(); ) {
        if (it->done->load(std::memory_order_acquire) && it->thread.joinable()) {
            it->thread.join();
            it = background_workers_.erase(it);
        } else {
            ++it;
        }
    }
    auto done = std::make_shared<std::atomic<bool>>(false);
    background_workers_.push_back({
        std::thread([alive, done, work = std::move(work)]() mutable {
            try {
                work(alive);
            } catch (const std::exception& e) {
                std::cerr << "BackendController: background worker threw: "
                          << e.what() << std::endl;
            } catch (...) {
                std::cerr << "BackendController: background worker threw unknown exception"
                          << std::endl;
            }
            done->store(true, std::memory_order_release);
        }),
        done
    });
    return true;
}

void BackendController::join_background_workers() {
    std::vector<BackgroundWorker> workers;
    {
        std::lock_guard<std::mutex> lock(workers_mutex_);
        workers.swap(background_workers_);
    }
    for (auto& worker : workers) {
        if (worker.thread.joinable()) worker.thread.join();
    }
}

std::vector<KdeDeviceInfo> BackendController::get_kde_devices() const {
    if (!kdeconnect_manager_) return {};
    return kdeconnect_manager_->devices();
}

bool BackendController::kde_ping_device(const std::string& device_id) {
    if (!kdeconnect_manager_) return false;
    return kdeconnect_manager_->ping_device(device_id);
}

bool BackendController::kde_ring_device(const std::string& device_id) {
    if (!kdeconnect_manager_) return false;
    return kdeconnect_manager_->ring_device(device_id);
}

bool BackendController::kde_send_media_action(const std::string& device_id,
                                              const std::string& action) {
    if (!kdeconnect_manager_) return false;
    return kdeconnect_manager_->send_media_action(device_id, action);
}

bool BackendController::kde_seek_media(const std::string& device_id,
                                       int position_ms) {
    if (!kdeconnect_manager_) return false;
    return kdeconnect_manager_->seek_media(device_id, position_ms);
}

bool BackendController::kde_set_media_volume(const std::string& device_id,
                                             int percent) {
    if (!kdeconnect_manager_) return false;
    return kdeconnect_manager_->set_media_volume(device_id, percent);
}

bool BackendController::kde_set_media_player(const std::string& device_id,
                                             const std::string& player) {
    if (!kdeconnect_manager_) return false;
    return kdeconnect_manager_->set_media_player(device_id, player);
}

void BackendController::sync_mpris_capabilities() {
    if (!mpris_server_) return;

    const bool has_track = !current_track_.id.empty();
    const bool has_queue = !queue_manager_->entries().empty();
    const bool can_play = has_track || has_queue;
    const bool can_go_next =
        has_queue && (queue_manager_->shuffle() ||
                      queue_manager_->repeat_mode() != RepeatMode::None ||
                      queue_manager_->current_index() + 1 < queue_manager_->entries().size());
    const bool can_go_previous =
        has_queue && (queue_manager_->shuffle() ||
                      queue_manager_->repeat_mode() != RepeatMode::None ||
                      queue_manager_->current_index() > 0);
    const bool can_control = has_track || has_queue;  // Can control if there's something to play
    mpris_server_->update_capabilities(can_go_next, can_go_previous, can_play,
                                       has_track, has_track && duration_ > 0,
                                       can_control);
}

void BackendController::setup_cava_callbacks() {
    cava_visualizer_->set_points_callback([this](const std::vector<float>& points) {
        emit_visualization_changed(points);
    });
}

void BackendController::setup_mpris_server_callbacks() {
    // Remote MPRIS client (media keys, sound menu) wants to play/pause.
    mpris_server_->set_playback_state_changed_callback([this](bool playing) {
        if (!playing) {
            pause();
            return;
        }

        if (!is_playback_source_internal()) {
            set_playing(true);
            playback_source_manager_->play();
            return;
        }

        if (playing_) {
            // Keep the engine aligned with the authoritative state without
            // treating this as a toggle.
            pausing_ = false;
            set_playing(true);
            playback_source_manager_->play();
            return;
        }

        if (current_track_.id.empty()) {
            if (!queue_manager_->entries().empty()) {
                start_queue_index(queue_manager_->current_index());
            }
            return;
        }
        if (audio_engine_->get_state() == AudioEngine::PlaybackState::Stopped ||
            audio_engine_->get_state() == AudioEngine::PlaybackState::Error) {
            start_queue_index(queue_manager_->current_index());
            return;
        }
        pausing_ = false;
        set_playing(true);
        playback_source_manager_->play();
    });
    mpris_server_->set_play_pause_callback([this] { toggle_play_pause(); });
    mpris_server_->set_volume_changed_callback([this](double volume) {
        set_volume(volume);
    });

    // MPRIS Seek is a relative offset in seconds.
    mpris_server_->set_seek_callback([this](double offset_seconds) {
        seek(position_ + offset_seconds);
    });

    // Remote client requests SetPosition (track_id + absolute position)
    mpris_server_->set_set_position_callback(
        [this](const std::string& /*track_id*/, double position_seconds) {
            seek(position_seconds);
        });

    mpris_server_->set_next_callback([this] { next_track(); });
    mpris_server_->set_previous_callback([this] { previous_track(); });
    mpris_server_->set_stop_callback([this] { stop(); });
    mpris_server_->set_open_uri_callback(
        [this](const std::string& uri) { open_uri(uri); });

    // Remote client requests loop/shuffle change
    mpris_server_->set_loop_state_changed_callback([this](int loop_state) {
        if (loop_state == 1) {
            set_repeat(true);
        } else if (loop_state == 2) {
            set_repeat_one(true);
        } else {
            set_repeat(false);
            set_repeat_one(false);
        }
    });
    mpris_server_->set_shuffle_changed_callback([this](bool shuffle) {
        set_shuffle(shuffle);
    });
}

void BackendController::emit_track_changed(const Track& track) {
    for (auto& cb : track_changed_callbacks_) {
        if (cb) cb(track);
    }
}

void BackendController::emit_position_changed(double position, double duration) {
    for (auto& cb : position_changed_callbacks_) {
        if (cb) cb(position, duration);
    }
}

void BackendController::emit_playback_state_changed(bool playing) {
    for (auto& cb : playback_state_changed_callbacks_) {
        if (cb) cb(playing);
    }
}

void BackendController::emit_queue_changed() {
    std::vector<std::string> queue_ids;
    queue_ids.reserve(queue_manager_->entries().size());
    for (const auto& e : queue_manager_->entries()) queue_ids.push_back(e.track_id);
    for (auto& cb : queue_changed_callbacks_) {
        if (cb) cb(queue_ids);
    }
}

void BackendController::emit_kde_devices_changed(
    const std::vector<KdeDeviceInfo>& devices) {
    for (auto& cb : kde_devices_changed_callbacks_) {
        if (cb) cb(devices);
    }
}

void BackendController::emit_output_device_changed(const std::string& sink_name) {
    for (auto& cb : output_device_changed_callbacks_) {
        if (cb) cb(sink_name);
    }
}

void BackendController::emit_visualization_changed(const std::vector<float>& points) {
    for (auto& cb : visualization_callbacks_) {
        if (cb) cb(points);
    }
}

void BackendController::emit_library_changed() {
    invalidate_read_caches();
    std::vector<std::function<void()>> callbacks;
    {
        std::lock_guard<std::mutex> lock(library_changed_mutex_);
        callbacks = library_changed_callbacks_;
    }
    for (auto& cb : callbacks) {
        if (cb) cb();
    }
}

void BackendController::emit_shuffle_changed(bool enabled) {
    for (auto& cb : shuffle_changed_callbacks_) {
        if (cb) cb(enabled);
    }
}

void BackendController::emit_repeat_changed(bool enabled) {
    for (auto& cb : repeat_changed_callbacks_) {
        if (cb) cb(enabled);
    }
}

void BackendController::emit_repeat_one_changed(bool enabled) {
    for (auto& cb : repeat_one_changed_callbacks_) {
        if (cb) cb(enabled);
    }
}


} // namespace lollypop
