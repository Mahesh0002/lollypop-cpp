> **Status (2026-12-19):** planning/architecture document - verify against
> current code before treating as ground truth. (B164)

# Lollypop C++ — Mobile Port Plan

> **Goal**: Adapt the existing GTK4/libadwaita desktop music player to run on mobile Linux (PostmarketOS, Mobian, Ubuntu Touch, etc.) with a responsive, touch-first UI that shares the same C++ backend.

---

## 1. Executive Summary

| Aspect | Desktop (Current) | Mobile (Target) |
|--------|-------------------|-----------------|
| **Layout** | 4-panel fixed grid (200 + 1700 + 500 + 76px) | Single-column stack with adaptive navigation |
| **Navigation** | Persistent sidebar + header bar | `AdwNavigationView` + bottom bar / flap |
| **Input** | Mouse/keyboard, hover states | Touch (48dp targets), swipe gestures, long-press |
| **Window** | `AdwApplicationWindow` (resizable) | `AdwApplicationWindow` + `AdwWindow` mobile hints |
| **CSS** | Fixed pixel widths, hover animations | Fluid rem/em, `@media (pointer: coarse)`, no hover-only UI |
| **Backend** | Unchanged (C++20, GStreamer, SQLite) | **Shared** — zero logic changes |

**Estimated effort**: 6–8 weeks for a polished MVP on Linux mobile; additional 2–3 weeks per non-Linux target (Android via GTK4 port, iOS via custom backend bridge).

---

## 2. Architecture Strategy

### 2.1 Core Principle: Backend Reuse
The backend (`BackendController`, `AudioEngine`, `LibraryScanner`, etc.) is **pure C++20 with no GTK dependencies**. It compiles unchanged for mobile. Only the frontend layer needs rewriting.

### 2.2 Frontend Split
```
frontend/
├── desktop/          # Current code (MainWindow, panels, pages)
├── mobile/           # New mobile-first implementation
│   ├── MobileWindow.cpp/hpp
│   ├── MobileNavigation.cpp/hpp
│   ├── pages/        # Mobile-optimized page widgets
│   ├── components/   # Touch-friendly components
│   └── css/          # Mobile-specific stylesheet
├── shared/           # Extracted reusable code
│   ├── ArtworkView.cpp/hpp
│   ├── ProgressWave.cpp/hpp
│   ├── TrackRow.cpp/hpp
│   ├── SyncedLyricsView.cpp/hpp
│   ├── VolumeDial.cpp/hpp
│   └── ThemeManager.cpp/hpp
└── application.cpp   # Creates DesktopWindow OR MobileWindow
```

### 2.3 Build Configuration
```cmake
# In frontend/CMakeLists.txt
option(BUILD_MOBILE "Build mobile frontend" ON)
if(BUILD_MOBILE)
    add_subdirectory(mobile)
    # Mobile target links shared + mobile sources
endif()
```

---

## 3. Mobile UI Architecture

### 3.1 Navigation Model: `AdwNavigationView`

```
┌─────────────────────────────────────┐
│ AdwApplicationWindow                │
│  ┌───────────────────────────────┐  │
│  │ AdwHeaderBar (title + actions)│  │
│  └───────────────────────────────┘  │
│  ┌───────────────────────────────┐  │
│  │ AdwNavigationView             │  │
│  │  ┌─────────────────────────┐  │  │
│  │  │ AdwNavigationPage: Home │  │  │
│  │  │   (Albums/Artists grid) │  │  │
│  │  └─────────────────────────┘  │  │
│  │  ┌─────────────────────────┐  │  │
│  │  │ AdwNavigationPage: Album│  │  │
│  │  │   Detail (push)         │  │  │
│  │  └─────────────────────────┘  │  │
│  └───────────────────────────────┘  │
│  ┌───────────────────────────────┐  │
│  │ BottomPlayback (persistent)   │  │
│  └───────────────────────────────┘  │
└─────────────────────────────────────┘
```

