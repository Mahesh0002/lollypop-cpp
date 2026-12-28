#pragma once

#include <string>

namespace lollypop::search_detail {

std::string normalize_genre_key(const std::string& value);
void trim_genre_label(std::string& value);

} // namespace lollypop::search_detail
