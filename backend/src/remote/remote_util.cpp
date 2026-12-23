#include "remote/remote_util.hpp"
#include <glib.h>
#include <algorithm>
#include <cctype>
#include <fstream>
namespace lollypop {
namespace {
std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}
}  // namespace
std::string url_host(const std::string& url) {
    auto scheme = url.find("://");
    if (scheme == std::string::npos) return {};
    std::string rest = url.substr(scheme + 3);
    auto end = rest.find_first_of(":/@?#");
    if (end == std::string::npos) return lower(rest);
    if (rest[end] == '@') {  // userinfo
        rest = rest.substr(end + 1);
        auto e2 = rest.find_first_of(":/?#");
        return lower(e2 == std::string::npos ? rest : rest.substr(0, e2));
    }
    return lower(rest.substr(0, end));
}
std::string redact_url(const std::string& url) {
    if (url.empty()) return {};
    auto scheme = url.find("://");
    if (scheme == std::string::npos) return "<redacted>";
    std::string rest = url.substr(scheme + 3);
    auto at = rest.find('@');
    if (at != std::string::npos) rest = rest.substr(at + 1);
    auto q = rest.find_first_of("?#");
    if (q != std::string::npos) rest = rest.substr(0, q);
    return url.substr(0, scheme + 3) + rest + "?<redacted>";
}
bool host_allowed(const std::string& url, const std::vector<std::string>& allowlist) {
    if (url.rfind("https://", 0) != 0) return false;
    std::string host = url_host(url);
    if (host.empty()) return false;
    for (const auto& entry : allowlist) {
        std::string e = lower(entry);
        if (!e.empty() && e[0] == '.' ) e = "*" + e;
        if (e == host) return true;
        if (e.rfind("*.", 0) == 0) {
            std::string suffix = e.substr(1);  // ".example.com"
            if (host.size() > suffix.size() &&
                host.compare(host.size() - suffix.size(), suffix.size(), suffix) == 0)
                return true;
        }
    }
    return false;
}
std::string sha256_of_bytes(const void* data, unsigned long len) {
    GChecksum* cs = g_checksum_new(G_CHECKSUM_SHA256);
    if (!cs) return {};
    g_checksum_update(cs, static_cast<const guint8*>(data), len);
    const gchar* digest = g_checksum_get_string(cs);
    std::string out = digest ? digest : "";
    g_checksum_free(cs);
    return out;
}
std::string md5_of_bytes(const void* data, unsigned long len) {
    GChecksum* cs = g_checksum_new(G_CHECKSUM_MD5);
    if (!cs) return {};
    g_checksum_update(cs, static_cast<const guint8*>(data), len);
    const gchar* digest = g_checksum_get_string(cs);
    std::string out = digest ? digest : "";
    g_checksum_free(cs);
    return out;
}
std::string sha256_of_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    GChecksum* cs = g_checksum_new(G_CHECKSUM_SHA256);
    if (!cs) return {};
    char buf[65536];
    while (in) {
        in.read(buf, sizeof(buf));
        std::streamsize n = in.gcount();
        if (n > 0) g_checksum_update(cs, reinterpret_cast<const guint8*>(buf), static_cast<gsize>(n));
    }
    const gchar* digest = g_checksum_get_string(cs);
    std::string out = digest ? digest : "";
    g_checksum_free(cs);
    return out;
}
}  // namespace lollypop
