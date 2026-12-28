/**
 * Lollypop C++ - QueueManager Tests
 *
 * Tests queue manipulation, next/previous navigation, shuffle, repeat,
 * play-next FIFO, cursor adjustment, and edge cases.
 */

#include <gtest/gtest.h>
#include "queue_manager.hpp"

#include <set>
#include <string>
#include <vector>

using namespace lollypop;

class QueueManagerTest : public ::testing::Test {
protected:
    QueueManager qm;
};

TEST_F(QueueManagerTest, SetQueueAndIndex) {
    qm.set_queue({"a", "b", "c"}, 1);
    EXPECT_EQ(qm.current_index(), 1u);
    EXPECT_EQ(qm.entries().size(), 3u);
    EXPECT_FALSE(qm.is_empty());
}

TEST_F(QueueManagerTest, StartIndexClamped) {
    qm.set_queue({"a", "b"}, 10);  // start_index > size
    EXPECT_EQ(qm.current_index(), 1u);  // Clamped to last index
}

TEST_F(QueueManagerTest, EmptyQueue) {
    EXPECT_TRUE(qm.is_empty());
    EXPECT_FALSE(qm.next_index().has_value());
    EXPECT_FALSE(qm.previous_index().has_value());
}

TEST_F(QueueManagerTest, NextPreviousNoRepeat) {
    qm.set_queue({"a", "b", "c"}, 0);

    // next_index() advances cursor from 0 to 1.
    auto next = qm.next_index();
    ASSERT_TRUE(next.has_value());
    EXPECT_EQ(*next, 1u);

    // previous_index() now advances cursor back from 1 to 0.
    auto prev = qm.previous_index();
    ASSERT_TRUE(prev.has_value());
    EXPECT_EQ(*prev, 0u);

    // At index 0, previous_index() returns nullopt (no previous).
    prev = qm.previous_index();
    EXPECT_FALSE(prev.has_value());

    // Advance cursor to index 1 via set_current_index, then previous returns 0.
    qm.set_current_index(1);
    prev = qm.previous_index();
    ASSERT_TRUE(prev.has_value());
    EXPECT_EQ(*prev, 0u);
}

TEST_F(QueueManagerTest, EndOfQueueNoRepeat) {
    qm.set_queue({"a", "b", "c"}, 2);  // Last index

    // next_index() at end returns nullopt, cursor stays at 2.
    auto next = qm.next_index();
    EXPECT_FALSE(next.has_value());

    // previous_index() advances cursor from 2 to 1.
    auto prev = qm.previous_index();
    ASSERT_TRUE(prev.has_value());
    EXPECT_EQ(*prev, 1u);
}

TEST_F(QueueManagerTest, RepeatPlaylist) {
    qm.set_queue({"a", "b", "c"}, 0);
    qm.set_repeat(RepeatMode::Playlist);

    // Next from last wraps to first
    qm.set_queue({"a", "b", "c"}, 2);
    auto next = qm.next_index();
    ASSERT_TRUE(next.has_value());
    EXPECT_EQ(*next, 0u);

    // Previous from first wraps to last
    qm.set_queue({"a", "b", "c"}, 0);
    auto prev = qm.previous_index();
    ASSERT_TRUE(prev.has_value());
    EXPECT_EQ(*prev, 2u);
}

TEST_F(QueueManagerTest, RepeatTrack) {
    qm.set_queue({"a", "b", "c"}, 1);
    qm.set_repeat(RepeatMode::Track);

    // Next stays on current track
    auto next = qm.next_index();
    ASSERT_TRUE(next.has_value());
    EXPECT_EQ(*next, 1u);

    // Previous stays on current track
    auto prev = qm.previous_index();
    ASSERT_TRUE(prev.has_value());
    EXPECT_EQ(*prev, 1u);
}

TEST_F(QueueManagerTest, ShuffleNoImmediateRepeat) {
    qm.set_queue({"a", "b", "c", "d", "e"}, 0);
    qm.set_shuffle(true);

    // next_index() advances the shuffle cursor to the NEXT track.
    // Starting from index 0, we can visit the other 4 tracks.
    std::set<size_t> seen;
    for (int i = 0; i < 4; ++i) {
        auto next = qm.next_index();
        ASSERT_TRUE(next.has_value()) << "run " << i;
        EXPECT_LT(*next, 5u);
        seen.insert(*next);
    }
    // All 4 other tracks should have been visited exactly once.
    EXPECT_EQ(seen.size(), 4u);

    // After exhausting the shuffle order without repeat, next_index() returns
    // nullopt.
    EXPECT_FALSE(qm.next_index().has_value());
}

TEST_F(QueueManagerTest, ShuffleEnabledMidQueueSkipsCurrentTrack) {
    qm.set_queue({"a", "b", "c", "d", "e"}, 3);
    qm.set_shuffle(true);

    // The current track is anchored at the front of the permutation, so the
    // first Next after enabling shuffle must move to a different track.
    auto next = qm.next_index();
    ASSERT_TRUE(next.has_value());
    EXPECT_NE(*next, 3u);
}

