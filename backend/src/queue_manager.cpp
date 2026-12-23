/**
 * Lollypop C++ - Queue Manager Implementation
 */

#include "queue_manager.hpp"

#include <algorithm>
#include <iostream>
#include <sstream>

namespace lollypop {

QueueManager::QueueManager() = default;

QueueManager::~QueueManager() = default;

std::string QueueManager::generate_entry_id() {
    std::ostringstream os;
    os << "qe";
    for (int i = 0; i < 16; ++i) {
        unsigned r = static_cast<unsigned>(rng_() & 0xF);
        os << (r < 10 ? static_cast<char>('0' + r)
                     : static_cast<char>('a' + r - 10));
    }
    return os.str();
}

void QueueManager::set_queue(const std::vector<std::string>& track_ids, size_t start_index) {
    std::lock_guard<std::mutex> lock(mutex_);
    queue_.clear();
    for (const auto& track_id : track_ids) {
        if (track_id.empty()) continue;
        queue_.push_back(QueueEntry{generate_entry_id(), track_id});
    }
    play_next_.clear();
    if (queue_.empty()) {
        current_index_ = 0;
    } else {
        current_index_ = std::min(start_index, queue_.size() - 1);
    }
    shuffle_dirty_ = true;
    shuffle_pos_ = 0;
}

void QueueManager::set_queue_with_ids(const std::vector<std::string>& track_ids,
                                       const std::vector<std::string>& entry_ids,
                                       size_t start_index) {
    std::lock_guard<std::mutex> lock(mutex_);
    queue_.clear();
    size_t n = std::min(track_ids.size(), entry_ids.size());
    for (size_t i = 0; i < n; ++i) {
        if (track_ids[i].empty()) continue;
        std::string eid = entry_ids[i].empty() ? generate_entry_id() : entry_ids[i];
        queue_.push_back(QueueEntry{std::move(eid), track_ids[i]});
    }
    // If more track_ids than entry_ids, generate fresh IDs for the rest
    for (size_t i = n; i < track_ids.size(); ++i) {
        if (track_ids[i].empty()) continue;
        queue_.push_back(QueueEntry{generate_entry_id(), track_ids[i]});
    }
    play_next_.clear();
    if (queue_.empty()) {
        current_index_ = 0;
    } else {
        current_index_ = std::min(start_index, queue_.size() - 1);
    }
    shuffle_dirty_ = true;
    shuffle_pos_ = 0;
}

void QueueManager::set_queue_entries(std::vector<QueueEntry> entries, size_t start_index) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& entry : entries) {
        if (entry.entry_id.empty()) entry.entry_id = generate_entry_id();
    }
    queue_.assign(entries.begin(), entries.end());
    play_next_.clear();
    if (queue_.empty()) {
        current_index_ = 0;
    } else {
        current_index_ = std::min(start_index, queue_.size() - 1);
    }
    shuffle_dirty_ = true;
    shuffle_pos_ = 0;
}

void QueueManager::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    queue_.clear();
    play_next_.clear();
    current_index_ = 0;
    shuffle_dirty_ = true;
    shuffle_pos_ = 0;
}

std::string QueueManager::enqueue(const std::string& track_id, bool next) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (track_id.empty()) return std::string{};

    std::string entry_id = generate_entry_id();
    QueueEntry entry{entry_id, track_id};

    if (next) {
        play_next_.emplace_back(entry_id, track_id);
    } else {
        queue_.push_back(std::move(entry));
    }
    shuffle_dirty_ = true;
    return entry_id;
}

bool QueueManager::insert(const std::string& track_id, size_t index) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (track_id.empty()) return false;

    const size_t target = std::min(index, queue_.size());
    queue_.insert(queue_.begin() + static_cast<std::ptrdiff_t>(target),
                  QueueEntry{generate_entry_id(), track_id});

    if (target <= current_index_) {
        ++current_index_;
    }
    shuffle_dirty_ = true;
    return true;
}

bool QueueManager::remove(size_t index) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (index >= queue_.size()) return false;

    queue_.erase(queue_.begin() + static_cast<std::ptrdiff_t>(index));

    if (queue_.empty()) {
        current_index_ = 0;
    } else if (index < current_index_) {
        --current_index_;
    } else if (index == current_index_) {
        current_index_ = std::min(index, queue_.size() - 1);
    }
    shuffle_dirty_ = true;
    return true;
}

bool QueueManager::remove_entry(const std::string& entry_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it =
        std::find_if(queue_.begin(), queue_.end(),
                     [&entry_id](const QueueEntry& e) { return e.entry_id == entry_id; });
    if (it == queue_.end()) {
        // Also check play_next_ FIFO
        auto pit = std::find_if(play_next_.begin(), play_next_.end(),
                                [&entry_id](const auto& p) { return p.first == entry_id; });
        if (pit != play_next_.end()) {
            play_next_.erase(pit);
            shuffle_dirty_ = true;
            return true;
        }
        return false;
    }

    const size_t index = static_cast<size_t>(std::distance(queue_.begin(), it));
    queue_.erase(it);

    if (queue_.empty()) {
        current_index_ = 0;
    } else if (index < current_index_) {
        --current_index_;
    } else if (index == current_index_) {
        current_index_ = std::min(index, queue_.size() - 1);
    }
    shuffle_dirty_ = true;
    return true;
}