**Key classes**:
- `MobileWindow` — owns `AdwNavigationView`, `BottomPlayback`, header bar
- `MobileNavigation` — manages page stack, back gestures, deep links
- `PageFactory` — lazy-constructs pages (like `MiddleLibrary::ensure_page`)

### 3.2 Page Mapping (Desktop → Mobile)

| Desktop Panel/Page | Mobile Equivalent | Navigation Pattern |
|--------------------|-------------------|-------------------|
| Left Sidebar (Library, Playlists, Smart) | **Home Page** (root) + **Library Drawer** (flap) | `AdwFlap` or bottom sheet |
| Middle Library → Home | `HomePage` (root page) | Root of nav stack |
| Middle Library → Albums | `AlbumsPage` (push) | Push on tap |
| Middle Library → Artists | `ArtistsPage` (push) | Push on tap |
| Middle Library → Songs | `SongsPage` (push) | Push on tap |
| Middle Library → Playlists | `PlaylistsPage` (push) | Push on tap |
| Album Detail | `AlbumDetailPage` (push) | Push from Albums/Artist |
| Artist Detail | `ArtistDetailPage` (push) | Push from Artists/Album |
| Right Now Playing | **Fullscreen Player** (modal) | `AdwNavigationPage` + `present()` |
| Bottom Playback | **Persistent Bottom Bar** | Always visible, never pushes |
| Fullscreen Player | `FullscreenPlayerPage` (modal) | `push()` + `set_modal(true)` |
| PiP Window | **Not needed** (use bottom bar + notification) | System media controls |

### 3.3 Persistent Playback Bar

The bottom playback bar **stays fixed** below the `AdwNavigationView` (not inside pages). This matches Apple Music / Spotify mobile UX.

```cpp
// MobileWindow layout
GtkWidget* main_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
gtk_box_append(main_box, toolbar_view);      // HeaderBar + NavigationView
gtk_box_append(main_box, bottom_playback);   // Fixed, never covered
```

---

## 4. Responsive CSS Strategy

### 4.1 Breakpoints (GTK4 `@media` queries)

```css
/* resources/mobile.css */

/* Base = mobile-first (≤ 599px) */
:root {
    --panel-gap: 12px;
    --touch-target: 48px;
    --artwork-size-home: 160px;
    --artwork-size-detail: 280px;
    --font-scale: 1.0;
}

/* Tablet / small desktop (≥ 600px) */
@media (min-width: 600px) {
    :root {
        --artwork-size-home: 180px;
        --artwork-size-detail: 320px;
    }
}

/* Desktop (≥ 900px) — optionally reuse desktop layout */
@media (min-width: 900px) {
    :root {
        --font-scale: 0.9;
    }
}

/* Pointer type: coarse = touch, fine = mouse */
@media (pointer: coarse) {
    button, .track-row, .album-card {
        min-height: var(--touch-target);
        min-width: var(--touch-target);
    }
    /* Hide hover-only UI */
    .hover-only { display: none; }
}

@media (pointer: fine) {
    .touch-only { display: none; }
    /* Restore hover animations */
    .album-card:hover { transform: scale(1.02); }
}
```

### 4.2 Design Token Adjustments

| Token | Desktop | Mobile | Rationale |
|-------|---------|--------|-----------|
| `--font-scale` | 1.0 | 1.0 (base), 0.9 (tablet) | Mobile needs readable defaults |
| `--radius-control` | 8px | 12px | Larger touch targets |
| `--motion-base` | 160ms | 120ms | Snappier feel on touch |
| `--artwork-shadow` | 0 16px 48px | 0 8px 24px | Less heavy on small screens |
| `--panel-gap` | 24px | 12px | Denser layout |

### 4.3 Loading CSS in MobileWindow

