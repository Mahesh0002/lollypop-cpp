/**
 * Lollypop C++ - PiP (Picture-in-Picture) Window
 *
 * Borderless floating Apple Music-style mini-player. It observes IPlayerService
 * multicast callbacks and provides large artwork, metadata, one replaceable
 * lyrics/queue surface, wavy progress and transport controls. The mini-player is a
 * top-level surface so it can be dragged between windows and workspaces; on
 * Wayland the compositor owns final placement.
 */

#pragma once

#include <gtk/gtk.h>
#include <memory>
#include <string>
#include <vector>

#include "types.hpp"
#include "services/IPlayerService.hpp"
#include "services/ILibraryService.hpp"
#include "services/ILyricsService.hpp"

namespace lollypop {

class MainWindow;
class BackendController;
class IPlayerService;
class ThemeManager;
class ArtworkView;
class ProgressWave;
class Application;
class FullscreenCloseButton;
class PipQueueSection;
class PipSectionHost;
class SyncedLyricsView;

class PiPWindow {
public:
    explicit PiPWindow(Application* app);
    ~PiPWindow();

    PiPWindow(const PiPWindow&) = delete;
    PiPWindow& operator=(const PiPWindow&) = delete;

    void present();
    void hide();
    bool is_visible() const;
    void set_backend(IPlayerService* backend);
    GtkWidget* get_widget() const { return window_.get(); }

private:
    struct WidgetDeleter {
        void operator()(GtkWidget* w) const {
            if (w) g_object_unref(w);
        }
    };
    std::unique_ptr<GtkWidget, WidgetDeleter> window_;
    std::unique_ptr<GtkWidget, WidgetDeleter> root_box_;
    std::unique_ptr<ArtworkView> artwork_view_;
    std::unique_ptr<GtkWidget, WidgetDeleter> info_box_;
    std::unique_ptr<GtkWidget, WidgetDeleter> title_label_;
    std::unique_ptr<GtkWidget, WidgetDeleter> album_label_;
    std::unique_ptr<GtkWidget, WidgetDeleter> artist_label_;

    // One replaceable lower section. The host loads either the compact lyrics
    // component or the dedicated PiP queue component on demand.
    std::unique_ptr<PipSectionHost> section_host_;
    std::unique_ptr<SyncedLyricsView> lyrics_view_;
    std::unique_ptr<PipQueueSection> queue_section_;

    // Transport controls: queue, rewind, play/pause, forward, lyrics.
    std::unique_ptr<GtkWidget, WidgetDeleter> transport_box_;
    std::unique_ptr<GtkWidget, WidgetDeleter> queue_button_;
    std::unique_ptr<GtkWidget, WidgetDeleter> rewind_button_;
    std::unique_ptr<GtkWidget, WidgetDeleter> play_pause_button_;
    std::unique_ptr<GtkWidget, WidgetDeleter> forward_button_;
    std::unique_ptr<GtkWidget, WidgetDeleter> lyrics_button_;
    GtkWidget* play_icon_ = nullptr; // owned by play_pause_button_

    // Progress
    std::unique_ptr<ProgressWave> progress_wave_;
    std::unique_ptr<GtkWidget, WidgetDeleter> time_elapsed_label_;
    std::unique_ptr<GtkWidget, WidgetDeleter> time_remaining_label_;

    // Top-right controls. Close is shared with the fullscreen player.
    std::unique_ptr<GtkWidget, WidgetDeleter> fullscreen_button_;
    std::unique_ptr<FullscreenCloseButton> close_button_;

    Application* app_;
    IPlayerService* backend_ = nullptr;
    ILyricsService* lyrics_service_ = nullptr;

    // Backend callbacks may outlive this window. They capture the shared flag
    // and become no-ops as soon as the destructor runs.
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);

    std::string current_track_id_;
    bool queue_section_active_ = false;
    bool syncing_controls_ = false;

    void setup_ui();
    void setup_actions();
    void sync_from_backend();
    void sync_queue();
    void update_track_info(const std::string& title,
                           const std::string& artist,
                           const std::string& album,
                           const std::string& artwork_path);
    void update_playback_position(double position, double duration);
    void set_playing(bool playing);
    void set_buffering(bool buffering);
    void set_active_section(bool queue);
    void set_lyrics(const std::string& lyrics);
    void request_lyrics_for_track(const std::string& track_id);
    static std::string format_time(int seconds);
    void seek_relative(double seconds);

    static void on_prev_clicked(GtkButton* button, gpointer user_data);
    static void on_play_pause_clicked(GtkButton* button, gpointer user_data);
    static void on_rewind_clicked(GtkButton* button, gpointer user_data);
    static void on_forward_clicked(GtkButton* button, gpointer user_data);
    static void on_queue_toggled(GtkToggleButton* button, gpointer user_data);
    static void on_lyrics_toggled(GtkToggleButton* button, gpointer user_data);
    static void on_fullscreen_clicked(GtkButton* button, gpointer user_data);
    static void on_drag_begin(GtkGestureDrag* gesture, double x, double y, gpointer user_data);
    static void on_drag_update(GtkGestureDrag* gesture, double x, double y, gpointer user_data);
};

} // namespace lollypop
