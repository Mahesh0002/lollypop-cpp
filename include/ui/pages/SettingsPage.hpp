/**
 * Lollypop C++ - Settings Page
 *
 * Appearance (font scale, persisted to theme.ini) and library folders
 * (add/remove/rescan via ILibraryService).
 */

#pragma once

#include <gtk/gtk.h>
#include <memory>
#include <string>
#include <vector>

#include "ui/components/LibraryPage.hpp"
#include "services/ILibraryService.hpp"

namespace lollypop {

class MainWindow;

class SettingsPage : public LibraryPage {
public:
    SettingsPage(MainWindow* main_window, ILibraryService* library_service);
    ~SettingsPage() override;

    SettingsPage(const SettingsPage&) = delete;
    SettingsPage& operator=(const SettingsPage&) = delete;

    GtkWidget* get_widget() const override { return root_.get(); }
    void refresh() override;
    std::string get_page_id() const override { return "settings"; }

private:
    struct WidgetDeleter {
        void operator()(GtkWidget* w) const {
            if (w) g_object_unref(w);
        }
    };

    std::unique_ptr<GtkWidget, WidgetDeleter> root_;
    std::unique_ptr<GtkWidget, WidgetDeleter> roots_box_;
    std::unique_ptr<GtkWidget, WidgetDeleter> roots_empty_label_;
    GtkWidget* font_scale_ = nullptr;
    GtkWidget* font_scale_value_ = nullptr;
    GtkWidget* output_dropdown_ = nullptr;
    GtkStringList* output_model_ = nullptr;
    std::vector<std::string> output_device_names_;
    bool updating_output_ = false;
    bool output_rebuild_scheduled_ = false;
    // Guards deferred rebuilds scheduled from backend callbacks: set to
    // false in the destructor so a pending idle never touches this page.
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);

    MainWindow* main_window_;
    ILibraryService* library_service_;

    void setup_ui();
    void rebuild_roots();
    void rebuild_output_devices();
    void schedule_output_rebuild();
    void on_add_folder_clicked();
    void finish_add_folder(GFile* file);

    static void on_font_scale_changed(GtkRange* range, gpointer user_data);
    static void on_output_device_changed(GtkDropDown* dropdown,
                                         GParamSpec* pspec,
                                         gpointer user_data);
    static void on_output_refresh_clicked(GtkButton* button,
                                          gpointer user_data);
    static void on_add_folder_button_clicked(GtkButton* button, gpointer user_data);
    static void on_rescan_all_clicked(GtkButton* button, gpointer user_data);
    static void on_root_rescan_clicked(GtkButton* button, gpointer user_data);
    static void on_root_remove_clicked(GtkButton* button, gpointer user_data);
    static void on_folder_dialog_done(GObject* source, GAsyncResult* result,
                                      gpointer user_data);
};

} // namespace lollypop
