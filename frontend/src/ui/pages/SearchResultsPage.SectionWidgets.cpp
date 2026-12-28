/**
 * Lollypop C++ - SearchResultsPage.SectionWidgets.cpp
 * Section stack, empty/loading/header widgets, tile/playlist/genre rendering, lazy-loading scroll, hero & palette.
 */

#include "ui/pages/SearchResultsPage.hpp"
#include "SearchResultsPage.SectionWidgets.hpp"
#include "main_window.hpp"
#include "panels/middle_library.hpp"
#include "services/IPlayerService.hpp"
#include "ui/components/AppleAlbumTile.hpp"
#include "ui/components/AppleArtistTile.hpp"
#include "ui/components/PlaylistItem.hpp"
#include "ui/components/ArtworkView.hpp"
#include "ui/components/PlaylistDialogs.hpp"
#include "ui/theme/ThemeManager.hpp"
#include "util/safe_gtk.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <gtk/gtk.h>
#include <memory>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace lollypop {

// ============================================================================
// LAZY LOADING FOR ALBUM/ARTIST TILES
// ============================================================================

struct ScrollConn {
    std::shared_ptr<std::atomic<bool>> alive;
    SearchResultsPage* page = nullptr;
    SearchResultsPage::SearchSectionType type = SearchResultsPage::SearchSectionType::Songs;
    GtkAdjustment* adjustment = nullptr;
    guint handler_id = 0;
};

// Trampoline for the scrolled-window "value-changed" signal: updates visible
// artwork for the section this connection belongs to.
static void on_scroll_value_changed(GtkAdjustment* adj, gpointer data) {
    auto* conn = static_cast<ScrollConn*>(data);
    if (conn && conn->alive && *conn->alive && conn->page) {
        conn->page->update_visible_artwork_for_section(conn->type);
    }
    (void)adj;
}

// Called when a section's flow-box container is destroyed: release the
// adjustment reference and free the connection record (no leak, no double-free).
static void scroll_container_destroyed(gpointer data, GObject* object) {
    g_object_set_data(object, "scroll-conn", nullptr);
    g_object_set_data(object, "scroll-adjustment", nullptr);
    auto* conn = static_cast<ScrollConn*>(data);
    if (conn) {
        if (conn->adjustment && conn->handler_id != 0) {
            g_signal_handler_disconnect(conn->adjustment, conn->handler_id);
            conn->handler_id = 0;
        }
        if (conn->adjustment) {
            g_object_unref(conn->adjustment);
            conn->adjustment = nullptr;
        }
        delete conn;
    }
    (void)object;
}

// ============================================================================
// STACK & SECTIONS
// ============================================================================
void SearchResultsPage::setup_stack_and_sections() {
    // Section order: All, Songs, Albums, Artists, Playlists, Genres
    // Each gets a page in the stack

    create_section(SearchSectionType::Songs);
    create_section(SearchSectionType::Albums);
    create_section(SearchSectionType::Artists);
    create_section(SearchSectionType::Playlists);
    create_section(SearchSectionType::Genres);

    // "All" scope shows combined view - we'll handle via visibility
    // For now, show Songs as default
    show_section(SearchSectionType::Songs);
}

void SearchResultsPage::create_section(SearchSectionType type) {
    SectionData& section = sections_[static_cast<int>(type)];
    section.type = type;
    section.visible = true;

    GtkWidget* page = nullptr;
    GtkWidget* container = nullptr;

    switch (type) {
        case SearchSectionType::Songs: {
            // ListBox with header columns
            page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
            gtk_widget_set_hexpand(page, TRUE);
            gtk_widget_set_vexpand(page, TRUE);

            // Column header (sticky within this section)
            GtkWidget* columns_header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
            gtk_widget_add_css_class(columns_header, "search-track-columns-header");
            gtk_widget_set_hexpand(columns_header, TRUE);
            gtk_widget_set_visible(columns_header, TRUE);
            // Columns built in setup_track_columns_header()
            section.header = columns_header;
            gtk_box_append(GTK_BOX(page), columns_header);

            // Track list
            container = gtk_list_box_new();
            g_object_ref_sink(container);
            gtk_widget_add_css_class(container, "search-track-list");
            gtk_list_box_set_selection_mode(GTK_LIST_BOX(container), GTK_SELECTION_NONE);
            gtk_widget_set_hexpand(container, TRUE);
            gtk_widget_set_vexpand(container, TRUE);
            gtk_widget_set_visible(container, TRUE);
            gtk_box_append(GTK_BOX(page), container);
            break;
        }

        case SearchSectionType::Albums:
        case SearchSectionType::Artists:
        case SearchSectionType::Playlists:
        case SearchSectionType::Genres: {
            // FlowBox grid
            page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
            gtk_widget_set_hexpand(page, TRUE);
            gtk_widget_set_vexpand(page, TRUE);

            container = gtk_flow_box_new();
            g_object_ref_sink(container);
            gtk_widget_add_css_class(container, "search-results-grid");
            gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(container), FALSE);
            gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(container), 3);
            gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(container), 8);
            gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(container), 20);
            gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(container), 12);
            gtk_widget_set_hexpand(container, TRUE);
            gtk_widget_set_halign(container, GTK_ALIGN_FILL);
            gtk_widget_set_vexpand(container, FALSE);
            gtk_widget_set_visible(container, TRUE);
            gtk_box_append(GTK_BOX(page), container);
            break;
        }
    }

    section.container = container;

    // Per-section empty state
    section.empty_state = create_empty_state_widget(type);
    gtk_widget_set_visible(section.empty_state, FALSE);
    gtk_box_append(GTK_BOX(page), section.empty_state);

    // Per-section loading skeletons
    section.loading_skeleton = create_loading_skeletons_widget(type);
    gtk_widget_set_visible(section.loading_skeleton, FALSE);
    gtk_box_append(GTK_BOX(page), section.loading_skeleton);

    // Add to stack
    const char* page_name = nullptr;
    switch (type) {
        case SearchSectionType::Songs: page_name = "songs"; break;
        case SearchSectionType::Albums: page_name = "albums"; break;
        case SearchSectionType::Artists: page_name = "artists"; break;
        case SearchSectionType::Playlists: page_name = "playlists"; break;
        case SearchSectionType::Genres: page_name = "genres"; break;
    }
    gtk_stack_add_named(GTK_STACK(stack_.get()), page, page_name);
}

