#include "remote/s3_bucket_repository_client.hpp"
#include "remote/s3_presigner.hpp"
#include <filesystem>
#include <fstream>
#include <json.hpp>
#include <utility>
#include <vector>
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
    // When the manifest-designated key is unavailable, fall back to the
    // current-catalogue pointer and then the root catalogue.sqlite bridge so a
    // stale/missing manifest never leaves the client with no catalogue at all.
    auto manifest = presign("manifests/current.json");
    if (!manifest)
        return Result<CatalogueDescriptor>::fail(RemoteErrorCode::AuthRequired,
                                                 "bucket credentials missing");

    std::error_code ec;
    auto manifest_temp = std::filesystem::temp_directory_path() /
                         "lollypop-cloud-manifest-current.json";
    auto got = transport_.download_to_file(manifest->url, std::nullopt,
                                           manifest_temp.string(), cancel);

    std::string manifest_key;
    std::string manifest_generation;
    std::string manifest_sha256;
    bool have_manifest = false;
    if (!got && got.error.code == RemoteErrorCode::NotFound) {
        // No manifest yet: proceed to bridge keys below.
    } else if (!got) {
        return Result<CatalogueDescriptor>::fail(got.error);
    } else {
        have_manifest = true;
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
        if (json.contains("catalogue_key") && json["catalogue_key"].is_string())
            manifest_key = json["catalogue_key"].get<std::string>();
        manifest_generation = std::to_string(json.value("generation", 0));
        if (json.contains("catalogue_sha256") &&
            json["catalogue_sha256"].is_string())
            manifest_sha256 = json["catalogue_sha256"].get<std::string>();
    }

    // Ordered candidate catalogue keys: manifest-designated key first, then the
    // current-catalogue pointer, then the root catalogue.sqlite bridge.
    std::vector<std::string> candidates;
    auto add_candidate = [&](const std::string& key) {
        if (key.empty()) return;
        for (const auto& c : candidates)
            if (c == key) return;
        candidates.push_back(key);
    };
    add_candidate(manifest_key);
    add_candidate("catalogues/catalogue-current.sqlite");
    add_candidate("catalogue.sqlite");

    RemoteError last_error;
    bool had_error = false;
    for (const auto& key : candidates) {
        auto resolved = presign(key);
        if (!resolved) {
            had_error = true;
            continue;  // auth failure for this key; try the next candidate
        }
        auto probe = transport_.probe_range(resolved->url, std::nullopt, 0, 0,
                                            cancel);
        if (!probe) {
            last_error = probe.error;
            had_error = true;
            continue;
        }
        const bool is_manifest_key =
            have_manifest && !manifest_key.empty() && key == manifest_key;
        CatalogueDescriptor out;
        out.key = key;
        out.revision = is_manifest_key ? manifest_generation : std::string{};
        out.size = probe.value->total_size;
        // Only validate sha256 when the key came from a signed manifest.
        if (is_manifest_key && !manifest_sha256.empty())
            out.sha256 = manifest_sha256;
        return Result<CatalogueDescriptor>::ok(std::move(out));
    }
    if (had_error) return Result<CatalogueDescriptor>::fail(last_error);
    return Result<CatalogueDescriptor>::fail(
        RemoteErrorCode::NotFound, "no catalogue object found in bucket");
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
    return download_file_with_transport(ref, destination, cancel,
                                        std::move(progress), nullptr);
}
Result<uint64_t> S3BucketRepositoryClient::download_file_with_transport(
    const RepositoryFileRef& ref, const std::string& destination,
    const CancellationToken& cancel, std::function<void(uint64_t, uint64_t)> progress,
    RemoteMediaTransport* transport) {
    auto resolved = presign(ref.path);
    if (!resolved)
        return Result<uint64_t>::fail(RemoteErrorCode::AuthRequired,
                                      "bucket credentials missing");
    auto& active = transport ? *transport : transport_;
    auto res = active.download_to_file(resolved->url, std::nullopt, destination, cancel,
                                       std::move(progress));
    if (!res) return Result<uint64_t>::fail(res.error);
    return Result<uint64_t>::ok(res.value->bytes_written);
}
}  // namespace lollypop
