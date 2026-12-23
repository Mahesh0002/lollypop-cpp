# Search Page Implementation Plan - Part 5: Playlists, Genres, Hero, Progress Wave

---

## PHASE 10: PLAYLISTS SECTION

### 10.1 render_playlists_section()
```cpp
// NEW METHOD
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
                    main_window_->get_window(), library_service_, p,
                    [this] { refresh(); });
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
```

### 10.2 Playlist Callbacks
```cpp
// NEW METHODS
void SearchResultsPage::on_playlist_clicked(const Playlist& playlist) {
    if (main_window_) {
        MiddleLibrary* middle = main_window_->get_middle_library();
        if (middle) middle->open_playlist_detail(playlist.id);
    }
}

void SearchResultsPage::on_playlist_played(const Playlist& playlist) {
    if (auto* backend = main_window_->get_backend()) {
        if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
            player->play_tracks(playlist.track_ids, 0);
        }
    }
}
```

---

## PHASE 11: GENRES SECTION

### 11.1 render_genres_section()
```cpp
// NEW METHOD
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
        album.artist = std::to_string(genre.album_count) + " albums • " + 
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
```

### 11.2 Genre Callbacks
```cpp
// NEW METHODS
void SearchResultsPage::on_genre_played(const Album& genre) {
    if (genre.track_ids.empty()) return;
    if (auto* backend = main_window_->get_backend()) {
        if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
            player->play_tracks(genre.track_ids, 0);
        }
    }
}

void SearchResultsPage::on_genre_play_toggled(const Album& genre) {
    if (!main_window_) return;
    auto* player = dynamic_cast<IPlayerService*>(main_window_->get_backend());
    if (!player) return;
    
    const Track current = player->get_current_track();
    bool same_genre = std::find(genre.track_ids.begin(), genre.track_ids.end(), current.id) != genre.track_ids.end();
    if (same_genre) {
        player->toggle_play_pause();
    } else {
        on_genre_played(genre);
    }
}

void SearchResultsPage::on_genre_clicked(const Album& genre) {
    // Navigate to GenreDetailPage or SongsPage with genre filter
    if (main_window_) {
        MiddleLibrary* middle = main_window_->get_middle_library();
        if (middle) middle->show_genre(genre.title);
    }
}
```

---

## PHASE 12: TOP RESULT HERO (AlbumDetailPage Pattern)

### 12.1 render_top_result_hero()
```cpp
// NEW METHOD - Called when scope=All and there's a strong top result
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
    artwork_view->set_preferred_size(500, 500);
    artwork_view->set_corner_radius(12.0);
    artwork_view->set_artwork_path(top_track.artwork_path);
    GtkWidget* artwork = artwork_view->get_widget();
    gtk_widget_add_css_class(artwork, "detail-artwork-image");
    gtk_widget_set_visible(artwork, TRUE);
    gtk_box_append(GTK_BOX(artwork_wrapper), artwork);
    
    // Store for cleanup
    // (Add member: std::unique_ptr<ArtworkView> hero_artwork_view_;)
    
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
    
    // Meta (album • year)
    std::string meta = top_track.album;
    if (top_track.year > 0) meta += " • " + std::to_string(top_track.year);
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
    g_signal_connect(play_btn, "clicked", G_CALLBACK(+[](GtkButton*, gpointer ud) {
        auto* self = static_cast<SearchResultsPage*>(ud);
        self->on_track_played(top_track, 0);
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
        self->on_track_played_shuffled(top_track);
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
    // top_hero_widget_.reset(hero);
}

void SearchResultsPage::clear_top_result_hero() {
    if (top_hero_widget_) {
        gtk_widget_unparent(top_hero_widget_.get());
        top_hero_widget_.reset();
    }
}
```

---

## PHASE 13: PROGRESS WAVE INTEGRATION

