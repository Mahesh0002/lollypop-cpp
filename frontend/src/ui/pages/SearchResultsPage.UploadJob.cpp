/**
 * Lollypop C++ - SearchResultsPage.UploadJob.cpp
 * Cloud upload dialog, extension path resolution, subprocess runner & log streaming.
 */

#include "ui/pages/SearchResultsPage.hpp"
#include "SearchResultsPage.UploadJob.hpp"
#include "main_window.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <gtk/gtk.h>
#include <memory>
#include <mutex>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace lollypop {

namespace {

enum class UploadJobKind { Download };

struct UploadJobPayload {
    std::shared_ptr<std::atomic<bool>> alive;
    SearchResultsPage* page;
    uint64_t job_generation;
    std::shared_ptr<UploadIdleState> idle_state;
    UploadJobKind kind;
    std::string out;
    std::string err;
    int exit_code = 0;
};

void free_upload_job(gpointer data) {
    delete static_cast<UploadJobPayload*>(data);
}

struct UploadLogPayload {
    std::shared_ptr<std::atomic<bool>> alive;
    SearchResultsPage* page;
    uint64_t job_generation;
    std::string line;
};

void free_upload_log(gpointer data) {
    delete static_cast<UploadLogPayload*>(data);
}

std::filesystem::path extension_dir_path() {
    if (const char* env = g_getenv("MUSIC_EXTENSION_DIR"); env && *env)
        return std::filesystem::path(env);

    // Preferred: user config location (portable, no source-tree assumption)
    const char* cfg = g_get_user_config_dir();
    std::filesystem::path base = cfg && *cfg ? cfg : g_get_home_dir();
    std::filesystem::path preferred = base / "lollypop-cpp" / "extension";
    if (std::filesystem::exists(preferred / "scripts" / "push_media_check.py"))
        return preferred;

    // Optional: alongside the running binary for packaged/dev builds
    gchar* exe = g_file_read_link("/proc/self/exe", nullptr);
    if (exe) {
        std::filesystem::path near = std::filesystem::path(exe).parent_path() / "../share/lollypop-cpp/extension";
        g_free(exe);
        std::error_code ec;
        near = std::filesystem::weakly_canonical(near, ec);
        if (!ec && std::filesystem::exists(near / "scripts" / "push_media_check.py"))
            return near;
    }
    return preferred; // deterministic; UI can show actionable "missing extension" error
}

std::string extension_dir() { return extension_dir_path().string(); }

std::string venv_python() {
    return extension_dir() + "/.venv/bin/python";
}

std::string upload_python() {
    std::string python = venv_python();
    return g_file_test(python.c_str(), G_FILE_TEST_EXISTS) ? python : "python3";
}

std::string push_media_check_script() {
    return extension_dir() + "/scripts/push_media_check.py";
}

} // namespace

