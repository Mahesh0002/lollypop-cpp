# Search Page Implementation Plan - Part 2: SearchResultsPage.cpp Changes

---

## PHASE 2: CONSTRUCTOR & SETUP_UI (SearchResultsPage.cpp)

### 2.1 Constructor - Initialize New Members
```cpp
// REPLACE constructor
SearchResultsPage::SearchResultsPage(MainWindow* main_window,
                                     ILibraryService* library_service,
                                     BackendController* backend_controller)
    : main_window_(main_window),
      library_service_(library_service),
      backend_controller_(backend_controller),
      config_(),
      current_generation_(0),
      is_searching_(false),
      debounce_source_id_(0) {
    
    load_search_config();
    setup_ui();
    
    // Restore last scope
    set_scope(config_.scope);
    
    // Apply column visibility from config
    // (TrackRow options will read from config_ in make_track_row_options)
}
```

### 2.2 Destructor - Cleanup
```cpp
// ADD to destructor
SearchResultsPage::~SearchResultsPage() {
    cancel_debounce();
    cloud_job_.fetch_add(1);
    *alive_ = false;
    
    std::thread to_join;
    {
        std::lock_guard<std::mutex> lock(cloud_worker_mutex_);
        to_join = std::move(cloud_worker_);
    }
    if (to_join.joinable()) to_join.join();
    
    std::lock_guard<std::mutex> lock(g_search_mutex);
    
    // NEW: Cleanup progress wave
    if (progress_wave_) {
        progress_wave_.reset();
    }
    if (synced_lyrics_view_) {
        synced_lyrics_view_.reset();
    }
}
```

