/**
 * Lollypop C++ - Playlist Detail Page Implementation
 */

#include "ui/pages/PlaylistDetailPage.hpp"
#include "main_window.hpp"
#include "services/IPlayerService.hpp"
#include "ui/components/PlaylistDialogs.hpp"
#include "ui/theme/ThemeManager.hpp"
#include "util/safe_gtk.hpp"

#include <gtk/gtk.h>

#include <algorithm>
#include <random>
#include <string>
#include <vector>

namespace lollypop {

PlaylistDetailPage::PlaylistDetailPage(MainWindow* main_window,
                                       ILibraryService* library_service)
    : main_window_(main_window), library_service_(library_service) {
    setup_ui();
}

void PlaylistDetailPage::setup_ui() {
    root_.reset(gtk_box_new(GTK_ORIENTATION_VERTICAL, 16));
    g_object_ref_sink(root_.get());
    gtk_widget_add_css_class(root_.get(), "playlist-detail-page");
    gtk_widget_set_margin_start(root_.get(), 24);
    gtk_widget_set_margin_end(root_.get(), 24);
    gtk_widget_set_margin_top(root_.get(), 16);
    gtk_widget_set_hexpand(root_.get(), TRUE);
    gtk_widget_set_visible(root_.get(), TRUE);

    title_label_.reset(gtk_label_new(""));
    g_object_ref_sink(title_label_.get());
    gtk_widget_add_css_class(title_label_.get(), "library-page-title");
    gtk_label_set_xalign(GTK_LABEL(title_label_.get()), 0.0);
    gtk_widget_set_halign(title_label_.get(), GTK_ALIGN_START);
    gtk_widget_set_visible(title_label_.get(), TRUE);
    safe_box_append(GTK_BOX(root_.get()), title_label_.get());

    subtitle_label_.reset(gtk_label_new(""));
    g_object_ref_sink(subtitle_label_.get());
    gtk_widget_add_css_class(subtitle_label_.get(), "page-subtitle");
    gtk_label_set_xalign(GTK_LABEL(subtitle_label_.get()), 0.0);
    gtk_widget_set_halign(subtitle_label_.get(), GTK_ALIGN_START);
    gtk_widget_set_visible(subtitle_label_.get(), TRUE);
    safe_box_append(GTK_BOX(root_.get()), subtitle_label_.get());

    actions_box_.reset(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8));
    g_object_ref_sink(actions_box_.get());
    gtk_widget_set_visible(actions_box_.get(), TRUE);

    GtkWidget* play_button = gtk_button_new_with_label("Play");
    gtk_widget_add_css_class(play_button, "favourite-music-action-button");
    gtk_widget_add_css_class(play_button, "favourite-music-play-button");
    if (ThemeManager* theme =
            main_window_ ? main_window_->get_theme_manager() : nullptr) {
        theme->apply_detail_action_style(play_button);
    }
    g_signal_connect(play_button, "clicked",
                     G_CALLBACK(on_play_button_clicked), this);
    safe_box_append(GTK_BOX(actions_box_.get()), play_button);

    GtkWidget* shuffle_button = gtk_button_new_with_label("Shuffle");
    gtk_widget_add_css_class(shuffle_button, "favourite-music-action-button");
    if (ThemeManager* theme =
            main_window_ ? main_window_->get_theme_manager() : nullptr) {
        theme->apply_detail_action_style(shuffle_button);
    }
    g_signal_connect(shuffle_button, "clicked",
                     G_CALLBACK(on_shuffle_button_clicked), this);
    safe_box_append(GTK_BOX(actions_box_.get()), shuffle_button);

    GtkWidget* rename_button = gtk_button_new_with_label("Rename…");
    gtk_button_set_has_frame(GTK_BUTTON(rename_button), FALSE);
    gtk_widget_add_css_class(rename_button, "playlist-detail-rename-button");
    gtk_widget_set_tooltip_text(rename_button, "Rename playlist");
    g_signal_connect(rename_button, "clicked",
                     G_CALLBACK(on_rename_button_clicked), this);
    safe_box_append(GTK_BOX(actions_box_.get()), rename_button);

    safe_box_append(GTK_BOX(root_.get()), actions_box_.get());

    empty_label_.reset(gtk_label_new(
        "No songs in this playlist yet. Add songs with “Add to playlist” "
        "from any song’s menu."));
    g_object_ref_sink(empty_label_.get());
    gtk_widget_add_css_class(empty_label_.get(), "playlist-detail-empty");
    gtk_label_set_xalign(GTK_LABEL(empty_label_.get()), 0.0);
    gtk_label_set_wrap(GTK_LABEL(empty_label_.get()), TRUE);
    gtk_widget_set_visible(empty_label_.get(), FALSE);
    safe_box_append(GTK_BOX(root_.get()), empty_label_.get());

    list_box_.reset(gtk_list_box_new());
    g_object_ref_sink(list_box_.get());
    gtk_widget_add_css_class(list_box_.get(), "songs-list");
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(list_box_.get()),
                                    GTK_SELECTION_NONE);
    gtk_widget_set_hexpand(list_box_.get(), TRUE);
    gtk_widget_set_visible(list_box_.get(), TRUE);
    safe_box_append(GTK_BOX(root_.get()), list_box_.get());
}

