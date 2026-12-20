#include "remote/s3_bucket_repository_client.hpp"
#include "remote/s3_presigner.hpp"
#include <utility>
namespace lollypop {
std::vector<std::string> S3BucketRepositoryClient::default_host_allowlist() {
    // Endpoint host derives from settings; HF CDN redirects use *.hf.co.
    return {"*.hf.co", "huggingface.co", "*.huggingface.co", "*.amazonaws.com"};
}
S3BucketRepositoryClient::S3BucketRepositoryClient(BucketSettings settings,
                                                   RemoteAuthenticationManager* auth,
                                                   std::vector<std::string> host_allowlist)
    : settings_(std::move(settings)), auth_(auth),
      transport_(host_allowlist.empty() ? default_host_allowlist()
                                         : std::move(host_allowlist)) {}
std::string S3BucketRepositoryClient::object_key(const std::string& path) const {
    if (settings_.key_prefix.empty()) return path;
    std::string prefix = settings_.key_prefix;
    if (!prefix.empty() && prefix.back() != '/') prefix += '/';
    std::string clean = path;
    while (!clean.empty() && clean.front() == '/') clean.erase(clean.begin());
    return prefix + clean;
}
std::optional<ResolvedFileUrl> S3BucketRepositoryClient::presign(
    const std::string& repository_relative_path) const {
    if (!auth_ || !auth_->has_keypair()) return std::nullopt;
    PresignRequest req;
    req.endpoint = settings_.endpoint;
    req.bucket = settings_.bucket;
    req.key = object_key(repository_relative_path);
    req.access_key_id = auth_->get_access_key_id().value();
    req.secret_access_key = auth_->get_secret_access_key().value();
    req.region = settings_.region;
    req.expires_seconds = settings_.presign_expires_seconds;
    auto url = presign_get_url(req);
    if (!url) return std::nullopt;
    ResolvedFileUrl out;
    out.url = *url;
    out.has_expiry = true;
    out.expires_at = std::chrono::system_clock::now() +
                     std::chrono::seconds(settings_.presign_expires_seconds);
    return out;
}
Result<ResolvedFileUrl> S3BucketRepositoryClient::resolve_file(
    const RepositoryFileRef& ref, const CancellationToken& cancel) {
    if (cancel.cancelled())
        return Result<ResolvedFileUrl>::fail(RemoteErrorCode::Cancelled, "cancelled");
    auto resolved = presign(ref.path);
    if (!resolved)
        return Result<ResolvedFileUrl>::fail(RemoteErrorCode::AuthRequired,
                                             "bucket credentials missing");
    return Result<ResolvedFileUrl>::ok(std::move(*resolved));
}
Result<CatalogueDescriptor> S3BucketRepositoryClient::fetch_catalogue_descriptor(
    const CancellationToken& cancel) {
    auto resolved = presign("catalogue.sqlite");
    if (!resolved)
        return Result<CatalogueDescriptor>::fail(RemoteErrorCode::AuthRequired,
                                                 "bucket credentials missing");
    // HEAD is not usable with GET-presigned URLs (403, verified in spike);
    // use a 1-byte range probe to learn the object size.
    auto probe = transport_.probe_range(resolved->url, std::nullopt, 0, 0, cancel);
    if (!probe) return Result<CatalogueDescriptor>::fail(probe.error);
    CatalogueDescriptor out;
    out.size = probe.value->total_size;
    out.revision.clear();
    return Result<CatalogueDescriptor>::ok(std::move(out));
}
Result<uint64_t> S3BucketRepositoryClient::download_catalogue(
    const CatalogueDescriptor&, const std::string& destination,
    const CancellationToken& cancel) {
    auto resolved = presign("catalogue.sqlite");
    if (!resolved)
        return Result<uint64_t>::fail(RemoteErrorCode::AuthRequired,
                                      "bucket credentials missing");
    auto res = transport_.download_to_file(resolved->url, std::nullopt, destination, cancel);
    if (!res) return Result<uint64_t>::fail(res.error);
    return Result<uint64_t>::ok(res.value->bytes_written);
}
Result<uint64_t> S3BucketRepositoryClient::download_file(
    const RepositoryFileRef& ref, const std::string& destination,
    const CancellationToken& cancel, std::function<void(uint64_t, uint64_t)> progress) {
    auto resolved = presign(ref.path);
    if (!resolved)
        return Result<uint64_t>::fail(RemoteErrorCode::AuthRequired,
                                      "bucket credentials missing");
    auto res = transport_.download_to_file(resolved->url, std::nullopt, destination, cancel,
                                           std::move(progress));
    if (!res) return Result<uint64_t>::fail(res.error);
    return Result<uint64_t>::ok(res.value->bytes_written);
}
}  // namespace lollypop