void SearchResultsPage::show_section(SearchSectionType type) {
    const char* page_name = nullptr;
    switch (type) {
        case SearchSectionType::Songs: page_name = "songs"; break;
        case SearchSectionType::Albums: page_name = "albums"; break;
        case SearchSectionType::Artists: page_name = "artists"; break;
        case SearchSectionType::Playlists: page_name = "playlists"; break;
        case SearchSectionType::Genres: page_name = "genres"; break;
    }
    if (page_name) gtk_stack_set_visible_child_name(GTK_STACK(stack_.get()), page_name);

    // Update scope pills
    update_scope_pills_for_scope(type);
}

// ============================================================================
// SECTION HELPERS
// ============================================================================
GtkWidget* SearchResultsPage::create_empty_state_widget(SearchSectionType type) {
    const char* icon_name = "system-search-symbolic";
    const char* title = "No results found";
    const char* description = "Try a different search term";

    switch (type) {
        case SearchSectionType::Songs:
            icon_name = "audio-x-generic-symbolic";
            title = "No songs found";
            description = "No tracks match your search";
            break;
        case SearchSectionType::Albums:
            icon_name = "folder-music-symbolic";
            title = "No albums found";
            description = "No albums match your search";
            break;
        case SearchSectionType::Artists:
            icon_name = "avatar-default-symbolic";
            title = "No artists found";
            description = "No artists match your search";
            break;
        case SearchSectionType::Playlists:
            icon_name = "view-list-symbolic";
            title = "No playlists found";
            description = "No playlists match your search";
            break;
        case SearchSectionType::Genres:
            icon_name = "tag-symbolic";
            title = "No genres found";
            description = "No genres match your search";
            break;
    }

    GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 16);
    gtk_widget_add_css_class(box, "empty-state");
    gtk_widget_set_hexpand(box, TRUE);
    gtk_widget_set_vexpand(box, TRUE);
    gtk_widget_set_halign(box, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(box, GTK_ALIGN_CENTER);
    gtk_widget_set_margin_top(box, 48);
    gtk_widget_set_margin_bottom(box, 48);

    GtkWidget* icon = gtk_image_new_from_icon_name(icon_name);
    gtk_widget_add_css_class(icon, "empty-state-icon");
    gtk_image_set_pixel_size(GTK_IMAGE(icon), 64);
    gtk_widget_set_halign(icon, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(icon, TRUE);
    gtk_box_append(GTK_BOX(box), icon);

    GtkWidget* title_label = gtk_label_new(title);
    gtk_widget_add_css_class(title_label, "empty-state-title");
    gtk_label_set_xalign(GTK_LABEL(title_label), 0.5);
    gtk_widget_set_halign(title_label, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(title_label, TRUE);
    gtk_box_append(GTK_BOX(box), title_label);

    GtkWidget* desc_label = gtk_label_new(description);
    gtk_widget_add_css_class(desc_label, "empty-state-description");
    gtk_label_set_xalign(GTK_LABEL(desc_label), 0.5);
    gtk_label_set_wrap(GTK_LABEL(desc_label), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(desc_label), 40);
    gtk_widget_set_halign(desc_label, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(desc_label, TRUE);
    gtk_box_append(GTK_BOX(box), desc_label);

    return box;
}

GtkWidget* SearchResultsPage::create_loading_skeletons_widget(SearchSectionType type) {
    GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 16);
    gtk_widget_add_css_class(box, "search-loading-skeletons");
    gtk_widget_set_hexpand(box, TRUE);
    gtk_widget_set_visible(box, TRUE);

    int count = (type == SearchSectionType::Songs) ? 6 : 8;

    for (int i = 0; i < count; ++i) {
        GtkWidget* skeleton = nullptr;
        if (type == SearchSectionType::Songs) {
            // Track row skeleton
            skeleton = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
            gtk_widget_add_css_class(skeleton, "search-skeleton-row");
            gtk_widget_set_size_request(skeleton, -1, 56);
            gtk_widget_set_margin_start(skeleton, 24);
            gtk_widget_set_margin_end(skeleton, 24);

            GtkWidget* artwork_placeholder = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
            gtk_widget_add_css_class(artwork_placeholder, "search-skeleton-artwork");
            gtk_widget_set_size_request(artwork_placeholder, 40, 40);
            gtk_widget_set_margin_top(artwork_placeholder, 8);
            gtk_widget_set_margin_bottom(artwork_placeholder, 8);
            gtk_widget_set_visible(artwork_placeholder, TRUE);
            gtk_box_append(GTK_BOX(skeleton), artwork_placeholder);

            GtkWidget* text_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
            gtk_widget_set_hexpand(text_box, TRUE);
            gtk_widget_set_visible(text_box, TRUE);
            gtk_box_append(GTK_BOX(skeleton), text_box);

            GtkWidget* line1 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
            gtk_widget_add_css_class(line1, "search-skeleton-text");
            gtk_widget_set_size_request(line1, -1, 16);
            gtk_widget_set_visible(line1, TRUE);
            gtk_box_append(GTK_BOX(text_box), line1);

            GtkWidget* line2 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
            gtk_widget_add_css_class(line2, "search-skeleton-text");
            gtk_widget_set_size_request(line2, 120, 12);
            gtk_widget_set_visible(line2, TRUE);
            gtk_box_append(GTK_BOX(text_box), line2);
        } else {
            // Tile skeleton (album/artist/playlist/genre)
            skeleton = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
            gtk_widget_add_css_class(skeleton, "search-skeleton-tile");
            gtk_widget_set_size_request(skeleton, 180, 180);
            gtk_widget_set_visible(skeleton, TRUE);

            GtkWidget* artwork_placeholder = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
            gtk_widget_add_css_class(artwork_placeholder, "search-skeleton-tile-artwork");
            gtk_widget_set_hexpand(artwork_placeholder, TRUE);
            gtk_widget_set_vexpand(artwork_placeholder, TRUE);
            gtk_widget_set_visible(artwork_placeholder, TRUE);
            gtk_box_append(GTK_BOX(skeleton), artwork_placeholder);

            GtkWidget* text_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
            gtk_widget_set_margin_top(text_box, 8);
            gtk_widget_set_margin_bottom(text_box, 8);
            gtk_widget_set_margin_start(text_box, 10);
            gtk_widget_set_margin_end(text_box, 10);
            gtk_widget_set_visible(text_box, TRUE);
            gtk_box_append(GTK_BOX(skeleton), text_box);

            GtkWidget* line1 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
            gtk_widget_add_css_class(line1, "search-skeleton-text");
            gtk_widget_set_size_request(line1, -1, 14);
            gtk_widget_set_visible(line1, TRUE);
            gtk_box_append(GTK_BOX(text_box), line1);

            GtkWidget* line2 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
            gtk_widget_add_css_class(line2, "search-skeleton-text");
            gtk_widget_set_size_request(line2, -1, 12);
            gtk_widget_set_visible(line2, TRUE);
            gtk_box_append(GTK_BOX(text_box), line2);
        }
        gtk_box_append(GTK_BOX(box), skeleton);
    }

    return box;
}

void SearchResultsPage::create_section_header(SearchSectionType type, const char* title, size_t count) {
    SectionData& section = sections_[static_cast<int>(type)];
    if (!section.header) return;

    // Clear existing header content
    GtkWidget* child = gtk_widget_get_first_child(section.header);
    while (child) {
        GtkWidget* next = gtk_widget_get_next_sibling(child);
        gtk_box_remove(GTK_BOX(section.header), child);
        child = next;
    }

    // Title with count
    GtkWidget* header_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_add_css_class(header_box, "search-section-header");
    gtk_widget_set_margin_start(header_box, 24);
    gtk_widget_set_margin_end(header_box, 24);
    gtk_widget_set_margin_top(header_box, 24);
    gtk_widget_set_margin_bottom(header_box, 12);
    gtk_widget_set_hexpand(header_box, TRUE);
    gtk_widget_set_visible(header_box, TRUE);

    GtkWidget* title_label = gtk_label_new(title);
    gtk_widget_add_css_class(title_label, "search-section-title");
    gtk_label_set_xalign(GTK_LABEL(title_label), 0.0);
    gtk_widget_set_visible(title_label, TRUE);
    gtk_box_append(GTK_BOX(header_box), title_label);

    // Count badge
    char count_str[32];
    snprintf(count_str, sizeof(count_str), "%zu", count);
    GtkWidget* count_label = gtk_label_new(count_str);
    gtk_widget_add_css_class(count_label, "search-section-count");
    gtk_label_set_xalign(GTK_LABEL(count_label), 1.0);
    gtk_widget_set_visible(count_label, TRUE);
    gtk_box_append(GTK_BOX(header_box), count_label);

    // View All button
    GtkWidget* view_all_btn = gtk_button_new_with_label("View All");
    gtk_widget_add_css_class(view_all_btn, "search-section-view-all");
    gtk_button_set_has_frame(GTK_BUTTON(view_all_btn), FALSE);
    gtk_widget_set_visible(view_all_btn, TRUE);

    switch (type) {
        case SearchSectionType::Albums:
            if (on_view_all_albums_) {
                g_signal_connect(view_all_btn, "clicked",
                    G_CALLBACK(+[](GtkButton*, gpointer ud) {
                        auto* self = static_cast<SearchResultsPage*>(ud);
                        if (self->on_view_all_albums_) self->on_view_all_albums_();
                    }), this);
            }
            break;
        case SearchSectionType::Artists:
            if (on_view_all_artists_) {
                g_signal_connect(view_all_btn, "clicked",
                    G_CALLBACK(+[](GtkButton*, gpointer ud) {
                        auto* self = static_cast<SearchResultsPage*>(ud);
                        if (self->on_view_all_artists_) self->on_view_all_artists_();
                    }), this);
            }
            break;
        case SearchSectionType::Songs:
            if (on_view_all_songs_) {
                g_signal_connect(view_all_btn, "clicked",
                    G_CALLBACK(+[](GtkButton*, gpointer ud) {
                        auto* self = static_cast<SearchResultsPage*>(ud);
                        if (self->on_view_all_songs_) self->on_view_all_songs_();
                    }), this);
            }
            break;
        case SearchSectionType::Playlists:
            if (on_view_all_playlists_) {
                g_signal_connect(view_all_btn, "clicked",
                    G_CALLBACK(+[](GtkButton*, gpointer ud) {
                        auto* self = static_cast<SearchResultsPage*>(ud);
                        if (self->on_view_all_playlists_) self->on_view_all_playlists_();
                    }), this);
            }
            break;
        case SearchSectionType::Genres:
            if (on_view_all_genres_) {
                g_signal_connect(view_all_btn, "clicked",
                    G_CALLBACK(+[](GtkButton*, gpointer ud) {
                        auto* self = static_cast<SearchResultsPage*>(ud);
                        if (self->on_view_all_genres_) self->on_view_all_genres_();
                    }), this);
            }
            break;
    }
    gtk_box_append(GTK_BOX(header_box), view_all_btn);

    gtk_box_append(GTK_BOX(section.header), header_box);
}

void SearchResultsPage::clear_section(SearchSectionType type) {
    SectionData& section = sections_[static_cast<int>(type)];
    if (!section.container) return;

    if (GTK_IS_LIST_BOX(section.container)) {
        safe_list_box_remove_all(GTK_LIST_BOX(section.container));
    } else if (GTK_IS_FLOW_BOX(section.container)) {
        safe_flow_box_remove_all(GTK_FLOW_BOX(section.container));
    }

    section.album_tiles.clear();
    section.artist_tiles.clear();
    section.track_rows.clear();
    section.playlist_items.clear();
    section.track_ids.clear();
    section.has_results = false;

    if (section.empty_state) {
        gtk_widget_set_visible(section.empty_state, FALSE);
    }
    if (section.loading_skeleton) {
        gtk_widget_set_visible(section.loading_skeleton, FALSE);
    }
    if (section.container) {
        gtk_widget_set_visible(section.container, TRUE);
    }
}

// ============================================================================
// SECTION RENDERING
// ============================================================================
void SearchResultsPage::render_albums_section(const std::vector<Track>& tracks) {
    SectionData& section = sections_[static_cast<int>(SearchSectionType::Albums)];
    if (!section.visible) return;

    clear_section(SearchSectionType::Albums);

    auto albums = extract_albums_from_tracks(tracks);
    if (albums.empty()) {
        gtk_widget_set_visible(section.empty_state, TRUE);
        gtk_widget_set_visible(section.container, FALSE);
        return;
    }

    gtk_widget_set_visible(section.container, TRUE);
    gtk_widget_set_visible(section.empty_state, FALSE);

    // Create header with count + View All
    create_section_header(SearchSectionType::Albums, "Albums", albums.size());

    // Populate tiles
    populate_album_tiles(SearchSectionType::Albums, albums);

    // Connect scroll lazy-loading
    connect_tile_scroll_lazy_loading(SearchSectionType::Albums);

    section.has_results = true;
}

void SearchResultsPage::populate_album_tiles(SearchSectionType type, const std::vector<Album>& albums) {
    SectionData& section = sections_[static_cast<int>(type)];
    auto* flow_box = GTK_FLOW_BOX(section.container);

    safe_flow_box_remove_all(flow_box);
    section.album_tiles.clear();
    section.album_tiles.reserve(albums.size());

    for (size_t i = 0; i < albums.size(); ++i) {
        const Album& album = albums[i];

        // Create AppleAlbumTile with hover scrim (300px default, will fit to grid)
        auto tile = std::make_unique<AppleAlbumTile>(album, 300, true, true);

        // Callbacks
        tile->set_play_callback([this](const Album& a) {
            on_album_played(a);
        });
        tile->set_click_callback([this](const Album& a) {
            on_album_clicked(a);
        });
        tile->set_play_toggle_callback([this](const Album& a) {
            on_album_play_toggled(a);
        });
        tile->set_favorite_query_callback([this](const Album& a) {
            // Match by real ID first, then by (title, artist) for cloud/synthetic IDs.
            if (favourite_album_ids_.count(a.id) != 0) return true;
            if (library_service_) {
                auto fav_albums = library_service_->get_favourite_albums();
                for (const auto& fa : fav_albums) {
                    if (fa.title == a.title && fa.artist == a.artist) return true;
                }
            }
            return false;
        });
        tile->set_favorite_toggle_callback([this](const Album& a) {
            if (library_service_) {
                library_service_->toggle_favorite_album(a.id);
            }
        });
        tile->set_album_action_callback([this](const Album& a, const char* action) {
            if (!main_window_) return;
            IPlayerService* backend = main_window_->get_backend();
            if (!backend) return;

            if (strcmp(action, "play") == 0) {
                backend->play_tracks(a.track_ids, 0);
            } else if (strcmp(action, "shuffle") == 0) {
                std::vector<std::string> shuffled = a.track_ids;
                std::random_device rd;
                std::mt19937 g(rd());
                std::shuffle(shuffled.begin(), shuffled.end(), g);
                backend->play_tracks(shuffled, 0);
            } else if (strcmp(action, "add_to_queue") == 0) {
                for (const auto& track_id : a.track_ids) {
                    backend->enqueue_track(track_id, false);
                }
            } else if (strcmp(action, "add_to_playlist") == 0) {
                playlist_dialogs::show_add_to_playlist_dialog(
                    main_window_->get_window(), library_service_, a.track_ids);
            } else if (strcmp(action, "toggle_favorite") == 0) {
                if (library_service_) {
                    library_service_->toggle_favorite_album(a.id);
                }
            }
        });

        // Highlight query in metadata
        std::string highlighted_title = highlight_query_in_text(album.title);
        std::string highlighted_artist = highlight_query_in_text(album.artist);
        if (highlighted_title != album.title) {
            gtk_label_set_markup(GTK_LABEL(tile->get_name_label()), highlighted_title.c_str());
        }
        if (highlighted_artist != album.artist) {
            gtk_label_set_markup(GTK_LABEL(tile->get_artist_label()), highlighted_artist.c_str());
        }

        // Set playing state if any track from this album is currently playing (#25).
        if (auto* backend = main_window_->get_backend()) {
            if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
                if (player->is_playing()) {
                    const Track& current = player->get_current_track();
                    if (std::find(album.track_ids.begin(), album.track_ids.end(), current.id) != album.track_ids.end()) {
                        tile->set_playing(true);
                    }
                }
            }
        }

        GtkWidget* w = tile->get_widget();
        safe_flow_box_append(flow_box, w);
        section.album_tiles.push_back(std::move(tile));
    }
}

void SearchResultsPage::render_artists_section(const std::vector<Track>& tracks) {
    SectionData& section = sections_[static_cast<int>(SearchSectionType::Artists)];
    if (!section.visible) return;

    clear_section(SearchSectionType::Artists);

    auto artists = extract_artists_from_tracks(tracks);
    if (artists.empty()) {
        gtk_widget_set_visible(section.empty_state, TRUE);
        gtk_widget_set_visible(section.container, FALSE);
        return;
    }

    gtk_widget_set_visible(section.container, TRUE);
    gtk_widget_set_visible(section.empty_state, FALSE);

    create_section_header(SearchSectionType::Artists, "Artists", artists.size());
    populate_artist_tiles(SearchSectionType::Artists, artists);
    connect_tile_scroll_lazy_loading(SearchSectionType::Artists); // Reuse same logic

    section.has_results = true;
}

void SearchResultsPage::populate_artist_tiles(SearchSectionType type, const std::vector<Artist>& artists) {
    SectionData& section = sections_[static_cast<int>(type)];
    auto* flow_box = GTK_FLOW_BOX(section.container);

    safe_flow_box_remove_all(flow_box);
    section.artist_tiles.clear();
    section.artist_tiles.reserve(artists.size());

    for (size_t i = 0; i < artists.size(); ++i) {
        const Artist& artist = artists[i];

        auto tile = std::make_unique<AppleArtistTile>(artist, 300);

        tile->set_play_callback([this](const Artist& a) { on_artist_played(a); });
        tile->set_click_callback([this](const Artist& a) { on_artist_clicked(a); });
        tile->set_play_toggle_callback([this](const Artist& a) { on_artist_play_toggled(a); });
        tile->set_artist_action_callback([this](const Artist& a, const char* action) {
            if (!main_window_) return;
            IPlayerService* backend = main_window_->get_backend();
            if (!backend) return;

            // Resolve track IDs for this artist from search results (cloud-safe, #29).
            std::vector<std::string> track_ids;
            for (const auto& t : songs_) {
                if (t.artist == a.name) track_ids.push_back(t.id);
            }

            if (strcmp(action, "play") == 0) {
                on_artist_played(a);
            } else if (strcmp(action, "shuffle") == 0) {
                if (!track_ids.empty()) {
                    std::random_device rd;
                    std::mt19937 g(rd());
                    std::shuffle(track_ids.begin(), track_ids.end(), g);
                    backend->play_tracks(track_ids, 0);
                }
            } else if (strcmp(action, "add_to_queue") == 0) {
                for (const auto& track_id : track_ids) {
                    backend->enqueue_track(track_id, false);
                }
            } else if (strcmp(action, "add_to_playlist") == 0) {
                if (!track_ids.empty()) {
                    playlist_dialogs::show_add_to_playlist_dialog(
                        main_window_->get_window(), library_service_, track_ids);
                }
            }
        });

        // Highlight query
        std::string highlighted_name = highlight_query_in_text(artist.name);
        if (highlighted_name != artist.name) {
            gtk_label_set_markup(GTK_LABEL(tile->get_name_label()), highlighted_name.c_str());
        }

        // Set playing state if any track by this artist is currently playing (#25).
        if (auto* backend = main_window_->get_backend()) {
            if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
                if (player->is_playing() && player->get_current_track().artist == artist.name) {
                    tile->set_playing(true);
                }
            }
        }

        GtkWidget* w = tile->get_widget();
        safe_flow_box_append(flow_box, w);
        section.artist_tiles.push_back(std::move(tile));
    }
}

