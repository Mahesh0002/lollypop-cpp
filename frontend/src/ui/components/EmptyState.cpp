/**
 * Lollypop C++ - EmptyState Implementation
 */

#include "ui/components/EmptyState.hpp"

#include <gtk/gtk.h>
#include <iostream>

namespace lollypop {

EmptyState::EmptyState() {
    widget_.reset(gtk_box_new(GTK_ORIENTATION_VERTICAL, 16));
    g_object_ref_sink(widget_.get());
    gtk_widget_set_hexpand(widget_.get(), TRUE);
    gtk_widget_set_vexpand(widget_.get(), TRUE);
    gtk_widget_set_halign(widget_.get(), GTK_ALIGN_CENTER);
    gtk_widget_set_valign(widget_.get(), GTK_ALIGN_CENTER);
    gtk_widget_add_css_class(widget_.get(), "empty-state");
}

EmptyState::~EmptyState() = default;

void EmptyState::setup(const std::string& icon_name,
                       const std::string& title,
                       const std::string& description) {
    // Icon
    auto* icon = gtk_image_new_from_icon_name(icon_name.c_str());
    gtk_widget_add_css_class(icon, "empty-state-icon");
    gtk_image_set_pixel_size(GTK_IMAGE(icon), 64);
    gtk_widget_set_halign(icon, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(widget_.get()), icon);

    // Title
    auto* title_label = gtk_label_new(title.c_str());
    gtk_widget_add_css_class(title_label, "empty-state-title");
    gtk_label_set_xalign(GTK_LABEL(title_label), 0.5);
    gtk_widget_set_halign(title_label, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(widget_.get()), title_label);

    // Description
    auto* desc_label = gtk_label_new(description.c_str());
    gtk_widget_add_css_class(desc_label, "empty-state-description");
    gtk_label_set_xalign(GTK_LABEL(desc_label), 0.5);
    gtk_label_set_wrap(GTK_LABEL(desc_label), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(desc_label), 40);
    gtk_widget_set_halign(desc_label, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(widget_.get()), desc_label);
}

void EmptyState::set_action(const std::string& label,
                            std::function<void()> callback) {
    action_callback_ = std::move(callback);
    if (!action_button_) {
        action_button_.reset(gtk_button_new_with_label(label.c_str()));
        g_object_ref_sink(action_button_.get());
        gtk_widget_add_css_class(action_button_.get(), "empty-state-action");
        gtk_widget_set_halign(action_button_.get(), GTK_ALIGN_CENTER);
        g_signal_connect(action_button_.get(), "clicked",
                         G_CALLBACK(on_action_clicked), this);
        gtk_box_append(GTK_BOX(widget_.get()), action_button_.get());
    } else {
        gtk_button_set_label(GTK_BUTTON(action_button_.get()), label.c_str());
    }
    gtk_widget_set_visible(action_button_.get(), TRUE);
}

void EmptyState::set_action_visible(bool visible) {
    if (action_button_) {
        gtk_widget_set_visible(action_button_.get(), visible ? TRUE : FALSE);
    }
}

void EmptyState::on_action_clicked(GtkButton* /*button*/, gpointer user_data) {
    auto* self = static_cast<EmptyState*>(user_data);
    if (self && self->action_callback_) self->action_callback_();
}

} // namespace lollypop
