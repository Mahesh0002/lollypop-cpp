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

void BackendController::load_remote_settings() {
    RemoteLibrarySettings settings;
    auto pref = [this](const char* key) {
        return storage_ ? storage_->get_preference(key) : std::nullopt;
    };
    if (auto v = pref("remote.enabled")) settings.enabled = (*v == "1");
    if (auto v = pref("remote.repository"); v && !v->empty()) settings.repository = *v;
    if (auto v = pref("remote.backend"))
        settings.backend = (*v == "dataset") ? RepositoryBackend::Dataset : RepositoryBackend::Bucket;
    if (auto v = pref("remote.bucket.endpoint"); v && !v->empty()) settings.bucket.endpoint = *v;
    if (auto v = pref("remote.bucket.name"); v && !v->empty()) settings.bucket.bucket = *v;
    if (auto v = pref("remote.bucket.region")) settings.bucket.region = *v;
    if (auto v = pref("remote.bucket.key_prefix")) settings.bucket.key_prefix = *v;
    if (auto v = pref("remote.mode")) settings.mode = parse_source_preference(*v);
    if (auto v = pref("remote.cache.limit_bytes")) {
        try { settings.cache_limit_bytes = std::stoull(*v); } catch (...) {}
    }
    if (auto v = pref("remote.auth.file_fallback")) settings.file_fallback_consent = (*v == "1");
    if (auto v = pref("remote.catalogue.revision_pin")) settings.catalogue_revision_pin = *v;
    remote_mode_ = settings.mode;
    if (auto v = pref("remote.audio_source.enabled")) audio_source_enabled_ = (*v == "1");

    const char* data_dir = g_get_user_data_dir();
    const char* config_dir = g_get_user_config_dir();
    std::filesystem::path data_root = std::string(data_dir ? data_dir : g_get_home_dir()) +
                                      "/lollypop-cpp/remote";
    std::filesystem::path config_root = std::string(config_dir ? config_dir : g_get_home_dir()) +
                                        "/lollypop-cpp";
    remote_service_ = std::make_unique<RemoteLibraryService>(storage_.get(), data_root, config_root);
    if (!remote_service_->initialize(settings)) {
        std::cerr << "BackendController: remote subsystem failed to initialize; local playback unaffected" << std::endl;
        remote_service_.reset();
    } else {
        // Deliver asynchronously-warmed artwork back to the currently playing
        // track without blocking the worker that fetched it.
        remote_service_->set_artwork_ready_callback(
            [this](std::string artwork_sha256, std::string cached_path) {
                if (shutdown_complete_) return;
                std::string path_copy;
                {
                    std::lock_guard<std::mutex> lock(remote_artwork_mutex_);
                    if (remote_artwork_cache_.size() > 256 &&
                        !remote_artwork_cache_.count(artwork_sha256)) {
                        remote_artwork_cache_.clear();
                    }
                    remote_artwork_cache_[artwork_sha256] =
                        std::move(cached_path);
                    path_copy = remote_artwork_cache_[artwork_sha256];
                }
                // Marshals to the GTK main thread; never blocks the worker.
                struct ArtworkIdlePayload {
                    BackendController* self;
                    WorkerAliveToken alive;
                    std::shared_ptr<IdleSourceState> state;
                    std::string sha;
                    std::string path;
                };
                auto state = std::make_shared<IdleSourceState>();
                auto* payload = new ArtworkIdlePayload{
                    this, workers_alive_, state, std::move(artwork_sha256),
                    std::move(path_copy)};
                const guint source_id = g_idle_add_full(G_PRIORITY_DEFAULT_IDLE,
                    +[](gpointer data) -> gboolean {
                        auto* p = static_cast<ArtworkIdlePayload*>(data);
                        if (p->self && p->alive && p->alive->load() &&
                            !p->self->shutdown_complete_) {
                            // Notify listeners (search/browse rows) that
                            // artwork is ready, on the main thread.
                            p->self->artwork_ready.emit(p->sha, p->path);
                            // Only refresh the playing track when this cover
                            // belongs to it; unrelated prefetches must not
                            // re-emit track_changed.
                            if (!p->path.empty()) {
                                Track updated;
                                bool have_artwork = false;
                                {
                                    std::lock_guard<std::mutex> lock(
                                        p->self->remote_artwork_mutex_);
                                    if (!p->self->current_remote_artwork_sha256_
                                             .empty() &&
                                        p->sha == p->self->current_remote_artwork_sha256_) {
                                        auto it =
                                            p->self->remote_artwork_cache_.find(p->sha);
                                        if (it != p->self->remote_artwork_cache_.end() &&
                                            !it->second.empty()) {
                                            updated = p->self->current_track_;
                                            updated.artwork_path = it->second;
                                            p->self->current_track_ = updated;
                                            have_artwork = true;
                                        }
                                    }
                                }
                                if (have_artwork)
                                    p->self->emit_track_changed(updated);
                            }
                        }
                        return G_SOURCE_REMOVE;
                    },
                    payload,
                    +[](gpointer data) {
                        auto* p = static_cast<ArtworkIdlePayload*>(data);
                        if (p->self) p->self->finish_idle_source(p->state);
                        delete p;
                    });
                // The artwork callback runs on a prefetcher worker, so the idle
                // can fire before g_idle_add_full() returns. The shared state
                // stays alive for both threads even if payload is freed first.
                publish_idle_source(state, source_id);
            });
    }
}