// ============================================================================
// UPLOAD TO CLOUD
// ============================================================================
void SearchResultsPage::on_upload_clicked() {
    if (upload_dialog_) {
        gtk_window_present(GTK_WINDOW(upload_dialog_));
        return;
    }

    GtkWindow* parent_window = main_window_ ? GTK_WINDOW(main_window_->get_window()) : nullptr;
    upload_dialog_ = gtk_dialog_new_with_buttons(
        "Upload to Cloud Library",
        parent_window,
        parent_window ? static_cast<GtkDialogFlags>(
                            GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT)
                      : GTK_DIALOG_MODAL,
        "_Close", GTK_RESPONSE_CLOSE,
        nullptr);
    gtk_window_set_default_size(GTK_WINDOW(upload_dialog_), 600, 500);
    g_signal_connect(upload_dialog_, "destroy",
                     G_CALLBACK(+[](GtkWidget*, gpointer user_data) {
                         auto* self = static_cast<SearchResultsPage*>(user_data);
                         self->upload_dialog_ = nullptr;
                         self->upload_url_entry_ = nullptr;
                         self->upload_album_check_ = nullptr;
                         self->upload_log_scrolled_ = nullptr;
                         self->upload_log_label_ = nullptr;
                         self->upload_progress_bar_ = nullptr;
                         self->upload_cancel_btn_ = nullptr;
                         self->upload_download_btn_ = nullptr;
                     }), this);
    g_signal_connect(upload_dialog_, "response",
                     G_CALLBACK(+[](GtkDialog*, int response_id,
                                    gpointer user_data) {
                         auto* self = static_cast<SearchResultsPage*>(user_data);
                         if (!self || !self->alive_ || !*self->alive_) return;
                         self->on_upload_response(response_id);
                     }),
                     this);

    GtkWidget* content = gtk_dialog_get_content_area(GTK_DIALOG(upload_dialog_));
    gtk_widget_set_hexpand(content, TRUE);
    gtk_widget_set_valign(content, GTK_ALIGN_START);
    gtk_box_set_spacing(GTK_BOX(content), 12);
    gtk_widget_set_margin_start(content, 12);
    gtk_widget_set_margin_end(content, 12);
    gtk_widget_set_margin_top(content, 12);
    gtk_widget_set_margin_bottom(content, 12);

    // --- URL entry ---
    GtkWidget* url_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_hexpand(url_box, TRUE);
    gtk_widget_set_visible(url_box, TRUE);

    GtkWidget* url_label = gtk_label_new("URL or search text");
    gtk_widget_add_css_class(url_label, "caption");
    gtk_label_set_xalign(GTK_LABEL(url_label), 0.0);
    gtk_widget_set_visible(url_label, TRUE);
    gtk_box_append(GTK_BOX(url_box), url_label);

    upload_url_entry_ = gtk_entry_new();
    gtk_widget_add_css_class(upload_url_entry_, "upload-url-entry");
    gtk_entry_set_placeholder_text(GTK_ENTRY(upload_url_entry_),
        "https://music.apple.com/... or search text");
    gtk_widget_set_hexpand(upload_url_entry_, TRUE);
    gtk_widget_set_visible(upload_url_entry_, TRUE);
    gtk_box_append(GTK_BOX(url_box), upload_url_entry_);

    gtk_box_append(GTK_BOX(content), url_box);

    // --- Album checkbox ---
    upload_album_check_ = gtk_check_button_new_with_label("Album / playlist");
    gtk_widget_set_visible(upload_album_check_, TRUE);
    gtk_box_append(GTK_BOX(content), upload_album_check_);

    // --- Upload button (combined download + publish to cloud) ---
    upload_download_btn_ = gtk_button_new_with_label("Upload to Cloud");
    gtk_widget_add_css_class(upload_download_btn_, "upload-download-btn");
    gtk_widget_set_hexpand(upload_download_btn_, TRUE);
    gtk_widget_set_visible(upload_download_btn_, TRUE);
    g_signal_connect(upload_download_btn_, "clicked",
                     G_CALLBACK(+[](GtkButton*, gpointer user_data) {
                         auto* self = static_cast<SearchResultsPage*>(user_data);
                         self->on_upload_download();
                     }),
                     this);
    gtk_box_append(GTK_BOX(content), upload_download_btn_);

    // --- Status / log area (scrollable) ---
    upload_log_scrolled_ = gtk_scrolled_window_new();
    gtk_widget_add_css_class(upload_log_scrolled_, "upload-log-scrolled");
    gtk_widget_set_hexpand(upload_log_scrolled_, TRUE);
    gtk_widget_set_vexpand(upload_log_scrolled_, TRUE);
    gtk_widget_set_visible(upload_log_scrolled_, TRUE);
    gtk_box_append(GTK_BOX(content), upload_log_scrolled_);

    upload_log_label_ = gtk_label_new("Ready — nothing saved locally");
    gtk_widget_add_css_class(upload_log_label_, "upload-log-label");
    gtk_label_set_xalign(GTK_LABEL(upload_log_label_), 0.0);
    gtk_label_set_yalign(GTK_LABEL(upload_log_label_), 0.0);
    gtk_label_set_wrap(GTK_LABEL(upload_log_label_), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(upload_log_label_), PANGO_WRAP_WORD_CHAR);
    gtk_widget_set_hexpand(upload_log_label_, TRUE);
    gtk_widget_set_vexpand(upload_log_label_, FALSE);
    gtk_widget_set_visible(upload_log_label_, TRUE);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(upload_log_scrolled_),
                                  upload_log_label_);

    // --- Progress bar ---
    upload_progress_bar_ = gtk_progress_bar_new();
    gtk_widget_add_css_class(upload_progress_bar_, "upload-progress-bar");
    gtk_progress_bar_set_show_text(GTK_PROGRESS_BAR(upload_progress_bar_), TRUE);
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(upload_progress_bar_), 0.0);
    gtk_widget_set_hexpand(upload_progress_bar_, TRUE);
    gtk_widget_set_visible(upload_progress_bar_, FALSE);
    gtk_box_append(GTK_BOX(content), upload_progress_bar_);

    // --- Cancel / close button row ---
    GtkWidget* btn_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_set_hexpand(btn_box, TRUE);
    gtk_widget_set_halign(btn_box, GTK_ALIGN_END);
    gtk_widget_set_visible(btn_box, TRUE);

    upload_cancel_btn_ = gtk_button_new_with_label("Cancel");
    gtk_widget_add_css_class(upload_cancel_btn_, "upload-cancel-btn");
    gtk_widget_set_sensitive(upload_cancel_btn_, FALSE);
    gtk_widget_set_visible(upload_cancel_btn_, TRUE);
    g_signal_connect(upload_cancel_btn_, "clicked",
        reinterpret_cast<GCallback>(+[](GtkButton*, gpointer user_data) {
            auto* self = static_cast<SearchResultsPage*>(user_data);
            if (!self || !self->alive_ || !*self->alive_) return;
            ++self->upload_job_generation_;  // invalidate in-flight job
        }), this);
    gtk_box_append(GTK_BOX(btn_box), upload_cancel_btn_);

    GtkWidget* close_btn = gtk_button_new_with_label("Close");
    gtk_widget_add_css_class(close_btn, "flat");
    gtk_widget_set_visible(close_btn, TRUE);
    g_signal_connect(close_btn, "clicked",
        reinterpret_cast<GCallback>(+[](GtkButton*, gpointer user_data) {
            auto* self = static_cast<SearchResultsPage*>(user_data);
            if (!self || !self->alive_ || !*self->alive_ || !self->upload_dialog_) return;
            GtkWidget* dialog = self->upload_dialog_;
            self->upload_dialog_ = nullptr;
            gtk_window_close(GTK_WINDOW(dialog));
        }), this);
    gtk_box_append(GTK_BOX(btn_box), close_btn);

    gtk_box_append(GTK_BOX(content), btn_box);

    // Set transient parent so the dialog is modal to the main window.
    if (parent_window) {
        gtk_window_set_transient_for(GTK_WINDOW(upload_dialog_), parent_window);
    }

    gtk_widget_show(upload_dialog_);
}

