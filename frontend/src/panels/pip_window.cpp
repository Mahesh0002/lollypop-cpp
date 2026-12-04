/**
 * Lollypop C++ - PiP Window Implementation
 *
 * Apple Music-style floating mini-player with 480px artwork, centered metadata,
 * one replaceable lyrics/queue section, wavy progress and transport controls.
 */

#include "panels/pip_window.hpp"
#include "panels/fullscreen_close_button.hpp"
#include "panels/pip_queue_section.hpp"
#include "panels/pip_section_host.hpp"
#include "panels/progress_wave.hpp"
#include "panels/spectrum_router.hpp"
#include "application.hpp"
#include "main_window.hpp"
#include "services/IPlayerService.hpp"
#include "ui/components/ArtworkView.hpp"
#include "ui/components/SyncedLyricsView.hpp"
#include "ui/theme/ThemeManager.hpp"
#include "util/accessibility.hpp"
#include "util/media_controls.hpp"

#include <gtk/gtk.h>
#include <gio/gio.h>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <string>
#include <vector>

namespace lollypop {

namespace {

constexpr int kWindowWidth = 500;
constexpr int kWindowHeight = 500;
constexpr int kArtworkSize = 480;
constexpr int kArtworkTopGap = 50;
constexpr int kRowGap = 5;
constexpr int kMetadataToSectionGap = 10;
constexpr size_t kVisibleQueueRows = 2;
constexpr int kTopControlSize = 16;
constexpr int kTopControlGap = 0;
constexpr int kTopControlMargin = 2;
constexpr int kTransportButtonWidth = 100;
constexpr int kTransportButtonHeight = 40;

// Show up to two queue entries starting with the current track, matching the
// compact PiP queue. The panel resolves track IDs against the full queue, so
// this trimmed view keeps row actions working.
std::vector<std::string> queue_preview(const std::vector<std::string>& queue,
                                       size_t current_index) {
    if (queue.empty()) return {};
    const size_t start = current_index < queue.size() ? current_index : 0;
    size_t end = start + kVisibleQueueRows;
    if (end > queue.size()) end = queue.size();
    return {queue.begin() + static_cast<std::ptrdiff_t>(start),
            queue.begin() + static_cast<std::ptrdiff_t>(end)};
}

} // namespace

PiPWindow::PiPWindow(Application* app)
    : window_(nullptr),
      root_box_(nullptr),
      artwork_view_(nullptr),
      info_box_(nullptr),
      title_label_(nullptr),
      album_label_(nullptr),
      artist_label_(nullptr),
      section_host_(nullptr),
      lyrics_view_(nullptr),
      queue_section_(nullptr),
      transport_box_(nullptr),
      queue_button_(nullptr),
      rewind_button_(nullptr),
      play_pause_button_(nullptr),
      forward_button_(nullptr),
      lyrics_button_(nullptr),
      progress_wave_(nullptr),
      time_elapsed_label_(nullptr),
      time_remaining_label_(nullptr),
      fullscreen_button_(nullptr),
      close_button_(nullptr),
      app_(app) {
    setup_ui();
}

PiPWindow::~PiPWindow() {
    // Invalidate queued backend callbacks before the widget tree is torn down.
    if (alive_) *alive_ = false;
    SpectrumRouter::instance().unregister_wave(progress_wave_.get());
    // Actions carry `this` as user data; detach them while the window still
    // exists so no action can fire from a stale closure during teardown.
    if (window_) gtk_widget_insert_action_group(window_.get(), "pip", nullptr);
    backend_ = nullptr;
}

void PiPWindow::present() {
    if (!window_) return;
    // The window keeps observing state while hidden, but lyrics requests can
    // complete while it is away — pull the authoritative state again.
    sync_from_backend();
    gtk_window_present(GTK_WINDOW(window_.get()));
}

void PiPWindow::hide() {
    if (window_) gtk_widget_set_visible(window_.get(), FALSE);
}

bool PiPWindow::is_visible() const {
    return window_ && gtk_widget_get_visible(window_.get());
}

void PiPWindow::set_backend(IPlayerService* backend) {
    backend_ = backend;
    lyrics_service_ = dynamic_cast<ILyricsService*>(backend);
    if (!backend) return;

    auto alive = alive_;
    backend->add_track_changed_callback([this, alive](const Track& track) {
        if (!*alive) return;
        update_track_info(track.title, track.artist, track.album,
                          track.artwork_path);
        current_track_id_ = track.id;
        request_lyrics_for_track(track.id);
        sync_queue();
    });

    backend->add_position_changed_callback(
        [this, alive](double position, double duration) {
            if (!*alive) return;
            update_playback_position(position, duration);
        });

    backend->add_playback_state_changed_callback([this, alive](bool playing) {
        if (!*alive) return;
        set_playing(playing);
    });

    backend->add_buffering_changed_callback([this, alive](bool buffering) {
        if (!*alive) return;
        set_buffering(buffering);
    });

    backend->add_queue_changed_callback(
        [this, alive](const std::vector<std::string>&) {
            if (!*alive) return;
            sync_queue();
        });

    progress_wave_->set_can_seek(backend->can_seek());
    sync_from_backend();
}

void PiPWindow::sync_from_backend() {
    if (!backend_) return;

    const Track track = backend_->get_current_track();
    current_track_id_ = track.id;
    update_track_info(track.title, track.artist, track.album,
                      track.artwork_path);
    request_lyrics_for_track(track.id);
    update_playback_position(backend_->get_position(),
                             backend_->get_duration());
    set_playing(backend_->is_playing());
    set_buffering(backend_->is_buffering());
    sync_queue();
}

void PiPWindow::sync_queue() {
    if (!queue_section_) return;
    const size_t index = backend_ ? backend_->get_queue_index() : 0;
    queue_section_->set_track_ids(
        queue_preview(backend_ ? backend_->get_queue()
                               : std::vector<std::string>{},
                      index));
}

std::string PiPWindow::format_time(int seconds) {
    int mins = seconds / 60;
    int secs = seconds % 60;
    char buf[16];
    snprintf(buf, sizeof(buf), "%d:%02d", mins, secs);
    return std::string(buf);
}

void PiPWindow::seek_relative(double seconds) {
    if (!backend_) return;
    const double pos = backend_->get_position();
    const double dur = backend_->get_duration();
    backend_->seek(std::clamp(pos + seconds, 0.0, dur));
}

void PiPWindow::request_lyrics_for_track(const std::string& track_id) {
    set_lyrics("");
    if (!lyrics_service_) return;
    auto alive = alive_;
    lyrics_service_->request_synced_lyrics(
        track_id, [this, alive, track_id](const std::string& id,
                                          const std::string& lrc_text) {
            if (!*alive || id != track_id) return;
            set_lyrics(lrc_text);
        });
}

void PiPWindow::set_lyrics(const std::string& lyrics) {
    if (!lyrics_view_) return;

    if (lyrics.empty()) {
        lyrics_view_->set_message("No lyrics available.");
        return;
    }

    SyncedLyrics parsed;
    if (lyrics.find('[') != std::string::npos &&
        lyrics.find(']') != std::string::npos) {
        parsed = LrcParser::parse(lyrics);
    }
    if (parsed.valid()) {
        lyrics_view_->set_lyrics(parsed);
    } else {
        lyrics_view_->set_message(lyrics);
    }
}

void PiPWindow::update_track_info(const std::string& title,
                                  const std::string& artist,
                                  const std::string& album,
                                  const std::string& artwork_path) {
    gtk_label_set_text(GTK_LABEL(title_label_.get()),
                       title.empty() ? "No track playing" : title.c_str());
    gtk_label_set_text(GTK_LABEL(album_label_.get()), album.c_str());
    gtk_label_set_text(GTK_LABEL(artist_label_.get()),
                       artist.empty() ? "Select a track to begin" : artist.c_str());

    if (artwork_view_) {
        artwork_view_->set_artwork_path(artwork_path);
    }
}

void PiPWindow::update_playback_position(double position, double duration) {
    if (!progress_wave_) return;

    progress_wave_->set_can_seek(backend_ && backend_->can_seek());
    progress_wave_->set_duration(duration);
    progress_wave_->set_progress(duration > 0.0 ? position / duration : 0.0);

    if (time_elapsed_label_) {
        gtk_label_set_text(GTK_LABEL(time_elapsed_label_.get()),
                           format_time(static_cast<int>(position)).c_str());
    }
    if (time_remaining_label_) {
        const double remaining = std::max(0.0, duration - position);
        gtk_label_set_text(
            GTK_LABEL(time_remaining_label_.get()),
            (std::string("-") + format_time(static_cast<int>(remaining))).c_str());
    }

    if (lyrics_view_) {
        lyrics_view_->set_position(static_cast<int>(position * 1000),
                                   static_cast<int>(duration * 1000));
    }
}

void PiPWindow::set_playing(bool playing) {
    if (progress_wave_) {
        progress_wave_->set_playing(playing);
    }
    if (play_icon_) {
        gtk_image_set_from_icon_name(
            GTK_IMAGE(play_icon_),
            playing ? "media-playback-pause-symbolic"
                    : "media-playback-start-symbolic");
    }
    if (play_pause_button_) {
        const char* label = playing ? "Pause" : "Play";
        gtk_widget_set_tooltip_text(play_pause_button_.get(), label);
        accessibility::set_label(play_pause_button_.get(), label);
    }
}

void PiPWindow::set_buffering(bool buffering) {
    if (progress_wave_) progress_wave_->set_buffering(buffering);
}

void PiPWindow::set_active_section(bool queue) {
    queue_section_active_ = queue;

    // One host, one visible child. The button handler passes the chosen
    // component into the host instead of toggling between hidden pages.
    GtkWidget* section = nullptr;
    if (queue && queue_section_) {
        section = queue_section_->get_widget();
    } else if (!queue && lyrics_view_) {
        section = lyrics_view_->get_widget();
    }
    if (section_host_ && section) section_host_->load(section);

    syncing_controls_ = true;
    if (queue_button_) {
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(queue_button_.get()), queue);
    }
    if (lyrics_button_) {
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(lyrics_button_.get()),
                                     !queue);
    }
    syncing_controls_ = false;
}