BackendController::RemoteQueueMeta& BackendController::remote_meta_for(
    const std::string& remote_track_id) {
    auto& meta = remote_meta_[remote_track_id];
    if (meta.remote_track_id.empty()) meta.remote_track_id = remote_track_id;
    return meta;
}

void BackendController::remember_remote_meta(const RemoteTrackInfo& info,
                                             SourcePreference preference) {
    auto& meta = remote_meta_for(info.id);
    meta.remote_track_id = info.id;
    meta.sha256 = info.file_sha256;
    meta.preference = preference;
    meta.title = info.title;
    meta.artist = info.artist;
}

void BackendController::release_current_remote_pin() {
    if (current_pinned_sha256_.empty()) return;
    if (remote_service_ && remote_service_->cache()) {
        remote_service_->cache()->unpin(current_pinned_sha256_, "playback", "controller");
    }
    current_pinned_sha256_.clear();
}

void BackendController::on_audio_load_state(uint64_t request_id, LoadState state,
                                            const std::string& error) {
    if (request_id == 0 || request_id != active_engine_request_) return;
    switch (state) {
        case LoadState::Ready:
            if (audio_engine_) {
                audio_engine_->set_volume(volume_);
                audio_engine_->play();
            }
            break;
        case LoadState::Playing:
            if (!stats_recorded_for_request_ && !current_track_.id.empty()) {
                stats_recorded_for_request_ = true;
                update_play_statistics();
            }
            if (!history_recorded_for_request_) {
                const std::string entry_id = queue_manager_->current_entry_id();
                if (!entry_id.empty()) {
                    history_recorded_for_request_ = true;
                    if (!current_remote_track_id_.empty()) {
                        record_history_entry("remote:" + current_remote_track_id_,
                                             entry_id, "cloud");
                    } else if (!current_track_.id.empty()) {
                        record_history_entry(current_track_.id, entry_id,
                                             "local");
                    }
                }
            }
            if (stats_recorded_for_request_ || history_recorded_for_request_) {
                auto* payload = new std::pair<BackendController*, WorkerAliveToken>(this, workers_alive_);
                g_idle_add_full(G_PRIORITY_DEFAULT_IDLE,
                    [](gpointer data) -> gboolean {
                        auto* p = static_cast<std::pair<BackendController*, WorkerAliveToken>*>(data);
                        if (p->second && p->second->load() && p->first) {
                            p->first->schedule_idle_library_changed();
                        }
                        return G_SOURCE_REMOVE;
                    },
                    payload,
                    [](gpointer data) { delete static_cast<std::pair<BackendController*, WorkerAliveToken>*>(data); });
            }
            consecutive_error_skips_ = 0;
            if (visualizer_engine_ && audio_engine_) {
                visualizer_engine_->set_sample_rate(audio_engine_->get_viz_sample_rate());
            }
            set_playing(true);
            break;
        case LoadState::Failed: {
            set_buffering(false);
            if (!current_remote_track_id_.empty()) {
                auto& meta = remote_meta_for(current_remote_track_id_);
                meta.availability = "unavailable";
                Event event;
                event.type = "remote_availability";
                event.payload = RemoteAvailability{current_remote_track_id_, false};
                EventBus::instance().publish_fifo(event);
            }
            EventBus::instance().publish_fifo(
                Event{"error", EventClass::Fifo, ErrorEvent{error}});
            set_playing(false);
            break;
        }
        case LoadState::Cancelled:
            break;
        default:
            break;
    }
}

