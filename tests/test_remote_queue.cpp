/**
 * Queue v2 integration test (spec 6.5): a persisted remote entry survives a
 * restart as unavailable instead of being silently dropped.
 * Kept in its own binary because pumping the main loop runs deferred D-Bus
 * initialization, whose pre-existing GLib allocations trip LeakSanitizer.
 */
#include <gtest/gtest.h>
#include <glib.h>
#include <chrono>
#include <thread>
#include "controller.hpp"
using namespace lollypop;
TEST(QueueV2, RemoteEntryPersistsAndRestoresAsUnavailable) {
    {
        BackendController controller;
        ASSERT_TRUE(controller.initialize());
        controller.play_remote_track("missing-remote-track");
        controller.shutdown();
    }
    {
        BackendController controller;
        ASSERT_TRUE(controller.initialize());
        for (int i = 0; i < 100 && controller.get_queue().empty(); ++i) {
            while (g_main_context_pending(nullptr)) g_main_context_iteration(nullptr, FALSE);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            while (g_main_context_pending(nullptr)) g_main_context_iteration(nullptr, FALSE);
        }
        auto queue = controller.get_queue();
        ASSERT_FALSE(queue.empty()) << "remote queue entry was not restored";
        EXPECT_EQ(queue.front(), "remote:missing-remote-track");
        controller.shutdown();
    }
}
int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
