#pragma once
#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <vector>
#include "remote/cancellation.hpp"
#include "remote/remote_error.hpp"
namespace lollypop {
class RemoteMediaTransport;
// [NEW] Provider-independent repository interface (spec 4.2). The
// application must not know whether files live in a Dataset repository or a
// Storage Bucket.
struct RepositoryFileRef {
    std::string path;  // repository-relative, e.g. "media/<sha256>.flac"
    std::optional<std::string> sha256;
};
struct ResolvedFileUrl {
    std::string url;
    std::chrono::system_clock::time_point expires_at{};
    bool has_expiry = false;
    std::vector<std::string> redirect_hosts;
};
struct CatalogueDescriptor {
    std::string key;           // object key to download (O-P2/A: from manifests/current.json;
                               // falls back to "catalogue.sqlite" for the one-release bridge)
    std::string revision;      // generation/etag for comparison
    uint64_t size = 0;
    std::optional<std::string> sha256;
};
class IRepositoryClient {
public:
    virtual ~IRepositoryClient() = default;
    virtual Result<ResolvedFileUrl> resolve_file(const RepositoryFileRef& ref,
                                                 const CancellationToken& cancel) = 0;
    virtual Result<CatalogueDescriptor> fetch_catalogue_descriptor(
        const CancellationToken& cancel) = 0;
    virtual Result<uint64_t> download_catalogue(
        const CatalogueDescriptor& descriptor, const std::string& destination,
        const CancellationToken& cancel) = 0;
    // Complete-file download used by the cache admission path.
    virtual Result<uint64_t> download_file(const RepositoryFileRef& ref,
                                           const std::string& destination,
                                           const CancellationToken& cancel,
                                           std::function<void(uint64_t, uint64_t)> progress) = 0;
    // Same as download_file(), but lets callers supply a dedicated transport
    // (e.g. short-timeout artwork transfers). Default delegates to download_file.
    virtual Result<uint64_t> download_file_with_transport(
        const RepositoryFileRef& ref, const std::string& destination,
        const CancellationToken& cancel,
        std::function<void(uint64_t, uint64_t)> progress,
        RemoteMediaTransport* /*transport*/) {
        return download_file(ref, destination, cancel, std::move(progress));
    }
    virtual std::vector<std::string> host_allowlist() const { return {}; }
};
}  // namespace lollypop
