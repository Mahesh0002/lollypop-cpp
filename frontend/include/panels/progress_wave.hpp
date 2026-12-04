/**
 * Lollypop C++ - Shared Wavy Progress Bar
 *
 * One Cairo progress strip used by the bottom bar, the right Now Playing
 * panel, and the PiP window. The look follows the Quickshell "Wavy" slider:
 * a rounded unplayed track, a sine wave clipped to the played fraction, and a
 * slim vertical stopper at the play position. A fully transparent GtkScale sits on
 * top so pointer/keyboard seeking and accessibility keep working while the
 * wave remains the only visible progress element.
 *
 * Widget pointers are registered as GLib weak pointers: GTK may destroy the
 * window tree before this helper is destructed, after which the pointers are
 * automatically nulled and no GTK calls are attempted.
 */

#pragma once

#include <gtk/gtk.h>

#include <functional>
#include <vector>

namespace lollypop {

class ProgressWave {
public:
    using SeekCallback = std::function<void(double seconds)>;

    ProgressWave();
    ~ProgressWave();

    ProgressWave(const ProgressWave&) = delete;
    ProgressWave& operator=(const ProgressWave&) = delete;

    GtkWidget* get_widget() const { return overlay_; }

    void set_duration(double duration);
    void set_progress(double fraction);
    void set_playing(bool playing);
    void set_can_seek(bool can_seek);
    void set_buffering(bool buffering);

    /// Optional accent override. When unset, the Cairo draw reads the live
    /// --accent-color from the widget's CSS `color` (the runtime ramp).
    void set_accent_color(double r, double g, double b, double a = 1.0);

    /// Optional scheme override. When unset, AdwStyleManager is consulted so
    /// the strip follows the same switch as the rest of the window.
    void set_scheme(bool dark);
    void set_seek_callback(SeekCallback callback);

    // Decorative sine-wave density. The right panel/PiP use the default; the
    // wide bottom strip uses a higher count.
    void set_wave_frequency(double frequency);

    // Feed spectrum magnitudes from EventBus "spectrum" frames. Empty input
    // restores the decorative sine wave.
    void set_spectrum(const std::vector<float>& magnitudes);

private:
    static constexpr guint kWaveFrameMs = 33;
    static constexpr guint kSeekCommitDelayMs = 120;
    static constexpr double kWaveLineWidth = 4.0;
    static constexpr double kWaveAmplitudeMultiplier = 0.5;
    static constexpr double kWaveFrequency = 6.0;
    static constexpr double kTrackHeight = 4.0;
    static constexpr double kTrackRadius = 2.0;
    static constexpr double kEdgePadding = 4.0;
    static constexpr double kHandleHeight = 20.0;
    static constexpr double kHandleWidth = 4.0;
    static constexpr double kHandlePressedWidth = 3.0;
    static constexpr double kHandleRadius = 1.0;

    GtkWidget* overlay_ = nullptr;
    GtkWidget* wave_area_ = nullptr;
    GtkWidget* scale_ = nullptr;
    GtkGesture* gesture_ = nullptr;
    GtkEventController* motion_controller_ = nullptr;

    SeekCallback seek_callback_;
    std::vector<float> spectrum_;
    std::vector<float> display_spectrum_;
    double wave_frequency_ = kWaveFrequency;
    double duration_ = 0.0;
    double progress_ = 0.0;
    double pending_fraction_ = -1.0;
    double wave_phase_ = 0.0;
    gint64 last_frame_time_ = 0;
    guint wave_tick_source_ = 0;
    guint seek_commit_source_ = 0;
    bool playing_ = false;
    bool seeking_ = false;
    bool can_seek_ = false;
    bool buffering_ = false;
    bool updating_ = false;
    bool has_accent_override_ = false;
    bool has_scheme_override_ = false;
    bool dark_ = true;
    double accent_r_ = 0.545, accent_g_ = 0.424, accent_b_ = 1.0,
           accent_a_ = 1.0;

    void start_animation();
    void stop_animation();
    void commit_pending_seek();
    void remove_weak_pointers();
    bool animations_enabled() const;

    static void on_draw(GtkDrawingArea* area, cairo_t* cr, int width,
                        int height, gpointer user_data);
    static gboolean on_tick(gpointer user_data);
    static void on_value_changed(GtkRange* range, gpointer user_data);
    static gboolean on_pressed(GtkGestureClick* gesture, int n_press,
                               double x, double y, gpointer user_data);
    static void on_motion(GtkEventControllerMotion* controller, double x,
                          double y, gpointer user_data);
    static gboolean on_released(GtkGestureClick* gesture, int n_press,
                                double x, double y, gpointer user_data);
    static gboolean on_commit_timeout(gpointer user_data);

    void seek_to_x(double x);
};

} // namespace lollypop
