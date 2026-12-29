/**
 * Lollypop C++ - SearchResultsPage.BrowseNavigator.cpp
 * Browse setup/modes, album/genre subpages, async browse loader & row chunking.
 */

#include "ui/pages/SearchResultsPage.hpp"
#include "SearchResultsPage.BrowseNavigator.hpp"
#include "SearchResultsPage.SearchQueryState.hpp"
#include "SearchResultsPage.SortColumns.hpp"
#include "main_window.hpp"
#include "controller.hpp"
#include "services/IPlayerService.hpp"
#include "ui/components/TrackRow.hpp"
#include "ui/components/AppleAlbumTile.hpp"
#include "ui/components/AppleArtistTile.hpp"
#include "ui/components/PlaylistDialogs.hpp"
#include "util/safe_gtk.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <gtk/gtk.h>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <utility>
#include <vector>

namespace lollypop {

using namespace search_detail;

void SearchResultsPage::setup_browse() {
    browse_page_.reset(gtk_box_new(GTK_ORIENTATION_VERTICAL, 24));
    g_object_ref_sink(browse_page_.get());
    gtk_widget_add_css_class(browse_page_.get(), "search-browse-page");
    gtk_widget_set_margin_start(browse_page_.get(), 24);
    gtk_widget_set_margin_end(browse_page_.get(), 24);
    gtk_widget_set_margin_top(browse_page_.get(), 24);
    gtk_widget_set_margin_bottom(browse_page_.get(), 24);
    gtk_widget_set_hexpand(browse_page_.get(), TRUE);
    gtk_widget_set_visible(browse_page_.get(), TRUE);

    auto make_section = [this](const char* title, BrowseMode mode, bool tracks, GtkWidget** out_header = nullptr) {
        GtkWidget* section = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
        gtk_widget_set_hexpand(section, TRUE);
        gtk_widget_set_visible(section, TRUE);

        GtkWidget* header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
        gtk_widget_set_hexpand(header, TRUE);
        gtk_widget_set_visible(header, TRUE);

        GtkWidget* label = gtk_label_new(title);
        gtk_widget_add_css_class(label, "section-title");
        gtk_label_set_xalign(GTK_LABEL(label), 0);
        gtk_widget_set_hexpand(label, TRUE);
        gtk_widget_set_visible(label, TRUE);
        gtk_box_append(GTK_BOX(header), label);

        GtkWidget* button = gtk_button_new_with_label("View all");
        gtk_widget_add_css_class(button, "flat");
        gtk_widget_set_halign(button, GTK_ALIGN_END);
        gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
        g_object_set_data(G_OBJECT(button), "browse-mode",
                          GINT_TO_POINTER(static_cast<int>(mode)));
        g_signal_connect(button, "clicked", G_CALLBACK(+[](GtkButton* button, gpointer data) {
            auto* self = static_cast<SearchResultsPage*>(data);
            auto mode = static_cast<BrowseMode>(
                GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "browse-mode")));
            self->show_browse_mode(mode);
        }), this);
        gtk_widget_set_visible(button, TRUE);
        gtk_box_append(GTK_BOX(header), button);
        gtk_box_append(GTK_BOX(section), header);

        if (tracks && out_header) {
            GtkWidget* columns = create_browse_track_header();
            gtk_widget_set_visible(columns, FALSE);
            gtk_box_append(GTK_BOX(section), columns);
            *out_header = columns;
        }

        GtkWidget* container = tracks ? gtk_list_box_new() : gtk_flow_box_new();
        if (tracks) {
            gtk_list_box_set_selection_mode(GTK_LIST_BOX(container), GTK_SELECTION_NONE);
            gtk_widget_add_css_class(container, "home-track-list");
        } else {
            gtk_widget_add_css_class(container, "home-album-grid");
            gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(container), GTK_SELECTION_NONE);
            gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(container), TRUE);
            gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(container), 2);
            gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(container), 8);
            gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(container), 16);
            gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(container), 16);
            gtk_widget_set_halign(container, GTK_ALIGN_FILL);
        }
        gtk_widget_set_hexpand(container, TRUE);
        gtk_widget_set_visible(container, TRUE);
        gtk_box_append(GTK_BOX(section), container);
        gtk_box_append(GTK_BOX(browse_page_.get()), section);
        return container;
    };
    browse_tracks_ = make_section("Recently played music", BrowseMode::RecentTracks, true, &browse_tracks_header_);
    browse_all_music_tracks_ = make_section("All Music", BrowseMode::AllMusic, true, &browse_all_music_header_);
    browse_recent_albums_ = make_section("Recently played albums", BrowseMode::RecentAlbums, false);
    browse_albums_ = make_section("Albums", BrowseMode::Albums, false);
    browse_genres_ = make_section("Genres", BrowseMode::Genres, false);
    browse_artists_ = make_section("Artists", BrowseMode::Artists, false);

    browse_message_ = gtk_label_new("");
    gtk_widget_add_css_class(browse_message_, "dim-label");
    gtk_label_set_xalign(GTK_LABEL(browse_message_), 0);
    gtk_widget_set_visible(browse_message_, TRUE);
    gtk_box_append(GTK_BOX(browse_page_.get()), browse_message_);

    // Back button: shown when in a browse sub-page, returns to Landing (#26).
    browse_back_btn_ = gtk_button_new_with_label("← Back");
    gtk_widget_add_css_class(browse_back_btn_, "flat");
    gtk_widget_set_halign(browse_back_btn_, GTK_ALIGN_START);
    gtk_widget_set_valign(browse_back_btn_, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(browse_back_btn_, FALSE);
    g_signal_connect(browse_back_btn_, "clicked",
        reinterpret_cast<GCallback>(+[](GtkButton*, gpointer data) {
            auto* self = static_cast<SearchResultsPage*>(data);
            self->show_browse_mode(BrowseMode::Landing);
        }), this);
    gtk_box_append(GTK_BOX(browse_page_.get()), browse_back_btn_);

    // Inline album-tracks view (hidden until an album is clicked)
    setup_album_tracks_page();
}