RemoteStartResult BackendController::start_remote_queue_entry(const std::string& remote_track_id,
                                                              uint64_t generation) {
    if (remote_track_id.empty() || !remote_service_) {
        return RemoteStartResult::Failed;
    }
    if (generation != load_request_generation_.load()) {
        return RemoteStartResult::Failed;
    }

    stats_recorded_for_request_ = false;
    history_recorded_for_request_ = false;

    current_remote_track_id_ = remote_track_id;
    release_current_remote_pin();
    // Never leak previous track metadata into a newly started remote track.
    current_track_ = Track{};
    duration_ = 0.0;

    auto* catalogue = remote_service_->catalogue();
    auto* resolver = remote_service_->resolver();
    auto& meta = remote_meta_for(remote_track_id);
    meta.preference = remote_mode_;
    meta.availability = "resolving";

    std::string effective_id = remote_track_id;
    std::optional<RemoteTrackInfo> info;
    if (catalogue) {
        info = catalogue->get_track(effective_id);
        if (!info && !meta.sha256.empty()) {
            auto matches = catalogue->find_tracks_by_sha256(meta.sha256);
            if (matches.size() == 1) {
                effective_id = matches[0].id;
                info = matches[0];
                meta.remote_track_id = effective_id;
            }
        }
    }
    if (info) remember_remote_meta(*info, remote_mode_);
    {
        std::lock_guard<std::mutex> lock(remote_artwork_mutex_);
        current_remote_artwork_sha256_ = info ? info->artwork_sha256 : std::string{};
    }

    ResolveRequest request;
    request.remote_track_id = effective_id;
    request.preference = remote_mode_;
    request.request_generation = generation;
    if (storage_) {
        std::optional<StorageManager::TrackAssociation> assoc;
        {
            std::lock_guard<std::mutex> lock(storage_mutex_);
            assoc = storage_->get_association_for_remote(effective_id);
        }
        if (assoc) {
            request.local_track_id = assoc->local_track_id;
            meta.local_track_id = assoc->local_track_id;
            std::lock_guard<std::mutex> lock(storage_mutex_);
            Track local = storage_->get_track(assoc->local_track_id);
            if (!local.id.empty()) request.local_file_path = local.file_path;
        }
    }

    auto resolved = resolver ? resolver->resolve_metadata(request)
                             : Result<ResolveResult>::fail(RemoteErrorCode::Internal, "no resolver");
    if (!resolved) {
        meta.availability = "unavailable";
        Event event;
        event.type = "remote_availability";
        event.payload = RemoteAvailability{remote_track_id, false};
        EventBus::instance().publish_fifo(event);
        if (info && remote_service_) {
            if (auto dto = remote_service_->remote_track_to_track(*info)) current_track_ = *dto;
        } else {
            current_track_ = Track{};
        }
        if (current_track_.id.empty()) current_track_.id = "remote:" + effective_id;
        current_remote_track_id_ = effective_id;
        duration_ = current_track_.duration;
        set_buffering(false);
        return RemoteStartResult::Failed;
    }

    ResolveResult result = resolved.value.value();
    current_remote_track_id_ = effective_id;
    current_media_source_ = result.source;
    meta.remote_track_id = effective_id;
    meta.sha256 = result.content_sha256;
    meta.availability = "available";
    meta.title = result.display_title;
    meta.artist = result.display_artist;
    if (info && remote_service_) {
        if (auto dto = remote_service_->remote_track_to_track(*info)) current_track_ = *dto;
    }
    if (current_track_.title.empty()) current_track_.title = result.display_title;
    if (current_track_.artist.empty()) current_track_.artist = result.display_artist;
    if (current_track_.album.empty()) current_track_.album = result.display_album;
    if (result.duration_seconds > 0)
        current_track_.duration = static_cast<int>(result.duration_seconds);
    if (info && remote_service_ && !info->artwork_sha256.empty()) {
        CancellationToken cancel;
        current_track_.artwork_path =
            remote_service_->prefetch_artwork(*info, cancel);
    }
    if (result.origin == MediaOrigin::Local) current_track_.file_path = request.local_file_path;
    if (result.origin == MediaOrigin::RemoteCache) current_track_.file_path = result.source.uri;
    if (result.origin == MediaOrigin::Remote) current_track_.file_path.clear();
    if (result.origin == MediaOrigin::Local) {
        if (!request.local_track_id.empty()) current_track_.id = request.local_track_id;
    } else {
        current_track_.id = "remote:" + effective_id;
    }
    duration_ = current_track_.duration > 0 ? current_track_.duration : result.duration_seconds;

    if (result.origin != MediaOrigin::Remote) {
        if (result.origin == MediaOrigin::RemoteCache && remote_service_->cache() &&
            !result.content_sha256.empty()) {
            remote_service_->cache()->pin(result.content_sha256, "playback", "controller");
            current_pinned_sha256_ = result.content_sha256;
        }
        LoadOptions options;
        options.load_generation = generation;
        options.expected_duration = duration_ > 0 ? std::optional<double>(duration_) : std::nullopt;
        active_engine_request_ = audio_engine_->load_source(result.source, options);
        set_buffering(active_engine_request_ != 0);
        return RemoteStartResult::Started;
    }

    // Remote track: async stream URL resolution. Return DeferredRemote.
    CancellationToken token;
    {
        std::lock_guard<std::mutex> lock(remote_cancel_mutex_);
        token = current_remote_cancel_;
    }
    set_buffering(true);
    Event load_event;
    load_event.type = "remote_load";
    load_event.payload = RemoteLoadState{generation, static_cast<int>(LoadState::Resolving), {}};
    EventBus::instance().publish_fifo(load_event);

    // Transfer ownership of result to main thread via payload (no shared mutable state).
    struct ResolvePayload {
        std::shared_ptr<std::atomic<bool>> alive;
        BackendController* self;
        uint64_t generation;
        ResolveRequest request;
        Result<ResolveResult> result;
        std::shared_ptr<IdleSourceState> state;
    };
    auto payload = new ResolvePayload{
        workers_alive_, this, generation, request,
        Result<ResolveResult>::fail(RemoteErrorCode::Internal, "pending"),
        std::make_shared<IdleSourceState>()
    };

    if (!spawn_background_worker([this, token, payload, generation](const WorkerAliveToken& alive) {
        if (!alive->load() || generation != load_request_generation_.load()) {
            delete payload;
            return;
        }
        auto* resolver_ptr = remote_service_ ? remote_service_->resolver() : nullptr;
        payload->result = resolver_ptr ? resolver_ptr->resolve_full(payload->request, token)
                                       : Result<ResolveResult>::fail(
                                             RemoteErrorCode::RepositoryUnavailable,
                                             "resolver unavailable");
        if (generation != load_request_generation_.load() || !alive->load()) {
            delete payload;
            return;
        }

        const guint id = g_idle_add_full(G_PRIORITY_DEFAULT,
            [](gpointer data) -> gboolean {
                auto* p = static_cast<ResolvePayload*>(data);
                if (p->alive && *p->alive && p->self && !p->self->shutdown_complete_) {
                    p->self->apply_remote_resolved(p->generation, std::move(p->result));
                }
                return G_SOURCE_REMOVE;
            }, payload,
            +[](gpointer data) {
                auto* p = static_cast<ResolvePayload*>(data);
                if (p->self) p->self->finish_idle_source(p->state);
                delete p;
            });
        if (payload->self) payload->self->publish_idle_source(payload->state, id);
    })) {
        delete payload;
        return RemoteStartResult::Failed;
    }

    return RemoteStartResult::DeferredRemote;
}

