/**
 * Lollypop C++ - SearchResultsPage.SortColumns.cpp
 * Track columns header, sort indicators, sort menu/actions & TrackRowOptions builder.
 */

#include "ui/pages/SearchResultsPage.hpp"
#include "SearchResultsPage.SortColumns.hpp"
#include "config/i18n.hpp"
#include "ui/components/TrackRow.hpp"

#include <algorithm>
#include <gtk/gtk.h>
#include <string>
#include <vector>

namespace lollypop {

namespace search_detail {

int compare_tracks_for_sort(const Track& a, const Track& b,
                            const std::string& column) {
    int cmp = 0;
    if (column == "artist") cmp = a.artist.compare(b.artist);
    else if (column == "album") cmp = a.album.compare(b.album);
    else if (column == "year")
        cmp = (a.year < b.year) ? -1 : (a.year > b.year) ? 1 : 0;
    else if (column == "genre") cmp = a.genre.compare(b.genre);
    else if (column == "date_added")
        cmp = (a.date_added < b.date_added) ? -1 :
              (a.date_added > b.date_added) ? 1 : 0;
    else if (column == "duration")
        cmp = (a.duration < b.duration) ? -1 : (a.duration > b.duration) ? 1 : 0;
    else if (column == "play_count")
        cmp = (a.play_count < b.play_count) ? -1 :
              (a.play_count > b.play_count) ? 1 : 0;
    else if (column == "liked")
        cmp = (a.liked == b.liked) ? 0 : (a.liked ? 1 : -1);
    else cmp = a.title.compare(b.title);
    if (cmp == 0) cmp = a.title.compare(b.title);
    return cmp;
}

void sort_tracks_for_column(std::vector<Track>& tracks, const std::string& column,
                            bool ascending) {
    std::sort(tracks.begin(), tracks.end(), [&](const Track& a, const Track& b) {
        const int cmp = compare_tracks_for_sort(a, b, column);
        return ascending ? cmp < 0 : cmp > 0;
    });
}

} // namespace search_detail

using namespace search_detail;

GtkWidget* SearchResultsPage::build_track_columns_header(const TrackRowOptions& options) {
    GtkWidget* header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL,
                                    track_list_metrics::kColumnGap);
    gtk_widget_set_layout_manager(header, create_track_columns_layout());
    gtk_widget_add_css_class(header, "search-columns-row");
    gtk_widget_add_css_class(header, "search-column-header");
    gtk_widget_set_margin_start(header, track_list_metrics::kSideMargin);
    gtk_widget_set_margin_end(header, track_list_metrics::kSideMargin);
    gtk_widget_set_hexpand(header, TRUE);
    gtk_widget_set_size_request(header, -1, 28);
    gtk_widget_set_visible(header, TRUE);

    // Leading slot must match TrackRow's first child: a number label for
    // numbered rows, artwork otherwise.
    const int lead_width = options.show_track_number
        ? track_list_metrics::kNumberWidth
        : track_list_metrics::kArtworkSize;
    GtkWidget* lead_col = gtk_label_new("");
    gtk_widget_add_css_class(lead_col, "search-column-header");
    gtk_widget_set_size_request(lead_col, lead_width, -1);
    set_track_column_role(lead_col, TrackColumnRole::Fixed);
    gtk_widget_set_visible(lead_col, TRUE);
    gtk_box_append(GTK_BOX(header), lead_col);

    // Single column definition shared by headers and TrackRowOptions.
    const struct {
        const char* title;
        const char* field;
        TrackColumnRole role;
        int width;
        bool visible;
    } columns[] = {
        {_("Title"), "title", TrackColumnRole::Title, 0, true},
        {_("Artist"), "artist", TrackColumnRole::Artist, 0, true},
        {_("Album"), "album", TrackColumnRole::Album, 0, options.show_album},
        {_("Year"), "year", TrackColumnRole::Year,
         track_list_metrics::kYearWidth, options.show_year},
        {_("Genre"), "genre", TrackColumnRole::Genre,
         track_list_metrics::kGenreWidth, options.show_genre},
        {_("Date Added"), "date_added", TrackColumnRole::DateAdded,
         track_list_metrics::kDateAddedWidth, options.show_date_added},
        {_("Duration"), "duration", TrackColumnRole::Duration,
         track_list_metrics::kDurationWidth, options.show_duration},
        {_("Plays"), "play_count", TrackColumnRole::PlayCount,
         track_list_metrics::kPlayCountWidth, options.show_play_count},
        {_("Favourite"), "liked", TrackColumnRole::Favourite,
         track_list_metrics::kLikeColumnWidth, options.show_favourite},
    };

