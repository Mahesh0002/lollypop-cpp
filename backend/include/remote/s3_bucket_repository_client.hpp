#pragma once
#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <vector>
#include "remote/remote_authentication.hpp"
#include "remote/remote_media_transport.hpp"
#include "remote/repository_client.hpp"
namespace lollypop {
// [NEW] S3-compatible Storage Bucket client (HF Buckets). Presigned GET
// URLs are generated locally from the keypair in RemoteAuthenticationManager;
// the resulting URL is the only credential material that reaches GStreamer.
struct BucketSettings {
    std::string endpoint = "https://Lord731095.s3.hf.co";
    std::string bucket = "lollypop-cloud";
    std::string region = "us-east-1";
    std::string key_prefix;  // prepended to repository-relative paths
    int presign_expires_seconds = 900;
};
class S3BucketRepositoryClient : public IRepositoryClient {
public:
    S3BucketRepositoryClient(BucketSettings settings, RemoteAuthenticationManager* auth,
                             std::vector<std::string> host_allowlist = {});
    Result<ResolvedFileUrl> resolve_file(const RepositoryFileRef& ref,
                                         const CancellationToken& cancel) override;
    Result<CatalogueDescriptor> fetch_catalogue_descriptor(
        const CancellationToken& cancel) override;
    Result<uint64_t> download_catalogue(const CatalogueDescriptor& descriptor,
                                        const std::string& destination,
                                        const CancellationToken& cancel) override;
    Result<uint64_t> download_file(const RepositoryFileRef& ref,
                                   const std::string& destination,
                                   const CancellationToken& cancel,
                                   std::function<void(uint64_t, uint64_t)> progress) override;
    Result<uint64_t> download_file_with_transport(
        const RepositoryFileRef& ref, const std::string& destination,
        const CancellationToken& cancel,
        std::function<void(uint64_t, uint64_t)> progress,
        RemoteMediaTransport* transport) override;
    std::vector<std::string> host_allowlist() const override {
        return transport_.host_allowlist();
    }
    static std::vector<std::string> default_host_allowlist();
    const BucketSettings& settings() const { return settings_; }
    RemoteMediaTransport& transport() { return transport_; }
    // Builds a presigned GET URL; nullopt when credentials are missing.
    std::optional<ResolvedFileUrl> presign(const std::string& repository_relative_path) const;
    std::string object_key(const std::string& repository_relative_path) const;
private:
    BucketSettings settings_;
    RemoteAuthenticationManager* auth_ = nullptr;
    RemoteMediaTransport transport_;
};
}  // namespace lollypop
