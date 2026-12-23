# Search Page Implementation Plan - Part 4: Section Rendering (Albums, Artists)

---

## PHASE 7: ALBUMS SECTION

### 7.1 render_albums_section()
```cpp
// NEW METHOD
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
        tile->set_play_callback([this, album](const Album& a) {
            on_album_played(a);
        });
        tile->set_click_callback([this](const Album& a) {
            on_album_clicked(a);
        });
        tile->set_play_toggle_callback([this](const Album& a) {
            on_album_play_toggled(a);
        });
        tile->set_favorite_query_callback([this, &album](const Album& a) {
            return favourite_album_ids_.count(a.id) != 0;
        });
        tile->set_favorite_toggle_callback([this, tile.get()](const Album& a) {
            toggle_favorite(a, tile.get());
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
                toggle_favorite(a, nullptr);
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
        
        GtkWidget* w = tile->get_widget();
        safe_flow_box_append(flow_box, w);
        section.album_tiles.push_back(std::move(tile));
    }
}
```

### 7.2 Lazy Loading for Album Tiles
```cpp
// NEW METHOD - Copied from AlbumsPage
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
    
    // Store adjustment reference for this section
    g_object_set_data(G_OBJECT(section.container), "scroll-adjustment", adjustment);
    g_object_ref(adjustment);
    
    g_signal_connect(adjustment, "value-changed", 
        G_CALLBACK(+[](GtkAdjustment* adj, gpointer ud) {
            auto* self = static_cast<SearchResultsPage*>(ud);
            self->update_visible_artwork_for_section(SearchSectionType::Albums);
        }), this);
}

void SearchResultsPage::update_visible_artwork_for_section(SearchSectionType type) {
    SectionData& section = sections_[static_cast<int>(type)];
    if (section.album_tiles.empty()) return;
    
    GtkAdjustment* adjustment = static_cast<GtkAdjustment*>(
        g_object_get_data(G_OBJECT(section.container), "scroll-adjustment"));
    if (!adjustment) return;
    
    double value = gtk_adjustment_get_value(adjustment);
    double page_size = gtk_adjustment_get_page_size(adjustment);
    if (page_size <= 0) page_size = 300 * 2;
    
    // Calculate visible range (same as AlbumsPage)
    int columns = 6; // Approximate, could compute from allocation
    int row_height = 300 + 20; // tile + gap
    
    int first_row = std::max(0, static_cast<int>(std::floor(value / row_height)) - 1);
    int rows = std::max(2, static_cast<int>(std::ceil(page_size / row_height)) + 2);
    size_t first = static_cast<size_t>(first_row) * columns;
    size_t last = std::min(section.album_tiles.size(), 
                           static_cast<size_t>(first_row + rows) * columns);
    
    for (size_t i = 0; i < section.album_tiles.size(); ++i) {
        section.album_tiles[i]->set_artwork_visible(i >= first && i < last);
    }
}
```

---

## PHASE 8: ARTISTS SECTION

### 8.1 render_artists_section()
```cpp
// NEW METHOD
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
            
            if (strcmp(action, "play") == 0) {
                on_artist_played(a);
            } else if (strcmp(action, "shuffle") == 0) {
                if (library_service_) {
                    auto tracks = library_service_->get_tracks_by_artist(a.name);
                    std::vector<std::string> track_ids;
                    for (const auto& track : tracks) track_ids.push_back(track.id);
                    std::random_device rd;
                    std::mt19937 g(rd());
                    std::shuffle(track_ids.begin(), track_ids.end(), g);
                    if (!track_ids.empty()) backend->play_tracks(track_ids, 0);
                }
            } else if (strcmp(action, "add_to_queue") == 0) {
                if (library_service_) {
                    auto tracks = library_service_->get_tracks_by_artist(a.name);
                    for (const auto& track : tracks) {
                        backend->enqueue_track(track.id, false);
                    }
                }
            } else if (strcmp(action, "add_to_playlist") == 0) {
                if (library_service_) {
                    auto tracks = library_service_->get_tracks_by_artist(a.name);
                    std::vector<std::string> track_ids;
                    for (const auto& track : tracks) track_ids.push_back(track.id);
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
        
        GtkWidget* w = tile->get_widget();
        safe_flow_box_append(flow_box, w);
        section.artist_tiles.push_back(std::move(tile));
    }
}
```

