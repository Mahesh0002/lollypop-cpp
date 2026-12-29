#include "remote/remote_library_service.hpp"
#include "remote/remote_artwork_prefetcher.hpp"
#include "remote/remote_util.hpp"
#include "remote/track_identity_matcher.hpp"
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <unordered_map>
#include <utility>
#include <vector>
namespace lollypop {
namespace {
// Bound how many artwork jobs a single catalogue page may enqueue so a large
// result set never floods the 2-worker prefetcher.
constexpr int kMaxArtworkEnqueuesPerPage = 16;
}  // namespace
RemoteLibraryService::RemoteLibraryService(StorageManager* storage,
                                           std::filesystem::path data_root,
                                           std::filesystem::path config_dir)
    : storage_(storage), data_root_(std::move(data_root)), config_dir_(std::move(config_dir)) {}
RemoteLibraryService::~RemoteLibraryService() { shutdown(); }
bool RemoteLibraryService::initialize(const RemoteLibrarySettings& settings) {
    shutdown();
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

    // Dedicated short-timeout transport for artwork warming, mirroring the
    // repository's host allowlist (supports custom S3 endpoints as well as HF).
    // Playback keeps the repository client's default (longer) transport timeouts.
    artwork_transport_ = std::make_unique<RemoteMediaTransport>(
        repository_ ? repository_->host_allowlist() : std::vector<std::string>{});
    artwork_transport_->set_timeouts(5, 1024, 10);

    artwork_prefetcher_ = std::make_unique<RemoteArtworkPrefetcher>(
        repository_.get(), catalogue_.get(), cache_.get(),
        artwork_transport_.get(),
        [this](const ArtworkPrefetchResult& result) {
            if (!result.ok || result.cached_path.empty()) return;
            std::function<void(std::string, std::string)> cb;
            {
                std::lock_guard<std::mutex> lock(artwork_callback_mutex_);
                cb = on_artwork_ready_;
            }
            if (cb) cb(result.artwork_sha256, result.cached_path);
        });
    artwork_prefetcher_->start();
    return true;
}
void RemoteLibraryService::set_settings(const RemoteLibrarySettings& settings) {
    settings_ = settings;
    if (cache_) cache_->set_cache_limit(settings.cache_limit_bytes);
}
void RemoteLibraryService::shutdown() {
    {
        std::lock_guard<std::mutex> lock(artwork_callback_mutex_);
        on_artwork_ready_ = nullptr;
    }
    if (artwork_prefetcher_) artwork_prefetcher_->shutdown();
    artwork_prefetcher_.reset();
    artwork_transport_.reset();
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
    const RemoteTrackInfo& info, const RemoteFileInfo* file) const {
    Track t;
    t.title = info.title;
    t.artist = info.artist;
    t.album = info.album;
    t.album_artist = info.album_artist;
    t.genre = info.genre;
    t.track_number = info.track_no;
    t.disc_number = info.disc_no;
    t.year = info.year;
    if (file) {
        if (file->duration_ms > 0)
            t.duration = static_cast<int>(file->duration_ms / 1000);
    } else if (catalogue_) {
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

// Default: one page (200 rows capped at 50 by get_all_remote_tracks).
std::vector<Track> RemoteLibraryService::search_tracks(const std::string& query,
                                                      const CancellationToken& cancel) {
    return search_tracks(query, 50, 0, cancel);
}

// Pagination-aware search.
std::vector<Track> RemoteLibraryService::search_tracks(const std::string& query,
                                                      int limit,
                                                      int offset,
                                                      const CancellationToken& cancel) {
    std::vector<Track> out;
    if (!catalogue_ || query.empty() || limit <= 0 || offset < 0) return out;
    const auto infos = catalogue_->search_tracks(query, limit, offset);
    // Batch all file_sha256 lookups into a single catalogue query ...
    std::vector<std::string> shas;
    shas.reserve(infos.size());
    for (const auto& info : infos)
        if (!info.file_sha256.empty()) shas.push_back(info.file_sha256);
    auto files = catalogue_->get_files(shas);
    out.reserve(infos.size());
    for (size_t i = 0; i < infos.size(); ++i) {
        if (cancel.cancelled()) break;
        const auto& info = infos[i];
        const RemoteFileInfo* file = nullptr;
        if (!info.file_sha256.empty()) {
            auto it = files.find(info.file_sha256);
            if (it != files.end()) file = &it->second;
        }
        auto dto = remote_track_to_track(info, file);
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
        track.artwork_sha256 = info.artwork_sha256;
        if (file && file->duration_ms > 0)
            track.duration = static_cast<int>(file->duration_ms / 1000);
        if (!info.artwork_sha256.empty() && cache_) {
            if (auto cached = cache_->cached_path(info.artwork_sha256))
                track.artwork_path = *cached;
        }
        out.push_back(std::move(track));
    }
    // Warm artwork for the visible page asynchronously. Delivery goes through
    // on_artwork_ready_; search_tracks() itself never blocks on the network.
    int prefetch_budget = kMaxArtworkEnqueuesPerPage;
    for (const auto& info : infos) {
        if (prefetch_budget <= 0 || cancel.cancelled()) break;
        if (info.artwork_sha256.empty()) continue;
        prefetch_artwork(info, cancel);
        --prefetch_budget;
    }
    return out;
}

std::vector<Track> RemoteLibraryService::get_tracks_by_ids(
    const std::vector<std::string>& track_ids, bool prefetch_art) {
    std::vector<Track> out;
    if (!catalogue_ || track_ids.empty()) return out;

    std::vector<std::string> remote_ids;
    remote_ids.reserve(track_ids.size());
    for (const auto& id : track_ids) {
        if (id.rfind("remote:", 0) == 0 && id.size() > 7)
            remote_ids.push_back(id.substr(7));
    }
    if (remote_ids.empty()) return out;

    const auto infos = catalogue_->get_tracks(remote_ids);
    std::vector<std::string> shas;
    shas.reserve(infos.size());
    for (const auto& kv : infos) {
        if (!kv.second.file_sha256.empty()) shas.push_back(kv.second.file_sha256);
    }
    const auto files = catalogue_->get_files(shas);
    int prefetch_budget = prefetch_art ? kMaxArtworkEnqueuesPerPage : 0;
    CancellationToken cancel;
    out.reserve(track_ids.size());
    for (const auto& id : track_ids) {
        if (id.rfind("remote:", 0) != 0) continue;
        auto it = infos.find(id.substr(7));
        if (it == infos.end()) continue;
        const auto& info = it->second;
        const RemoteFileInfo* file = nullptr;
        if (!info.file_sha256.empty()) {
            auto fit = files.find(info.file_sha256);
            if (fit != files.end()) file = &fit->second;
        }
        out.push_back(make_remote_track(info, prefetch_art, cancel, file,
                                        &prefetch_budget));
    }
    return out;
}

std::string RemoteLibraryService::prefetch_artwork(
    const RemoteTrackInfo& info, const CancellationToken& cancel) {
    if (!repository_ || !cache_ || info.artwork_sha256.empty() ||
        cancel.cancelled()) return {};
    // Reuse artwork already in the remote media cache.
    if (auto cached = cache_->cached_path(info.artwork_sha256)) return *cached;
    // Cache miss: enqueue an async, short-timeout fetch at visible priority.
    // Delivery happens via on_artwork_ready_callback; this call never blocks.
    if (artwork_prefetcher_) {
        artwork_prefetcher_->enqueue(info.artwork_sha256, /*priority=*/1);
    }
    return {};
}

std::string RemoteLibraryService::request_artwork(
    const std::string& artwork_sha256) {
    if (artwork_sha256.empty() || !cache_ || !artwork_prefetcher_) return {};
    if (auto cached = cache_->cached_path(artwork_sha256)) return *cached;
    artwork_prefetcher_->enqueue(artwork_sha256, /*priority=*/1);
    return {};
}

std::unordered_map<std::string, int> RemoteLibraryService::get_remote_play_counts() const {
    if (!storage_) return {};
    return storage_->get_remote_play_counts();
}

void RemoteLibraryService::set_artwork_ready_callback(
    std::function<void(std::string artwork_sha256, std::string cached_path)> cb) {
    std::lock_guard<std::mutex> lock(artwork_callback_mutex_);
    on_artwork_ready_ = std::move(cb);
}

Track RemoteLibraryService::make_remote_track(const RemoteTrackInfo& info,
                                              bool prefetch_art,
                                              const CancellationToken& cancel,
                                              const RemoteFileInfo* file,
                                              int* prefetch_budget,
                                              const std::unordered_map<std::string, int>* play_counts) {
    auto dto = remote_track_to_track(info, file);
    Track track = dto ? *dto : Track{};
    track.id = "remote:" + info.id;
    if (play_counts) {
        auto it = play_counts->find(track.id);
        if (it != play_counts->end()) track.play_count = it->second;
    }
    track.title = info.title;
    track.artist = info.artist;
    track.album = info.album;
    track.album_artist = info.album_artist;
    track.genre = info.genre;
    track.track_number = info.track_no;
    track.disc_number = info.disc_no;
    track.year = info.year;
    track.artwork_path.clear();
    track.artwork_sha256 = info.artwork_sha256;
    // Duration already resolved from the batched file lookup (or from a local
    // association via remote_track_to_track). No per-track get_file() here.
    if (file && file->duration_ms > 0)
        track.duration = static_cast<int>(file->duration_ms / 1000);
    if (!info.artwork_sha256.empty()) {
        const bool allow_enqueue = prefetch_art &&
                                   (!prefetch_budget || *prefetch_budget > 0);
        if (allow_enqueue) {
            track.artwork_path = prefetch_artwork(info, cancel);
            if (prefetch_budget) --*prefetch_budget;
        } else if (cache_) {
            if (auto cached = cache_->cached_path(info.artwork_sha256))
                track.artwork_path = *cached;
        }
    }
    return track;
}

std::vector<Track> RemoteLibraryService::get_all_remote_tracks(
    int limit, bool prefetch_art, const CancellationToken& cancel, int offset) {
    std::vector<Track> out;
    if (!catalogue_ || limit <= 0 || offset < 0) return out;
    // Cap a single-shot cloud load to one page so the UI never builds hundreds
    // of rows at once. Page through (limit, offset) for more.
    if (limit > 50) limit = 50;
    const auto infos = catalogue_->get_all_tracks(limit, offset);
    // Batch all file_sha256 lookups into a single catalogue query (one
    // connection, one WHERE sha256 IN (...) query) instead of one get_file()
    // per track inside remote_track_to_track / make_remote_track.
    std::vector<std::string> shas;
    shas.reserve(infos.size());
    if (cancel.cancelled()) return out;
    for (const auto& info : infos)
        if (!info.file_sha256.empty()) shas.push_back(info.file_sha256);
    auto files = catalogue_->get_files(shas);
    const auto play_counts = get_remote_play_counts();
    out.reserve(infos.size());
    int prefetch_budget = kMaxArtworkEnqueuesPerPage;
    for (const auto& info : infos) {
        if (cancel.cancelled()) break;
        const RemoteFileInfo* file = nullptr;
        if (!info.file_sha256.empty()) {
            auto it = files.find(info.file_sha256);
            if (it != files.end()) file = &it->second;
        }
        out.push_back(make_remote_track(info, prefetch_art, cancel, file,
                                        &prefetch_budget, &play_counts));
    }
    return out;
}

std::vector<Track> RemoteLibraryService::get_recently_played_remote_tracks(
    int limit, int offset, bool prefetch_art, const CancellationToken& cancel) {
    std::vector<Track> out;
    if (!storage_ || !catalogue_ || limit <= 0 || offset < 0) return out;
    const auto ids = storage_->get_recently_played_remote_track_ids(limit, offset);
    std::vector<std::string> remote_ids;
    remote_ids.reserve(ids.size());
    for (const auto& full_id : ids) {
        remote_ids.push_back(full_id.rfind("remote:", 0) == 0
                                 ? full_id.substr(7) : full_id);
    }
    // One catalogue connection for all history track rows (instead of one
    // get_track() connection per history entry).
    auto tracks_by_id = catalogue_->get_tracks(remote_ids);
    std::vector<RemoteTrackInfo> infos;
    infos.reserve(remote_ids.size());
    for (const auto& id : remote_ids) {
        if (cancel.cancelled()) break;
        auto it = tracks_by_id.find(id);
        if (it != tracks_by_id.end()) infos.push_back(it->second);
    }
    // Batch the per-track file lookups into one catalogue query instead of one
    // get_file() per track inside make_remote_track / remote_track_to_track.
    std::vector<std::string> shas;
    shas.reserve(infos.size());
    if (cancel.cancelled()) return out;
    for (const auto& info : infos)
        if (!info.file_sha256.empty()) shas.push_back(info.file_sha256);
    auto files = catalogue_->get_files(shas);
    const auto play_counts = get_remote_play_counts();
    out.reserve(infos.size());
    int prefetch_budget = kMaxArtworkEnqueuesPerPage;
    for (const auto& info : infos) {
        if (cancel.cancelled()) break;
        const RemoteFileInfo* file = nullptr;
        if (!info.file_sha256.empty()) {
            auto it = files.find(info.file_sha256);
            if (it != files.end()) file = &it->second;
        }
        out.push_back(make_remote_track(info, prefetch_art, cancel, file,
                                        &prefetch_budget, &play_counts));
    }
    return out;
}

std::vector<Album> RemoteLibraryService::get_remote_album_page(
    int limit, int offset, const CancellationToken& /*cancel*/) {
    std::vector<Album> out;
    if (!catalogue_ || limit <= 0 || offset < 0) return out;
    for (const auto& info : catalogue_->get_all_albums(limit, offset)) {
        Album album;
        album.id = info.title + "||" + info.artist;
        album.title = info.title;
        album.artist = info.artist;
        album.year = info.year;
        if (!info.artwork_sha256.empty() && cache_) {
            if (auto cached = cache_->cached_path(info.artwork_sha256))
                album.artwork_path = *cached;
        }
        for (const auto& track_id : info.track_ids)
            album.track_ids.push_back("remote:" + track_id);
        out.push_back(std::move(album));
    }
    return out;
}

std::vector<Album> RemoteLibraryService::get_recently_played_remote_album_page(
    int limit, int offset, const CancellationToken& cancel) {
    std::vector<Album> out;
    if (!storage_ || !catalogue_ || limit <= 0 || offset < 0) return out;
    // Build the distinct album order from recent remote listening history.
    const auto ids = storage_->get_recently_played_remote_track_ids(10000, 0);
    std::vector<std::string> remote_ids;
    remote_ids.reserve(ids.size());
    for (const auto& full_id : ids) {
        remote_ids.push_back(full_id.rfind("remote:", 0) == 0
                                 ? full_id.substr(7) : full_id);
    }
    // One catalogue connection for all history rows instead of one get_track()
    // per entry.
    auto tracks_by_id = catalogue_->get_tracks(remote_ids);
    std::unordered_map<std::string, size_t> index_by_key;
    std::vector<Album> albums;
    for (const auto& remote_id : remote_ids) {
        if (cancel.cancelled()) break;
        auto found = tracks_by_id.find(remote_id);
        if (found == tracks_by_id.end()) continue;
        const auto& info = found->second;
        if (info.album.empty()) continue;
        const std::string key = info.album + "||" + info.artist;
        auto it = index_by_key.find(key);
        size_t idx = 0;
        if (it == index_by_key.end()) {
            Album album;
            album.id = key;
            album.title = info.album;
            album.artist = info.artist;
            album.year = info.year;
            if (!info.artwork_sha256.empty() && cache_) {
                if (auto cached = cache_->cached_path(info.artwork_sha256))
                    album.artwork_path = *cached;
            }
            idx = albums.size();
            index_by_key.emplace(key, idx);
            albums.push_back(std::move(album));
        } else {
            idx = it->second;
        }
        albums[idx].track_ids.push_back("remote:" + info.id);
    }
    const size_t start = static_cast<size_t>(offset);
    if (start >= albums.size()) return out;
    const size_t end = std::min(albums.size(), start + static_cast<size_t>(limit));
    out.reserve(end - start);
    for (size_t i = start; i < end; ++i) out.push_back(std::move(albums[i]));
    return out;
}

std::vector<Artist> RemoteLibraryService::get_remote_artist_page(
    int limit, int offset, const CancellationToken& cancel) {
    std::vector<Artist> out;
    if (!catalogue_ || limit <= 0 || offset < 0) return out;
    for (const auto& info : catalogue_->get_all_artists(limit, offset)) {
        if (cancel.cancelled()) break;
        Artist artist;
        artist.id = info.name;
        artist.name = info.name;
        if (!info.artwork_sha256.empty() && cache_) {
            if (auto cached = cache_->cached_path(info.artwork_sha256))
                artist.artwork_path = *cached;
        }
        artist.album_ids = info.albums;
        out.push_back(std::move(artist));
    }
    return out;
}

std::vector<Album> RemoteLibraryService::get_remote_genre_page(
    int limit, int offset, const CancellationToken& cancel) {
    std::vector<Album> out;
    if (!catalogue_ || limit <= 0 || offset < 0) return out;
    int prefetch_budget = kMaxArtworkEnqueuesPerPage;
    for (const auto& info : catalogue_->get_all_genres(limit, offset)) {
        if (cancel.cancelled()) break;
        Album genre;
        genre.id = "genre:" + info.name;
        genre.title = info.name;
        genre.artist = std::to_string(info.album_count) + " albums \u2022 " +
                       std::to_string(info.track_count) + " songs";
        // Prefer a cached cover among this genre's tracks, then enqueue one
        // bounded async fetch so the card gains artwork on a later refresh.
        for (const auto& sha : info.artwork_candidates) {
            if (genre.artwork_sha256.empty()) genre.artwork_sha256 = sha;
            if (cache_) {
                if (auto cached = cache_->cached_path(sha)) {
                    genre.artwork_path = *cached;
                    genre.artwork_sha256 = sha;
                    break;
                }
            }
        }
        if (genre.artwork_path.empty() && !genre.artwork_sha256.empty() &&
            prefetch_budget > 0) {
            RemoteTrackInfo probe;
            probe.artwork_sha256 = genre.artwork_sha256;
            prefetch_artwork(probe, cancel);
            --prefetch_budget;
        }
        genre.track_ids.reserve(info.track_ids.size());
        for (const auto& id : info.track_ids)
            genre.track_ids.push_back("remote:" + id);
        out.push_back(std::move(genre));
    }
    return out;
}

std::vector<Track> RemoteLibraryService::get_remote_tracks_by_genre(
    const std::string& genre, int limit, int offset, bool prefetch_art,
    const CancellationToken& cancel) {
    std::vector<Track> out;
    if (!catalogue_ || genre.empty() || limit <= 0 || offset < 0) return out;
    if (limit > 50) limit = 50;
    const auto infos = catalogue_->get_tracks_by_genre(genre, limit, offset);
    std::vector<std::string> shas;
    shas.reserve(infos.size());
    for (const auto& info : infos)
        if (!info.file_sha256.empty()) shas.push_back(info.file_sha256);
    auto files = catalogue_->get_files(shas);
    const auto play_counts = get_remote_play_counts();
    out.reserve(infos.size());
    int prefetch_budget = kMaxArtworkEnqueuesPerPage;
    for (const auto& info : infos) {
        if (cancel.cancelled()) break;
        const RemoteFileInfo* file = nullptr;
        if (!info.file_sha256.empty()) {
            auto it = files.find(info.file_sha256);
            if (it != files.end()) file = &it->second;
        }
        out.push_back(make_remote_track(info, prefetch_art, cancel, file,
                                        &prefetch_budget, &play_counts));
    }
    return out;
}

}  // namespace lollypop