void SearchResultsPage::on_upload_response(int response_id) {
    if (response_id == GTK_RESPONSE_CLOSE || response_id == GTK_RESPONSE_DELETE_EVENT) {
        GtkWidget* dialog = upload_dialog_;
        upload_dialog_ = nullptr;
        if (dialog) gtk_window_close(GTK_WINDOW(dialog));
        upload_url_entry_ = nullptr;
        upload_album_check_ = nullptr;
        upload_log_scrolled_ = nullptr;
        upload_log_label_ = nullptr;
        upload_progress_bar_ = nullptr;
        upload_cancel_btn_ = nullptr;
        upload_download_btn_ = nullptr;
        pending_upload_query_.clear();
        pending_upload_album_ = false;
        // Invalidate any in-flight upload job so its queued log/finish
        // callbacks cannot touch a later dialog instance.
        ++upload_job_generation_;
        // A stale upload idle must not run against the (now-null) dialog
        // widgets once the dialog is closed.
        if (upload_idle_state_) {
            guint source_id = 0;
            {
                std::lock_guard<std::mutex> lock(upload_idle_state_->mutex);
                upload_idle_state_->done = true;
                source_id = upload_idle_state_->id;
                upload_idle_state_->id = 0;
            }
            if (source_id != 0) g_source_remove(source_id);
        }
    }
}

void SearchResultsPage::append_upload_log(const std::string& text) {
    if (!upload_log_label_) return;
    std::string current = gtk_label_get_text(GTK_LABEL(upload_log_label_));
    std::string updated = current.empty() ? text : current + "\n" + text;
    // Keep the log from growing without bound
    if (updated.size() > 2000) {
        size_t start = updated.size() - 2000;
        while (start < updated.size() &&
               (static_cast<unsigned char>(updated[start]) & 0xC0) == 0x80) {
            ++start;
        }
        updated = updated.substr(start);
    }
    gtk_label_set_text(GTK_LABEL(upload_log_label_), updated.c_str());
    // Auto-scroll log to bottom
    if (upload_log_scrolled_) {
        GtkAdjustment* adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(upload_log_scrolled_));
        if (adj) {
            const double bottom = std::max(0.0,
                gtk_adjustment_get_upper(adj) - gtk_adjustment_get_page_size(adj));
            gtk_adjustment_set_value(adj, bottom);
        }
    }
}

