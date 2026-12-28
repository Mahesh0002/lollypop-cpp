#include "external_providers.hpp"
#include "external_providers_internal.hpp"
#include <json.hpp>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace lollypop {

using json = nlohmann::json;

std::string ArtworkProvider::user_agent_ = "Lollypop-CPP/1.0 (https://github.com/lollypop-cpp)";
std::string ArtworkProvider::musicbrainz_url_ = "https://musicbrainz.org/ws/2";
std::string ArtworkProvider::coverartarchive_url_ = "https://coverartarchive.org";

void ArtworkProvider::set_user_agent(const std::string& ua) {
    user_agent_ = ua;
}

void ArtworkProvider::set_musicbrainz_url(const std::string& url) {
    musicbrainz_url_ = url;
}

void ArtworkProvider::set_coverartarchive_url(const std::string& url) {
    coverartarchive_url_ = url;
}

std::optional<std::string> ArtworkProvider::search_release_mbid(const std::string& artist, const std::string& album) {
    if (artist.empty() || album.empty()) return std::nullopt;

    std::ostringstream url;
    url << musicbrainz_url_ << "/release/?fmt=json&query=";
    url << "release:" << url_encode(album);
    url << "+AND+artist:" << url_encode(artist);
    url << "&limit=1";

    CurlResponse response = http_get(url.str(), user_agent_, 15);
    if (!response.success || response.data.empty()) return std::nullopt;

    try {
        json j = json::parse(response.data);
        if (j.contains("releases") && j["releases"].is_array() && !j["releases"].empty()) {
            return j["releases"][0].value("id", "");
        }
    } catch (const std::exception& e) {
        std::cerr << "ExternalProviders: release search parse error: " << e.what() << std::endl;
    }
    return std::nullopt;
}

std::optional<std::string> ArtworkProvider::search_artist_mbid(const std::string& artist) {
    if (artist.empty()) return std::nullopt;

    std::ostringstream url;
    url << musicbrainz_url_ << "/artist/?fmt=json&query=";
    url << "artist:" << url_encode(artist);
    url << "&limit=1";

    CurlResponse response = http_get(url.str(), user_agent_, 15);
    if (!response.success || response.data.empty()) return std::nullopt;

    try {
        json j = json::parse(response.data);
        if (j.contains("artists") && j["artists"].is_array() && !j["artists"].empty()) {
            return j["artists"][0].value("id", "");
        }
    } catch (const std::exception& e) {
        std::cerr << "ExternalProviders: artist search parse error: " << e.what() << std::endl;
    }
    return std::nullopt;
}

namespace {
// Cover Art Archive may omit "types" or send an empty array; never index [0]
// unchecked. Falls back when the field is missing, empty, or blank.
std::string first_image_type(const json& img, const char* fallback) {
    const auto types = img.value("types", std::vector<std::string>{});
    return (!types.empty() && !types.front().empty()) ? types.front()
                                                     : std::string(fallback);
}
}  // namespace

std::optional<ArtworkProvider::ArtworkResult> ArtworkProvider::parse_cover_art_for_release(
    const std::string& json_body, const std::string& release_mbid) {
    try {
        json j = json::parse(json_body);
        if (!j.contains("images") || !j["images"].is_array() || j["images"].empty()) {
            return std::nullopt;
        }

        // Prefer front cover, then any image
        ArtworkResult best;
        for (const auto& img : j["images"]) {
            const std::string type = first_image_type(img, "");
            const bool front = img.value("front", false);
            const int width = img.value("width", 0);
            const int height = img.value("height", 0);

            std::string image_url;
            if (img.contains("image") && !img["image"].is_null()) {
                image_url = img["image"].get<std::string>();
            } else {
                image_url = coverartarchive_url_ + "/release/" + release_mbid + "/" + img.value("id", "");
            }

            ArtworkResult result;
            result.url = image_url;
            result.mime_type = img.value("mime_type", "image/jpeg");
            result.type = front ? "front" : type;
            result.width = width;
            result.height = height;

            if (front || best.url.empty()) {
                best = result;
                if (front) break;
            }
        }

        if (!best.url.empty()) return best;
    } catch (const std::exception& e) {
        std::cerr << "ExternalProviders: cover art parse error: " << e.what() << std::endl;
    }
    return std::nullopt;
}

std::optional<ArtworkProvider::ArtworkResult> ArtworkProvider::get_cover_art_for_release(const std::string& release_mbid) {
    if (release_mbid.empty()) return std::nullopt;

    std::ostringstream url;
    url << coverartarchive_url_ << "/release/" << release_mbid;

    CurlResponse response = http_get(url.str(), user_agent_, 15);
    if (!response.success || response.data.empty()) return std::nullopt;
    return parse_cover_art_for_release(response.data, release_mbid);
}