void PlaylistDetailPage::set_playlist(const std::string& playlist_id) {
    playlist_id_ = playlist_id;
    refresh();
}

void PlaylistDetailPage::refresh() {
    safe_list_box_remove_all(GTK_LIST_BOX(list_box_.get()));
    track_rows_.clear();
    track_ids_.clear();
    playlist_ = Playlist{};

    if (!library_service_ || playlist_id_.empty()) {
        gtk_label_set_text(GTK_LABEL(title_label_.get()), "Playlist unavailable");
        gtk_label_set_text(GTK_LABEL(subtitle_label_.get()), "");
        gtk_widget_set_visible(actions_box_.get(), FALSE);
        gtk_widget_set_visible(empty_label_.get(), FALSE);
        return;
    }

    playlist_ = library_service_->get_playlist(playlist_id_);
    if (playlist_.id.empty()) {
        gtk_label_set_text(GTK_LABEL(title_label_.get()), "Playlist unavailable");
        gtk_label_set_text(GTK_LABEL(subtitle_label_.get()), "");
        gtk_widget_set_visible(actions_box_.get(), FALSE);
        gtk_widget_set_visible(empty_label_.get(), FALSE);
        return;
    }

    std::vector<Track> tracks = library_service_->get_playlist_tracks(playlist_id_);
    if (tracks.empty() && !playlist_.track_ids.empty()) {
        tracks = library_service_->get_tracks_by_ids(playlist_.track_ids);
    }
    for (const auto& track : tracks) track_ids_.push_back(track.id);

    gtk_label_set_text(GTK_LABEL(title_label_.get()), playlist_.name.c_str());
    const std::string subtitle =
        std::to_string(tracks.size()) + (tracks.size() == 1 ? " song" : " songs");
    gtk_label_set_text(GTK_LABEL(subtitle_label_.get()), subtitle.c_str());
    gtk_widget_set_visible(actions_box_.get(), TRUE);
    gtk_widget_set_visible(empty_label_.get(), tracks.empty() ? TRUE : FALSE);
    gtk_widget_set_visible(list_box_.get(), tracks.empty() ? FALSE : TRUE);

    populate(tracks);
}

void PlaylistDetailPage::populate(const std::vector<Track>& tracks) {
    TrackRowOptions options;
    options.show_album = true;
    options.show_duration = true;

    for (size_t i = 0; i < tracks.size(); ++i) {
        auto row = std::make_unique<TrackRow>(
            main_window_, tracks[i], static_cast<int>(i + 1), options);
        row->set_play_callback(
            [this, i](const Track& t) { on_track_played(t, i); });
        row->set_like_callback(
            [this](const Track& t, bool liked) { on_track_liked(t, liked); });
        track_rows_.push_back(std::move(row));
        safe_list_box_append(GTK_LIST_BOX(list_box_.get()),
                             track_rows_.back()->get_widget());
    }
}

void PlaylistDetailPage::on_play_clicked() {
    if (!main_window_ || track_ids_.empty()) return;
    if (auto* backend = main_window_->get_backend()) {
        if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
            player->play_tracks(track_ids_, 0);
        }
    }
}

void PlaylistDetailPage::on_shuffle_clicked() {
    if (!main_window_ || track_ids_.empty()) return;
    std::vector<std::string> shuffled = track_ids_;
    std::shuffle(shuffled.begin(), shuffled.end(),
                 std::mt19937{std::random_device{}()});
    if (auto* backend = main_window_->get_backend()) {
        if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
            player->play_tracks(shuffled, 0);
        }
    }
}

void PlaylistDetailPage::on_track_played(const Track& /*track*/, size_t index) {
    if (!main_window_ || track_ids_.empty()) return;
    if (auto* backend = main_window_->get_backend()) {
        if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
            player->play_tracks(track_ids_, std::min(index, track_ids_.size() - 1));
        }
    }
}

void PlaylistDetailPage::on_track_liked(const Track& track, bool /*liked*/) {
    if (library_service_) library_service_->toggle_like(track.id);
}

void PlaylistDetailPage::on_play_button_clicked(GtkButton* /*button*/,
                                                gpointer user_data) {
    static_cast<PlaylistDetailPage*>(user_data)->on_play_clicked();
}

void PlaylistDetailPage::on_shuffle_button_clicked(GtkButton* /*button*/,
                                                   gpointer user_data) {
    static_cast<PlaylistDetailPage*>(user_data)->on_shuffle_clicked();
}

void PlaylistDetailPage::on_rename_button_clicked(GtkButton* /*button*/,
                                                  gpointer user_data) {
    auto* self = static_cast<PlaylistDetailPage*>(user_data);
    if (!self || !self->library_service_ || self->playlist_.id.empty()) return;
    playlist_dialogs::show_rename_playlist_dialog(
        self->main_window_ ? self->main_window_->get_window() : nullptr,
        self->library_service_, self->playlist_,
        [self] { self->refresh(); });
}

} // namespace lollypop