```cpp
// MobileWindow.cpp
void MobileWindow::setup_css() {
    auto provider = gtk_css_provider_new();
    // Load base style.css first (design tokens)
    gtk_css_provider_load_from_resource(provider, "/com/mahesh/lollypop/style.css");
    // Then overlay mobile.css (overrides)
    gtk_css_provider_load_from_resource(provider, "/com/mahesh/lollypop/mobile.css");
    gtk_style_context_add_provider_for_display(
        gtk_widget_get_display(window_),
        GTK_STYLE_PROVIDER(provider),
        GTK_STYLE_PROVIDER_PRIORITY_APPLICATION
    );
    g_object_unref(provider);
}
```

---

## 5. Component Adaptation Guide

### 5.1 Shared Components (Zero/Minimal Changes)

| Component | Mobile Adaptation |
|-----------|-------------------|
| `ArtworkView` | Works unchanged; async loading, caching same |
| `ProgressWave` | Works unchanged; Cairo drawing scales with widget |
| `SyncedLyricsView` | Works unchanged; font sizes use `--font-*` tokens |
| `VolumeDial` | Works unchanged; touch drag already supported |
| `ThemeManager` | Works unchanged; accent/color extraction same |
| `LrcParser` | Pure C++, no UI |

### 5.2 Components Needing Mobile Variants

| Desktop Component | Mobile Variant | Changes |
|-------------------|----------------|---------|
| `TrackRow` | `MobileTrackRow` | 48px height, larger tap areas, swipe actions (queue/like), no hover |
| `AlbumCard` / `AppleAlbumTile` | `MobileAlbumTile` | Square, 1:1, no hover scrim, tap → push detail |
| `ArtistItem` | `MobileArtistTile` | Circular artwork, name below, tap → push |
| `PlaylistItem` | `MobilePlaylistRow` | Full-width, swipe to delete/edit |
| `EmptyState` / `LoadingState` / `ErrorState` | Shared | Use `--font-*` tokens, center in scroller |
| `VolumeDial` | Shared | Already touch-friendly |

### 5.3 New Mobile-Only Components

| Component | Purpose |
|-----------|---------|
| `MobileHomePage` | Root page: hero + sections (Recently Added, Favorites, Playlists) |
| `MobileLibraryDrawer` | Slide-in from left (flap) or bottom sheet for Library/Playlists/Settings |
| `MobileSearchPage` | Full-screen search with recent queries, inline results |
| `MobileSettingsPage` | Stack-based settings (Account, Playback, Appearance, About) |
| `MobileQueueBottomSheet` | Drag-up sheet from bottom bar showing queue |
| `MobileLyricsBottomSheet` | Drag-up sheet for synced lyrics (alternative to fullscreen) |

---

## 6. Touch Interaction Patterns

### 6.1 Gesture Mapping

| Action | Desktop | Mobile |
|--------|---------|--------|
| Play track | Click | Tap |
| Add to queue | Right-click → "Add to queue" | Long-press track → bottom sheet menu |
| View album/artist | Click | Tap |
| Navigate back | Back button / Alt+← | Swipe from left edge (GTK4 built-in) |
| Open context menu | Right-click | Long-press (500ms) |
| Scroll list | Wheel / drag scrollbar | Finger drag (kinetic) |
| Seek | Drag progress bar | Drag progress wave |
| Volume | Hover volume button → drag | Tap volume button → drag slider / use hardware keys |
| Shuffle/Repeat | Click buttons | Tap buttons (toggle) |
| Fullscreen player | F11 / Menu | Tap artwork in bottom bar OR swipe up on bottom bar |

### 6.2 Implementation: Gesture Controllers

```cpp
// MobileTrackRow.cpp
void MobileTrackRow::setup_gestures() {
    // Long press → context menu
    auto long_press = gtk_gesture_long_press_new();
    g_signal_connect(long_press, "pressed", G_CALLBACK(on_long_press), this);
    gtk_widget_add_controller(row_widget_, GTK_EVENT_CONTROLLER(long_press));

    // Tap → play (handled by button press)
    // Swipe left/right → queue/like actions (optional)
    auto swipe = gtk_gesture_swipe_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(swipe), 0); // touch
    g_signal_connect(swipe, "swipe", G_CALLBACK(on_swipe), this);
    gtk_widget_add_controller(row_widget_, GTK_EVENT_CONTROLLER(swipe));
}
```

