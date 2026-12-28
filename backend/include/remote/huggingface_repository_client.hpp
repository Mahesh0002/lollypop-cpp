#pragma once
#include <functional>
#include <optional>
#include <string>
#include <vector>
#include "remote/remote_authentication.hpp"
#include "remote/remote_media_transport.hpp"
#include "remote/repository_client.hpp"
namespace lollypop {
// [NEW] Hugging Face Dataset repository implementation (spec 4.2, 9.2).
// The rest of the application talks only to IRepositoryClient.
class HuggingFaceRepositoryClient : public IRepositoryClient {
public:
    HuggingFaceRepositoryClient(std::string repository, RemoteAuthenticationManager* auth,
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
    std::string repository_file_url(const std::string& path) const;
    RemoteMediaTransport& transport() { return transport_; }
private:
    std::string repository_;
    RemoteAuthenticationManager* auth_ = nullptr;
    RemoteMediaTransport transport_;
    std::optional<std::string> token() const;
};
}  // namespace lollypop