### 2.3 setup_ui() - Complete Rewrite
```cpp
// REPLACE setup_ui() entirely
void SearchResultsPage::setup_ui() {
    // Root widget - NO scroller, MiddleLibrary owns it
    GtkWidget* root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_hexpand(root, TRUE);
    gtk_widget_set_vexpand(root, TRUE);
    gtk_widget_add_css_class(root, "library-page");
    gtk_widget_add_css_class(root, "search-page");
    g_object_ref_sink(root);
    widget_.reset(root);

    // ============================================================
    // STICKY HEADER (pinned by MiddleLibrary overlay)
    // ============================================================
    sticky_header_.reset(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0));
    g_object_ref_sink(sticky_header_.get());
    gtk_widget_add_css_class(sticky_header_.get(), "search-sticky-header");
    gtk_widget_set_hexpand(sticky_header_.get(), TRUE);
    gtk_widget_set_visible(sticky_header_.get(), TRUE);
    // MiddleLibrary will add this as overlay child

    // --- Search Entry Row ---
    GtkWidget* search_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_add_css_class(search_row, "search-header-row");
    gtk_widget_set_margin_start(search_row, 24);
    gtk_widget_set_margin_end(search_row, 24);
    gtk_widget_set_margin_top(search_row, 12);
    gtk_widget_set_margin_bottom(search_row, 8);
    gtk_widget_set_hexpand(search_row, TRUE);
    gtk_widget_set_visible(search_row, TRUE);

    // Search label (collapsed when searching)
    GtkWidget* search_label = gtk_label_new("Search");
    gtk_widget_add_css_class(search_label, "search-header-title");
    gtk_label_set_xalign(GTK_LABEL(search_label), 0.0);
    gtk_widget_set_visible(search_label, TRUE);
    gtk_box_append(GTK_BOX(search_row), search_label);

    // Hero Search Entry
    search_entry_.reset(gtk_search_entry_new());
    g_object_ref_sink(search_entry_.get());
    gtk_widget_add_css_class(search_entry_.get(), "search-hero-entry");
    gtk_search_entry_set_placeholder_text(
        GTK_SEARCH_ENTRY(search_entry_.get()), 
        "Search artists, albums, tracks, playlists, genres…");
    gtk_widget_set_hexpand(search_entry_.get(), TRUE);
    gtk_widget_set_valign(search_entry_.get(), GTK_ALIGN_CENTER);
    gtk_widget_set_visible(search_entry_.get(), TRUE);
    
    // Signals
    g_signal_connect(search_entry_.get(), "activate",
        G_CALLBACK(+[](GtkSearchEntry* entry, gpointer user_data) {
            auto* self = static_cast<SearchResultsPage*>(user_data);
            self->on_search_activated();
        }), this);
    g_signal_connect(search_entry_.get(), "search-changed",
        G_CALLBACK(+[](GtkSearchEntry* entry, gpointer user_data) {
            auto* self = static_cast<SearchResultsPage*>(user_data);
            self->on_search_changed();
        }), this);
    gtk_box_append(GTK_BOX(search_row), search_entry_.get());

    // Upload to Cloud button
    upload_button_.reset(gtk_button_new());
    g_object_ref_sink(upload_button_.get());
    gtk_button_set_has_frame(GTK_BUTTON(upload_button_.get()), FALSE);
    gtk_widget_add_css_class(upload_button_.get(), "search-header-upload");
    gtk_widget_set_tooltip_text(upload_button_.get(),
                                "Download and publish tracks to the cloud library");
    accessibility::set_label(upload_button_.get(), "Upload to Cloud Library");
    GtkWidget* upload_icon = gtk_image_new_from_icon_name("cloud-upload-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(upload_icon), 18);
    gtk_button_set_child(GTK_BUTTON(upload_button_.get()), upload_icon);
    g_signal_connect(upload_button_.get(), "clicked",
        G_CALLBACK(+[](GtkButton*, gpointer user_data) {
            auto* self = static_cast<SearchResultsPage*>(user_data);
            self->on_upload_clicked();
        }), this);
    gtk_widget_set_visible(upload_button_.get(), TRUE);
    gtk_box_append(GTK_BOX(search_row), upload_button_.get());

    gtk_box_append(GTK_BOX(sticky_header_.get()), search_row);

    // --- Filter Chips Row (Local / Cloud / Genres) ---
    filter_chips_box_.reset(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8));
    g_object_ref_sink(filter_chips_box_.get());
    gtk_widget_add_css_class(filter_chips_box_.get(), "search-filter-chips");
    gtk_widget_set_margin_start(filter_chips_box_.get(), 24);
    gtk_widget_set_margin_end(filter_chips_box_.get(), 24);
    gtk_widget_set_margin_bottom(filter_chips_box_.get(), 8);
    gtk_widget_set_visible(filter_chips_box_.get(), TRUE);
    setup_filter_chips();
    gtk_box_append(GTK_BOX(sticky_header_.get()), filter_chips_box_.get());

    // --- Scope Pills Row ---
    scope_pills_box_.reset(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6));
    g_object_ref_sink(scope_pills_box_.get());
    gtk_widget_add_css_class(scope_pills_box_.get(), "search-scope-pills");
    gtk_widget_set_margin_start(scope_pills_box_.get(), 24);
    gtk_widget_set_margin_end(scope_pills_box_.get(), 24);
    gtk_widget_set_margin_bottom(scope_pills_box_.get(), 8);
    gtk_widget_set_visible(scope_pills_box_.get(), TRUE);
    setup_scope_pills();
    gtk_box_append(GTK_BOX(sticky_header_.get()), scope_pills_box_.get());

    // --- Query Label (shows "Results for 'query'") ---
    query_label_.reset(gtk_label_new(""));
    g_object_ref_sink(query_label_.get());
    gtk_widget_add_css_class(query_label_.get(), "search-query-label");
    gtk_label_set_xalign(GTK_LABEL(query_label_.get()), 0.0);
    gtk_widget_set_margin_start(query_label_.get(), 24);
    gtk_widget_set_margin_end(query_label_.get(), 24);
    gtk_widget_set_visible(query_label_.get(), TRUE);
    gtk_box_append(GTK_BOX(sticky_header_.get()), query_label_.get());

    // --- Progress Wave Container (hidden until playing) ---
    progress_wave_container_.reset(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0));
    g_object_ref_sink(progress_wave_container_.get());
    gtk_widget_add_css_class(progress_wave_container_.get(), "search-progress-container");
    gtk_widget_set_margin_start(progress_wave_container_.get(), 24);
    gtk_widget_set_margin_end(progress_wave_container_.get(), 24);
    gtk_widget_set_margin_bottom(progress_wave_container_.get(), 8);
    gtk_widget_set_visible(progress_wave_container_.get(), FALSE);
    gtk_box_append(GTK_BOX(sticky_header_.get()), progress_wave_container_.get());

    // ============================================================
    // CONTENT AREA (GtkStack for scope pages)
    // ============================================================
    content_area_.reset(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0));
    g_object_ref_sink(content_area_.get());
    gtk_widget_set_hexpand(content_area_.get(), TRUE);
    gtk_widget_set_vexpand(content_area_.get(), TRUE);
    gtk_widget_set_visible(content_area_.get(), TRUE);
    safe_box_append(GTK_BOX(root), content_area_.get());

    stack_.reset(gtk_stack_new());
    g_object_ref_sink(stack_.get());
    gtk_widget_add_css_class(stack_.get(), "search-results-stack");
    gtk_stack_set_transition_type(GTK_STACK(stack_.get()), GTK_STACK_TRANSITION_TYPE_SLIDE_LEFT_RIGHT);
    gtk_stack_set_transition_duration(GTK_STACK(stack_.get()), 200);
    gtk_widget_set_hexpand(stack_.get(), TRUE);
    gtk_widget_set_vexpand(stack_.get(), TRUE);
    gtk_widget_set_visible(stack_.get(), TRUE);
    safe_box_append(GTK_BOX(content_area_.get()), stack_.get());

    // Create all section pages in stack
    setup_stack_and_sections();

    // Global empty state (fallback)
    empty_state_.reset(gtk_box_new(GTK_ORIENTATION_VERTICAL, 16));
    g_object_ref_sink(empty_state_.get());
    gtk_widget_add_css_class(empty_state_.get(), "empty-state");
    gtk_widget_set_hexpand(empty_state_.get(), TRUE);
    gtk_widget_set_vexpand(empty_state_.get(), TRUE);
    gtk_widget_set_halign(empty_state_.get(), GTK_ALIGN_CENTER);
    gtk_widget_set_valign(empty_state_.get(), GTK_ALIGN_CENTER);
    gtk_widget_set_margin_top(empty_state_.get(), 48);
    gtk_widget_set_margin_bottom(empty_state_.get(), 48);

    GtkWidget* icon = gtk_image_new_from_icon_name("system-search-symbolic");
    gtk_widget_add_css_class(icon, "empty-state-icon");
    gtk_image_set_pixel_size(GTK_IMAGE(icon), 64);
    gtk_widget_set_halign(icon, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(icon, TRUE);
    gtk_box_append(GTK_BOX(empty_state_.get()), icon);

    empty_title_.reset(gtk_label_new("No results found"));
    g_object_ref_sink(empty_title_.get());
    gtk_widget_add_css_class(empty_title_.get(), "empty-state-title");
    gtk_label_set_xalign(GTK_LABEL(empty_title_.get()), 0.5);
    gtk_widget_set_halign(empty_title_.get(), GTK_ALIGN_CENTER);
    gtk_widget_set_visible(empty_title_.get(), TRUE);
    gtk_box_append(GTK_BOX(empty_state_.get()), empty_title_.get());

    empty_desc_.reset(gtk_label_new("Try a different search term"));
    g_object_ref_sink(empty_desc_.get());
    gtk_widget_add_css_class(empty_desc_.get(), "empty-state-description");
    gtk_label_set_xalign(GTK_LABEL(empty_desc_.get()), 0.5);
    gtk_label_set_wrap(GTK_LABEL(empty_desc_.get()), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(empty_desc_.get()), 40);
    gtk_widget_set_halign(empty_desc_.get(), GTK_ALIGN_CENTER);
    gtk_widget_set_visible(empty_desc_.get(), TRUE);
    gtk_box_append(GTK_BOX(empty_state_.get()), empty_desc_.get());

    // Initial content
    set_content(empty_state_.get());
}
```