### 6.3 Context Menu (Popover)

```cpp
// MobileContextMenu.cpp
class MobileContextMenu {
public:
    static void show_for_track(GtkWidget* anchor, const Track& track, BackendController* backend) {
        auto popover = gtk_popover_new();
        gtk_popover_set_has_arrow(GTK_POPOVER(popover), TRUE);
        gtk_widget_set_parent(popover, anchor);
        
        auto box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
        gtk_widget_set_margin_top(box, 8);
        gtk_widget_set_margin_bottom(box, 8);
        gtk_widget_set_margin_start(box, 8);
        gtk_widget_set_margin_end(box, 8);
        
        auto add_action = [&](const char* label, const char* icon, auto callback) {
            auto btn = gtk_button_new();
            gtk_button_set_has_frame(GTK_BUTTON(btn), FALSE);
            auto hbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
            auto img = gtk_image_new_from_icon_name(icon);
            gtk_image_set_pixel_size(GTK_IMAGE(img), 20);
            auto lbl = gtk_label_new(label);
            gtk_label_set_xalign(GTK_LABEL(lbl), 0);
            gtk_box_append(hbox, img);
            gtk_box_append(hbox, lbl);
            gtk_button_set_child(GTK_BUTTON(btn), hbox);
            g_signal_connect(btn, "clicked", G_CALLBACK(+[](GtkButton*, gpointer data) {
                auto cb = static_cast<std::function<void()>*>(data);
                (*cb)();
                gtk_widget_hide(gtk_widget_get_ancestor(GTK_WIDGET(btn), GTK_TYPE_POPOVER));
            }), new std::function<void()>(callback));
            gtk_box_append(box, btn);
        };
        
        add_action("Play Next", "media-skip-forward-symbolic", [&] { backend->play_next(track.id); });
        add_action("Add to Queue", "queue-symbolic", [&] { backend->add_to_queue(track.id); });
        add_action(track.liked ? "Unlike" : "Like", track.liked ? "heart-symbolic" : "heart-broken-symbolic", 
                   [&] { backend->toggle_liked(track.id); });
        add_action("View Album", "media-optical-symbolic", [&] { navigate_to_album(track.album_id); });
        add_action("View Artist", "audio-x-generic-symbolic", [&] { navigate_to_artist(track.artist_id); });
        
        gtk_popover_set_child(GTK_POPOVER(popover), box);
        gtk_popover_present(GTK_POPOVER(popover));
    }
};
```

---

## 7. Mobile-Specific Features

### 7.1 System Integration

| Feature | Implementation |
|---------|----------------|
| **Media Session / Notification** | `MprisServer` already exports MPRIS; on mobile, also use `libadwaita`'s `AdwApplicationWindow` media controls integration or platform-specific (Phosh: `libphosh`, Android: `MediaSessionCompat`) |
| **Hardware Media Keys** | GTK4 handles `XF86AudioPlay` etc. via `GtkEventControllerKey`; works on Linux mobile |
| **Background Playback** | `AudioEngine` (GStreamer) runs in separate process/thread; ensure `GApplication` holds `can-background` |
| **Audio Focus** | Implement `GstAudioFocus` (Linux) or platform audio focus API |
| **Lock Screen Controls** | MPRIS covers this on Linux mobile (Phosh, KDE Plasma Mobile) |
| **Storage Access** | Use `GFile` + portal (`xdg-desktop-portal`) for scoped storage on sandboxed platforms |

### 7.2 Mobile Window Hints