void SearchResultsPage::connect_tile_scroll_lazy_loading(SearchSectionType type) {
    SectionData& section = sections_[static_cast<int>(type)];
    if (!section.container) return;

    // Find scrolled window ancestor (MiddleLibrary's)
    GtkWidget* parent = gtk_widget_get_parent(section.container);
    while (parent && !GTK_IS_SCROLLED_WINDOW(parent)) {
        parent = gtk_widget_get_parent(parent);
    }

    if (!parent) return;

    GtkAdjustment* adjustment = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(parent));
    if (!adjustment) return;

    // Clean up any previous connection for this section to avoid duplicate
    // handlers, leaked adjustment refs, and stacked weak refs.
    auto* old_conn = static_cast<ScrollConn*>(
        g_object_get_data(G_OBJECT(section.container), "scroll-conn"));
    if (old_conn) {
        g_signal_handler_disconnect(old_conn->adjustment, old_conn->handler_id);
        g_object_weak_unref(G_OBJECT(section.container),
                            scroll_container_destroyed, old_conn);
        g_object_set_data(G_OBJECT(section.container), "scroll-conn", nullptr);
        g_object_set_data(G_OBJECT(section.container), "scroll-adjustment", nullptr);
        // weak_unref does not invoke the notify, so free manually here:
        if (old_conn->adjustment) g_object_unref(old_conn->adjustment);
        delete old_conn;
    }

    auto* conn = new ScrollConn{alive_, this, type, adjustment, 0};
    g_object_ref(adjustment);  // balanced by unref in scroll_container_destroyed / cleanup above
    conn->handler_id = g_signal_connect(adjustment, "value-changed",
        G_CALLBACK(on_scroll_value_changed), conn);
    g_object_set_data(G_OBJECT(section.container), "scroll-conn", conn);
    g_object_set_data(G_OBJECT(section.container), "scroll-adjustment", adjustment);

    // Weak ref on the container so the adjustment ref is released exactly once
    // when the container is destroyed (no stacked weak refs, no double-free).
    g_object_weak_ref(G_OBJECT(section.container), scroll_container_destroyed, conn);

    // Initial visible-range update.
    update_visible_artwork_for_section(type);
}

