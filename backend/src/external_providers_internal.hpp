/**
 * Private header for backend/src/ provider shards only. Do not include outside backend/src/.
 */

#pragma once

#include <curl/curl.h>
#include <cstdio>
#include <iostream>
#include <string>

namespace lollypop {

struct CurlResponse {
    std::string data;
    long http_code = 0;
    std::string content_type;
    bool success = false;
};

inline size_t write_callback(void* contents, size_t size, size_t nmemb, CurlResponse* response) {
    size_t total = size * nmemb;
    response->data.append(static_cast<char*>(contents), total);
    return total;
}

inline size_t header_callback(void* contents, size_t size, size_t nmemb, CurlResponse* response) {
    size_t total = size * nmemb;
    std::string header(static_cast<char*>(contents), total);
    if (header.rfind("Content-Type:", 0) == 0) {
        response->content_type = header.substr(13);
        // Trim whitespace
        auto start = response->content_type.find_first_not_of(" \t\r\n");
        auto end = response->content_type.find_last_not_of(" \t\r\n");
        if (start != std::string::npos && end != std::string::npos) {
            response->content_type = response->content_type.substr(start, end - start + 1);
        }
    }
    return total;
}

inline CurlResponse http_get(const std::string& url, const std::string& user_agent, int timeout_seconds = 10) {
    CurlResponse response;
    CURL* curl = curl_easy_init();
    if (!curl) return response;

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_callback);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &response);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, user_agent.c_str());
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout_seconds);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "gzip, deflate");
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);

    CURLcode res = curl_easy_perform(curl);
    if (res == CURLE_OK) {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response.http_code);
        response.success = (response.http_code == 200);
    } else {
        std::cerr << "ExternalProviders: curl error: " << curl_easy_strerror(res) << " for " << url << std::endl;
    }
    curl_easy_cleanup(curl);
    return response;
}

inline CurlResponse http_download(const std::string& url, const std::string& file_path, const std::string& user_agent, int timeout_seconds = 30) {
    CurlResponse response;
    CURL* curl = curl_easy_init();
    if (!curl) return response;

    FILE* fp = std::fopen(file_path.c_str(), "wb");
    if (!fp) {
        std::cerr << "ExternalProviders: cannot open " << file_path << " for writing" << std::endl;
        curl_easy_cleanup(curl);
        return response;
    }

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, nullptr);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, fp);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_callback);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &response);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, user_agent.c_str());
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout_seconds);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "gzip, deflate");
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);

    CURLcode res = curl_easy_perform(curl);
    if (res == CURLE_OK) {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response.http_code);
        response.success = (response.http_code == 200);
    } else {
        std::cerr << "ExternalProviders: download error: " << curl_easy_strerror(res) << " for " << url << std::endl;
    }
    std::fclose(fp);
    curl_easy_cleanup(curl);
    return response;
}

inline std::string url_encode(const std::string& value) {
    CURL* curl = curl_easy_init();
    if (!curl) return value;
    char* encoded = curl_easy_escape(curl, value.c_str(), static_cast<int>(value.size()));
    std::string result = encoded ? encoded : value;
    curl_free(encoded);
    curl_easy_cleanup(curl);
    return result;
}

} // namespace lollypop
