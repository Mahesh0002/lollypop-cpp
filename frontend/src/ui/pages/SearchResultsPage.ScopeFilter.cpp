/**
 * Lollypop C++ - SearchResultsPage.ScopeFilter.cpp
 * Filter chips, scope pills, scope switching & genre filter popover.
 */

#include "ui/pages/SearchResultsPage.hpp"
#include "SearchResultsPage.ScopeFilter.hpp"
#include "config/i18n.hpp"
#include "util/accessibility.hpp"
#include "util/safe_gtk.hpp"

#include <cctype>
#include <cstddef>
#include <cstdio>
#include <gtk/gtk.h>
#include <map>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

namespace lollypop {

namespace search_detail {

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

} // namespace search_detail

using namespace search_detail;

void SearchResultsPage::update_scope_pills_for_scope(SearchSectionType type) {
    // Sync active scope pill to match the currently visible section.
    (void)type;
    update_scope_pill_counts();
}

// ============================================================================
// FILTER CHIPS (Local / Cloud / Genres)
// ============================================================================
void SearchResultsPage::setup_filter_chips() {
    auto make_chip = [this](const char* label, const char* filter_id) {
        GtkWidget* chip = gtk_check_button_new_with_label(label);
        gtk_widget_add_css_class(chip, "pill");
        gtk_widget_add_css_class(chip, "search-filter-chip");
        g_signal_connect(chip, "toggled", G_CALLBACK(+[](GtkCheckButton* btn, gpointer ud) {
            auto* self = static_cast<SearchResultsPage*>(ud);
            const char* id = static_cast<const char*>(g_object_get_data(G_OBJECT(btn), "filter-id"));
            bool active = gtk_check_button_get_active(btn);
            self->on_filter_chip_toggled(id, active);
        }), this);
        g_object_set_data(G_OBJECT(chip), "filter-id", (gpointer)filter_id);
        gtk_widget_set_visible(chip, TRUE);
        return chip;
    };

    GtkWidget* all_chip = make_chip("All Sources", "all");
    GtkWidget* local_chip = make_chip("Local Library", "local");
    GtkWidget* cloud_chip = make_chip("Cloud Library", "cloud");

    // Set initial state from config
    if (config_.source_filter == "local") {
        gtk_check_button_set_active(GTK_CHECK_BUTTON(local_chip), TRUE);
    } else if (config_.source_filter == "cloud") {
        gtk_check_button_set_active(GTK_CHECK_BUTTON(cloud_chip), TRUE);
    } else {
        gtk_check_button_set_active(GTK_CHECK_BUTTON(all_chip), TRUE);
    }

    gtk_box_append(GTK_BOX(filter_chips_box_.get()), all_chip);
    gtk_box_append(GTK_BOX(filter_chips_box_.get()), local_chip);
    gtk_box_append(GTK_BOX(filter_chips_box_.get()), cloud_chip);
}

void SearchResultsPage::on_filter_chip_toggled(const std::string& filter, bool active) {
    if (!active) return;  // Only act on activation, deactivation is handled by exclusivity

    // Deactivate other chips (mutual exclusivity)
    GtkWidget* child = gtk_widget_get_first_child(filter_chips_box_.get());
    while (child) {
        const char* id = static_cast<const char*>(g_object_get_data(G_OBJECT(child), "filter-id"));
        if (id && std::string(id) != filter) {
            gtk_check_button_set_active(GTK_CHECK_BUTTON(child), false);
        }
        child = gtk_widget_get_next_sibling(child);
    }

    config_.source_filter = filter;
    save_search_config();

    // Re-render existing results with the new source filter (no remote fetch).
    if (!current_query_.empty()) {
        re_render_with_scope();
    } else if (cloud_browse_mode_) {
        load_cloud_library();
    }
}

// ============================================================================
// SCOPE PILLS
// ============================================================================
void SearchResultsPage::setup_scope_pills() {
    auto make_pill = [this](const char* label, const char* icon_name, SearchScope scope) -> GtkWidget* {
        // Use GtkCheckButton for proper toggle semantics (accessible checked/unchecked state).
        GtkWidget* pill = gtk_check_button_new();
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
        g_object_set_data(G_OBJECT(pill), "scope-type", GINT_TO_POINTER(static_cast<int>(scope)));

        // Accessible label for icon-bearing pills
        std::string acc_label = label;
        accessibility::set_label(pill, acc_label.c_str());

        g_signal_connect(pill, "toggled", G_CALLBACK(+[](GtkCheckButton* btn, gpointer ud) {
            auto* self = static_cast<SearchResultsPage*>(ud);
            auto scope = static_cast<SearchScope>(GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "scope-type")));
            bool active = gtk_check_button_get_active(btn);
            if (self->updating_pills_) return;  // ignore toggles fired while bulk-updating state
            if (active) {
                // Mutual exclusivity: deactivate all other pills.
                GtkWidget* child = gtk_widget_get_first_child(self->scope_pills_box_.get());
                while (child) {
                    if (child != GTK_WIDGET(btn)) {
                        gtk_check_button_set_active(GTK_CHECK_BUTTON(child), FALSE);
                    }
                    child = gtk_widget_get_next_sibling(child);
                }
                self->on_scope_pill_selected(scope);
            } else {
                // Deactivating the currently active pill: re-activate it so there's always one active.
                // Guard to avoid a redundant on_scope_pill_selected() from the re-activation toggle.
                self->updating_pills_ = true;
                gtk_check_button_set_active(btn, TRUE);
                self->updating_pills_ = false;
            }
        }), this);

