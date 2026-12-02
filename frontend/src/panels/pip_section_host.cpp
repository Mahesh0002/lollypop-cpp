/**
 * Lollypop C++ - PiP Section Host Implementation
 */

#include "panels/pip_section_host.hpp"

#include "panels/pip_section_metrics.hpp"

#include <gtk/gtk.h>

namespace lollypop {

PipSectionHost::PipSectionHost()
    : widget_(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0)) {
    g_object_ref_sink(widget_);
    gtk_widget_add_css_class(widget_, "pip-section-host");
    gtk_widget_set_hexpand(widget_, TRUE);
    gtk_widget_set_vexpand(widget_, FALSE);
    gtk_widget_set_size_request(widget_, -1, kPipSectionHeight);
    gtk_widget_set_visible(widget_, TRUE);
}

PipSectionHost::~PipSectionHost() {
    if (widget_ && gtk_widget_get_parent(widget_)) {
        gtk_widget_unparent(widget_);
    }
    if (widget_) g_object_unref(widget_);
}

void PipSectionHost::load(GtkWidget* section) {
    if (!widget_ || !section || section == current_) return;

    if (current_ && gtk_widget_get_parent(current_) == widget_) {
        gtk_box_remove(GTK_BOX(widget_), current_);
    }

    current_ = section;
    gtk_widget_set_visible(section, TRUE);
    gtk_box_append(GTK_BOX(widget_), section);
}

} // namespace lollypop