void SearchResultsPage::run_upload_command(const std::vector<std::string>& args,
                                           std::string& out, std::string& err,
                                           int& exit_code) {
    // Build argv for g_spawn_sync
    std::vector<gchar*> argv;
    for (const auto& a : args) argv.push_back(const_cast<gchar*>(a.c_str()));
    argv.push_back(nullptr);

    gchar* stdout_str = nullptr;
    gchar* stderr_str = nullptr;
    gint status = 0;
    GError* error = nullptr;

    // Spawn with absolute paths (no PATH search needed); capture GError so we
    // can report *why* spawning failed instead of a generic 127.
    gboolean ok = g_spawn_sync(nullptr, argv.data(), nullptr,
                               static_cast<GSpawnFlags>(G_SPAWN_SEARCH_PATH | G_SPAWN_DO_NOT_REAP_CHILD),
                               nullptr, nullptr,
                               &stdout_str, &stderr_str, &status, &error);

    if (ok) {
        out = stdout_str ? stdout_str : "";
        err = stderr_str ? stderr_str : "";
        exit_code = g_spawn_check_wait_status(status, nullptr) ? 0 : 1;
        g_free(stdout_str);
        g_free(stderr_str);
    } else {
        out = "";
        err = error ? error->message : "failed to spawn process";
        g_error_free(error);
        exit_code = 127;
    }
}

void SearchResultsPage::run_upload_command_popen(
    const std::vector<std::string>& args,
    std::string& out, std::string& err, int& exit_code,
    const std::function<void(const std::string&)>& on_output) {
    // Build a shell command string (popen uses /bin/sh -c, so PATH resolution
    // works reliably even when launched from the desktop environment).
    // Always single-quote every argument: Apple Music URLs contain '&' and
    // other shell metacharacters.
    std::string cmd;
    for (size_t i = 0; i < args.size(); ++i) {
        if (i > 0) cmd += " ";
        const std::string& a = args[i];
        std::string escaped;
        for (char c : a) {
            if (c == '\'') escaped += "'\\''";
            else escaped += c;
        }
        cmd += "'" + escaped + "'";
    }
    cmd += " 2>&1";

    FILE* pipe = popen(cmd.c_str(), "r");
    if (!pipe) {
        out = "";
        err = "failed to spawn process";
        exit_code = 127;
        return;
    }

    char buffer[4096];
    while (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
        std::string line(buffer);
        out += line;
        if (on_output) {
            while (!line.empty() &&
                   (line.back() == '\n' || line.back() == '\r')) {
                line.pop_back();
            }
            if (!line.empty()) on_output(line);
        }
    }
    int rc = pclose(pipe);
    if (WIFEXITED(rc)) {
        exit_code = WEXITSTATUS(rc);
    } else {
        exit_code = 1;
    }
    err.clear(); // stderr merged into out via "2>&1"
}