        gtk_widget_set_visible(pill, TRUE);
        return pill;
    };

    GtkWidget* all_pill = make_pill("All", "view-list-symbolic", SearchScope::All);
    GtkWidget* songs_pill = make_pill("Songs", "audio-x-generic-symbolic", SearchScope::Songs);
    GtkWidget* albums_pill = make_pill("Albums", "folder-music-symbolic", SearchScope::Albums);
    GtkWidget* artists_pill = make_pill("Artists", "avatar-default-symbolic", SearchScope::Artists);
    GtkWidget* playlists_pill = make_pill("Playlists", "view-list-symbolic", SearchScope::Playlists);
    GtkWidget* genres_pill = make_pill("Genres", "tag-symbolic", SearchScope::Genres);

    gtk_box_append(GTK_BOX(scope_pills_box_.get()), all_pill);
    gtk_box_append(GTK_BOX(scope_pills_box_.get()), songs_pill);
    gtk_box_append(GTK_BOX(scope_pills_box_.get()), albums_pill);
    gtk_box_append(GTK_BOX(scope_pills_box_.get()), artists_pill);
    gtk_box_append(GTK_BOX(scope_pills_box_.get()), playlists_pill);
    gtk_box_append(GTK_BOX(scope_pills_box_.get()), genres_pill);
}

void SearchResultsPage::on_scope_pill_selected(SearchScope scope) {
    config_.scope = scope;
    save_search_config();

    // Local re-render: switch scope and re-render already-fetched results.
    // No remote search is re-run (fixes #14: scope switch resets scroll + re-fetches).
    set_scope(scope);

    SearchSectionType section = SearchScopeToSection(scope);
    show_section(section);
    update_scope_pill_counts();
}

void SearchResultsPage::update_scope_pill_counts() {
    // Update badge counts on scope pills
    if (!scope_pills_box_) return;

    updating_pills_ = true;
    auto restore = [this] { updating_pills_ = false; };
    // restore is called at end of scope via RAII-style lambda invocation below.

    GtkWidget* child = gtk_widget_get_first_child(scope_pills_box_.get());
    while (child) {
        int scope_val = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(child), "scope-type"));
        SearchScope scope = static_cast<SearchScope>(scope_val);

        GtkWidget* badge = nullptr;
        GtkWidget* box = gtk_button_get_child(GTK_BUTTON(child));
        if (box) {
            badge = gtk_widget_get_last_child(box);
        }

        if (badge) {
            size_t count = 0;
            switch (scope) {
                case SearchScope::Songs:    count = songs_.size();    break;
                case SearchScope::Albums:   count = albums_.size();   break;
                case SearchScope::Artists:  count = artists_.size();  break;
                case SearchScope::Playlists: count = playlists_.size(); break;
                case SearchScope::Genres:   count = genres_.size();   break;
                case SearchScope::All:      count = songs_.size();    break; // All shows combined; badge = song count
            }

            if (count > 0) {
                char count_str[16];
                snprintf(count_str, sizeof(count_str), "%zu", count);
                gtk_label_set_text(GTK_LABEL(badge), count_str);
                gtk_widget_set_visible(badge, TRUE);
            } else {
                gtk_widget_set_visible(badge, FALSE);
            }
        }

        // Update active state - show active for current scope or visible section
        bool is_active = false;
        if (scope == SearchScope::All) {
            is_active = (scope_ == SearchScope::All); // All scope only active when scope is All
        } else {
            is_active = (scope_ == scope);
        }
        // Also mark active if this section is currently visible (for Playlists/Genres clicks)
        if (stack_) {
            const char* visible = gtk_stack_get_visible_child_name(GTK_STACK(stack_.get()));
            if (visible) {
                std::string vis = visible;
                std::string st_name;
                switch (scope) {
                    case SearchScope::Songs: st_name = "songs"; break;
                    case SearchScope::Albums: st_name = "albums"; break;
                    case SearchScope::Artists: st_name = "artists"; break;
                    case SearchScope::Playlists: st_name = "playlists"; break;
                    case SearchScope::Genres: st_name = "genres"; break;
                    default: st_name = "songs"; break;
                }
                if (vis == st_name) is_active = true;
            }
        }

        // Use toggle-button state (proper toggle semantics for a11y), not just a CSS class.
        // updating_pills_ guard prevents these set_active calls from re-entering the handler.
        gtk_check_button_set_active(GTK_CHECK_BUTTON(child), is_active ? TRUE : FALSE);

        child = gtk_widget_get_next_sibling(child);
    }

    updating_pills_ = false;
}

