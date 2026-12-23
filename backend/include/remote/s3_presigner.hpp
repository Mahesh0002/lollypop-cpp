#pragma once
#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>
namespace lollypop {
// [NEW] Minimal SigV2/SigV4 presigner for S3-compatible GET URLs.
// HF Buckets endpoint accepts SigV2 presigned URLs; SigV4 presigns were rejected (spike-verified).
// Generic AWS S3 endpoints require SigV4. Auto mode selects based on endpoint.
// HMAC-SHA256 is built on GLib GChecksum; no OpenSSL dependency.
enum class S3SignMode { Auto, SigV2, SigV4 };
std::array<unsigned char, 32> sha256_bytes(const void* data, unsigned long len);
std::array<unsigned char, 20> hmac_sha1(const unsigned char* key, unsigned long key_len,
                                        const void* data, unsigned long len);
std::array<unsigned char, 32> hmac_sha256(const unsigned char* key, unsigned long key_len,
                                          const void* data, unsigned long len);
std::string hex_lower(const unsigned char* data, unsigned long len);
std::string uri_encode(const std::string& value, bool encode_slash);
struct PresignRequest {
    std::string endpoint;       // e.g. https://Lord731095.s3.hf.co
    std::string bucket;
    std::string key;            // object key, may contain '/'
    std::string access_key_id;
    std::string secret_access_key;
    std::string region = "us-east-1";
    int expires_seconds = 900;
    S3SignMode sign_mode = S3SignMode::Auto;
};
// Presign at an explicit time (deterministic tests). Nullopt on bad input.
std::optional<std::string> presign_get_url_at(const PresignRequest& req,
                                              std::chrono::system_clock::time_point now);
std::optional<std::string> presign_get_url(const PresignRequest& req);
}  // namespace lollypop
