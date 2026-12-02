#!/usr/bin/env bash
# Headless contract checks for the Apple Music-style PiP mini-player.
# These checks guard the wiring that cannot be exercised without a display:
# actions, lifecycle state, layout tokens, shared controls and CSS contracts.

set -euo pipefail

ROOT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
PIP_CPP="$ROOT_DIR/frontend/src/panels/pip_window.cpp"
PIP_HPP="$ROOT_DIR/frontend/include/panels/pip_window.hpp"
APP_HPP="$ROOT_DIR/include/application.hpp"
APP_CPP="$ROOT_DIR/frontend/src/application.cpp"
MAIN_CPP="$ROOT_DIR/frontend/src/main_window.cpp"
BOTTOM_CPP="$ROOT_DIR/frontend/src/panels/bottom_playback.cpp"
LYRICS_HPP="$ROOT_DIR/include/ui/components/SyncedLyricsView.hpp"
LYRICS_CPP="$ROOT_DIR/src/ui/components/SyncedLyricsView.cpp"
QUEUE_CPP="$ROOT_DIR/frontend/src/panels/fullscreen_queue_panel.cpp"
PIP_QUEUE_CPP="$ROOT_DIR/frontend/src/panels/pip_queue_section.cpp"
PIP_QUEUE_HPP="$ROOT_DIR/frontend/include/panels/pip_queue_section.hpp"
PIP_HOST_CPP="$ROOT_DIR/frontend/src/panels/pip_section_host.cpp"
PIP_METRICS_HPP="$ROOT_DIR/frontend/include/panels/pip_section_metrics.hpp"
FRONTEND_CMAKE="$ROOT_DIR/frontend/CMakeLists.txt"
STYLE="$ROOT_DIR/resources/style.css"
TILE_CPP="$ROOT_DIR/frontend/src/ui/components/AppleAlbumTile.cpp"
HOME_CPP="$ROOT_DIR/frontend/src/ui/components/HomePage.cpp"
HOME_HPP="$ROOT_DIR/include/ui/components/HomePage.hpp"
ALBUMS_CPP="$ROOT_DIR/frontend/src/ui/pages/AlbumsPage.cpp"
ALBUMS_HPP="$ROOT_DIR/include/ui/pages/AlbumsPage.hpp"

fail() {
    printf 'pip-contract: FAIL: %s\n' "$*" >&2
    exit 1
}

assert_contains() {
    local file="$1"
    shift
    local needle
    for needle in "$@"; do
        grep -Fq -- "$needle" "$file" ||
            fail "missing in ${file#"$ROOT_DIR"/}: $needle"
    done
}

assert_absent() {
    local file="$1"
    shift
    local needle
    for needle in "$@"; do
        if grep -Fq -- "$needle" "$file"; then
            fail "unexpected in ${file#"$ROOT_DIR"/}: $needle"
        fi
    done
}

assert_text_contains() {
    local text="$1"
    shift
    local needle
    for needle in "$@"; do
        printf '%s\n' "$text" | grep -Fq -- "$needle" ||
            fail "missing in PiP CSS: $needle"
    done
}

# --- Actions and shortcuts -------------------------------------------------
assert_contains "$PIP_CPP" \
    'g_simple_action_group_new()' \
    'gtk_widget_insert_action_group(window_.get(), "pip"' \
    'g_action_map_add_action_entries' \
    '{"play-pause"' \
    '{"seek-backward"' \
    '{"seek-forward"' \
    '{"close"' \
    '{"show-main-window"' \
    '{"add-to-queue"' \
    '{"show-fullscreen"'

# --- Borderless, movable mini-player --------------------------------------
assert_contains "$PIP_CPP" \
    'gtk_window_new()' \
    'gtk_window_set_decorated(GTK_WINDOW(window_.get()), FALSE)' \
    'gtk_window_set_transient_for' \
    'gtk_window_present(GTK_WINDOW(window_.get()))' \
    'gdk_toplevel_begin_move' \
    'gtk_overlay_new()' \
    'gtk_window_set_child(GTK_WINDOW(window_.get()), root_box_.get())'