### 8.2 Artist Callbacks
```cpp
// NEW METHODS
void SearchResultsPage::on_artist_played(const Artist& artist) {
    if (!library_service_) return;
    auto tracks = library_service_->get_tracks_by_artist(artist.name);
    std::vector<std::string> track_ids;
    for (const auto& track : tracks) track_ids.push_back(track.id);
    if (track_ids.empty()) return;
    
    if (auto* backend = main_window_->get_backend()) {
        if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
            player->play_tracks(track_ids, 0);
        }
    }
}

void SearchResultsPage::on_artist_play_toggled(const Artist& artist) {
    if (!main_window_) return;
    auto* player = dynamic_cast<IPlayerService*>(main_window_->get_backend());
    if (!player) return;
    
    const Track current = player->get_current_track();
    // Check if current track is from this artist
    if (library_service_) {
        auto artist_tracks = library_service_->get_tracks_by_artist(artist.name);
        bool same_artist = false;
        for (const auto& t : artist_tracks) {
            if (t.id == current.id) { same_artist = true; break; }
        }
        if (same_artist) {
            player->toggle_play_pause();
        } else {
            on_artist_played(artist);
        }
    }
}

void SearchResultsPage::on_artist_clicked(const Artist& artist) {
    if (main_window_) {
        MiddleLibrary* middle = main_window_->get_middle_library();
        if (middle) middle->open_artist_detail(artist.id);
    }
}
```

---

## PHASE 9: SONGS SECTION (Full TrackRow with Columns)

