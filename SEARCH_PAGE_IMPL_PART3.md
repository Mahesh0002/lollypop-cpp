# Search Page Implementation Plan - Part 3: Search Logic & Results Processing

---

## PHASE 3: SEARCH ENTRY & DEBOUNCE

### 3.1 on_search_changed() - Debounce with Spinner
```cpp
// REPLACE existing search-changed handler
void SearchResultsPage::on_search_changed() {
    cancel_debounce();
    
    const char* text = gtk_editable_get_text(GTK_EDITABLE(search_entry_.get()));
    pending_query_ = text ? text : "";
    
    // Show spinner in search entry
    gtk_entry_set_progress_pulse_step(GTK_ENTRY(search_entry_.get()), 0.1);
    is_searching_ = true;
    gtk_entry_progress_pulse(GTK_ENTRY(search_entry_.get()));
    
    debounce_source_id_ = g_timeout_add(250, [](gpointer data) -> gboolean {
        auto* self = static_cast<SearchResultsPage*>(data);
        self->is_searching_ = false;
        gtk_entry_set_progress_pulse_step(GTK_ENTRY(self->search_entry_.get()), 0.0);
        if (self->alive_ && *self->alive_ && !self->pending_query_.empty()) {
            self->search(self->pending_query_);
        }
        return G_SOURCE_REMOVE;
    }, this);
}
```

### 3.2 on_search_activated() - Explicit Search
```cpp
// REPLACE existing on_search_activated
void SearchResultsPage::on_search_activated() {
    cancel_debounce();
    if (!library_service_) return;
    
    const char* text = gtk_editable_get_text(GTK_EDITABLE(search_entry_.get()));
    std::string query = text ? text : "";
    
    // Trim
    size_t start = query.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) {
        show_empty_state("Enter a search term");
        return;
    }
    size_t end = query.find_last_not_of(" \t\r\n");
    query = query.substr(start, end - start + 1);
    
    // Add to recent queries
    add_recent_query(query);
    
    // Push history
    push_history(query, config_.scope, 0.0);
    
    // Execute search
    search(query);
}
```

### 3.3 Recent Queries Management
```cpp
// NEW METHODS
void SearchResultsPage::add_recent_query(const std::string& query) {
    if (query.empty()) return;
    
    // Remove if exists
    auto it = std::find(config_.recent_queries.begin(), config_.recent_queries.end(), query);
    if (it != config_.recent_queries.end()) {
        config_.recent_queries.erase(it);
    }
    
    // Add to front
    config_.recent_queries.insert(config_.recent_queries.begin(), query);
    
    // Limit to 15
    if (config_.recent_queries.size() > 15) {
        config_.recent_queries.resize(15);
    }
    
    save_search_config();
    rebuild_recent_queries_popover();
}

void SearchResultsPage::rebuild_recent_queries_popover() {
    if (!recent_queries_popover_) return;
    
    GtkWidget* list = gtk_list_box_new();
    gtk_widget_add_css_class(list, "recent-queries-list");
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_SINGLE);
    
    // "Clear history" header
    GtkWidget* clear_row = gtk_button_new_with_label("Clear search history");
    gtk_widget_add_css_class(clear_row, "recent-queries-clear");
    gtk_button_set_has_frame(GTK_BUTTON(clear_row), FALSE);
    g_signal_connect(clear_row, "clicked", G_CALLBACK(+[](GtkButton*, gpointer ud) {
        auto* self = static_cast<SearchResultsPage*>(ud);
        self->config_.recent_queries.clear();
        self->save_search_config();
        self->rebuild_recent_queries_popover();
    }), this);
    gtk_list_box_append(GTK_LIST_BOX(list), clear_row);
    
    // Recent queries
    for (const auto& q : config_.recent_queries) {
        GtkWidget* row = gtk_button_new_with_label(q.c_str());
        gtk_widget_add_css_class(row, "recent-query-row");
        gtk_button_set_has_frame(GTK_BUTTON(row), FALSE);
        gtk_widget_set_hexpand(row, TRUE);
        gtk_label_set_xalign(GTK_LABEL(gtk_button_get_child(GTK_BUTTON(row))), 0.0);
        g_signal_connect(row, "clicked", G_CALLBACK(+[](GtkButton* btn, gpointer ud) {
            auto* self = static_cast<SearchResultsPage*>(ud);
            const char* label = gtk_button_get_label(btn);
            if (label) {
                gtk_editable_set_text(GTK_EDITABLE(self->search_entry_.get()), label);
                self->on_search_activated();
            }
            gtk_popover_popdown(GTK_POPOVER(self->recent_queries_popover_));
        }), this);
        gtk_list_box_append(GTK_LIST_BOX(list), row);
    }
    
    gtk_popover_set_child(GTK_POPOVER(recent_queries_popover_), list);
}

void SearchResultsPage::show_recent_queries_popover() {
    if (!recent_queries_popover_) {
        recent_queries_popover_.reset(gtk_popover_new());
        g_object_ref_sink(recent_queries_popover_.get());
        gtk_widget_add_css_class(recent_queries_popover_.get(), "recent-queries-popover");
        gtk_popover_set_parent(GTK_POPOVER(recent_queries_popover_), search_entry_.get());
        gtk_popover_set_position(GTK_POPOVER(recent_queries_popover_), GTK_POS_BOTTOM);
    }
    rebuild_recent_queries_popover();
    gtk_widget_set_visible(recent_queries_popover_.get(), TRUE);
}
```

