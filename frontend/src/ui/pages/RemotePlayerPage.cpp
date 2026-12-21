/**
 * Lollypop C++ - Mobile / Remote Player Page Implementation
 *
 * Mirrors AlbumDetailPage's hero + section list and RightNowPlaying's
 * transport/progress treatment for the active external MPRIS player
 * (BackendController's MprisManager; KDE Connect mirrors phone media
 * onto the session bus).
 */

#include "ui/pages/RemotePlayerPage.hpp"
#include "controller.hpp"
#include "main_window.hpp"
#include "mpris_manager.hpp"
#include "panels/middle_library.hpp"
#include "panels/progress_wave.hpp"
#include "panels/spectrum_router.hpp"
#include "lyrics/LyricTypes.hpp"
#include "services/ILibraryService.hpp"
#include "services/ILyricsService.hpp"
#include "services/IPlayerService.hpp"
#include "types.hpp"
#include "ui/components/ArtworkView.hpp"
#include "ui/components/EmptyState.hpp"
#include "ui/components/EqualizerIndicator.hpp"
#include "ui/components/SyncedLyricsView.hpp"
#include "ui/theme/ThemeManager.hpp"
#include "util/accessibility.hpp"
#include "util/safe_gtk.hpp"

#include <gtk/gtk.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace lollypop {
namespace {

constexpr const char* kPlayerNameKey = "remote-player-name";
constexpr const char* kQueueTrackIdKey = "mobile-queue-track-id";
constexpr const char* kLibraryTrackIdKey = "mobile-library-track-id";
constexpr const char* kDeviceIdKey = "mobile-device-id";
constexpr guint kPollIntervalMs = 500;
constexpr int kHeroArtworkSize = 360;

std::string format_time(double seconds) {
    if (!(seconds > 0.0)) return "0:00";
    const long total = std::lround(seconds);
    const long hours = total / 3600;
    const long minutes = (total % 3600) / 60;
    const long secs = total % 60;
    char buf[32];
    if (hours > 0) {
        std::snprintf(buf, sizeof(buf), "%ld:%02ld:%02ld", hours, minutes, secs);
    } else {
        std::snprintf(buf, sizeof(buf), "%ld:%02ld", minutes, secs);
    }
    return buf;
}

// ArtworkView loads local files only. KDE Connect serves phone artwork as a
// file:// cache path; remote http(s) art has no local file to show.
std::string local_path_from_art_url(const std::string& url) {
    if (url.rfind("file://", 0) == 0) {
        GFile* file = g_file_new_for_uri(url.c_str());
        char* path = g_file_get_path(file);
        std::string result = path ? path : "";
        g_free(path);
        g_object_unref(file);
        return result;
    }
    if (url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0) {
        return "";
    }
    return url;
}

GtkWidget* make_label(const char* text, const char* css_class) {
    GtkWidget* label = gtk_label_new(text);
    gtk_widget_add_css_class(label, css_class);
    gtk_label_set_xalign(GTK_LABEL(label), 0.0);
    gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
    gtk_widget_set_halign(label, GTK_ALIGN_START);
    gtk_widget_set_visible(label, TRUE);
    return label;
}

std::string normalize_part(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (unsigned char c : text) {
        out += static_cast<char>(std::tolower(c));
    }
    const size_t begin = out.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) return "";
    const size_t end = out.find_last_not_of(" \t\r\n");
    return out.substr(begin, end - begin + 1);
}

bool part_matches(const std::string& a, const std::string& b) {
    const std::string na = normalize_part(a);
    const std::string nb = normalize_part(b);
    if (na.empty() || nb.empty()) return na == nb;
    return na == nb || na.find(nb) != std::string::npos ||
           nb.find(na) != std::string::npos;
}

GtkWidget* make_ghost_button(const char* icon_name, const char* tooltip,
                             GCallback on_clicked, gpointer user_data) {
    GtkWidget* button = gtk_button_new();
    gtk_button_set_has_frame(GTK_BUTTON(button), FALSE);
    gtk_widget_add_css_class(button, "now-playing-control-button");
    gtk_widget_set_tooltip_text(button, tooltip);
    accessibility::set_label(button, tooltip);
    GtkWidget* image = gtk_image_new_from_icon_name(icon_name);
    gtk_image_set_pixel_size(GTK_IMAGE(image), 20);
    gtk_button_set_child(GTK_BUTTON(button), image);
    g_signal_connect(button, "clicked", on_clicked, user_data);
    gtk_widget_set_visible(button, TRUE);
    return button;
}

// Download context for remote (http/https) artwork; the page is guarded by
// the shared alive token so a late reply never touches a dead page.
struct ArtDownloadData {
    std::shared_ptr<bool> alive;
    std::string url;
    std::string path;
    RemotePlayerPage* page = nullptr;
};

// Track row shared by the Queue and Library tabs (same treatment as the
// remote-players list rows).
GtkWidget* make_remote_track_row(const char* icon_name,
                                 const std::string& title,
                                 const std::string& sub,
                                 const std::string& status, bool active) {
    GtkWidget* row = gtk_list_box_row_new();
    gtk_widget_add_css_class(row, "remote-player-row");
    if (active) gtk_widget_add_css_class(row, "active");

    GtkWidget* content = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_set_hexpand(content, TRUE);
    gtk_widget_set_valign(content, GTK_ALIGN_CENTER);
    gtk_widget_set_margin_start(content, 12);
    gtk_widget_set_margin_end(content, 12);
    gtk_widget_set_margin_top(content, 10);
    gtk_widget_set_margin_bottom(content, 10);
    gtk_widget_set_visible(content, TRUE);

    GtkWidget* tile = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_add_css_class(tile, "remote-player-row-tile");
    gtk_widget_set_size_request(tile, 40, 40);
    gtk_widget_set_halign(tile, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(tile, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(tile, TRUE);
    GtkWidget* icon = gtk_image_new_from_icon_name(icon_name);
    gtk_widget_add_css_class(icon, "remote-player-row-icon");
    gtk_image_set_pixel_size(GTK_IMAGE(icon), 20);
    gtk_widget_set_halign(icon, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(icon, GTK_ALIGN_CENTER);
    gtk_widget_set_vexpand(icon, TRUE);
    gtk_widget_set_visible(icon, TRUE);
    gtk_box_append(GTK_BOX(tile), icon);
    gtk_box_append(GTK_BOX(content), tile);

    GtkWidget* text_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 1);
    gtk_widget_set_hexpand(text_box, TRUE);
    gtk_widget_set_valign(text_box, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(text_box, TRUE);
    GtkWidget* title_label = make_label(
        title.empty() ? "Unknown title" : title.c_str(),
        "remote-player-row-title");
    gtk_widget_set_hexpand(title_label, TRUE);
    safe_box_append(GTK_BOX(text_box), title_label);
    GtkWidget* sub_label = make_label(sub.c_str(), "remote-player-row-sub");
    gtk_widget_set_hexpand(sub_label, TRUE);
    gtk_widget_set_visible(sub_label, !sub.empty());
    safe_box_append(GTK_BOX(text_box), sub_label);
    safe_box_append(GTK_BOX(content), text_box);

    if (!status.empty()) {
        GtkWidget* status_label = make_label(status.c_str(),
                                             "remote-player-row-status");
        if (active) gtk_widget_add_css_class(status_label, "playing");
        gtk_label_set_xalign(GTK_LABEL(status_label), 1.0);
        gtk_widget_set_halign(status_label, GTK_ALIGN_END);
        gtk_widget_set_valign(status_label, GTK_ALIGN_CENTER);
        gtk_widget_set_hexpand(status_label, FALSE);
        safe_box_append(GTK_BOX(content), status_label);
    }

    gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), content);
    gtk_widget_set_visible(row, TRUE);
    return row;
}

} // namespace

RemotePlayerPage::RemotePlayerPage(MainWindow* main_window,
                                   ILibraryService* library_service)
    : main_window_(main_window), library_service_(library_service) {
    setup_ui();
    update_from_bridge();
    poll_source_id_ = g_timeout_add(kPollIntervalMs, on_poll_tick, this);
}

