#include "external_providers.hpp"
#include "external_providers_internal.hpp"
#include <json.hpp>

#include <algorithm>
#include <cctype>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>

namespace lollypop {

using json = nlohmann::json;

std::string iTunesProvider::user_agent_ = "Lollypop-CPP/1.0 (https://github.com/lollypop-cpp)";
std::string iTunesProvider::base_url_ = "https://itunes.apple.com/search";

void iTunesProvider::set_user_agent(const std::string& ua) {
    user_agent_ = ua;
}

void iTunesProvider::set_base_url(const std::string& url) {
    base_url_ = url;
}

namespace {

// Parse a single iTunes search result item into a MetadataResult.
std::optional<iTunesProvider::MetadataResult> parse_itunes_result(const json& item) {
    if (!item.is_object()) return std::nullopt;

    std::string wrapper_type = item.value("wrapperType", "");
    // Only accept collections (albums) or tracks (songs).
    if (wrapper_type != "collection" && wrapper_type != "track") return std::nullopt;

    iTunesProvider::MetadataResult result;

    result.artist = item.value("artistName", "");
    result.album = item.value("collectionName", "");
    result.title = item.value("trackName", "");
    if (result.title.empty()) result.title = item.value("collectionName", "");
    result.genre = item.value("primaryGenreName", "");

    // iTunes Search API usually only returns artworkUrl100. Apple's CDN
    // accepts a larger size token and clamps to the source's max. Request a
    // very large size so we get the highest-resolution artwork available,
    // with smaller URLs as fallbacks.
    result.artwork_url_100 = item.value("artworkUrl100", "");
    result.artwork_url_600 = item.value("artworkUrl600", "");

    auto with_size = [](std::string url, int size) {
        const std::string wanted = std::to_string(size) + "x" +
                                   std::to_string(size) + "bb";
        for (const char* token : {"100x100bb", "600x600bb", "1200x1200bb", "10000x10000bb"}) {
            const auto pos = url.find(token);
            if (pos != std::string::npos) {
                url.replace(pos, std::string(token).size(), wanted);
                return url;
            }
        }
        return url;
    };

    constexpr int kMaxArtworkSize = 10000;
    result.artwork_url_max = with_size(
        !result.artwork_url_600.empty() ? result.artwork_url_600
                                        : result.artwork_url_100,
        kMaxArtworkSize);
    if (result.artwork_url_max.empty() ||
        result.artwork_url_max.find(std::to_string(kMaxArtworkSize) + "x" +
                                     std::to_string(kMaxArtworkSize) + "bb") ==
            std::string::npos) {
        result.artwork_url_max = with_size(result.artwork_url_100, 1200);
    }
    if (result.artwork_url_600.empty()) {
        result.artwork_url_600 = with_size(result.artwork_url_100, 600);
    }
    result.artwork_url = !result.artwork_url_max.empty() ? result.artwork_url_max
                         : (!result.artwork_url_600.empty() ? result.artwork_url_600
                                                            : result.artwork_url_100);

    // year from releaseDate (ISO 8601: "2020-01-01T00:00:00Z")
    std::string release_date = item.value("releaseDate", "");
    if (release_date.size() >= 4) {
        try {
            result.year = std::stoi(release_date.substr(0, 4));
        } catch (...) {
            result.year = 0;
        }
    }

    // track / disc numbers (meaningful for tracks)
    if (item.contains("trackNumber") && !item["trackNumber"].is_null()) {
        result.track_number = item["trackNumber"].get<int>();
    }
    if (item.contains("discNumber") && !item["discNumber"].is_null()) {
        result.disc_number = item["discNumber"].get<int>();
    }

    // Require at least an artist name to be useful.
    if (result.artist.empty()) return std::nullopt;
    return result;
}

// Case-insensitive contains check.
bool icontains(const std::string& haystack, const std::string& needle) {
    if (needle.empty()) return true;
    std::string h = haystack;
    std::string n = needle;
    std::transform(h.begin(), h.end(), h.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    std::transform(n.begin(), n.end(), n.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return h.find(n) != std::string::npos;
}

} // anonymous namespace

std::optional<iTunesProvider::MetadataResult> iTunesProvider::search_album(
    const std::string& artist, const std::string& album) {
    if (artist.empty() && album.empty()) return std::nullopt;

    std::ostringstream url;
    url << base_url_ << "?";
    url << "term=" << url_encode(artist + " " + album);
    url << "&entity=album";
    url << "&limit=5";

    CurlResponse response = http_get(url.str(), user_agent_, 15);
    if (!response.success || response.data.empty()) return std::nullopt;

    try {
        json j = json::parse(response.data);
        if (!j.contains("results") || !j["results"].is_array()) return std::nullopt;

        // Score results: prefer matches on artist + album, then artist only.
        std::optional<MetadataResult> best;
        int best_score = -1;
        for (const auto& item : j["results"]) {
            auto parsed = parse_itunes_result(item);
            if (!parsed) continue;

            int score = 0;
            if (!artist.empty() && icontains(parsed->artist, artist)) score += 2;
            if (!album.empty() && icontains(parsed->album, album)) score += 2;
            if (!parsed->artwork_url.empty()) score += 1;  // prefer results with artwork

            if (score > best_score) {
                best_score = score;
                best = std::move(*parsed);
            }
        }
        return best;
    } catch (const std::exception& e) {
        std::cerr << "iTunesProvider: album search parse error: " << e.what() << std::endl;
    }
    return std::nullopt;
}

std::optional<iTunesProvider::MetadataResult> iTunesProvider::search_track(
    const std::string& artist, const std::string& title) {
    if (artist.empty() && title.empty()) return std::nullopt;

    std::ostringstream url;
    url << base_url_ << "?";
    url << "term=" << url_encode(artist + " " + title);
    url << "&entity=song";
    url << "&limit=5";

    CurlResponse response = http_get(url.str(), user_agent_, 15);
    if (!response.success || response.data.empty()) return std::nullopt;

    try {
        json j = json::parse(response.data);
        if (!j.contains("results") || !j["results"].is_array()) return std::nullopt;

        std::optional<MetadataResult> best;
        int best_score = -1;
        for (const auto& item : j["results"]) {
            auto parsed = parse_itunes_result(item);
            if (!parsed) continue;

            int score = 0;
            if (!artist.empty() && icontains(parsed->artist, artist)) score += 2;
            if (!title.empty() && icontains(parsed->title, title)) score += 2;
            if (!parsed->artwork_url.empty()) score += 1;

            if (score > best_score) {
                best_score = score;
                best = std::move(*parsed);
            }
        }
        return best;
    } catch (const std::exception& e) {
        std::cerr << "iTunesProvider: track search parse error: " << e.what() << std::endl;
    }
    return std::nullopt;
}

std::string iTunesProvider::download_artwork(const std::string& url,
                                              const std::string& cache_dir,
                                              const std::string& key) {
    return ArtworkProvider::download_artwork(url, cache_dir, key);
}

} // namespace lollypop