---

## PHASE 4: FILTER CHIPS (Local / Cloud / Genres)

### 4.1 setup_filter_chips()
```cpp
// NEW METHOD
void SearchResultsPage::setup_filter_chips() {
    // Local Library chip
    auto make_chip = [this](const char* label, const char* icon, const char* filter_id) {
        GtkWidget* chip = gtk_check_button_new_with_label(label);
        gtk_widget_add_css_class(chip, "pill");
        gtk_widget_add_css_class(chip, "search-filter-chip");
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(chip), true); // default
        g_signal_connect(chip, "toggled", G_CALLBACK(+[](GtkToggleButton* btn, gpointer ud) {
            auto* self = static_cast<SearchResultsPage*>(ud);
            const char* id = static_cast<const char*>(g_object_get_data(G_OBJECT(btn), "filter-id"));
            bool active = gtk_toggle_button_get_active(btn);
            self->on_filter_chip_toggled(id, active);
        }), this);
        g_object_set_data(G_OBJECT(chip), "filter-id", (gpointer)filter_id);
        gtk_widget_set_visible(chip, TRUE);
        return chip;
    };
    
    GtkWidget* local_chip = make_chip("Local Library", "harddrive-symbolic", "local");
    GtkWidget* cloud_chip = make_chip("Cloud Library", "cloud-symbolic", "cloud");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(cloud_chip), config_.cloud_browse_mode);
    GtkWidget* genres_chip = make_chip("Genres", "tag-symbolic", "genres");
    
    gtk_box_append(GTK_BOX(filter_chips_box_.get()), local_chip);
    gtk_box_append(GTK_BOX(filter_chips_box_.get()), cloud_chip);
    gtk_box_append(GTK_BOX(filter_chips_box_.get()), genres_chip);
}

void SearchResultsPage::on_filter_chip_toggled(const std::string& filter, bool active) {
    if (filter == "cloud") {
        config_.cloud_browse_mode = active;
        save_search_config();
        if (current_query_.empty()) {
            if (active) load_cloud_library();
            else search(current_query_);
        }
    } else if (filter == "genres" && active) {
        // Show genre filter popover (only for Songs scope)
        if (config_.scope == SearchScope::Songs || config_.scope == SearchScope::All) {
            setup_genre_filter_popover(SearchSectionType::Songs);
        }
    }
    save_search_config();
}
```

---

## PHASE 5: SCOPE PILLS

