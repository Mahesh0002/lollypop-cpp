/**
 * Lollypop C++ - Mobile / Remote Player Page
 *
 * Shows what is playing on another device (e.g. the paired phone) through
 * the existing MPRIS IPC bridge: BackendController's MprisManager discovers
 * remote players on the session bus (KDE Connect mirrors phone media there
 * as org.mpris.MediaPlayer2.kdeconnect.*).
 *
 * Layout follows the app's detail pages (AlbumDetailPage hero + section
 * list) and the Now Playing panel (shared ProgressWave, ghost transport
 * buttons, accent-filled primary action) so the page reads as part of the
 * library rather than a settings form. Reached from the "Mobile" row
 * above Appearance in the left sidebar (page id "mobile"; the legacy
 * "bluetooth" id is still accepted as an alias).
 */

#pragma once

#include <gtk/gtk.h>
#include <memory>
#include <string>
#include <vector>

#include "ui/components/LibraryPage.hpp"

namespace lollypop {

class MainWindow;
class ILibraryService;
class MprisManager;
struct MprisPlayerInfo;
struct MprisTrackEntry;
class ArtworkView;
class EmptyState;
class EqualizerIndicator;
class IPlayerService;
class ProgressWave;
class SyncedLyricsView;

class RemotePlayerPage : public LibraryPage {
public:
    RemotePlayerPage(MainWindow* main_window, ILibraryService* library_service);
    ~RemotePlayerPage() override;

    RemotePlayerPage(const RemotePlayerPage&) = delete;
    RemotePlayerPage& operator=(const RemotePlayerPage&) = delete;

    GtkWidget* get_widget() const override { return root_.get(); }
    void refresh() override;
    std::string get_page_id() const override { return "mobile"; }
    std::string palette_artwork_path() const override { return current_artwork_path_; }

private:
    struct WidgetDeleter {
        void operator()(GtkWidget* w) const {
            if (w) g_object_unref(w);
        }
    };

    std::unique_ptr<GtkWidget, WidgetDeleter> root_;
    std::unique_ptr<GtkWidget, WidgetDeleter> content_box_;
    std::unique_ptr<GtkWidget, WidgetDeleter> players_box_;
    std::unique_ptr<GtkWidget, WidgetDeleter> queue_box_;
    std::unique_ptr<GtkWidget, WidgetDeleter> library_box_;
    std::unique_ptr<EmptyState> empty_state_;
    std::unique_ptr<ArtworkView> artwork_view_;
    std::unique_ptr<EqualizerIndicator> hero_equalizer_;
    std::unique_ptr<ProgressWave> progress_wave_;
    std::unique_ptr<SyncedLyricsView> synced_lyrics_view_;

    GtkWidget* volume_scale_ = nullptr;
    GtkWidget* device_label_ = nullptr;
    GtkWidget* device_ping_button_ = nullptr;
    GtkWidget* device_ring_button_ = nullptr;
    GtkWidget* queue_note_label_ = nullptr;
    GtkWidget* library_note_label_ = nullptr;
    GtkWidget* meta_label_ = nullptr;
    GtkWidget* title_label_ = nullptr;
    GtkWidget* artist_label_ = nullptr;
    GtkWidget* album_label_ = nullptr;
    GtkWidget* prev_button_ = nullptr;
    GtkWidget* play_pause_button_ = nullptr;
    GtkWidget* play_pause_image_ = nullptr;
    GtkWidget* play_pause_label_ = nullptr;
    GtkWidget* next_button_ = nullptr;
    GtkWidget* position_label_ = nullptr;
    GtkWidget* duration_label_ = nullptr;
    GtkWidget* shuffle_button_ = nullptr;
    GtkWidget* repeat_button_ = nullptr;
    GtkWidget* loop_button_ = nullptr;
    GtkWidget* lyrics_tab_ = nullptr;
    GtkWidget* queue_tab_ = nullptr;
    GtkWidget* library_tab_ = nullptr;
    GtkWidget* tab_content_stack_ = nullptr;

    MainWindow* main_window_;
    ILibraryService* library_service_;

    guint poll_source_id_ = 0;
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);

    std::string players_signature_;
    std::string current_artwork_path_;
    bool play_pause_is_playing_ = false;
    bool play_pause_state_set_ = false;
    bool updating_modes_ = false;
    bool has_lyrics_ = false;
    int active_tab_ = 0;  // 0 = Lyrics, 1 = Queue, 2 = Library
    bool volume_adjusting_ = false;
    bool volume_updating_ = false;
    bool device_reachable_ = false;
    std::string device_signature_;
    std::string current_art_url_;
    std::string pending_art_url_;
    std::vector<MprisPlayerInfo> history_;
    std::vector<MprisTrackEntry> tracklist_;
    bool tracklist_supported_ = false;
    std::string lyrics_key_;

    void setup_ui();
    void create_tabs();
    void show_active_tab();
    void set_remote_lyrics(const std::string& lyrics);
    void request_lyrics_for_remote_track(const MprisPlayerInfo& info);
    MprisManager* mpris_manager() const;
    void update_from_bridge();
    void rebuild_player_rows(const std::vector<MprisPlayerInfo>& players,
                             const std::string& active_name);
    void update_play_pause_button(bool playing);
    void rebuild_queue_tab(const MprisPlayerInfo& info);
    void rebuild_library_tab(const MprisPlayerInfo& info);
    void update_device_strip();
    std::string request_remote_artwork(const std::string& url);
    void on_art_download_finished(const std::string& url,
                                  const std::string& path, bool ok);
    IPlayerService* player_service() const;

    static gboolean on_poll_tick(gpointer user_data);
    static void on_prev_clicked(GtkButton* button, gpointer user_data);
    static void on_play_pause_clicked(GtkButton* button, gpointer user_data);
    static void on_next_clicked(GtkButton* button, gpointer user_data);
    static void on_player_row_activated(GtkListBox* list_box, GtkListBoxRow* row,
                                        gpointer user_data);
    static void on_shuffle_toggled(GtkToggleButton* button, gpointer user_data);
    static void on_repeat_toggled(GtkToggleButton* button, gpointer user_data);
    static void on_loop_toggled(GtkToggleButton* button, gpointer user_data);
    static void on_lyrics_tab_clicked(GtkButton* button, gpointer user_data);
    static void on_queue_tab_clicked(GtkButton* button, gpointer user_data);
    static void on_library_tab_clicked(GtkButton* button, gpointer user_data);
    static void on_queue_row_activated(GtkListBox* list_box, GtkListBoxRow* row,
                                       gpointer user_data);
    static void on_library_row_activated(GtkListBox* list_box, GtkListBoxRow* row,
                                         gpointer user_data);
    static void on_volume_value_changed(GtkRange* range, gpointer user_data);
    static gboolean on_volume_press(GtkWidget* widget, GdkEvent* event,
                                    gpointer user_data);
    static gboolean on_volume_release(GtkWidget* widget, GdkEvent* event,
                                      gpointer user_data);
    static void on_ping_clicked(GtkButton* button, gpointer user_data);
    static void on_ring_clicked(GtkButton* button, gpointer user_data);
    static void on_art_download_done(GObject* source, GAsyncResult* result,
                                     gpointer user_data);
};

} // namespace lollypop