// ============================================================================
// GENRE FILTER POPOVER
// ============================================================================
void SearchResultsPage::setup_genre_filter_popover(SearchSectionType type) {
    // Reuse SongsPage genre filter logic: a menu button whose popover holds a
    // searchable list of genres with counts. Built from the current result set.
    (void)type;

    genre_button_ = gtk_menu_button_new();
    gtk_widget_add_css_class(genre_button_, "songs-genre-filter");
    gtk_widget_set_tooltip_text(genre_button_, _("Filter by genre"));
    gtk_accessible_update_property(GTK_ACCESSIBLE(genre_button_),
                                   GTK_ACCESSIBLE_PROPERTY_LABEL,
                                   _("Filter by genre"), -1);
    gtk_widget_set_halign(genre_button_, GTK_ALIGN_START);
    gtk_widget_set_size_request(genre_button_, 160, -1);
    gtk_widget_set_visible(genre_button_, TRUE);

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

    GtkWidget* count_label = gtk_label_new("");
    gtk_widget_add_css_class(count_label, "songs-filter-count");
    gtk_label_set_ellipsize(GTK_LABEL(count_label), PANGO_ELLIPSIZE_END);
    gtk_widget_set_valign(count_label, GTK_ALIGN_CENTER);
    gtk_widget_set_margin_start(count_label, 10);
    gtk_widget_set_hexpand(count_label, FALSE);
    gtk_widget_set_visible(count_label, TRUE);
    genre_count_label_ = count_label;

    // Append the genre filter row after the filter chips in the sticky header.
    GtkWidget* genre_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_add_css_class(genre_row, "search-genre-filter-row");
    gtk_widget_set_margin_start(genre_row, 24);
    gtk_widget_set_margin_end(genre_row, 24);
    gtk_widget_set_margin_bottom(genre_row, 8);
    gtk_widget_set_hexpand(genre_row, TRUE);
    gtk_widget_set_visible(genre_row, TRUE);
    gtk_box_append(GTK_BOX(genre_row), genre_button_);
    gtk_box_append(GTK_BOX(genre_row), clear_button);
    gtk_box_append(GTK_BOX(genre_row), count_label);

    if (filter_chips_box_) {
        GtkWidget* parent = gtk_widget_get_parent(filter_chips_box_.get());
        if (parent && GTK_IS_BOX(parent)) {
            gtk_box_insert_child_after(GTK_BOX(parent), genre_row,
                                       filter_chips_box_.get());
        }
    } else if (sticky_header_) {
        gtk_box_append(GTK_BOX(sticky_header_.get()), genre_row);
    }

    rebuild_genre_filter(SearchSectionType::Songs);
}