### 5.1 setup_scope_pills()
```cpp
// NEW METHOD
void SearchResultsPage::setup_scope_pills() {
    auto make_pill = [this](const char* label, const char* icon_name, SearchSectionType type) -> GtkWidget* {
        GtkWidget* pill = gtk_button_new();
        gtk_widget_add_css_class(pill, "pill");
        gtk_widget_add_css_class(pill, "search-scope-pill");
        
        GtkWidget* box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        gtk_widget_set_visible(box, TRUE);
        
        if (icon_name) {
            GtkWidget* icon = gtk_image_new_from_icon_name(icon_name);
            gtk_image_set_pixel_size(GTK_IMAGE(icon), 16);
            gtk_widget_set_visible(icon, TRUE);
            gtk_box_append(GTK_BOX(box), icon);
        }
        
        GtkWidget* lbl = gtk_label_new(label);
        gtk_widget_add_css_class(lbl, "search-scope-pill-label");
        gtk_widget_set_visible(lbl, TRUE);
        gtk_box_append(GTK_BOX(box), lbl);
        
        // Count badge
        GtkWidget* badge = gtk_label_new("");
        gtk_widget_add_css_class(badge, "search-scope-pill-badge");
        gtk_widget_set_visible(badge, FALSE);
        gtk_box_append(GTK_BOX(box), badge);
        
        gtk_button_set_child(GTK_BUTTON(pill), box);
        g_object_set_data(G_OBJECT(pill), "scope-type", GINT_TO_POINTER(static_cast<int>(type)));
        
        g_signal_connect(pill, "clicked", G_CALLBACK(+[](GtkButton* btn, gpointer ud) {
            auto* self = static_cast<SearchResultsPage*>(ud);
            auto type = static_cast<SearchSectionType>(GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "scope-type")));
            self->on_scope_pill_clicked(type);
        }), this);
        
        gtk_widget_set_visible(pill, TRUE);
        return pill;
    };
    
    GtkWidget* all_pill = make_pill("All", "view-list-symbolic", SearchSectionType::Songs);
    GtkWidget* songs_pill = make_pill("Songs", "audio-x-generic-symbolic", SearchSectionType::Songs);
    GtkWidget* albums_pill = make_pill("Albums", "folder-music-symbolic", SearchSectionType::Albums);
    GtkWidget* artists_pill = make_pill("Artists", "avatar-default-symbolic", SearchSectionType::Artists);
    GtkWidget* playlists_pill = make_pill("Playlists", "view-list-symbolic", SearchSectionType::Playlists);
    GtkWidget* genres_pill = make_pill("Genres", "tag-symbolic", SearchSectionType::Genres);
    
    gtk_box_append(GTK_BOX(scope_pills_box_.get()), all_pill);
    gtk_box_append(GTK_BOX(scope_pills_box_.get()), songs_pill);
    gtk_box_append(GTK_BOX(scope_pills_box_.get()), albums_pill);
    gtk_box_append(GTK_BOX(scope_pills_box_.get()), artists_pill);
    gtk_box_append(GTK_BOX(scope_pills_box_.get()), playlists_pill);
    gtk_box_append(GTK_BOX(scope_pills_box_.get()), genres_pill);
}

void SearchResultsPage::on_scope_pill_clicked(SearchSectionType type) {
    // Map to SearchScope
    SearchScope scope = SearchScope::All;
    switch (type) {
        case SearchSectionType::Songs: scope = SearchScope::Songs; break;
        case SearchSectionType::Albums: scope = SearchScope::Albums; break;
        case SearchSectionType::Artists: scope = SearchScope::Artists; break;
        // Playlists/Genres not in SearchScope enum - handle separately
    }
    
    if (scope != SearchScope::All) {
        config_.scope = scope;
        save_search_config();
        set_scope(scope);
    }
    
    // Show corresponding section
    show_section(type);
    update_scope_pill_counts();
}
```

---

## PHASE 6: ENHANCED RESULTS PROCESSING

### 6.1 apply_sectioned_results_enhanced()
```cpp
// REPLACE apply_sectioned_results
void SearchResultsPage::apply_sectioned_results(uint64_t generation, std::vector<Track>&& tracks) {
    if (generation != current_generation_) return;
    
    is_searching_ = false;
    
    // Clear all sections
    for (auto& section : sections_) {
        clear_section(section.type);
    }
    
    if (tracks.empty()) {
        // Show empty states per section
        for (auto& section : sections_) {
            if (section.visible) {
                gtk_widget_set_visible(section.empty_state, TRUE);
                gtk_widget_set_visible(section.container, FALSE);
            }
        }
        show_empty_state("No results found for \"" + current_query_ + "\"");
        return;
    }
    
    // Store full track IDs for playback
    result_track_ids_.clear();
    result_track_ids_.reserve(tracks.size());
    for (const auto& track : tracks) result_track_ids_.push_back(track.id);
    
    // Extract structured data
    auto albums = extract_albums_from_tracks(tracks);
    auto artists = extract_artists_from_tracks(tracks);
    auto playlists = extract_playlists_from_tracks(tracks);
    auto genres = extract_genres_from_tracks(tracks);
    
    // Top Results (first 5 tracks)
    const auto top_count = std::min<size_t>(5, tracks.size());
    top_results_.assign(tracks.begin(), tracks.begin() + static_cast<std::vector<Track>::difference_type>(top_count));
    
    // Render per section based on scope
    switch (config_.scope) {
        case SearchScope::All:
            render_songs_section(tracks);
            render_albums_section(tracks);
            render_artists_section(tracks);
            render_playlists_section(playlists);
            render_genres_section(genres);
            break;
        case SearchScope::Songs:
            render_songs_section(tracks);
            break;
        case SearchScope::Albums:
            render_albums_section(tracks);
            break;
        case SearchScope::Artists:
            render_artists_section(tracks);
            break;
    }
    
    // Update palette from top result
    update_palette_from_top_result(tracks);
    
    // Update scope pill counts
    update_scope_pill_counts();
    
    // Push history with scroll
    push_history(current_query_, config_.scope, 0.0);
}
```