```cpp
// MobileWindow::setup_window()
void MobileWindow::setup_window() {
    window_ = adw_application_window_new(GTK_APPLICATION(app_->get_gtk_application()));
    g_object_ref_sink(window_);
    
    // Mobile-specific hints
    gtk_window_set_default_size(GTK_WINDOW(window_), 360, 640); // Base mobile size
    gtk_window_set_resizable(GTK_WINDOW(window_), TRUE);
    
    // Request mobile UI mode from window manager (Phosh, etc.)
    // This enables auto-hiding header bar, gesture navigation
    g_object_set(window_, "prefers-dark", TRUE, nullptr); // or follow system
    
    // Set application ID for desktop file / app grid
    gtk_window_set_application(GTK_WINDOW(window_), GTK_APPLICATION(app_->get_gtk_application()));
}
```

### 7.3 Offline / Background Considerations

- **Library scanning**: Run in background with `GTask` + progress notification
- **Network requests** (lyrics, artwork): Use `libsoup3` with `GCancellable` for cancellation on suspend
- **Database**: SQLite WAL mode works well on flash storage; ensure `PRAGMA journal_mode=WAL`
- **Cache directories**: Follow XDG (`$XDG_CACHE_HOME/lollypop-cpp`)

---

## 8. Implementation Phases

### Phase 0: Preparation (Week 1)
- [ ] Extract shared components to `frontend/shared/`
- [ ] Create `mobile.css` with design tokens and breakpoints
- [ ] Add `BUILD_MOBILE` CMake option
- [ ] Set up CI for `aarch64` cross-compilation (or native on device)

### Phase 1: Mobile Window & Navigation (Week 2)
- [ ] Implement `MobileWindow` with `AdwNavigationView` + persistent bottom bar
- [ ] Implement `MobileNavigation` (push/pop, back gesture, deep links)
- [ ] Create `PageFactory` for lazy page construction
- [ ] Wire backend callbacks (same as `MainWindow::connect_backend`)

### Phase 2: Core Pages (Week 3–4)
| Page | Base | Mobile Adaptations |
|------|------|-------------------|
| `MobileHomePage` | `HomePage` | Single column, larger tiles, hero artwork |
| `MobileAlbumsPage` | `AlbumsPage` | `GtkFlowBox` with 2 columns, pull-to-refresh |
| `MobileArtistsPage` | `ArtistsPage` | Circular tiles, alphabetical index scroller |
| `MobileSongsPage` | `SongsPage` | `MobileTrackRow`, sticky header, swipe actions |
| `MobilePlaylistsPage` | `PlaylistsPage` | Editable, long-press context menu |
| `MobileAlbumDetailPage` | `AlbumDetailPage` | Hero artwork, sticky play button, track list |
| `MobileArtistDetailPage` | `ArtistDetailPage` | Hero, bio, albums grid, related |

### Phase 3: Playback & Overlays (Week 5)
- [ ] `MobileBottomPlayback` — adapt `BottomPlayback` (same widget, mobile CSS)
- [ ] `MobileFullscreenPlayer` — adapt `FullscreenPlayer` as modal page
- [ ] `MobileQueueBottomSheet` — drag-up from bottom bar
- [ ] `MobileLyricsBottomSheet` — drag-up, synced lyrics
- [ ] System media notification integration

### Phase 4: Polish & Platform (Week 6–7)
- [ ] Touch gesture refinement (kinetic scroll, edge swipe back)
- [ ] Keyboard handling (hardware keys, virtual keyboard avoidance)
- [ ] Orientation changes (portrait/landscape)
- [ ] Performance: image decoding downsampling, list recycling
- [ ] Accessibility: `GtkAccessible` roles, labels, screen reader testing
- [ ] Theme: follow system light/dark, high contrast

### Phase 5: Packaging & Distribution (Week 8)
- [ ] Flatpak manifest with `--device=all` for audio, `--socket=pulseaudio`
- [ ] PostmarketOS / Mobian / Arch Linux ARM package recipes
- [ ] AppStream metadata, screenshots, icon (adaptive)
- [ ] CI: build `aarch64` artifacts, test on device/emulator

---

## 9. Code Structure Changes