TEST_F(QueueManagerTest, ShuffleRepeatPlaylistFreshCyclePerWrap) {
    qm.set_queue({"a", "b", "c", "d", "e"}, 2);
    qm.set_shuffle(true);
    qm.set_repeat(RepeatMode::Playlist);

    // First cycle: current track plus every other track exactly once.
    std::set<size_t> first_cycle{2};
    for (int i = 0; i < 4; ++i) {
        auto next = qm.next_index();
        ASSERT_TRUE(next.has_value()) << "run " << i;
        EXPECT_EQ(first_cycle.count(*next), 0u) << "run " << i;
        first_cycle.insert(*next);
    }
    EXPECT_EQ(first_cycle.size(), 5u);

    // Crossing the wrap must not replay the track that just played, and the
    // new cycle must still visit every track exactly once. The track playing
    // when the wrap happens anchors position 0 of the fresh permutation.
    size_t previous = qm.current_index();
    std::set<size_t> second_cycle{previous};
    for (int i = 0; i < 4; ++i) {
        auto next = qm.next_index();
        ASSERT_TRUE(next.has_value()) << "run " << i;
        EXPECT_NE(*next, previous) << "run " << i;
        second_cycle.insert(*next);
        previous = *next;
    }
    EXPECT_EQ(second_cycle.size(), 5u);
}

TEST_F(QueueManagerTest, PlaybackOrderFollowsShufflePermutation) {
    qm.set_queue({"a", "b", "c", "d", "e"}, 2);
    const auto normal = qm.playback_order();
    ASSERT_EQ(normal.size(), 5u);
    EXPECT_EQ(normal[2], "c");

    qm.set_shuffle(true);
    const auto shuffled = qm.playback_order();
    ASSERT_EQ(shuffled.size(), 5u);
    // The currently playing track anchors the start of the view.
    EXPECT_EQ(shuffled.front(), "c");
    // The view contains every queue track exactly once.
    EXPECT_EQ(std::set<std::string>(shuffled.begin(), shuffled.end()).size(),
              5u);

    // Playback follows the displayed order: the first Next is the second row.
    const auto next = qm.next_index();
    ASSERT_TRUE(next.has_value());
    EXPECT_EQ(qm.track_id_at(*next), shuffled[1]);

    // Turning shuffle off restores the normal queue order.
    qm.set_shuffle(false);
    EXPECT_EQ(qm.playback_order(), normal);
}

TEST_F(QueueManagerTest, EnqueuePlayNext) {
    qm.set_queue({"a", "b", "c"}, 0);
    qm.enqueue("next1", true);  // Play next
    qm.enqueue("next2", true);  // Play next (goes after next1)

    // "next1" is played before "next2" (FIFO within play-next).
    auto next = qm.next_index();
    ASSERT_TRUE(next.has_value());
    // After current (index 0), play-next items come first
    EXPECT_EQ(*next, 1u);  // next1 inserted at index 1
}

TEST_F(QueueManagerTest, EnqueueRegular) {
    qm.set_queue({"a", "b"}, 0);
    qm.enqueue("c", false);  // Append to end

    EXPECT_EQ(qm.entries().size(), 3u);
}

TEST_F(QueueManagerTest, RemoveCurrent) {
    qm.set_queue({"a", "b", "c"}, 1);  // Current is "b"
    qm.remove(1);  // Remove current

    // After removing current at index 1, cursor should move to index 1
    // (which is now "c")
    EXPECT_EQ(qm.current_index(), 1u);
    EXPECT_EQ(qm.entries().size(), 2u);
}

TEST_F(QueueManagerTest, RemoveBeforeCursor) {
    qm.set_queue({"a", "b", "c"}, 2);  // Current is "c" at index 2
    qm.remove(0);  // Remove "a" before cursor

    EXPECT_EQ(qm.current_index(), 1u);  // Cursor decremented
    EXPECT_EQ(qm.entries().size(), 2u);
}

TEST_F(QueueManagerTest, MoveItem) {
    qm.set_queue({"a", "b", "c", "d"}, 0);
    qm.move(3, 0);  // Move "d" to front

    EXPECT_EQ(qm.track_id_at(0), "d");
    EXPECT_EQ(qm.current_index(), 1u);  // Cursor follows moved item
}

TEST_F(QueueManagerTest, ValidateIndex) {
    qm.set_queue({"a", "b"}, 0);
    EXPECT_TRUE(qm.validate_index(0));
    EXPECT_TRUE(qm.validate_index(1));
    EXPECT_FALSE(qm.validate_index(2));
    EXPECT_FALSE(qm.validate_index(100));
}

TEST_F(QueueManagerTest, Clear) {
    qm.set_queue({"a", "b", "c"}, 1);
    qm.clear();

    EXPECT_TRUE(qm.is_empty());
    EXPECT_EQ(qm.current_index(), 0u);
}

