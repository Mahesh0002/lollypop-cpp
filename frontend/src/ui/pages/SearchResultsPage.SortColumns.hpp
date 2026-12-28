#pragma once

#include <string>
#include <vector>

#include "types.hpp"

namespace lollypop::search_detail {

int compare_tracks_for_sort(const Track& a, const Track& b,
                            const std::string& column);
void sort_tracks_for_column(std::vector<Track>& tracks,
                            const std::string& column,
                            bool ascending);

} // namespace lollypop::search_detail