void SearchResultsPage::update_visible_artwork_for_section(SearchSectionType type) {
    SectionData& section = sections_[static_cast<int>(type)];
    if (section.album_tiles.empty() && section.artist_tiles.empty()) return;

    GtkAdjustment* adjustment = static_cast<GtkAdjustment*>(
        g_object_get_data(G_OBJECT(section.container), "scroll-adjustment"));
    if (!adjustment) return;

    double value = gtk_adjustment_get_value(adjustment);
    double page_size = gtk_adjustment_get_page_size(adjustment);
    if (page_size <= 0) page_size = 300 * 2;

    // Compute columns from flow box allocation instead of hardcoding 6.
    GtkWidget* container = section.container;
    int columns = 6;
    if (GTK_IS_FLOW_BOX(container)) {
        GtkAllocation alloc;
        gtk_widget_get_allocation(container, &alloc);
        if (alloc.width > 0) {
            // Each tile is ~300px + spacing; estimate columns from width.
            columns = std::max(1, alloc.width / 320);
        }
    }

    int row_height = 300 + 20; // tile + gap

    int first_row = std::max(0, static_cast<int>(std::floor(value / row_height)) - 1);
    int rows = std::max(2, static_cast<int>(std::ceil(page_size / row_height)) + 2);
    size_t first = static_cast<size_t>(first_row) * columns;
    size_t last_row = static_cast<size_t>(first_row + rows);

    // Update visible artwork for both album and artist tiles.
    auto update_range = [columns, first, last_row](auto& tiles) {
        for (size_t i = 0; i < tiles.size(); ++i) {
            tiles[i]->set_artwork_visible(i >= first && i < last_row * columns);
        }
    };
    update_range(section.album_tiles);
    update_range(section.artist_tiles);
}

