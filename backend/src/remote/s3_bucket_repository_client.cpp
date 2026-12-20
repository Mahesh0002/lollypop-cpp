#include "remote/s3_bucket_repository_client.hpp"
#include "remote/s3_presigner.hpp"
#include <filesystem>
#include <fstream>
#include <json.hpp>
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
    // O-P2/A: read manifests/current.json, then the referenced catalogue key.
    auto manifest = presign("manifests/current.json");
    if (!manifest)
        return Result<CatalogueDescriptor>::fail(RemoteErrorCode::AuthRequired,
                                                 "bucket credentials missing");
    std::error_code ec;
    auto manifest_temp = std::filesystem::temp_directory_path() /
                         "lollypop-cloud-manifest-current.json";
    auto got = transport_.download_to_file(manifest->url, std::nullopt,
                                           manifest_temp.string(), cancel);
    if (!got && got.error.code == RemoteErrorCode::NotFound) {
        // No manifest yet: fall back to the root catalogue.sqlite bridge
        // (one-release bridge, O-P2/B). Size via 1-byte range probe.
        auto resolved = presign("catalogue.sqlite");
        if (!resolved)
            return Result<CatalogueDescriptor>::fail(RemoteErrorCode::AuthRequired,
                                                     "bucket credentials missing");
        auto probe = transport_.probe_range(resolved->url, std::nullopt, 0, 0, cancel);
        if (!probe)
            return Result<CatalogueDescriptor>::fail(probe.error);
        CatalogueDescriptor out;
        out.key = "catalogue.sqlite";
        out.revision.clear();
        out.size = probe.value->total_size;
        return Result<CatalogueDescriptor>::ok(std::move(out));
    }
    if (!got)
        return Result<CatalogueDescriptor>::fail(got.error);
    std::ifstream ifs(manifest_temp.string(), std::ios::binary);
    std::string content((std::istreambuf_iterator<char>(ifs)),
                        std::istreambuf_iterator<char>());
    std::filesystem::remove(manifest_temp, ec);
    nlohmann::json json;
    try {
        json = nlohmann::json::parse(content);
    } catch (const std::exception& e) {
        return Result<CatalogueDescriptor>::fail(
            RemoteErrorCode::InvalidCatalogue,
            "manifest is not valid JSON: " + std::string(e.what()));
    }
    if (!json.contains("catalogue_key") || !json["catalogue_key"].is_string())
        return Result<CatalogueDescriptor>::fail(
            RemoteErrorCode::InvalidCatalogue, "manifest missing catalogue_key");
    CatalogueDescriptor out;
    out.key = json["catalogue_key"].get<std::string>();
    out.revision = std::to_string(json.value("generation", 0));
    out.size = json.value("catalogue_size", 0u);
    if (json.contains("catalogue_sha256") && json["catalogue_sha256"].is_string())
        out.sha256 = json["catalogue_sha256"].get<std::string>();
    return Result<CatalogueDescriptor>::ok(std::move(out));
}

Result<uint64_t> S3BucketRepositoryClient::download_catalogue(
    const CatalogueDescriptor& descriptor, const std::string& destination,
    const CancellationToken& cancel) {
    auto key = descriptor.key.empty() ? std::string("catalogue.sqlite")
                                      : descriptor.key;
    auto resolved = presign(key);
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