void PiPWindow::setup_actions() {
    GSimpleActionGroup* group = g_simple_action_group_new();
    // gtk_widget_insert_action_group() takes its own reference.
    gtk_widget_insert_action_group(window_.get(), "pip", G_ACTION_GROUP(group));

    GActionEntry entries[] = {
        {"play-pause", [](GSimpleAction*, GVariant*, gpointer self) {
            PiPWindow* window = static_cast<PiPWindow*>(self);
            window->on_play_pause_clicked(nullptr, self);
        }, nullptr, nullptr, nullptr, {}},
        {"seek-backward", [](GSimpleAction*, GVariant*, gpointer self) {
            static_cast<PiPWindow*>(self)->seek_relative(-5.0);
        }, nullptr, nullptr, nullptr, {}},
        {"seek-forward", [](GSimpleAction*, GVariant*, gpointer self) {
            static_cast<PiPWindow*>(self)->seek_relative(5.0);
        }, nullptr, nullptr, nullptr, {}},
        {"close", [](GSimpleAction*, GVariant*, gpointer self) {
            PiPWindow* window = static_cast<PiPWindow*>(self);
            if (window->app_) window->app_->hide_pip();
        }, nullptr, nullptr, nullptr, {}},
        {"show-main-window", [](GSimpleAction*, GVariant*, gpointer self) {
            PiPWindow* window = static_cast<PiPWindow*>(self);
            if (window->app_ && window->app_->get_main_window()) {
                window->app_->get_main_window()->present();
            }
        }, nullptr, nullptr, nullptr, {}},
        {"add-to-queue", [](GSimpleAction*, GVariant*, gpointer self) {
            PiPWindow* window = static_cast<PiPWindow*>(self);
            if (window->backend_ && !window->current_track_id_.empty()) {
                window->backend_->enqueue_track(window->current_track_id_);
            }
        }, nullptr, nullptr, nullptr, {}},
        {"show-fullscreen", [](GSimpleAction*, GVariant*, gpointer self) {
            PiPWindow* window = static_cast<PiPWindow*>(self);
            if (!window->app_ || !window->app_->get_main_window()) return;
            window->app_->get_main_window()->present();
            window->app_->get_main_window()->show_fullscreen_player();
        }, nullptr, nullptr, nullptr, {}},
    };
    g_action_map_add_action_entries(G_ACTION_MAP(group), entries,
                                    G_N_ELEMENTS(entries), this);
    g_object_unref(group);
}