void BackendController::apply_remote_resolved(uint64_t generation,
                                              Result<ResolveResult> result) {
    if (shutdown_complete_ || generation != load_request_generation_.load()) return;
    if (!result) {
        set_buffering(false);
        auto& meta = remote_meta_for(current_remote_track_id_);
        meta.availability = "unavailable";
        Event avail;
        avail.type = "remote_availability";
        avail.payload = RemoteAvailability{current_remote_track_id_, false};
        EventBus::instance().publish_fifo(avail);
        EventBus::instance().publish_fifo(
            Event{"error", EventClass::Fifo, ErrorEvent{result.error.message}});
        set_playing(false);
        emit_track_changed(current_track_);
        return;
    }
    ResolveResult resolved = result.value.value();
    // Guard against a stale async completion overwriting a newer track.
    if (current_remote_track_id_.empty() ||
        resolved.remote_track_id != current_remote_track_id_) {
        return;
    }
    // For cloud remote tracks, wrap in a cached-stream source so the audio
    // engine reads through the RAM/disk cache (appsrc) instead of direct HTTP.
    if (resolved.origin == MediaOrigin::Remote &&
        resolved.source.transport == MediaTransport::HttpStream &&
        !resolved.source.uri.empty() && !resolved.content_sha256.empty()) {
        resolved.source.transport = MediaTransport::CachedStream;
        resolved.source.content_id = resolved.content_sha256;
        // total_size unknown (0): CachedCloudSource streams until EOF.
        resolved.source.total_size = 0;
    }
    current_media_source_ = resolved.source;
    // Local playback resolved through the remote resolver is an ordinary local
    // track; leaving current_remote_track_id_ set disables error recovery and
    // mislabels listening history as cloud.
    current_remote_track_id_ = resolved.origin == MediaOrigin::Local
                                   ? std::string{}
                                   : resolved.remote_track_id;
    auto& meta = remote_meta_for(resolved.remote_track_id);
    meta.availability = "available";
    LoadOptions options;
    options.load_generation = generation;
    options.expected_duration =
        duration_ > 0 ? std::optional<double>(duration_) : std::nullopt;
    active_engine_request_ = audio_engine_->load_source(resolved.source, options);
    if (active_engine_request_ == 0) {
        set_buffering(false);
        meta.availability = "unavailable";
        set_playing(false);
        return;
    }
    set_buffering(true);
}