assert_absent "$PIP_CPP" \
    'gtk_widget_set_margin_top(root_box_.get(), 12)' \
    'gtk_widget_set_margin_bottom(artwork_box, 4)' \
    'kSectionToProgressGap' \
    'pip_margin_end_' \
    'pip_margin_bottom_'

# --- 500x500 layout -------------------------------------------------------
assert_contains "$PIP_CPP" \
    'constexpr int kWindowWidth = 500' \
    'constexpr int kWindowHeight = 500' \
    'constexpr int kArtworkSize = 480' \
    'constexpr int kArtworkTopGap = 50' \
    'constexpr int kRowGap = 5' \
    'constexpr int kMetadataToSectionGap = 10' \
    'constexpr size_t kVisibleQueueRows = 2' \
    'constexpr int kTopControlSize = 16' \
    'constexpr int kTopControlGap = 0' \
    'constexpr int kTopControlMargin = 2' \
    'constexpr int kTransportButtonWidth = 100' \
    'constexpr int kTransportButtonHeight = 40' \
    'gtk_widget_set_size_request(root_box_.get(), kWindowWidth, kWindowHeight)' \
    'gtk_box_new(GTK_ORIENTATION_VERTICAL, kRowGap)' \
    'artwork_view_->set_preferred_size(kArtworkSize, kArtworkSize)' \
    'artwork_view_->set_corner_radius(16.0)' \
    'gtk_widget_set_margin_top(artwork_box, kArtworkTopGap)' \
    'gtk_widget_set_margin_bottom(info_box_.get(), kMetadataToSectionGap)' \
    'std::vector<std::string> queue_preview(' \
    'size_t current_index' \
    '? current_index : 0' \
    'backend_->get_queue_index()' \
    'gtk_box_new(GTK_ORIENTATION_HORIZONTAL, kTopControlGap)' \
    'gtk_widget_set_margin_top(top_controls, kTopControlMargin)' \
    'gtk_widget_set_margin_bottom(top_controls, kTopControlMargin)' \
    'gtk_widget_set_margin_start(top_controls, kTopControlMargin)' \
    'gtk_widget_set_margin_end(top_controls, kTopControlMargin)' \
    'gtk_widget_set_size_request(fullscreen_button_.get(),' \
    'gtk_widget_set_size_request(close_button_->get_widget(),' \
    '"Close mini player", "Close mini player", kTopControlSize)' \
    'transport_box_.reset(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0))' \
    'gtk_box_set_homogeneous(GTK_BOX(transport_box_.get()), TRUE)' \
    'gtk_widget_set_hexpand(button, TRUE)' \
    'gtk_widget_set_size_request(button, kTransportButtonWidth,'

# --- Lifecycle and state --------------------------------------------------
assert_contains "$PIP_CPP" \
    'void PiPWindow::sync_from_backend()' \
    'if (!*alive || id != track_id) return;' \
    'backend->add_queue_changed_callback' \
    'void PiPWindow::sync_queue()'
sync_calls="$(grep -Fc 'sync_from_backend();' "$PIP_CPP" || true)"
[ "$sync_calls" -ge 2 ] ||
    fail "sync_from_backend() must run from set_backend() and present()"

# --- Visibility toggle ----------------------------------------------------
assert_contains "$APP_HPP" 'bool is_pip_visible() const;'
assert_contains "$APP_CPP" \
    'bool Application::is_pip_visible() const' \
    'return pip_window_ && pip_window_->is_visible();'
assert_contains "$BOTTOM_CPP" 'app->is_pip_visible()'
assert_absent "$BOTTOM_CPP" 'static bool pip_visible'

# --- Shared fullscreen / media controls ----------------------------------
assert_contains "$PIP_HPP" 'std::unique_ptr<FullscreenCloseButton> close_button_;'
assert_contains "$PIP_CPP" \
    'std::make_unique<FullscreenCloseButton>' \
    'media_controls::create_icon_button' \
    'media_controls::create_icon_toggle_button'