void PiPWindow::setup_ui() {
    window_.reset(gtk_window_new());
    g_object_ref_sink(window_.get());
    gtk_window_set_title(GTK_WINDOW(window_.get()), "Lollypop — Mini Player");
    gtk_window_set_decorated(GTK_WINDOW(window_.get()), FALSE);
    gtk_window_set_resizable(GTK_WINDOW(window_.get()), TRUE);
    gtk_window_set_default_size(GTK_WINDOW(window_.get()),
                                kWindowWidth, kWindowHeight);
    // Keep the mini-player associated with the app window so window managers
    // and Wayland compositors can group it without a separate taskbar icon.
    if (app_ && app_->get_main_window()) {
        gtk_window_set_transient_for(
            GTK_WINDOW(window_.get()), app_->get_main_window()->get_window());
    }

    // Drag uses GDK's compositor-driven toplevel move, which works on Wayland
    // and lets the mini-player travel between windows and workspaces.
    auto* drag = gtk_gesture_drag_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(drag), 0);
    g_signal_connect(drag, "drag-begin", G_CALLBACK(on_drag_begin), this);
    gtk_widget_add_controller(window_.get(), GTK_EVENT_CONTROLLER(drag));

    // Window-scoped actions keep shortcuts and menu items alive exactly as
    // long as the mini-player, and avoid polluting the application action map.
    setup_actions();

    auto* shortcuts = GTK_SHORTCUT_CONTROLLER(gtk_shortcut_controller_new());
    gtk_shortcut_controller_add_shortcut(shortcuts,
        gtk_shortcut_new(gtk_keyval_trigger_new(GDK_KEY_space, GdkModifierType(0)),
                         gtk_named_action_new("pip.play-pause")));
    gtk_shortcut_controller_add_shortcut(shortcuts,
        gtk_shortcut_new(gtk_keyval_trigger_new(GDK_KEY_Left, GdkModifierType(0)),
                         gtk_named_action_new("pip.seek-backward")));
    gtk_shortcut_controller_add_shortcut(shortcuts,
        gtk_shortcut_new(gtk_keyval_trigger_new(GDK_KEY_Right, GdkModifierType(0)),
                         gtk_named_action_new("pip.seek-forward")));
    gtk_shortcut_controller_add_shortcut(shortcuts,
        gtk_shortcut_new(gtk_keyval_trigger_new(GDK_KEY_Escape, GdkModifierType(0)),
                         gtk_named_action_new("pip.close")));
    gtk_widget_add_controller(window_.get(), GTK_EVENT_CONTROLLER(shortcuts));

    // Root surface: the CSS inset line draws the requested 2px border without
    // shrinking the 500px content width. An overlay keeps the top-right
    // controls out of the vertical flow.
    root_box_.reset(gtk_overlay_new());
    g_object_ref_sink(root_box_.get());
    gtk_widget_add_css_class(root_box_.get(), "pip-window");
    gtk_widget_set_size_request(root_box_.get(), kWindowWidth, kWindowHeight);
    gtk_window_set_child(GTK_WINDOW(window_.get()), root_box_.get());

    auto* content = gtk_box_new(GTK_ORIENTATION_VERTICAL, kRowGap);
    gtk_widget_add_css_class(content, "pip-content");
    gtk_widget_set_hexpand(content, TRUE);
    gtk_widget_set_vexpand(content, TRUE);
    gtk_widget_set_visible(content, TRUE);
    gtk_overlay_set_child(GTK_OVERLAY(root_box_.get()), content);

    // ============================================================
    // TOP-RIGHT CONTROLS: fullscreen, close (16px icons, no gap, tight margins)
    // ============================================================
    auto* top_controls =
        gtk_box_new(GTK_ORIENTATION_HORIZONTAL, kTopControlGap);
    gtk_widget_add_css_class(top_controls, "pip-top-controls");
    gtk_widget_set_halign(top_controls, GTK_ALIGN_END);
    gtk_widget_set_valign(top_controls, GTK_ALIGN_START);
    gtk_widget_set_margin_top(top_controls, kTopControlMargin);
    gtk_widget_set_margin_bottom(top_controls, kTopControlMargin);
    gtk_widget_set_margin_start(top_controls, kTopControlMargin);
    gtk_widget_set_margin_end(top_controls, kTopControlMargin);
    gtk_widget_set_visible(top_controls, TRUE);

    fullscreen_button_ = std::unique_ptr<GtkWidget, WidgetDeleter>(
        media_controls::create_icon_button(
            "view-fullscreen-symbolic", kTopControlSize,
            "fullscreen-control-button pip-top-button",
            "Show fullscreen player", "Show fullscreen player"));
    g_object_ref_sink(fullscreen_button_.get());
    gtk_widget_set_size_request(fullscreen_button_.get(),
                                kTopControlSize, kTopControlSize);
    gtk_widget_set_visible(fullscreen_button_.get(), TRUE);
    g_signal_connect(fullscreen_button_.get(), "clicked",
                     G_CALLBACK(on_fullscreen_clicked), this);
    gtk_box_append(GTK_BOX(top_controls), fullscreen_button_.get());

    close_button_ = std::make_unique<FullscreenCloseButton>(
        "Close mini player", "Close mini player", kTopControlSize);
    gtk_widget_set_size_request(close_button_->get_widget(),
                                kTopControlSize, kTopControlSize);
    close_button_->set_clicked_callback([this]() {
        if (app_) app_->hide_pip();
    });
    gtk_box_append(GTK_BOX(top_controls), close_button_->get_widget());
    gtk_overlay_add_overlay(GTK_OVERLAY(root_box_.get()), top_controls);

    // ============================================================
    // ARTWORK: 480x480 square, rounded and horizontally centered
    // ============================================================
    auto* artwork_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_add_css_class(artwork_box, "pip-artwork-box");
    gtk_widget_set_halign(artwork_box, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(artwork_box, GTK_ALIGN_START);
    gtk_widget_set_hexpand(artwork_box, TRUE);
    gtk_widget_set_margin_top(artwork_box, kArtworkTopGap);
    gtk_widget_set_visible(artwork_box, TRUE);
    gtk_box_append(GTK_BOX(content), artwork_box);

    artwork_view_ = std::make_unique<ArtworkView>();
    artwork_view_->set_preferred_size(kArtworkSize, kArtworkSize);
    artwork_view_->set_corner_radius(16.0);
    gtk_widget_add_css_class(artwork_view_->get_widget(), "pip-artwork");
    gtk_widget_set_hexpand(artwork_view_->get_widget(), FALSE);
    gtk_box_append(GTK_BOX(artwork_box), artwork_view_->get_widget());

    // ============================================================
    // METADATA: title (semi-bold), album (light), artist (normal)
    // ============================================================
    info_box_.reset(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0));
    g_object_ref_sink(info_box_.get());
    gtk_widget_add_css_class(info_box_.get(), "pip-metadata");
    gtk_widget_set_halign(info_box_.get(), GTK_ALIGN_CENTER);
    gtk_widget_set_valign(info_box_.get(), GTK_ALIGN_CENTER);
    gtk_widget_set_hexpand(info_box_.get(), TRUE);
    gtk_widget_set_size_request(info_box_.get(), -1, 48);
    gtk_widget_set_margin_bottom(info_box_.get(), kMetadataToSectionGap);
    gtk_widget_set_visible(info_box_.get(), TRUE);
    gtk_box_append(GTK_BOX(content), info_box_.get());

    auto make_metadata_label = [](const char* text, const char* css_class) {
        GtkWidget* label = gtk_label_new(text);
        g_object_ref_sink(label);
        gtk_widget_add_css_class(label, css_class);
        gtk_label_set_xalign(GTK_LABEL(label), 0.5);
        gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
        gtk_label_set_max_width_chars(GTK_LABEL(label), 48);
        gtk_widget_set_hexpand(label, TRUE);
        gtk_widget_set_visible(label, TRUE);
        return label;
    };

    title_label_.reset(make_metadata_label("No track playing", "pip-title"));
    album_label_.reset(make_metadata_label("", "pip-album"));
    artist_label_.reset(make_metadata_label("Select a track to begin",
                                            "pip-artist"));
    gtk_box_append(GTK_BOX(info_box_.get()), title_label_.get());
    gtk_box_append(GTK_BOX(info_box_.get()), album_label_.get());
    gtk_box_append(GTK_BOX(info_box_.get()), artist_label_.get());

    // ============================================================
    // ONE REPLACEABLE SECTION: the host loads lyrics or queue on demand.
    // ============================================================
    section_host_ = std::make_unique<PipSectionHost>();
    gtk_box_append(GTK_BOX(content), section_host_->get_widget());

    auto alive = alive_;
    lyrics_view_ = std::make_unique<SyncedLyricsView>(
        [this, alive](int position_ms) {
            if (!*alive || !backend_) return;
            backend_->seek(position_ms / 1000.0);
        },
        false,  // compact PiP edition
        true);  // compact: no heading, exactly three lines
    gtk_widget_add_css_class(lyrics_view_->get_widget(), "pip-lyrics");
    // The host holds two 60px queue rows. Keep the 3-line lyrics viewport at
    // its compact height and center it in the shared surface.
    gtk_widget_set_valign(lyrics_view_->get_widget(), GTK_ALIGN_CENTER);
    gtk_widget_set_vexpand(lyrics_view_->get_widget(), TRUE);
    if (app_ && app_->get_main_window()) {
        if (ThemeManager* theme = app_->get_main_window()->get_theme_manager()) {
            double r = 0.0, g = 0.0, b = 0.0, a = 1.0;
            theme->get_accent_color(r, g, b, a);
            lyrics_view_->set_accent(GdkRGBA{
                static_cast<float>(r), static_cast<float>(g),
                static_cast<float>(b), static_cast<float>(a)});
        }
    }

    MainWindow* main_window = app_ ? app_->get_main_window() : nullptr;
    ILibraryService* library_service =
        main_window ? main_window->get_library_service() : nullptr;
    queue_section_ = std::make_unique<PipQueueSection>(library_service);
    queue_section_->set_activate_callback([this](const std::string& track_id) {
        if (!backend_) return;
        const std::vector<std::string> queue = backend_->get_queue();
        for (size_t i = 0; i < queue.size(); ++i) {
            if (queue[i] == track_id) {
                backend_->play_queue_index(i);
                return;
            }
        }
    });

    // ============================================================
    // PROGRESS ROW
    // ============================================================
    auto* progress_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_add_css_class(progress_box, "pip-progress-row");
    gtk_widget_set_hexpand(progress_box, TRUE);
    gtk_widget_set_size_request(progress_box, -1, 12);
    gtk_widget_set_visible(progress_box, TRUE);
    gtk_box_append(GTK_BOX(content), progress_box);

    time_elapsed_label_.reset(gtk_label_new("0:00"));
    g_object_ref_sink(time_elapsed_label_.get());
    gtk_widget_add_css_class(time_elapsed_label_.get(), "pip-time");
    gtk_label_set_xalign(GTK_LABEL(time_elapsed_label_.get()), 0.0);
    gtk_widget_set_size_request(time_elapsed_label_.get(), 38, -1);
    gtk_widget_set_visible(time_elapsed_label_.get(), TRUE);
    gtk_box_append(GTK_BOX(progress_box), time_elapsed_label_.get());

    progress_wave_ = std::make_unique<ProgressWave>();
    SpectrumRouter::instance().register_wave(progress_wave_.get());
    GtkWidget* wave = progress_wave_->get_widget();
    gtk_widget_add_css_class(wave, "pip-progress");
    gtk_widget_set_hexpand(wave, TRUE);
    gtk_widget_set_halign(wave, GTK_ALIGN_FILL);
    gtk_widget_set_valign(wave, GTK_ALIGN_CENTER);
    progress_wave_->set_seek_callback([this](double seconds) {
        if (backend_) backend_->seek(seconds);
    });
    gtk_box_append(GTK_BOX(progress_box), wave);

    time_remaining_label_.reset(gtk_label_new("0:00"));
    g_object_ref_sink(time_remaining_label_.get());
    gtk_widget_add_css_class(time_remaining_label_.get(), "pip-time");
    gtk_label_set_xalign(GTK_LABEL(time_remaining_label_.get()), 1.0);
    gtk_widget_set_size_request(time_remaining_label_.get(), 38, -1);
    gtk_widget_set_visible(time_remaining_label_.get(), TRUE);
    gtk_box_append(GTK_BOX(progress_box), time_remaining_label_.get());

    // ============================================================
    // TRANSPORT: queue, rewind, play/pause, forward, lyrics. The homogeneous
    // zero-spacing box splits the full PiP width into five equal buttons.
    // ============================================================
    transport_box_.reset(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0));
    g_object_ref_sink(transport_box_.get());
    gtk_widget_add_css_class(transport_box_.get(), "pip-transport");
    gtk_box_set_homogeneous(GTK_BOX(transport_box_.get()), TRUE);
    gtk_widget_set_hexpand(transport_box_.get(), TRUE);
    gtk_widget_set_halign(transport_box_.get(), GTK_ALIGN_CENTER);
    gtk_widget_set_size_request(transport_box_.get(), -1,
                                kTransportButtonHeight);
    gtk_widget_set_margin_bottom(transport_box_.get(), 5);
    gtk_widget_set_visible(transport_box_.get(), TRUE);
    gtk_box_append(GTK_BOX(content), transport_box_.get());

    auto make_control = [](GtkWidget* button) {
        g_object_ref_sink(button);
        gtk_widget_set_size_request(button, kTransportButtonWidth,
                                    kTransportButtonHeight);
        gtk_widget_set_hexpand(button, TRUE);
        gtk_widget_set_visible(button, TRUE);
        return button;
    };

    queue_button_ = std::unique_ptr<GtkWidget, WidgetDeleter>(make_control(
        media_controls::create_icon_toggle_button(
            "view-list-symbolic", 20, "pip-control-button pip-section-toggle",
            "Queue", "Show queue")));
    g_signal_connect(queue_button_.get(), "toggled",
                     G_CALLBACK(on_queue_toggled), this);
    gtk_box_append(GTK_BOX(transport_box_.get()), queue_button_.get());

    rewind_button_ = std::unique_ptr<GtkWidget, WidgetDeleter>(make_control(
        media_controls::create_icon_button(
            "media-seek-backward-symbolic", 20, "pip-control-button",
            "Rewind 5 seconds", "Rewind 5 seconds")));
    g_signal_connect(rewind_button_.get(), "clicked",
                     G_CALLBACK(on_rewind_clicked), this);
    gtk_box_append(GTK_BOX(transport_box_.get()), rewind_button_.get());

    play_pause_button_ = std::unique_ptr<GtkWidget, WidgetDeleter>(make_control(
        media_controls::create_icon_button(
            "media-playback-start-symbolic", 20,
            "pip-control-button pip-play-pause", "Play", "Play")));
    play_icon_ = gtk_button_get_child(GTK_BUTTON(play_pause_button_.get()));
    g_signal_connect(play_pause_button_.get(), "clicked",
                     G_CALLBACK(on_play_pause_clicked), this);
    gtk_box_append(GTK_BOX(transport_box_.get()), play_pause_button_.get());

    forward_button_ = std::unique_ptr<GtkWidget, WidgetDeleter>(make_control(
        media_controls::create_icon_button(
            "media-seek-forward-symbolic", 20, "pip-control-button",
            "Fast-forward 5 seconds", "Fast-forward 5 seconds")));
    g_signal_connect(forward_button_.get(), "clicked",
                     G_CALLBACK(on_forward_clicked), this);
    gtk_box_append(GTK_BOX(transport_box_.get()), forward_button_.get());

    lyrics_button_ = std::unique_ptr<GtkWidget, WidgetDeleter>(make_control(
        media_controls::create_icon_toggle_button(
            "text-x-generic-symbolic", 20,
            "pip-control-button pip-section-toggle", "Lyrics", "Show lyrics")));
    g_signal_connect(lyrics_button_.get(), "toggled",
                     G_CALLBACK(on_lyrics_toggled), this);
    gtk_box_append(GTK_BOX(transport_box_.get()), lyrics_button_.get());

    set_active_section(false);
}