TEST_F(QueueManagerTest, DuplicateEntries) {
    // Same track can appear multiple times
    qm.set_queue({"a", "a", "b"}, 0);
    EXPECT_EQ(qm.entries().size(), 3u);
    EXPECT_TRUE(qm.validate_index(1));
}

TEST_F(QueueManagerTest, EnqueueReturnsUniqueEntryIds) {
    qm.set_queue({"a", "b"}, 0);
    std::string id1 = qm.enqueue("a", false);  // duplicate track
    std::string id2 = qm.enqueue("a", false);  // same track again
    EXPECT_FALSE(id1.empty());
    EXPECT_FALSE(id2.empty());
    EXPECT_NE(id1, id2);  // distinct occurrences get distinct ids
    EXPECT_EQ(qm.entries().size(), 4u);
    EXPECT_EQ(qm.track_id_at(2), "a");
    EXPECT_EQ(qm.track_id_at(3), "a");
}

TEST_F(QueueManagerTest, RemoveEntryByEntryId) {
    qm.set_queue({"a", "a", "b"}, 0);
    std::string first_a_id = qm.entry_id_at(0);
    std::string second_a_id = qm.entry_id_at(1);
    EXPECT_NE(first_a_id, second_a_id);

    // Remove the second occurrence of "a" only.
    EXPECT_TRUE(qm.remove_entry(second_a_id));
    EXPECT_EQ(qm.entries().size(), 2u);
    EXPECT_EQ(qm.track_id_at(0), "a");
    EXPECT_EQ(qm.track_id_at(1), "b");

    // Removing the same entry_id again fails (already gone).
    EXPECT_FALSE(qm.remove_entry(second_a_id));
    // The first occurrence is still removable by its own id.
    EXPECT_TRUE(qm.remove_entry(first_a_id));
    EXPECT_EQ(qm.entries().size(), 1u);
    EXPECT_EQ(qm.track_id_at(0), "b");
}

TEST_F(QueueManagerTest, EntryIdAccessors) {
    qm.set_queue({"x", "y"}, 0);
    EXPECT_EQ(qm.current_entry_id(), qm.entry_id_at(0));
    EXPECT_EQ(qm.index_of(qm.entry_id_at(1)), 1u);
    EXPECT_EQ(qm.index_of("nonexistent"), qm.entries().size()); // not found sentinel
}

TEST_F(QueueManagerTest, EnqueuePlayNextIsFifo) {
    qm.set_queue({"a", "b", "c"}, 0);
    qm.enqueue("next1", true);  // Play next
    qm.enqueue("next2", true);  // Play next (after next1)

    // "next1" is played first: Play Next drains FIFO.
    auto next = qm.next_index();
    ASSERT_TRUE(next.has_value());
    EXPECT_EQ(*next, 1u);
    EXPECT_EQ(qm.track_id_at(*next), "next1");

    // Draining again yields next2 before the original queue tail.
    next = qm.next_index();
    ASSERT_TRUE(next.has_value());
    EXPECT_EQ(qm.track_id_at(*next), "next2");
}

TEST_F(QueueManagerTest, ScalesTo5000Tracks) {
    constexpr size_t kCount = 5000;
    std::vector<std::string> ids;
    ids.reserve(kCount);
    for (size_t i = 0; i < kCount; ++i) {
        ids.push_back("track-" + std::to_string(i));
    }

    qm.set_queue(ids, 0);
    ASSERT_EQ(qm.entries().size(), kCount);
    EXPECT_TRUE(qm.validate_index(kCount - 1));
    EXPECT_FALSE(qm.validate_index(kCount));

    qm.enqueue("extra", false);
    ASSERT_EQ(qm.entries().size(), kCount + 1);
    qm.move(kCount, kCount / 2);
    EXPECT_EQ(qm.track_id_at(kCount / 2), "extra");

    qm.remove(kCount / 2);
    EXPECT_EQ(qm.entries().size(), kCount);
    const auto next = qm.next_index();
    ASSERT_TRUE(next.has_value());
    EXPECT_EQ(*next, 1u);
}

TEST_F(QueueManagerTest, PeekUpcomingIndicesReturnsOrderedWindow) {
    qm.set_queue({"a", "b", "c", "d"}, 1);
    EXPECT_EQ(qm.peek_upcoming_indices(3), (std::vector<size_t>{1, 2, 3}));
    EXPECT_EQ(qm.peek_upcoming_indices(2), (std::vector<size_t>{1, 2}));
}

TEST_F(QueueManagerTest, PeekUpcomingIndicesWrapsWithRepeatPlaylist) {
    qm.set_queue({"a", "b", "c", "d"}, 2);
    qm.set_repeat(RepeatMode::Playlist);
    EXPECT_EQ(qm.peek_upcoming_indices(3), (std::vector<size_t>{2, 3, 0}));
}

TEST_F(QueueManagerTest, PeekUpcomingIndicesRepeatTrackIsCurrentOnly) {
    qm.set_queue({"a", "b", "c"}, 1);
    qm.set_repeat(RepeatMode::Track);
    EXPECT_EQ(qm.peek_upcoming_indices(3), (std::vector<size_t>{1}));
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
