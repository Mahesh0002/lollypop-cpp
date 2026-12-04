/**
 * Lollypop C++ - Fullscreen Lyrics Panel Implementation
 */

#include "panels/fullscreen_lyrics_panel.hpp"

#include "lyrics/LyricTypes.hpp"
#include "services/ILyricsService.hpp"
#include "ui/components/SyncedLyricsView.hpp"

#include <gtk/gtk.h>

namespace lollypop {
namespace {

constexpr guint kLyricsAnimMs = 340;

} // namespace

FullscreenLyricsPanel::FullscreenLyricsPanel(ILyricsService* lyrics_service)
    : lyrics_service_(lyrics_service),
      revealer_(gtk_revealer_new()),
      frame_(gtk_frame_new(nullptr)) {
    lyrics_view_ = std::make_unique<SyncedLyricsView>(
        [this](int position_ms) {
            if (seek_callback_) seek_callback_(position_ms);
        },
        true);

    gtk_widget_add_css_class(frame_, "fullscreen-lyrics-frame");
    gtk_widget_set_hexpand(frame_, TRUE);
    gtk_widget_set_vexpand(frame_, TRUE);
    gtk_widget_set_size_request(frame_, 480, -1);
    gtk_widget_set_visible(frame_, TRUE);
    gtk_widget_set_focusable(frame_, TRUE);
    last_width_ = 480;
    gtk_frame_set_child(GTK_FRAME(frame_), lyrics_view_->get_widget());

    gtk_widget_add_css_class(revealer_, "fullscreen-lyrics");
    gtk_revealer_set_transition_type(
        GTK_REVEALER(revealer_), GTK_REVEALER_TRANSITION_TYPE_SLIDE_LEFT);
    gtk_revealer_set_transition_duration(
        GTK_REVEALER(revealer_), kLyricsAnimMs);
    gtk_revealer_set_reveal_child(GTK_REVEALER(revealer_), FALSE);
    gtk_widget_set_hexpand(revealer_, FALSE);
    gtk_widget_set_vexpand(revealer_, TRUE);
    gtk_widget_set_halign(revealer_, GTK_ALIGN_END);
    gtk_widget_set_valign(revealer_, GTK_ALIGN_FILL);
    gtk_widget_set_visible(revealer_, TRUE);
    gtk_revealer_set_child(GTK_REVEALER(revealer_), frame_);
}

FullscreenLyricsPanel::~FullscreenLyricsPanel() {
    *alive_ = false;
}

void FullscreenLyricsPanel::set_accent(const GdkRGBA& accent) {
    if (lyrics_view_) lyrics_view_->set_accent(accent);
}

void FullscreenLyricsPanel::set_visible(bool visible) {
    if (revealer_) {
        gtk_revealer_set_reveal_child(GTK_REVEALER(revealer_), visible);
    }
}

void FullscreenLyricsPanel::focus_panel() {
    if (frame_) gtk_widget_grab_focus(frame_);
}

void FullscreenLyricsPanel::set_width(int width) {
    if (!frame_ || width <= 0 || width == last_width_) return;
    last_width_ = width;
    gtk_widget_set_size_request(frame_, width, -1);
}

void FullscreenLyricsPanel::set_right_margin(int margin) {
    if (!revealer_ || margin < 0 || margin == last_right_margin_) return;
    last_right_margin_ = margin;
    gtk_widget_set_margin_end(revealer_, margin);
}

void FullscreenLyricsPanel::request_lyrics_for_track(
    const std::string& track_id) {
    current_track_id_ = track_id;
    if (lyrics_view_) {
        lyrics_view_->set_message(track_id.empty()
            ? "No lyrics available."
            : "Loading lyrics…");
    }
    if (!lyrics_service_ || track_id.empty()) return;

    std::shared_ptr<bool> alive = alive_;
    lyrics_service_->request_synced_lyrics(
        track_id,
        [this, alive, track_id](const std::string& id,
                                const std::string& lrc_text) {
            if (!*alive || id != current_track_id_) return;
            if (!lyrics_view_) return;

            if (lrc_text.empty()) {
                lyrics_view_->set_message("No synced lyrics available for this track.");
                return;
            }
            if (lrc_text.find('[') != std::string::npos &&
                lrc_text.find(']') != std::string::npos) {
                SyncedLyrics parsed = LrcParser::parse(lrc_text);
                if (parsed.valid()) {
                    lyrics_view_->set_lyrics(parsed);
                    return;
                }
            }
            lyrics_view_->set_message(lrc_text);
        });
}

void FullscreenLyricsPanel::set_position(int position_ms, int duration_ms) {
    if (lyrics_view_) lyrics_view_->set_position(position_ms, duration_ms);
}

} // namespace lollypop
