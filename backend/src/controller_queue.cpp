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

void BackendController::restore_saved_queue() {
    // CTL-5: never clobber a queue/playback the user already started while
    // deferred initialization was pending.
    if (user_started_playback_ || !queue_manager_->entries().empty() ||
        playing_ || !current_track_.id.empty()) {
        return;
    }
    // [NEW] Queue v2 restore (spec 6.5). Falls through to the legacy v1
    // path below when no valid v2 document exists.
    {
        std::optional<std::string> saved_v2;
        {
            std::lock_guard<std::mutex> lock(storage_mutex_);
            if (storage_) saved_v2 = storage_->get_preference("player.queue.v2");
        }
        if (saved_v2) {
            try {
                json doc = json::parse(*saved_v2);
                if (doc.value("version", 0) == 2 && doc.contains("entries") &&
                    doc["entries"].is_array() && !doc["entries"].empty()) {
                    std::vector<QueueEntry> queue_entries;
                    std::vector<RemoteQueueMeta> metas;
                    std::vector<std::string> local_ids;
                    auto entries = doc["entries"];
                    for (auto& e : entries) {
                        std::string kind = e.value("kind", std::string{});
                        if (kind == "local") {
                            local_ids.push_back(e.value("track_id", std::string{}));
                        }
                    }
                    std::unordered_set<std::string> existing_local;
                    {
                        std::lock_guard<std::mutex> lock(storage_mutex_);
                        if (storage_ && !local_ids.empty()) {
                            for (auto& t : storage_->get_tracks_by_ids(local_ids))
                                existing_local.insert(t.id);
                        }
                    }
                    size_t restored = 0;
                    size_t requested = doc.value("current_index", size_t{0});
                    std::unordered_set<std::string> seen_entry_ids;
                    for (size_t i = 0; i < entries.size(); ++i) {
                        auto& e = entries[i];
                        std::string kind = e.value("kind", std::string{});
                        std::string entry_id = e.value("entry_id", std::string{});
                        if (entry_id.empty() || !seen_entry_ids.insert(entry_id).second) {
                            // Ensure restored queue has stable unique entry IDs.
                            entry_id = "qe-restored-" + std::to_string(i) + "-" +
                                       std::to_string(reinterpret_cast<uintptr_t>(this) & 0xffff);
                            if (!seen_entry_ids.insert(entry_id).second) {
                                entry_id = "qe-restored-" + std::to_string(i);
                            }
                        }
                        if (kind == "local") {
                            std::string tid = e.value("track_id", std::string{});
                            if (tid.empty() || !existing_local.count(tid)) continue;
                            queue_entries.push_back(QueueEntry{std::move(entry_id), std::move(tid)});
                        } else if (kind == "remote") {
                            RemoteQueueMeta meta;
                            meta.remote_track_id = e.value("remote_track_id", std::string{});
                            meta.sha256 = e.value("sha256", std::string{});
                            meta.preference = parse_source_preference(
                                e.value("source_preference", std::string{"automatic"}));
                            meta.local_track_id = e.value("local_track_id", std::string{});
                            meta.title = e.value("title", std::string{});
                            meta.artist = e.value("artist", std::string{});
                            std::string effective_id = meta.remote_track_id;
                            meta.availability = "unavailable";
                            if (remote_service_ && remote_service_->catalogue()) {
                                auto* catalogue = remote_service_->catalogue();
                                if (!effective_id.empty() && catalogue->get_track(effective_id)) {
                                    meta.availability = "available";
                                } else if (!meta.sha256.empty()) {
                                    auto matches = catalogue->find_tracks_by_sha256(meta.sha256);
                                    if (matches.size() == 1) {
                                        effective_id = matches[0].id;
                                        meta.remote_track_id = effective_id;
                                        meta.availability = "available";
                                    }
                                }
                            }
                            if (effective_id.empty()) continue;
                            queue_entries.push_back(QueueEntry{std::move(entry_id), "remote:" + effective_id});
                            metas.push_back(meta);
                        } else {
                            continue;
                        }
                        if (i < requested) ++restored;
                    }
                    if (!queue_entries.empty()) {
                        for (auto& meta : metas) remote_meta_[meta.remote_track_id] = meta;
                        // restored counts surviving entries that preceded the
                        // saved current index; clamp to the last valid entry.
                        if (restored >= queue_entries.size()) restored = queue_entries.size() - 1;
                        queue_manager_->set_queue_entries(queue_entries, restored);
                        emit_queue_changed();
                        return;
                    }
                }
            } catch (...) {
                // Corrupt v2 falls back to the legacy v1 document.
            }
        }
    }

    std::vector<std::string> valid_ids;
    size_t restored_index = 0;

    {
        std::lock_guard<std::mutex> lock(storage_mutex_);
        if (!storage_) return;

        const auto saved_queue = storage_->get_preference("player.queue");
        if (!saved_queue) return;

        std::vector<std::string> ids;
        std::string buf;
        for (char c : *saved_queue) {
            if (c == '\n') {
                if (!buf.empty()) { ids.push_back(buf); buf.clear(); }
            } else {
                buf += c;
            }
        }
        if (!buf.empty()) ids.push_back(buf);
        if (ids.empty()) return;

        size_t requested_index = 0;
        if (const auto saved_index = storage_->get_preference("player.queue_index")) {
            try {
                requested_index = static_cast<size_t>(std::stoul(*saved_index));
            } catch (...) {
                // Ignore corrupt preference values.
            }
        }

        // One batched lookup instead of one query per saved track ID.
        const auto tracks = storage_->get_tracks_by_ids(ids);
        size_t matched = 0;
        for (size_t i = 0; i < ids.size() && matched < tracks.size(); ++i) {
            if (tracks[matched].id != ids[i]) continue;
            if (i < requested_index) ++restored_index;
            valid_ids.push_back(ids[i]);
            ++matched;
        }
    }

    if (valid_ids.empty()) return;
    if (restored_index >= valid_ids.size()) {
        restored_index = valid_ids.size() - 1;
    }
    queue_manager_->set_queue(valid_ids, restored_index);
    emit_queue_changed();
}

    std::vector<std::string> BackendController::get_queue() const {
    std::vector<std::string> ids;
    ids.reserve(queue_manager_->entries().size());
    for (const auto& e : queue_manager_->entries()) ids.push_back(e.track_id);
    return ids;
}