assert_absent "$PIP_CPP" \
    'FullscreenQueuePanel' \
    'gtk_stack_new' \
    'gtk_stack_add_named'
assert_contains "$QUEUE_CPP" \
    'right-panel-queue-row' \
    '.stack_title_artist = true'
assert_contains "$MAIN_CPP" \
    'dynamic_cast<ILibraryService*>(backend)' \
    'return service;'

# --- One replaceable section and three-line compact view -------------------
assert_contains "$PIP_HPP" \
    'std::unique_ptr<PipSectionHost> section_host_;' \
    'std::unique_ptr<PipQueueSection> queue_section_;'
assert_contains "$PIP_CPP" \
    '#include "panels/pip_queue_section.hpp"' \
    '#include "panels/pip_section_host.hpp"' \
    'std::make_unique<PipSectionHost>()' \
    'section_host_->load(section)' \
    'std::make_unique<PipQueueSection>' \
    'queue_section_->set_track_ids(' \
    'queue_section_->set_activate_callback(' \
    'std::make_unique<SyncedLyricsView>' \
    'false,  // compact PiP edition' \
    'true);  // compact: no heading, exactly three lines'
assert_contains "$PIP_CPP" \
    'void PiPWindow::on_queue_toggled(GtkToggleButton*, gpointer user_data)' \
    'void PiPWindow::on_lyrics_toggled(GtkToggleButton*, gpointer user_data)' \
    'self->set_active_section(true);' \
    'self->set_active_section(false);'
assert_contains "$LYRICS_HPP" 'bool compact = false'
assert_contains "$LYRICS_CPP" \
    'kCompactViewportHeight = 3 * kCompactLineHeight' \
    'kScrollTimeConstant = 0.08' \
    'if (!compact_)' \
    'GTK_POLICY_EXTERNAL'

# --- Fixed section with two large artwork queue rows ----------------------
assert_contains "$PIP_METRICS_HPP" \
    'kPipSectionHeight = 120' \
    'kPipQueueRowHeight = 60' \
    'kPipQueueArtworkSize = 48'
assert_contains "$FRONTEND_CMAKE" 'include/panels/pip_section_metrics.hpp'
assert_contains "$PIP_HOST_CPP" \
    '#include "panels/pip_section_metrics.hpp"' \
    'kPipSectionHeight'
assert_contains "$PIP_QUEUE_CPP" \
    '#include "panels/pip_section_metrics.hpp"' \
    'constexpr size_t kMaxQueueRows = 2' \
    'std::make_unique<ArtworkView>()' \
    'set_preferred_size(kPipQueueArtworkSize' \
    'set_artwork_path(artwork_path)' \
    'get_artwork_path_for_track(track_id)' \
    'kPipSectionHeight' \
    'kPipQueueRowHeight'
assert_contains "$PIP_QUEUE_HPP" \
    'std::vector<std::unique_ptr<ArtworkView>> row_artwork_views_;'
assert_contains "$PIP_CPP" \
    'gtk_widget_set_valign(lyrics_view_->get_widget(), GTK_ALIGN_CENTER)' \
    'gtk_widget_set_vexpand(lyrics_view_->get_widget(), TRUE)'