bool QueueManager::move(size_t from, size_t to) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (from >= queue_.size() || to >= queue_.size()) return false;
    if (from == to) return true;

    const QueueEntry item = queue_[from];
    queue_.erase(queue_.begin() + static_cast<std::ptrdiff_t>(from));
    queue_.insert(queue_.begin() + static_cast<std::ptrdiff_t>(to), item);

    if (current_index_ == from) {
        current_index_ = to;
    } else if (from < current_index_ && to >= current_index_) {
        --current_index_;
    } else if (from > current_index_ && to <= current_index_) {
        ++current_index_;
    }
    shuffle_dirty_ = true;
    return true;
}

void QueueManager::ensure_shuffle_order_locked() {
    if (!shuffle_dirty_) return;
    shuffle_order_.clear();
    for (size_t i = 0; i < queue_.size(); ++i) shuffle_order_.push_back(i);
    // Fisher–Yates shuffle.
    for (size_t i = queue_.size(); i > 1; --i) {
        std::uniform_int_distribution<size_t> dist(0, i - 1);
        size_t j = dist(rng_);
        std::swap(shuffle_order_[i - 1], shuffle_order_[j]);
    }
    // Anchor the currently playing track at the front of the permutation.
    if (!shuffle_order_.empty()) {
        const auto it = std::find(shuffle_order_.begin(), shuffle_order_.end(),
                                  current_index_);
        if (it != shuffle_order_.end()) {
            std::iter_swap(shuffle_order_.begin(), it);
        }
    }
    shuffle_dirty_ = false;
    shuffle_pos_ = 0;
}

std::optional<size_t> QueueManager::peek_next_index() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (queue_.empty()) return std::nullopt;
    if (repeat_mode_ == RepeatMode::Track) return current_index_;
    // "Play next" FIFO is dynamic (will be inserted); do not guess.
    if (!play_next_.empty()) return std::nullopt;
    if (shuffle_) {
        if (shuffle_dirty_ || shuffle_order_.empty()) return std::nullopt;
        size_t pos = shuffle_pos_ + 1;
        if (pos >= shuffle_order_.size()) {
            return std::nullopt;
        }
        return shuffle_order_[pos];
    }
    if (current_index_ + 1 < queue_.size()) return current_index_ + 1;
    if (repeat_mode_ == RepeatMode::Playlist) return size_t{0};
    return std::nullopt;
}

std::vector<size_t> QueueManager::peek_upcoming_indices(size_t count) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<size_t> out;
    if (queue_.empty() || count == 0 || current_index_ >= queue_.size()) {
        return out;
    }
    if (repeat_mode_ == RepeatMode::Track) {
        out.push_back(current_index_);
        return out;
    }
    // "Play next" FIFO is dynamic (inserted on advance); only current is known.
    if (!play_next_.empty()) {
        out.push_back(current_index_);
        return out;
    }
    if (shuffle_) {
        if (shuffle_dirty_ || shuffle_order_.empty()) {
            out.push_back(current_index_);
            return out;
        }
        auto it = std::find(shuffle_order_.begin(), shuffle_order_.end(),
                            current_index_);
        if (it == shuffle_order_.end()) return out;
        while (out.size() < count && it != shuffle_order_.end()) {
            out.push_back(*it);
            ++it;
        }
        return out;
    }
    for (size_t i = current_index_; i < queue_.size() && out.size() < count; ++i) {
        out.push_back(i);
    }
    if (repeat_mode_ == RepeatMode::Playlist) {
        for (size_t i = 0; i < current_index_ && out.size() < count; ++i) {
            out.push_back(i);
        }
    }
    return out;
}

std::optional<size_t> QueueManager::next_index() {
    std::lock_guard<std::mutex> lock(mutex_);

    if (queue_.empty()) return std::nullopt;

    // Repeat-track stays on the same index.
    if (repeat_mode_ == RepeatMode::Track) {
        return current_index_;
    }

    // Drain the "play next" FIFO first: insert at current_index_ + 1, then
    // advance the cursor onto it.
    if (!play_next_.empty()) {
        auto [next_entry_id, next_track_id] = play_next_.front();
        play_next_.pop_front();
        const size_t insert_at = std::min(current_index_ + 1, queue_.size());
        queue_.insert(queue_.begin() + static_cast<std::ptrdiff_t>(insert_at),
                      QueueEntry{std::move(next_entry_id), std::move(next_track_id)});
        shuffle_dirty_ = true;
        current_index_ = insert_at;
        return current_index_;
    }

    if (shuffle_) {
        if (shuffle_dirty_ || shuffle_order_.empty()) {
            ensure_shuffle_order_locked();
        }
        if (shuffle_order_.empty()) return std::nullopt;

        // Advance the shuffle cursor.
        if (shuffle_pos_ + 1 < shuffle_order_.size()) {
            ++shuffle_pos_;
            current_index_ = shuffle_order_[shuffle_pos_];
            return current_index_;
        }

        if (repeat_mode_ == RepeatMode::Playlist) {
            shuffle_dirty_ = true;
            ensure_shuffle_order_locked();
            if (shuffle_order_.empty()) return std::nullopt;
            shuffle_pos_ = shuffle_order_.size() > 1 ? 1 : 0;
            current_index_ = shuffle_order_[shuffle_pos_];
            return current_index_;
        }

        shuffle_pos_ = shuffle_order_.size(); // clamp past the end
        return std::nullopt;
    }

    // Sequential mode.
    if (current_index_ + 1 < queue_.size()) {
        ++current_index_;
        return current_index_;
    }
    if (repeat_mode_ == RepeatMode::Playlist) {
        current_index_ = 0;
        return current_index_;
    }
    return std::nullopt;
}

