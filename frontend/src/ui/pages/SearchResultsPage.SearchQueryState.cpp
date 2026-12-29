/**
 * Lollypop C++ - SearchResultsPage.SearchQueryState.cpp
 * Search execution, debounce, cancellation, query entry, recent queries, history & scroll.
 */

#include "ui/pages/SearchResultsPage.hpp"
#include "SearchResultsPage.SearchQueryState.hpp"
#include "main_window.hpp"
#include "controller.hpp"
#include "panels/middle_library.hpp"
#include "remote/cancellation.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <gtk/gtk.h>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace lollypop {

namespace search_detail {

// SQLite storage is shared with the UI thread; serialising searches keeps
// concurrent queries from overlapping while still keeping the UI responsive.
std::mutex g_search_mutex;

void free_search_result(gpointer data) {
    delete static_cast<SearchResultPayload*>(data);
}

} // namespace search_detail

using namespace search_detail;

void SearchResultsPage::set_search_entry_text(const std::string& text) {
    if (!search_entry_) return;
    auto* editable = GTK_EDITABLE(search_entry_.get());
    const char* current = gtk_editable_get_text(editable);
    if (current && text == current) return;
    // GtkSearchEntry emits "search-changed" after its own delay even for
    // programmatic text changes. Suppress that single delayed emission instead
    // of clearing the guard immediately, and clear it on a timer in case no
    // signal arrives.
    suppress_search_changed_ = true;
    suppress_search_changed_text_ = text;
    if (suppress_clear_source_id_ != 0) {
        g_source_remove(suppress_clear_source_id_);
        suppress_clear_source_id_ = 0;
    }
    gtk_editable_set_text(editable, text.c_str());
    const guint delay = gtk_search_entry_get_search_delay(
        GTK_SEARCH_ENTRY(search_entry_.get())) + 50;
    suppress_clear_source_id_ = g_timeout_add(delay, [](gpointer data) -> gboolean {
        auto* self = static_cast<SearchResultsPage*>(data);
        self->suppress_clear_source_id_ = 0;
        self->suppress_search_changed_ = false;
        self->suppress_search_changed_text_.clear();
        return G_SOURCE_REMOVE;
    }, this);
}

void SearchResultsPage::set_search_spinner(bool active) {
    if (!search_spinner_) return;
    gtk_widget_set_visible(search_spinner_.get(), active ? TRUE : FALSE);
    if (active) gtk_spinner_start(GTK_SPINNER(search_spinner_.get()));
    else gtk_spinner_stop(GTK_SPINNER(search_spinner_.get()));
}

// ============================================================================
// SEARCH ENTRY & RECENT QUERIES
// ============================================================================
void SearchResultsPage::set_header_hovered(bool hovered) {
    if (header_hovered_ == hovered) return;
    header_hovered_ = hovered;
    update_header_expansion();
}

void SearchResultsPage::update_header_expansion() {
    // Collapsed header: plain searchbar + history/clock + upload button.
    // Hovering the header reveals the filter chips, scope pills, genre row,
    // and query label along the searchbar.
    const bool expanded = header_hovered_;
    if (sticky_header_) {
        if (expanded) gtk_widget_add_css_class(sticky_header_.get(), "search-header-expanded");
        else gtk_widget_remove_css_class(sticky_header_.get(), "search-header-expanded");
    }
    if (header_hover_revealer_) {
        gtk_revealer_set_reveal_child(GTK_REVEALER(header_hover_revealer_.get()),
                                      expanded ? TRUE : FALSE);
    }
    // Show the "Search" title only in the expanded state so the collapsed
    // header stays a plain searchbar.
    if (search_label_) {
        gtk_widget_set_visible(search_label_.get(), expanded ? TRUE : FALSE);
    }
}

