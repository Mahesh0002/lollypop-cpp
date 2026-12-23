#include "remote/remote_track_resolver.hpp"
#include <filesystem>
#include <iostream>
#include <utility>
namespace lollypop {
SourcePreference parse_source_preference(const std::string& value) {
    if (value == "local") return SourcePreference::Local;
    if (value == "cloud") return SourcePreference::Cloud;
    return SourcePreference::Automatic;
}
const char* source_preference_name(SourcePreference p) {
    switch (p) {
        case SourcePreference::Local: return "local";
        case SourcePreference::Cloud: return "cloud";
        case SourcePreference::Automatic: return "automatic";
    }
    return "automatic";
}
std::string RemoteTrackResolver::repository_path_for_sha256(const std::string& sha256) {
    return "media/" + sha256 + ".flac";
}
RemoteTrackResolver::RemoteTrackResolver(StorageManager* storage,
                                         RemoteCatalogueManager* catalogue,
                                         RemoteMediaCache* cache,
                                         IRepositoryClient* repository)
    : storage_(storage), catalogue_(catalogue), cache_(cache), repository_(repository) {}
Result<ResolveResult> RemoteTrackResolver::resolve_metadata(
    const ResolveRequest& request) const {
    ResolveResult out;
    out.request_generation = request.request_generation;
    out.remote_track_id = request.remote_track_id;

    std::optional<RemoteTrackInfo> remote_track;
    std::optional<RemoteFileInfo> remote_file;
    if (catalogue_ && !request.remote_track_id.empty()) {
        remote_track = catalogue_->get_track(request.remote_track_id);
        if (remote_track) remote_file = catalogue_->get_file(remote_track->file_sha256);
    }
    // Association fallback: local -> remote.
    if (!remote_track && storage_ && !request.local_track_id.empty()) {
        if (auto assoc = storage_->get_association_for_local(request.local_track_id);
            assoc && !assoc->remote_track_id.empty() && catalogue_) {
            remote_track = catalogue_->get_track(assoc->remote_track_id);
            if (remote_track) {
                out.remote_track_id = assoc->remote_track_id;
                remote_file = catalogue_->get_file(remote_track->file_sha256);
            }
        }
    }

    const bool local_exists = !request.local_file_path.empty() &&
        std::filesystem::exists(request.local_file_path);
    std::optional<std::string> cache_path;
    if (remote_file && cache_) {
        cache_path = cache_->cached_path(remote_file->sha256);
    }

    auto fill_remote_display = [&]() {
        if (remote_track) {
            out.display_title = remote_track->title;
            out.display_artist = remote_track->artist;
            out.display_album = remote_track->album;
            out.content_sha256 = remote_track->file_sha256;
        }
        if (remote_file) out.repository_path = remote_file->repository_path;
        if (remote_file && remote_file->duration_ms > 0)
            out.duration_seconds = static_cast<double>(remote_file->duration_ms) / 1000.0;
    };

    switch (request.preference) {
        case SourcePreference::Local: {
            if (!local_exists)
                return Result<ResolveResult>::fail(RemoteErrorCode::NotFound,
                                                   "local file unavailable");
            out.origin = MediaOrigin::Local;
            out.source = MediaSource{MediaTransport::LocalFile, request.local_file_path, "local", "", 0};
            fill_remote_display();
            return Result<ResolveResult>::ok(std::move(out));
        }
        case SourcePreference::Cloud: {
            if (!remote_track)
                return Result<ResolveResult>::fail(RemoteErrorCode::NotFound,
                                                   "remote track unavailable");
            fill_remote_display();
            if (cache_path) {
                out.origin = MediaOrigin::RemoteCache;
                out.source = MediaSource{MediaTransport::LocalFile, *cache_path, "remote-cache", "", 0};
                return Result<ResolveResult>::ok(std::move(out));
            }
            out.origin = MediaOrigin::Remote;
            out.source.transport = MediaTransport::HttpStream;
            out.source.origin_label = "remote";
            out.source.uri.clear();  // populated by resolve_stream_url()
            return Result<ResolveResult>::ok(std::move(out));
        }
        case SourcePreference::Automatic: {
            fill_remote_display();
            if (local_exists) {
                out.origin = MediaOrigin::Local;
                out.source = MediaSource{MediaTransport::LocalFile, request.local_file_path, "local", "", 0};
                return Result<ResolveResult>::ok(std::move(out));
            }
            if (remote_track) {
                if (cache_path) {
                    out.origin = MediaOrigin::RemoteCache;
                    out.source = MediaSource{MediaTransport::LocalFile, *cache_path, "remote-cache", "", 0};
                    return Result<ResolveResult>::ok(std::move(out));
                }
                out.origin = MediaOrigin::Remote;
                out.source.transport = MediaTransport::HttpStream;
                out.source.origin_label = "remote";
                out.source.uri.clear();
                return Result<ResolveResult>::ok(std::move(out));
            }
            return Result<ResolveResult>::fail(RemoteErrorCode::NotFound,
                                               "no local or remote source");
        }
    }
    return Result<ResolveResult>::fail(RemoteErrorCode::Internal, "bad preference");
}
Result<ResolveResult> RemoteTrackResolver::resolve_stream_url(
    ResolveResult result, const CancellationToken& cancel) const {
    if (result.origin != MediaOrigin::Remote) return Result<ResolveResult>::ok(std::move(result));
    if (!repository_)
        return Result<ResolveResult>::fail(RemoteErrorCode::RepositoryUnavailable,
                                           "no repository client");
    if (result.content_sha256.empty())
        return Result<ResolveResult>::fail(RemoteErrorCode::NotFound, "no remote file");
    RepositoryFileRef ref;
    ref.path = !result.repository_path.empty()
                   ? result.repository_path
                   : repository_path_for_sha256(result.content_sha256);
    ref.sha256 = result.content_sha256;
    auto resolved = repository_->resolve_file(ref, cancel);
    if (!resolved) return Result<ResolveResult>::fail(resolved.error);
    result.source.uri = resolved.value->url;
    result.source.transport = MediaTransport::HttpStream;
    return Result<ResolveResult>::ok(std::move(result));
}

Result<ResolveResult> RemoteTrackResolver::resolve_full(
    const ResolveRequest& request, const CancellationToken& cancel) const {
    if (cancel.cancelled())
        return Result<ResolveResult>::fail(RemoteErrorCode::Cancelled, "cancelled");
    auto meta = resolve_metadata(request);
    if (!meta) return meta;
    if (meta.value.value().origin != MediaOrigin::Remote) return meta;
    if (cancel.cancelled())
        return Result<ResolveResult>::fail(RemoteErrorCode::Cancelled, "cancelled");
    return resolve_stream_url(std::move(meta.value.value()), cancel);
}
}  // namespace lollypop
