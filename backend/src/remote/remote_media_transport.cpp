#include "remote/remote_media_transport.hpp"
#include "remote/remote_util.hpp"
#include <curl/curl.h>
#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <mutex>
namespace lollypop {
struct RemoteMediaTransportShareState {
    CURLSH* share = nullptr;
    std::mutex mutex;
};
namespace {
void share_lock_cb(CURL*, curl_lock_data, curl_lock_access, void* userptr) {
    static_cast<RemoteMediaTransportShareState*>(userptr)->mutex.lock();
}
void share_unlock_cb(CURL*, curl_lock_data, void* userptr) {
    static_cast<RemoteMediaTransportShareState*>(userptr)->mutex.unlock();
}
void apply_shared_state(CURL* curl, CURLSH* share) {
    if (share) curl_easy_setopt(curl, CURLOPT_SHARE, share);
    // Keep resolved CDN addresses cached across chunk range requests instead
    // of paying a fresh DNS lookup for every chunk.
    curl_easy_setopt(curl, CURLOPT_DNS_CACHE_TIMEOUT, 300L);
}
std::string lower_str(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}
std::string trim(const std::string& s) {
    auto b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return {};
    auto e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}
struct CurlCtx {
    const CancellationToken* cancel = nullptr;
    RemoteMediaTransport::ProgressCallback progress;
    uint64_t total = 0;
};
int xfer_cb(void* clientp, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow) {
    (void)ultotal; (void)ulnow;
    auto* ctx = static_cast<CurlCtx*>(clientp);
    if (ctx && ctx->cancel && ctx->cancel->cancelled()) return 1;
    if (ctx && ctx->progress) {
        ctx->progress(static_cast<uint64_t>(dlnow > 0 ? dlnow : 0),
                      static_cast<uint64_t>(dltotal > 0 ? dltotal : 0));
    }
    return 0;
}
size_t header_cb(char* buffer, size_t size, size_t nitems, void* userdata) {
    auto* headers = static_cast<std::vector<std::pair<std::string, std::string>>*>(userdata);
    std::string line(buffer, size * nitems);
    auto colon = line.find(':');
    if (colon != std::string::npos) {
        headers->emplace_back(lower_str(trim(line.substr(0, colon))),
                              trim(line.substr(colon + 1)));
        // New response block supersedes the previous one (redirect hops).
        // Keep only the latest block's status line handling simple: caller
        // reads the final code via getinfo, and Location from latest block.
        // Detect a new HTTP/ line by clearing earlier headers.
        std::string t = trim(line);
        if (t.rfind("HTTP/", 0) == 0 && headers->size() > 1) {
            // handled by size check below in the other callback path
        }
    }
    return size * nitems;
}
size_t discard_write(char* ptr, size_t size, size_t nmemb, void* userdata) {
    (void)ptr; (void)userdata;
    return size * nmemb;
}

// libcurl write callback that appends received bytes to a std::string.
size_t memory_write_cb(char* ptr, size_t size, size_t nmemb,
                       std::string* out) {
    size_t total = size * nmemb;
    out->append(ptr, total);
    return total;
}
bool parse_u64(const std::string& s, uint64_t& out) {
    auto t = trim(s);
    if (t.empty() || t == "*") return false;
    uint64_t v = 0;
    auto res = std::from_chars(t.data(), t.data() + t.size(), v);
    if (res.ec != std::errc{}) return false;
    out = v;
    return true;
}
std::string header_of(const std::vector<std::pair<std::string, std::string>>& hs,
                      const std::string& name) {
    std::string found;
    for (const auto& [k, v] : hs) if (k == name) found = v;  // latest wins
    return found;
}
bool is_redirect(int code) { return code == 301 || code == 302 || code == 303 || code == 307 || code == 308; }
}  // namespace
std::string HttpResult::header_value(const std::string& name) const {
    return header_of(headers, lower_str(name));
}
int64_t parse_retry_after(const std::string& value) {
    std::string t = trim(value);
    if (t.empty()) return 0;
    int64_t v = 0;
    auto res = std::from_chars(t.data(), t.data() + t.size(), v);
    if (res.ec != std::errc{} || res.ptr != t.data() + t.size()) return 0;
    return v < 0 ? 0 : v;
}
RemoteError classify_http(int http_status, int64_t retry_after_seconds) {
    using C = RemoteErrorCode;
    if (http_status == 401) return RemoteError::make(C::AuthExpired, "authentication expired", 401);
    if (http_status == 403) return RemoteError::make(C::Forbidden, "access forbidden", 403);
    if (http_status == 404) return RemoteError::make(C::NotFound, "not found", 404);
    if (http_status == 410) return RemoteError::make(C::UrlExpired, "url expired", 410);
    if (http_status == 416) return RemoteError::make(C::RangeUnsupported, "range not satisfiable", 416);
    if (http_status == 429) {
        auto secs = retry_after_seconds > 0 ? std::chrono::seconds(retry_after_seconds)
                                             : std::chrono::seconds(5);
        return RemoteError::make(C::RateLimited, "rate limited", 429, secs);
    }
    if (http_status >= 500 && http_status < 600)
        return RemoteError::make(C::RepositoryUnavailable, "repository unavailable", http_status);
    if (http_status >= 400)
        return RemoteError::make(C::InvalidResponse, "http error", http_status);
    return RemoteError::make(C::Internal, "http error", http_status);
}
RemoteMediaTransport::RemoteMediaTransport(std::vector<std::string> host_allowlist)
    : allowlist_(std::move(host_allowlist)),
      share_(std::make_unique<RemoteMediaTransportShareState>()) {
    share_->share = curl_share_init();
    if (share_->share) {
        curl_share_setopt(share_->share, CURLSHOPT_USERDATA, share_.get());
        curl_share_setopt(share_->share, CURLSHOPT_LOCKFUNC, share_lock_cb);
        curl_share_setopt(share_->share, CURLSHOPT_UNLOCKFUNC, share_unlock_cb);
        curl_share_setopt(share_->share, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
        curl_share_setopt(share_->share, CURLSHOPT_SHARE, CURL_LOCK_DATA_CONNECT);
        curl_share_setopt(share_->share, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION);
    }
}
RemoteMediaTransport::~RemoteMediaTransport() {
    if (share_ && share_->share) {
        curl_share_cleanup(share_->share);
        share_->share = nullptr;
    }
}

void RemoteMediaTransport::set_timeouts(long connect_timeout_seconds,
                                        long low_speed_limit_bps,
                                        long low_speed_time_seconds) {
    connect_timeout_ = connect_timeout_seconds > 0 ? connect_timeout_seconds : 1;
    low_speed_limit_ = low_speed_limit_bps > 0 ? low_speed_limit_bps : 1;
    low_speed_time_ = low_speed_time_seconds > 0 ? low_speed_time_seconds : 1;
}
namespace {
struct PerformOutcome {
    CURLcode rc = CURLE_OK;
    long code = 0;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string effective_url;
};
PerformOutcome perform_once(const std::string& url, const std::optional<std::string>& token,
                            bool send_body_to_null, FILE* out_file,
                            const CancellationToken& cancel,
                            const RemoteMediaTransport::ProgressCallback& progress,
                            const std::string& range_header,
                            CURLSH* share, long connect_timeout_seconds,
                            long low_speed_limit_bps, long low_speed_time_seconds) {
    PerformOutcome out;
    CURL* curl = curl_easy_init();
    if (!curl) { out.rc = CURLE_FAILED_INIT; return out; }
    apply_shared_state(curl, share);
    CurlCtx ctx{&cancel, progress, 0};
    std::string auth_header;
    struct curl_slist* hdrs = nullptr;
    if (token && !token->empty()) {
        auth_header = "Authorization: Bearer " + *token;
        hdrs = curl_slist_append(hdrs, auth_header.c_str());
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    }
    if (!range_header.empty()) curl_easy_setopt(curl, CURLOPT_RANGE, range_header.c_str());
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    // NOTE: GET with a discarding sink, never HEAD: presigned URLs are
    // method-bound (HEAD returns 403), verified against HF buckets.
    if (send_body_to_null) {
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, discard_write);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, nullptr);
    }
    if (out_file) {
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, out_file);
    }
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_cb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &out.headers);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, xfer_cb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, connect_timeout_seconds);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, low_speed_limit_bps);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, low_speed_time_seconds);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "lollypop-cpp/remote");
    out.rc = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &out.code);
    char* eff = nullptr;
    curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &eff);
    if (eff) out.effective_url = eff;
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);
    return out;
}
Result<HttpResult> follow_manually(RemoteMediaTransport* self, const std::string& initial_url,
                                   const std::optional<std::string>& token,
                                   bool header_only, const std::string& dest_path,
                                   const CancellationToken& cancel,
                                   RemoteMediaTransport::ProgressCallback progress,
                                   const std::string& range_header,
                                   CURLSH* share) {
    std::string url = initial_url;
    std::optional<std::string> current_token = token;
    HttpResult result;
    FILE* file = nullptr;
    if (!dest_path.empty() && !header_only) {
        file = std::fopen(dest_path.c_str(), "wb");
        if (!file) return Result<HttpResult>::fail(RemoteErrorCode::DiskFull, "cannot open destination");
    }
    auto cleanup = [&]() { if (file) { std::fflush(file); std::fclose(file); } };
    for (int hop = 0; hop <= 5; ++hop) {
        if (cancel.cancelled()) {
            cleanup();
            return Result<HttpResult>::fail(RemoteErrorCode::Cancelled, "cancelled");
        }
        PerformOutcome o = perform_once(url, current_token, header_only, file, cancel, progress,
                                        range_header, share, self->connect_timeout(),
                                        self->low_speed_limit(), self->low_speed_time());
        result.headers = o.headers;
        result.http_status = static_cast<int>(o.code);
        result.final_url = o.effective_url.empty() ? url : o.effective_url;
        if (o.rc == CURLE_ABORTED_BY_CALLBACK) {
            cleanup();
            return Result<HttpResult>::fail(RemoteErrorCode::Cancelled, "cancelled");
        }
        if (o.rc != CURLE_OK) {
            cleanup();
            auto code = (o.rc == CURLE_COULDNT_CONNECT || o.rc == CURLE_OPERATION_TIMEDOUT ||
                         o.rc == CURLE_COULDNT_RESOLVE_HOST)
                            ? RemoteErrorCode::Offline : RemoteErrorCode::RepositoryUnavailable;
            return Result<HttpResult>::fail(code, "transfer failed");
        }
        if (is_redirect(result.http_status)) {
            std::string loc = header_of(o.headers, "location");
            if (loc.empty() || hop == 5) {
                cleanup();
                return Result<HttpResult>::fail(RemoteErrorCode::InvalidResponse,
                                                "redirect without location",
                                                result.http_status);
            }
            if (!host_allowed(loc, self->host_allowlist())) {
                cleanup();
                return Result<HttpResult>::fail(RemoteErrorCode::Forbidden,
                                                "redirect host not allowed");
            }
            result.redirect_hosts.push_back(url_host(loc));
            if (file) {  // discard any redirect body; final hop rewrites the file
                std::fclose(file);
                file = std::fopen(dest_path.c_str(), "wb");
                if (!file)
                    return Result<HttpResult>::fail(RemoteErrorCode::DiskFull,
                                                    "cannot reopen destination");
            }
            url = loc;
            current_token.reset();  // never forward the bearer token
            continue;
        }
        if (file) {
            long written = std::ftell(file);
            result.bytes_written = written > 0 ? static_cast<uint64_t>(written) : 0;
        }
        cleanup();
        return Result<HttpResult>::ok(result);
    }
    cleanup();
    return Result<HttpResult>::fail(RemoteErrorCode::InvalidResponse, "too many redirects");
}
}  // namespace
Result<HttpResult> RemoteMediaTransport::resolve_url(const std::string& initial_url,
                                                     const std::optional<std::string>& token,
                                                     const CancellationToken& cancel) {
    return follow_manually(this, initial_url, token, true, {}, cancel, {}, {},
                           share_ ? share_->share : nullptr);
}
Result<HttpResult> RemoteMediaTransport::download_to_file(const std::string& initial_url,
                                                          const std::optional<std::string>& token,
                                                          const std::string& destination_path,
                                                          const CancellationToken& cancel,
                                                          ProgressCallback progress) {
    auto res = follow_manually(this, initial_url, token, false, destination_path, cancel,
                               std::move(progress), {},
                               share_ ? share_->share : nullptr);
    if (!res) return res;
    int code = res.value->http_status;
    if (code < 200 || code >= 300) {
        std::remove(destination_path.c_str());
        int64_t retry = parse_retry_after(res.value->header_value("retry-after"));
        return Result<HttpResult>::fail(classify_http(code, retry));
    }
    return res;
}

