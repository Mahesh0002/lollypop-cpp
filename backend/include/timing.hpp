/**
 * lollypop-cpp - lightweight phase timing markers.
 *
 * Markers are disabled unless LOLLYPOP_CPP_TIMING=1 is set. The benchmark
 * harness enables them so scan phases can be attributed without adding cost
 * to a normal desktop session.
 */

#pragma once

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string_view>

namespace lollypop::timing {

inline bool enabled() {
    const char* value = std::getenv("LOLLYPOP_CPP_TIMING");
    return value != nullptr && std::strcmp(value, "1") == 0;
}

inline std::int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

inline void mark(std::string_view event) {
    if (!enabled()) return;
    std::cout << "LOLLYPOP_TIMING " << event << "_ns=" << now_ns() << std::endl;
}

}  // namespace lollypop::timing