void SearchResultsPage::rebuild_genre_filter(SearchSectionType type) {
    // Build the genre list from the full result set, never from the already
    // filtered subset, so the picker keeps every genre selectable.
    // Merge case/whitespace variants so one picker entry covers them all.
    if (!genre_list_) return;

    const auto genre_source = all_tracks_.empty()
        ? genres_ : extract_genres_from_tracks(all_tracks_);
    std::map<std::string, std::pair<std::string, int>> merged;
    genre_total_tracks_ = 0;
    for (const auto& ge : genre_source) {
        std::string label = ge.name;
        trim_genre_label(label);
        if (label.empty()) continue;
        auto& entry = merged[normalize_genre_key(label)];
        if (entry.first.empty()) entry.first = label;
        entry.second += static_cast<int>(ge.track_count);
        genre_total_tracks_ += static_cast<int>(ge.track_count);
    }

    safe_list_box_remove_all(GTK_LIST_BOX(genre_list_));
    safe_list_box_append(GTK_LIST_BOX(genre_list_),
                         make_genre_row("", _("All Genres"), genre_total_tracks_));
    bool filter_present = config_.genre_filter.empty() ||
        merged.count(normalize_genre_key(config_.genre_filter)) > 0;
    for (const auto& [key, entry] : merged) {
        (void)key;
        safe_list_box_append(GTK_LIST_BOX(genre_list_),
                             make_genre_row(entry.first, entry.first,
                                            entry.second));
    }
    // Keep a programmatically-set filter selectable even when absent from
    // the current result snapshot.
    if (!filter_present) {
        safe_list_box_append(GTK_LIST_BOX(genre_list_),
                             make_genre_row(config_.genre_filter, config_.genre_filter, 0));
    }
    refresh_genre_rows();
    apply_genre_search();
    update_filter_controls();
}