void SearchResultsPage::show_browse() {
    cancel_debounce();
    cancel_active_search();
    set_search_spinner(false);
    current_query_.clear();
    pending_query_.clear();
    cloud_browse_mode_ = false;
    set_search_entry_text("");
    show_browse_mode(BrowseMode::Landing);
}

void SearchResultsPage::show_browse_mode(BrowseMode mode) {
    cancel_browse_chunking();
    ++current_generation_;
    all_tracks_.clear();
    songs_.clear();
    albums_.clear();
    artists_.clear();
    playlists_.clear();
    genres_.clear();
    browse_mode_ = mode;
    browse_offset_ = 0;
    browse_loading_ = false;
    browse_has_more_ = true;

    // Leave inline album-tracks view when switching to another browse mode.
    if (mode != BrowseMode::AlbumTracks) {
        viewing_album_.reset();
        result_track_ids_.clear();
    }

    safe_list_box_remove_all(GTK_LIST_BOX(browse_tracks_));
    safe_list_box_remove_all(GTK_LIST_BOX(browse_all_music_tracks_));
    safe_flow_box_remove_all(GTK_FLOW_BOX(browse_recent_albums_));
    safe_flow_box_remove_all(GTK_FLOW_BOX(browse_albums_));
    safe_flow_box_remove_all(GTK_FLOW_BOX(browse_genres_));
    safe_flow_box_remove_all(GTK_FLOW_BOX(browse_artists_));
    browse_rows_.clear();
    browse_artwork_index_.clear();
    all_music_tracks_.clear();
    all_music_window_start_ = 0;
    all_music_window_count_ = 0;
    browse_tiles_.clear();
    browse_artist_tiles_.clear();
    for (auto pair : {std::make_pair(browse_tracks_, BrowseMode::RecentTracks),
                      std::make_pair(browse_all_music_tracks_, BrowseMode::AllMusic),
                      std::make_pair(browse_recent_albums_, BrowseMode::RecentAlbums),
                      std::make_pair(browse_albums_, BrowseMode::Albums),
                      std::make_pair(browse_genres_, BrowseMode::Genres),
                      std::make_pair(browse_artists_, BrowseMode::Artists)}) {
        GtkWidget* section = gtk_widget_get_parent(pair.first);
        const bool show = mode == BrowseMode::Landing || mode == pair.second;
        gtk_widget_set_visible(section, show);
        GtkWidget* header = gtk_widget_get_first_child(section);
        GtkWidget* button = gtk_widget_get_last_child(header);
        gtk_widget_set_visible(button, mode == BrowseMode::Landing);
    }
    if (browse_tracks_header_)
        gtk_widget_set_visible(browse_tracks_header_, FALSE);
    if (browse_all_music_header_)
        gtk_widget_set_visible(browse_all_music_header_, mode == BrowseMode::AllMusic);
    gtk_label_set_text(GTK_LABEL(browse_message_), "Loading…");
    if (browse_back_btn_) gtk_widget_set_visible(browse_back_btn_, mode != BrowseMode::Landing);
    set_content(browse_page_.get());
    update_header_expansion();
    load_browse_page();
}