### 9.1 New Directory Layout
```
frontend/
├── CMakeLists.txt
├── shared/                    # NEW: reusable components
│   ├── CMakeLists.txt
│   ├── include/
│   │   ├── components/
│   │   │   ├── ArtworkView.hpp
│   │   │   ├── ProgressWave.hpp
│   │   │   ├── TrackRow.hpp        # Base class
│   │   │   ├── SyncedLyricsView.hpp
│   │   │   └── VolumeDial.hpp
│   │   ├── theme/ThemeManager.hpp
│   │   └── util/safe_gtk.hpp
│   └── src/
│       ├── components/
│       │   ├── ArtworkView.cpp
│       │   ├── ProgressWave.cpp
│       │   ├── TrackRow.cpp
│       │   ├── SyncedLyricsView.cpp
│       │   └── VolumeDial.cpp
│       ├── theme/ThemeManager.cpp
│       └── util/safe_gtk.cpp
├── desktop/                   # RENAMED from current src/
│   ├── CMakeLists.txt
│   ├── include/...
│   └── src/...
├── mobile/                    # NEW
│   ├── CMakeLists.txt
│   ├── include/
│   │   ├── MobileWindow.hpp
│   │   ├── MobileNavigation.hpp
│   │   ├── pages/
│   │   │   ├── MobileHomePage.hpp
│   │   │   ├── MobileAlbumsPage.hpp
│   │   │   ├── MobileAlbumDetailPage.hpp
│   │   │   ├── MobileArtistsPage.hpp
│   │   │   ├── MobileSongsPage.hpp
│   │   │   ├── MobilePlaylistsPage.hpp
│   │   │   ├── MobileSettingsPage.hpp
│   │   │   ├── MobileSearchPage.hpp
│   │   │   └── MobileFullscreenPlayer.hpp
│   │   ├── components/
│   │   │   ├── MobileTrackRow.hpp
│   │   │   ├── MobileAlbumTile.hpp
│   │   │   ├── MobileArtistTile.hpp
│   │   │   ├── MobilePlaylistRow.hpp
│   │   │   ├── MobileQueueBottomSheet.hpp
│   │   │   └── MobileLyricsBottomSheet.hpp
│   │   └── css/mobile.css
│   └── src/
│       ├── MobileWindow.cpp
│       ├── MobileNavigation.cpp
│       ├── pages/...
│       └── components/...
└── application.cpp            # Modified: creates DesktopWindow or MobileWindow
```

### 9.2 Application Entry Point Logic

```cpp
// frontend/src/application.cpp
void Application::on_activate() {
    if (main_window_) { main_window_->present(); return; }

    backend_ = std::make_unique<BackendController>();
    init_artwork_cache();

    // Detect mobile form factor
    bool is_mobile = detect_mobile_form_factor(); // see below

    if (is_mobile) {
        main_window_ = std::make_unique<MobileWindow>(this);
    } else {
        main_window_ = std::make_unique<MainWindow>(this); // desktop
    }

    main_window_->present();
    // ... backend init same as before
}

bool Application::detect_mobile_form_factor() {
    // Heuristics:
    // 1. Screen width < 600px (CSS pixels)
    // 2. Pointer type = coarse (touch)
    // 3. Environment variable override: LOLLYPOP_FORCE_MOBILE=1
    // 4. Platform hint: Phosh, Plasma Mobile, etc.
    
    if (g_getenv("LOLLYPOP_FORCE_MOBILE")) return true;
    
    GdkDisplay* display = gdk_display_get_default();
    GListModel* monitors = gdk_display_get_monitors(display);
    if (monitors && g_list_model_get_n_items(monitors) > 0) {
        GdkMonitor* monitor = GDK_MONITOR(g_list_model_get_item(monitors, 0));
        GdkRectangle geometry;
        gdk_monitor_get_geometry(monitor, &geometry);
        int scale = gdk_monitor_get_scale_factor(monitor);
        int width_dp = geometry.width / scale;
        g_object_unref(monitor);
        if (width_dp < 600) return true;
    }
    
    // Check pointer type
    GdkSeat* seat = gdk_display_get_default_seat(display);
    GdkDevice* pointer = gdk_seat_get_pointer(seat);
    if (pointer && gdk_device_get_source(pointer) == GDK_SOURCE_TOUCHSCREEN) return true;
    
    return false;
}
```

