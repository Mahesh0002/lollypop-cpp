/**
 * Lollypop C++ - Songs Page Implementation
 * Sortable multi-column song table using GtkListBox with TrackRow components.
 * Lazy loading with database-backed sorting via ILibraryService.
 */

#include "ui/pages/SongsPage.hpp"
#include "main_window.hpp"
#include "services/IPlayerService.hpp"
#include "ui/components/TrackRow.hpp"
#include "ui/components/TrackListMetrics.hpp"
#include "util/safe_gtk.hpp"
#include "config/i18n.hpp"

#include <gtk/gtk.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <iostream>
#include <map>
#include <mutex>

namespace lollypop {

struct SongsPageLoadData {
    SongsPage* page;
    GObject* page_widget;  // keeps the widget alive until the idle callback runs
    std::vector<Track> tracks;
    uint64_t generation = 0;
};

static void free_load_data(gpointer data) {
    auto* load_data = static_cast<SongsPageLoadData*>(data);
    if (load_data->page_widget) g_object_unref(load_data->page_widget);
    delete load_data;
}

namespace {

std::string songs_config_path() {
    return std::string(g_get_user_config_dir()) + "/lollypop-cpp/songs.ini";
}

std::string normalize_genre_key(const std::string& value) {
    std::string key;
    for (char ch : value) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c == ' ' || c == '\t') {
            if (!key.empty()) key += ' ';
        } else {
            key += static_cast<char>(std::tolower(c));
        }
    }
    while (!key.empty() && key.back() == ' ') key.pop_back();
    return key;
}

void trim_genre_label(std::string& value) {
    const std::size_t first = value.find_first_not_of(" \t");
    if (first == std::string::npos) {
        value.clear();
        return;
    }
    const std::size_t last = value.find_last_not_of(" \t");
    value = value.substr(first, last - first + 1);
}

struct ColumnResizeState {
    TrackColumnRole left_role;
    TrackColumnRole right_role;
    int start_left_width = 0;
    int start_right_width = 0;
};

void delete_column_resize_state(gpointer data) {
    delete static_cast<ColumnResizeState*>(data);
}

} // namespace

void SongsPage::load_songs_state() {
    GKeyFile* key_file = g_key_file_new();
    if (!g_key_file_load_from_file(key_file, songs_config_path().c_str(),
                                   G_KEY_FILE_NONE, nullptr)) {
        g_key_file_unref(key_file);
        return;
    }
    const std::string group = "songs";
    if (gchar* sort = g_key_file_get_string(key_file, group.c_str(),
                                             "sort_column", nullptr)) {
        static const char* valid[] = {"title",   "artist", "album",   "year",
                                      "genre",   "date_added", "duration",
                                      "play_count", "liked"};
        for (const char* candidate : valid) {
            if (std::string(sort) == candidate) {
                sort_column_ = sort;
                break;
            }
        }
        g_free(sort);
    }
    if (g_key_file_has_key(key_file, group.c_str(), "sort_ascending", nullptr)) {
        sort_ascending_ = g_key_file_get_boolean(key_file, group.c_str(),
                                                 "sort_ascending", nullptr);
    }
    if (gchar* genre = g_key_file_get_string(key_file, group.c_str(),
                                              "genre_filter", nullptr)) {
        genre_filter_ = genre;
        g_free(genre);
    }
    auto load_column = [&](const char* key, bool& target) {
        const std::string name = std::string("col_") + key;
        if (g_key_file_has_key(key_file, group.c_str(), name.c_str(), nullptr)) {
            target = g_key_file_get_boolean(key_file, group.c_str(),
                                            name.c_str(), nullptr);
        }
    };
    load_column("artist", visible_columns_.artist);
    load_column("album", visible_columns_.album);
    load_column("year", visible_columns_.year);
    load_column("genre", visible_columns_.genre);
    load_column("date_added", visible_columns_.date_added);
    load_column("duration", visible_columns_.duration);
    load_column("play_count", visible_columns_.play_count);
    load_column("favourite", visible_columns_.favourite);
    const struct {
        const char* field;
        TrackColumnRole role;
    } widths[] = {
        {"title", TrackColumnRole::Title},
        {"artist", TrackColumnRole::Artist},
        {"album", TrackColumnRole::Album},
        {"year", TrackColumnRole::Year},
        {"genre", TrackColumnRole::Genre},
        {"date_added", TrackColumnRole::DateAdded},
        {"duration", TrackColumnRole::Duration},
        {"play_count", TrackColumnRole::PlayCount},
    };
    for (const auto& entry : widths) {
        const std::string key = std::string("colwidth_") + entry.field;
        if (g_key_file_has_key(key_file, group.c_str(), key.c_str(), nullptr)) {
            set_track_column_width_override(
                entry.role,
                g_key_file_get_integer(key_file, group.c_str(), key.c_str(),
                                       nullptr));
        }
    }
    g_key_file_unref(key_file);
}

void SongsPage::save_songs_state() {
    GKeyFile* key_file = g_key_file_new();
    const std::string path = songs_config_path();
    g_key_file_load_from_file(key_file, path.c_str(), G_KEY_FILE_KEEP_COMMENTS,
                              nullptr);
    const std::string group = "songs";
    g_key_file_set_string(key_file, group.c_str(), "sort_column",
                          sort_column_.c_str());
    g_key_file_set_boolean(key_file, group.c_str(), "sort_ascending",
                           sort_ascending_);
    g_key_file_set_string(key_file, group.c_str(), "genre_filter",
                          genre_filter_.c_str());
    auto save_column = [&](const char* key, bool value) {
        g_key_file_set_boolean(key_file, group.c_str(),
                               (std::string("col_") + key).c_str(), value);
    };
    save_column("artist", visible_columns_.artist);
    save_column("album", visible_columns_.album);
    save_column("year", visible_columns_.year);
    save_column("genre", visible_columns_.genre);
    save_column("date_added", visible_columns_.date_added);
    save_column("duration", visible_columns_.duration);
    save_column("play_count", visible_columns_.play_count);
    save_column("favourite", visible_columns_.favourite);
    const struct {
        const char* field;
        TrackColumnRole role;
    } widths[] = {
        {"title", TrackColumnRole::Title},
        {"artist", TrackColumnRole::Artist},
        {"album", TrackColumnRole::Album},
        {"year", TrackColumnRole::Year},
        {"genre", TrackColumnRole::Genre},
        {"date_added", TrackColumnRole::DateAdded},
        {"duration", TrackColumnRole::Duration},
        {"play_count", TrackColumnRole::PlayCount},
    };
    for (const auto& entry : widths) {
        g_key_file_set_integer(
            key_file, group.c_str(),
            (std::string("colwidth_") + entry.field).c_str(),
            track_column_width_override(entry.role));
    }
    g_key_file_save_to_file(key_file, path.c_str(), nullptr);
    g_key_file_unref(key_file);
}