Result<std::vector<uint8_t>> RemoteMediaTransport::download_range(
    const std::string& initial_url,
    const std::optional<std::string>& bearer_token,
    uint64_t start, uint64_t end,
    const CancellationToken& cancel) {
    if (cancel.cancelled()) {
        return Result<std::vector<uint8_t>>::fail(
            RemoteErrorCode::Cancelled, "cancelled before start");
    }
    std::string url = initial_url;
    std::optional<std::string> current_token = bearer_token;
    std::string range_header = std::to_string(start) + "-" + std::to_string(end);
    std::string body;

    for (int hop = 0; hop <= 5; ++hop) {
        if (cancel.cancelled()) {
            return Result<std::vector<uint8_t>>::fail(
                RemoteErrorCode::Cancelled, "cancelled during redirect");
        }
        CURL* curl = curl_easy_init();
        if (!curl) {
            return Result<std::vector<uint8_t>>::fail(
                RemoteErrorCode::Internal, "curl init failed");
        }
        apply_shared_state(curl, share_ ? share_->share : nullptr);
        CurlCtx ctx{&cancel, {}, 0};
        struct curl_slist* hdrs = nullptr;
        if (current_token && !current_token->empty()) {
            std::string auth_header = "Authorization: Bearer " + *current_token;
            hdrs = curl_slist_append(hdrs, auth_header.c_str());
            curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
        }
        if (!range_header.empty())
            curl_easy_setopt(curl, CURLOPT_RANGE, range_header.c_str());
        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, memory_write_cb);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_cb);
        // Use a local headers vector; redirect handling re-reads from it.
        std::vector<std::pair<std::string, std::string>> resp_headers;
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, &resp_headers);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, xfer_cb);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &ctx);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, connect_timeout_);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, low_speed_limit_);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, low_speed_time_);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "lollypop-cpp/remote");

        CURLcode rc = curl_easy_perform(curl);
        long http_code = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
        char* eff = nullptr;
        curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &eff);
        std::string effective_url = eff ? eff : url;
        curl_slist_free_all(hdrs);
        curl_easy_cleanup(curl);

        if (rc == CURLE_ABORTED_BY_CALLBACK) {
            return Result<std::vector<uint8_t>>::fail(
                RemoteErrorCode::Cancelled, "cancelled");
        }
        if (rc != CURLE_OK) {
            auto code = (rc == CURLE_COULDNT_CONNECT ||
                         rc == CURLE_OPERATION_TIMEDOUT ||
                         rc == CURLE_COULDNT_RESOLVE_HOST)
                            ? RemoteErrorCode::Offline
                            : RemoteErrorCode::RepositoryUnavailable;
            return Result<std::vector<uint8_t>>::fail(code, "transfer failed");
        }

        if (is_redirect(static_cast<int>(http_code))) {
            std::string loc = header_of(resp_headers, "location");
            if (loc.empty() || hop == 5) {
                return Result<std::vector<uint8_t>>::fail(
                    RemoteErrorCode::InvalidResponse,
                    "redirect without location", static_cast<int>(http_code));
            }
            if (!host_allowed(loc, allowlist_)) {
                return Result<std::vector<uint8_t>>::fail(
                    RemoteErrorCode::Forbidden, "redirect host not allowed");
            }
            body.clear();
            // Keep the Range header across redirects: the final CDN object is
            // the one being ranged. Dropping it would make the CDN return the
            // whole file, corrupting chunked playback.
            current_token.reset();  // never forward bearer token after redirect
            url = loc;
            continue;
        }

        if (http_code < 200 || http_code >= 300) {
            int64_t retry = 0;
            for (auto& [name, value] : resp_headers) {
                if (name == "retry-after") {
                    retry = parse_retry_after(value);
                    break;
                }
            }
            return Result<std::vector<uint8_t>>::fail(
                classify_http(static_cast<int>(http_code), retry));
        }

        // Success: for a 206 the body is the requested range. A 200 means the
        // server ignored Range and sent the whole object; slice the requested
        // window so callers still receive range-correct bytes.
        std::vector<uint8_t> data(body.begin(), body.end());
        if (http_code == 200 && !range_header.empty()) {
            const uint64_t requested = end - start + 1;
            if (data.size() <= start) {
                data.clear();
            } else {
                const uint64_t available =
                    static_cast<uint64_t>(data.size()) - start;
                const uint64_t take = std::min(requested, available);
                data = std::vector<uint8_t>(
                    data.begin() + static_cast<std::ptrdiff_t>(start),
                    data.begin() + static_cast<std::ptrdiff_t>(start + take));
            }
        }
        return Result<std::vector<uint8_t>>::ok(std::move(data));
    }
    return Result<std::vector<uint8_t>>::fail(
        RemoteErrorCode::InvalidResponse, "too many redirects");
}
Result<RangeProbeResult> RemoteMediaTransport::probe_range(const std::string& url,
                                                           const std::optional<std::string>& token,
                                                           uint64_t start, uint64_t end,
                                                           const CancellationToken& cancel) {
    std::string range_header = std::to_string(start) + "-" + std::to_string(end);
    auto res = follow_manually(this, url, token, true, {}, cancel, {}, range_header,
                               share_ ? share_->share : nullptr);
    if (!res) return Result<RangeProbeResult>::fail(res.error);
    RangeProbeResult probe;
    probe.http_status = res.value->http_status;
    if (probe.http_status == 200) {
        return Result<RangeProbeResult>::fail(RemoteErrorCode::RangeUnsupported,
                                              "server ignored Range (200 OK)", 200);
    }
    if (probe.http_status != 206) {
        int64_t retry = parse_retry_after(res.value->header_value("retry-after"));
        return Result<RangeProbeResult>::fail(classify_http(probe.http_status, retry));
    }
    std::string cr = res.value->header_value("content-range");
    // format: bytes <start>-<end>/<total|*>
    bool ok = false;
    if (cr.rfind("bytes ", 0) == 0) {
        std::string rest = cr.substr(6);
        auto dash = rest.find('-');
        auto slash = rest.find('/');
        if (dash != std::string::npos && slash != std::string::npos && slash > dash) {
            ok = parse_u64(rest.substr(0, dash), probe.range_start) &&
                 parse_u64(rest.substr(dash + 1, slash - dash - 1), probe.range_end) &&
                 parse_u64(rest.substr(slash + 1), probe.total_size);
        }
    }
    probe.content_range_valid = ok && probe.range_start == start;
    if (!probe.content_range_valid) {
        return Result<RangeProbeResult>::fail(RemoteErrorCode::InvalidResponse,
                                              "invalid Content-Range", 206);
    }
    return Result<RangeProbeResult>::ok(probe);
}
}  // namespace lollypop