---

## 10. CMake Integration

### 10.1 Root CMakeLists.txt Addition
```cmake
# Top-level CMakeLists.txt
option(BUILD_MOBILE "Build mobile frontend (requires libadwaita 1.4+)" ON)
```

### 10.2 frontend/CMakeLists.txt
```cmake
# frontend/CMakeLists.txt

# Shared library (components used by both)
add_library(lollypop-frontend-shared STATIC
    shared/src/components/ArtworkView.cpp
    shared/src/components/ProgressWave.cpp
    shared/src/components/TrackRow.cpp
    shared/src/components/SyncedLyricsView.cpp
    shared/src/components/VolumeDial.cpp
    shared/src/theme/ThemeManager.cpp
    shared/src/util/safe_gtk.cpp
)
target_include_directories(lollypop-frontend-shared PUBLIC shared/include)
target_link_libraries(lollypop-frontend-shared PUBLIC
    ${GTK4_LIBRARIES} ${LIBADWAITA_LIBRARIES} ${GLIB_LIBRARIES}
)

# Desktop frontend
add_library(lollypop-frontend-desktop STATIC
    desktop/src/application.cpp
    desktop/src/main_window.cpp
    desktop/src/panels/...
    desktop/src/ui/pages/...
    desktop/src/ui/components/...
)
target_link_libraries(lollypop-frontend-desktop PUBLIC lollypop-frontend-shared lollypop-backend lollypop-storage)

# Mobile frontend
if(BUILD_MOBILE)
    add_library(lollypop-frontend-mobile STATIC
        mobile/src/MobileWindow.cpp
        mobile/src/MobileNavigation.cpp
        mobile/src/pages/...
        mobile/src/components/...
    )
    target_include_directories(lollypop-frontend-mobile PUBLIC mobile/include)
    target_link_libraries(lollypop-frontend-mobile PUBLIC lollypop-frontend-shared lollypop-backend lollypop-storage)
    
    # Mobile resources (mobile.css, mobile-specific icons)
    target_sources(lollypop-frontend-mobile PRIVATE mobile/resources/mobile.gresource.xml)
endif()

# Main executable links appropriate frontend
if(BUILD_MOBILE AND MOBILE_BUILD)  # Custom target for mobile-only build
    target_link_libraries(lollypop-cpp PRIVATE lollypop-frontend-mobile)
else()
    target_link_libraries(lollypop-cpp PRIVATE lollypop-frontend-desktop)
endif()
```

### 10.3 Mobile GResource
```xml
<!-- frontend/mobile/resources/mobile.gresource.xml -->
<?xml version="1.0" encoding="UTF-8"?>
<gresources>
  <gresource prefix="/com/mahesh/lollypop">
    <file>mobile.css</file>
    <file>icons/mobile-back-symbolic.svg</file>
    <file>icons/mobile-menu-symbolic.svg</file>
    <file>icons/mobile-queue-symbolic.svg</file>
    <file>icons/mobile-lyrics-symbolic.svg</file>
  </gresource>
</gresources>
```

---

## 11. Testing Strategy

### 11.1 Device Matrix
| Platform | Device/Emulator | CI Support |
|----------|-----------------|------------|
| PostmarketOS | PinePhone Pro, OnePlus 6T | GitLab CI (aarch64 runner) |
| Mobian | PinePhone, Librem 5 | GitHub Actions (qemu-aarch64) |
| Ubuntu Touch | Nexus 5, Fairphone | Manual |
| Android (GTK4 port) | Pixel 4a (emulator) | Experimental |
| Desktop (resize test) | GNOME, KDE | Existing CI |

### 11.2 Automated Tests
- **Unit**: Backend logic unchanged — existing tests cover it
- **UI**: `gtk4-launch` + `dogtail` / `ldtp` for mobile widget interactions
- **Visual**: Screenshot diff (mobile.css vs desktop.css at breakpoints)
- **Performance**: `perf` + `sysprof` on device; target 60fps scroll, <100ms cold start