void SearchResultsPage::setup_album_tracks_page() {
    album_tracks_page_.reset(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0));
    g_object_ref_sink(album_tracks_page_.get());
    gtk_widget_add_css_class(album_tracks_page_.get(), "search-album-tracks-page");
    gtk_widget_set_hexpand(album_tracks_page_.get(), TRUE);
    gtk_widget_set_vexpand(album_tracks_page_.get(), TRUE);
    gtk_widget_set_visible(album_tracks_page_.get(), FALSE);
    gtk_box_append(GTK_BOX(content_area_.get()), album_tracks_page_.get());

    // Header: back button + album title
    GtkWidget* header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_add_css_class(header, "search-album-tracks-header");
    gtk_widget_set_hexpand(header, TRUE);
    gtk_widget_set_margin_start(header, 24);
    gtk_widget_set_margin_end(header, 24);
    gtk_widget_set_margin_top(header, 16);
    gtk_widget_set_margin_bottom(header, 8);
    gtk_widget_set_visible(header, TRUE);
    gtk_box_append(GTK_BOX(album_tracks_page_.get()), header);

    album_tracks_back_btn_ = gtk_button_new_with_label("Back");
    gtk_widget_add_css_class(album_tracks_back_btn_, "search-album-tracks-back");
    gtk_button_set_has_frame(GTK_BUTTON(album_tracks_back_btn_), FALSE);
    gtk_widget_set_halign(album_tracks_back_btn_, GTK_ALIGN_START);
    gtk_widget_set_visible(album_tracks_back_btn_, TRUE);
    g_signal_connect(album_tracks_back_btn_, "clicked",
        G_CALLBACK(+[](GtkButton*, gpointer user_data) {
            auto* self = static_cast<SearchResultsPage*>(user_data);
            self->go_back_to_search_results();
        }), this);
    gtk_box_append(GTK_BOX(header), album_tracks_back_btn_);

    album_tracks_title_ = gtk_label_new("");
    gtk_widget_add_css_class(album_tracks_title_, "search-album-tracks-title");
    gtk_label_set_xalign(GTK_LABEL(album_tracks_title_), 0.0);
    gtk_label_set_ellipsize(GTK_LABEL(album_tracks_title_), PANGO_ELLIPSIZE_END);
    gtk_widget_set_hexpand(album_tracks_title_, TRUE);
    gtk_widget_set_visible(album_tracks_title_, TRUE);
    gtk_box_append(GTK_BOX(header), album_tracks_title_);

    // Track list
    album_tracks_list_ = gtk_list_box_new();
    gtk_widget_add_css_class(album_tracks_list_, "search-album-tracks-list");
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(album_tracks_list_), GTK_SELECTION_NONE);
    gtk_widget_set_hexpand(album_tracks_list_, TRUE);
    gtk_widget_set_vexpand(album_tracks_list_, TRUE);
    gtk_widget_set_visible(album_tracks_list_, TRUE);
    gtk_box_append(GTK_BOX(album_tracks_page_.get()), album_tracks_list_);
}

void SearchResultsPage::show_album_tracks(const Album& album) {
    // Save the current result track IDs so we can restore them when going back.
    saved_result_track_ids_ = result_track_ids_;

    viewing_tracks_.reset();
    viewing_album_ = album;
    result_track_ids_ = album.track_ids;

    // Remember which browse sub-page we came from so "Back" returns there
    // instead of always dumping the user at the Landing (#27).
    if (current_query_.empty()) {
        browse_return_mode_ = browse_mode_;
    }

    if (album_tracks_title_) {
        gtk_label_set_text(GTK_LABEL(album_tracks_title_), album.title.c_str());
    }

    render_album_tracks(album);
    set_content(album_tracks_page_.get());
    update_header_expansion();
}

void SearchResultsPage::go_back_to_search_results() {
    ++current_generation_;
    viewing_album_.reset();
    viewing_tracks_.reset();

    // Restore the result track IDs that were active before entering album view.
    result_track_ids_ = std::move(saved_result_track_ids_);
    saved_result_track_ids_.clear();

    if (!current_query_.empty()) {
        // Return to search results stack
        set_content(stack_.get());
        switch (config_.scope) {
            case SearchScope::Songs:
                show_section(SearchSectionType::Songs);
                break;
            case SearchScope::Albums:
                show_section(SearchSectionType::Albums);
                break;
            case SearchScope::Artists:
                show_section(SearchSectionType::Artists);
                break;
            case SearchScope::Playlists:
                show_section(SearchSectionType::Playlists);
                break;
            case SearchScope::Genres:
                show_section(SearchSectionType::Genres);
                break;
            case SearchScope::All:
            default:
                show_section(SearchSectionType::Songs);
                break;
        }
    } else {
        // Return to the browse sub-page we came from (preserve scroll, no
        // refetch). Null-safe: bail out if any widget is missing.
        auto section_widgets = {
            std::make_pair(browse_tracks_, BrowseMode::RecentTracks),
            std::make_pair(browse_all_music_tracks_, BrowseMode::AllMusic),
            std::make_pair(browse_recent_albums_, BrowseMode::RecentAlbums),
            std::make_pair(browse_albums_, BrowseMode::Albums),
            std::make_pair(browse_genres_, BrowseMode::Genres),
            std::make_pair(browse_artists_, BrowseMode::Artists),
        };

        BrowseMode target = browse_return_mode_;
        // If returning to Landing (or unknown), show all sections.
        const bool landing = (target == BrowseMode::Landing);
        bool target_found = landing;

        for (const auto& [widget, mode] : section_widgets) {
            if (!widget) continue;
            GtkWidget* section = gtk_widget_get_parent(widget);
            if (!section) continue;
            bool show = landing || (mode == target);
            gtk_widget_set_visible(section, show);
            if (!landing && show) target_found = true;

            GtkWidget* header = gtk_widget_get_first_child(section);
            GtkWidget* button = header ? gtk_widget_get_last_child(header) : nullptr;
            // "View all"/"More" buttons visible only on Landing.
            if (button) gtk_widget_set_visible(button, landing ? TRUE : FALSE);
        }
        // Fall back to Landing if the remembered sub-page widget is missing.
        if (!target_found) {
            target = BrowseMode::Landing;
            for (const auto& [widget, mode] : section_widgets) {
                if (!widget) continue;
                GtkWidget* section = gtk_widget_get_parent(widget);
                if (!section) continue;
                gtk_widget_set_visible(section, TRUE);
                GtkWidget* header = gtk_widget_get_first_child(section);
                GtkWidget* button = header ? gtk_widget_get_last_child(header) : nullptr;
                if (button) gtk_widget_set_visible(button, TRUE);
            }
        }
        browse_mode_ = target;
        if (browse_tracks_header_)
            gtk_widget_set_visible(browse_tracks_header_, FALSE);
        if (browse_all_music_header_)
            gtk_widget_set_visible(browse_all_music_header_, browse_mode_ == BrowseMode::AllMusic);

        if (browse_back_btn_) gtk_widget_set_visible(browse_back_btn_, target != BrowseMode::Landing);
        if (browse_message_) gtk_label_set_text(GTK_LABEL(browse_message_), "");
        set_content(browse_page_.get());
    }
    update_header_expansion();
}

