#include "external_providers.hpp"
#include "external_providers_internal.hpp"
#include <json.hpp>

#include <algorithm>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace lollypop {

using json = nlohmann::json;

std::string ArtistInfoProvider::user_agent_ =
    "Lollypop-CPP/1.0 (https://github.com/lollypop-cpp)";
std::string ArtistInfoProvider::base_url_ =
    "https://en.wikipedia.org/api/rest_v1/page/summary";

namespace {
constexpr std::size_t kMaxArtistInfoCacheEntries = 256;

std::mutex artist_info_cache_mutex_;
std::map<std::string, std::optional<ArtistInfoProvider::BiographyResult>>
    artist_info_cache_;
// Insertion order for bounded FIFO eviction.
std::vector<std::string> artist_info_cache_order_;
} // namespace

void ArtistInfoProvider::set_user_agent(const std::string& ua) {
    user_agent_ = ua;
}

void ArtistInfoProvider::set_base_url(const std::string& url) {
    std::lock_guard<std::mutex> lock(artist_info_cache_mutex_);
    base_url_ = url;
    artist_info_cache_.clear();
    artist_info_cache_order_.clear();
}

std::optional<ArtistInfoProvider::BiographyResult>
ArtistInfoProvider::parse_biography(const std::string& json_body) {
    try {
        json j = json::parse(json_body);
        if (!j.is_object()) return std::nullopt;
        if (j.value("type", "") == "disambiguation") return std::nullopt;

        const auto extract = j.value("extract", "");
        if (extract.empty()) return std::nullopt;

        BiographyResult result;
        result.extract = extract;
        result.title = j.value("title", "");
        result.description = j.value("description", "");
        return result;
    } catch (const std::exception& e) {
        std::cerr << "ArtistInfoProvider: biography parse error: "
                  << e.what() << std::endl;
        return std::nullopt;
    }
}

std::optional<ArtistInfoProvider::BiographyResult>
ArtistInfoProvider::fetch_biography(const std::string& artist_name) {
    if (artist_name.empty()) return std::nullopt;

    {
        std::lock_guard<std::mutex> lock(artist_info_cache_mutex_);
        auto it = artist_info_cache_.find(artist_name);
        if (it != artist_info_cache_.end()) return it->second;
    }

    std::string title = artist_name;
    std::replace(title.begin(), title.end(), ' ', '_');
    const std::string url = base_url_ + "/" + url_encode(title);
    const CurlResponse response = http_get(url, user_agent_, 8);

    std::optional<BiographyResult> result;
    if (response.success) {
        result = parse_biography(response.data);
    } else {
        std::cerr << "ArtistInfoProvider: biography request failed for "
                  << artist_name << " (HTTP " << response.http_code << ")"
                  << std::endl;
    }

    {
        std::lock_guard<std::mutex> lock(artist_info_cache_mutex_);
        if (artist_info_cache_.size() >= kMaxArtistInfoCacheEntries &&
            artist_info_cache_.count(artist_name) == 0) {
            artist_info_cache_.erase(artist_info_cache_order_.front());
            artist_info_cache_order_.erase(artist_info_cache_order_.begin());
        }
        if (artist_info_cache_.count(artist_name) == 0) {
            artist_info_cache_order_.push_back(artist_name);
        }
        artist_info_cache_[artist_name] = result;
    }
    return result;
}

} // namespace lollypop