// ============================================================================
// PLAYLISTS SECTION
// ============================================================================
void SearchResultsPage::render_playlists_section(const std::vector<Playlist>& playlists) {
    SectionData& section = sections_[static_cast<int>(SearchSectionType::Playlists)];
    if (!section.visible) return;

    clear_section(SearchSectionType::Playlists);

    if (playlists.empty()) {
        gtk_widget_set_visible(section.empty_state, TRUE);
        gtk_widget_set_visible(section.container, FALSE);
        return;
    }

    gtk_widget_set_visible(section.container, TRUE);
    gtk_widget_set_visible(section.empty_state, FALSE);

    create_section_header(SearchSectionType::Playlists, "Playlists", playlists.size());
    populate_playlist_items(SearchSectionType::Playlists, playlists);

    section.has_results = true;
}

void SearchResultsPage::populate_playlist_items(SearchSectionType type, const std::vector<Playlist>& playlists) {
    SectionData& section = sections_[static_cast<int>(type)];
    auto* flow_box = GTK_FLOW_BOX(section.container);

    safe_flow_box_remove_all(flow_box);
    section.playlist_items.clear();
    section.playlist_items.reserve(playlists.size());

    for (const auto& playlist : playlists) {
        auto item = std::make_unique<PlaylistItem>(main_window_, playlist);

        item->set_click_callback([this](const Playlist& p) { on_playlist_clicked(p); });
        item->set_play_callback([this](const Playlist& p) { on_playlist_played(p); });
        item->set_playlist_action_callback([this](const Playlist& p, const char* action) {
            if (!main_window_) return;
            IPlayerService* backend = main_window_->get_backend();
            if (!backend) return;

            if (strcmp(action, "play") == 0) {
                backend->play_tracks(p.track_ids, 0);
            } else if (strcmp(action, "shuffle") == 0) {
                std::vector<std::string> shuffled = p.track_ids;
                std::random_device rd;
                std::mt19937 g(rd());
                std::shuffle(shuffled.begin(), shuffled.end(), g);
                backend->play_tracks(shuffled, 0);
            } else if (strcmp(action, "add_to_queue") == 0) {
                for (const auto& track_id : p.track_ids) {
                    backend->enqueue_track(track_id, false);
                }
            } else if (strcmp(action, "rename") == 0) {
                playlist_dialogs::show_rename_playlist_dialog(
                    main_window_->get_window(), library_service_, p,
                    [this] { refresh(); });
            } else if (strcmp(action, "delete") == 0) {
                playlist_dialogs::show_delete_playlist_dialog(
                    main_window_->get_window(), library_service_, p);
            }
        });

        // Highlight query in playlist name
        std::string highlighted_name = highlight_query_in_text(playlist.name);
        if (highlighted_name != playlist.name) {
            gtk_label_set_markup(GTK_LABEL(item->get_name_label()), highlighted_name.c_str());
        }

        GtkWidget* w = item->get_widget();
        safe_flow_box_append(flow_box, w);
        section.playlist_items.push_back(std::move(item));
    }
}