void SearchResultsPage::render_album_tracks(const Album& album) {
    if (!album_tracks_list_) return;

    safe_list_box_remove_all(GTK_LIST_BOX(album_tracks_list_));
    album_track_rows_.clear();

    std::vector<Track> tracks;
    if (viewing_tracks_) {
        tracks = *viewing_tracks_;
    } else if (library_service_) {
        tracks = library_service_->get_tracks_by_ids(album.track_ids);
    }

    // Fallback: build minimal Track stubs so the list isn't blank when the
    // library service can't resolve the IDs (e.g. remote-only tracks).
    if (tracks.empty() && !album.track_ids.empty()) {
        for (size_t i = 0; i < album.track_ids.size(); ++i) {
            Track t;
            t.id = album.track_ids[i];
            t.title = "";
            t.artist = album.artist;
            t.album = album.title;
            t.artwork_path = album.artwork_path;
            t.track_number = static_cast<int>(i + 1);
            tracks.push_back(t);
        }
    }

    // Remove any previously shown "No tracks" message to avoid duplicates (#27).
    if (album_tracks_no_tracks_msg_) {
        gtk_widget_unparent(album_tracks_no_tracks_msg_);
        album_tracks_no_tracks_msg_ = nullptr;
    }

    for (size_t i = 0; i < tracks.size(); ++i) {
        const Track& track = tracks[i];

        TrackRowOptions options;
        options.show_track_number = false;
        options.show_album = true;
        options.show_duration = true;
        options.show_favourite = true;

        auto row = std::make_unique<TrackRow>(main_window_, track,
                                               static_cast<int>(i + 1), options);

        // Pass the track's own ID so the correct track plays even if
        // get_tracks_by_ids returned a different order than album.track_ids (#28).
        row->set_play_callback([this, i](const Track& t) {
            on_track_played(t, i);
        });
        row->set_like_callback([this](const Track& t, bool liked) {
            on_track_liked(t, liked);
        });

        // Insert-time cache check: show already-cached remote artwork immediately.
        if (backend_controller_ && !track.artwork_sha256.empty() && track.artwork_path.empty()) {
            if (auto* rs = backend_controller_->get_remote_service()) {
                if (auto* cache = rs->cache()) {
                    if (auto p = cache->cached_path(track.artwork_sha256)) {
                        row->refresh_artwork(track.artwork_sha256, *p);
                    }
                }
            }
        }

        GtkWidget* w = row->get_widget();
        safe_list_box_append(GTK_LIST_BOX(album_tracks_list_), w);
        album_track_rows_.push_back(std::move(row));
    }

    if (tracks.empty()) {
        GtkWidget* msg = gtk_label_new("No tracks available for this album");
        gtk_widget_add_css_class(msg, "dim-label");
        gtk_label_set_xalign(GTK_LABEL(msg), 0.5);
        gtk_widget_set_margin_top(msg, 48);
        gtk_widget_set_halign(msg, GTK_ALIGN_CENTER);
        gtk_widget_set_visible(msg, TRUE);
        gtk_box_append(GTK_BOX(album_tracks_page_.get()), msg);
        album_tracks_no_tracks_msg_ = msg;
    }
}

void SearchResultsPage::show_genre_tracks(const std::string& genre) {
    if (genre.empty() || !main_window_) return;
    ++current_generation_;
    cancel_browse_chunking();
    saved_result_track_ids_ = result_track_ids_;
    if (current_query_.empty()) browse_return_mode_ = browse_mode_;

    viewing_tracks_.reset();
    Album header;
    header.title = genre;
    header.artist = "Genre";
    viewing_album_ = header;
    if (album_tracks_title_)
        gtk_label_set_text(GTK_LABEL(album_tracks_title_), (genre + " songs").c_str());
    safe_list_box_remove_all(GTK_LIST_BOX(album_tracks_list_));
    album_track_rows_.clear();
    set_content(album_tracks_page_.get());
    update_header_expansion();

    auto alive = alive_;
    auto* self = this;
    auto* remote_service = backend_controller_ ? backend_controller_->get_remote_service() : nullptr;
    const auto generation = current_generation_;
    std::thread([alive, self, remote_service, generation, genre]() {
        auto* p = new GenreTracksPayload{alive, self, generation, genre, {}};
        if (remote_service) {
            std::lock_guard<std::mutex> lock(g_search_mutex);
            // Page through every remote track carrying this genre metadata.
            for (int offset = 0; *alive; offset += 50) {
                auto page = remote_service->get_remote_tracks_by_genre(
                    genre, 50, offset, /*prefetch_art=*/true);
                if (page.empty()) break;
                p->tracks.insert(p->tracks.end(), page.begin(), page.end());
                if (page.size() < 50) break;
            }
        }
        g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, +[](gpointer data) -> gboolean {
            auto* p = static_cast<GenreTracksPayload*>(data);
            if (!*p->alive || p->generation != p->page->current_generation_)
                return G_SOURCE_REMOVE;
            auto* self = p->page;
            self->viewing_tracks_ = std::move(p->tracks);
            self->result_track_ids_.clear();
            for (const auto& t : *self->viewing_tracks_)
                self->result_track_ids_.push_back(t.id);
            if (self->viewing_album_) {
                self->viewing_album_->track_ids = self->result_track_ids_;
                self->render_album_tracks(*self->viewing_album_);
            }
            return G_SOURCE_REMOVE;
        }, p, +[](gpointer d) { delete static_cast<GenreTracksPayload*>(d); });
    }).detach();
}