SongsPage::SongsPage(MainWindow* main_window, ILibraryService* library_service)
    : host_("folder-music-symbolic", _("No songs found"),
            _("Try a different genre filter or add music to your library."),
            _("Songs unavailable"),
            _("The library could not be loaded. Try again."),
            [this] { refresh(); }),
      main_window_(main_window), library_service_(library_service),
      sort_column_("title"), sort_ascending_(true), genre_filter_(""), generation_(0),
      loading_(false), loaded_count_(0), total_count_(0) {
    load_songs_state();
    setup_ui();
    host_.set_empty_action(_("Clear genre filter"),
                           [this] { set_genre_filter(""); });
    host_.set_empty_action_visible(false);
}

SongsPage::~SongsPage() {
    if (widget_) {
        g_object_set_data(G_OBJECT(widget_.get()), "songs-page-owner", nullptr);
    }
}

void SongsPage::setup_ui() {
    // Root widget is a Box containing header + ListBox (both implement GtkScrollable)
    // MiddleLibrary provides the single shared scrolled window
    GtkWidget* main_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_hexpand(main_box, TRUE);
    gtk_widget_set_vexpand(main_box, TRUE);
    gtk_widget_set_visible(main_box, TRUE);
    g_object_set_data(G_OBJECT(main_box), "songs-page-owner", this);

    create_header();

    // Track list - ListBox directly (implements GtkScrollable)
    list_box_.reset(gtk_list_box_new());
    g_object_ref_sink(list_box_.get());
    gtk_widget_add_css_class(list_box_.get(), "songs-list");
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(list_box_.get()),
                                    GTK_SELECTION_NONE);
    gtk_widget_set_hexpand(list_box_.get(), TRUE);
    gtk_widget_set_vexpand(list_box_.get(), TRUE);
    gtk_widget_set_visible(list_box_.get(), TRUE);

    // Scroll-to-load is wired by MiddleLibrary through the shared adjustment.

    safe_box_append(GTK_BOX(main_box), header_box_.get());
    safe_box_append(GTK_BOX(main_box), list_box_.get());

    widget_.reset(main_box);
    g_object_ref_sink(widget_.get());
    host_.set_content(widget_.get());
}

