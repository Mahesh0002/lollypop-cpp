#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include <glib.h>

#include "types.hpp"

namespace lollypop {
class SearchResultsPage;

namespace search_detail {

// Defined once in SearchResultsPage.SearchQueryState.cpp.
extern std::mutex g_search_mutex;

struct SearchResultPayload {
    std::shared_ptr<std::atomic<bool>> alive;
    SearchResultsPage* page;
    uint64_t generation;
    std::vector<Track> tracks;
};

void free_search_result(gpointer data);

} // namespace search_detail
} // namespace lollypop