bool SearchResultsPage::sort_all_music_in_place() {
    if (browse_mode_ != BrowseMode::AllMusic || all_music_tracks_.empty())
        return false;

    sort_tracks_for_column(all_music_tracks_, config_.sort_column,
                           config_.sort_ascending);
    result_track_ids_.clear();
    result_track_ids_.reserve(all_music_tracks_.size());
    for (const auto& track : all_music_tracks_)
        result_track_ids_.push_back(track.id);

    rebuild_all_music_window(all_music_window_start_);
    return true;
}

void SearchResultsPage::rebuild_all_music_window(size_t start) {
    if (browse_mode_ != BrowseMode::AllMusic) return;
    if (all_music_tracks_.empty()) {
        safe_list_box_remove_all(GTK_LIST_BOX(browse_all_music_tracks_));
        browse_rows_.clear();
        browse_artwork_index_.clear();
        all_music_window_start_ = 0;
        all_music_window_count_ = 0;
        return;
    }

    constexpr size_t kDefaultWindowRows = 80;
    size_t window_rows = kDefaultWindowRows;
    if (const char* env = g_getenv("LOLLYPOP_ALL_MUSIC_WINDOW")) {
        char* end = nullptr;
        long v = std::strtol(env, &end, 10);
        if (end && *end == '\0' && v >= 20) window_rows = static_cast<size_t>(v);
    }
    window_rows = std::min(window_rows, all_music_tracks_.size());
    if (start + window_rows > all_music_tracks_.size()) {
        start = all_music_tracks_.size() - window_rows;
    }
    if (start == all_music_window_start_ && browse_rows_.size() == window_rows &&
        !browse_rows_.empty() && browse_rows_[0] &&
        all_music_tracks_[start].id == browse_rows_[0]->track().id) {
        return;
    }

    all_music_window_start_ = start;
    all_music_window_count_ = window_rows;
    int row_height = 56;
    if (!browse_rows_.empty() && browse_rows_[0] && browse_rows_[0]->get_widget()) {
        const int h = gtk_widget_get_height(browse_rows_[0]->get_widget());
        if (h > 0) row_height = h;
    } else if (GTK_IS_WIDGET(browse_all_music_tracks_) &&
               gtk_widget_get_first_child(browse_all_music_tracks_)) {
        const int h = gtk_widget_get_height(gtk_widget_get_first_child(browse_all_music_tracks_));
        if (h > 0) row_height = h;
    }
    safe_list_box_remove_all(GTK_LIST_BOX(browse_all_music_tracks_));
    browse_rows_.clear();
    browse_rows_.reserve(window_rows);
    browse_artwork_index_.clear();

    auto add_spacer = [&](size_t rows) {
        if (rows == 0) return;
        GtkWidget* spacer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        gtk_widget_set_size_request(spacer, -1, static_cast<int>(rows) * row_height);
        gtk_widget_set_visible(spacer, TRUE);
        safe_list_box_append(GTK_LIST_BOX(browse_all_music_tracks_), spacer);
    };
    add_spacer(start);

    TrackRowOptions options = make_track_row_options();
    options.show_track_number = false;
    for (size_t i = start; i < start + window_rows; ++i) {
        const auto& track = all_music_tracks_[i];
        auto row = std::make_unique<TrackRow>(main_window_, track,
                                             static_cast<int>(i + 1), options);
        row->set_play_callback([this](const Track& t) { on_track_played(t, 0); });
        row->set_like_callback([this](const Track& t, bool liked) {
            on_track_liked(t, liked);
        });
        if (backend_controller_ && !track.artwork_sha256.empty() &&
            track.artwork_path.empty()) {
            if (auto* rs = backend_controller_->get_remote_service()) {
                if (auto cached = rs->request_artwork(track.artwork_sha256);
                    !cached.empty()) {
                    row->refresh_artwork(track.artwork_sha256, cached);
                }
            }
        }
        safe_list_box_append(GTK_LIST_BOX(browse_all_music_tracks_),
                             row->get_widget());
        browse_rows_.push_back(std::move(row));
    }
    add_spacer(all_music_tracks_.size() - (start + window_rows));
    rebuild_browse_artwork_index();
}