void SongsPage::create_header() {
    // Filter row and sort-label row live together in header_box_, which
    // MiddleLibrary pins in its sticky overlay, so the active genre filter
    // stays visible (and clearable) while rows scroll underneath.
    header_box_.reset(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0));
    g_object_ref_sink(header_box_.get());
    gtk_widget_add_css_class(header_box_.get(), "songs-header");
    gtk_widget_set_margin_start(header_box_.get(),
                                track_list_metrics::kSideMargin);
    gtk_widget_set_margin_end(header_box_.get(),
                              track_list_metrics::kSideMargin);
    gtk_widget_set_margin_top(header_box_.get(), 0);
    gtk_widget_set_margin_bottom(header_box_.get(), 0);
    gtk_widget_set_hexpand(header_box_.get(), TRUE);

    filter_box_.reset(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0));
    g_object_ref_sink(filter_box_.get());
    gtk_widget_add_css_class(filter_box_.get(), "songs-filter-row");
    gtk_widget_set_margin_top(filter_box_.get(), 6);
    gtk_widget_set_margin_bottom(filter_box_.get(), 2);
    gtk_widget_set_hexpand(filter_box_.get(), TRUE);
    gtk_widget_set_visible(filter_box_.get(), TRUE);
    safe_box_append(GTK_BOX(header_box_.get()), filter_box_.get());

    // Searchable genre picker: menu button whose popover holds a search
    // entry and one counted row per genre. Rows are rebuilt on refresh.
    genre_button_ = gtk_menu_button_new();
    gtk_widget_add_css_class(genre_button_, "songs-genre-filter");
    gtk_widget_set_tooltip_text(genre_button_, _("Filter by genre"));
    gtk_accessible_update_property(GTK_ACCESSIBLE(genre_button_),
                                   GTK_ACCESSIBLE_PROPERTY_LABEL,
                                   _("Filter by genre"), -1);
    gtk_widget_set_halign(genre_button_, GTK_ALIGN_START);
    gtk_widget_set_size_request(genre_button_, 160, -1);

    GtkWidget* button_content = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_visible(button_content, TRUE);
    genre_button_label_ = gtk_label_new(_("All Genres"));
    gtk_label_set_ellipsize(GTK_LABEL(genre_button_label_), PANGO_ELLIPSIZE_END);
    gtk_label_set_xalign(GTK_LABEL(genre_button_label_), 0.0);
    gtk_widget_set_hexpand(genre_button_label_, TRUE);
    gtk_widget_set_visible(genre_button_label_, TRUE);
    gtk_box_append(GTK_BOX(button_content), genre_button_label_);
    GtkWidget* arrow = gtk_image_new_from_icon_name("pan-down-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(arrow), 12);
    gtk_widget_set_visible(arrow, TRUE);
    gtk_box_append(GTK_BOX(button_content), arrow);
    gtk_menu_button_set_child(GTK_MENU_BUTTON(genre_button_), button_content);

    genre_popover_ = gtk_popover_new();
    gtk_widget_add_css_class(genre_popover_, "genre-picker-popover");
    GtkWidget* popover_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_margin_top(popover_box, 8);
    gtk_widget_set_margin_bottom(popover_box, 8);
    gtk_widget_set_margin_start(popover_box, 8);
    gtk_widget_set_margin_end(popover_box, 8);
    gtk_widget_set_visible(popover_box, TRUE);

    genre_search_ = gtk_search_entry_new();
    gtk_widget_add_css_class(genre_search_, "genre-picker-search");
    gtk_entry_set_placeholder_text(GTK_ENTRY(genre_search_), _("Search genres"));
    gtk_accessible_update_property(GTK_ACCESSIBLE(genre_search_),
                                   GTK_ACCESSIBLE_PROPERTY_LABEL,
                                   _("Search genres"), -1);
    gtk_widget_set_visible(genre_search_, TRUE);
    g_signal_connect(genre_search_, "search-changed",
                     G_CALLBACK(on_genre_search_changed), this);
    gtk_box_append(GTK_BOX(popover_box), genre_search_);

    GtkWidget* genre_scroller = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(genre_scroller),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_propagate_natural_height(
        GTK_SCROLLED_WINDOW(genre_scroller), TRUE);
    gtk_scrolled_window_set_min_content_height(
        GTK_SCROLLED_WINDOW(genre_scroller), 120);
    gtk_scrolled_window_set_max_content_height(
        GTK_SCROLLED_WINDOW(genre_scroller), 320);
    gtk_widget_set_visible(genre_scroller, TRUE);

    genre_list_ = gtk_list_box_new();
    gtk_widget_add_css_class(genre_list_, "genre-picker-list");
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(genre_list_),
                                    GTK_SELECTION_NONE);
    gtk_widget_set_visible(genre_list_, TRUE);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(genre_scroller),
                                  genre_list_);
    gtk_box_append(GTK_BOX(popover_box), genre_scroller);

    gtk_popover_set_child(GTK_POPOVER(genre_popover_), popover_box);
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(genre_button_), genre_popover_);
    g_signal_connect(genre_popover_, "show",
                     G_CALLBACK(on_genre_popover_shown), this);
    gtk_box_append(GTK_BOX(filter_box_.get()), genre_button_);

    GtkWidget* clear_button =
        gtk_button_new_from_icon_name("window-close-symbolic");
    gtk_button_set_has_frame(GTK_BUTTON(clear_button), FALSE);
    gtk_widget_add_css_class(clear_button, "songs-filter-clear");
    if (GtkWidget* icon = gtk_button_get_child(GTK_BUTTON(clear_button))) {
        gtk_image_set_pixel_size(GTK_IMAGE(icon), 14);
    }
    gtk_widget_set_tooltip_text(clear_button, _("Clear genre filter"));
    gtk_accessible_update_property(GTK_ACCESSIBLE(clear_button),
                                   GTK_ACCESSIBLE_PROPERTY_LABEL,
                                   _("Clear genre filter"), -1);
    gtk_widget_set_valign(clear_button, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(clear_button, FALSE);
    g_signal_connect(clear_button, "clicked",
                     G_CALLBACK(on_genre_clear_clicked), this);
    genre_clear_button_ = clear_button;
    gtk_box_append(GTK_BOX(filter_box_.get()), clear_button);

    GtkWidget* count_label = gtk_label_new("");
    gtk_widget_add_css_class(count_label, "songs-filter-count");
    gtk_label_set_ellipsize(GTK_LABEL(count_label), PANGO_ELLIPSIZE_END);
    gtk_widget_set_valign(count_label, GTK_ALIGN_CENTER);
    gtk_widget_set_margin_start(count_label, 10);
    gtk_widget_set_hexpand(count_label, FALSE);
    gtk_widget_set_visible(count_label, TRUE);
    genre_count_label_ = count_label;
    gtk_box_append(GTK_BOX(filter_box_.get()), count_label);

    add_column_menu_button(filter_box_.get());

    rebuild_genre_filter();
    rebuild_header_columns();
}

GtkWidget* SongsPage::make_genre_row(const std::string& value,
                                     const std::string& label, int count) {
    GtkWidget* row = gtk_button_new();
    gtk_button_set_has_frame(GTK_BUTTON(row), FALSE);
    gtk_widget_add_css_class(row, "genre-picker-row");
    gtk_widget_set_hexpand(row, TRUE);
    gtk_widget_set_visible(row, TRUE);
    g_object_set_data_full(G_OBJECT(row), "genre-value",
                           g_strdup(value.c_str()), g_free);
    g_object_set_data_full(G_OBJECT(row), "genre-search-key",
                           g_strdup(normalize_genre_key(label).c_str()), g_free);
    g_signal_connect(row, "clicked", G_CALLBACK(on_genre_row_clicked), this);

    GtkWidget* content = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_visible(content, TRUE);

    GtkWidget* check = gtk_image_new_from_icon_name("object-select-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(check), 12);
    gtk_widget_set_visible(check, FALSE);
    g_object_set_data(G_OBJECT(row), "genre-check", check);
    gtk_box_append(GTK_BOX(content), check);

    GtkWidget* name = gtk_label_new(label.c_str());
    gtk_widget_add_css_class(name, "genre-picker-name");
    gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_END);
    gtk_label_set_xalign(GTK_LABEL(name), 0.0);
    gtk_widget_set_hexpand(name, TRUE);
    gtk_widget_set_visible(name, TRUE);
    gtk_box_append(GTK_BOX(content), name);

    GtkWidget* count_label = gtk_label_new(std::to_string(count).c_str());
    gtk_widget_add_css_class(count_label, "genre-picker-count");
    gtk_widget_set_visible(count_label, TRUE);
    gtk_box_append(GTK_BOX(content), count_label);

    gtk_button_set_child(GTK_BUTTON(row), content);
    return row;
}