std::optional<ArtworkProvider::ArtworkResult> ArtworkProvider::parse_cover_art_for_artist(
    const std::string& json_body, const std::string& artist_mbid) {
    try {
        json j = json::parse(json_body);
        if (!j.contains("images") || !j["images"].is_array() || j["images"].empty()) {
            return std::nullopt;
        }

        ArtworkResult best;
        for (const auto& img : j["images"]) {
            std::string image_url;
            if (img.contains("image") && !img["image"].is_null()) {
                image_url = img["image"].get<std::string>();
            } else {
                image_url = coverartarchive_url_ + "/artist/" + artist_mbid + "/" + img.value("id", "");
            }

            ArtworkResult result;
            result.url = image_url;
            result.mime_type = img.value("mime_type", "image/jpeg");
            result.type = first_image_type(img, "artist");
            result.width = img.value("width", 0);
            result.height = img.value("height", 0);

            if (best.url.empty()) best = result;
        }

        if (!best.url.empty()) return best;
    } catch (const std::exception& e) {
        std::cerr << "ExternalProviders: artist cover art parse error: " << e.what() << std::endl;
    }
    return std::nullopt;
}

std::optional<ArtworkProvider::ArtworkResult> ArtworkProvider::get_cover_art_for_artist(const std::string& artist_mbid) {
    if (artist_mbid.empty()) return std::nullopt;

    std::ostringstream url;
    url << coverartarchive_url_ << "/artist/" << artist_mbid;

    CurlResponse response = http_get(url.str(), user_agent_, 15);
    if (!response.success || response.data.empty()) return std::nullopt;
    return parse_cover_art_for_artist(response.data, artist_mbid);
}

std::optional<ArtworkProvider::ArtworkResult> ArtworkProvider::fetch_album_artwork(const std::string& musicbrainz_release_id) {
    return get_cover_art_for_release(musicbrainz_release_id);
}

std::optional<ArtworkProvider::ArtworkResult> ArtworkProvider::fetch_album_artwork_by_name(const std::string& artist, const std::string& album) {
    auto mbid = search_release_mbid(artist, album);
    if (!mbid) return std::nullopt;
    return get_cover_art_for_release(*mbid);
}

std::optional<ArtworkProvider::ArtworkResult> ArtworkProvider::fetch_artist_artwork(const std::string& musicbrainz_artist_id) {
    return get_cover_art_for_artist(musicbrainz_artist_id);
}

std::optional<ArtworkProvider::ArtworkResult> ArtworkProvider::fetch_artist_artwork_by_name(const std::string& artist) {
    auto mbid = search_artist_mbid(artist);
    if (!mbid) return std::nullopt;
    return get_cover_art_for_artist(*mbid);
}

bool ArtworkProvider::is_valid_image_header(const unsigned char* header,
                                           std::size_t size) {
    if (!header) return false;
    // PNG: 89 50 4E 47
    if (size >= 4 && header[0] == 0x89 && header[1] == 'P' && header[2] == 'N' &&
        header[3] == 'G')
        return true;
    // JPEG: FF D8 FF
    if (size >= 3 && header[0] == 0xFF && header[1] == 0xD8 && header[2] == 0xFF)
        return true;
    // GIF: GIF87a or GIF89a
    if (size >= 4 && header[0] == 'G' && header[1] == 'I' && header[2] == 'F' &&
        header[3] == '8')
        return true;
    // WebP: "RIFF" + 4 size bytes + "WEBP" (needs all 12 bytes)
    if (size >= 12 && header[0] == 'R' && header[1] == 'I' && header[2] == 'F' &&
        header[3] == 'F' && header[8] == 'W' && header[9] == 'E' &&
        header[10] == 'B' && header[11] == 'P')
        return true;
    return false;
}

std::string ArtworkProvider::download_artwork(const std::string& url, const std::string& cache_dir, const std::string& key) {
    if (url.empty() || cache_dir.empty()) return "";

    std::error_code ec;
    std::filesystem::create_directories(cache_dir, ec);
    if (ec) {
        std::cerr << "ExternalProviders: cannot create cache dir " << cache_dir << ": " << ec.message() << std::endl;
        return "";
    }

    // Determine extension from URL or content-type
    std::string ext = ".jpg";
    if (url.find(".png") != std::string::npos) ext = ".png";
    else if (url.find(".gif") != std::string::npos) ext = ".gif";
    else if (url.find(".webp") != std::string::npos) ext = ".webp";

    std::string file_path = cache_dir + "/" + key + ext;

    CurlResponse response = http_download(url, file_path, user_agent_);
    if (!response.success) {
        std::error_code rm_ec;
        std::filesystem::remove(file_path, rm_ec);
        return "";
    }

    // Verify it's actually an image by checking magic bytes. Read at least
    // 12 bytes so the WebP RIFF....WEBP signature can be checked (EXT-2).
    std::ifstream check(file_path, std::ios::binary);
    unsigned char header[12];
    check.read(reinterpret_cast<char*>(header), sizeof(header));
    const bool valid = is_valid_image_header(
        header, static_cast<std::size_t>(check.gcount()));
    check.close();

    if (!valid) {
        std::cerr << "ExternalProviders: downloaded file is not a valid image" << std::endl;
        std::error_code rm_ec;
        std::filesystem::remove(file_path, rm_ec);
        return "";
    }

    return file_path;
}

} // namespace lollypop