// ============================================================
// Callbacks
// ============================================================

void PiPWindow::on_prev_clicked(GtkButton*, gpointer user_data) {
    auto* self = static_cast<PiPWindow*>(user_data);
    if (self->backend_) self->backend_->previous_track();
}

void PiPWindow::on_play_pause_clicked(GtkButton*, gpointer user_data) {
    auto* self = static_cast<PiPWindow*>(user_data);
    if (self->backend_) self->backend_->toggle_play_pause();
}

void PiPWindow::on_rewind_clicked(GtkButton*, gpointer user_data) {
    static_cast<PiPWindow*>(user_data)->seek_relative(-5.0);
}

void PiPWindow::on_forward_clicked(GtkButton*, gpointer user_data) {
    static_cast<PiPWindow*>(user_data)->seek_relative(5.0);
}

void PiPWindow::on_queue_toggled(GtkToggleButton*, gpointer user_data) {
    auto* self = static_cast<PiPWindow*>(user_data);
    if (self->syncing_controls_) return;
    // A section must always be visible; clicking Queue always selects Queue,
    // even when the toggle is already checked.
    self->set_active_section(true);
}

void PiPWindow::on_lyrics_toggled(GtkToggleButton*, gpointer user_data) {
    auto* self = static_cast<PiPWindow*>(user_data);
    if (self->syncing_controls_) return;
    // Clicking Lyrics always selects Lyrics; set_active_section() restores the
    // checked state if the toggle was just released.
    self->set_active_section(false);
}

