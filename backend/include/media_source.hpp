#pragma once
#include <cstdint>
#include <optional>
#include <string>
namespace lollypop {
// [NEW] Engine-level source descriptor. The engine never sees HF, auth,
// catalogue, or repository types.
enum class MediaTransport { LocalFile, HttpStream, CachedStream };
struct MediaSource {
    MediaTransport transport = MediaTransport::LocalFile;
    std::string uri;           // file://, absolute path, or https://
    std::string origin_label;  // diagnostics/UI only
    std::string content_id;    // sha256 or remote object identity (cached streams)
    uint64_t total_size = 0;   // total compressed size in bytes (cached streams)
};
struct LoadOptions {
    uint64_t load_generation = 0;
    bool allow_seek = true;
    std::optional<double> expected_duration;
    int buffer_duration_ms = 0;
};
enum class LoadState { Idle, Resolving, Loading, Ready, Playing, Failed, Cancelled };
inline const char* load_state_name(LoadState s) {
    switch (s) {
        case LoadState::Idle: return "idle";
        case LoadState::Resolving: return "resolving";
        case LoadState::Loading: return "loading";
        case LoadState::Ready: return "ready";
        case LoadState::Playing: return "playing";
        case LoadState::Failed: return "failed";
        case LoadState::Cancelled: return "cancelled";
    }
    return "unknown";
}
}  // namespace lollypop
