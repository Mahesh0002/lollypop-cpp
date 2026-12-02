/**
 * Lollypop C++ - PiP Section Host
 *
 * The single replaceable section surface used by the mini-player. Instead of
 * keeping several hidden pages, the caller hands the host the section widget
 * that should be visible. The host owns the container, not the section.
 */

#pragma once

#include <gtk/gtk.h>

namespace lollypop {

class PipSectionHost {
public:
    PipSectionHost();
    ~PipSectionHost();

    PipSectionHost(const PipSectionHost&) = delete;
    PipSectionHost& operator=(const PipSectionHost&) = delete;

    GtkWidget* get_widget() const { return widget_; }
    GtkWidget* current() const { return current_; }

    // Replace the displayed section. Ownership stays with the caller.
    void load(GtkWidget* section);

private:
    GtkWidget* widget_ = nullptr;
    GtkWidget* current_ = nullptr;
};

} // namespace lollypop