void SongsPage::rebuild_genre_filter() {
    if (!genre_list_ || !library_service_) return;

    // Merge case/whitespace variants (the storage filter matches
    // case-insensitively, so one picker entry covers them all).
    std::map<std::string, std::pair<std::string, int>> merged;
    genre_total_tracks_ = 0;
    for (const auto& [genre, count] : library_service_->get_genre_track_counts()) {
        std::string label = genre;
        trim_genre_label(label);
        if (label.empty()) continue;
        auto& entry = merged[normalize_genre_key(label)];
        if (entry.first.empty()) entry.first = label;
        entry.second += count;
        genre_total_tracks_ += count;
    }

    safe_list_box_remove_all(GTK_LIST_BOX(genre_list_));
    safe_list_box_append(GTK_LIST_BOX(genre_list_),
                         make_genre_row("", _("All Genres"), genre_total_tracks_));
    bool filter_present = genre_filter_.empty() ||
        merged.count(normalize_genre_key(genre_filter_)) > 0;
    for (const auto& [key, entry] : merged) {
        (void)key;
        safe_list_box_append(GTK_LIST_BOX(genre_list_),
                             make_genre_row(entry.first, entry.first,
                                            entry.second));
    }
    // Keep a programmatically-set filter selectable even when absent from
    // the current library snapshot.
    if (!filter_present) {
        safe_list_box_append(GTK_LIST_BOX(genre_list_),
                             make_genre_row(genre_filter_, genre_filter_, 0));
    }
    refresh_genre_rows();
    apply_genre_search();
}

void SongsPage::refresh_genre_rows() {
    if (!genre_list_) return;
    const std::string active = normalize_genre_key(genre_filter_);
    for (GtkWidget* child = gtk_widget_get_first_child(genre_list_); child;
         child = gtk_widget_get_next_sibling(child)) {
        GtkWidget* row = GTK_IS_LIST_BOX_ROW(child)
            ? gtk_list_box_row_get_child(GTK_LIST_BOX_ROW(child))
            : child;
        if (!row) continue;
        const char* value = static_cast<const char*>(
            g_object_get_data(G_OBJECT(row), "genre-value"));
        GtkWidget* check = static_cast<GtkWidget*>(
            g_object_get_data(G_OBJECT(row), "genre-check"));
        if (!check) continue;
        const std::string key = normalize_genre_key(value ? value : "");
        gtk_widget_set_visible(check,
                               key == active ? TRUE : FALSE);
    }
}

void SongsPage::apply_genre_search() {
    if (!genre_list_ || !genre_search_) return;
    const char* text = gtk_editable_get_text(GTK_EDITABLE(genre_search_));
    const std::string query = normalize_genre_key(text ? text : "");
    for (GtkWidget* child = gtk_widget_get_first_child(genre_list_); child;
         child = gtk_widget_get_next_sibling(child)) {
        GtkWidget* row = GTK_IS_LIST_BOX_ROW(child)
            ? gtk_list_box_row_get_child(GTK_LIST_BOX_ROW(child))
            : child;
        if (!row) continue;
        const char* value = static_cast<const char*>(
            g_object_get_data(G_OBJECT(row), "genre-value"));
        const char* key = static_cast<const char*>(
            g_object_get_data(G_OBJECT(row), "genre-search-key"));
        const bool visible = !value || !*value || query.empty() ||
            (key && std::string(key).find(query) != std::string::npos);
        gtk_widget_set_visible(child, visible ? TRUE : FALSE);
    }
}

void SongsPage::on_genre_row_clicked(GtkButton* button, gpointer user_data) {
    auto* self = static_cast<SongsPage*>(user_data);
    if (!self) return;
    const char* value = static_cast<const char*>(
        g_object_get_data(G_OBJECT(button), "genre-value"));
    self->set_genre_filter(value ? value : "");
    if (self->genre_popover_) {
        gtk_popover_popdown(GTK_POPOVER(self->genre_popover_));
    }
}

void SongsPage::on_genre_search_changed(GtkSearchEntry* /*entry*/,
                                        gpointer user_data) {
    auto* self = static_cast<SongsPage*>(user_data);
    if (self) self->apply_genre_search();
}

void SongsPage::on_genre_popover_shown(GtkWidget* /*widget*/, gpointer user_data) {
    auto* self = static_cast<SongsPage*>(user_data);
    if (self && self->genre_search_) {
        gtk_widget_grab_focus(self->genre_search_);
    }
}

void SongsPage::update_filter_controls() {
    if (genre_clear_button_) {
        gtk_widget_set_visible(genre_clear_button_,
                               genre_filter_.empty() ? FALSE : TRUE);
    }
    host_.set_empty_action_visible(!genre_filter_.empty() &&
                                   gtk_widget_get_visible(
                                       host_.get_widget()) != FALSE);
    if (genre_button_) {
        std::string tip;
        if (genre_filter_.empty()) {
            tip = _("Filter by genre");
        } else {
            char tip_buf[256];
            std::snprintf(tip_buf, sizeof(tip_buf),
                          _("Genre: %s (clear to reset)"),
                          genre_filter_.c_str());
            tip = tip_buf;
        }
        gtk_widget_set_tooltip_text(genre_button_, tip.c_str());
    }
    if (genre_button_label_) {
        gtk_label_set_text(GTK_LABEL(genre_button_label_),
                           genre_filter_.empty() ? _("All Genres")
                                                 : genre_filter_.c_str());
    }
    refresh_genre_rows();
    if (!genre_count_label_) return;
    std::string text;
    if (total_count_ == 0) {
        text = _("No songs");
    } else {
        char count_buf[64];
        std::snprintf(count_buf, sizeof(count_buf),
                      P_("%zu song", "%zu songs", total_count_), total_count_);
        text = genre_filter_.empty()
            ? std::string(count_buf)
            : genre_filter_ + " · " + count_buf;
    }
    gtk_label_set_text(GTK_LABEL(genre_count_label_), text.c_str());
}

