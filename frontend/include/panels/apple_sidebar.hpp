/**
 * Apple-style source-list sidebar.
 *
 * This is a new implementation kept separate from LeftSidebar. There is no
 * compact mode. The panel fills the full height of the main grid row: a 1x1
 * back control above a 9x2 navigation grid (column 0 is an outline icon,
 * column 1 is the page label), with the Appearance control pinned to the
 * bottom of the panel.
 */

#pragma once

#include <gtk/gtk.h>

#include <string>
#include <vector>

namespace lollypop {

class MainWindow;

class AppleSidebar {
public:
    // Total visible width, including the 1px CSS separator.
    static constexpr int kPanelWidth = 200;

    explicit AppleSidebar(MainWindow* main_window);
    ~AppleSidebar();

    GtkWidget* get_widget() const { return root_; }

    // User-initiated navigation (also drives MiddleLibrary).
    void set_active_item(const std::string& item_id);
    // External sync from MiddleLibrary back/forward history.
    void set_active_item_visual(const std::string& item_id);

private:
    struct NavItem {
        std::string id;
        std::string label;
        std::string icon_name;
        GtkWidget* button = nullptr;
    };

    MainWindow* main_window_ = nullptr;
    GtkWidget* root_ = nullptr;
    GtkWidget* grid_ = nullptr;
    GtkWidget* bottom_ = nullptr;
    GtkWidget* back_button_ = nullptr;
    GtkWidget* mobile_button_ = nullptr;
    GtkWidget* appearance_button_ = nullptr;
    GtkWidget* accent_hex_label_ = nullptr;
    std::vector<GtkWidget*> accent_swatches_;
    std::vector<NavItem> items_;
    std::string active_id_;

    void setup_ui();
    void create_rows();
    void create_mobile_row();
    void create_appearance_row();
    void refresh_accent_swatches();
    void update_active_state();

    static void on_back_clicked(GtkButton* button, gpointer user_data);
    static void on_nav_clicked(GtkButton* button, gpointer user_data);
    static void on_mobile_clicked(GtkButton* button, gpointer user_data);
    static void on_accent_swatch_clicked(GtkButton* button, gpointer user_data);
};

} // namespace lollypop