### 9.1 render_songs_section()
```cpp
// NEW METHOD
void SearchResultsPage::render_songs_section(const std::vector<Track>& tracks) {
    SectionData& section = sections_[static_cast<int>(SearchSectionType::Songs)];
    if (!section.visible) return;
    
    clear_section(SearchSectionType::Songs);
    
    if (tracks.empty()) {
        gtk_widget_set_visible(section.empty_state, TRUE);
        gtk_widget_set_visible(section.container, FALSE);
        return;
    }
    
    gtk_widget_set_visible(section.container, TRUE);
    gtk_widget_set_visible(section.empty_state, FALSE);
    
    // Build column header (sticky within section)
    setup_track_columns_header(SearchSectionType::Songs);
    
    // Populate track rows
    populate_track_rows(SearchSectionType::Songs, tracks);
    
    // Store track IDs for playback queue
    section.track_ids.clear();
    section.track_ids.reserve(tracks.size());
    for (const auto& track : tracks) section.track_ids.push_back(track.id);
}

void SearchResultsPage::setup_track_columns_header(SearchSectionType type) {
    SectionData& section = sections_[static_cast<int>(type)];
    if (!section.header) return;
    
    auto* header_box = GTK_BOX(section.header);
    safe_box_remove_all(header_box);
    
    // Artwork column (fixed)
    GtkWidget* artwork_col = gtk_label_new("");
    gtk_widget_add_css_class(artwork_col, "search-track-column-header");
    gtk_widget_add_css_class(artwork_col, "search-track-column-fixed");
    gtk_widget_set_size_request(artwork_col, track_list_metrics::kArtworkSize, -1);
    gtk_widget_set_visible(artwork_col, TRUE);
    gtk_box_append(header_box, artwork_col);
    
    // Column definitions matching SongsPage
    struct ColDef {
        const char* title;
        const char* field;
        TrackColumnRole role;
        int default_width;
        bool visible;
        bool use_icon;
    };
    
    ColDef cols[] = {
        {"Title", "title", TrackColumnRole::Title, 0, true, false},
        {"Artist", "artist", TrackColumnRole::Artist, 0, config_.col_artist, false},
        {"Album", "album", TrackColumnRole::Album, 0, config_.col_album, false},
        {"Year", "year", TrackColumnRole::Year, track_list_metrics::kYearWidth, config_.col_year, false},
        {"Genre", "genre", TrackColumnRole::Genre, track_list_metrics::kGenreWidth, config_.col_genre, false},
        {"Date Added", "date_added", TrackColumnRole::DateAdded, track_list_metrics::kDateAddedWidth, config_.col_date_added, false},
        {"Duration", "duration", TrackColumnRole::Duration, track_list_metrics::kDurationWidth, config_.col_duration, false},
        {"Plays", "play_count", TrackColumnRole::PlayCount, track_list_metrics::kPlayCountWidth, config_.col_play_count, false},
        {"", "liked", TrackColumnRole::Favourite, track_list_metrics::kLikeColumnWidth, config_.col_favourite, true},
    };
    
    for (const auto& col : cols) {
        if (!col.visible) continue;
        
        GtkWidget* btn = gtk_button_new();
        gtk_button_set_has_frame(GTK_BUTTON(btn), FALSE);
        gtk_widget_add_css_class(btn, "search-track-column-header");
        gtk_widget_add_css_class(btn, "search-track-column-header-button");
        gtk_widget_set_size_request(btn, col.default_width, 24);
        
        bool is_active_sort = (config_.sort_column == col.field);
        
        if (col.use_icon) {
            GtkWidget* star = gtk_image_new_from_icon_name("starred-symbolic");
            gtk_image_set_pixel_size(GTK_IMAGE(star), track_list_metrics::kLikeIconSize);
            gtk_widget_set_visible(star, TRUE);
            gtk_button_set_child(GTK_BUTTON(btn), star);
        } else {
            std::string text = col.title;
            if (is_active_sort) {
                text += config_.sort_ascending ? " ↑" : " ↓";
            }
            GtkWidget* lbl = gtk_label_new(text.c_str());
            gtk_label_set_xalign(GTK_LABEL(lbl), 
                (col.role == TrackColumnRole::Duration || col.role == TrackColumnRole::PlayCount) ? 1.0 : 0.0);
            gtk_label_set_ellipsize(GTK_LABEL(lbl), PANGO_ELLIPSIZE_END);
            gtk_widget_set_hexpand(lbl, TRUE);
            gtk_widget_set_visible(lbl, TRUE);
            gtk_button_set_child(GTK_BUTTON(btn), lbl);
        }
        
        if (is_active_sort) {
            gtk_widget_add_css_class(btn, "search-column-sort-active");
        }
        
        gtk_widget_set_tooltip_text(btn, col.use_icon ? "Favourite" : col.title);
        
        g_object_set_data_full(G_OBJECT(btn), "sort-field", g_strdup(col.field), g_free);
        g_signal_connect(btn, "clicked", G_CALLBACK(+[](GtkButton* b, gpointer ud) {
            auto* self = static_cast<SearchResultsPage*>(ud);
            const char* field = static_cast<const char*>(g_object_get_data(G_OBJECT(b), "sort-field"));
            self->on_track_column_sort(field);
        }), this);
        
        // Drag-resize gesture (reuse SongsPage logic)
        auto* drag = gtk_gesture_drag_new();
        g_signal_connect(drag, "drag-begin", G_CALLBACK(+[](GtkGestureDrag* g, double x, double y, gpointer ud) {
            auto* self = static_cast<SearchResultsPage*>(ud);
            self->on_column_resize_begin(g, x, y);
        }), this);
        g_signal_connect(drag, "drag-update", G_CALLBACK(+[](GtkGestureDrag* g, double x, double y, gpointer ud) {
            auto* self = static_cast<SearchResultsPage*>(ud);
            self->on_column_resize_update(g, x, y);
        }), this);
        g_signal_connect(drag, "drag-end", G_CALLBACK(+[](GtkGestureDrag* g, double x, double y, gpointer ud) {
            auto* self = static_cast<SearchResultsPage*>(ud);
            self->on_column_resize_end(g, x, y);
        }), this);
        gtk_widget_add_controller(btn, GTK_EVENT_CONTROLLER(drag));
        
        set_track_column_role(btn, col.role);
        gtk_widget_set_visible(btn, TRUE);
        gtk_box_append(header_box, btn);
    }
    
    // Column visibility menu button
    add_column_menu_button(header_box);
}
```