void SongsPage::on_genre_clear_clicked(GtkButton* /*button*/, gpointer user_data) {
    auto* self = static_cast<SongsPage*>(user_data);
    if (self) self->set_genre_filter("");
}

void SongsPage::add_column_menu_button(GtkWidget* box) {
    GtkWidget* spacer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_hexpand(spacer, TRUE);
    gtk_widget_set_visible(spacer, TRUE);
    gtk_box_append(GTK_BOX(box), spacer);

    GtkWidget* menu_button = gtk_menu_button_new();
    gtk_widget_add_css_class(menu_button, "songs-column-menu");
    GtkWidget* menu_icon = gtk_image_new_from_icon_name("view-list-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(menu_icon), 16);
    gtk_menu_button_set_child(GTK_MENU_BUTTON(menu_button), menu_icon);
    gtk_widget_set_tooltip_text(menu_button, _("Choose columns"));
    gtk_accessible_update_property(GTK_ACCESSIBLE(menu_button),
                                   GTK_ACCESSIBLE_PROPERTY_LABEL,
                                   _("Choose columns"), -1);

    // Real GMenu with stateful toggle actions: GtkPopoverMenu renders the
    // check state and closes on Reset, unlike hand-built check buttons.
    columns_group_ = g_simple_action_group_new();
    gtk_widget_insert_action_group(menu_button, "songs-cols",
                                   G_ACTION_GROUP(columns_group_));

    const struct {
        const char* name;
        const char* label;
        bool active;
    } items[] = {
        {"artist", _("Artist"), visible_columns_.artist},
        {"album", _("Album"), visible_columns_.album},
        {"year", _("Year"), visible_columns_.year},
        {"genre", _("Genre"), visible_columns_.genre},
        {"date_added", _("Date Added"), visible_columns_.date_added},
        {"duration", _("Duration"), visible_columns_.duration},
        {"play_count", _("Plays"), visible_columns_.play_count},
        {"favourite", _("Favourite"), visible_columns_.favourite},
    };

    GMenu* columns_menu = g_menu_new();
    for (const auto& item : items) {
        GVariant* initial = g_variant_new_boolean(item.active);
        GSimpleAction* action = g_simple_action_new_stateful(
            item.name, G_VARIANT_TYPE_BOOLEAN, initial);
        g_signal_connect(action, "activate", G_CALLBACK(on_column_action),
                         this);
        g_action_map_add_action(G_ACTION_MAP(columns_group_),
                                G_ACTION(action));
        g_object_unref(action);
        const std::string detailed =
            std::string("songs-cols.") + item.name;
        g_menu_append(columns_menu, item.label, detailed.c_str());
    }

    GSimpleAction* reset = g_simple_action_new("reset", nullptr);
    g_signal_connect(reset, "activate", G_CALLBACK(on_column_action), this);
    g_action_map_add_action(G_ACTION_MAP(columns_group_), G_ACTION(reset));
    g_object_unref(reset);
    GMenu* reset_section = g_menu_new();
    g_menu_append(reset_section, _("Reset columns"), "songs-cols.reset");
    g_menu_append_section(columns_menu, nullptr, G_MENU_MODEL(reset_section));
    g_object_unref(reset_section);

    gtk_menu_button_set_menu_model(GTK_MENU_BUTTON(menu_button),
                                   G_MENU_MODEL(columns_menu));
    g_object_unref(columns_menu);
    gtk_widget_set_visible(menu_button, TRUE);
    gtk_box_append(GTK_BOX(box), menu_button);
}

void SongsPage::rebuild_header_columns() {
    if (!header_box_) return;
    header_columns_.clear();

    if (columns_box_) {
        if (GtkWidget* parent = gtk_widget_get_parent(columns_box_.get())) {
            if (GTK_IS_BOX(parent)) {
                gtk_box_remove(GTK_BOX(parent), columns_box_.get());
            } else {
                gtk_widget_unparent(columns_box_.get());
            }
        }
        columns_box_.reset();
    }

    GtkWidget* columns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL,
                                     track_list_metrics::kColumnGap);
    gtk_widget_set_layout_manager(columns, create_track_columns_layout());
    gtk_widget_add_css_class(columns, "songs-columns");
    gtk_widget_set_hexpand(columns, TRUE);
    gtk_widget_set_vexpand(columns, FALSE);
    gtk_widget_set_valign(columns, GTK_ALIGN_START);
    gtk_widget_set_size_request(columns, -1, 28);
    gtk_widget_set_visible(columns, TRUE);

    // Artwork slot. It has no label or sort action, but must occupy the same
    // fixed width as the row artwork so every later column starts in step.
    GtkWidget* artwork_col = gtk_label_new("");
    gtk_widget_add_css_class(artwork_col, "songs-column-header");
    gtk_widget_set_size_request(artwork_col, track_list_metrics::kArtworkSize, -1);
    set_track_column_role(artwork_col, TrackColumnRole::Fixed);
    gtk_widget_set_visible(artwork_col, TRUE);
    gtk_box_append(GTK_BOX(columns), artwork_col);

    const struct {
        const char* title;
        const char* field;
        TrackColumnRole role;
        int width;
        bool visible;
        bool use_star_icon;
    } columns_info[] = {
        {_("Title"),      "title",      TrackColumnRole::Title,     0, true, false},
        {_("Artist"),     "artist",     TrackColumnRole::Artist,    0, visible_columns_.artist, false},
        {_("Album"),      "album",      TrackColumnRole::Album,     0, visible_columns_.album, false},
        {_("Year"),       "year",       TrackColumnRole::Year,      track_list_metrics::kYearWidth, visible_columns_.year, false},
        {_("Genre"),      "genre",      TrackColumnRole::Genre,     track_list_metrics::kGenreWidth, visible_columns_.genre, false},
        {_("Date Added"), "date_added", TrackColumnRole::DateAdded, track_list_metrics::kDateAddedWidth, visible_columns_.date_added, false},
        {_("Duration"),   "duration",   TrackColumnRole::Duration,  track_list_metrics::kDurationWidth, visible_columns_.duration, false},
        {_("Plays"),      "play_count", TrackColumnRole::PlayCount, track_list_metrics::kPlayCountWidth, visible_columns_.play_count, false},
        {"",           "liked",      TrackColumnRole::Favourite, track_list_metrics::kLikeColumnWidth, visible_columns_.favourite, true},
    };

    for (const auto& info : columns_info) {
        if (!info.visible) continue;

        // Real GtkButton (flat, padding-less) so sorting gets native focus,
        // keyboard activation and pressed state. The custom column layout
        // allocates by role, and .songs-column-header-button removes the
        // button's own minimum size, keeping cells aligned with row cells.
        GtkWidget* col_widget = gtk_button_new();
        gtk_button_set_has_frame(GTK_BUTTON(col_widget), FALSE);
        gtk_widget_add_css_class(col_widget, "songs-column-header");
        gtk_widget_add_css_class(col_widget, "songs-column-header-button");
        gtk_widget_set_size_request(col_widget, info.width, 24);

        const bool is_active_sort = sort_column_ == info.field;
        if (info.use_star_icon) {
            GtkWidget* star =
                gtk_image_new_from_icon_name("starred-symbolic");
            gtk_image_set_pixel_size(GTK_IMAGE(star),
                                     track_list_metrics::kLikeIconSize);
            gtk_widget_set_visible(star, TRUE);
            gtk_button_set_child(GTK_BUTTON(col_widget), star);
        } else {
            std::string text = info.title;
            if (is_active_sort) {
                text += sort_ascending_ ? " ↑" : " ↓";
            }
            GtkWidget* label = gtk_label_new(text.c_str());
            gtk_label_set_xalign(
                GTK_LABEL(label),
                info.role == TrackColumnRole::Duration ||
                        info.role == TrackColumnRole::PlayCount
                    ? 1.0
                    : 0.0);
            gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
            gtk_widget_set_hexpand(label, TRUE);
            gtk_widget_set_visible(label, TRUE);
            gtk_button_set_child(GTK_BUTTON(col_widget), label);
        }
        if (is_active_sort) {
            gtk_widget_add_css_class(col_widget, "songs-column-sort-active");
        }
        gtk_widget_set_tooltip_text(
            col_widget,
            info.use_star_icon ? _("Favourite") : info.title);
        {
            char acc_buf[256];
            if (info.use_star_icon) {
                std::snprintf(acc_buf, sizeof(acc_buf), _("Sort by %s"),
                              _("Favourite"));
            } else if (is_active_sort) {
                std::snprintf(acc_buf, sizeof(acc_buf),
                              _("Sort by %s, currently %s"), info.title,
                              sort_ascending_ ? _("ascending")
                                              : _("descending"));
            } else {
                std::snprintf(acc_buf, sizeof(acc_buf), _("Sort by %s"),
                              info.title);
            }
            gtk_accessible_update_property(
                GTK_ACCESSIBLE(col_widget),
                GTK_ACCESSIBLE_PROPERTY_LABEL, acc_buf, -1);
        }
        g_object_set_data_full(G_OBJECT(col_widget), "sort-field",
                               g_strdup(info.field), g_free);
        g_signal_connect(col_widget, "clicked",
                         G_CALLBACK(on_sort_column_clicked), this);
        if (!info.use_star_icon) {
            header_columns_.emplace_back(col_widget, info.role);
            auto* drag = gtk_gesture_drag_new();
            g_signal_connect(drag, "drag-begin",
                             G_CALLBACK(on_column_resize_begin), this);
            g_signal_connect(drag, "drag-update",
                             G_CALLBACK(on_column_resize_update), this);
            g_signal_connect(drag, "drag-end",
                             G_CALLBACK(on_column_resize_end), this);
            gtk_widget_add_controller(col_widget,
                                      GTK_EVENT_CONTROLLER(drag));
            auto* motion = gtk_event_controller_motion_new();
            g_signal_connect(motion, "motion",
                             G_CALLBACK(on_column_resize_motion), this);
            gtk_widget_add_controller(col_widget,
                                      GTK_EVENT_CONTROLLER(motion));
        }
        set_track_column_role(col_widget, info.role);
        gtk_widget_set_visible(col_widget, TRUE);
        gtk_box_append(GTK_BOX(columns), col_widget);
    }

    columns_box_.reset(columns);
    g_object_ref_sink(columns_box_.get());
    safe_box_append(GTK_BOX(header_box_.get()), columns);
}