void SearchResultsPage::on_search_changed() {
    const char* text = gtk_editable_get_text(GTK_EDITABLE(search_entry_.get()));
    if (suppress_search_changed_) {
        if (text && suppress_search_changed_text_ == text) {
            // Consume the single delayed signal emitted by our programmatic update.
            suppress_search_changed_ = false;
            suppress_search_changed_text_.clear();
            if (suppress_clear_source_id_ != 0) {
                g_source_remove(suppress_clear_source_id_);
                suppress_clear_source_id_ = 0;
            }
            return;
        }
        // The user typed over our programmatic update; resume normal handling.
        suppress_search_changed_ = false;
        suppress_search_changed_text_.clear();
        if (suppress_clear_source_id_ != 0) {
            g_source_remove(suppress_clear_source_id_);
            suppress_clear_source_id_ = 0;
        }
    }
    cancel_debounce();

    pending_query_ = text ? text : "";

    // Trim check
    std::string trimmed = pending_query_;
    size_t s0 = trimmed.find_first_not_of(" \t\r\n");
    if (s0 == std::string::npos) trimmed.clear();
    else trimmed = trimmed.substr(s0, trimmed.find_last_not_of(" \t\r\n") - s0 + 1);

    if (trimmed.empty()) {
        is_searching_ = false;
        current_query_.clear();
        pending_query_.clear();
        cloud_browse_mode_ = false;
        cancel_active_search();
        set_search_spinner(false);
        show_browse_mode(BrowseMode::Landing);
        return;
    }

    // Show spinner while debouncing the query.
    ++current_generation_;  // Discard landing/older results during debounce.
    cancel_active_search();
    is_searching_ = true;
    set_search_spinner(true);
    update_header_expansion();

    debounce_source_id_ = g_timeout_add(250, [](gpointer data) -> gboolean {
        auto* self = static_cast<SearchResultsPage*>(data);
        self->debounce_source_id_ = 0;
        self->is_searching_ = false;
        if (self->alive_ && *self->alive_ && !self->pending_query_.empty()) {
            self->search(self->pending_query_);
        } else {
            self->set_search_spinner(false);
        }
        self->update_header_expansion();
        return G_SOURCE_REMOVE;
    }, this);
}

void SearchResultsPage::on_search_activated() {
    cancel_debounce();
    if (!backend_controller_) return;

    const char* text = gtk_editable_get_text(GTK_EDITABLE(search_entry_.get()));
    std::string query = text ? text : "";

    // Trim
    size_t start = query.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) {
        show_browse();
        return;
    }
    size_t end = query.find_last_not_of(" \t\r\n");
    query = query.substr(start, end - start + 1);

    // Add to recent queries
    add_recent_query(query);

    update_header_expansion();
    search(query);
}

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
                self->set_search_entry_text(label);
                self->on_search_activated();
            }
            gtk_popover_popdown(GTK_POPOVER(self->recent_queries_popover_.get()));
        }), this);
        gtk_list_box_append(GTK_LIST_BOX(list), row);
    }

    gtk_popover_set_child(GTK_POPOVER(recent_queries_popover_.get()), list);
}

void SearchResultsPage::show_recent_queries_popover() {
    if (!recent_queries_popover_) {
        recent_queries_popover_.reset(gtk_popover_new());
        g_object_ref_sink(recent_queries_popover_.get());
        gtk_widget_add_css_class(recent_queries_popover_.get(), "recent-queries-popover");
        gtk_widget_set_parent(recent_queries_popover_.get(), search_entry_.get());
        gtk_popover_set_position(GTK_POPOVER(recent_queries_popover_.get()), GTK_POS_BOTTOM);
    }
    rebuild_recent_queries_popover();
    gtk_widget_set_visible(recent_queries_popover_.get(), TRUE);
}

// ============================================================================
// HISTORY NAVIGATION
// ============================================================================
void SearchResultsPage::push_history(const std::string& query, SearchScope scope, double scroll) {
    // Truncate forward history
    history_.resize(history_index_ + 1);

    history_.push_back({query, scope, scroll});
    history_index_ = history_.size() - 1;

    // Limit history size
    if (history_.size() > 100) {
        history_.erase(history_.begin());
        history_index_--;
    }
}

void SearchResultsPage::restore_history(int index) {
    if (index < 0 || index >= (int)history_.size()) return;

    const auto& entry = history_[index];
    history_index_ = index;

    config_.scope = entry.scope;
    set_scope(entry.scope);

    set_search_entry_text(entry.query);
    search(entry.query);
}

double SearchResultsPage::current_scroll_offset() const {
    // Get from MiddleLibrary's scrolled window
    if (main_window_) {
        MiddleLibrary* middle = main_window_->get_middle_library();
        if (middle) return middle->current_scroll();
    }
    return 0.0;
}