std::optional<size_t> QueueManager::previous_index() {
    std::lock_guard<std::mutex> lock(mutex_);

    if (queue_.empty()) return std::nullopt;

    // Repeat-track stays on the same index.
    if (repeat_mode_ == RepeatMode::Track) {
        return current_index_;
    }

    if (shuffle_) {
        if (shuffle_dirty_ || shuffle_order_.empty()) {
            ensure_shuffle_order_locked();
        }
        if (shuffle_order_.empty()) return std::nullopt;

        // Rewind the shuffle cursor.
        if (shuffle_pos_ > 0) {
            --shuffle_pos_;
            current_index_ = shuffle_order_[shuffle_pos_];
            return current_index_;
        }

        if (repeat_mode_ == RepeatMode::Playlist) {
            shuffle_dirty_ = true;
            ensure_shuffle_order_locked();
            if (shuffle_order_.empty()) return std::nullopt;
            shuffle_pos_ = shuffle_order_.size() - 1;
            current_index_ = shuffle_order_[shuffle_pos_];
            return current_index_;
        }
        return std::nullopt;
    }

    // Sequential mode.
    if (current_index_ > 0) {
        --current_index_;
        return current_index_;
    }
    if (repeat_mode_ == RepeatMode::Playlist) {
        current_index_ = queue_.size() - 1;
        return current_index_;
    }
    return std::nullopt;
}

bool QueueManager::set_current_index(size_t index) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (index >= queue_.size()) return false;
    current_index_ = index;
    if (shuffle_ && !shuffle_dirty_) {
        const auto it = std::find(shuffle_order_.begin(),
                                  shuffle_order_.end(), index);
        shuffle_pos_ = it == shuffle_order_.end()
                           ? 0
                           : static_cast<size_t>(
                                 std::distance(shuffle_order_.begin(), it));
    } else {
        shuffle_dirty_ = true;
        shuffle_pos_ = 0;
    }
    return true;
}

std::string QueueManager::track_id_at(size_t index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (index >= queue_.size()) return std::string{};
    return queue_[index].track_id;
}

std::string QueueManager::entry_id_at(size_t index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (index >= queue_.size()) return std::string{};
    return queue_[index].entry_id;
}

size_t QueueManager::index_of(const std::string& entry_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it =
        std::find_if(queue_.begin(), queue_.end(),
                     [&entry_id](const QueueEntry& e) { return e.entry_id == entry_id; });
    if (it == queue_.end()) return queue_.size(); // npos
    return static_cast<size_t>(std::distance(queue_.begin(), it));
}

std::string QueueManager::current_entry_id() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (current_index_ >= queue_.size()) return std::string{};
    return queue_[current_index_].entry_id;
}

void QueueManager::set_shuffle(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
    shuffle_ = enabled;
    shuffle_dirty_ = true;
    shuffle_pos_ = 0;
}

std::vector<std::string> QueueManager::playback_order() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (shuffle_ && !queue_.empty()) {
        ensure_shuffle_order_locked();
        std::vector<std::string> ordered;
        ordered.reserve(shuffle_order_.size());
        for (size_t index : shuffle_order_) {
            if (index < queue_.size()) ordered.push_back(queue_[index].track_id);
        }
        if (ordered.size() == queue_.size()) return ordered;
    }
    std::vector<std::string> ordered;
    ordered.reserve(queue_.size());
    for (const auto& e : queue_) ordered.push_back(e.track_id);
    return ordered;
}

std::vector<QueueEntry> QueueManager::playback_order_entries() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (shuffle_ && !queue_.empty()) {
        ensure_shuffle_order_locked();
        std::vector<QueueEntry> ordered;
        ordered.reserve(shuffle_order_.size());
        for (size_t index : shuffle_order_) {
            if (index < queue_.size()) ordered.push_back(queue_[index]);
        }
        if (ordered.size() == queue_.size()) return ordered;
    }
    return std::vector<QueueEntry>(queue_.begin(), queue_.end());
}

void QueueManager::set_repeat(RepeatMode mode) {
    std::lock_guard<std::mutex> lock(mutex_);
    repeat_mode_ = mode;
}

bool QueueManager::validate_index(size_t index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return index < queue_.size();
}

}  // namespace lollypop