void SongsPage::sort_by_field(const char* field) {
    if (!field) return;
    if (sort_column_ == field) {
        sort_ascending_ = !sort_ascending_;
    } else {
        sort_column_ = field;
        sort_ascending_ = true;
    }
    save_songs_state();
    rebuild_header_columns();
    reload();
}

void SongsPage::on_sort_column_clicked(GtkButton* button, gpointer user_data) {
    auto* self = static_cast<SongsPage*>(user_data);
    if (!self || !button) return;
    const char* field = static_cast<const char*>(
        g_object_get_data(G_OBJECT(button), "sort-field"));
    self->sort_by_field(field);
}

void SongsPage::on_column_resize_begin(GtkGestureDrag* gesture, double start_x,
                                       double /*start_y*/, gpointer user_data) {
    auto* self = static_cast<SongsPage*>(user_data);
    GtkWidget* widget =
        gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
    if (!self || !widget) return;
    constexpr int kEdge = 10;
    if (start_x < gtk_widget_get_width(widget) - kEdge) {
        gtk_gesture_set_state(GTK_GESTURE(gesture),
                              GTK_EVENT_SEQUENCE_DENIED);
        return;
    }
    size_t index = self->header_columns_.size();
    for (size_t i = 0; i < self->header_columns_.size(); ++i) {
        if (self->header_columns_[i].first == widget) {
            index = i;
            break;
        }
    }
    if (index + 1 >= self->header_columns_.size()) {
        gtk_gesture_set_state(GTK_GESTURE(gesture),
                              GTK_EVENT_SEQUENCE_DENIED);
        return;
    }
    auto current_width = [](GtkWidget* w, TrackColumnRole role) {
        const int override_width = track_column_width_override(role);
        return override_width > 0 ? override_width : gtk_widget_get_width(w);
    };
    auto* state = new ColumnResizeState{
        self->header_columns_[index].second,
        self->header_columns_[index + 1].second,
        current_width(widget, self->header_columns_[index].second),
        current_width(self->header_columns_[index + 1].first,
                      self->header_columns_[index + 1].second)};
    g_object_set_data_full(G_OBJECT(gesture), "column-resize", state,
                           &delete_column_resize_state);
}