void PiPWindow::on_fullscreen_clicked(GtkButton*, gpointer user_data) {
    auto* self = static_cast<PiPWindow*>(user_data);
    if (!self->window_) return;
    g_action_group_activate_action(G_ACTION_GROUP(self->window_.get()),
                                   "pip.show-fullscreen", nullptr);
}

void PiPWindow::on_drag_begin(GtkGestureDrag* gesture, double x, double y,
                              gpointer user_data) {
    auto* self = static_cast<PiPWindow*>(user_data);
    if (!self->window_) return;

    // Let GTK/GDK hand the move to the window manager or Wayland compositor.
    // Manual coordinate tracking would be wrong on scaled/multi-monitor setups.
    auto* device = gtk_gesture_get_device(GTK_GESTURE(gesture));
    auto* surface = gtk_native_get_surface(GTK_NATIVE(self->window_.get()));
    if (!device || !GDK_IS_TOPLEVEL(surface)) return;
    const int button = static_cast<int>(
        gtk_gesture_single_get_current_button(GTK_GESTURE_SINGLE(gesture)));
    gdk_toplevel_begin_move(GDK_TOPLEVEL(surface), device, button, x, y,
                            GDK_CURRENT_TIME);
}

void PiPWindow::on_drag_update(GtkGestureDrag*, double, double, gpointer) {
    // GDK owns the interactive move once gdk_toplevel_begin_move() starts.
}

} // namespace lollypop
