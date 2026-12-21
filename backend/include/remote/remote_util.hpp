#pragma once
#include <string>
#include <vector>
namespace lollypop {
// [NEW] Redact query string and any userinfo from a URL for logging.
// Returns scheme://host/path with "…" replacing secrets; never throws.
std::string redact_url(const std::string& url);
// True iff url is https and host is in the allowlist (exact or *.suffix match).
bool host_allowed(const std::string& url, const std::vector<std::string>& allowlist);
std::string url_host(const std::string& url);
// SHA-256 hex of a file, empty on error. Uses GLib GChecksum.
std::string sha256_of_file(const std::string& path);
std::string sha256_of_bytes(const void* data, unsigned long len);
std::string md5_of_bytes(const void* data, unsigned long len);
}  // namespace lollypop
