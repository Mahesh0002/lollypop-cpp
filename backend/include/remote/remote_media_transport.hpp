#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include "remote/cancellation.hpp"
#include "remote/remote_error.hpp"
namespace lollypop {
struct RemoteMediaTransportShareState;
// [NEW] HTTP transport (spec 9.3): manual redirect handling with a host
// allowlist, Range validation, cancellation, and bounded retries. The
// Authorization header is dropped before any cross-host redirect target.
struct HttpResult {
    int http_status = 0;
    std::string final_url;
    std::vector<std::string> redirect_hosts;
    std::vector<std::pair<std::string, std::string>> headers;
    uint64_t bytes_written = 0;
    std::string header_value(const std::string& name) const;
};
struct RangeProbeResult {
    int http_status = 0;
    uint64_t range_start = 0;
    uint64_t range_end = 0;
    uint64_t total_size = 0;
    bool content_range_valid = false;
};
RemoteError classify_http(int http_status, int64_t retry_after_seconds);
int64_t parse_retry_after(const std::string& value);
class RemoteMediaTransport {
public:
    using ProgressCallback = std::function<void(uint64_t downloaded, uint64_t total)>;
    explicit RemoteMediaTransport(std::vector<std::string> host_allowlist);
    ~RemoteMediaTransport();
    void set_host_allowlist(std::vector<std::string> hosts) { allowlist_ = std::move(hosts); }
    const std::vector<std::string>& host_allowlist() const { return allowlist_; }
    // Resolve with manual redirects. token (if any) is sent only to the
    // initial host and dropped after a redirect. Writes nothing.
    Result<HttpResult> resolve_url(const std::string& initial_url,
                                   const std::optional<std::string>& bearer_token,
                                   const CancellationToken& cancel);
    // Download following redirects manually, validating each host.
    Result<HttpResult> download_to_file(const std::string& initial_url,
                                        const std::optional<std::string>& bearer_token,
                                        const std::string& destination_path,
                                        const CancellationToken& cancel,
                                        ProgressCallback progress = {});
    // Download a byte range [start, end] (inclusive) into memory, following
    // redirects and validating hosts. Token is sent only to the initial host.
    Result<std::vector<uint8_t>> download_range(
        const std::string& initial_url,
        const std::optional<std::string>& bearer_token,
        uint64_t start, uint64_t end,
        const CancellationToken& cancel);
    // Validate Range support: expects 206 + matching Content-Range.
    Result<RangeProbeResult> probe_range(const std::string& url,
                                         const std::optional<std::string>& bearer_token,
                                         uint64_t start, uint64_t end,
                                         const CancellationToken& cancel);
private:
    std::vector<std::string> allowlist_;
    std::unique_ptr<RemoteMediaTransportShareState> share_;
};
}  // namespace lollypop