void SearchResultsPage::refresh_genre_rows() {
    if (!genre_list_) return;
    const std::string active = normalize_genre_key(config_.genre_filter);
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

void SearchResultsPage::apply_genre_search() {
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

GtkWidget* SearchResultsPage::make_genre_row(const std::string& value,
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

void SearchResultsPage::set_genre_filter(const std::string& genre) {
    config_.genre_filter = genre;
    save_search_config();
    update_filter_controls();
    // Re-render existing results with the new genre filter (no remote fetch).
    if (!current_query_.empty() || cloud_browse_mode_) {
        re_render_with_scope();
    }
}

void SearchResultsPage::update_filter_controls() {
    if (genre_clear_button_) {
        gtk_widget_set_visible(genre_clear_button_,
                               config_.genre_filter.empty() ? FALSE : TRUE);
    }
    if (genre_button_) {
        std::string tip;
        if (config_.genre_filter.empty()) {
            tip = _("Filter by genre");
        } else {
            char tip_buf[256];
            std::snprintf(tip_buf, sizeof(tip_buf),
                          _("Genre: %s (clear to reset)"),
                          config_.genre_filter.c_str());
            tip = tip_buf;
        }
        gtk_widget_set_tooltip_text(genre_button_, tip.c_str());
    }
    if (genre_button_label_) {
        gtk_label_set_text(GTK_LABEL(genre_button_label_),
                           config_.genre_filter.empty() ? _("All Genres")
                                                        : config_.genre_filter.c_str());
    }
    refresh_genre_rows();
    if (!genre_count_label_) return;
    std::string text;
    if (genre_total_tracks_ == 0) {
        text = _("No songs");
    } else {
        char count_buf[64];
        std::snprintf(count_buf, sizeof(count_buf),
                      P_("%zu song", "%zu songs", genre_total_tracks_),
                      static_cast<size_t>(genre_total_tracks_));
        text = config_.genre_filter.empty()
            ? std::string(count_buf)
            : config_.genre_filter + " · " + count_buf;
    }
    gtk_label_set_text(GTK_LABEL(genre_count_label_), text.c_str());
}

void SearchResultsPage::on_genre_row_clicked(GtkButton* button, gpointer user_data) {
    auto* self = static_cast<SearchResultsPage*>(user_data);
    if (!self) return;
    const char* value = static_cast<const char*>(
        g_object_get_data(G_OBJECT(button), "genre-value"));
    self->set_genre_filter(value ? value : "");
    if (self->genre_popover_) {
        gtk_popover_popdown(GTK_POPOVER(self->genre_popover_));
    }
}

void SearchResultsPage::on_genre_search_changed(GtkSearchEntry* /*entry*/,
                                                gpointer user_data) {
    auto* self = static_cast<SearchResultsPage*>(user_data);
    if (self) self->apply_genre_search();
}

void SearchResultsPage::on_genre_popover_shown(GtkWidget* /*widget*/,
                                               gpointer user_data) {
    auto* self = static_cast<SearchResultsPage*>(user_data);
    if (self && self->genre_search_) {
        gtk_widget_grab_focus(self->genre_search_);
    }
}

void SearchResultsPage::on_genre_clear_clicked(GtkButton* /*button*/,
                                               gpointer user_data) {
    auto* self = static_cast<SearchResultsPage*>(user_data);
    if (self) self->set_genre_filter("");
}

// ============================================================================
// SCOPE HANDLING
// ============================================================================
SearchResultsPage::SearchSectionType SearchResultsPage::SearchScopeToSection(SearchResultsPage::SearchScope scope) {
    switch (scope) {
        case SearchResultsPage::SearchScope::Songs:    return SearchResultsPage::SearchSectionType::Songs;
        case SearchResultsPage::SearchScope::Albums:   return SearchResultsPage::SearchSectionType::Albums;
        case SearchResultsPage::SearchScope::Artists:  return SearchResultsPage::SearchSectionType::Artists;
        case SearchResultsPage::SearchScope::Playlists: return SearchResultsPage::SearchSectionType::Playlists;
        case SearchResultsPage::SearchScope::Genres:   return SearchResultsPage::SearchSectionType::Genres;
        case SearchResultsPage::SearchScope::All:
        default:                                       return SearchResultsPage::SearchSectionType::Songs;
    }
}

void SearchResultsPage::set_scope(SearchScope scope) {
    scope_ = scope;
    config_.scope = scope;
    save_search_config();
    update_scope_pill_counts();
    // Local re-render: re-render already-fetched results for the new scope.
    // No remote search is re-run (fixes #14: scope switch resets scroll + re-fetches).
    re_render_with_scope();
}

void SearchResultsPage::re_render_with_scope() {
    // Clear all sections first
    for (auto& section : sections_) {
        clear_section(section.type);
    }

    // Build the displayed track list from the unfiltered master result set
    // using the shared source/genre/sort pipeline.
    std::vector<Track> filtered_tracks = filtered_and_sorted_tracks();
    populate_result_cache(filtered_tracks);
    rebuild_genre_filter(SearchSectionType::Songs);
    result_track_ids_.clear();
    result_track_ids_.reserve(filtered_tracks.size());
    for (const auto& t : filtered_tracks) result_track_ids_.push_back(t.id);

    if (filtered_tracks.empty()) {
        for (auto& section : sections_) {
            if (section.visible) {
                if (section.loading_skeleton) gtk_widget_set_visible(section.loading_skeleton, FALSE);
                gtk_widget_set_visible(section.empty_state, TRUE);
                gtk_widget_set_visible(section.container, FALSE);
            }
        }
        show_empty_state("No results found for \"" + current_query_ + "\"");
        update_scope_pill_counts();
        return;
    }

    const auto& albums = albums_;
    const auto& artists = artists_;
    const auto& playlists = playlists_;
    const auto& genres = genres_;

    // Render per section based on scope
    switch (config_.scope) {
        case SearchScope::All:
            render_songs_section(filtered_tracks);
            render_albums_section(filtered_tracks);
            render_artists_section(filtered_tracks);
            render_playlists_section(playlists);
            render_genres_section(genres);
            show_section(SearchSectionType::Songs);
            break;
        case SearchScope::Songs:
            render_songs_section(filtered_tracks);
            show_section(SearchSectionType::Songs);
            break;
        case SearchScope::Albums:
            render_albums_section(filtered_tracks);
            show_section(SearchSectionType::Albums);
            break;
        case SearchScope::Artists:
            render_artists_section(filtered_tracks);
            show_section(SearchSectionType::Artists);
            break;
        case SearchScope::Playlists:
            render_playlists_section(playlists);
            show_section(SearchSectionType::Playlists);
            break;
        case SearchScope::Genres:
            render_genres_section(genres);
            show_section(SearchSectionType::Genres);
            break;
    }

    // Update scope pill counts
    update_scope_pill_counts();

    // Show the results stack
    set_content(stack_.get());

    // Keep header expanded when there are results
    update_header_expansion();
}

void SearchResultsPage::update_scope_buttons() {
    // Update scope pills active state
    update_scope_pill_counts();
}

} // namespace lollypop
