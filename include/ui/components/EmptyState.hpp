/**
 * Lollypop C++ - EmptyState
 *
 * Deliberate empty state component (plan Section 18).
 * Never leaves a blank panel when data is unavailable.
 */

#pragma once

#include <gtk/gtk.h>
#include <functional>
#include <memory>
#include <string>

namespace lollypop {

class EmptyState {
public:
    EmptyState();
    ~EmptyState();

    EmptyState(const EmptyState&) = delete;
    EmptyState& operator=(const EmptyState&) = delete;

    GtkWidget* get_widget() const { return widget_.get(); }

    /// Configure the empty state: icon name, title, description.
    void setup(const std::string& icon_name,
               const std::string& title,
               const std::string& description);

    /// Optional call-to-action shown under the description (created lazily).
    void set_action(const std::string& label, std::function<void()> callback);
    void set_action_visible(bool visible);

private:
    struct WidgetDeleter {
        void operator()(GtkWidget* w) const {
            if (w) g_object_unref(w);
        }
    };
    std::unique_ptr<GtkWidget, WidgetDeleter> widget_;
    std::unique_ptr<GtkWidget, WidgetDeleter> action_button_;
    std::function<void()> action_callback_;

    static void on_action_clicked(GtkButton* button, gpointer user_data);
};

} // namespace lollypop
