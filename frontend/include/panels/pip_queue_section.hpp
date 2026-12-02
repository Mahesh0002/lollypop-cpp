/**
 * Lollypop C++ - PiP Queue Section
 *
 * Compact queue surface for the mini-player. It deliberately does not use the
 * fullscreen TrackRow (53px) so two immediate tracks fit the shared 120px PiP
 * section as 60px rows with larger left-side artwork. The visual treatment
 * still comes from the shared queue CSS tokens.
 */

#pragma once

#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <gtk/gtk.h>

#include "services/ILibraryService.hpp"
#include "ui/components/ArtworkView.hpp"

namespace lollypop {

class PipQueueSection {
public:
    using ActivateCallback = std::function<void(const std::string&)>;

    explicit PipQueueSection(ILibraryService* library_service);
    ~PipQueueSection();

    PipQueueSection(const PipQueueSection&) = delete;
    PipQueueSection& operator=(const PipQueueSection&) = delete;

    GtkWidget* get_widget() const { return widget_; }

    void set_activate_callback(ActivateCallback cb) {
        activate_cb_ = std::move(cb);
    }

    void set_track_ids(const std::vector<std::string>& track_ids);

private:
    GtkWidget* widget_ = nullptr;
    GtkWidget* list_ = nullptr;
    ILibraryService* library_service_ = nullptr;
    ActivateCallback activate_cb_;
    // Artwork loads are async, so each row's view must stay alive until the
    // queue is rebuilt.
    std::vector<std::unique_ptr<ArtworkView>> row_artwork_views_;

    static void on_row_activated(GtkListBox* list, GtkListBoxRow* row,
                                 gpointer user_data);
};

} // namespace lollypop
