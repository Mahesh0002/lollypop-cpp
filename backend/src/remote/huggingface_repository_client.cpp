#include "remote/huggingface_repository_client.hpp"
#include "remote/remote_util.hpp"
#include <charconv>
#include <utility>
namespace lollypop {
std::vector<std::string> HuggingFaceRepositoryClient::default_host_allowlist() {
    // Verified against the actual redirect chain in APP-2 before release.
    return {"huggingface.co", "*.huggingface.co", "hf.co", "*.hf.co"};
}
HuggingFaceRepositoryClient::HuggingFaceRepositoryClient(
    std::string repository, RemoteAuthenticationManager* auth,
    std::vector<std::string> host_allowlist)
    : repository_(std::move(repository)), auth_(auth),
      transport_(host_allowlist.empty() ? default_host_allowlist()
                                         : std::move(host_allowlist)) {}
std::optional<std::string> HuggingFaceRepositoryClient::token() const {
    return auth_ ? auth_->get_token() : std::nullopt;
}
std::string HuggingFaceRepositoryClient::repository_file_url(const std::string& path) const {
    std::string base;
    if (repository_.rfind("https://", 0) == 0 ||
        repository_.rfind("http://", 0) == 0) {
        base = repository_;
    } else if (repository_.rfind("buckets/", 0) == 0) {
        base = "https://huggingface.co/" + repository_;
    } else {
        base = "https://huggingface.co/datasets/" + repository_;
    }
    while (!base.empty() && base.back() == '/') base.pop_back();
    return base + "/resolve/main/" + path;
}
Result<ResolvedFileUrl> HuggingFaceRepositoryClient::resolve_file(
    const RepositoryFileRef& ref, const CancellationToken& cancel) {
    std::string url = repository_file_url(ref.path);
    auto res = transport_.resolve_url(url, token(), cancel);
    if (!res) return Result<ResolvedFileUrl>::fail(res.error);
    int code = res.value->http_status;
    if (code < 200 || code >= 300) {
        int64_t retry = parse_retry_after(res.value->header_value("retry-after"));
        return Result<ResolvedFileUrl>::fail(classify_http(code, retry));
    }
    ResolvedFileUrl out;
    out.url = res.value->final_url;
    out.redirect_hosts = res.value->redirect_hosts;
    std::string expires = res.value->header_value("x-linked-size");
    (void)expires;
    // Expiry is not advertised by the provider in a stable header; treat the
    // URL as non-expiring until a 401/403/410 forces one re-resolution.
    out.has_expiry = false;
    return Result<ResolvedFileUrl>::ok(std::move(out));
}
Result<CatalogueDescriptor> HuggingFaceRepositoryClient::fetch_catalogue_descriptor(
    const CancellationToken& cancel) {
    std::string url = repository_file_url("catalogue.sqlite");
    auto res = transport_.resolve_url(url, token(), cancel);
    if (!res) return Result<CatalogueDescriptor>::fail(res.error);
    int code = res.value->http_status;
    if (code < 200 || code >= 300) {
        int64_t retry = parse_retry_after(res.value->header_value("retry-after"));
        return Result<CatalogueDescriptor>::fail(classify_http(code, retry));
    }
    CatalogueDescriptor out;
    out.key = "catalogue.sqlite";
    out.revision = res.value->header_value("etag");
    std::string cl = res.value->header_value("content-length");
    if (!cl.empty()) {
        uint64_t v = 0;
        auto r = std::from_chars(cl.data(), cl.data() + cl.size(), v);
        if (r.ec == std::errc{}) out.size = v;
    }
    if (out.revision.empty()) out.revision = res.value->final_url;
    return Result<CatalogueDescriptor>::ok(std::move(out));
}
Result<uint64_t> HuggingFaceRepositoryClient::download_catalogue(
    const CatalogueDescriptor& descriptor, const std::string& destination,
    const CancellationToken& cancel) {
    auto key = descriptor.key.empty() ? std::string("catalogue.sqlite") : descriptor.key;
    std::string url = repository_file_url(key);
    auto res = transport_.download_to_file(url, token(), destination, cancel);
    if (!res) return Result<uint64_t>::fail(res.error);
    return Result<uint64_t>::ok(res.value->bytes_written);
}
Result<uint64_t> HuggingFaceRepositoryClient::download_file(
    const RepositoryFileRef& ref, const std::string& destination,
    const CancellationToken& cancel, std::function<void(uint64_t, uint64_t)> progress) {
    return download_file_with_transport(ref, destination, cancel,
                                        std::move(progress), nullptr);
}
Result<uint64_t> HuggingFaceRepositoryClient::download_file_with_transport(
    const RepositoryFileRef& ref, const std::string& destination,
    const CancellationToken& cancel, std::function<void(uint64_t, uint64_t)> progress,
    RemoteMediaTransport* transport) {
    std::string url = repository_file_url(ref.path);
    auto& active = transport ? *transport : transport_;
    auto res = active.download_to_file(url, token(), destination, cancel,
                                       std::move(progress));
    if (!res) return Result<uint64_t>::fail(res.error);
    return Result<uint64_t>::ok(res.value->bytes_written);
}
}  // namespace lollypop
