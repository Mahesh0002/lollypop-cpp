# PiP Mini-Player Implementation Plan — Apple Music Parity (2026-11-27)

## 1. Goal

A floating Apple Music-style mini-player that:

- is a 500×500 borderless top-level window so it can be dragged between windows
  and workspaces (GTK/GDK delegates the move to the compositor);
- uses a 2px themed border, 480×480 rounded artwork, centered title/album/artist
  metadata, a three-line synced-lyrics view and one replaceable section surface;
- places 16×16 fullscreen and close buttons at the top-right with no inter-button
  gap and 2px outer margins;
- puts queue, rewind, play/pause, fast-forward and lyrics controls in one
  homogeneous, zero-spacing row below the progress bar, each explicitly 100×40;
- reuses the fullscreen close control, shared media-control factories, the
  right-panel `SyncedLyricsView`, compact queue CSS tokens, and the global
  CSS/accent tokens;
- keeps one playback engine and one CSS provider.

Unrelated backend changes already in the working tree remain out of scope.

## 2. Implementation

### Shared building blocks

- `frontend/include/util/media_controls.hpp` /
  `frontend/src/util/media_controls.cpp`: shared icon-button and toggle-button
  factories used by fullscreen and PiP.
- `FullscreenCloseButton` accepts tooltip/accessible-label overrides and an
  optional icon size; PiP uses it for the top-right 16×16 close control while
  fullscreen keeps its normal 18px icon.
- `PipSectionHost` is the single lower-section container. Each control passes
  the chosen component into `load()`; the host swaps its one visible child.
- `PipQueueSection` is a dedicated compact queue component. It uses the shared
  queue CSS tokens and shows up to three rows starting with the current track
  through `queue_preview()` driven by `get_queue_index()`. It does not reuse
  the 53px fullscreen `TrackRow`; instead, three 40px rows with 32px left-side
  artwork and separators fill the shared 120px section.
- `SyncedLyricsView` gained a compact mode: no `LYRICS` heading, external
  scrollbar policy, and a fixed 72px (3 × 24px) viewport centered in the 120px
  section. It retains the right-panel anchored scrolling, karaoke fill and
  seek-on-click behavior.
- `MainWindow::get_library_service()` returns the backend controller as
  `ILibraryService`, so PiP queue rows resolve real titles/artists instead of
  falling back to raw IDs.

### Window and layout

`PiPWindow` is a borderless `GtkWindow`, transient for `MainWindow`, with a
`GdkDrag` gesture calling `gdk_toplevel_begin_move()`. The root `GtkOverlay`
provides the 2px CSS border and lets the top-right controls float above the
480×480 artwork. Artwork starts 50px below the window top, directly under the
floating controls, and is horizontally centered with 10px side gaps. The
standard vertical content
gap is 5px, with a 10px metadata-to-section gap for visual separation. The
vertical content flow is: artwork → metadata → `PipSectionHost` (loaded with
either three compact lyric lines or three compact queue rows) → progress → five
homogeneous, zero-spacing 100×40 transport buttons filling the PiP width.

Queue and lyrics buttons keep their checked state mutually exclusive. Each
click passes that component to the host; clicking an already checked button
keeps the same component loaded. The compact lyrics component is loaded by
default.

### State and lifecycle

- `PiPWindow::sync_from_backend()` runs from both `set_backend()` and
  `present()` so a hidden window reopens in sync.
- Track, position, playing state, queue changes and synced lyrics are observed
  through multicast `IPlayerService` / `ILyricsService` callbacks. All callbacks
  capture `alive_` and become no-ops after destruction.
- Window-scoped `pip.*` actions and shortcuts cover play/pause, seek ±5s,
  close, main window, queue add and fullscreen.
- `Application::is_pip_visible()` drives the bottom-bar toggle. PiP is destroyed
  before `MainWindow` because its queue surface borrows the main window and
  library service.

### Theme/CSS

`resources/style.css` section 12 defines the `--fs-*` aliases inside
`.pip-window`, a 2px inset border line that does not consume the 500px content
width, 12px outer radius, 500×500 minimum size, 16×16 top controls, compact
lyric rows, three-row queue overrides, fixed 100×40 transport buttons and
`:focus-visible` / `:checked` states. GTK CSS has no `max-width`/`max-height`, so
exact control sizes come from `gtk_widget_set_size_request()`. The window-level
`:focus-within` accent border and ring were removed so focusing a control does
not draw a blue border around PiP. No `backdrop-filter` is used; all colors come
from existing tokens.

## 3. Verification

1. `cmake --build build-asan --target lollypop-cpp -j4`
2. `ctest --test-dir build-asan --output-on-failure`
3. `cmake --build build-release --target lollypop-cpp -j4`
4. `scripts/check_pip_contract.sh` verifies headless wiring: actions, top-level
   drag, 500×500/480×480/16×16/100×40/3-row constants, shared controls, compact
   lyrics contract, one replaceable section host, removed focus border, CSS tokens,
   and album-scrim playback callback dispatch.
5. Manual smoke (desktop session required): open PiP from the bottom bar,
   verify artwork/metadata/lyrics/queue/progress, toggle queue ↔ lyrics, drag
   across windows/workspaces, use fullscreen and close, check Space/←/→/Escape
   and light/dark/accent changes.

## 4. Constraints

- The mini-player must remain a top-level surface; an in-window overlay cannot
  leave its parent.
- Wayland compositors own final placement and always-on-top policy; no
  compositor-specific rule is assumed.
- No second playback engine, no second CSS provider, no edits to user config.
- Existing uncommitted backend work is untouched.

## 5. Acceptance criteria

- [x] PiP opens with the current track, album, artwork, lyrics and queue.
- [x] Every visible PiP control and shortcut is bound and works.
- [x] Bottom-bar toggle always reflects real PiP visibility.
- [x] Fullscreen and PiP share button factories, close control and queue rows.
- [x] PiP can be dragged between windows/workspaces via compositor-driven move.
- [x] Light/dark/accent configuration applies to PiP automatically.
- [x] Build and headless checks pass after the 500×500 redesign and final
  control/layout refinements.
- [x] Album scrim play buttons start the clicked album, and toggle playback only
  when that album is already loaded.
