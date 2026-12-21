#include "remote/s3_presigner.hpp"
#include <glib.h>
#include <algorithm>
#include <cstdio>
#include <ctime>
#include <utility>
namespace lollypop {
namespace {
std::array<unsigned char, 32> sha256_once(const std::vector<unsigned char>& data) {
    GChecksum* cs = g_checksum_new(G_CHECKSUM_SHA256);
    g_checksum_update(cs, data.data(), data.size());
    std::array<unsigned char, 32> out{};
    gsize len = out.size();
    g_checksum_get_digest(cs, out.data(), &len);
    g_checksum_free(cs);
    return out;
}
bool unreserved(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
           c == '-' || c == '_' || c == '.' || c == '~';
}
}  // namespace
std::array<unsigned char, 20> hmac_sha1(const unsigned char* key, unsigned long key_len,
                                       const void* data, unsigned long len) {
    constexpr unsigned long kBlock = 64;
    std::vector<unsigned char> k(key, key + key_len);
    if (k.size() > kBlock) {
        GChecksum* cs = g_checksum_new(G_CHECKSUM_SHA1);
        g_checksum_update(cs, k.data(), k.size());
        std::array<unsigned char, 20> hashed{};
        gsize out_len = hashed.size();
        g_checksum_get_digest(cs, hashed.data(), &out_len);
        g_checksum_free(cs);
        k.assign(hashed.begin(), hashed.end());
    }
    k.resize(kBlock, 0);
    std::vector<unsigned char> inner;
    inner.reserve(kBlock + len);
    for (unsigned long i = 0; i < kBlock; ++i)
        inner.push_back(static_cast<unsigned char>(k[i] ^ 0x36));
    inner.insert(inner.end(), static_cast<const unsigned char*>(data),
                 static_cast<const unsigned char*>(data) + len);
    GChecksum* cs = g_checksum_new(G_CHECKSUM_SHA1);
    g_checksum_update(cs, inner.data(), inner.size());
    std::array<unsigned char, 20> inner_hash{};
    gsize len20 = inner_hash.size();
    g_checksum_get_digest(cs, inner_hash.data(), &len20);
    g_checksum_free(cs);
    std::vector<unsigned char> outer;
    outer.reserve(kBlock + inner_hash.size());
    for (unsigned long i = 0; i < kBlock; ++i)
        outer.push_back(static_cast<unsigned char>(k[i] ^ 0x5c));
    outer.insert(outer.end(), inner_hash.begin(), inner_hash.end());
    GChecksum* cs2 = g_checksum_new(G_CHECKSUM_SHA1);
    g_checksum_update(cs2, outer.data(), outer.size());
    std::array<unsigned char, 20> out{};
    gsize out_len2 = out.size();
    g_checksum_get_digest(cs2, out.data(), &out_len2);
    g_checksum_free(cs2);
    return out;
}

std::array<unsigned char, 32> sha256_bytes(const void* data, unsigned long len) {
    GChecksum* cs = g_checksum_new(G_CHECKSUM_SHA256);
    g_checksum_update(cs, static_cast<const guint8*>(data), len);
    std::array<unsigned char, 32> out{};
    gsize out_len = out.size();
    g_checksum_get_digest(cs, out.data(), &out_len);
    g_checksum_free(cs);
    return out;
}
std::array<unsigned char, 32> hmac_sha256(const unsigned char* key, unsigned long key_len,
                                          const void* data, unsigned long len) {
    constexpr unsigned long kBlock = 64;
    std::vector<unsigned char> k(key, key + key_len);
    if (k.size() > kBlock) {
        auto hashed = sha256_bytes(k.data(), k.size());
        k.assign(hashed.begin(), hashed.end());
    }
    k.resize(kBlock, 0);
    std::vector<unsigned char> inner;
    inner.reserve(kBlock + len);
    for (unsigned long i = 0; i < kBlock; ++i)
        inner.push_back(static_cast<unsigned char>(k[i] ^ 0x36));
    inner.insert(inner.end(), static_cast<const unsigned char*>(data),
                 static_cast<const unsigned char*>(data) + len);
    auto inner_hash = sha256_bytes(inner.data(), inner.size());
    std::vector<unsigned char> outer;
    outer.reserve(kBlock + inner_hash.size());
    for (unsigned long i = 0; i < kBlock; ++i)
        outer.push_back(static_cast<unsigned char>(k[i] ^ 0x5c));
    outer.insert(outer.end(), inner_hash.begin(), inner_hash.end());
    return sha256_bytes(outer.data(), outer.size());
}
std::string hex_lower(const unsigned char* data, unsigned long len) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (unsigned long i = 0; i < len; ++i) {
        out += digits[data[i] >> 4];
        out += digits[data[i] & 0xF];
    }
    return out;
}
std::string uri_encode(const std::string& value, bool encode_slash) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : value) {
        if (unreserved(c) || (!encode_slash && c == '/')) {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 0xF];
        }
    }
    return out;
}
std::optional<std::string> presign_get_url_at(const PresignRequest& req,
                                              std::chrono::system_clock::time_point now) {
    if (req.endpoint.empty() || req.bucket.empty() || req.key.empty() ||
        req.access_key_id.empty() || req.secret_access_key.empty() ||
        req.expires_seconds <= 0) {
        return std::nullopt;
    }
    if (req.endpoint.rfind("https://", 0) != 0) return std::nullopt;
    std::string endpoint = req.endpoint;
    while (!endpoint.empty() && endpoint.back() == '/') endpoint.pop_back();
    {
        auto scheme_end = endpoint.find("://");
        std::string rest = endpoint.substr(scheme_end + 3);
        if (rest.find('/') != std::string::npos) return std::nullopt;
        if (rest.empty()) return std::nullopt;
    }
    // HF S3 frontend accepts SigV2 presigned URLs (the form AWS CLI v1
    // generates for this endpoint; verified in the feasibility spike).
    // SigV4 presigned URLs were rejected with 403 by the same endpoint.
    auto expires = std::chrono::system_clock::to_time_t(now) + req.expires_seconds;
    std::string resource = "/" + req.bucket + "/" + req.key;
    std::string string_to_sign = "GET\n\n\n" + std::to_string(expires) + "\n" + resource;
    auto digest = hmac_sha1(reinterpret_cast<const unsigned char*>(req.secret_access_key.data()),
                            req.secret_access_key.size(), string_to_sign.data(),
                            string_to_sign.size());
    gchar* b64 = g_base64_encode(digest.data(), static_cast<gsize>(digest.size()));
    std::string signature = b64 ? b64 : "";
    g_free(b64);
    std::string canonical_uri = "/" + uri_encode(req.bucket, true) + "/" +
                                uri_encode(req.key, false);
    return endpoint + canonical_uri + "?AWSAccessKeyId=" + uri_encode(req.access_key_id, true) +
           "&Expires=" + std::to_string(expires) +
           "&Signature=" + uri_encode(signature, true);
}
std::optional<std::string> presign_get_url(const PresignRequest& req) {
    return presign_get_url_at(req, std::chrono::system_clock::now());
}
}  // namespace lollypop