    for (const auto& col : columns) {
        if (!col.visible) continue;
        GtkWidget* button = gtk_button_new();
        gtk_button_set_has_frame(GTK_BUTTON(button), FALSE);
        gtk_widget_add_css_class(button, "search-column-header");
        gtk_widget_add_css_class(button, "search-column-header-button");
        gtk_widget_set_size_request(button, col.width, 24);
        std::string text = col.title;
        const bool is_active_sort = config_.sort_column == col.field;
        if (is_active_sort) {
            text += config_.sort_ascending ? " \u2191" : " \u2193";
            gtk_widget_add_css_class(button, "search-column-sort-active");
        }
        GtkWidget* label = gtk_label_new(text.c_str());
        gtk_label_set_xalign(GTK_LABEL(label),
                             col.role == TrackColumnRole::Duration ||
                                     col.role == TrackColumnRole::PlayCount
                                 ? 1.0
                                 : 0.0);
        gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
        gtk_widget_set_hexpand(label, TRUE);
        gtk_widget_set_visible(label, TRUE);
        gtk_button_set_child(GTK_BUTTON(button), label);
        g_object_set_data_full(G_OBJECT(button), "sort-field",
                               g_strdup(col.field), g_free);
        g_object_set_data_full(G_OBJECT(button), "sort-title",
                               g_strdup(col.title), g_free);
        g_signal_connect(button, "clicked",
                         G_CALLBACK(on_track_column_sort_clicked), this);
        set_track_column_role(button, col.role);
        gtk_widget_set_visible(button, TRUE);
        gtk_box_append(GTK_BOX(header), button);
    }

    return header;
}

GtkWidget* SearchResultsPage::create_browse_track_header() {
    GtkWidget* header = build_track_columns_header(make_track_row_options());
    gtk_widget_add_css_class(header, "search-track-columns-header");
    return header;
}

void SearchResultsPage::update_sort_indicators(GtkWidget* header) {
    if (!header) return;
    for (GtkWidget* child = gtk_widget_get_first_child(header); child;
         child = gtk_widget_get_next_sibling(child)) {
        const char* field = static_cast<const char*>(
            g_object_get_data(G_OBJECT(child), "sort-field"));
        const char* title = static_cast<const char*>(
            g_object_get_data(G_OBJECT(child), "sort-title"));
        if (!field || !title) continue;
        const bool active = config_.sort_column == field;
        std::string text = title;
        if (active) {
            text += config_.sort_ascending ? " \u2191" : " \u2193";
            gtk_widget_add_css_class(child, "search-column-sort-active");
        } else {
            gtk_widget_remove_css_class(child, "search-column-sort-active");
        }
        if (GtkWidget* label = gtk_button_get_child(GTK_BUTTON(child))) {
            if (GTK_IS_LABEL(label)) {
                gtk_label_set_text(GTK_LABEL(label), text.c_str());
            }
        }
    }
}

