/**
 * Lollypop C++ - SearchResultsPage.CloudLibrary.cpp
 * Cloud library async loader, result application & cloud empty state.
 */

#include "ui/pages/SearchResultsPage.hpp"
#include "SearchResultsPage.CloudLibrary.hpp"
#include "SearchResultsPage.SearchQueryState.hpp"
#include "main_window.hpp"
#include "controller.hpp"
#include "panels/middle_library.hpp"
#include "remote/cancellation.hpp"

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

using namespace search_detail;

// ============================================================================
// CLOUD LIBRARY BROWSING
// ============================================================================
void SearchResultsPage::load_cloud_library() {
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

    // Show loading state immediately (non-blocking).
    for (auto& section : sections_) {
        if (section.visible && section.loading_skeleton) {
            gtk_widget_set_visible(section.loading_skeleton, TRUE);
        }
        if (section.visible && section.container) {
            gtk_widget_set_visible(section.container, FALSE);
        }
        if (section.visible && section.empty_state) {
            gtk_widget_set_visible(section.empty_state, FALSE);
        }
    }

    if (query_label_) {
        gtk_label_set_text(GTK_LABEL(query_label_.get()), "Cloud Library");
    }

    std::shared_ptr<std::atomic<bool>> alive = alive_;
    const uint64_t generation = ++current_generation_;
    const uint64_t job = ++cloud_job_;
    current_query_.clear();
    cloud_browse_mode_ = true;
    update_header_expansion();

    // Cancel the previous cloud query before joining so the UI never blocks on
    // a stale 500-track fetch.
    if (cloud_cancel_flag_) cloud_cancel_flag_->store(true, std::memory_order_release);
    auto cancel_flag = std::make_shared<std::atomic<bool>>(false);
    cloud_cancel_flag_ = cancel_flag;
    CancellationToken cancel_token(cancel_flag);

    // Join any previous finished worker; then start new owned worker (never detached).
    {
        std::lock_guard<std::mutex> lock(cloud_worker_mutex_);
        if (cloud_worker_.joinable()) cloud_worker_.join();
        cloud_worker_ = std::thread([this, remote_service, alive, generation, job, cancel_token]() {
            std::vector<Track> tracks;
            {
                std::lock_guard<std::mutex> slock(g_search_mutex);
                if (!alive || !*alive || job != cloud_job_.load()) return;
                // One bounded page; MUST stay local-only (prefetch_art=false).
                tracks = remote_service->get_all_remote_tracks(50, false, cancel_token, 0);
            }
            auto* payload = new SearchResultPayload{alive, this, generation, std::move(tracks)};
            g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, [](gpointer data) -> gboolean {
                auto* p = static_cast<SearchResultPayload*>(data);
                if (p->alive && *p->alive && p->page)
                    p->page->apply_cloud_library_results(p->generation, std::move(p->tracks));
                return G_SOURCE_REMOVE;
            }, payload, free_search_result);
        });
    }
}

void SearchResultsPage::apply_cloud_library_results(uint64_t generation,
                                                    std::vector<Track>&& tracks) {
    if (generation != current_generation_) return;  // Stale result

    if (tracks.empty()) {
        show_cloud_empty_state("No tracks in cloud library");
        return;
    }

    // Render through the same path as local search (extracts albums/artists/genres).
    apply_sectioned_results_enhanced(generation, std::move(tracks));
    cancel_active_search();
    set_search_spinner(false);
    is_searching_ = false;
    update_header_expansion();
}

void SearchResultsPage::show_cloud_empty_state(const std::string& message) {
    set_search_spinner(false);
    present_empty_state("Cloud Library", message);

    gtk_widget_set_visible(empty_actions_box_.get(), FALSE);

    bool has_backend = backend_controller_ != nullptr;
    bool has_remote = has_backend && backend_controller_->get_remote_service() != nullptr;
    bool remote_enabled = has_remote && backend_controller_->get_remote_service()->enabled();
    bool catalogue_synced = remote_enabled && backend_controller_->get_remote_service()->catalogue() &&
                            backend_controller_->get_remote_service()->catalogue()->has_snapshot();

    if (!has_backend) {
        add_empty_action("Open Settings", [this] {
            if (main_window_) {
                if (auto* ml = main_window_->get_middle_library())
                    ml->set_active_page("settings");
            }
        });
    } else if (!has_remote) {
        add_empty_action("Open Settings", [this] {
            if (main_window_) {
                if (auto* ml = main_window_->get_middle_library())
                    ml->set_active_page("settings");
            }
        });
    } else if (!remote_enabled) {
        add_empty_action("Enable Cloud Library", [this] {
            if (main_window_) {
                if (auto* ml = main_window_->get_middle_library())
                    ml->set_active_page("settings");
            }
        });
        add_empty_action("Refresh Catalogue", [this] {
            auto cancel_flag = std::make_shared<std::atomic<bool>>(false);
            CancellationToken cancel_token(cancel_flag);
            if (auto* rs = backend_controller_->get_remote_service())
                rs->refresh_catalogue(cancel_token);
        });
    } else if (!catalogue_synced) {
        add_empty_action("Refresh Catalogue", [this] {
            auto cancel_flag = std::make_shared<std::atomic<bool>>(false);
            CancellationToken cancel_token(cancel_flag);
            if (auto* rs = backend_controller_->get_remote_service())
                rs->refresh_catalogue(cancel_token);
        });
    } else {
        add_empty_action("Retry", [this] {
            if (!current_query_.empty()) search(current_query_);
            else load_cloud_library();
        });
    }
    gtk_widget_set_visible(empty_actions_box_.get(), TRUE);
}

} // namespace lollypop
