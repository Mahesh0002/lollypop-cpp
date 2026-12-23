/**
 * Lollypop C++ - Audio Engine
 * GStreamer-based audio playback with visualization support
 */

#pragma once

#include <string>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include "media_source.hpp"
#include "types.hpp"

namespace lollypop {

class RemoteMediaRamCache;
class RemoteMediaCache;
class RemoteMediaTransport;

class AudioEngine {
public:
    enum class PlaybackState {
        Stopped,
        Playing,
        Paused,
        Buffering,
        Error
    };

    using PositionCallback = std::function<void(double position, double duration)>;
    using StateCallback = std::function<void(PlaybackState state)>;
    using EndOfStreamCallback = std::function<void()>;
    using ErrorCallback = std::function<void(const std::string& error)>;
    using VizSamplesCallback = std::function<void(const float* samples,
                                                   size_t count)>;
    using TrackSwappedCallback = std::function<void(const std::string& new_path)>;
    // [NEW] Asynchronous load lifecycle (spec 5.1). request_id is the engine
    // load generation returned by load_source().
    using LoadStateCallback = std::function<void(uint64_t request_id,
                                                 LoadState state,
                                                 const std::string& error)>;
    using BufferingProgressCallback = std::function<void(int percent)>;

    AudioEngine();
    ~AudioEngine();

    AudioEngine(const AudioEngine&) = delete;
    AudioEngine& operator=(const AudioEngine&) = delete;

    bool initialize();
    void shutdown();

    // Playback control
    // [CHANGED] Now async: returns engine request ID (0 on failure).
    // Completion reported via load-state callback. Does not block on GStreamer state waits.
    uint64_t load_track(const std::string& file_path);
    // [NEW] Non-blocking source load. Returns the engine request ID
    // immediately; completion is reported via the load-state callback on the
    // main context. Never blocks the caller on GStreamer state waits.
    uint64_t load_source(const MediaSource& source, const LoadOptions& options);
    void cancel_load(uint64_t request_id);
    void play();
    void pause();
    void stop();
    void seek(double position_seconds);
    bool can_seek() const;
    void set_volume(double volume);  // 0.0 - 1.0
    double get_volume() const;

    // Output sink routing. Empty name = system default sink. Retargets
    // the live pulsesink immediately (no pipeline rebuild) and applies
    // to every future pipeline.
    void set_output_device(const std::string& sink_name);
    std::string get_output_device() const;
    // Enumerated sinks via pactl; empty when pactl is unavailable.
    std::vector<AudioOutputDevice> list_output_devices() const;

    // Attempt to recover from an error by rebuilding the pipeline and
    // reloading the last track. Returns true if recovery succeeded.
    bool recover_from_error();

    // Gapless playback support
    void set_gapless_enabled(bool enabled);
    bool is_gapless_enabled() const;
    // Preload the next track for gapless transition. Call when the next track
    // is known (e.g. when current track starts). The track's chunks are
    // prefetched into the RAM cache so the transition is immediate.
    void preload_next_track(const MediaSource& source);
    void clear_preloaded_next_track();
    // Called when the current track ends: swaps to the preloaded next track
    // without stopping the pipeline. Returns true if the swap happened.
    bool commit_next_track();
    // Whether a next track is preloaded and ready for gapless commit.
    bool has_preloaded_next() const;

    // --- Audio format / bit-perfect diagnostics (spec 9.2) ---
    // Source format as negotiated by decodebin (sample rate, channels, format).
    int get_source_sample_rate() const;
    int get_source_channels() const;
    std::string get_source_format() const;
    // Output format as negotiated by the audio sink (sample rate, channels).
    int get_output_sample_rate() const;
    int get_output_channels() const;
    std::string get_output_format() const;
    // Strict bit-perfect mode: disables DSP/EQ/ReplayGain/volume processing
    // and reports verified only when the output path supports it.
    void set_bit_perfect_mode(bool enabled);
    bool is_bit_perfect_mode() const;
    bool is_bit_perfect_verified() const;

    // State queries
    PlaybackState get_state() const;
    std::optional<double> get_position() const;
    std::optional<double> get_duration() const;

    // Get the visualization branch sample rate (for VisualizerEngine FFT accuracy)
    double get_viz_sample_rate() const;

    // Callbacks
    void set_position_callback(PositionCallback cb);
    void set_state_callback(StateCallback cb);
    void set_eos_callback(EndOfStreamCallback cb);
    void set_error_callback(ErrorCallback cb);
    void set_viz_samples_callback(VizSamplesCallback cb);
    void set_track_swapped_callback(TrackSwappedCallback cb);
    void set_load_state_callback(LoadStateCallback cb);
    void set_buffering_progress_callback(BufferingProgressCallback cb);

    // Dependencies for cached stream playback (spec 7/8). Injected by the
    // controller before load_source() with MediaTransport::CachedStream.
    void set_ram_cache(RemoteMediaRamCache* cache);
    void set_disk_cache(RemoteMediaCache* cache);
    void set_transport(RemoteMediaTransport* transport);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace lollypop