void SongsPage::on_column_resize_update(GtkGestureDrag* gesture,
                                        double offset_x, double /*offset_y*/,
                                        gpointer user_data) {
    auto* self = static_cast<SongsPage*>(user_data);
    auto* state = static_cast<ColumnResizeState*>(
        g_object_get_data(G_OBJECT(gesture), "column-resize"));
    if (!self || !state) return;
    constexpr int kMinWidth = 48;
    const int total = state->start_left_width + state->start_right_width;
    const int max_left = std::max(kMinWidth, total - kMinWidth);
    const int new_left = std::clamp(
        state->start_left_width + static_cast<int>(std::lround(offset_x)),
        kMinWidth, max_left);
    const int delta = new_left - state->start_left_width;
    set_track_column_width_override(state->left_role, new_left);
    set_track_column_width_override(state->right_role,
                                    state->start_right_width - delta);
    if (self->columns_box_) gtk_widget_queue_resize(self->columns_box_.get());
    if (self->list_box_) gtk_widget_queue_resize(self->list_box_.get());
}

void SongsPage::on_column_resize_end(GtkGestureDrag* gesture,
                                     double /*offset_x*/, double /*offset_y*/,
                                     gpointer user_data) {
    auto* self = static_cast<SongsPage*>(user_data);
    if (!self) return;
    if (g_object_get_data(G_OBJECT(gesture), "column-resize")) {
        self->save_songs_state();
    }
}

void SongsPage::on_column_resize_motion(GtkEventControllerMotion* controller,
                                        double x, double /*y*/,
                                        gpointer /*user_data*/) {
    GtkWidget* widget =
        gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(controller));
    if (!widget) return;
    constexpr int kEdge = 10;
    gtk_widget_set_cursor_from_name(
        widget, x > gtk_widget_get_width(widget) - kEdge ? "ew-resize"
                                                          : "pointer");
}

void SongsPage::on_column_action(GSimpleAction* action, GVariant* parameter,
                                 gpointer user_data) {
    auto* self = static_cast<SongsPage*>(user_data);
    if (!self || !action) return;

    const std::string name = g_action_get_name(G_ACTION(action));

    if (name == "reset") {
        self->visible_columns_ = ColumnVisibility{};
        const TrackColumnRole resizable_roles[] = {
            TrackColumnRole::Title,   TrackColumnRole::Artist,
            TrackColumnRole::Album,   TrackColumnRole::Year,
            TrackColumnRole::Genre,   TrackColumnRole::DateAdded,
            TrackColumnRole::Duration, TrackColumnRole::PlayCount};
        for (TrackColumnRole role : resizable_roles) {
            set_track_column_width_override(role, 0);
        }
        if (self->list_box_) gtk_widget_queue_resize(self->list_box_.get());
        if (self->columns_group_) {
            const struct {
                const char* action_name;
                bool value;
            } states[] = {
                {"artist", self->visible_columns_.artist},
                {"album", self->visible_columns_.album},
                {"year", self->visible_columns_.year},
                {"genre", self->visible_columns_.genre},
                {"date_added", self->visible_columns_.date_added},
                {"duration", self->visible_columns_.duration},
                {"play_count", self->visible_columns_.play_count},
                {"favourite", self->visible_columns_.favourite},
            };
            for (const auto& state : states) {
                if (GAction* group_action = g_action_map_lookup_action(
                        G_ACTION_MAP(self->columns_group_), state.action_name)) {
                    g_action_change_state(
                        group_action,
                        g_variant_new_boolean(state.value));
                }
            }
        }
        self->rebuild_header_columns();
        self->save_songs_state();
        self->reload();
        return;
    }

    bool* target = nullptr;
    if (name == "artist") target = &self->visible_columns_.artist;
    else if (name == "album") target = &self->visible_columns_.album;
    else if (name == "year") target = &self->visible_columns_.year;
    else if (name == "genre") target = &self->visible_columns_.genre;
    else if (name == "date_added") target = &self->visible_columns_.date_added;
    else if (name == "duration") target = &self->visible_columns_.duration;
    else if (name == "play_count") target = &self->visible_columns_.play_count;
    else if (name == "favourite") target = &self->visible_columns_.favourite;
    if (!target) return;

    // GtkPopoverMenu activates toggles with the desired state as the
    // parameter; keyboard/programmatic activation may omit it (then flip).
    bool active = *target;
    if (parameter && g_variant_is_of_type(parameter, G_VARIANT_TYPE_BOOLEAN)) {
        active = g_variant_get_boolean(parameter);
    } else if (GVariant* state = g_action_get_state(G_ACTION(action))) {
        active = !g_variant_get_boolean(state);
        g_variant_unref(state);
    } else {
        active = !*target;
    }
    g_simple_action_set_state(action, g_variant_new_boolean(active));
    if (*target == active) return;

    *target = active;
    self->rebuild_header_columns();
    self->save_songs_state();
    self->reload();
}