// ============================================================================
// SEARCH LOGIC
// ============================================================================
void SearchResultsPage::search(const std::string& query) {
    const uint64_t generation = ++current_generation_;
    current_query_ = query;
    cloud_browse_mode_ = false;  // Explicit search clears cloud browse mode

    // This call is authoritative: cancel any pending debounced search.
    cancel_debounce();

    // Sync the search entry with the query being executed without feeding
    // "search-changed" back into the debounce loop.
    set_search_entry_text(query);

    if (query.empty()) {
        show_browse();
        return;
    }

    if (query_label_) {
        gtk_label_set_text(GTK_LABEL(query_label_.get()),
                           ("Results for \"" + query + "\"").c_str());
    }

    // The search page is cloud-specific: query the remote library catalogue
    // backed by the HF S3 bucket instead of the local library.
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

    // The remote query is now in flight: show the spinner and keep the header
    // expanded so the user sees a loading affordance while results arrive.
    is_searching_ = true;
    set_search_spinner(true);
    update_header_expansion();

    // Show loading skeletons only for the active section (not all sections).
    // Only one stack page is visible at a time; showing skeletons everywhere
    // (Finding #25) causes misleading loading indicators for off-screen sections.
    for (auto& section : sections_) {
        bool is_active_section = false;
        switch (config_.scope) {
            case SearchScope::All:    is_active_section = (section.type == SearchSectionType::Songs); break;
            case SearchScope::Songs:  is_active_section = (section.type == SearchSectionType::Songs); break;
            case SearchScope::Albums: is_active_section = (section.type == SearchSectionType::Albums); break;
            case SearchScope::Artists: is_active_section = (section.type == SearchSectionType::Artists); break;
            case SearchScope::Playlists: is_active_section = (section.type == SearchSectionType::Playlists); break;
            case SearchScope::Genres: is_active_section = (section.type == SearchSectionType::Genres); break;
        }
        if (!is_active_section) continue;
        if (section.loading_skeleton) {
            gtk_widget_set_visible(section.loading_skeleton, TRUE);
        }
        if (section.container) {
            gtk_widget_set_visible(section.container, FALSE);
        }
        if (section.empty_state) {
            gtk_widget_set_visible(section.empty_state, FALSE);
        }
    }

    // Cancel any in-flight search so stale results never overwrite newer ones.
    cancel_active_search();

    auto cancel_flag = std::make_shared<std::atomic<bool>>(false);
    active_search_cancel_flag_ = cancel_flag;
    CancellationToken cancel_token(cancel_flag);

    std::shared_ptr<std::atomic<bool>> alive = alive_;
    SearchResultsPage* self = this;

    std::thread([remote_service, alive, self, generation, query, cancel_token]() {
        std::vector<Track> tracks;
        {
            std::lock_guard<std::mutex> lock(g_search_mutex);
            if (!alive || !*alive) return;  // Page/service torn down
            if (cancel_token.cancelled()) return;
            tracks = remote_service->search_tracks(query, 50, 0, cancel_token);
        }

        auto* payload = new SearchResultPayload{
            alive, self, generation, std::move(tracks)};
        g_idle_add_full(
            G_PRIORITY_DEFAULT_IDLE,
            [](gpointer data) -> gboolean {
                auto* p = static_cast<SearchResultPayload*>(data);
                if (p->alive && *p->alive && p->page) {
                    p->page->apply_sectioned_results_enhanced(
                        p->generation, std::move(p->tracks));
                }
                return G_SOURCE_REMOVE;
            },
            payload, free_search_result);
    }).detach();
}

gboolean SearchResultsPage::on_debounce_timeout(gpointer data) {
    auto* self = static_cast<SearchResultsPage*>(data);
    self->debounce_source_id_ = 0;
    if (self->alive_ && *self->alive_ && !self->pending_query_.empty()) {
        self->search(self->pending_query_);
    }
    return G_SOURCE_REMOVE;
}

void SearchResultsPage::cancel_debounce() {
    if (debounce_source_id_ != 0) {
        g_source_remove(debounce_source_id_);
        debounce_source_id_ = 0;
    }
}

void SearchResultsPage::cancel_active_search() {
    if (active_search_cancel_flag_) {
        active_search_cancel_flag_->store(true, std::memory_order_release);
        active_search_cancel_flag_.reset();
    }
}

void SearchResultsPage::handle_scroll(GtkAdjustment* adjustment) {
    if (!adjustment || browse_mode_ == BrowseMode::Landing || !browse_page_ ||
        !gtk_widget_get_visible(browse_page_.get())) return;
    if (browse_mode_ == BrowseMode::AllMusic) {
        update_all_music_window(adjustment);
        return;
    }
    if (gtk_adjustment_get_value(adjustment) + gtk_adjustment_get_page_size(adjustment) >=
        gtk_adjustment_get_upper(adjustment) - 300) load_browse_page();
}

} // namespace lollypop