// ============================================================================
// GENRES SECTION
// ============================================================================
void SearchResultsPage::render_genres_section(const std::vector<GenreEntry>& genres) {
    SectionData& section = sections_[static_cast<int>(SearchSectionType::Genres)];
    if (!section.visible) return;

    clear_section(SearchSectionType::Genres);

    if (genres.empty()) {
        gtk_widget_set_visible(section.empty_state, TRUE);
        gtk_widget_set_visible(section.container, FALSE);
        return;
    }

    gtk_widget_set_visible(section.container, TRUE);
    gtk_widget_set_visible(section.empty_state, FALSE);

    create_section_header(SearchSectionType::Genres, "Genres", genres.size());
    populate_genre_tiles(SearchSectionType::Genres, genres);

    section.has_results = true;
}

void SearchResultsPage::populate_genre_tiles(SearchSectionType type, const std::vector<GenreEntry>& genres) {
    SectionData& section = sections_[static_cast<int>(type)];
    auto* flow_box = GTK_FLOW_BOX(section.container);

    safe_flow_box_remove_all(flow_box);
    // Reuse album tiles for genres (180px like GenresPage)

    for (const auto& genre : genres) {
        // Create Album struct from GenreEntry
        Album album;
        album.id = "genre:" + genre.name;
        album.title = genre.name;
        album.artist = std::to_string(genre.album_count) + " albums \u2022 " +
                       std::to_string(genre.track_count) + " songs";
        album.artwork_path = genre.artwork_path;
        album.track_ids = genre.track_ids;

        auto tile = std::make_unique<AppleAlbumTile>(album, 180, false, true);

        tile->set_play_callback([this](const Album& a) { on_genre_played(a); });
        tile->set_click_callback([this](const Album& a) { on_genre_clicked(a); });
        tile->set_play_toggle_callback([this](const Album& a) { on_genre_play_toggled(a); });

        // Highlight query in genre name
        std::string highlighted_name = highlight_query_in_text(genre.name);
        if (highlighted_name != genre.name) {
            gtk_label_set_markup(GTK_LABEL(tile->get_name_label()), highlighted_name.c_str());
        }

        GtkWidget* w = tile->get_widget();
        safe_flow_box_append(flow_box, w);
        section.album_tiles.push_back(std::move(tile));
    }
}

