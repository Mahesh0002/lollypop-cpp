#include "external_providers.hpp"
#include "external_providers_internal.hpp"
#include <json.hpp>

#include <cstdlib>
#include <iostream>
#include <regex>
#include <sstream>
#include <string>

namespace lollypop {

using json = nlohmann::json;

std::string LyricsProvider::user_agent_ = "Lollypop-CPP/1.0 (https://github.com/lollypop-cpp)";
std::string LyricsProvider::base_url_ = "https://lrclib.net/api";

void LyricsProvider::set_user_agent(const std::string& ua) {
    user_agent_ = ua;
}

void LyricsProvider::set_base_url(const std::string& url) {
    base_url_ = url;
}

static std::string strip_lrclib_title(const std::string& title) {
    if (title.empty()) return title;
    std::string s = title;
    // Remove (feat ...), (ft ...), [feat ...], [ft ...]
    {
        static const std::regex re_feat(R"(\s*[\(\[]\s*(feat\.?|ft\.?).*?[\)\]]\s*$)",
                                        std::regex::icase);
        s = std::regex_replace(s, re_feat, "");
    }
    // Remove trailing " - ..." suffix (common in remasters)
    {
        auto pos = s.rfind(" - ");
        if (pos != std::string::npos && pos > 0) {
            s = s.substr(0, pos);
        }
    }
    // Trim
    auto start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return title;
    auto end = s.find_last_not_of(" \t\r\n");
    s = s.substr(start, end - start + 1);
    return s.empty() ? title : s;
}

static bool lrclib_is_instrumental(const json& item) {
    if (!item.contains("instrumental") || item["instrumental"].is_null()) return false;
    auto& inst = item["instrumental"];
    if (inst.is_boolean()) return inst.get<bool>();
    if (inst.is_string()) return inst.get<std::string>() == "true";
    return false;
}

static std::string lrclib_pick_from_items(const json& results, int duration) {
    if (!results.is_array() || results.empty()) return "";

    const auto js_string = [](const json& obj, const char* key) -> std::string {
        if (obj.contains(key) && !obj[key].is_null() && obj[key].is_string()) {
            return obj[key].get<std::string>();
        }
        return "";
    };
    const auto js_int = [](const json& obj, const char* key) -> int {
        if (obj.contains(key) && !obj[key].is_null() && obj[key].is_number_integer()) {
            return obj[key].get<int>();
        }
        if (obj.contains(key) && !obj[key].is_null() && obj[key].is_number()) {
            return static_cast<int>(obj[key].get<double>());
        }
        return 0;
    };

    // First pass: synced candidates, prefer duration match
    std::string best_synced;
    int best_diff = 1000000;
    std::string any_synced;
    std::string best_unsynced;

    for (const auto& item : results) {
        if (lrclib_is_instrumental(item)) continue;

        std::string synced = js_string(item, "syncedLyrics");
        std::string unsynced = js_string(item, "plainLyrics");
        int dur = js_int(item, "duration");

        if (!synced.empty()) {
            if (synced.find('[') == std::string::npos || synced.find(']') == std::string::npos) {
                synced.clear();
            }
        }
        if (!synced.empty()) {
            if (any_synced.empty()) any_synced = synced;
            if (duration > 0 && dur > 0) {
                int diff = std::abs(dur - duration);
                if (diff < best_diff) {
                    best_diff = diff;
                    best_synced = synced;
                }
            }
        }
        if (!unsynced.empty() && best_unsynced.empty()) {
            best_unsynced = unsynced;
        }
    }

    if (!best_synced.empty() && (duration <= 0 || best_diff <= 20)) {
        return best_synced;
    }
    if (!any_synced.empty()) return any_synced;
    return best_unsynced;
}

std::string LyricsProvider::fetch_lyrics(const std::string& artist, const std::string& title,
                                          const std::string& album, int duration) {
    if (artist.empty() || title.empty()) return "";

    const std::string clean_title = strip_lrclib_title(title);

    // 1) Exact /get first (track_name, artist_name, album_name, duration)
    {
        std::ostringstream url;
        url << base_url_ << "/get?";
        url << "track_name=" << url_encode(clean_title);
        url << "&artist_name=" << url_encode(artist);
        if (!album.empty()) {
            url << "&album_name=" << url_encode(album);
        }
        if (duration > 0) {
            url << "&duration=" << duration;
        }
        CurlResponse response = http_get(url.str(), user_agent_, 8);
        if (response.success && !response.data.empty()) {
            try {
                json item = json::parse(response.data);
                if (!item.is_null() && item.is_object()) {
                    if (!lrclib_is_instrumental(item)) {
                        std::string synced;
                        if (item.contains("syncedLyrics") && !item["syncedLyrics"].is_null() &&
                            item["syncedLyrics"].is_string()) {
                            synced = item["syncedLyrics"].get<std::string>();
                        }
                        if (!synced.empty() && synced.find('[') != std::string::npos &&
                            synced.find(']') != std::string::npos) {
                            return synced;
                        }
                        if (item.contains("plainLyrics") && !item["plainLyrics"].is_null() &&
                            item["plainLyrics"].is_string()) {
                            std::string plain = item["plainLyrics"].get<std::string>();
                            if (!plain.empty()) return plain;
                        }
                    } else {
                        return "";  // Instrumental
                    }
                }
            } catch (const std::exception& e) {
                std::cerr << "ExternalProviders: lyrics /get parse error: " << e.what() << std::endl;
            }
        } else {
            // 404 or other: fall through to search
        }
    }

    // 2) Search fallback: q="artist title"
    {
        std::ostringstream q;
        q << artist << " " << clean_title;
        std::ostringstream url;
        url << base_url_ << "/search?q=" << url_encode(q.str());

        CurlResponse response = http_get(url.str(), user_agent_, 8);
        if (!response.success || response.data.empty()) {
            return "";
        }
        try {
            json results = json::parse(response.data);
            return lrclib_pick_from_items(results, duration);
        } catch (const std::exception& e) {
            std::cerr << "ExternalProviders: lyrics search parse error: " << e.what() << std::endl;
            return "";
        }
    }
}

} // namespace lollypop