RemotePlayerPage::~RemotePlayerPage() {
    if (poll_source_id_ != 0) {
        g_source_remove(poll_source_id_);
        poll_source_id_ = 0;
    }
    if (alive_) *alive_ = false;
}

void RemotePlayerPage::setup_ui() {
    // Same single-surface page root and content margins as AlbumDetailPage:
    // MiddleLibrary owns the one outer scroller, so this is a plain box.
    root_.reset(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0));
    g_object_ref_sink(root_.get());
    gtk_widget_add_css_class(root_.get(), "remote-player-page");
    gtk_widget_set_vexpand(root_.get(), TRUE);
    gtk_widget_set_hexpand(root_.get(), TRUE);
    gtk_widget_set_visible(root_.get(), TRUE);

    content_box_.reset(gtk_box_new(GTK_ORIENTATION_VERTICAL, 24));
    g_object_ref_sink(content_box_.get());
    gtk_widget_add_css_class(content_box_.get(), "remote-player-content");
    gtk_widget_set_vexpand(content_box_.get(), FALSE);
    gtk_widget_set_margin_top(content_box_.get(), 50);
    gtk_widget_set_margin_bottom(content_box_.get(), 24);
    gtk_widget_set_margin_start(content_box_.get(), 24);
    gtk_widget_set_margin_end(content_box_.get(), 24);
    gtk_widget_set_visible(content_box_.get(), TRUE);
    safe_box_append(GTK_BOX(root_.get()), content_box_.get());

    // --- Hero: artwork left, metadata centered, actions pinned bottom ---
    GtkWidget* artwork_data_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 24);
    gtk_widget_set_halign(artwork_data_box, GTK_ALIGN_FILL);
    gtk_widget_set_valign(artwork_data_box, GTK_ALIGN_START);
    gtk_widget_set_hexpand(artwork_data_box, TRUE);
    gtk_widget_set_vexpand(artwork_data_box, FALSE);
    gtk_widget_set_size_request(artwork_data_box, -1, kHeroArtworkSize);
    gtk_widget_set_visible(artwork_data_box, TRUE);
    safe_box_append(GTK_BOX(content_box_.get()), artwork_data_box);

    GtkWidget* artwork_wrapper = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    g_object_ref_sink(artwork_wrapper);
    gtk_widget_add_css_class(artwork_wrapper, "remote-hero-artwork");
    gtk_widget_set_size_request(artwork_wrapper, kHeroArtworkSize, kHeroArtworkSize);
    gtk_widget_set_overflow(artwork_wrapper, GTK_OVERFLOW_HIDDEN);
    gtk_widget_set_hexpand(artwork_wrapper, FALSE);
    gtk_widget_set_vexpand(artwork_wrapper, FALSE);
    gtk_widget_set_halign(artwork_wrapper, GTK_ALIGN_START);
    gtk_widget_set_valign(artwork_wrapper, GTK_ALIGN_START);
    gtk_widget_set_visible(artwork_wrapper, TRUE);
    safe_box_append(GTK_BOX(artwork_data_box), artwork_wrapper);

    artwork_view_ = std::make_unique<ArtworkView>();
    artwork_view_->set_preferred_size(kHeroArtworkSize, kHeroArtworkSize);
    artwork_view_->set_corner_radius(12.0);
    GtkWidget* artwork = artwork_view_->get_widget();
    gtk_widget_add_css_class(artwork, "remote-hero-artwork-image");
    gtk_widget_set_visible(artwork, TRUE);
    safe_box_append(GTK_BOX(artwork_wrapper), artwork);

    GtkWidget* data_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_halign(data_box, GTK_ALIGN_START);
    gtk_widget_set_valign(data_box, GTK_ALIGN_FILL);
    gtk_widget_set_hexpand(data_box, TRUE);
    gtk_widget_set_vexpand(data_box, FALSE);
    gtk_widget_set_size_request(data_box, -1, kHeroArtworkSize);
    gtk_widget_set_visible(data_box, TRUE);
    safe_box_append(GTK_BOX(artwork_data_box), data_box);

    GtkWidget* metadata_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_halign(metadata_box, GTK_ALIGN_START);
    gtk_widget_set_valign(metadata_box, GTK_ALIGN_CENTER);
    gtk_widget_set_hexpand(metadata_box, TRUE);
    gtk_widget_set_vexpand(metadata_box, TRUE);
    gtk_widget_set_visible(metadata_box, TRUE);
    safe_box_append(GTK_BOX(data_box), metadata_box);

    GtkWidget* meta_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_halign(meta_row, GTK_ALIGN_START);
    gtk_widget_set_visible(meta_row, TRUE);
    hero_equalizer_ = std::make_unique<EqualizerIndicator>();
    gtk_widget_set_valign(hero_equalizer_->get_widget(), GTK_ALIGN_CENTER);
    gtk_widget_set_visible(hero_equalizer_->get_widget(), FALSE);
    safe_box_append(GTK_BOX(meta_row), hero_equalizer_->get_widget());

    meta_label_ = make_label("", "caption");
    gtk_widget_add_css_class(meta_label_, "detail-meta");
    safe_box_append(GTK_BOX(meta_row), meta_label_);
    safe_box_append(GTK_BOX(metadata_box), meta_row);

    title_label_ = make_label("Unknown title", "detail-title");
    safe_box_append(GTK_BOX(metadata_box), title_label_);

    artist_label_ = make_label("", "body");
    gtk_widget_add_css_class(artist_label_, "remote-player-artist");
    safe_box_append(GTK_BOX(metadata_box), artist_label_);

    album_label_ = make_label("", "caption");
    gtk_widget_add_css_class(album_label_, "detail-meta");
    safe_box_append(GTK_BOX(metadata_box), album_label_);

    GtkWidget* actions = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_add_css_class(actions, "album-detail-actions");
    gtk_widget_set_halign(actions, GTK_ALIGN_START);
    gtk_widget_set_valign(actions, GTK_ALIGN_END);
    gtk_widget_set_visible(actions, TRUE);
    safe_box_append(GTK_BOX(data_box), actions);

    prev_button_ = make_ghost_button("media-skip-backward-symbolic", "Previous",
                                     G_CALLBACK(on_prev_clicked), this);
    safe_box_append(GTK_BOX(actions), prev_button_);

    play_pause_button_ = gtk_button_new();
    gtk_button_set_has_frame(GTK_BUTTON(play_pause_button_), FALSE);
    gtk_widget_add_css_class(play_pause_button_, "album-detail-action-button");
    gtk_widget_add_css_class(play_pause_button_, "album-detail-play-button");
    gtk_widget_set_tooltip_text(play_pause_button_, "Play/Pause");
    accessibility::set_label(play_pause_button_, "Play or pause");
    GtkWidget* play_content = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_halign(play_content, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(play_content, TRUE);
    play_pause_image_ = gtk_image_new_from_icon_name("media-playback-start-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(play_pause_image_), 20);
    gtk_widget_set_visible(play_pause_image_, TRUE);
    gtk_box_append(GTK_BOX(play_content), play_pause_image_);
    play_pause_label_ = gtk_label_new("Play");
    gtk_widget_set_visible(play_pause_label_, TRUE);
    gtk_box_append(GTK_BOX(play_content), play_pause_label_);
    gtk_button_set_child(GTK_BUTTON(play_pause_button_), play_content);
    g_signal_connect(play_pause_button_, "clicked",
                     G_CALLBACK(on_play_pause_clicked), this);
    gtk_widget_set_visible(play_pause_button_, TRUE);
    if (ThemeManager* theme =
            main_window_ ? main_window_->get_theme_manager() : nullptr) {
        theme->apply_detail_action_style(play_pause_button_);
    }
    safe_box_append(GTK_BOX(actions), play_pause_button_);

    next_button_ = make_ghost_button("media-skip-forward-symbolic", "Next",
                                     G_CALLBACK(on_next_clicked), this);
    safe_box_append(GTK_BOX(actions), next_button_);

    // --- Shared wavy progress (same widget as the Now Playing panel) ---
    GtkWidget* progress_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_add_css_class(progress_row, "now-playing-progress-row");
    gtk_widget_set_hexpand(progress_row, TRUE);
    gtk_widget_set_halign(progress_row, GTK_ALIGN_FILL);
    gtk_widget_set_visible(progress_row, TRUE);

    position_label_ = make_label("0:00", "remote-player-time");
    gtk_widget_set_hexpand(position_label_, FALSE);
    safe_box_append(GTK_BOX(progress_row), position_label_);

    progress_wave_ = std::make_unique<ProgressWave>();
    SpectrumRouter::instance().register_wave(progress_wave_.get());
    GtkWidget* wave = progress_wave_->get_widget();
    gtk_widget_add_css_class(wave, "now-playing-progress");
    gtk_widget_set_hexpand(wave, TRUE);
    gtk_widget_set_halign(wave, GTK_ALIGN_FILL);
    gtk_widget_set_valign(wave, GTK_ALIGN_CENTER);
    progress_wave_->set_seek_callback([this](double seconds) {
        if (MprisManager* manager = mpris_manager()) manager->seek(seconds);
    });
    safe_box_append(GTK_BOX(progress_row), wave);

    duration_label_ = make_label("0:00", "remote-player-time");
    gtk_label_set_xalign(GTK_LABEL(duration_label_), 1.0);
    gtk_widget_set_halign(duration_label_, GTK_ALIGN_END);
    gtk_widget_set_hexpand(duration_label_, FALSE);
    safe_box_append(GTK_BOX(progress_row), duration_label_);
    safe_box_append(GTK_BOX(content_box_.get()), progress_row);

    // Shuffle / repeat modes, same treatment as the Now Playing panel.
    GtkWidget* modes_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_add_css_class(modes_box, "now-playing-main-controls");
    gtk_widget_set_halign(modes_box, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(modes_box, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(modes_box, TRUE);

    auto make_mode_button = [](const char* icon_name, const char* tooltip,
                               GCallback toggled, gpointer user_data) {
        GtkWidget* button = gtk_toggle_button_new();
        gtk_button_set_has_frame(GTK_BUTTON(button), FALSE);
        gtk_widget_add_css_class(button, "now-playing-mode-button");
        gtk_widget_set_size_request(button, 40, 40);
        gtk_widget_set_tooltip_text(button, tooltip);
        accessibility::set_label(button, tooltip);
        GtkWidget* image = gtk_image_new_from_icon_name(icon_name);
        gtk_image_set_pixel_size(GTK_IMAGE(image), 20);
        gtk_button_set_child(GTK_BUTTON(button), image);
        g_signal_connect(button, "toggled", toggled, user_data);
        gtk_widget_set_visible(button, TRUE);
        return button;
    };
    shuffle_button_ = make_mode_button("media-playlist-shuffle-symbolic", "Shuffle",
                                       G_CALLBACK(on_shuffle_toggled), this);
    repeat_button_ = make_mode_button("media-playlist-repeat-symbolic", "Repeat",
                                      G_CALLBACK(on_repeat_toggled), this);
    loop_button_ = make_mode_button("media-playlist-repeat-song-symbolic", "Repeat one",
                                    G_CALLBACK(on_loop_toggled), this);
    gtk_box_append(GTK_BOX(modes_box), shuffle_button_);
    gtk_box_append(GTK_BOX(modes_box), repeat_button_);
    gtk_box_append(GTK_BOX(modes_box), loop_button_);
    safe_box_append(GTK_BOX(content_box_.get()), modes_box);

    // --- Volume of the remote player, controllable without touching it ---
    GtkWidget* volume_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_halign(volume_row, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(volume_row, TRUE);
    GtkWidget* volume_icon = gtk_image_new_from_icon_name(
        "audio-volume-high-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(volume_icon), 20);
    gtk_widget_add_css_class(volume_icon, "remote-player-row-icon");
    gtk_widget_set_valign(volume_icon, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(volume_icon, TRUE);
    gtk_box_append(GTK_BOX(volume_row), volume_icon);

    volume_scale_ = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 100, 1);
    gtk_scale_set_draw_value(GTK_SCALE(volume_scale_), FALSE);
    gtk_widget_add_css_class(volume_scale_, "mobile-volume-scale");
    gtk_widget_set_hexpand(volume_scale_, TRUE);
    gtk_widget_set_valign(volume_scale_, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(volume_scale_, TRUE);
    g_signal_connect(volume_scale_, "value-changed",
                     G_CALLBACK(on_volume_value_changed), this);
    g_signal_connect(volume_scale_, "button-press-event",
                     G_CALLBACK(on_volume_press), this);
    g_signal_connect(volume_scale_, "button-release-event",
                     G_CALLBACK(on_volume_release), this);
    gtk_box_append(GTK_BOX(volume_row), volume_scale_);
    safe_box_append(GTK_BOX(content_box_.get()), volume_row);

    // --- Paired device strip (KDE Connect): identity + Ping/Ring ---
    GtkWidget* device_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_halign(device_row, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(device_row, TRUE);
    GtkWidget* device_icon = gtk_image_new_from_icon_name("phone-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(device_icon), 20);
    gtk_widget_add_css_class(device_icon, "remote-player-row-icon");
    gtk_widget_set_valign(device_icon, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(device_icon, TRUE);
    gtk_box_append(GTK_BOX(device_row), device_icon);
    device_label_ = make_label("No paired device", "caption");
    gtk_widget_add_css_class(device_label_, "mobile-device-label");
    gtk_widget_set_valign(device_label_, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(device_row), device_label_);
    device_ping_button_ = make_ghost_button(
        "mail-send-symbolic", "Ping device", G_CALLBACK(on_ping_clicked), this);
    gtk_box_append(GTK_BOX(device_row), device_ping_button_);
    device_ring_button_ = make_ghost_button(
        "audio-volume-high-symbolic", "Ring device",
        G_CALLBACK(on_ring_clicked), this);
    gtk_box_append(GTK_BOX(device_row), device_ring_button_);
    safe_box_append(GTK_BOX(content_box_.get()), device_row);

    create_tabs();

    // --- Remote players list (section-title + track-row treatment) ---
    GtkWidget* players_box_outer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 16);
    gtk_widget_set_visible(players_box_outer, TRUE);
    safe_box_append(GTK_BOX(content_box_.get()), players_box_outer);

    GtkWidget* players_title = gtk_label_new("Connected players");
    gtk_widget_add_css_class(players_title, "section-title");
    gtk_label_set_xalign(GTK_LABEL(players_title), 0.0);
    gtk_widget_set_halign(players_title, GTK_ALIGN_START);
    gtk_widget_set_visible(players_title, TRUE);
    safe_box_append(GTK_BOX(players_box_outer), players_title);

    players_box_.reset(gtk_list_box_new());
    g_object_ref_sink(players_box_.get());
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(players_box_.get()),
                                    GTK_SELECTION_NONE);
    gtk_widget_add_css_class(players_box_.get(), "remote-player-list");
    gtk_widget_set_visible(players_box_.get(), TRUE);
    g_signal_connect(players_box_.get(), "row-activated",
                     G_CALLBACK(on_player_row_activated), this);
    safe_box_append(GTK_BOX(players_box_outer), players_box_.get());

    empty_state_ = std::make_unique<EmptyState>();
    empty_state_->setup(
        "phone-symbolic", "No remote player found",
        "Pair your phone with KDE Connect (and enable its Media Player "
        "plugin), then play media on it — title, artwork, lyrics and "
        "controls appear here without touching the phone. Any other "
        "media player on this machine works the same way.");
    gtk_widget_set_visible(empty_state_->get_widget(), FALSE);
    safe_box_append(GTK_BOX(root_.get()), empty_state_->get_widget());
}

void RemotePlayerPage::create_tabs() {
    // Same segmented Lyrics/Queue control as the Now Playing panel.
    GtkWidget* tabs_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_add_css_class(tabs_box, "now-playing-tabs");
    gtk_widget_set_hexpand(tabs_box, TRUE);
    gtk_widget_set_halign(tabs_box, GTK_ALIGN_FILL);
    gtk_widget_set_visible(tabs_box, TRUE);

    GtkWidget* tab_buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_box_set_homogeneous(GTK_BOX(tab_buttons), TRUE);
    gtk_widget_add_css_class(tab_buttons, "now-playing-tab-buttons");
    gtk_widget_set_hexpand(tab_buttons, TRUE);
    gtk_widget_set_halign(tab_buttons, GTK_ALIGN_FILL);
    gtk_widget_set_visible(tab_buttons, TRUE);

    lyrics_tab_ = gtk_button_new_with_label("Lyrics");
    gtk_button_set_has_frame(GTK_BUTTON(lyrics_tab_), FALSE);
    gtk_widget_add_css_class(lyrics_tab_, "now-playing-tab-button");
    gtk_widget_set_hexpand(lyrics_tab_, TRUE);
    gtk_widget_set_halign(lyrics_tab_, GTK_ALIGN_FILL);
    gtk_widget_set_visible(lyrics_tab_, TRUE);
    g_signal_connect(lyrics_tab_, "clicked", G_CALLBACK(on_lyrics_tab_clicked), this);

    queue_tab_ = gtk_button_new_with_label("Queue");
    gtk_button_set_has_frame(GTK_BUTTON(queue_tab_), FALSE);
    gtk_widget_add_css_class(queue_tab_, "now-playing-tab-button");
    gtk_widget_set_hexpand(queue_tab_, TRUE);
    gtk_widget_set_halign(queue_tab_, GTK_ALIGN_FILL);
    gtk_widget_set_visible(queue_tab_, TRUE);
    g_signal_connect(queue_tab_, "clicked", G_CALLBACK(on_queue_tab_clicked), this);

    safe_box_append(GTK_BOX(tab_buttons), lyrics_tab_);
    library_tab_ = gtk_button_new_with_label("Library");
    gtk_button_set_has_frame(GTK_BUTTON(library_tab_), FALSE);
    gtk_widget_add_css_class(library_tab_, "now-playing-tab-button");
    gtk_widget_set_hexpand(library_tab_, TRUE);
    gtk_widget_set_halign(library_tab_, GTK_ALIGN_FILL);
    gtk_widget_set_visible(library_tab_, TRUE);
    g_signal_connect(library_tab_, "clicked",
                     G_CALLBACK(on_library_tab_clicked), this);

    safe_box_append(GTK_BOX(tab_buttons), queue_tab_);
    safe_box_append(GTK_BOX(tab_buttons), library_tab_);
    safe_box_append(GTK_BOX(tabs_box), tab_buttons);

    tab_content_stack_ = gtk_stack_new();
    gtk_widget_add_css_class(tab_content_stack_, "now-playing-tab-content");
    gtk_widget_set_hexpand(tab_content_stack_, TRUE);
    gtk_widget_set_halign(tab_content_stack_, GTK_ALIGN_FILL);
    gtk_widget_set_valign(tab_content_stack_, GTK_ALIGN_FILL);
    gtk_stack_set_transition_type(GTK_STACK(tab_content_stack_),
                                  GTK_STACK_TRANSITION_TYPE_SLIDE_LEFT_RIGHT);
    gtk_stack_set_transition_duration(GTK_STACK(tab_content_stack_), 160);
    gtk_widget_set_visible(tab_content_stack_, TRUE);
    safe_box_append(GTK_BOX(tabs_box), tab_content_stack_);

    synced_lyrics_view_ = std::make_unique<SyncedLyricsView>(
        [this](int position_ms) {
            if (MprisManager* manager = mpris_manager()) {
                manager->seek(position_ms / 1000.0);
            }
        },
        false);
    GtkWidget* lyrics_widget = synced_lyrics_view_->get_widget();
    gtk_widget_set_hexpand(lyrics_widget, TRUE);
    gtk_widget_set_halign(lyrics_widget, GTK_ALIGN_FILL);
    gtk_widget_set_valign(lyrics_widget, GTK_ALIGN_FILL);
    gtk_widget_set_size_request(lyrics_widget, -1, 440);
    gtk_widget_set_visible(lyrics_widget, TRUE);
    gtk_stack_add_named(GTK_STACK(tab_content_stack_), lyrics_widget, "lyrics");

    auto make_empty_page = [](const char* icon_name, const char* title,
                              const char* description) {
        GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
        gtk_widget_add_css_class(box, "empty-state");
        gtk_widget_set_hexpand(box, TRUE);
        gtk_widget_set_halign(box, GTK_ALIGN_CENTER);
        gtk_widget_set_valign(box, GTK_ALIGN_CENTER);
        gtk_widget_set_size_request(box, -1, 440);
        gtk_widget_set_visible(box, TRUE);

        GtkWidget* icon = gtk_image_new_from_icon_name(icon_name);
        gtk_widget_add_css_class(icon, "empty-state-icon");
        gtk_image_set_pixel_size(GTK_IMAGE(icon), 40);
        gtk_widget_set_halign(icon, GTK_ALIGN_CENTER);
        gtk_widget_set_visible(icon, TRUE);
        safe_box_append(GTK_BOX(box), icon);

        GtkWidget* title_label = gtk_label_new(title);
        gtk_widget_add_css_class(title_label, "empty-state-title");
        gtk_label_set_xalign(GTK_LABEL(title_label), 0.5);
        gtk_widget_set_halign(title_label, GTK_ALIGN_CENTER);
        gtk_widget_set_visible(title_label, TRUE);
        safe_box_append(GTK_BOX(box), title_label);

        GtkWidget* desc_label = gtk_label_new(description);
        gtk_widget_add_css_class(desc_label, "empty-state-description");
        gtk_label_set_xalign(GTK_LABEL(desc_label), 0.5);
        gtk_label_set_wrap(GTK_LABEL(desc_label), TRUE);
        gtk_label_set_wrap_mode(GTK_LABEL(desc_label), PANGO_WRAP_WORD_CHAR);
        gtk_label_set_max_width_chars(GTK_LABEL(desc_label), 40);
        gtk_widget_set_halign(desc_label, GTK_ALIGN_CENTER);
        gtk_widget_set_visible(desc_label, TRUE);
        safe_box_append(GTK_BOX(box), desc_label);
        return box;
    };

    gtk_stack_add_named(GTK_STACK(tab_content_stack_),
                        make_empty_page("text-x-generic-symbolic",
                                        "No lyrics available",
                                        "No lyrics for this track were found in your library."),
                        "lyrics_empty");
    // Queue: real MPRIS TrackList when the player implements it;
    // otherwise the tracks observed playing on this device this session
    // (see rebuild_queue_tab) — never invented tracks.
    {
        GtkWidget* queue_page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
        gtk_widget_set_hexpand(queue_page, TRUE);
        gtk_widget_set_halign(queue_page, GTK_ALIGN_FILL);
        gtk_widget_set_valign(queue_page, GTK_ALIGN_FILL);
        gtk_widget_set_visible(queue_page, TRUE);
        queue_note_label_ = make_label("", "caption");
        gtk_widget_add_css_class(queue_note_label_, "mobile-tab-note");
        gtk_label_set_wrap(GTK_LABEL(queue_note_label_), TRUE);
        gtk_label_set_wrap_mode(GTK_LABEL(queue_note_label_),
                                PANGO_WRAP_WORD_CHAR);
        safe_box_append(GTK_BOX(queue_page), queue_note_label_);

        queue_box_.reset(gtk_list_box_new());
        g_object_ref_sink(queue_box_.get());
        gtk_list_box_set_selection_mode(GTK_LIST_BOX(queue_box_.get()),
                                        GTK_SELECTION_NONE);
        gtk_widget_add_css_class(queue_box_.get(), "remote-player-list");
        gtk_widget_set_hexpand(queue_box_.get(), TRUE);
        gtk_widget_set_visible(queue_box_.get(), TRUE);
        g_signal_connect(queue_box_.get(), "row-activated",
                         G_CALLBACK(on_queue_row_activated), this);
        safe_box_append(GTK_BOX(queue_page), queue_box_.get());
        gtk_stack_add_named(GTK_STACK(tab_content_stack_), queue_page, "queue");
    }

    // Library: local tracks matching what is playing on the device;
    // activating one plays it here, on this machine.
    {
        GtkWidget* library_page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
        gtk_widget_set_hexpand(library_page, TRUE);
        gtk_widget_set_halign(library_page, GTK_ALIGN_FILL);
        gtk_widget_set_valign(library_page, GTK_ALIGN_FILL);
        gtk_widget_set_visible(library_page, TRUE);
        library_note_label_ = make_label("", "caption");
        gtk_widget_add_css_class(library_note_label_, "mobile-tab-note");
        gtk_label_set_wrap(GTK_LABEL(library_note_label_), TRUE);
        gtk_label_set_wrap_mode(GTK_LABEL(library_note_label_),
                                PANGO_WRAP_WORD_CHAR);
        safe_box_append(GTK_BOX(library_page), library_note_label_);

        library_box_.reset(gtk_list_box_new());
        g_object_ref_sink(library_box_.get());
        gtk_list_box_set_selection_mode(GTK_LIST_BOX(library_box_.get()),
                                        GTK_SELECTION_NONE);
        gtk_widget_add_css_class(library_box_.get(), "remote-player-list");
        gtk_widget_set_hexpand(library_box_.get(), TRUE);
        gtk_widget_set_visible(library_box_.get(), TRUE);
        g_signal_connect(library_box_.get(), "row-activated",
                         G_CALLBACK(on_library_row_activated), this);
        safe_box_append(GTK_BOX(library_page), library_box_.get());
        gtk_stack_add_named(GTK_STACK(tab_content_stack_), library_page,
                            "library");
    }

    safe_box_append(GTK_BOX(content_box_.get()), tabs_box);
    show_active_tab();
}

void RemotePlayerPage::show_active_tab() {
    if (!tab_content_stack_) return;
    const char* page = "queue";
    if (active_tab_ == 0) {
        page = has_lyrics_ ? "lyrics" : "lyrics_empty";
    } else if (active_tab_ == 2) {
        page = "library";
    }
    gtk_stack_set_visible_child_name(GTK_STACK(tab_content_stack_), page);
    GtkWidget* tabs[3] = {lyrics_tab_, queue_tab_, library_tab_};
    for (int i = 0; i < 3; ++i) {
        if (tabs[i] == nullptr) continue;
        if (i == active_tab_) {
            gtk_widget_add_css_class(tabs[i], "active");
        } else {
            gtk_widget_remove_css_class(tabs[i], "active");
        }
    }
}

void RemotePlayerPage::set_remote_lyrics(const std::string& lyrics) {
    has_lyrics_ = !lyrics.empty();
    if (synced_lyrics_view_) {
        if (has_lyrics_) {
            if (lyrics.find('[') != std::string::npos &&
                lyrics.find(']') != std::string::npos) {
                SyncedLyrics parsed = LrcParser::parse(lyrics);
                if (parsed.valid()) {
                    synced_lyrics_view_->set_lyrics(parsed);
                } else {
                    synced_lyrics_view_->set_message(lyrics);
                }
            } else {
                synced_lyrics_view_->set_message(lyrics);
            }
        } else {
            synced_lyrics_view_->set_message("No lyrics available.");
        }
    }
    show_active_tab();
}

void RemotePlayerPage::request_lyrics_for_remote_track(const MprisPlayerInfo& info) {
    // Remote tracks have no local id; match title/artist against the
    // library, then reuse the same lyrics services as local playback.
    if (info.track_title.empty() || !library_service_) {
        set_remote_lyrics("");
        return;
    }
    const std::vector<Track> results = library_service_->search_tracks(info.track_title);
    std::vector<Track> by_artist;  // outlives the synchronous picks below
    const Track* best = nullptr;
    for (const Track& track : results) {
        if (normalize_part(track.title) == normalize_part(info.track_title) &&
            (info.track_artist.empty() ||
             part_matches(track.artist, info.track_artist))) {
            best = &track;
            break;
        }
    }
    if (!best) {
        for (const Track& track : results) {
            if (normalize_part(track.title) == normalize_part(info.track_title)) {
                best = &track;
                break;
            }
        }
    }
    if (!best && !info.track_artist.empty()) {
        by_artist = library_service_->get_tracks_by_artist(info.track_artist);
        for (const Track& track : by_artist) {
            if (normalize_part(track.title) ==
                normalize_part(info.track_title)) {
                best = &track;
                break;
            }
        }
    }
    if (!best) {
        set_remote_lyrics("");
        return;
    }
    if (!best->embedded_lyrics.empty()) {
        set_remote_lyrics(best->embedded_lyrics);
        return;
    }
    ILyricsService* lyrics_service = main_window_
        ? dynamic_cast<ILyricsService*>(main_window_->get_backend())
        : nullptr;
    if (!lyrics_service) {
        set_remote_lyrics("");
        return;
    }
    const std::string local_id = best->id;
    auto alive = alive_;
    const std::string key = lyrics_key_;
    lyrics_service->request_synced_lyrics(
        local_id,
        [this, alive, key, local_id, lyrics_service](
            const std::string& /*id*/, const std::string& text) {
            if (!alive || !*alive || key != lyrics_key_) return;
            if (!text.empty()) {
                set_remote_lyrics(text);
                return;
            }
            lyrics_service->request_plain_lyrics(
                local_id,
                [this, alive, key](const std::string& /*id2*/,
                                   const std::string& plain) {
                    if (!alive || !*alive || key != lyrics_key_) return;
                    set_remote_lyrics(plain);
                });
        });
}

MprisManager* RemotePlayerPage::mpris_manager() const {
    if (!main_window_) return nullptr;
    auto* controller = dynamic_cast<BackendController*>(main_window_->get_backend());
    return controller ? controller->get_mpris_manager() : nullptr;
}

void RemotePlayerPage::refresh() {
    update_from_bridge();
}

void RemotePlayerPage::update_play_pause_button(bool playing) {
    if (play_pause_state_set_ && play_pause_is_playing_ == playing) return;
    play_pause_is_playing_ = playing;
    play_pause_state_set_ = true;
    gtk_image_set_from_icon_name(
        GTK_IMAGE(play_pause_image_),
        playing ? "media-playback-pause-symbolic" : "media-playback-start-symbolic");
    gtk_label_set_text(GTK_LABEL(play_pause_label_), playing ? "Pause" : "Play");
}

void RemotePlayerPage::rebuild_player_rows(
    const std::vector<MprisPlayerInfo>& players, const std::string& active_name) {
    safe_list_box_remove_all(GTK_LIST_BOX(players_box_.get()));
    for (const MprisPlayerInfo& player : players) {
        // ListBoxRow (like album track rows), not GtkButton: a button
        // centers its child at natural width instead of filling the row.
        GtkWidget* row = gtk_list_box_row_new();
        gtk_widget_add_css_class(row, "remote-player-row");
        if (player.dbus_name == active_name) {
            gtk_widget_add_css_class(row, "active");
        }
        gtk_widget_set_tooltip_text(row, player.dbus_name.c_str());

        GtkWidget* content = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
        gtk_widget_set_hexpand(content, TRUE);
        gtk_widget_set_halign(content, GTK_ALIGN_FILL);
        gtk_widget_set_valign(content, GTK_ALIGN_CENTER);
        gtk_widget_set_margin_start(content, 12);
        gtk_widget_set_margin_end(content, 12);
        gtk_widget_set_margin_top(content, 10);
        gtk_widget_set_margin_bottom(content, 10);
        gtk_widget_set_visible(content, TRUE);

        {
            // 40px rounded tile, matching track-row artwork thumbnails.
            // Horizontal slot like the sidebar's icon slots (a vertical box
            // here inflated the row's measured width and pushed the text).
            GtkWidget* tile = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
            gtk_widget_add_css_class(tile, "remote-player-row-tile");
            gtk_widget_set_size_request(tile, 40, 40);
            gtk_widget_set_halign(tile, GTK_ALIGN_CENTER);
            gtk_widget_set_valign(tile, GTK_ALIGN_CENTER);
            gtk_widget_set_visible(tile, TRUE);
            GtkWidget* icon = gtk_image_new_from_icon_name("phone-symbolic");
            gtk_widget_add_css_class(icon, "remote-player-row-icon");
            gtk_image_set_pixel_size(GTK_IMAGE(icon), 20);
            gtk_widget_set_halign(icon, GTK_ALIGN_CENTER);
            gtk_widget_set_valign(icon, GTK_ALIGN_CENTER);
            gtk_widget_set_vexpand(icon, TRUE);
            gtk_widget_set_visible(icon, TRUE);
            gtk_box_append(GTK_BOX(tile), icon);
            gtk_box_append(GTK_BOX(content), tile);
        }

        GtkWidget* text_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 1);
        gtk_widget_set_hexpand(text_box, TRUE);
        gtk_widget_set_valign(text_box, GTK_ALIGN_CENTER);
        gtk_widget_set_visible(text_box, TRUE);

        const std::string name =
            player.identity.empty() ? player.dbus_name : player.identity;
        GtkWidget* name_label = make_label(name.c_str(), "remote-player-row-title");
        gtk_widget_set_hexpand(name_label, TRUE);
        safe_box_append(GTK_BOX(text_box), name_label);

        std::string sub;
        if (!player.track_title.empty()) {
            sub = player.track_title;
            if (!player.track_artist.empty()) sub += " — " + player.track_artist;
        }
        GtkWidget* sub_label = make_label(sub.c_str(), "remote-player-row-sub");
        gtk_widget_set_hexpand(sub_label, TRUE);
        gtk_widget_set_visible(sub_label, !sub.empty());
        safe_box_append(GTK_BOX(text_box), sub_label);
        safe_box_append(GTK_BOX(content), text_box);

        GtkWidget* status_label = make_label(
            player.is_playing ? "Playing" : "Paused", "remote-player-row-status");
        if (player.is_playing) {
            gtk_widget_add_css_class(status_label, "playing");
        }
        gtk_label_set_xalign(GTK_LABEL(status_label), 1.0);
        gtk_widget_set_halign(status_label, GTK_ALIGN_END);
        gtk_widget_set_valign(status_label, GTK_ALIGN_CENTER);
        gtk_widget_set_hexpand(status_label, FALSE);
        safe_box_append(GTK_BOX(content), status_label);

        gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), content);
        g_object_set_data_full(G_OBJECT(row), kPlayerNameKey,
                               g_strdup(player.dbus_name.c_str()), g_free);
        gtk_widget_set_visible(row, TRUE);
        gtk_list_box_append(GTK_LIST_BOX(players_box_.get()), row);
    }
}

void RemotePlayerPage::update_from_bridge() {
    MprisManager* manager = mpris_manager();
    auto active = manager ? manager->get_active_player() : std::nullopt;

    if (manager) {
        const std::vector<MprisPlayerInfo> players = manager->get_players();
        std::string signature;
        for (const MprisPlayerInfo& player : players) {
            signature += player.dbus_name;
            signature += player.is_playing ? "|1;" : "|0;";
            signature += player.track_title;
            signature += "|";
        }
        signature += "@";
        signature += manager->get_active_player_name();
        if (signature != players_signature_) {
            players_signature_ = signature;
            rebuild_player_rows(players, manager->get_active_player_name());
        }
    } else if (!players_signature_.empty()) {
        players_signature_.clear();
        rebuild_player_rows({}, "");
    }

    update_device_strip();

    const bool show_content = active.has_value();
    gtk_widget_set_visible(content_box_.get(), show_content);
    gtk_widget_set_visible(empty_state_->get_widget(), !show_content);
    if (!show_content) return;

    const MprisPlayerInfo& info = *active;
    const std::string source = info.identity.empty() ? info.dbus_name : info.identity;
    const std::string status = !info.playback_status.empty()
        ? info.playback_status
        : (info.is_playing ? "Playing" : "Paused");
    gtk_label_set_text(GTK_LABEL(meta_label_),
                       (source + "  •  " + status).c_str());
    gtk_widget_set_visible(hero_equalizer_->get_widget(), info.is_playing);
    if (!play_pause_state_set_ || play_pause_is_playing_ != info.is_playing) {
        hero_equalizer_->set_playing(info.is_playing);
    }

    gtk_label_set_text(GTK_LABEL(title_label_),
                       info.track_title.empty() ? "Unknown title" : info.track_title.c_str());
    gtk_label_set_text(GTK_LABEL(artist_label_),
                       info.track_artist.empty() ? "Unknown artist" : info.track_artist.c_str());
    gtk_label_set_text(GTK_LABEL(album_label_), info.track_album.c_str());
    gtk_widget_set_visible(album_label_, !info.track_album.empty());

    current_art_url_ = info.track_art_url;
    std::string artwork_path = local_path_from_art_url(info.track_art_url);
    if (artwork_path.empty() && !info.track_art_url.empty() &&
        (info.track_art_url.rfind("http://", 0) == 0 ||
         info.track_art_url.rfind("https://", 0) == 0)) {
        artwork_path = request_remote_artwork(info.track_art_url);
    }
    if (artwork_path != current_artwork_path_) {
        current_artwork_path_ = artwork_path;
        artwork_view_->set_artwork_path(current_artwork_path_);
        if (main_window_ && main_window_->get_middle_library()) {
            main_window_->get_middle_library()->update_palette_for_active_page();
        }
    }

    // Lyrics follow track changes only, not every poll tick.
    const std::string track_key = normalize_part(info.track_title) + "|" +
                                  normalize_part(info.track_artist) + "|" +
                                  normalize_part(info.track_album);
    if (track_key != lyrics_key_) {
        lyrics_key_ = track_key;
        has_lyrics_ = false;
        if (synced_lyrics_view_) synced_lyrics_view_->set_message("");
        show_active_tab();
        request_lyrics_for_remote_track(info);
        if (!info.track_title.empty() &&
            (history_.empty() ||
             normalize_part(history_.front().track_title) !=
                 normalize_part(info.track_title) ||
             normalize_part(history_.front().track_artist) !=
                 normalize_part(info.track_artist))) {
            history_.insert(history_.begin(), info);
            if (history_.size() > 25) history_.pop_back();
        }
        rebuild_queue_tab(info);
        rebuild_library_tab(info);
    }

    const double duration = info.duration > 0.0 ? info.duration : 0.0;
    const double position = duration > 0.0
        ? std::min(std::max(info.position, 0.0), duration)
        : std::max(info.position, 0.0);
    gtk_label_set_text(GTK_LABEL(position_label_), format_time(position).c_str());
    gtk_label_set_text(GTK_LABEL(duration_label_), format_time(duration).c_str());

    progress_wave_->set_duration(duration);
    progress_wave_->set_progress(duration > 0.0 ? position / duration : 0.0);
    progress_wave_->set_playing(info.is_playing);
    progress_wave_->set_can_seek(info.can_seek && duration > 0.0);
    gtk_widget_set_sensitive(progress_wave_->get_widget(), duration > 0.0);

    if (synced_lyrics_view_ && synced_lyrics_view_->has_lyrics()) {
        synced_lyrics_view_->set_position(static_cast<int>(position * 1000),
                                          static_cast<int>(duration * 1000));
    }

    updating_modes_ = true;
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(shuffle_button_), info.shuffle);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(repeat_button_),
                                 info.loop_state == 1);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(loop_button_),
                                 info.loop_state == 2);
    updating_modes_ = false;
    gtk_widget_set_sensitive(shuffle_button_, info.can_control);
    gtk_widget_set_sensitive(repeat_button_, info.can_control);
    gtk_widget_set_sensitive(loop_button_, info.can_control);

    if (volume_scale_ != nullptr && !volume_adjusting_) {
        const double target = info.volume * 100.0;
        if (std::fabs(gtk_range_get_value(GTK_RANGE(volume_scale_)) -
                      target) > 0.5) {
            volume_updating_ = true;
            gtk_range_set_value(GTK_RANGE(volume_scale_), target);
            volume_updating_ = false;
        }
        gtk_widget_set_sensitive(volume_scale_, info.can_control);
    }

    update_play_pause_button(info.is_playing);
    gtk_widget_set_sensitive(play_pause_button_,
                             info.can_control || info.can_play || info.can_pause);
    gtk_widget_set_sensitive(prev_button_, info.can_go_previous);
    gtk_widget_set_sensitive(next_button_, info.can_go_next);
}

gboolean RemotePlayerPage::on_poll_tick(gpointer user_data) {
    auto* self = static_cast<RemotePlayerPage*>(user_data);
    if (self && self->alive_ && *self->alive_) {
        self->update_from_bridge();
    }
    return G_SOURCE_CONTINUE;
}

void RemotePlayerPage::on_prev_clicked(GtkButton*, gpointer user_data) {
    auto* self = static_cast<RemotePlayerPage*>(user_data);
    if (MprisManager* manager = self->mpris_manager()) manager->previous();
}

void RemotePlayerPage::on_play_pause_clicked(GtkButton*, gpointer user_data) {
    auto* self = static_cast<RemotePlayerPage*>(user_data);
    if (MprisManager* manager = self->mpris_manager()) manager->play_pause();
}

void RemotePlayerPage::on_next_clicked(GtkButton*, gpointer user_data) {
    auto* self = static_cast<RemotePlayerPage*>(user_data);
    if (MprisManager* manager = self->mpris_manager()) manager->next();
}

void RemotePlayerPage::on_player_row_activated(GtkListBox*, GtkListBoxRow* row,
                                                gpointer user_data) {
    auto* self = static_cast<RemotePlayerPage*>(user_data);
    const char* name = static_cast<const char*>(
        g_object_get_data(G_OBJECT(row), kPlayerNameKey));
    if (!name) return;
    if (MprisManager* manager = self->mpris_manager()) {
        manager->set_active_player(name);
        self->update_from_bridge();
    }
}

void RemotePlayerPage::on_shuffle_toggled(GtkToggleButton* button, gpointer user_data) {
    auto* self = static_cast<RemotePlayerPage*>(user_data);
    if (self->updating_modes_) return;
    if (MprisManager* manager = self->mpris_manager()) {
        manager->set_shuffle(gtk_toggle_button_get_active(button));
    }
}

void RemotePlayerPage::on_repeat_toggled(GtkToggleButton* button, gpointer user_data) {
    auto* self = static_cast<RemotePlayerPage*>(user_data);
    if (self->updating_modes_) return;
    if (MprisManager* manager = self->mpris_manager()) {
        manager->set_loop_state(gtk_toggle_button_get_active(button) ? 1 : 0);
    }
}

void RemotePlayerPage::on_loop_toggled(GtkToggleButton* button, gpointer user_data) {
    auto* self = static_cast<RemotePlayerPage*>(user_data);
    if (self->updating_modes_) return;
    if (MprisManager* manager = self->mpris_manager()) {
        manager->set_loop_state(gtk_toggle_button_get_active(button) ? 2 : 0);
    }
}

void RemotePlayerPage::on_lyrics_tab_clicked(GtkButton*, gpointer user_data) {
    auto* self = static_cast<RemotePlayerPage*>(user_data);
    self->active_tab_ = 0;
    self->show_active_tab();
}

void RemotePlayerPage::on_queue_tab_clicked(GtkButton*, gpointer user_data) {
    auto* self = static_cast<RemotePlayerPage*>(user_data);
    self->active_tab_ = 1;
    if (MprisManager* manager = self->mpris_manager()) {
        if (const auto current = manager->get_active_player()) {
            self->rebuild_queue_tab(*current);
        }
    }
    self->show_active_tab();
}

void RemotePlayerPage::on_library_tab_clicked(GtkButton*, gpointer user_data) {
    auto* self = static_cast<RemotePlayerPage*>(user_data);
    self->active_tab_ = 2;
    self->show_active_tab();
}

void RemotePlayerPage::on_queue_row_activated(GtkListBox*, GtkListBoxRow* row,
                                              gpointer user_data) {
    auto* self = static_cast<RemotePlayerPage*>(user_data);
    const char* id = static_cast<const char*>(
        g_object_get_data(G_OBJECT(row), kQueueTrackIdKey));
    if (id == nullptr || *id == '\0') return;
    if (MprisManager* manager = self->mpris_manager()) {
        manager->goto_track(id);
        self->update_from_bridge();
    }
}

void RemotePlayerPage::on_library_row_activated(GtkListBox*, GtkListBoxRow* row,
                                                gpointer user_data) {
    auto* self = static_cast<RemotePlayerPage*>(user_data);
    const char* id = static_cast<const char*>(
        g_object_get_data(G_OBJECT(row), kLibraryTrackIdKey));
    if (id == nullptr || *id == '\0') return;
    if (IPlayerService* player = self->player_service()) {
        player->play_track(id);
    }
}

void RemotePlayerPage::on_volume_value_changed(GtkRange* range,
                                                gpointer user_data) {
    auto* self = static_cast<RemotePlayerPage*>(user_data);
    if (self->volume_updating_ || !self->volume_adjusting_) return;
    if (MprisManager* manager = self->mpris_manager()) {
        manager->set_volume(gtk_range_get_value(range) / 100.0);
    }
}

gboolean RemotePlayerPage::on_volume_press(GtkWidget*, GdkEvent*, gpointer user_data) {
    auto* self = static_cast<RemotePlayerPage*>(user_data);
    self->volume_adjusting_ = true;
    return FALSE;
}

gboolean RemotePlayerPage::on_volume_release(GtkWidget* widget, GdkEvent*, gpointer user_data) {
    auto* self = static_cast<RemotePlayerPage*>(user_data);
    self->volume_adjusting_ = false;
    if (MprisManager* manager = self->mpris_manager()) {
        manager->set_volume(
            gtk_range_get_value(GTK_RANGE(widget)) / 100.0);
    }
    return FALSE;
}

void RemotePlayerPage::on_ping_clicked(GtkButton* button, gpointer user_data) {
    auto* self = static_cast<RemotePlayerPage*>(user_data);
    const char* id = static_cast<const char*>(
        g_object_get_data(G_OBJECT(button), kDeviceIdKey));
    if (id == nullptr || *id == '\0') return;
    if (IPlayerService* player = self->player_service()) {
        player->kde_ping_device(id);
    }
}

void RemotePlayerPage::on_ring_clicked(GtkButton* button, gpointer user_data) {
    auto* self = static_cast<RemotePlayerPage*>(user_data);
    const char* id = static_cast<const char*>(
        g_object_get_data(G_OBJECT(button), kDeviceIdKey));
    if (id == nullptr || *id == '\0') return;
    if (IPlayerService* player = self->player_service()) {
        player->kde_ring_device(id);
    }
}


IPlayerService* RemotePlayerPage::player_service() const {
    if (!main_window_) return nullptr;
    return dynamic_cast<IPlayerService*>(main_window_->get_backend());
}

void RemotePlayerPage::rebuild_queue_tab(const MprisPlayerInfo& info) {
    if (!queue_box_ || !queue_note_label_) return;
    MprisManager* manager = mpris_manager();
    tracklist_supported_ =
        manager != nullptr && manager->active_supports_tracklist();
    tracklist_.clear();
    if (tracklist_supported_) {
        tracklist_ = manager->get_active_tracklist();
    }

    safe_list_box_remove_all(GTK_LIST_BOX(queue_box_.get()));
    if (tracklist_supported_ && !tracklist_.empty()) {
        gtk_label_set_text(GTK_LABEL(queue_note_label_),
                           "Queue on the connected device — activate a "
                           "track to jump to it there, without touching "
                           "the device.");
        for (const MprisTrackEntry& track : tracklist_) {
            const bool is_current =
                !info.track_id.empty() && track.id == info.track_id;
            std::string sub = track.artist;
            if (!track.album.empty()) {
                if (!sub.empty()) sub += " — ";
                sub += track.album;
            }
            GtkWidget* row = make_remote_track_row(
                "media-playlist-symbolic",
                track.title.empty() ? "Unknown title" : track.title, sub,
                is_current ? "Now playing" : format_time(track.duration),
                is_current);
            g_object_set_data_full(G_OBJECT(row), kQueueTrackIdKey,
                                   g_strdup(track.id.c_str()), g_free);
            gtk_widget_set_tooltip_text(row, track.id.c_str());
            gtk_list_box_append(GTK_LIST_BOX(queue_box_.get()), row);
        }
        return;
    }

    // KDE Connect's bridge (and most remote players) expose no TrackList:
    // show what has actually played on this device this session instead
    // of inventing an upcoming queue.
    gtk_label_set_text(GTK_LABEL(queue_note_label_),
                       "This player doesn't expose its queue, so upcoming "
                       "tracks can't be listed. Recently played on this "
                       "device:");
    for (const MprisPlayerInfo& played : history_) {
        const bool is_current =
            normalize_part(played.track_title) ==
                normalize_part(info.track_title) &&
            normalize_part(played.track_artist) ==
                normalize_part(info.track_artist);
        std::string sub = played.track_artist;
        if (!played.track_album.empty()) {
            if (!sub.empty()) sub += " — ";
            sub += played.track_album;
        }
        GtkWidget* row = make_remote_track_row(
            "audio-x-generic-symbolic", played.track_title, sub,
            is_current ? "Now playing" : format_time(played.duration),
            is_current);
        gtk_list_box_append(GTK_LIST_BOX(queue_box_.get()), row);
    }
}

void RemotePlayerPage::rebuild_library_tab(const MprisPlayerInfo& info) {
    if (!library_box_ || !library_note_label_) return;
    safe_list_box_remove_all(GTK_LIST_BOX(library_box_.get()));
    if (!library_service_) return;

    std::vector<Track> ordered;
    std::vector<std::string> seen;
    auto add_track = [&ordered, &seen](const Track& track) {
        if (track.id.empty()) return;
        if (std::find(seen.begin(), seen.end(), track.id) != seen.end()) {
            return;
        }
        seen.push_back(track.id);
        ordered.push_back(track);
    };

    // Exact match first, then the same album, then the same artist.
    for (const Track& track : library_service_->search_tracks(info.track_title)) {
        if (normalize_part(track.title) == normalize_part(info.track_title) &&
            (info.track_artist.empty() ||
             part_matches(track.artist, info.track_artist))) {
            add_track(track);
        }
    }
    if (!info.track_album.empty()) {
        for (const Track& track :
             library_service_->search_tracks(info.track_album)) {
            if (normalize_part(track.album) ==
                normalize_part(info.track_album)) {
                add_track(track);
            }
        }
    }
    if (!info.track_artist.empty()) {
        for (const Track& track :
             library_service_->get_tracks_by_artist(info.track_artist)) {
            add_track(track);
        }
    }

    constexpr size_t kMaxRows = 30;
    if (ordered.empty()) {
        gtk_label_set_text(GTK_LABEL(library_note_label_),
                           "No matching tracks in your library yet. "
                           "Tracks you add here will show up here when "
                           "they match what is playing on the device.");
        return;
    }
    gtk_label_set_text(GTK_LABEL(library_note_label_),
                       "Matching tracks in your library — activate one "
                       "to play it here instead.");
    for (size_t i = 0; i < ordered.size() && i < kMaxRows; ++i) {
        const Track& track = ordered[i];
        std::string sub = track.artist;
        if (!track.album.empty()) {
            if (!sub.empty()) sub += " — ";
            sub += track.album;
        }
        GtkWidget* row = make_remote_track_row(
            "audio-x-generic-symbolic", track.title, sub,
            format_time(static_cast<double>(track.duration)), false);
        g_object_set_data_full(G_OBJECT(row), kLibraryTrackIdKey,
                               g_strdup(track.id.c_str()), g_free);
        gtk_widget_set_tooltip_text(row, "Play here");
        gtk_list_box_append(GTK_LIST_BOX(library_box_.get()), row);
    }
}

void RemotePlayerPage::update_device_strip() {
    if (!device_label_) return;
    IPlayerService* player = player_service();
    std::string text =
        "No paired device — pair your phone via KDE Connect";
    std::string device_id;
    bool reachable = false;
    if (player != nullptr) {
        for (const KdeDeviceInfo& device : player->get_kde_devices()) {
            if (!device.paired) continue;
            device_id = device.id;
            reachable = device.reachable;
            text = device.name.empty() ? "Paired device" : device.name;
            text += reachable ? " • connected" : " • paired, unreachable";
            if (!device.now_title.empty()) {
                text += device.now_is_playing ? " • Now playing: "
                                              : " • Paused: ";
                text += device.now_title;
                if (!device.now_artist.empty()) {
                    text += " — ";
                    text += device.now_artist;
                }
            }
            break;
        }
    }
    const std::string signature = text + "|" + device_id;
    if (signature == device_signature_) return;
    device_signature_ = signature;
    device_reachable_ = reachable;
    gtk_label_set_text(GTK_LABEL(device_label_), text.c_str());
    GtkWidget* buttons[2] = {device_ping_button_, device_ring_button_};
    for (GtkWidget* button : buttons) {
        if (button == nullptr) continue;
        g_object_set_data_full(G_OBJECT(button), kDeviceIdKey,
                               g_strdup(device_id.c_str()), g_free);
        gtk_widget_set_sensitive(button, reachable && !device_id.empty());
    }
}

std::string RemotePlayerPage::request_remote_artwork(const std::string& url) {
    if (url.empty()) return "";
    gchar* checksum =
        g_compute_checksum_for_string(G_CHECKSUM_MD5, url.c_str(), -1);
    const std::string dir = std::string(g_get_user_cache_dir()) +
                            "/lollypop-cpp/mobile-art";
    g_mkdir_with_parents(dir.c_str(), 0700);
    const std::string path =
        dir + "/" + (checksum != nullptr ? checksum : "art") + ".art";
    g_free(checksum);
    if (g_file_test(path.c_str(), G_FILE_TEST_EXISTS)) return path;
    if (pending_art_url_ == url) return "";
    pending_art_url_ = url;

    auto* data = new ArtDownloadData();
    data->alive = alive_;
    data->url = url;
    data->path = path;
    data->page = this;
    GFile* source = g_file_new_for_uri(url.c_str());
    GFile* dest = g_file_new_for_path(path.c_str());
    g_file_copy_async(source, dest, G_FILE_COPY_OVERWRITE, G_PRIORITY_DEFAULT,
                      nullptr, nullptr, nullptr,
                      &RemotePlayerPage::on_art_download_done, data);
    g_object_unref(source);
    g_object_unref(dest);
    return "";
}

void RemotePlayerPage::on_art_download_finished(const std::string& url,
                                                const std::string& path,
                                                bool ok) {
    if (pending_art_url_ == url) pending_art_url_.clear();
    if (!ok || url != current_art_url_ || path == current_artwork_path_) {
        return;
    }
    current_artwork_path_ = path;
    artwork_view_->set_artwork_path(current_artwork_path_);
    if (main_window_ && main_window_->get_middle_library()) {
        main_window_->get_middle_library()->update_palette_for_active_page();
    }
}

/*static*/ void RemotePlayerPage::on_art_download_done(
    GObject* source, GAsyncResult* result, gpointer user_data) {
    auto* data = static_cast<ArtDownloadData*>(user_data);
    GError* error = nullptr;
    const bool ok =
        g_file_copy_finish(G_FILE(source), result, &error) != FALSE;
    if (error != nullptr) g_error_free(error);
    if (data->alive && *data->alive && data->page != nullptr) {
        data->page->on_art_download_finished(data->url, data->path, ok);
    }
    delete data;
}

} // namespace lollypop
