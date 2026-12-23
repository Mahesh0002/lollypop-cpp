#include "remote/remote_library_service.hpp"
#include "remote/remote_util.hpp"
#include "remote/track_identity_matcher.hpp"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <utility>
#include <vector>
namespace lollypop {
RemoteLibraryService::RemoteLibraryService(StorageManager* storage,
                                           std::filesystem::path data_root,
                                           std::filesystem::path config_dir)
    : storage_(storage), data_root_(std::move(data_root)), config_dir_(std::move(config_dir)) {}
RemoteLibraryService::~RemoteLibraryService() { shutdown(); }
bool RemoteLibraryService::initialize(const RemoteLibrarySettings& settings) {
    settings_ = settings;
    auth_ = std::make_unique<RemoteAuthenticationManager>();
    auth_->initialize(config_dir_.string());
    if (!settings_.file_fallback_consent && auth_->backend() == CredentialBackend::FileFallback) {
        auth_->set_backend(CredentialBackend::None);
    }
    if (settings_.file_fallback_consent && !auth_->keyring_available()) {
        auth_->set_backend(CredentialBackend::FileFallback);
    }
    bootstrap_memory_credentials();
    if (settings_.backend == RepositoryBackend::Bucket) {
        repository_ = std::make_unique<S3BucketRepositoryClient>(settings_.bucket, auth_.get());
    } else {
        repository_ = std::make_unique<HuggingFaceRepositoryClient>(settings_.repository, auth_.get());
    }
    catalogue_ = std::make_unique<RemoteCatalogueManager>(data_root_ / "catalogue");
    catalogue_->set_active_from_disk();
    cache_ = std::make_unique<RemoteMediaCache>(data_root_ / "cache");
    if (!cache_->initialize()) return false;
    cache_->set_cache_limit(settings_.cache_limit_bytes);
    resolver_ = std::make_unique<RemoteTrackResolver>(storage_, catalogue_.get(), cache_.get(),
                                                      repository_.get());
    return true;
}
void RemoteLibraryService::set_settings(const RemoteLibrarySettings& settings) {
    settings_ = settings;
    if (cache_) cache_->set_cache_limit(settings.cache_limit_bytes);
}
void RemoteLibraryService::shutdown() {
    if (cache_) cache_->shutdown();
    catalogue_.reset();
    resolver_.reset();
    repository_.reset();
    if (auth_) auth_->shutdown();
    auth_.reset();
}
Result<std::shared_ptr<const CatalogueSnapshot>> RemoteLibraryService::refresh_catalogue(
    const CancellationToken& cancel) {
    if (!repository_ || !catalogue_)
        return Result<std::shared_ptr<const CatalogueSnapshot>>::fail(
            RemoteErrorCode::RepositoryUnavailable, "remote subsystem not initialized");
    auto descriptor = repository_->fetch_catalogue_descriptor(cancel);
    if (!descriptor)
        return Result<std::shared_ptr<const CatalogueSnapshot>>::fail(descriptor.error);
    auto active = catalogue_->active_snapshot();
    if (active && !settings_.catalogue_revision_pin.empty() &&
        active->revision() == settings_.catalogue_revision_pin) {
        return Result<std::shared_ptr<const CatalogueSnapshot>>::ok(active);
    }
    std::error_code ec;
    std::filesystem::create_directories(data_root_ / "catalogue", ec);
    auto temp = data_root_ / "catalogue" / "incoming.sqlite";
    auto downloaded = repository_->download_catalogue(descriptor.value.value(), temp.string(), cancel);
    if (!downloaded)
        return Result<std::shared_ptr<const CatalogueSnapshot>>::fail(downloaded.error);
    if (descriptor.value->size > 0 && downloaded.value.value() != descriptor.value->size) {
        std::filesystem::remove(temp, ec);
        return Result<std::shared_ptr<const CatalogueSnapshot>>::fail(
            RemoteErrorCode::InvalidCatalogue, "catalogue size mismatch");
    }
    std::string sha = sha256_of_file(temp.string());
    if (descriptor.value->sha256 && *descriptor.value->sha256 != sha) {
        std::filesystem::remove(temp, ec);
        return Result<std::shared_ptr<const CatalogueSnapshot>>::fail(
            RemoteErrorCode::InvalidCatalogue, "catalogue checksum mismatch");
    }
    return catalogue_->activate_snapshot(temp, descriptor.value->revision);
}
Result<std::string> RemoteLibraryService::download_to_cache(
    const std::string& sha256, const CancellationToken& cancel,
    std::function<void(uint64_t, uint64_t)> progress) {
    std::lock_guard<std::mutex> lock(download_mutex_);
    if (!repository_ || !cache_ || !catalogue_)
        return Result<std::string>::fail(RemoteErrorCode::RepositoryUnavailable,
                                         "remote subsystem not initialized");
    if (auto existing = cache_->cached_path(sha256))
        return Result<std::string>::ok(*existing);
    auto file = catalogue_->get_file(sha256);
    uint64_t expected_size = file ? file->size : 0;
    auto temp = cache_->temp_path_for(sha256);
    RepositoryFileRef ref;
    ref.path = RemoteTrackResolver::repository_path_for_sha256(sha256);
    ref.sha256 = sha256;
    auto downloaded = repository_->download_file(ref, temp.string(), cancel, std::move(progress));
    if (!downloaded) {
        std::error_code ec;
        std::filesystem::remove(temp, ec);
        return Result<std::string>::fail(downloaded.error);
    }
    return cache_->admit_file(temp.string(), sha256, expected_size);
}
std::optional<Track> RemoteLibraryService::remote_track_to_track(
    const RemoteTrackInfo& info) const {
    Track t;
    t.title = info.title;
    t.artist = info.artist;
    t.album = info.album;
    t.album_artist = info.album_artist;
    t.genre = info.genre;
    t.track_number = info.track_no;
    t.disc_number = info.disc_no;
    t.year = info.year;
    if (catalogue_) {
        if (auto f = catalogue_->get_file(info.file_sha256); f && f->duration_ms > 0)
            t.duration = static_cast<int>(f->duration_ms / 1000);
    }
    // file_path stays local-only. Remote streams use MediaSource instead.
    t.file_path.clear();
    // Associate the local identity when one exists (never leak remote IDs
    // into the local Track.id namespace).
    if (storage_) {
        if (auto assoc = storage_->get_association_for_remote(info.id); assoc) {
            if (auto local = storage_->get_track(assoc->local_track_id); !local.id.empty())
                return local;
        }
    }
    return t;
}

Result<StorageManager::TrackAssociation> RemoteLibraryService::associate_local_file(
    const std::string& local_track_id, const std::string& local_path,
    const RemoteFileInfo& remote, const std::string& remote_track_id) {
    using Assoc = StorageManager::TrackAssociation;
    if (!storage_ || local_track_id.empty() || remote_track_id.empty())
        return Result<Assoc>::fail(RemoteErrorCode::Internal, "association inputs missing");
    auto match = TrackIdentityMatcher::match_local_to_remote(local_path, remote);
    if (!match.matched)
        return Result<Assoc>::fail(RemoteErrorCode::InvalidResponse,
                                   match.reason.empty() ? "no match" : match.reason);
    Assoc assoc;
    assoc.local_track_id = local_track_id;
    assoc.remote_track_id = remote_track_id;
    assoc.remote_sha256 = remote.sha256;
    assoc.match_method = match.method;
    assoc.confidence = match.confidence;
    if (!storage_->upsert_track_association(assoc))
        return Result<Assoc>::fail(RemoteErrorCode::Internal, "association store failed");
    return Result<Assoc>::ok(assoc);
}

namespace {
bool read_aws_profile_keypair(std::string& access_key_id, std::string& secret) {
    const char* home = std::getenv("HOME");
    if (!home) return false;
    std::ifstream in(std::string(home) + "/.aws/credentials");
    if (!in) return false;
    const char* profile_env = std::getenv("AWS_PROFILE");
    std::vector<std::string> candidates;
    if (profile_env && *profile_env) candidates.push_back(profile_env);
    candidates.push_back("hf-readonly");
    candidates.push_back("default");
    auto trim = [](std::string v) {
        auto bb = v.find_first_not_of(" \t\r");
        if (bb == std::string::npos) return std::string{};
        auto ee = v.find_last_not_of(" \t\r");
        return v.substr(bb, ee - bb + 1);
    };
    std::string line, section, found_id, found_secret;
    while (std::getline(in, line)) {
        auto pound = line.find('#');
        if (pound != std::string::npos) line = line.substr(0, pound);
        std::string t = trim(line);
        if (t.empty()) continue;
        if (t.front() == '[' && t.back() == ']') {
            section = t.substr(1, t.size() - 2);
            continue;
        }
        auto eq = t.find('=');
        if (eq == std::string::npos) continue;
        std::string key = trim(t.substr(0, eq));
        std::string val = trim(t.substr(eq + 1));
        for (const auto& cand : candidates) {
            if (section == cand) {
                if (key == "aws_access_key_id") found_id = val;
                if (key == "aws_secret_access_key") found_secret = val;
            }
        }
    }
    if (found_id.empty() || found_secret.empty()) return false;
    access_key_id = found_id;
    secret = found_secret;
    return true;
}
}  // namespace

void RemoteLibraryService::bootstrap_memory_credentials() {
    if (!auth_ || auth_->has_keypair() || auth_->has_token()) {
        std::cerr << "[bootstrap_memory_credentials] Already has keypair or token, skipping" << std::endl;
        return;
    }
    std::cerr << "[bootstrap_memory_credentials] No credentials yet, trying env vars..." << std::endl;
    const char* env_id = std::getenv("LOLLYPOP_HF_ACCESS_KEY_ID");
    const char* env_secret = std::getenv("LOLLYPOP_HF_SECRET_ACCESS_KEY");
    if (env_id && env_secret && *env_id && *env_secret) {
        std::cerr << "[bootstrap_memory_credentials] Found env vars, setting memory token" << std::endl;
        auth_->set_memory_token(std::string(env_id) + "\n" + env_secret);
        return;
    }
    std::cerr << "[bootstrap_memory_credentials] No env vars, trying AWS profile..." << std::endl;
    std::string akid, secret;
    if (read_aws_profile_keypair(akid, secret)) {
        std::cerr << "[bootstrap_memory_credentials] Found AWS profile credentials, setting memory token" << std::endl;
        auth_->set_memory_token(akid + "\n" + secret);
    } else {
        std::cerr << "[bootstrap_memory_credentials] No AWS profile credentials found" << std::endl;
    }
}

std::vector<Track> RemoteLibraryService::search_tracks(const std::string& query,
                                                      const CancellationToken& cancel) {
    std::vector<Track> out;
    if (!catalogue_ || query.empty()) return out;
    for (const auto& info : catalogue_->search_tracks(query)) {
        if (cancel.cancelled()) break;
        auto dto = remote_track_to_track(info);
        Track track = dto ? *dto : Track{};
        track.id = "remote:" + info.id;
        track.title = info.title;
        track.artist = info.artist;
        track.album = info.album;
        track.album_artist = info.album_artist;
        track.genre = info.genre;
        track.track_number = info.track_no;
        track.disc_number = info.disc_no;
        track.year = info.year;
        track.artwork_path.clear();
        if (auto f = catalogue_->get_file(info.file_sha256); f && f->duration_ms > 0)
            track.duration = static_cast<int>(f->duration_ms / 1000);
        // Prefetch artwork so the UI shows cover art immediately on search
        // results, while the actual audio stays lazy (resolved at play time).
        if (!info.artwork_sha256.empty())
            track.artwork_path = prefetch_artwork(info, cancel);
        out.push_back(track);
    }
    return out;
}

std::string RemoteLibraryService::prefetch_artwork(
    const RemoteTrackInfo& info, const CancellationToken& cancel) {
    if (!repository_ || !cache_ || info.artwork_sha256.empty()) return {};
    // Reuse artwork already in the remote media cache.
    if (auto cached = cache_->cached_path(info.artwork_sha256)) return *cached;

    std::vector<std::pair<std::string, uint64_t>> candidates;
    auto add_candidate = [&](const std::string& path, uint64_t expected_size) {
        if (path.empty()) return;
        for (const auto& existing : candidates) {
            if (existing.first == path) return;
        }
        candidates.emplace_back(path, expected_size);
    };

    if (auto art_file = catalogue_->get_file(info.artwork_sha256);
        art_file && !art_file->repository_path.empty()) {
        add_candidate(art_file->repository_path, art_file->size);
    }
    // Older catalogues have no artwork files row even though the publisher
    // uploaded the object under artwork/<sha>.<ext>. Fall back to the
    // convention; admit_file still enforces SHA-256 verification.
    add_candidate("artwork/" + info.artwork_sha256 + ".jpg", 0);
    add_candidate("artwork/" + info.artwork_sha256 + ".png", 0);
    add_candidate("artwork/" + info.artwork_sha256 + ".webp", 0);

    for (const auto& [path, expected_size] : candidates) {
        RepositoryFileRef ref;
        ref.path = path;
        ref.sha256 = info.artwork_sha256;
        auto temp = cache_->temp_path_for(info.artwork_sha256);
        std::error_code ec;
        std::filesystem::remove(temp, ec);
        auto downloaded = repository_->download_file(ref, temp.string(), cancel, {});
        if (!downloaded) {
            std::filesystem::remove(temp, ec);
            continue;
        }
        auto admitted = cache_->admit_file(temp.string(), info.artwork_sha256,
                                           expected_size);
        if (admitted) return *admitted.value;
    }
    return {};
}

std::vector<Track> RemoteLibraryService::get_all_remote_tracks(
    int limit, bool prefetch_art, const CancellationToken& cancel) {
    std::vector<Track> out;
    if (!catalogue_) return out;
    for (const auto& info : catalogue_->get_all_tracks(limit)) {
        if (cancel.cancelled()) break;
        auto dto = remote_track_to_track(info);
        Track track = dto ? *dto : Track{};
        track.id = "remote:" + info.id;
        track.title = info.title;
        track.artist = info.artist;
        track.album = info.album;
        track.album_artist = info.album_artist;
        track.genre = info.genre;
        track.track_number = info.track_no;
        track.disc_number = info.disc_no;
        track.year = info.year;
        track.artwork_path.clear();
        if (auto f = catalogue_->get_file(info.file_sha256); f && f->duration_ms > 0)
            track.duration = static_cast<int>(f->duration_ms / 1000);
        if (!info.artwork_sha256.empty()) {
            if (prefetch_art) {
                track.artwork_path = prefetch_artwork(info, cancel);
            } else if (cache_) {
                if (auto cached = cache_->cached_path(info.artwork_sha256))
                    track.artwork_path = *cached;
            }
        }
        out.push_back(track);
    }
    return out;
}

}  // namespace lollypop
