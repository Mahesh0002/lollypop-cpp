/**
 * Lollypop C++ - BackendController Shard Internal Helpers
 * Private header for backend/src/ controller shards only.
 * Do not include outside backend/src/.
 */
#pragma once

#include "controller.hpp"
#include <json.hpp>

#include <chrono>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

namespace lollypop {

using json = nlohmann::json;

template <typename Alive>
void sleep_alive(const Alive& alive, int ms) {
    for (int waited = 0; waited < ms && alive->load(); waited += 10) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

inline std::string find_local_artwork(const std::string& file_path) {
    std::error_code ec;
    std::filesystem::path audio(file_path);
    if (!audio.has_parent_path()) return {};

    static const std::vector<std::string> names = {
        "cover.jpg", "cover.jpeg", "cover.png", "folder.jpg",
        "front.jpg", "front.png", "album.jpg", "album.png",
    };
    auto in_directory = [](const std::filesystem::path& dir) {
        std::error_code local_ec;
        if (!std::filesystem::is_directory(dir, local_ec)) return std::string{};
        for (const auto& name : names) {
            const auto candidate = dir / name;
            if (std::filesystem::is_regular_file(candidate, local_ec)) {
                return candidate.string();
            }
        }
        return std::string{};
    };

    if (auto found = in_directory(audio.parent_path()); !found.empty()) return found;
    return in_directory(audio.parent_path().parent_path());
}


} // namespace lollypop