// ============================================================================
// TOP RESULT HERO (AlbumDetailPage Pattern)
// ============================================================================
void SearchResultsPage::render_top_result_hero(const Track& top_track) {
    clear_top_result_hero();

    // Create hero widget (500px artwork + metadata + actions)
    GtkWidget* hero = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 24);
    gtk_widget_add_css_class(hero, "search-top-hero");
    gtk_widget_set_hexpand(hero, TRUE);
    gtk_widget_set_vexpand(hero, FALSE);
    gtk_widget_set_size_request(hero, -1, 500);
    gtk_widget_set_visible(hero, TRUE);

    // Artwork (500x500)
    GtkWidget* artwork_wrapper = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(artwork_wrapper, "detail-artwork");
    gtk_widget_set_size_request(artwork_wrapper, 500, 500);
    gtk_widget_set_overflow(artwork_wrapper, GTK_OVERFLOW_HIDDEN);
    gtk_widget_set_hexpand(artwork_wrapper, FALSE);
    gtk_widget_set_vexpand(artwork_wrapper, FALSE);
    gtk_widget_set_halign(artwork_wrapper, GTK_ALIGN_START);
    gtk_widget_set_valign(artwork_wrapper, GTK_ALIGN_START);
    gtk_widget_set_visible(artwork_wrapper, TRUE);
    gtk_box_append(GTK_BOX(hero), artwork_wrapper);

    auto artwork_view = std::make_unique<ArtworkView>();
    hero_artwork_view_owner_ = std::move(artwork_view);
    hero_artwork_view_owner_->set_preferred_size(500, 500);
    artwork_view->set_corner_radius(12.0);
    artwork_view->set_artwork_path(top_track.artwork_path);
    hero_artwork_view_ = hero_artwork_view_owner_.get();
    hero_artwork_sha256_ = top_track.artwork_sha256;
    GtkWidget* artwork = hero_artwork_view_owner_->get_widget();
    gtk_widget_add_css_class(artwork, "detail-artwork-image");
    gtk_widget_set_visible(artwork, TRUE);
    gtk_box_append(GTK_BOX(artwork_wrapper), artwork);

    // Store for cleanup (would need a member variable for artwork_view)
    // For now, just let it be managed by the widget hierarchy

    // Metadata column
    GtkWidget* data_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_halign(data_box, GTK_ALIGN_START);
    gtk_widget_set_valign(data_box, GTK_ALIGN_FILL);
    gtk_widget_set_hexpand(data_box, TRUE);
    gtk_widget_set_vexpand(data_box, FALSE);
    gtk_widget_set_size_request(data_box, -1, 500);
    gtk_widget_set_visible(data_box, TRUE);
    gtk_box_append(GTK_BOX(hero), data_box);

    GtkWidget* metadata_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_halign(metadata_box, GTK_ALIGN_START);
    gtk_widget_set_valign(metadata_box, GTK_ALIGN_CENTER);
    gtk_widget_set_hexpand(metadata_box, TRUE);
    gtk_widget_set_vexpand(metadata_box, TRUE);
    gtk_widget_set_visible(metadata_box, TRUE);
    gtk_box_append(GTK_BOX(data_box), metadata_box);

    // Title
    GtkWidget* title = gtk_label_new(top_track.title.c_str());
    gtk_widget_add_css_class(title, "detail-title");
    gtk_label_set_xalign(GTK_LABEL(title), 0.0);
    gtk_label_set_ellipsize(GTK_LABEL(title), PANGO_ELLIPSIZE_END);
    gtk_widget_set_visible(title, TRUE);
    gtk_box_append(GTK_BOX(metadata_box), title);

    // Artist
    GtkWidget* artist = gtk_label_new(top_track.artist.c_str());
    gtk_widget_add_css_class(artist, "body");
    gtk_label_set_xalign(GTK_LABEL(artist), 0.0);
    gtk_label_set_ellipsize(GTK_LABEL(artist), PANGO_ELLIPSIZE_END);
    gtk_widget_set_visible(artist, TRUE);
    gtk_box_append(GTK_BOX(metadata_box), artist);

    // Meta (album \u2022 year)
    std::string meta = top_track.album;
    if (top_track.year > 0) meta += " \u2022 " + std::to_string(top_track.year);
    GtkWidget* meta_lbl = gtk_label_new(meta.c_str());
    gtk_widget_add_css_class(meta_lbl, "caption");
    gtk_widget_add_css_class(meta_lbl, "detail-meta");
    gtk_label_set_xalign(GTK_LABEL(meta_lbl), 0.0);
    gtk_widget_set_visible(meta_lbl, TRUE);
    gtk_box_append(GTK_BOX(metadata_box), meta_lbl);

    // Actions (Play / Shuffle)
    GtkWidget* actions = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_add_css_class(actions, "album-detail-actions");
    gtk_box_set_homogeneous(GTK_BOX(actions), TRUE);
    gtk_widget_set_halign(actions, GTK_ALIGN_START);
    gtk_widget_set_valign(actions, GTK_ALIGN_END);
    gtk_widget_set_visible(actions, TRUE);
    gtk_box_append(GTK_BOX(data_box), actions);

    GtkWidget* play_btn = gtk_button_new_with_label("Play");
    gtk_widget_add_css_class(play_btn, "album-detail-action-button");
    gtk_widget_add_css_class(play_btn, "album-detail-play-button");
    if (ThemeManager* theme = main_window_ ? main_window_->get_theme_manager() : nullptr) {
        theme->apply_detail_action_style(play_btn);
    }
    
    // Store track for callbacks
    hero_track_ = top_track;
    
    g_signal_connect(play_btn, "clicked", G_CALLBACK(+[](GtkButton*, gpointer ud) {
        auto* self = static_cast<SearchResultsPage*>(ud);
        self->on_track_played(self->hero_track_, 0);
    }), this);
    gtk_widget_set_visible(play_btn, TRUE);
    gtk_box_append(GTK_BOX(actions), play_btn);

    GtkWidget* shuffle_btn = gtk_button_new_with_label("Shuffle");
    gtk_widget_add_css_class(shuffle_btn, "album-detail-action-button");
    if (ThemeManager* theme = main_window_ ? main_window_->get_theme_manager() : nullptr) {
        theme->apply_detail_action_style(shuffle_btn);
    }
    g_signal_connect(shuffle_btn, "clicked", G_CALLBACK(+[](GtkButton*, gpointer ud) {
        auto* self = static_cast<SearchResultsPage*>(ud);
        self->on_track_played_shuffled(self->hero_track_);
    }), this);
    gtk_widget_set_visible(shuffle_btn, TRUE);
    gtk_box_append(GTK_BOX(actions), shuffle_btn);

    // Insert at top of content area (before stack)
    GtkWidget* first_child = gtk_widget_get_first_child(content_area_.get());
    if (first_child == stack_.get()) {
        gtk_box_prepend(GTK_BOX(content_area_.get()), hero);
    } else {
        gtk_box_insert_child_after(GTK_BOX(content_area_.get()), hero, nullptr);
    }

    // Store hero widget for cleanup
    g_object_ref_sink(hero);
    top_hero_widget_.reset(hero);
}

