/**
 * Lollypop C++ - PiP Queue Section Implementation
 */

#include "panels/pip_queue_section.hpp"

#include "panels/pip_section_metrics.hpp"
#include "types.hpp"
#include "util/safe_gtk.hpp"

#include <gtk/gtk.h>

#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace lollypop {
namespace {

constexpr size_t kMaxQueueRows = 2;
constexpr const char* kTrackIdKey = "pip-queue-track-id";

GtkWidget* create_row(const Track& track, const std::string& track_id,
                      ArtworkView* artwork_view,
                      const std::string& artwork_path) {
    auto* row = gtk_list_box_row_new();
    gtk_widget_add_css_class(row, "right-panel-queue-row");
    gtk_widget_add_css_class(row, "fullscreen-queue-row");
    gtk_widget_add_css_class(row, "pip-queue-row");
    gtk_widget_set_size_request(row, -1, kPipQueueRowHeight);
    g_object_set_data_full(G_OBJECT(row), kTrackIdKey,
                           g_strdup(track_id.c_str()), g_free);

    auto* content = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_add_css_class(content, "pip-queue-row-content");
    gtk_widget_set_hexpand(content, TRUE);
    gtk_widget_set_valign(content, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(content, TRUE);

    if (artwork_view) {
        GtkWidget* artwork = artwork_view->get_widget();
        gtk_widget_add_css_class(artwork, "track-row-artwork");
        gtk_widget_add_css_class(artwork, "pip-queue-artwork");
        gtk_widget_set_hexpand(artwork, FALSE);
        gtk_widget_set_vexpand(artwork, FALSE);
        gtk_widget_set_halign(artwork, GTK_ALIGN_START);
        gtk_widget_set_valign(artwork, GTK_ALIGN_CENTER);
        gtk_widget_set_visible(artwork, TRUE);
        gtk_box_append(GTK_BOX(content), artwork);
        artwork_view->set_corner_radius(6.0);
        artwork_view->set_artwork_path(artwork_path);
    }

    auto* text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(text, "track-row-stacked-text");
    gtk_widget_set_hexpand(text, TRUE);
    gtk_widget_set_visible(text, TRUE);

    const std::string title = track.title.empty() ? track_id : track.title;
    const std::string artist =
        track.artist.empty() ? "Unknown artist" : track.artist;

    auto* title_label = gtk_label_new(title.c_str());
    gtk_widget_add_css_class(title_label, "track-row-title");
    gtk_widget_add_css_class(title_label, "pip-queue-title");
    gtk_label_set_xalign(GTK_LABEL(title_label), 0.0);
    gtk_label_set_ellipsize(GTK_LABEL(title_label), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars(GTK_LABEL(title_label), 36);
    gtk_widget_set_hexpand(title_label, TRUE);
    gtk_widget_set_visible(title_label, TRUE);

    auto* artist_label = gtk_label_new(artist.c_str());
    gtk_widget_add_css_class(artist_label, "track-row-artist");
    gtk_widget_add_css_class(artist_label, "pip-queue-artist");
    gtk_label_set_xalign(GTK_LABEL(artist_label), 0.0);
    gtk_label_set_ellipsize(GTK_LABEL(artist_label), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars(GTK_LABEL(artist_label), 36);
    gtk_widget_set_hexpand(artist_label, TRUE);
    gtk_widget_set_visible(artist_label, TRUE);

    gtk_box_append(GTK_BOX(text), title_label);
    gtk_box_append(GTK_BOX(text), artist_label);
    gtk_box_append(GTK_BOX(content), text);
    gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), content);
    return row;
}

GtkWidget* create_empty_row() {
    auto* row = gtk_list_box_row_new();
    gtk_widget_add_css_class(row, "pip-queue-row");
    gtk_widget_set_size_request(row, -1, kPipSectionHeight);

    auto* label = gtk_label_new("Your queue is empty");
    gtk_widget_add_css_class(label, "pip-queue-empty");
    gtk_widget_set_hexpand(label, TRUE);
    gtk_widget_set_valign(label, GTK_ALIGN_CENTER);
    gtk_label_set_xalign(GTK_LABEL(label), 0.5);
    gtk_widget_set_visible(label, TRUE);

    gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), label);
    return row;
}

} // namespace

PipQueueSection::PipQueueSection(ILibraryService* library_service)
    : widget_(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0)),
      list_(gtk_list_box_new()),
      library_service_(library_service) {
    g_object_ref_sink(widget_);
    gtk_widget_add_css_class(widget_, "pip-queue");
    gtk_widget_add_css_class(widget_, "pip-queue-section");
    gtk_widget_set_hexpand(widget_, TRUE);
    gtk_widget_set_vexpand(widget_, FALSE);
    gtk_widget_set_size_request(widget_, -1, kPipSectionHeight);
    gtk_widget_set_visible(widget_, TRUE);

    gtk_widget_add_css_class(list_, "pip-queue-list");
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(list_), GTK_SELECTION_NONE);
    gtk_widget_set_hexpand(list_, TRUE);
    gtk_widget_set_visible(list_, TRUE);
    g_signal_connect(list_, "row-activated", G_CALLBACK(on_row_activated),
                     this);
    gtk_box_append(GTK_BOX(widget_), list_);
}

PipQueueSection::~PipQueueSection() {
    if (widget_ && gtk_widget_get_parent(widget_)) {
        gtk_widget_unparent(widget_);
    }
    if (widget_) g_object_unref(widget_);
}

void PipQueueSection::set_track_ids(
    const std::vector<std::string>& track_ids) {
    // Cancel in-flight decodes before the GTK rows release their widgets.
    row_artwork_views_.clear();
    safe_list_box_remove_all(GTK_LIST_BOX(list_));

    if (track_ids.empty()) {
        safe_list_box_append(GTK_LIST_BOX(list_), create_empty_row());
        return;
    }

    std::map<std::string, Track> tracks_by_id;
    if (library_service_) {
        for (const Track& track :
             library_service_->get_tracks_by_ids(track_ids)) {
            if (!track.id.empty()) tracks_by_id.emplace(track.id, track);
        }
    }

    size_t shown = 0;
    for (const std::string& track_id : track_ids) {
        if (shown++ >= kMaxQueueRows) break;

        Track track;
        auto it = tracks_by_id.find(track_id);
        if (it != tracks_by_id.end()) {
            track = it->second;
        } else {
            track.id = track_id;
        }

        std::string artwork_path = track.artwork_path;
        if (artwork_path.empty() && library_service_) {
            artwork_path =
                library_service_->get_artwork_path_for_track(track_id);
        }

        auto artwork_view = std::make_unique<ArtworkView>();
        artwork_view->set_preferred_size(kPipQueueArtworkSize,
                                         kPipQueueArtworkSize);
        GtkWidget* row = create_row(track, track_id, artwork_view.get(),
                                    artwork_path);
        row_artwork_views_.push_back(std::move(artwork_view));
        safe_list_box_append(GTK_LIST_BOX(list_), row);
    }
}

void PipQueueSection::on_row_activated(GtkListBox*, GtkListBoxRow* row,
                                       gpointer user_data) {
    auto* self = static_cast<PipQueueSection*>(user_data);
    if (!self || !self->activate_cb_ || !row) return;

    const char* track_id = static_cast<const char*>(
        g_object_get_data(G_OBJECT(row), kTrackIdKey));
    if (track_id && *track_id) self->activate_cb_(track_id);
}

} // namespace lollypop
