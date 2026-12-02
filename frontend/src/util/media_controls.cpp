/**
 * Lollypop C++ - Shared media control widgets
 */

#include "util/media_controls.hpp"

#include "util/accessibility.hpp"
#include "util/safe_gtk.hpp"

#include <gtk/gtk.h>

#include <string>

namespace lollypop::media_controls {
namespace {

void add_css_classes(GtkWidget* widget, const char* css_classes) {
    if (!css_classes) return;
    std::string classes(css_classes);
    std::size_t start = 0;
    while (start < classes.size()) {
        const std::size_t end = classes.find(' ', start);
        const std::size_t length =
            (end == std::string::npos) ? std::string::npos : end - start;
        const std::string name = classes.substr(start, length);
        if (!name.empty()) gtk_widget_add_css_class(widget, name.c_str());
        if (end == std::string::npos) break;
        start = end + 1;
    }
}

GtkWidget* create_button(const char* icon_name,
                         int pixel_size,
                         const char* css_classes,
                         const char* tooltip,
                         const char* accessible_label,
                         bool toggle) {
    GtkWidget* button = toggle ? gtk_toggle_button_new() : gtk_button_new();
    gtk_button_set_has_frame(GTK_BUTTON(button), FALSE);
    add_css_classes(button, css_classes);
    gtk_widget_set_tooltip_text(button, tooltip);
    accessibility::set_label(button, accessible_label);

    GtkWidget* icon = gtk_image_new_from_icon_name(icon_name);
    gtk_image_set_pixel_size(GTK_IMAGE(icon), pixel_size);
    safe_button_set_child(GTK_BUTTON(button), icon);
    return button;
}

} // namespace

GtkWidget* create_icon_button(const char* icon_name,
                              int pixel_size,
                              const char* css_classes,
                              const char* tooltip,
                              const char* accessible_label) {
    return create_button(icon_name, pixel_size, css_classes, tooltip,
                         accessible_label, false);
}

GtkWidget* create_icon_toggle_button(const char* icon_name,
                                     int pixel_size,
                                     const char* css_classes,
                                     const char* tooltip,
                                     const char* accessible_label) {
    return create_button(icon_name, pixel_size, css_classes, tooltip,
                         accessible_label, true);
}

} // namespace lollypop::media_controls
