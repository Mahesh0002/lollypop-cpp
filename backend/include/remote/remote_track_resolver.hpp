#pragma once
#include <functional>
#include <optional>
#include <string>
#include "media_source.hpp"
#include "remote/cancellation.hpp"
#include "remote/remote_catalogue.hpp"
#include "remote/remote_error.hpp"
#include "remote/remote_media_cache.hpp"
#include "remote/repository_client.hpp"
#include "manager.hpp"
namespace lollypop {
// [NEW] Source-selection authority (spec 6.2). Decides Local / Cloud /
// Automatic. This is independent of PlaybackSourceManager (Internal vs
// External MPRIS), which decides who owns playback.
enum class MediaOrigin { Local, Remote, RemoteCache };
enum class SourcePreference { Local, Cloud, Automatic };
SourcePreference parse_source_preference(const std::string& value);
const char* source_preference_name(SourcePreference p);
struct ResolveRequest {
    std::string local_track_id;
    std::string local_file_path;
    std::string remote_track_id;
    SourcePreference preference = SourcePreference::Automatic;
    uint64_t request_generation = 0;
};
struct ResolveResult {
    MediaSource source;
    MediaOrigin origin = MediaOrigin::Local;
    std::string remote_track_id;
    std::string content_sha256;
    std::string repository_path;  // publisher object key override, may be empty
    std::string display_title;
    std::string display_artist;
    std::string display_album;
    double duration_seconds = 0.0;
    uint64_t request_generation = 0;
    RemoteError error;
};
class RemoteTrackResolver {
public:
    using LocalLookup = std::function<std::optional<std::string>(const std::string&)>;
    RemoteTrackResolver(StorageManager* storage, RemoteCatalogueManager* catalogue,
                        RemoteMediaCache* cache, IRepositoryClient* repository);
    // Metadata-only resolution (no network): picks local, cache, or remote
    // intent. Network URL resolution happens in resolve_stream_url().
    Result<ResolveResult> resolve_metadata(const ResolveRequest& request) const;
    Result<ResolveResult> resolve_stream_url(ResolveResult result,
                                             const CancellationToken& cancel) const;
    // Single entry point: metadata + optional stream URL resolution.
    // Returns fully resolved playable source (local file, cached, or remote URL).
    Result<ResolveResult> resolve_full(const ResolveRequest& request,
                                       const CancellationToken& cancel) const;
    static std::string repository_path_for_sha256(const std::string& sha256);
private:
    StorageManager* storage_ = nullptr;
    RemoteCatalogueManager* catalogue_ = nullptr;
    RemoteMediaCache* cache_ = nullptr;
    IRepositoryClient* repository_ = nullptr;
};
}  // namespace lollypop
