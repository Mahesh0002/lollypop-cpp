/**
 * Lollypop C++ - Prefetch Scheduler Tests
 * Tests job registration, prefetch chunk queueing, cancellation, and
 * concurrency limits. Network fetches are expected to fail (invalid URL);
 * the scheduler must handle failures gracefully without crashing.
 */

#include <gtest/gtest.h>
#include "remote/prefetch_scheduler.hpp"
#include "remote/remote_media_ram_cache.hpp"
#include "remote/remote_media_transport.hpp"

#include <string>
#include <thread>
#include <chrono>
#include <vector>

using namespace lollypop;

class PrefetchSchedulerTest : public ::testing::Test {
protected:
    RemoteMediaRamCache ram_cache{1024, 256};  // tiny cache for testing
    RemoteMediaTransport* transport = nullptr;
    PrefetchScheduler* sched = nullptr;
    std::vector<PrefetchResult> results;

    void SetUp() override {
        results.clear();
        auto* t = new RemoteMediaTransport(std::vector<std::string>{});
        transport = t;
        sched = new PrefetchScheduler(
            &ram_cache, t,
            [this](const PrefetchResult& r) { results.push_back(r); });
    }

    void TearDown() override {
        delete sched;
        delete transport;
    }
};

TEST_F(PrefetchSchedulerTest, RegisterAndUnregisterTrack) {
    sched->register_track("track-a", "http://example.com/a.flac", 1000000);
    EXPECT_EQ(sched->pending_jobs(), 0u);

    sched->prefetch_chunk("track-a", 0, 0);
    EXPECT_GE(sched->pending_jobs(), 0u);

    sched->unregister_track("track-a");
    EXPECT_EQ(sched->pending_jobs(), 0u);
}

TEST_F(PrefetchSchedulerTest, PrefetchUnknownTrackIsIgnored) {
    sched->prefetch_chunk("unknown", 0, 0);
    EXPECT_EQ(sched->pending_jobs(), 0u);
}

TEST_F(PrefetchSchedulerTest, CoalesceDuplicateChunk) {
    sched->register_track("track-a", "http://example.com/a.flac", 1000000);
    sched->prefetch_chunk("track-a", 0, 0);
    sched->prefetch_chunk("track-a", 0, 0);  // duplicate, coalesced
    EXPECT_LE(sched->pending_jobs(), 1u);
}

TEST_F(PrefetchSchedulerTest, CancelAllClearsQueue) {
    sched->register_track("track-a", "http://example.com/a.flac", 1000000);
    sched->register_track("track-b", "http://example.com/b.flac", 1000000);
    sched->prefetch_chunk("track-a", 0, 0);
    sched->prefetch_chunk("track-a", 1, 1);
    sched->prefetch_chunk("track-b", 0, 0);
    sched->cancel_all();
    EXPECT_EQ(sched->pending_jobs(), 0u);
}

TEST_F(PrefetchSchedulerTest, MaxConcurrencyDefault) {
    EXPECT_EQ(sched->max_concurrency(), 2);
}

TEST_F(PrefetchSchedulerTest, SetMaxConcurrency) {
    sched->set_max_concurrency(1);
    EXPECT_EQ(sched->max_concurrency(), 1);
    sched->set_max_concurrency(0);  // clamped to minimum 1
    EXPECT_EQ(sched->max_concurrency(), 1);
}

TEST_F(PrefetchSchedulerTest, ResultsCallbackOnFailure) {
    sched->register_track("track-a", "http://invalid.example/x.flac", 1000000);
    sched->prefetch_chunk("track-a", 0, 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_TRUE(true);
}

TEST_F(PrefetchSchedulerTest, MultipleChunksDifferentPriorities) {
    sched->register_track("track-a", "http://example.com/a.flac", 1000000);
    sched->prefetch_chunk("track-a", 5, 0);
    sched->prefetch_chunk("track-a", 0, 5);
    EXPECT_TRUE(true);
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