void BackendController::play_remote_track(const std::string& remote_track_id) {
    if (remote_track_id.empty()) return;
    if (remote_service_ && remote_service_->catalogue()) {
        if (auto info = remote_service_->catalogue()->get_track(remote_track_id))
            remember_remote_meta(*info, remote_mode_);
    }
    play_tracks({"remote:" + remote_track_id}, 0);
}

bool BackendController::enqueue_remote_track(const std::string& remote_track_id, bool next) {
    if (remote_track_id.empty()) return false;
    if (remote_service_ && remote_service_->catalogue()) {
        if (auto info = remote_service_->catalogue()->get_track(remote_track_id))
            remember_remote_meta(*info, remote_mode_);
    }
    remote_meta_for(remote_track_id);
    if (queue_manager_->enqueue("remote:" + remote_track_id, next).empty()) return false;
    user_started_playback_ = true;
    persist_queue();
    emit_queue_changed();
    refresh_remote_cache_window();
    return true;
}

bool BackendController::insert_remote_into_queue(const std::string& remote_track_id,
                                                 size_t index) {
    if (remote_track_id.empty()) return false;
    if (remote_service_ && remote_service_->catalogue()) {
        if (auto info = remote_service_->catalogue()->get_track(remote_track_id))
            remember_remote_meta(*info, remote_mode_);
    }
    remote_meta_for(remote_track_id);
    if (!queue_manager_->insert("remote:" + remote_track_id, index)) return false;
    user_started_playback_ = true;
    persist_queue();
    emit_queue_changed();
    refresh_remote_cache_window();
    return true;
}