void SearchResultsPage::update_all_music_window(GtkAdjustment* adjustment) {
    if (!adjustment || browse_mode_ != BrowseMode::AllMusic ||
        all_music_tracks_.empty() || all_music_window_count_ == 0)
        return;

    const double page = std::max(1.0, gtk_adjustment_get_page_size(adjustment));
    const double row_h = std::max(1.0,
        gtk_adjustment_get_upper(adjustment) / std::max<size_t>(1, all_music_tracks_.size()));
    const size_t approx_row = static_cast<size_t>(
        std::max(0.0, gtk_adjustment_get_value(adjustment)) / row_h);
    const size_t half = all_music_window_count_ / 2;
    size_t target = approx_row > half ? approx_row - half : 0;
    if (all_music_window_start_ + all_music_window_count_ < approx_row) {
        target = approx_row - (all_music_window_count_ / 4);
    }
    rebuild_all_music_window(target);
}

void SearchResultsPage::rebuild_browse_artwork_index() {
    browse_artwork_index_.clear();
    for (auto& row : browse_rows_) {
        if (!row) continue;
        const std::string sha = row->track().artwork_sha256;
        if (!sha.empty()) browse_artwork_index_[sha].push_back(row.get());
    }
}

void SearchResultsPage::load_browse_page() {
    if (browse_loading_ || browse_chunking_ || !browse_has_more_) return;
    // The search page is cloud-specific: browse the remote catalogue.
    if (!backend_controller_) {
        show_cloud_empty_state("Cloud library not configured");
        return;
    }
    auto* remote_service = backend_controller_->get_remote_service();
    if (!remote_service) {
        show_cloud_empty_state("Cloud library not available (remote service not initialized)");
        return;
    }
    if (!remote_service->enabled()) {
        show_cloud_empty_state("Cloud library is disabled in settings");
        return;
    }
    if (!remote_service->catalogue() || !remote_service->catalogue()->has_snapshot()) {
        show_cloud_empty_state("Cloud catalogue not synced yet (check remote settings/refresh)");
        return;
    }
    browse_loading_ = true;
    const auto mode = browse_mode_;
    const int offset = static_cast<int>(browse_offset_);
    // Landing shows a small preview (5 tracks, 5 albums per row). View all
    // pages fetch 40 at a time and pull further pages on scroll.
    const int limit = mode == BrowseMode::Landing ? 5 : 40;
    const auto generation = current_generation_;
    const auto sort_column = config_.sort_column;
    const bool sort_ascending = config_.sort_ascending;
    auto alive = alive_;
    auto* self = this;
    std::thread([alive, remote_service, self, mode, offset, limit, generation,
                 sort_column, sort_ascending]() {
        auto* p = new BrowsePayload{alive, self, generation, static_cast<int>(mode), limit,
                                    {}, {}, {}, {}, {}, false};
        {
            // The page destructor waits for database users before the service is destroyed.
            std::lock_guard<std::mutex> lock(g_search_mutex);
            if (!*alive) { delete p; return; }
            if (mode == BrowseMode::Landing || mode == BrowseMode::RecentTracks) {
                p->tracks = remote_service->get_recently_played_remote_tracks(
                    limit, offset, true);
            } else if (mode == BrowseMode::AllMusic) {
                // Load the whole remote catalogue in small pages, then sort the
                // combined list once. Sorting only a 40-track page makes genres
                // and other columns patchy across the rest of the catalogue.
                // Artwork is enqueued later per rendered row chunk, not here.
                constexpr int kAllMusicPageSize = 40;
                int page_offset = offset;
                while (*alive) {
                    auto page = remote_service->get_all_remote_tracks(
                        kAllMusicPageSize, /*prefetch_art=*/false, {}, page_offset);
                    if (page.empty()) break;
                    const size_t page_size = page.size();
                    p->tracks.insert(p->tracks.end(),
                                     std::make_move_iterator(page.begin()),
                                     std::make_move_iterator(page.end()));
                    if (page_size < static_cast<size_t>(kAllMusicPageSize)) break;
                    page_offset += static_cast<int>(page_size);
                }
                if (*alive) {
                    sort_tracks_for_column(p->tracks, sort_column, sort_ascending);
                    p->all_music_complete = true;
                }
            }
            if (mode == BrowseMode::Landing || mode == BrowseMode::RecentAlbums)
                p->recent_albums = remote_service->get_recently_played_remote_album_page(
                    limit, offset);
            if (mode == BrowseMode::Landing || mode == BrowseMode::Albums)
                p->albums = remote_service->get_remote_album_page(limit, offset);
            if (mode == BrowseMode::Landing || mode == BrowseMode::Genres)
                p->genres = remote_service->get_remote_genre_page(limit, offset);
            if (mode == BrowseMode::Landing || mode == BrowseMode::Artists)
                p->artists = remote_service->get_remote_artist_page(limit, offset);
        }
        g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, +[](gpointer data) -> gboolean {
            auto* p = static_cast<BrowsePayload*>(data);
            if (!*p->alive || p->generation != p->page->current_generation_) return G_SOURCE_REMOVE;
            auto* self = p->page;
            const auto mode = static_cast<BrowseMode>(p->mode);
            const size_t count = mode == BrowseMode::RecentTracks ? p->tracks.size() :
                                 mode == BrowseMode::AllMusic ? p->tracks.size() :
                                 mode == BrowseMode::RecentAlbums ? p->recent_albums.size() :
                                 mode == BrowseMode::Genres ? p->genres.size() :
                                 mode == BrowseMode::Artists ? p->artists.size() : p->albums.size();
            self->browse_loading_ = false;
            // Only View all lists page; Landing stays a fixed 5-item preview.
            // AllMusic loads the entire catalogue up front and sorts in place.
            self->browse_has_more_ = !p->all_music_complete &&
                                     mode != BrowseMode::Landing &&
                                     count == static_cast<size_t>(p->limit);
            self->browse_offset_ += count;
            if (p->all_music_complete)
                self->all_music_tracks_ = p->tracks;
            for (const auto& track : p->tracks) self->result_track_ids_.push_back(track.id);
            if (mode == BrowseMode::AllMusic && p->all_music_complete) {
                self->cancel_browse_chunking();
                self->all_music_window_start_ = 0;
                self->all_music_window_count_ = 0;
                self->rebuild_all_music_window(0);
                gtk_label_set_text(GTK_LABEL(self->browse_message_),
                    self->all_music_tracks_.empty() ? "No music in the cloud library" : "");
                return G_SOURCE_REMOVE;
            }
            // Track rows are created incrementally (after albums) across idle
            // callbacks so the GTK main loop stays responsive while a page of
            // up to 40 TrackRow widgets loads.
            self->cancel_browse_chunking();
            self->browse_pending_mode_ = mode;
            self->browse_pending_tracks_ = std::move(p->tracks);
            self->browse_pending_index_ = 0;
            self->browse_chunking_ = !self->browse_pending_tracks_.empty();
            auto add_albums = [self](GtkWidget* grid, const std::vector<Album>& albums) {
                for (const auto& album : albums) {
                    auto tile = std::make_unique<AppleAlbumTile>(album, 300, true, true);
                    tile->set_favorite(album.favorite);
                    tile->set_play_callback([self](const Album& a) { self->on_album_played(a); });
                    tile->set_play_toggle_callback([self](const Album& a) { self->on_album_play_toggled(a); });
                    tile->set_click_callback([self](const Album& a) { self->on_album_clicked(a); });
                    auto* tile_ptr = tile.get();
                    auto favorite = std::make_shared<bool>(album.favorite);
                    tile->set_favorite_toggle_callback([self, tile_ptr, favorite](const Album& a) {
                        if (!self->library_service_) return;
                        self->library_service_->toggle_favorite_album(a.id);
                        *favorite = !*favorite;
                        tile_ptr->set_favorite(*favorite);
                    });
                    safe_flow_box_append(GTK_FLOW_BOX(grid), tile->get_widget());
                    self->browse_tiles_.push_back(std::move(tile));
                }
            };
            add_albums(self->browse_recent_albums_, p->recent_albums);
            add_albums(self->browse_albums_, p->albums);
            for (const auto& genre : p->genres) {
                auto tile = std::make_unique<AppleAlbumTile>(genre, 300, false, true);
                tile->set_play_callback([self](const Album& a) { self->on_genre_played(a); });
                tile->set_play_toggle_callback([self](const Album& a) { self->on_genre_play_toggled(a); });
                tile->set_click_callback([self](const Album& a) { self->on_genre_clicked(a); });
                safe_flow_box_append(GTK_FLOW_BOX(self->browse_genres_), tile->get_widget());
                self->browse_tiles_.push_back(std::move(tile));
            }
            auto add_artists = [self](GtkWidget* grid, const std::vector<Artist>& artists) {
                for (const auto& artist : artists) {
                    auto tile = std::make_unique<AppleArtistTile>(artist, 300);
                    tile->set_play_callback([self](const Artist& a) { self->on_artist_played(a); });
                    tile->set_play_toggle_callback([self](const Artist& a) { self->on_artist_play_toggled(a); });
                    tile->set_click_callback([self](const Artist& a) { self->on_artist_clicked(a); });
                    tile->set_artist_action_callback([self](const Artist& a, const char* action) {
                        if (!self->main_window_) return;
                        IPlayerService* backend = self->main_window_->get_backend();
                        if (!backend) return;
                        if (std::strcmp(action, "play") == 0) {
                            self->on_artist_played(a);
                        } else if (std::strcmp(action, "shuffle") == 0) {
                            if (self->library_service_) {
                                auto tracks = self->library_service_->get_tracks_by_artist(a.name);
                                std::vector<std::string> ids;
                                for (const auto& track : tracks) ids.push_back(track.id);
                                std::random_device rd;
                                std::mt19937 g(rd());
                                std::shuffle(ids.begin(), ids.end(), g);
                                if (!ids.empty()) backend->play_tracks(ids, 0);
                            }
                        } else if (std::strcmp(action, "add_to_queue") == 0) {
                            if (self->library_service_) {
                                for (const auto& track : self->library_service_->get_tracks_by_artist(a.name))
                                    backend->enqueue_track(track.id, false);
                            }
                        } else if (std::strcmp(action, "add_to_playlist") == 0) {
                            if (self->library_service_) {
                                auto tracks = self->library_service_->get_tracks_by_artist(a.name);
                                std::vector<std::string> ids;
                                for (const auto& track : tracks) ids.push_back(track.id);
                                playlist_dialogs::show_add_to_playlist_dialog(
                                    self->main_window_->get_window(), self->library_service_, ids);
                            }
                        }
                    });
                    safe_flow_box_append(GTK_FLOW_BOX(grid), tile->get_widget());
                    self->browse_artist_tiles_.push_back(std::move(tile));
                }
            };
            add_artists(self->browse_artists_, p->artists);
            if (self->browse_chunking_) {
                // Schedule the first chunk; it reschedules itself until done.
                auto* chunk = new BrowseChunkPayload{self->alive_, self, p->generation};
                self->browse_chunk_source_id_ = g_idle_add_full(
                    G_PRIORITY_DEFAULT_IDLE,
                    +[](gpointer d) -> gboolean {
                        return SearchResultsPage::browse_create_rows_chunk(d);
                    },
                    chunk, +[](gpointer d) { delete static_cast<BrowseChunkPayload*>(d); });
                return G_SOURCE_REMOVE;
            }
            const bool empty = self->browse_rows_.empty() && self->browse_tiles_.empty() &&
                               self->browse_artist_tiles_.empty();
            gtk_label_set_text(GTK_LABEL(self->browse_message_), empty ?
                (mode == BrowseMode::Albums ? "No albums in the cloud library"
                 : mode == BrowseMode::Genres ? "No genres in the cloud library"
                 : mode == BrowseMode::Artists ? "No artists in the cloud library"
                 : mode == BrowseMode::AllMusic ? "No music in the cloud library"
                                                : "Nothing played recently") : "");
            return G_SOURCE_REMOVE;
        }, p, +[](gpointer data) { delete static_cast<BrowsePayload*>(data); });
    }).detach();
}

