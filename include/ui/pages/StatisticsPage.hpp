/**
 * Lollypop C++ - Statistics Page
 *
 * Listening statistics computed from the local library (no telemetry leaves
 * the machine): totals, most-played tracks/artists/genres, and activity by
 * hour of day based on each track's last-played time.
 */

#pragma once

#include <gtk/gtk.h>
#include <memory>
#include <string>

#include "ui/components/LibraryPage.hpp"
#include "services/ILibraryService.hpp"

namespace lollypop {

class MainWindow;

class StatisticsPage : public LibraryPage {
public:
    StatisticsPage(MainWindow* main_window, ILibraryService* library_service);
    ~StatisticsPage() override;

    StatisticsPage(const StatisticsPage&) = delete;
    StatisticsPage& operator=(const StatisticsPage&) = delete;

    GtkWidget* get_widget() const override { return root_.get(); }
    void refresh() override;
    std::string get_page_id() const override { return "statistics"; }

private:
    struct WidgetDeleter {
        void operator()(GtkWidget* w) const {
            if (w) g_object_unref(w);
        }
    };

    std::unique_ptr<GtkWidget, WidgetDeleter> root_;
    std::unique_ptr<GtkWidget, WidgetDeleter> content_box_;

    MainWindow* main_window_;
    ILibraryService* library_service_;

    void setup_ui();
    void rebuild();
};

} // namespace lollypop