// ============================================================================
// SORT MENU (adopted from AlbumsPage/ArtistsPage)
// ============================================================================
void SearchResultsPage::setup_sort_menu() {
    sort_action_group_ = g_simple_action_group_new();

    struct SortEntry {
        const char* name;
        const char* label;
    };
    const SortEntry entries[] = {
        {"title", "Title"},
        {"artist", "Artist"},
        {"year", "Year"},
        {"recent", "Recently Added"},
    };

    GMenu* menu = g_menu_new();
    for (const auto& entry : entries) {
        GSimpleAction* action = g_simple_action_new_stateful(
            entry.name, nullptr, g_variant_new_boolean(FALSE));
        g_signal_connect(action, "activate", G_CALLBACK(on_sort_action), this);
        g_action_map_add_action(G_ACTION_MAP(sort_action_group_),
                                G_ACTION(action));
        g_object_unref(action);

        const std::string action_name = std::string("search-sort.") + entry.name;
        g_menu_append(menu, entry.label, action_name.c_str());
    }

    sort_button_ = gtk_menu_button_new();
    gtk_widget_add_css_class(sort_button_, "search-sort-button");
    gtk_widget_set_tooltip_text(sort_button_, _("Sort"));
    gtk_accessible_update_property(GTK_ACCESSIBLE(sort_button_),
                                   GTK_ACCESSIBLE_PROPERTY_LABEL,
                                   _("Sort"), -1);
    gtk_widget_set_halign(sort_button_, GTK_ALIGN_END);
    gtk_widget_set_hexpand(sort_button_, FALSE);
    gtk_widget_set_visible(sort_button_, TRUE);

    GtkWidget* button_content = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_visible(button_content, TRUE);
    GtkWidget* sort_label = gtk_label_new(_("Sort"));
    gtk_widget_add_css_class(sort_label, "search-sort-label");
    gtk_widget_set_halign(sort_label, GTK_ALIGN_END);
    gtk_widget_set_visible(sort_label, TRUE);
    gtk_box_append(GTK_BOX(button_content), sort_label);
    GtkWidget* arrow = gtk_image_new_from_icon_name("pan-down-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(arrow), 12);
    gtk_widget_set_visible(arrow, TRUE);
    gtk_box_append(GTK_BOX(button_content), arrow);
    gtk_menu_button_set_child(GTK_MENU_BUTTON(sort_button_), button_content);

    gtk_widget_insert_action_group(sort_button_, "search-sort",
                                   G_ACTION_GROUP(sort_action_group_));
    gtk_menu_button_set_menu_model(GTK_MENU_BUTTON(sort_button_),
                                   G_MENU_MODEL(menu));
    g_object_unref(menu);

    update_sort_action_states();

    // Append the sort button to the genre filter row area (after filter chips).
    if (filter_chips_box_) {
        GtkWidget* parent = gtk_widget_get_parent(filter_chips_box_.get());
        if (parent && GTK_IS_BOX(parent)) {
            gtk_box_insert_child_after(GTK_BOX(parent), sort_button_,
                                       filter_chips_box_.get());
        }
    } else if (sticky_header_) {
        gtk_box_append(GTK_BOX(sticky_header_.get()), sort_button_);
    }
}

void SearchResultsPage::update_sort_action_states() {
    if (!sort_action_group_) return;
    const char* actions[] = {"title", "artist", "year", "recent"};
    const char* columns[] = {"title", "artist", "year", "date_added"};
    for (size_t i = 0; i < G_N_ELEMENTS(actions); ++i) {
        GSimpleAction* action = G_SIMPLE_ACTION(g_action_map_lookup_action(
            G_ACTION_MAP(sort_action_group_), actions[i]));
        if (action) {
            g_simple_action_set_state(action,
                                      g_variant_new_boolean(
                                          config_.sort_column == columns[i]));
        }
    }
    if (sort_button_) {
        GtkWidget* child = gtk_menu_button_get_child(GTK_MENU_BUTTON(sort_button_));
        // Find the label child and update text
        if (child && GTK_IS_BOX(child)) {
            GtkWidget* first = gtk_widget_get_first_child(child);
            if (first && GTK_IS_LABEL(first)) {
                std::string label = _("Sort");
                if (config_.sort_column == "artist") label = _("Artist");
                else if (config_.sort_column == "year") label = _("Year");
                else if (config_.sort_column == "date_added") label = _("Recently Added");
                else label = _("Title");
                gtk_label_set_text(GTK_LABEL(first), label.c_str());
            }
        }
    }
}

void SearchResultsPage::set_sort_column(const std::string& column, bool ascending) {
    if (config_.sort_column == column && config_.sort_ascending == ascending) return;
    config_.sort_column = column;
    config_.sort_ascending = ascending;
    save_search_config();
    update_sort_action_states();
    re_render_with_scope();
}

void SearchResultsPage::on_sort_action(GSimpleAction* action, GVariant*,
                                       gpointer user_data) {
    auto* self = static_cast<SearchResultsPage*>(user_data);
    if (!self) return;
    const char* name = g_action_get_name(G_ACTION(action));
    std::string column = name ? name : "title";
    // Map action names to config sort_column values
    if (column == "recent") column = "date_added";
    // Toggle ascending if same column clicked again
    bool ascending = !(self->config_.sort_column == column &&
                       self->config_.sort_ascending);
    if (self->config_.sort_column != column) ascending = true;
    self->set_sort_column(column, ascending);
}

TrackRowOptions SearchResultsPage::make_track_row_options() const {
    TrackRowOptions options;
    options.show_track_number = false;
    options.show_album = config_.col_album;
    options.show_duration = config_.col_duration;
    options.show_favourite = config_.col_favourite;
    options.show_year = config_.col_year;
    options.show_genre = config_.col_genre;
    options.show_date_added = config_.col_date_added;
    options.show_play_count = config_.col_play_count;
    return options;
}

void SearchResultsPage::on_track_column_sort(const char* field) {
    if (!field) return;
    if (config_.sort_column == field) {
        config_.sort_ascending = !config_.sort_ascending;
    } else {
        config_.sort_column = field;
        config_.sort_ascending = true;
    }
    save_search_config();
    update_sort_action_states();
    if (current_query_.empty()) {
        update_sort_indicators(browse_tracks_header_);
        update_sort_indicators(browse_all_music_header_);
        // AllMusic holds the full sorted catalogue; reorder existing rows
        // instead of tearing down and reloading the page.
        if (browse_mode_ == BrowseMode::AllMusic && sort_all_music_in_place())
            return;
        show_browse_mode(browse_mode_);
    } else {
        re_render_with_scope();
    }
}

void SearchResultsPage::on_track_column_sort_clicked(GtkButton* button,
                                                     gpointer user_data) {
    auto* self = static_cast<SearchResultsPage*>(user_data);
    if (!self || !button) return;
    const char* field = static_cast<const char*>(
        g_object_get_data(G_OBJECT(button), "sort-field"));
    self->on_track_column_sort(field);
}

void SearchResultsPage::setup_track_columns_header(SearchSectionType type) {
    if (type != SearchSectionType::Songs) return;
    SectionData& section = sections_[static_cast<int>(type)];
    if (!section.header) return;

    // Remove any prior columns row so re-renders don't duplicate it.
    GtkWidget* prior = nullptr;
    for (GtkWidget* c = gtk_widget_get_first_child(section.header); c;
         c = gtk_widget_get_next_sibling(c)) {
        GtkStyleContext* ctx = gtk_widget_get_style_context(c);
        if (ctx && gtk_style_context_has_class(ctx, "search-columns-row")) {
            prior = c;
            break;
        }
    }
    if (prior) gtk_box_remove(GTK_BOX(section.header), prior);

    gtk_box_append(GTK_BOX(section.header),
                   build_track_columns_header(make_track_row_options()));
}

} // namespace lollypop
