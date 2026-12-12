/**
 * Lollypop C++ - Playlists Page Implementation
 */

#include "ui/pages/PlaylistsPage.hpp"
#include "main_window.hpp"
#include "services/IPlayerService.hpp"
#include "ui/components/PlaylistDialogs.hpp"
#include "util/safe_gtk.hpp"

#include <gtk/gtk.h>
#include <cstring>
#include <iostream>
#include <random>
#include <algorithm>

namespace lollypop {

PlaylistsPage::PlaylistsPage(MainWindow* main_window, ILibraryService* library_service)
    : host_("view-list-symbolic", "No playlists yet",
            "Create a playlist to group songs you listen to together.",
            "Playlists unavailable",
            "The library could not be loaded. Try again.",
            [this] { refresh(); }),
      main_window_(main_window), library_service_(library_service) {
    setup_ui();
}

PlaylistsPage::~PlaylistsPage() = default;

void PlaylistsPage::setup_ui() {
    root_.reset(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0));
    g_object_ref_sink(root_.get());
    gtk_widget_set_hexpand(root_.get(), TRUE);
    gtk_widget_set_visible(root_.get(), TRUE);

    GtkWidget* header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_margin_start(header, 24);
    gtk_widget_set_margin_end(header, 24);
    gtk_widget_set_margin_top(header, 16);
    gtk_widget_set_margin_bottom(header, 12);
    gtk_widget_set_visible(header, TRUE);

    GtkWidget* title = gtk_label_new("Playlists");
    gtk_widget_add_css_class(title, "library-page-title");
    gtk_label_set_xalign(GTK_LABEL(title), 0.0);
    gtk_widget_set_hexpand(title, TRUE);
    gtk_widget_set_halign(title, GTK_ALIGN_START);
    gtk_widget_set_visible(title, TRUE);
    gtk_box_append(GTK_BOX(header), title);

    GtkWidget* new_button = gtk_button_new_with_label("New playlist");
    gtk_widget_add_css_class(new_button, "new-playlist-button");
    gtk_widget_set_tooltip_text(new_button, "Create a new playlist");
    gtk_accessible_update_property(GTK_ACCESSIBLE(new_button),
                                   GTK_ACCESSIBLE_PROPERTY_LABEL,
                                   "New playlist", -1);
    gtk_widget_set_valign(new_button, GTK_ALIGN_CENTER);
    g_signal_connect(new_button, "clicked",
                     G_CALLBACK(on_new_playlist_clicked), this);
    gtk_widget_set_visible(new_button, TRUE);
    gtk_box_append(GTK_BOX(header), new_button);

    safe_box_append(GTK_BOX(root_.get()), header);

    grid_.reset(gtk_flow_box_new());
    g_object_ref_sink(grid_.get());
    gtk_widget_add_css_class(grid_.get(), "playlists-grid");
    gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(grid_.get()), TRUE);
    gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(grid_.get()), 3);
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(grid_.get()), 8);
    gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(grid_.get()), 24);
    gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(grid_.get()), 24);
    gtk_widget_set_hexpand(grid_.get(), TRUE);
    gtk_widget_set_vexpand(grid_.get(), TRUE);
    gtk_widget_set_visible(grid_.get(), TRUE);
    safe_box_append(GTK_BOX(root_.get()), grid_.get());
    host_.set_content(root_.get());

    host_.set_empty_action("New playlist", [this] { on_new_playlist(); });
}

void PlaylistsPage::refresh() {
    // Use safe helper to avoid invalid sibling pointers after unparenting
    safe_flow_box_remove_all(GTK_FLOW_BOX(grid_.get()));
    playlist_items_.clear();

    if (!library_service_) {
        host_.set_empty_action_visible(false);
        host_.show_error();
        return;
    }

    auto playlists = library_service_->get_all_playlists();
    if (playlists.empty()) {
        host_.set_empty_action_visible(true);
        host_.show_empty();
        return;
    }

    host_.set_empty_action_visible(false);
    host_.show_content();
    populate(playlists);
}

void PlaylistsPage::populate(const std::vector<Playlist>& playlists) {
    for (const auto& playlist : playlists) {
        auto item = std::make_unique<PlaylistItem>(main_window_, playlist);
        item->set_click_callback(
            [this](const Playlist& p) { on_playlist_clicked(p); });
        item->set_play_callback(
            [this](const Playlist& p) { on_playlist_played(p); });
        item->set_playlist_action_callback([this](const Playlist& p, const char* action) {
            if (!main_window_) return;
            IPlayerService* backend = main_window_->get_backend();
            if (!backend) return;

            if (std::strcmp(action, "play") == 0) {
                backend->play_tracks(p.track_ids, 0);
            } else if (std::strcmp(action, "shuffle") == 0) {
                std::vector<std::string> shuffled = p.track_ids;
                std::random_device rd;
                std::mt19937 g(rd());
                std::shuffle(shuffled.begin(), shuffled.end(), g);
                backend->play_tracks(shuffled, 0);
            } else if (std::strcmp(action, "add_to_queue") == 0) {
                for (const auto& track_id : p.track_ids) {
                    backend->enqueue_track(track_id, false);
                }
            } else if (std::strcmp(action, "rename") == 0) {
                playlist_dialogs::show_rename_playlist_dialog(
                    main_window_->get_window(), library_service_, p);
            } else if (std::strcmp(action, "delete") == 0) {
                playlist_dialogs::show_delete_playlist_dialog(
                    main_window_->get_window(), library_service_, p);
            }
        });

        GtkWidget* w = item->get_widget();
        safe_flow_box_append(GTK_FLOW_BOX(grid_.get()), w);
        playlist_items_.push_back(std::move(item));
    }
}

void PlaylistsPage::on_playlist_clicked(const Playlist& playlist) {
    if (main_window_) {
        if (MiddleLibrary* middle = main_window_->get_middle_library()) {
            middle->open_playlist_detail(playlist.id);
        }
    }
}

void PlaylistsPage::on_new_playlist() {
    if (!library_service_) return;
    playlist_dialogs::show_create_playlist_dialog(
        main_window_ ? main_window_->get_window() : nullptr, library_service_,
        [this] { refresh(); });
}

void PlaylistsPage::on_new_playlist_clicked(GtkButton* /*button*/,
                                            gpointer user_data) {
    static_cast<PlaylistsPage*>(user_data)->on_new_playlist();
}

void PlaylistsPage::on_playlist_played(const Playlist& playlist) {
    if (auto* backend = main_window_->get_backend()) {
        if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
            player->play_tracks(playlist.track_ids, 0);
        }
    }
}

} // namespace lollypop