### 9.2 populate_track_rows()
```cpp
// NEW METHOD
void SearchResultsPage::populate_track_rows(SearchSectionType type, const std::vector<Track>& tracks) {
    SectionData& section = sections_[static_cast<int>(type)];
    auto* list_box = GTK_LIST_BOX(section.container);
    
    safe_list_box_remove_all(list_box);
    section.track_rows.clear();
    section.track_rows.reserve(tracks.size());
    
    TrackRowOptions options = make_track_row_options();
    
    for (size_t i = 0; i < tracks.size(); ++i) {
        const Track& track = tracks[i];
        
        auto row = std::make_unique<TrackRow>(main_window_, track, 
                                               static_cast<int>(i + 1), options);
        
        // Highlight query in title/artist/album
        std::string highlighted_title = highlight_query_in_text(track.title);
        std::string highlighted_artist = highlight_query_in_text(track.artist);
        std::string highlighted_album = highlight_query_in_text(track.album);
        
        if (highlighted_title != track.title) {
            gtk_label_set_markup(GTK_LABEL(row->get_title_label()), highlighted_title.c_str());
        }
        if (highlighted_artist != track.artist) {
            gtk_label_set_markup(GTK_LABEL(row->get_artist_label()), highlighted_artist.c_str());
        }
        if (options.show_album && highlighted_album != track.album) {
            gtk_label_set_markup(GTK_LABEL(row->get_album_label()), highlighted_album.c_str());
        }
        
        row->set_play_callback([this, i](const Track& t) {
            on_track_played(t, i);
        });
        row->set_like_callback([this](const Track& t, bool liked) {
            on_track_liked(t, liked);
        });
        
        GtkWidget* w = row->get_widget();
        safe_list_box_append(list_box, w);
        section.track_rows.push_back(std::move(row));
    }
}

TrackRowOptions SearchResultsPage::make_track_row_options() const {
    TrackRowOptions options;
    options.show_track_number = true;
    options.show_album = config_.col_album;
    options.show_year = config_.col_year;
    options.show_genre = config_.col_genre;
    options.show_date_added = config_.col_date_added;
    options.show_duration = config_.col_duration;
    options.show_play_count = config_.col_play_count;
    options.show_favourite = config_.col_favourite;
    return options;
}
```

### 9.3 Column Sort/Resize/Visibility (Reuse SongsPage)
```cpp
// REUSE methods from SongsPage.cpp:
// - on_track_column_sort()
// - on_column_resize_begin/update/end()
// - on_column_resize_motion()
// - on_column_action() for visibility menu
// - add_column_menu_button()
// - set_track_column_width_override() / track_column_width_override()

// Just adapt to use config_ instead of member variables
void SearchResultsPage::on_track_column_sort(const char* field) {
    if (!field) return;
    if (config_.sort_column == field) {
        config_.sort_ascending = !config_.sort_ascending;
    } else {
        config_.sort_column = field;
        config_.sort_ascending = true;
    }
    save_search_config();
    rebuild_header_columns(); // Rebuild column headers with new sort indicators
    // Re-search with new sort
    if (!current_query_.empty()) {
        search(current_query_);
    }
}
```