TrackRowOptions SongsPage::row_options() const {
    TrackRowOptions options;
    options.show_album = visible_columns_.album;
    options.show_year = visible_columns_.year;
    options.show_genre = visible_columns_.genre;
    options.show_date_added = visible_columns_.date_added;
    options.show_duration = visible_columns_.duration;
    options.show_play_count = visible_columns_.play_count;
    options.show_favourite = visible_columns_.favourite;
    return options;
}

void SongsPage::reload() {
    if (!library_service_) {
        host_.show_error();
        return;
    }

    std::lock_guard lock(load_mutex_);
    generation_++;
    loading_ = false;
    loaded_count_ = 0;
    total_count_ = 0;

    // Clear existing - use safe helper to avoid invalid sibling pointers after unparenting
    safe_list_box_remove_all(GTK_LIST_BOX(list_box_.get()));
    track_rows_.clear();

    // Get sorted track IDs with genre filter
    auto track_ids = library_service_->get_sorted_track_ids(sort_column_, sort_ascending_, genre_filter_);
    {
        std::lock_guard ids_lock(ids_mutex_);
        sorted_ids_ = std::move(track_ids);
        total_count_ = sorted_ids_.size();
    }
    update_filter_controls();

    if (total_count_ == 0) {
        host_.show_empty();
        return;
    }

    host_.show_content();
    // Load first page
    load_page(0);
}

void SongsPage::load_page(size_t start) {
    std::lock_guard lock(load_mutex_);
    if (loading_ || start >= sorted_ids_.size()) return;
    loading_ = true;
    const uint64_t generation = generation_;

    size_t end = std::min(start + PAGE_SIZE, sorted_ids_.size());
    std::vector<std::string> batch;
    {
        std::lock_guard ids_lock(ids_mutex_);
        batch.assign(sorted_ids_.begin() + start, sorted_ids_.begin() + end);
    }

    auto tracks = library_service_->get_tracks_by_ids(batch);
    
    // Append on the main thread. The GObject ref keeps the widget alive; the
    // owner marker and generation guard drop results from a superseded load.
    auto* load_data = new SongsPageLoadData{
        this, G_OBJECT(g_object_ref(widget_.get())), std::move(tracks), generation};
    g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, [](gpointer data) -> gboolean {
        auto* ld = static_cast<SongsPageLoadData*>(data);
        if (g_object_get_data(ld->page_widget, "songs-page-owner") == ld->page &&
            ld->generation == ld->page->generation_) {
            ld->page->append_tracks(std::move(ld->tracks));
        }
        return G_SOURCE_REMOVE;
    }, load_data, free_load_data);
}

void SongsPage::append_tracks(std::vector<Track>&& tracks) {
    TrackRowOptions options = row_options();

    for (size_t i = 0; i < tracks.size(); ++i) {
        auto row = std::make_unique<TrackRow>(main_window_, tracks[i],
                                              static_cast<int>(loaded_count_ + i + 1),
                                              options);
        row->set_play_callback(
            [this](const Track& t) { on_track_played(t); });
        row->set_like_callback(
            [this](const Track& t, bool liked) { on_track_liked(t, liked); });

        GtkWidget* w = row->get_widget();
        safe_list_box_append(GTK_LIST_BOX(list_box_.get()), w);
        track_rows_.push_back(std::move(row));
    }
    loaded_count_ += tracks.size();
    loading_ = false;
}

void SongsPage::handle_scroll(GtkAdjustment* adjustment) {
    on_scroll_changed(adjustment, this);
}

// This will be connected to the parent scrolled window's adjustment by MiddleLibrary
void SongsPage::on_scroll_changed(GtkAdjustment* adjustment, gpointer user_data) {
    auto* self = static_cast<SongsPage*>(user_data);
    double value = gtk_adjustment_get_value(adjustment);
    double upper = gtk_adjustment_get_upper(adjustment);
    double page_size = gtk_adjustment_get_page_size(adjustment);

    // Load more when near bottom (within 200px)
    if (value + page_size >= upper - 200) {
        size_t next_start = self->loaded_count_;
        if (next_start < self->total_count_) {
            self->load_page(next_start);
        }
    }
}



void SongsPage::set_genre_filter(const std::string& genre) {
    if (genre_filter_ == genre) {
        // Navigation may repeat the active filter; keep controls in sync.
        update_filter_controls();
        return;
    }
    genre_filter_ = genre;
    save_songs_state();
    update_filter_controls();
    reload();
}

void SongsPage::on_track_played(const Track& track) {
    if (auto* backend = main_window_->get_backend()) {
        if (auto* player = dynamic_cast<IPlayerService*>(backend)) {
            // The songs list is the playback queue: seed the backend queue
            // with the full sorted list so the right-panel queue matches it.
            size_t index = 0;
            {
                std::lock_guard ids_lock(ids_mutex_);
                auto it = std::find(sorted_ids_.begin(), sorted_ids_.end(),
                                    track.id);
                if (it != sorted_ids_.end()) {
                    index = static_cast<size_t>(it - sorted_ids_.begin());
                }
            }
            player->play_tracks(sorted_ids_, index);
        }
    }
}

void SongsPage::on_track_liked(const Track& track, bool /*liked*/) {
    if (library_service_) {
        library_service_->toggle_like(track.id);
    }
}

void SongsPage::reattach_header() {
    if (!widget_ || !header_box_) return;
    if (gtk_widget_get_parent(header_box_.get()) == widget_.get()) return;
    if (GtkWidget* parent = gtk_widget_get_parent(header_box_.get())) {
        if (GTK_IS_BOX(parent)) {
            gtk_box_remove(GTK_BOX(parent), header_box_.get());
        } else {
            gtk_widget_unparent(header_box_.get());
        }
    }
    gtk_box_prepend(GTK_BOX(widget_.get()), header_box_.get());
    gtk_widget_set_visible(header_box_.get(), TRUE);
}

void SongsPage::refresh() {
    rebuild_genre_filter();
    reload();
}

} // namespace lollypop