std::vector<std::string> BackendController::get_queue_view() const {
    return queue_manager_->playback_order();
}

size_t BackendController::get_queue_index() const {
    return queue_manager_->current_index();
}

void BackendController::persist_queue_v2() {
    if (!storage_) return;
    json doc;
    doc["version"] = 2;
    json entries = json::array();
    for (size_t i = 0; i < queue_manager_->entries().size(); ++i) {
        const QueueEntry& entry = queue_manager_->entries()[i];
        const std::string& id = entry.track_id;
        json json_entry;
        json_entry["entry_id"] = entry.entry_id;
        if (id.rfind("remote:", 0) == 0) {
            std::string remote_id = id.substr(7);
            const RemoteQueueMeta& meta = remote_meta_for(remote_id);
            json_entry["kind"] = "remote";
            json_entry["remote_track_id"] = meta.remote_track_id.empty() ? remote_id : meta.remote_track_id;
            json_entry["sha256"] = meta.sha256;
            json_entry["source_preference"] = source_preference_name(meta.preference);
            json_entry["availability"] = meta.availability;
            json_entry["local_track_id"] = meta.local_track_id;
            json_entry["title"] = meta.title;
            json_entry["artist"] = meta.artist;
        } else {
            json_entry["kind"] = "local";
            json_entry["track_id"] = id;
        }
        entries.push_back(json_entry);
    }
    doc["entries"] = entries;
    doc["current_index"] = queue_manager_->current_index();
    std::lock_guard<std::mutex> lock(storage_mutex_);
    storage_->set_preference("player.queue.v2", doc.dump());
}

void BackendController::persist_queue() {
    if (!storage_) return;
    // v1 projection: local entries only, preserving the legacy format.
    std::string encoded;
    size_t v1_index = 0;
    size_t local_seen = 0;
    for (size_t i = 0; i < queue_manager_->entries().size(); ++i) {
        const std::string& id = queue_manager_->entries()[i].track_id;
        bool is_remote = id.rfind("remote:", 0) == 0;
        if (i == queue_manager_->current_index() && !is_remote) v1_index = local_seen;
        if (is_remote) continue;
        if (id.find_first_of("\n\r") != std::string::npos) continue;
        if (!encoded.empty()) encoded += '\n';
        encoded += id;
        ++local_seen;
    }
    if (local_seen > 0 && v1_index >= local_seen) v1_index = local_seen - 1;
    // Only overwrite the legacy v1 queue when there are local entries to
    // preserve: an all-remote queue must not clobber a previously-valid v1
    // queue (restore would then lose every local track).
    if (local_seen > 0) {
        std::lock_guard<std::mutex> lock(storage_mutex_);
        storage_->set_preference("player.queue", encoded);
        storage_->set_preference("player.queue_index", std::to_string(v1_index));
    }
    persist_queue_v2();
}

bool BackendController::enqueue_track(const std::string& track_id, bool next) {
    if (track_id.empty()) return false;
    if (track_id.rfind("remote:", 0) == 0)
        return enqueue_remote_track(track_id.substr(7), next);
    Track track;
    {
        std::lock_guard<std::mutex> lock(storage_mutex_);
        track = storage_->get_track(track_id);
    }
    if (track.id.empty()) return false;
    if (queue_manager_->enqueue(track_id, next).empty()) return false;
    user_started_playback_ = true;
    persist_queue();
    refresh_remote_cache_window();
    emit_queue_changed();

    return true;
}