void SearchResultsPage::clear_top_result_hero() {
    if (top_hero_widget_) {
        GtkWidget* parent = gtk_widget_get_parent(top_hero_widget_.get());
        if (GTK_IS_BOX(parent)) {
            gtk_box_remove(GTK_BOX(parent), top_hero_widget_.get());
        } else {
            gtk_widget_unparent(top_hero_widget_.get());
        }
        top_hero_widget_.reset();
    }
    hero_artwork_view_owner_.reset();
    hero_artwork_view_ = nullptr;
    hero_artwork_sha256_.clear();
}

// ============================================================================
// ARTWORK TINT FROM TOP RESULT
// ============================================================================
void SearchResultsPage::update_palette_from_top_result(const std::vector<Track>& tracks) {
    if (tracks.empty()) return;

    const Track& top_track = tracks[0];
    if (!top_track.artwork_path.empty()) {
        palette_artwork_path_ = top_track.artwork_path;
        if (main_window_) {
            if (auto* theme = main_window_->get_theme_manager()) {
                theme->set_artwork_tint_from_path(top_track.artwork_path);
            }
        }
    }
}

void SearchResultsPage::present_empty_state(const std::string& title,
                                            const std::string& message) {
    // Single empty-state presentation: hide visible sections/skeletons/containers,
    // show per-section empty state, set title/desc, switch to the empty-state
    // page, clear action buttons, reset search flag and header expansion.
    for (auto& section : sections_) {
        if (section.visible) {
            gtk_widget_set_visible(section.loading_skeleton, FALSE);
            gtk_widget_set_visible(section.container, FALSE);
            gtk_widget_set_visible(section.empty_state, TRUE);
        }
    }
    if (empty_title_) {
        gtk_label_set_text(GTK_LABEL(empty_title_.get()), title.c_str());
    }
    if (empty_desc_) {
        gtk_label_set_text(GTK_LABEL(empty_desc_.get()), message.c_str());
    }
    set_content(empty_state_.get());

    // Clear any previously-added action buttons (GTK 4 has no remove-all).
    if (auto* box = empty_actions_box_.get()) {
        while (GtkWidget* child = gtk_widget_get_first_child(box)) {
            gtk_widget_unparent(child);
        }
    }

    // Keep expansion state consistent with current mode.
    is_searching_ = false;
    update_header_expansion();
}

void SearchResultsPage::show_empty_state(const std::string& message) {
    present_empty_state("No results found", message);

    // Action button: retry the same search.
    add_empty_action("Retry", [this] {
        if (!current_query_.empty()) search(current_query_);
    });
    gtk_widget_set_visible(empty_actions_box_.get(),
                           !current_query_.empty());
}

void SearchResultsPage::add_empty_action(const char* label, std::function<void()> cb) {
    GtkWidget* btn = gtk_button_new_with_label(label);
    gtk_widget_add_css_class(btn, "flat");
    gtk_widget_set_hexpand(btn, FALSE);
    gtk_widget_set_valign(btn, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(btn, TRUE);
    using EmptyActionCtx = std::pair<std::shared_ptr<std::atomic<bool>>, std::function<void()>>;
    auto* ctx = new EmptyActionCtx{alive_, std::move(cb)};
    g_signal_connect_data(btn, "clicked",
        reinterpret_cast<GCallback>(+[](GtkButton*, gpointer ud) {
            auto* p = static_cast<EmptyActionCtx*>(ud);
            if (p->second && p->first && *p->first) p->second();
        }), ctx,
        [](gpointer ud, GClosure*) { delete static_cast<EmptyActionCtx*>(ud); },
        static_cast<GConnectFlags>(0));
    gtk_box_append(GTK_BOX(empty_actions_box_.get()), btn);
}

} // namespace lollypop