# --- Theme reuse ----------------------------------------------------------
pip_css="$(awk '
    /^\.pip-window \{/ { in_pip = 1 }
    /13\. Translucent Material Variants/ && in_pip { exit }
    in_pip { print }
' "$STYLE")"
[ -n "$pip_css" ] || fail "could not extract the .pip-window CSS section"

assert_text_contains "$pip_css" \
    '--fs-bg:' \
    '--fs-text:' \
    '--fs-secondary:' \
    '--fs-line:' \
    '--fs-hover:' \
    '--fs-active:' \
    'border: none;' \
    'box-shadow: inset 0 0 0 2px var(--fs-line), 0 24px 64px var(--shadow-40);' \
    'border-radius: 12px;' \
    'min-width: 500px;' \
    'min-height: 500px;' \
    '.pip-window .fullscreen-close-button' \
    'background-color: var(--fs-bg);' \
    '.pip-window .synced-lyrics-view.compact' \
    'margin-top: 24px;' \
    'margin-bottom: 24px;' \
    'min-height: 72px;' \
    'min-height: 120px;' \
    '--pip-section-inline-gap: 50px;' \
    'padding: 1px var(--pip-section-inline-gap);' \
    'padding: 0 var(--pip-section-inline-gap);' \
    '.pip-queue-row:not(:last-child)' \
    'background-position: center bottom;' \
    'min-height: 60px;' \
    'min-width: 48px;' \
    'min-height: 48px;' \
    'font-size: var(--font-body);' \
    'font-size: var(--font-subhead);' \
    'min-width: 16px;' \
    'min-height: 16px;' \
    'min-width: 100px;' \
    'min-height: 40px;' \
    '.pip-control-button,' \
    '.pip-play-pause {'

play_rule="$(awk '
    index($0, ".pip-play-pause {") == 1 { in_rule = 1 }
    in_rule && $0 == "}" { print; exit }
    in_rule { print }
' "$STYLE")"
printf '%s\n' "$play_rule" | grep -Fq -- 'min-height: 40px;' ||
    fail "all PiP transport buttons must share the same 40px height"

# GTK CSS does not implement max-width/max-height; widget size requests enforce
# exact control sizes instead.
assert_absent "$STYLE" \
    'max-width: 16px;' \
    'max-height: 16px;' \
    'max-height: 72px;' \
    'max-width: 100px;' \
    'max-height: 40px;'

assert_contains "$STYLE" \
    'transition: color var(--motion-fast) var(--ease-out);'
assert_absent "$STYLE" '.pip-close-button'
assert_absent "$STYLE" '.pip-window:focus-within'
assert_absent "$STYLE" '.pip-volume-scale {'
if grep -Eq -- '^\.linked >' "$STYLE"; then
    fail "generic .linked rounding rules must be scoped to .pip-footer"
fi
if grep -Eiq -- 'backdrop-filter[[:space:]]*:' "$STYLE"; then
    fail "GTK CSS does not support backdrop-filter"
fi

# --- Album scrim playback wiring -----------------------------------------
# The scrim play button must dispatch to the album-scoped toggle callback;
# plain play callbacks would only toggle global playback. Each page must
# start the clicked album when its tracks are not already loaded.
assert_contains "$TILE_CPP" \
    'if (self->play_toggle_cb_)' \
    'self->play_toggle_cb_(self->album_);' \
    'else if (self->play_cb_)' \
    'self->play_cb_(self->album_);'
assert_contains "$HOME_HPP" 'void on_album_play_toggled(const Album& album);'
assert_contains "$ALBUMS_HPP" 'void on_album_play_toggled(const Album& album);'
assert_contains "$HOME_CPP" \
    'tile->set_play_toggle_callback(' \
    'on_album_play_toggled(a)' \
    'void HomePage::on_album_play_toggled(const Album& album)' \
    'album.track_ids.empty()' \
    'player->get_current_track()' \
    'album.track_ids.end(), current.id' \
    'player->toggle_play_pause();' \
    'on_album_played(album);' \
    'player->play_tracks(album.track_ids, 0);'
assert_contains "$ALBUMS_CPP" \
    'tile->set_play_toggle_callback(' \
    'on_album_play_toggled(a)' \
    'void AlbumsPage::on_album_play_toggled(const Album& album)' \
    'album.track_ids.empty()' \
    'player->get_current_track()' \
    'album.track_ids.end(), current.id' \
    'player->toggle_play_pause();' \
    'on_album_played(album);' \
    'player->play_tracks(album.track_ids, 0);'

printf 'pip-contract: OK\n'