### 13.1 setup_progress_wave()
```cpp
// NEW METHOD
void SearchResultsPage::setup_progress_wave() {
    progress_wave_ = std::make_unique<ProgressWave>();
    
    // Configure for search page
    progress_wave_->set_seek_callback([this](double seconds) {
        if (auto* backend = main_window_->get_backend()) {
            if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
                player->seek(seconds);
            }
        }
    });
    
    // Spectrum router registration (if available)
    // SpectrumRouter::instance().register_wave(progress_wave_.get());
    
    GtkWidget* wave_widget = progress_wave_->get_widget();
    gtk_widget_set_visible(wave_widget, TRUE);
    gtk_box_append(GTK_BOX(progress_wave_container_.get()), wave_widget);
}

void SearchResultsPage::show_progress_wave_for_track(const Track& track) {
    if (!progress_wave_) setup_progress_wave();
    
    if (auto* backend = main_window_->get_backend()) {
        if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
            if (player->is_playing() && player->get_current_track().id == track.id) {
                gtk_widget_set_visible(progress_wave_container_.get(), TRUE);
                
                double duration = player->get_duration();
                double position = player->get_position();
                
                progress_wave_->set_duration(duration);
                progress_wave_->set_progress(duration > 0 ? position / duration : 0);
                progress_wave_->set_playing(true);
                progress_wave_->set_can_seek(player->can_seek() && duration > 0);
                
                // Update accent color from theme
                GdkRGBA accent;
                gtk_widget_get_color(wave_widget, &accent);
                progress_wave_->set_accent_color(accent.red, accent.green, accent.blue, accent.alpha);
            }
        }
    }
}

void SearchResultsPage::hide_progress_wave() {
    gtk_widget_set_visible(progress_wave_container_.get(), FALSE);
    if (progress_wave_) {
        progress_wave_->set_playing(false);
    }
}
```

---

## PHASE 14: CONTEXT MENUS (Universal)

### 14.1 TrackRow Context Menu (Already in TrackRow.cpp - Just Enable)
```cpp
// TrackRow.cpp already has create_context_menu() with:
// Play | Like/Unlike | Play Next | Add to Queue | Remove from Queue | Play Last | Add to Playlist...
// Just ensure it's called in SearchResultsPage track row creation
```

### 14.2 Album/Artist Tile Context Menus (Already in AppleAlbumTile/AppleArtistTile)
```cpp
// Already implemented - just ensure callbacks are set in populate_* methods
```

### 14.3 Playlist Item Context Menu (Already in PlaylistItem.cpp)
```cpp
// Already implemented
```

---

## PHASE 15: QUERY HIGHLIGHTING

### 15.1 highlight_query_in_text()
```cpp
// NEW METHOD
std::string SearchResultsPage::highlight_query_in_text(const std::string& text) const {
    if (current_query_.empty() || text.empty()) return text;
    
    std::string result = text;
    std::string query = current_query_;
    
    // Case-insensitive search
    std::string lower_text = text;
    std::string lower_query = query;
    std::transform(lower_text.begin(), lower_text.end(), lower_text.begin(), ::tolower);
    std::transform(lower_query.begin(), lower_query.end(), lower_query.begin(), ::tolower);
    
    size_t pos = 0;
    while ((pos = lower_text.find(lower_query, pos)) != std::string::npos) {
        // Insert markup before
        result.insert(pos, "<span weight=\"bold\" foreground=\"@accent_color\">");
        pos += strlen("<span weight=\"bold\" foreground=\"@accent_color\">");
        // Insert markup after
        pos += query.length();
        result.insert(pos, "</span>");
        pos += strlen("</span>");
        // Update lower_text for next search
        lower_text = result;
        std::transform(lower_text.begin(), lower_text.end(), lower_text.begin(), ::tolower);
    }
    
    return result;
}
```

### 15.2 Apply to Labels (in populate methods)
```cpp
// In populate_album_tiles, populate_artist_tiles, populate_track_rows:
// After creating tile/row, apply highlight:

std::string highlighted_title = highlight_query_in_text(album.title);
if (highlighted_title != album.title) {
    gtk_label_set_markup(GTK_LABEL(tile->get_name_label()), highlighted_title.c_str());
}
```