void BackendController::set_remote_source_preference(SourcePreference preference) {
    remote_mode_ = preference;
    if (storage_) {
        std::lock_guard<std::mutex> lock(storage_mutex_);
        storage_->set_preference("remote.mode", source_preference_name(preference));
    }
}

void BackendController::refresh_remote_catalogue() {
    if (!remote_service_ || !remote_service_->enabled()) return;
    // Catalogue refresh must not be cancelled by playback starting a new track.
    CancellationToken token;
    auto* service = remote_service_.get();
    spawn_background_worker([this, service, token](const WorkerAliveToken& alive) {
        if (!alive->load()) return;
        auto result = service->refresh_catalogue(token);
        Event event;
        event.type = "remote_catalogue";
        if (result) {
            event.payload = RemoteCatalogueState{result.value.value()->revision(), true, {}};
        } else {
            std::cerr << "BackendController: remote catalogue refresh failed: "
                      << result.error.message << std::endl;
            event.payload = RemoteCatalogueState{{}, false, result.error.message};
        }
        EventBus::instance().publish_fifo(event);
    });
}

void BackendController::evict_remote_from_ram(const std::string& remote_track_id) {
    if (!remote_ram_cache_ || remote_track_id.empty()) return;
    std::string sha;
    if (remote_track_id == current_remote_track_id_) {
        sha = current_media_source_.content_id;
    }
    if (sha.empty()) {
        auto it = remote_meta_.find(remote_track_id);
        if (it != remote_meta_.end()) sha = it->second.sha256;
    }
    if (!sha.empty()) remote_ram_cache_->evict_content(sha);
}

void BackendController::evict_current_remote_from_ram() {
    evict_remote_from_ram(current_remote_track_id_);
}