### 6.2 Extraction Helpers
```cpp
// NEW METHODS
std::vector<Album> SearchResultsPage::extract_albums_from_tracks(const std::vector<Track>& tracks) {
    std::vector<Album> albums;
    std::unordered_set<std::string> seen;
    
    for (const auto& track : tracks) {
        if (track.album.empty()) continue;
        std::string key = track.album + "||" + track.artist;
        if (!seen.insert(key).second) continue;
        
        Album album;
        album.title = track.album;
        album.artist = track.artist;
        album.year = track.year;
        album.artwork_path = track.artwork_path;
        album.track_ids.push_back(track.id);
        albums.push_back(std::move(album));
    }
    
    // Count tracks per album
    for (auto& album : albums) {
        album.track_count = static_cast<int>(
            std::count_if(tracks.begin(), tracks.end(),
                [&album](const Track& t) { return t.album == album.title; }));
    }
    
    return albums;
}

std::vector<Artist> SearchResultsPage::extract_artists_from_tracks(const std::vector<Track>& tracks) {
    std::vector<Artist> artists;
    std::unordered_set<std::string> seen;
    
    for (const auto& track : tracks) {
        if (track.artist.empty()) continue;
        if (!seen.insert(track.artist).second) continue;
        
        Artist artist;
        artist.name = track.artist;
        artist.artwork_path = track.artwork_path;
        artist.album_ids.push_back(track.album); // Simplified
        artist.track_ids.push_back(track.id);
        artists.push_back(std::move(artist));
    }
    
    // Count tracks per artist
    for (auto& artist : artists) {
        artist.track_count = static_cast<int>(
            std::count_if(tracks.begin(), tracks.end(),
                [&artist](const Track& t) { return t.artist == artist.name; }));
    }
    
    return artists;
}

struct GenreEntry {
    std::string name;
    size_t album_count = 0;
    size_t track_count = 0;
    std::string artwork_path;
    std::vector<std::string> track_ids;
};

std::vector<GenreEntry> SearchResultsPage::extract_genres_from_tracks(const std::vector<Track>& tracks) {
    std::map<std::string, GenreEntry> genre_map;
    
    for (const auto& track : tracks) {
        if (track.genre.empty()) continue;
        auto& entry = genre_map[track.genre];
        entry.name = track.genre;
        entry.track_count++;
        entry.track_ids.push_back(track.id);
        if (entry.artwork_path.empty()) entry.artwork_path = track.artwork_path;
        if (!track.album.empty()) {
            // Count unique albums per genre
            // Simplified - would need proper album deduplication
        }
    }
    
    std::vector<GenreEntry> genres;
    for (auto& [_, entry] : genre_map) {
        entry.album_count = 0; // Calculate properly if needed
        genres.push_back(std::move(entry));
    }
    
    return genres;
}

std::vector<Playlist> SearchResultsPage::extract_playlists_from_tracks(const std::vector<Track>& tracks) {
    // Search playlists by name matching query
    if (!library_service_) return {};
    auto all_playlists = library_service_->get_all_playlists();
    std::vector<Playlist> matched;
    
    std::string lower_query = current_query_;
    std::transform(lower_query.begin(), lower_query.end(), lower_query.begin(), ::tolower);
    
    for (auto& pl : all_playlists) {
        std::string lower_name = pl.name;
        std::transform(lower_name.begin(), lower_name.end(), lower_name.begin(), ::tolower);
        if (lower_name.find(lower_query) != std::string::npos) {
            matched.push_back(std::move(pl));
        }
    }
    
    return matched;
}
```