bool BackendController::insert_into_queue(const std::string& track_id,
                                          size_t index) {
    if (track_id.empty()) return false;
    if (track_id.rfind("remote:", 0) == 0)
        return insert_remote_into_queue(track_id.substr(7), index);
    Track track;
    {
        std::lock_guard<std::mutex> lock(storage_mutex_);
        track = storage_->get_track(track_id);
    }
    if (track.id.empty()) return false;
    if (!queue_manager_->insert(track_id, index)) return false;
    user_started_playback_ = true;
    persist_queue();
    refresh_remote_cache_window();
    emit_queue_changed();
    return true;
}

bool BackendController::remove_from_queue(size_t index) {
    const size_t old_current = queue_manager_->current_index();
    if (!queue_manager_->remove(index)) return false;
    if (queue_manager_->is_empty()) {
        stop();
    } else if (index == old_current) {
        // Removing the playing entry makes the entry that shifted into
        // old_current the new current track.
        start_queue_index(queue_manager_->current_index());
    } else {
        refresh_remote_cache_window();
    }
    persist_queue();
    emit_queue_changed();
    sync_mpris_capabilities();
    return true;
}

bool BackendController::move_queue_item(size_t from, size_t to) {
    if (!queue_manager_->move(from, to)) return false;
    persist_queue();
    refresh_remote_cache_window();
    emit_queue_changed();
    sync_mpris_capabilities();
    return true;
}

bool BackendController::play_queue_index(size_t index) {
    return start_queue_index(index);
}

void BackendController::clear_queue() {
    queue_manager_->clear();
    // Clear the legacy v1 queue too; persist_queue() intentionally skips it
    // when no local entries remain, which would resurrect the old queue.
    if (storage_) {
        std::lock_guard<std::mutex> lock(storage_mutex_);
        storage_->set_preference("player.queue", "");
        storage_->set_preference("player.queue_index", "0");
    }
    persist_queue();
    stop();
    emit_queue_changed();
}

void BackendController::set_shuffle(bool enabled) {
    queue_manager_->set_shuffle(enabled);
    if (storage_) {
        std::lock_guard<std::mutex> lock(storage_mutex_);
        storage_->set_preference("player.shuffle", enabled ? "1" : "0");
    }
    if (mpris_server_) {
        mpris_server_->update_shuffle(enabled);
    }
    sync_mpris_capabilities();
    emit_shuffle_changed(enabled);
    refresh_remote_cache_window();
    // The queue view follows the shuffle permutation, so rebuild it too.
    emit_queue_changed();
}

void BackendController::set_repeat(bool enabled) {
    // Tri-state repeat mode: "enable repeat-all" and "disable repeat-one" are
    // different operations. Disabling repeat-all must leave an active
    // repeat-one mode untouched (and vice versa), otherwise remote clients
    // that send both flags in sequence silently clear the mode they just set.
    if (enabled) {
        queue_manager_->set_repeat(RepeatMode::Playlist);
    } else if (queue_manager_->repeat_mode() == RepeatMode::Playlist) {
        queue_manager_->set_repeat(RepeatMode::None);
    }

    const bool repeat_on =
        queue_manager_->repeat_mode() == RepeatMode::Playlist;
    const bool repeat_one_on =
        queue_manager_->repeat_mode() == RepeatMode::Track;

    if (storage_) {
        std::lock_guard<std::mutex> lock(storage_mutex_);
        storage_->set_preference("player.repeat", repeat_on ? "1" : "0");
        storage_->set_preference("player.repeat_one",
                                 repeat_one_on ? "1" : "0");
    }
    if (mpris_server_) {
        mpris_server_->update_loop_state(repeat_one_on ? 2
                                         : (repeat_on ? 1 : 0));
    }
    sync_mpris_capabilities();
    emit_repeat_changed(repeat_on);
    emit_repeat_one_changed(repeat_one_on);
    refresh_remote_cache_window();
}

void BackendController::set_repeat_one(bool enabled) {
    if (enabled) {
        queue_manager_->set_repeat(RepeatMode::Track);
    } else if (queue_manager_->repeat_mode() == RepeatMode::Track) {
        queue_manager_->set_repeat(RepeatMode::None);
    }

    const bool repeat_on =
        queue_manager_->repeat_mode() == RepeatMode::Playlist;
    const bool repeat_one_on =
        queue_manager_->repeat_mode() == RepeatMode::Track;

    if (storage_) {
        std::lock_guard<std::mutex> lock(storage_mutex_);
        storage_->set_preference("player.repeat", repeat_on ? "1" : "0");
        storage_->set_preference("player.repeat_one",
                                 repeat_one_on ? "1" : "0");
    }
    if (mpris_server_) {
        mpris_server_->update_loop_state(repeat_one_on ? 2
                                         : (repeat_on ? 1 : 0));
    }
    sync_mpris_capabilities();
    emit_repeat_changed(repeat_on);
    emit_repeat_one_changed(repeat_one_on);
    refresh_remote_cache_window();
}

bool BackendController::get_shuffle() const {
    return queue_manager_->shuffle();
}

bool BackendController::get_repeat() const {
    return queue_manager_->repeat_mode() == RepeatMode::Playlist;
}

bool BackendController::get_repeat_one() const {
    return queue_manager_->repeat_mode() == RepeatMode::Track;
}


} // namespace lollypop