void BackendController::refresh_remote_cache_window() {
    if (!queue_manager_ || !remote_service_ || !remote_service_->enabled() ||
        !remote_ram_cache_ || !remote_disk_cache_ || !remote_transport_) {
        return;
    }
    auto* resolver = remote_service_->resolver();
    if (!resolver) return;

    // Cancel the previous window job and claim a new generation atomically.
    CancellationToken token;
    uint64_t window_gen = 0;
    {
        std::lock_guard<std::mutex> lock(remote_cancel_mutex_);
        current_window_cancel_.request_cancel();
        current_window_cancel_ = CancellationToken();
        token = current_window_cancel_;
        window_gen = ++cache_window_generation_;
    }

    const auto indices = queue_manager_->peek_upcoming_indices(3);
    if (indices.empty()) {
        remote_ram_cache_->set_priority_window({});
        return;
    }

    struct WindowEntry {
        std::string remote_track_id;
    };
    std::vector<WindowEntry> entries;
    for (size_t idx : indices) {
        const std::string track_id = queue_manager_->track_id_at(idx);
        if (track_id.rfind("remote:", 0) != 0) continue;
        entries.push_back({track_id.substr(7)});
    }
    if (entries.empty()) {
        remote_ram_cache_->set_priority_window({});
        return;
    }

    auto* ram_cache = remote_ram_cache_.get();
    auto* disk_cache = remote_disk_cache_.get();
    auto* transport = remote_transport_.get();
    const SourcePreference preference = remote_mode_;
    const size_t chunk_size = RemoteMediaRamCache::kDefaultChunkSize;

    spawn_background_worker([this, resolver, ram_cache, disk_cache, transport,
                             entries, preference, token, window_gen,
                             chunk_size](const WorkerAliveToken& alive) {
        struct ResolvedSong {
            std::string sha256;
            std::string url;
        };
        std::vector<ResolvedSong> songs;
        songs.reserve(entries.size());
        for (const auto& entry : entries) {
            if (!alive->load() || token.cancelled() ||
                window_gen != cache_window_generation_.load()) {
                return;
            }
            ResolveRequest request;
            request.remote_track_id = entry.remote_track_id;
            request.preference = preference;
            request.request_generation = window_gen;
            if (this->storage_) {
                std::optional<StorageManager::TrackAssociation> assoc;
                {
                    std::lock_guard<std::mutex> slock(this->storage_mutex_);
                    assoc = this->storage_->get_association_for_remote(
                        entry.remote_track_id);
                }
                if (assoc) {
                    request.local_track_id = assoc->local_track_id;
                    std::lock_guard<std::mutex> slock(this->storage_mutex_);
                    Track local = this->storage_->get_track(assoc->local_track_id);
                    if (!local.id.empty()) request.local_file_path = local.file_path;
                }
            }
            auto meta = resolver->resolve_metadata(request);
            if (!meta || token.cancelled()) continue;
            auto stream = resolver->resolve_stream_url(
                std::move(meta.value.value()), token);
            if (!stream || token.cancelled()) continue;
            const auto& final_result = stream.value.value();
            if (final_result.origin != MediaOrigin::Remote ||
                final_result.source.transport != MediaTransport::HttpStream ||
                final_result.source.uri.empty() ||
                final_result.content_sha256.empty()) {
                continue;
            }
            songs.push_back({final_result.content_sha256,
                             final_result.source.uri});
        }
        if (!alive->load() || token.cancelled() ||
            window_gen != cache_window_generation_.load()) {
            return;
        }

        // Apply the priority window (current > next > next-next). This evicts
        // the previous song and any chunks outside the window immediately.
        // Guard generation + application with the same mutex used to bump the
        // generation so a newer track switch cannot be overwritten by a stale
        // window job.
        std::vector<std::string> ordered_ids;
        ordered_ids.reserve(songs.size());
        for (const auto& s : songs) ordered_ids.push_back(s.sha256);
        {
            std::lock_guard<std::mutex> lock(remote_cancel_mutex_);
            if (!alive->load() || token.cancelled() ||
                window_gen != cache_window_generation_.load()) {
                return;
            }
            ram_cache->set_priority_window(ordered_ids);
        }

        // Prefetch full songs in priority order, chunk by chunk. Each read_at
        // promotes chunks from disk/cloud into the bounded RAM cache.
        for (const auto& s : songs) {
            // Window worker drives reads itself; no separate prefetch thread.
            CachedCloudSource source(s.sha256, s.url, /*total_size=*/0,
                                     chunk_size, ram_cache, disk_cache,
                                     transport, /*start_prefetch_worker=*/false);
            std::vector<uint8_t> chunk;
            for (uint64_t offset = 0;; offset += chunk_size) {
                if (!alive->load() || token.cancelled() ||
                    window_gen != cache_window_generation_.load()) {
                    return;
                }
                auto res = source.read_at(offset, chunk_size, chunk);
                if (res.bytes_read == 0 || res.eof) break;
            }
        }
    });
}

void BackendController::set_playback_source_internal() {
    playback_source_manager_->set_source(PlaybackSource::Internal);
}

void BackendController::set_playback_source_external() {
    playback_source_manager_->set_source(PlaybackSource::External);
}

bool BackendController::is_playback_source_internal() const {
    return playback_source_manager_->source() == PlaybackSource::Internal;
}


} // namespace lollypop