### 2.4 setup_stack_and_sections()
```cpp
// NEW METHOD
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
```

### 2.5 create_section()
```cpp
// NEW METHOD
void SearchResultsPage::create_section(SearchSectionType type) {
    SectionData& section = sections_[static_cast<int>(type)];
    section.type = type;
    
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
```

### 2.6 Section Visibility Helpers
```cpp
// NEW METHODS
void SearchResultsPage::show_section(SearchSectionType type) {
    const char* page_name = nullptr;
    switch (type) {
        case SearchSectionType::Songs: page_name = "songs"; break;
        case SearchSectionType::Albums: page_name = "albums"; break;
        case SearchSectionType::Artists: page_name = "artists"; break;
        case SearchSectionType::Playlists: page_name = "playlists"; break;
        case SearchSectionType::Genres: page_name = "genres"; break;
    }
    gtk_stack_set_visible_child_name(GTK_STACK(stack_.get()), page_name);
    
    // Update scope pills
    update_scope_pills_for_scope(type);
}

void SearchResultsPage::update_scope_pills_for_scope(SearchSectionType type) {
    // When scope=All, show all sections in Songs page
    // When scope=Songs, show only Songs
    // When scope=Albums, show only Albums
    // etc.
    // Implementation: rebuild combined view or switch stack page
}
```