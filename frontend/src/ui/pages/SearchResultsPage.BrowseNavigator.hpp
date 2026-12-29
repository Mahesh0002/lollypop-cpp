#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <glib.h>

#include "types.hpp"

namespace lollypop {
class SearchResultsPage;

namespace search_detail {

struct BrowsePayload {
    std::shared_ptr<std::atomic<bool>> alive;
    SearchResultsPage* page;
    uint64_t generation;
    int mode;
    int limit;
    std::vector<Track> tracks;
    std::vector<Album> recent_albums;
    std::vector<Album> albums;
    std::vector<Album> genres;
    std::vector<Artist> artists;
    bool all_music_complete = false;
};

struct BrowseChunkPayload {
    std::shared_ptr<std::atomic<bool>> alive;
    SearchResultsPage* page;
    uint64_t generation;
};

struct GenreTracksPayload {
    std::shared_ptr<std::atomic<bool>> alive;
    SearchResultsPage* page;
    uint64_t generation;
    std::string genre;
    std::vector<Track> tracks;
};

} // namespace search_detail
} // namespace lollypop