gboolean SearchResultsPage::browse_create_rows_chunk(gpointer data) {
    auto* p = static_cast<BrowseChunkPayload*>(data);
    // Abort without touching the page if it was destroyed.
    if (!*p->alive) return G_SOURCE_REMOVE;
    auto* self = p->page;
    self->browse_chunk_source_id_ = 0;
    // A newer navigation superseded this chunk; leave its state alone.
    if (p->generation != self->current_generation_) return G_SOURCE_REMOVE;
    if (self->browse_pending_index_ >= self->browse_pending_tracks_.size()) {
        self->cancel_browse_chunking();
        return G_SOURCE_REMOVE;
    }
    constexpr size_t kChunkSize = 8;
    const auto mode = self->browse_pending_mode_;
    TrackRowOptions options = self->make_track_row_options();
    options.show_track_number = false;
    size_t end = std::min(self->browse_pending_index_ + kChunkSize,
                          self->browse_pending_tracks_.size());
    int artwork_budget = kChunkSize;
    for (size_t i = self->browse_pending_index_; i < end; ++i) {
        const auto& track = self->browse_pending_tracks_[i];
        auto row = std::make_unique<TrackRow>(self->main_window_, track,
            static_cast<int>(self->browse_rows_.size() + 1), options);
        const size_t index = self->browse_rows_.size();
        row->set_play_callback([self, index](const Track& t) { self->on_track_played(t, index); });
        row->set_like_callback([self](const Track& t, bool liked) { self->on_track_liked(t, liked); });

        // Artwork loads per rendered chunk, not for the whole catalogue at once.
        // Rows start with the ArtworkView placeholder; ready art fills them via
        // on_artwork_ready by sha256.
        if (artwork_budget > 0 && self->backend_controller_ &&
            !track.artwork_sha256.empty() && track.artwork_path.empty()) {
            if (auto* rs = self->backend_controller_->get_remote_service()) {
                if (auto cached = rs->request_artwork(track.artwork_sha256); !cached.empty()) {
                    row->refresh_artwork(track.artwork_sha256, cached);
                }
                --artwork_budget;
            }
        }

        safe_list_box_append(mode == BrowseMode::AllMusic ?
            GTK_LIST_BOX(self->browse_all_music_tracks_) :
            GTK_LIST_BOX(self->browse_tracks_), row->get_widget());
        self->browse_rows_.push_back(std::move(row));
    }
    self->browse_pending_index_ = end;
    self->rebuild_browse_artwork_index();
    if (self->browse_pending_index_ >= self->browse_pending_tracks_.size()) {
        // Final chunk done: clear pending state and set the empty-state message.
        const bool empty = self->browse_rows_.empty() && self->browse_tiles_.empty() &&
                           self->browse_artist_tiles_.empty();
        gtk_label_set_text(GTK_LABEL(self->browse_message_), empty ?
            (mode == BrowseMode::Albums ? "No albums in the cloud library"
             : mode == BrowseMode::Genres ? "No genres in the cloud library"
             : mode == BrowseMode::Artists ? "No artists in the cloud library"
             : mode == BrowseMode::AllMusic ? "No music in the cloud library"
                                             : "Nothing played recently") : "");
        self->cancel_browse_chunking();
        return G_SOURCE_REMOVE;
    }
    auto* next = new BrowseChunkPayload{self->alive_, self, p->generation};
    self->browse_chunk_source_id_ = g_idle_add_full(
        G_PRIORITY_DEFAULT_IDLE,
        +[](gpointer d) -> gboolean { return SearchResultsPage::browse_create_rows_chunk(d); },
        next, +[](gpointer d) { delete static_cast<BrowseChunkPayload*>(d); });
    return G_SOURCE_REMOVE;
}

void SearchResultsPage::cancel_browse_chunking() {
    if (browse_chunk_source_id_ != 0) {
        const guint id = browse_chunk_source_id_;
        browse_chunk_source_id_ = 0;
        g_source_remove(id);
    }
    browse_chunking_ = false;
    browse_pending_tracks_.clear();
    browse_pending_index_ = 0;
}

} // namespace lollypop
