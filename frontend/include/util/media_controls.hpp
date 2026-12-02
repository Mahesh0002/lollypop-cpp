/**
 * Lollypop C++ - Shared media control widgets
 *
 * Button factories used by the fullscreen player and the PiP mini-player.
 * Keeping one implementation guarantees consistent icons, tooltips and
 * accessibility names across both playback surfaces.
 */

#pragma once

#include <gtk/gtk.h>

namespace lollypop::media_controls {

// `css_classes` is a space-separated list of CSS classes to attach.
GtkWidget* create_icon_button(const char* icon_name,
                              int pixel_size,
                              const char* css_classes,
                              const char* tooltip,
                              const char* accessible_label);

GtkWidget* create_icon_toggle_button(const char* icon_name,
                                     int pixel_size,
                                     const char* css_classes,
                                     const char* tooltip,
                                     const char* accessible_label);

} // namespace lollypop::media_controls