### 11.3 Manual Test Checklist
- [ ] Cold start → library loads → play track (bottom bar updates)
- [ ] Tap album → push detail → play track → fullscreen player opens
- [ ] Swipe back from detail → returns to albums list, scroll position restored
- [ ] Long-press track → context menu → "Add to queue" → queue sheet shows track
- [ ] Swipe up on bottom bar → queue sheet → drag down to dismiss
- [ ] Hardware volume keys → volume dial updates
- [ ] Lock screen → media controls work
- [ ] Background → resume → playback continues
- [ ] Orientation change → layout adapts, no crash
- [ ] Light/dark theme toggle → all colors update
- [ ] High contrast mode → readable
- [ ] Screen reader (Orca) → all elements labeled

---

## 12. Risk Mitigation

| Risk | Likelihood | Impact | Mitigation |
|------|------------|--------|------------|
| GTK4/libadwaita mobile bugs | Medium | High | Test on real devices early; file upstream bugs; use `libadwaita` main branch if needed |
| GStreamer hardware decoding on ARM | Medium | Medium | Test `vaapi`/`dma-buf` paths; fallback to software decode |
| SQLite performance on flash | Low | Medium | Enable WAL, `mmap`, test with 50k+ tracks |
| Touch target too small | Low | High | Enforce 48dp minimum in CSS + widget `set_size_request` |
| Background audio killed by OOM | Medium | High | Set `oom_score_adj`, use `GApplication::hold()` during playback |
| Asset size (icons, CSS) | Low | Low | Use SVG icons, compile CSS to gresource |
| Platform fragmentation (Phosh vs Plasma Mobile) | Medium | Medium | Test on both; use standard MPRIS/freedesktop portals |

---

## 13. Future Extensions (Post-MVP)

1. **Android Port**: Use GTK4's experimental Android backend + JNI bridge for `AudioEngine` (OpenSL ES / AAudio) and storage (SAF).
2. **iOS Port**: Not feasible with GTK; would need SwiftUI frontend + C++ backend compiled to static library + C bridge.
3. **Watch Companion**: Minimal playback control via MPRIS/Bluetooth.
4. **Car Integration**: Android Auto / Apple CarPlay via platform APIs (separate frontend).
5. **Sync**: Library sync across devices via Syncthing / custom protocol.

---

## 14. Appendix: Key File References

| File | Purpose |
|------|---------|
| `frontend/src/main_window.cpp` | Desktop 4-panel layout (reference for backend wiring) |
| `frontend/src/application.cpp` | App lifecycle, backend init, window creation |
| `resources/style.css` | Design tokens, desktop styles |
| `resources/apple_ui.css` | Apple-style overrides (sidebar, tiles) |
| `backend/include/controller.hpp` | BackendController interface (IPlayerService, ILibraryService, ILyricsService) |
| `include/services/IPlayerService.hpp` | Playback control interface |
| `include/services/ILibraryService.hpp` | Library query interface |
| `include/types.hpp` | Track, Album, Artist, Playlist, Lyrics structs |

---

## 15. Quick Start for Developers

```bash
# Build mobile variant
cmake -B build-mobile -DBUILD_MOBILE=ON -DCMAKE_BUILD_TYPE=Debug
cmake --build build-mobile --target lollypop-cpp

# Run on device (via ssh)
scp build-mobile/lollypop-cpp user@device:~/
ssh user@device ./lollypop-cpp

# Or run in desktop mobile simulation
LOLLYPOP_FORCE_MOBILE=1 ./build-mobile/lollypop-cpp

# Inspect CSS breakpoints
GTK_DEBUG=interactive ./build-mobile/lollypop-cpp
# → CSS inspector shows @media rules
```

---

*Document version: 1.0*  
*Generated from codebase analysis (2026-12-16)*  
*Update as implementation progresses*