void SearchResultsPage::on_upload_download() {
    if (!upload_url_entry_) return;

    const char* text = gtk_editable_get_text(
        GTK_EDITABLE(upload_url_entry_));
    std::string query = text ? text : "";
    size_t start = query.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) {
        // Inline validation: show error state on the entry (#32).
        gtk_widget_add_css_class(upload_url_entry_, "error");
        gtk_widget_set_tooltip_text(upload_url_entry_,
            "Please enter a URL or search text");
        append_upload_log("Error: please enter a URL or search text");
        return;
    }
    // Clear any previous error state (#32).
    gtk_widget_remove_css_class(upload_url_entry_, "error");
    gtk_widget_set_tooltip_text(upload_url_entry_, nullptr);

    size_t end = query.find_last_not_of(" \t\r\n");
    query = query.substr(start, end - start + 1);

    // Remember the query for publishing later
    pending_upload_query_ = query;
    pending_upload_album_ = gtk_check_button_get_active(
        GTK_CHECK_BUTTON(upload_album_check_));

    gtk_widget_set_sensitive(upload_download_btn_, FALSE);
    append_upload_log("Uploading to cloud (RAM-only): " + query);

    // Show progress and cancel affordance (#31).
    if (upload_progress_bar_) {
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(upload_progress_bar_), 0.0);
        gtk_progress_bar_set_text(GTK_PROGRESS_BAR(upload_progress_bar_), "Uploading…");
        gtk_widget_set_visible(upload_progress_bar_, TRUE);
    }
    if (upload_cancel_btn_) gtk_widget_set_sensitive(upload_cancel_btn_, TRUE);

    // Run upload in a background thread so the UI stays responsive.
    // push_media_check --rm stages one FLAC at a time in RAM (/tmp on Arch),
    // uploads it with a hash-verified key, then deletes that track's staging
    // dir immediately -- peak RAM is one track, not the whole playlist.
    auto* self = this;
    std::string query_copy = query;
    bool album_mode = pending_upload_album_;
    std::shared_ptr<std::atomic<bool>> alive = alive_;
    uint64_t job_generation = ++upload_job_generation_;
    auto idle_state = upload_idle_state_;
    std::thread([self, query_copy, album_mode, alive, job_generation,
                 idle_state]() {
        if (!alive || !*alive) return;
        std::vector<std::string> args;
        args.push_back(upload_python());
        args.push_back(push_media_check_script());
        args.push_back("--rm");
        if (album_mode) {
            args.push_back("album");
        }
        args.push_back(query_copy);

        auto on_output = [self, alive, job_generation](const std::string& line) {
            auto* log_payload = new UploadLogPayload{
                alive, self, job_generation, line};
            g_idle_add_full(
                G_PRIORITY_DEFAULT_IDLE,
                [](gpointer data) -> gboolean {
                    auto* p = static_cast<UploadLogPayload*>(data);
                    if (!p->alive || !*p->alive ||
                        p->job_generation != p->page->upload_job_generation_) {
                        return G_SOURCE_REMOVE;
                    }
                    p->page->append_upload_log(p->line);
                    return G_SOURCE_REMOVE;
                },
                log_payload, free_upload_log);
        };

        std::string out, err;
        int exit_code = 0;
        SearchResultsPage::run_upload_command_popen(
            args, out, err, exit_code, on_output);

        // Marshal results into a heap payload (copied by value) so the idle
        // callback never races on shared members or touches a torn-down page.
        auto* payload = new UploadJobPayload{
            alive, self, job_generation, idle_state, UploadJobKind::Download,
            std::move(out), std::move(err), exit_code};
        const guint source_id = g_idle_add_full(
            G_PRIORITY_DEFAULT_IDLE,
            [](gpointer data) -> gboolean {
                auto* p = static_cast<UploadJobPayload*>(data);
                if (p->idle_state) {
                    std::lock_guard<std::mutex> lock(p->idle_state->mutex);
                    p->idle_state->done = true;
                    p->idle_state->id = 0;
                }
                if (!p->alive || !*p->alive ||
                    p->job_generation != p->page->upload_job_generation_) {
                    return G_SOURCE_REMOVE;
                }
                p->page->on_upload_download_finished(p->out, p->err,
                                                     p->exit_code);
                return G_SOURCE_REMOVE;
            },
            payload, free_upload_job);
        // Publish under the same lock as cancellation; if the dialog closed
        // while the source was being created, remove it here instead.
        bool stale = false;
        {
            std::lock_guard<std::mutex> lock(idle_state->mutex);
            if (idle_state->done || !*alive) stale = true;
            else idle_state->id = source_id;
        }
        if (stale) g_source_remove(source_id);
    }).detach();
}

void SearchResultsPage::on_upload_download_finished(const std::string& out,
                                                    const std::string& err,
                                                    int exit_code) {
    (void)out;
    (void)err; // output was streamed to the dialog as it arrived
    append_upload_log("Upload exit code: " + std::to_string(exit_code));

    // push_media_check --rm streams each track: RAM staging, hash-verified
    // upload, immediate cleanup -- nothing saved locally.
    if (exit_code == 0) {
        append_upload_log("Upload complete! File(s) uploaded directly to HF bucket.");
        append_upload_log("Temp staging cleaned up \u2014 nothing saved locally.");
        // Refresh search results to show newly published cloud tracks.
        if (cloud_browse_mode_) {
            load_cloud_library();
        } else {
            // Prefer the active search; if none, use a text query typed into the
            // upload dialog (URLs themselves are not meaningful search terms).
            std::string refresh_query = current_query_;
            if (refresh_query.empty() && !pending_upload_query_.empty() &&
                pending_upload_query_.find("://") == std::string::npos &&
                pending_upload_query_.rfind("www.", 0) != 0) {
                refresh_query = pending_upload_query_;
            }
            if (!refresh_query.empty()) {
                search(refresh_query);
            }
        }
    } else {
        append_upload_log("Upload failed. See log above.");
    }
    // Hide progress and reset cancel affordance (#31).
    if (upload_progress_bar_) {
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(upload_progress_bar_), 0.0);
        gtk_widget_set_visible(upload_progress_bar_, FALSE);
    }
    if (upload_cancel_btn_) gtk_widget_set_sensitive(upload_cancel_btn_, FALSE);
    if (upload_download_btn_) {
        gtk_widget_set_sensitive(upload_download_btn_, TRUE);
    }
}

} // namespace lollypop
