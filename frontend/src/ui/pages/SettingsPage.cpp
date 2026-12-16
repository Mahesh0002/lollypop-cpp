/**
 * Lollypop C++ - Settings Page Implementation
 */

#include "ui/pages/SettingsPage.hpp"
#include "main_window.hpp"
#include "services/IPlayerService.hpp"
#include "ui/theme/ThemeManager.hpp"
#include "ui/theme/design_tokens.hpp"
#include "util/safe_gtk.hpp"

#include <gtk/gtk.h>

#include <cstdio>
#include <string>

namespace lollypop {

namespace {

// Font scale/palette persist in the same theme.ini that holds the accent preset
// (application.cpp); Application restores it at startup.
std::string theme_config_path() {
    return std::string(g_get_user_config_dir()) + "/lollypop-cpp/theme.ini";
}

void save_font_scale(double scale) {
    const std::string path = theme_config_path();
    GKeyFile* key_file = g_key_file_new();
    GError* error = nullptr;
    g_key_file_load_from_file(key_file, path.c_str(), G_KEY_FILE_KEEP_COMMENTS,
                              &error);
    g_clear_error(&error);
    g_key_file_set_double(key_file, "appearance", "font_scale", scale);
    g_key_file_save_to_file(key_file, path.c_str(), nullptr);
    g_key_file_unref(key_file);
}

void save_palette_variant(int variant) {
    const std::string path = theme_config_path();
    GKeyFile* key_file = g_key_file_new();
    GError* error = nullptr;
    g_key_file_load_from_file(key_file, path.c_str(), G_KEY_FILE_KEEP_COMMENTS,
                              &error);
    g_clear_error(&error);
    g_key_file_set_integer(key_file, "appearance", "palette", variant);
    g_key_file_save_to_file(key_file, path.c_str(), nullptr);
    g_key_file_unref(key_file);
}

GtkWidget* section_title(const char* text) {
    GtkWidget* label = gtk_label_new(text);
    gtk_widget_add_css_class(label, "settings-section-title");
    gtk_label_set_xalign(GTK_LABEL(label), 0.0);
    gtk_widget_set_halign(label, GTK_ALIGN_START);
    gtk_widget_set_margin_top(label, 12);
    gtk_widget_set_visible(label, TRUE);
    return label;
}

} // namespace

SettingsPage::SettingsPage(MainWindow* main_window,
                           ILibraryService* library_service)
    : main_window_(main_window), library_service_(library_service) {
    setup_ui();
    if (main_window_) {
        if (auto* backend = main_window_->get_backend()) {
            // Deferred: this callback fires synchronously from inside the
            // dropdown's notify::selected handler when the user picks an
            // item. Rebuilding the model there destroys the item GTK is
            // mid-activation on (use-after-free, observed SIGSEGV).
            backend->add_output_device_changed_callback(
                [this](const std::string&) { schedule_output_rebuild(); });
        }
    }
}

SettingsPage::~SettingsPage() {
    *alive_ = false;
    if (output_model_ != nullptr) {
        g_object_unref(output_model_);
        output_model_ = nullptr;
    }
}

void SettingsPage::setup_ui() {
    root_.reset(gtk_box_new(GTK_ORIENTATION_VERTICAL, 12));
    g_object_ref_sink(root_.get());
    gtk_widget_add_css_class(root_.get(), "settings-page");
    gtk_widget_set_margin_start(root_.get(), 24);
    gtk_widget_set_margin_end(root_.get(), 24);
    gtk_widget_set_margin_top(root_.get(), 16);
    gtk_widget_set_margin_bottom(root_.get(), 24);
    gtk_widget_set_hexpand(root_.get(), TRUE);
    gtk_widget_set_visible(root_.get(), TRUE);

    GtkWidget* title = gtk_label_new("Settings");
    gtk_widget_add_css_class(title, "library-page-title");
    gtk_label_set_xalign(GTK_LABEL(title), 0.0);
    gtk_widget_set_halign(title, GTK_ALIGN_START);
    gtk_widget_set_visible(title, TRUE);
    safe_box_append(GTK_BOX(root_.get()), title);

    // --- Appearance ---
    safe_box_append(GTK_BOX(root_.get()), section_title("Appearance"));

    GtkWidget* font_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_set_visible(font_row, TRUE);

    GtkWidget* font_label = gtk_label_new("Font size");
    gtk_widget_add_css_class(font_label, "settings-row-label");
    gtk_widget_set_visible(font_label, TRUE);
    gtk_box_append(GTK_BOX(font_row), font_label);

    font_scale_ = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0.7, 1.6, 0.05);
    gtk_widget_add_css_class(font_scale_, "settings-font-scale");
    gtk_scale_set_draw_value(GTK_SCALE(font_scale_), FALSE);
    gtk_widget_set_hexpand(font_scale_, TRUE);
    gtk_widget_set_valign(font_scale_, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(font_scale_, TRUE);
    if (ThemeManager* theme =
            main_window_ ? main_window_->get_theme_manager() : nullptr) {
        gtk_range_set_value(GTK_RANGE(font_scale_), theme->get_font_scale());
    } else {
        gtk_range_set_value(GTK_RANGE(font_scale_), 1.0);
    }
    g_signal_connect(font_scale_, "value-changed",
                     G_CALLBACK(on_font_scale_changed), this);
    gtk_box_append(GTK_BOX(font_row), font_scale_);

    font_scale_value_ = gtk_label_new("");
    {
        char text[16];
        std::snprintf(text, sizeof(text), "%.0f%%",
                      gtk_range_get_value(GTK_RANGE(font_scale_)) * 100.0);
        gtk_label_set_text(GTK_LABEL(font_scale_value_), text);
    }
    gtk_widget_add_css_class(font_scale_value_, "settings-row-value");
    gtk_widget_set_visible(font_scale_value_, TRUE);
    gtk_box_append(GTK_BOX(font_row), font_scale_value_);

    safe_box_append(GTK_BOX(root_.get()), font_row);

    // Color palette dropdown
    GtkWidget* palette_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_set_visible(palette_row, TRUE);
    GtkWidget* palette_label = gtk_label_new("Color palette");
    gtk_widget_add_css_class(palette_label, "settings-row-label");
    gtk_widget_set_visible(palette_label, TRUE);
    gtk_box_append(GTK_BOX(palette_row), palette_label);

    GtkStringList* palette_model = gtk_string_list_new(nullptr);
    gtk_string_list_append(palette_model, "Deep Slate (Default)");
    gtk_string_list_append(palette_model, "Silver Slate");
    gtk_string_list_append(palette_model, "Midnight");
    GtkWidget* palette_dropdown = gtk_drop_down_new(G_LIST_MODEL(palette_model), nullptr);
    gtk_widget_add_css_class(palette_dropdown, "settings-output-dropdown");
    gtk_widget_set_hexpand(palette_dropdown, TRUE);
    gtk_widget_set_visible(palette_dropdown, TRUE);
    // set selected from theme
    if (ThemeManager* theme = main_window_ ? main_window_->get_theme_manager() : nullptr) {
        int sel = 0;
        auto pv = theme->palette_variant();
        if (pv == design_tokens::PaletteVariant::kSilverSlate) sel = 1;
        else if (pv == design_tokens::PaletteVariant::kMidnight) sel = 2;
        gtk_drop_down_set_selected(GTK_DROP_DOWN(palette_dropdown), static_cast<guint>(sel));
    } else {
        gtk_drop_down_set_selected(GTK_DROP_DOWN(palette_dropdown), 0);
    }
    g_signal_connect(palette_dropdown, "notify::selected", G_CALLBACK(+[](GtkDropDown* dd, GParamSpec*, gpointer ud) {
        auto* self = static_cast<SettingsPage*>(ud);
        if (!self->main_window_) return;
        ThemeManager* theme = self->main_window_->get_theme_manager();
        if (!theme) return;
        guint sel = gtk_drop_down_get_selected(dd);
        design_tokens::PaletteVariant pv = design_tokens::PaletteVariant::kDefault;
        if (sel == 1) pv = design_tokens::PaletteVariant::kSilverSlate;
        else if (sel == 2) pv = design_tokens::PaletteVariant::kMidnight;
        theme->set_palette_variant(pv);
        save_palette_variant(static_cast<int>(pv));
    }), this);
    gtk_box_append(GTK_BOX(palette_row), palette_dropdown);
    safe_box_append(GTK_BOX(root_.get()), palette_row);

    // --- Audio output ---
    safe_box_append(GTK_BOX(root_.get()), section_title("Audio output"));

    GtkWidget* output_desc = gtk_label_new(
        "Route playback to a specific output sink (for example a "
        "Snapcast null sink for phone streaming). Applies immediately, "
        "even mid-track.");
    gtk_widget_add_css_class(output_desc, "settings-row-desc");
    gtk_label_set_wrap(GTK_LABEL(output_desc), TRUE);
    gtk_label_set_xalign(GTK_LABEL(output_desc), 0.0);
    gtk_widget_set_halign(output_desc, GTK_ALIGN_START);
    gtk_widget_set_visible(output_desc, TRUE);
    safe_box_append(GTK_BOX(root_.get()), output_desc);

    GtkWidget* output_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_set_visible(output_row, TRUE);

    GtkWidget* output_label = gtk_label_new("Output device");
    gtk_widget_add_css_class(output_label, "settings-row-label");
    gtk_widget_set_visible(output_label, TRUE);
    gtk_box_append(GTK_BOX(output_row), output_label);

    output_dropdown_ = gtk_drop_down_new(nullptr, nullptr);
    gtk_widget_add_css_class(output_dropdown_, "settings-output-dropdown");
    gtk_widget_set_hexpand(output_dropdown_, TRUE);
    gtk_widget_set_visible(output_dropdown_, TRUE);
    g_signal_connect(output_dropdown_, "notify::selected",
                     G_CALLBACK(on_output_device_changed), this);
    gtk_box_append(GTK_BOX(output_row), output_dropdown_);

    GtkWidget* output_refresh = gtk_button_new_with_label("Refresh");
    gtk_widget_add_css_class(output_refresh, "settings-action-button");
    gtk_widget_set_tooltip_text(output_refresh, "Re-list output sinks");
    g_signal_connect(output_refresh, "clicked",
                     G_CALLBACK(on_output_refresh_clicked), this);
    gtk_widget_set_visible(output_refresh, TRUE);
    gtk_box_append(GTK_BOX(output_row), output_refresh);

    safe_box_append(GTK_BOX(root_.get()), output_row);
    rebuild_output_devices();

    // --- Library folders ---
    safe_box_append(GTK_BOX(root_.get()), section_title("Library folders"));

    GtkWidget* desc = gtk_label_new(
        "Folders are scanned for music. Adding a folder starts a scan; "
        "removing one keeps already-scanned tracks.");
    gtk_widget_add_css_class(desc, "settings-row-desc");
    gtk_label_set_wrap(GTK_LABEL(desc), TRUE);
    gtk_label_set_xalign(GTK_LABEL(desc), 0.0);
    gtk_widget_set_halign(desc, GTK_ALIGN_START);
    gtk_widget_set_visible(desc, TRUE);
    safe_box_append(GTK_BOX(root_.get()), desc);

    roots_box_.reset(gtk_box_new(GTK_ORIENTATION_VERTICAL, 6));
    g_object_ref_sink(roots_box_.get());
    gtk_widget_set_visible(roots_box_.get(), TRUE);
    safe_box_append(GTK_BOX(root_.get()), roots_box_.get());

    roots_empty_label_.reset(section_title(""));
    gtk_label_set_text(GTK_LABEL(roots_empty_label_.get()), "No library folders yet.");
    gtk_widget_set_visible(roots_empty_label_.get(), FALSE);
    safe_box_append(GTK_BOX(roots_box_.get()), roots_empty_label_.get());

    GtkWidget* buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_visible(buttons, TRUE);

    GtkWidget* add_button = gtk_button_new_with_label("Add folder…");
    gtk_widget_add_css_class(add_button, "settings-action-button");
    gtk_widget_set_tooltip_text(add_button, "Choose a folder and scan it");
    g_signal_connect(add_button, "clicked",
                     G_CALLBACK(on_add_folder_button_clicked), this);
    gtk_box_append(GTK_BOX(buttons), add_button);

    GtkWidget* rescan_button = gtk_button_new_with_label("Rescan all");
    gtk_widget_add_css_class(rescan_button, "settings-action-button");
    gtk_widget_set_tooltip_text(rescan_button, "Rescan every library folder");
    g_signal_connect(rescan_button, "clicked",
                     G_CALLBACK(on_rescan_all_clicked), this);
    gtk_box_append(GTK_BOX(buttons), rescan_button);

    safe_box_append(GTK_BOX(root_.get()), buttons);

    rebuild_roots();
}

void SettingsPage::refresh() {
    rebuild_roots();
    rebuild_output_devices();
}

void SettingsPage::rebuild_output_devices() {
    if (output_dropdown_ == nullptr) return;

    IPlayerService* backend =
        main_window_ ? main_window_->get_backend() : nullptr;

    output_device_names_.clear();
    output_device_names_.push_back("");

    // Persistent model, spliced in place: never swap the dropdown's
    // model (that destroys list items GTK may still be activating).
    if (output_model_ == nullptr) {
        output_model_ = gtk_string_list_new(nullptr);
        gtk_drop_down_set_model(GTK_DROP_DOWN(output_dropdown_),
                                G_LIST_MODEL(output_model_));
    }
    GtkStringList* model = output_model_;
    gtk_string_list_splice(
        model, 0, g_list_model_get_n_items(G_LIST_MODEL(model)), nullptr);
    gtk_string_list_append(model, "System default");

    std::string current;
    if (backend != nullptr) {
        current = backend->get_output_device();
        for (const auto& device : backend->get_output_devices()) {
            if (device.name.empty()) continue;
            output_device_names_.push_back(device.name);
            std::string label = device.description.empty()
                                    ? device.name
                                    : device.description;
            if (device.is_default) label += " (default sink)";
            gtk_string_list_append(model, label.c_str());
        }
    }

    updating_output_ = true;
    guint selected = 0;
    for (size_t i = 0; i < output_device_names_.size(); ++i) {
        if (output_device_names_[i] == current) {
            selected = static_cast<guint>(i);
            break;
        }
    }
    gtk_drop_down_set_selected(GTK_DROP_DOWN(output_dropdown_), selected);
    updating_output_ = false;
}

void SettingsPage::schedule_output_rebuild() {
    if (output_rebuild_scheduled_) return;
    output_rebuild_scheduled_ = true;

    struct Payload {
        std::shared_ptr<bool> alive;
        SettingsPage* self;
    };
    auto* payload = new Payload{alive_, this};
    g_idle_add_full(
        G_PRIORITY_DEFAULT_IDLE,
        [](gpointer data) -> gboolean {
            auto* pending = static_cast<Payload*>(data);
            if (pending->alive && *pending->alive && pending->self != nullptr) {
                pending->self->output_rebuild_scheduled_ = false;
                pending->self->rebuild_output_devices();
            }
            delete pending;
            return G_SOURCE_REMOVE;
        },
        payload, nullptr);
}

void SettingsPage::on_output_device_changed(GtkDropDown* dropdown,
                                            GParamSpec* /*pspec*/,
                                            gpointer user_data) {
    auto* self = static_cast<SettingsPage*>(user_data);
    if (self->updating_output_ || self->main_window_ == nullptr) return;
    const guint index = gtk_drop_down_get_selected(dropdown);
    if (index >= self->output_device_names_.size()) return;
    if (auto* backend = self->main_window_->get_backend()) {
        backend->set_output_device(
            self->output_device_names_[index]);
    }
}

void SettingsPage::on_output_refresh_clicked(GtkButton* /*button*/,
                                             gpointer user_data) {
    auto* self = static_cast<SettingsPage*>(user_data);
    self->rebuild_output_devices();
}

void SettingsPage::rebuild_roots() {
    if (!roots_box_) return;
    // Drop previous rows, keep the empty-state label (first child).
    GtkWidget* child = gtk_widget_get_first_child(roots_box_.get());
    while (child && child != roots_empty_label_.get()) {
        GtkWidget* next = gtk_widget_get_next_sibling(child);
        gtk_box_remove(GTK_BOX(roots_box_.get()), child);
        child = next;
    }

    const std::vector<std::string> roots =
        library_service_ ? library_service_->get_library_roots()
                         : std::vector<std::string>{};
    gtk_widget_set_visible(roots_empty_label_.get(),
                           roots.empty() ? TRUE : FALSE);

    for (const auto& root : roots) {
        GtkWidget* row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        gtk_widget_add_css_class(row, "settings-root-row");
        gtk_widget_set_visible(row, TRUE);

        GtkWidget* path_label = gtk_label_new(root.c_str());
        gtk_widget_add_css_class(path_label, "settings-root-path");
        gtk_label_set_ellipsize(GTK_LABEL(path_label), PANGO_ELLIPSIZE_MIDDLE);
        gtk_label_set_xalign(GTK_LABEL(path_label), 0.0);
        gtk_widget_set_hexpand(path_label, TRUE);
        gtk_widget_set_visible(path_label, TRUE);
        gtk_box_append(GTK_BOX(row), path_label);

        GtkWidget* rescan = gtk_button_new_with_label("Rescan");
        gtk_button_set_has_frame(GTK_BUTTON(rescan), FALSE);
        gtk_widget_set_tooltip_text(rescan, "Rescan this folder");
        g_object_set_data_full(G_OBJECT(rescan), "library-root",
                               g_strdup(root.c_str()), g_free);
        g_signal_connect(rescan, "clicked",
                         G_CALLBACK(on_root_rescan_clicked), this);
        gtk_box_append(GTK_BOX(row), rescan);

        GtkWidget* remove = gtk_button_new_from_icon_name("user-trash-symbolic");
        gtk_button_set_has_frame(GTK_BUTTON(remove), FALSE);
        gtk_widget_set_tooltip_text(remove, "Remove folder");
        gtk_accessible_update_property(GTK_ACCESSIBLE(remove),
                                       GTK_ACCESSIBLE_PROPERTY_LABEL,
                                       "Remove library folder", -1);
        g_object_set_data_full(G_OBJECT(remove), "library-root",
                               g_strdup(root.c_str()), g_free);
        g_signal_connect(remove, "clicked",
                         G_CALLBACK(on_root_remove_clicked), this);
        gtk_box_append(GTK_BOX(row), remove);

        gtk_box_append(GTK_BOX(roots_box_.get()), row);
    }
}

void SettingsPage::on_font_scale_changed(GtkRange* range, gpointer user_data) {
    auto* self = static_cast<SettingsPage*>(user_data);
    if (!self) return;
    const double scale = gtk_range_get_value(range);
    if (ThemeManager* theme =
            self->main_window_ ? self->main_window_->get_theme_manager() : nullptr) {
        theme->set_font_scale(scale);
    }
    save_font_scale(scale);
    if (self->font_scale_value_) {
        char text[16];
        std::snprintf(text, sizeof(text), "%.0f%%", scale * 100.0);
        gtk_label_set_text(GTK_LABEL(self->font_scale_value_), text);
    }
}

void SettingsPage::on_add_folder_button_clicked(GtkButton* /*button*/,
                                                gpointer user_data) {
    static_cast<SettingsPage*>(user_data)->on_add_folder_clicked();
}

void SettingsPage::on_add_folder_clicked() {
    GtkWindow* window = main_window_ ? main_window_->get_window() : nullptr;
    GtkFileDialog* dialog = gtk_file_dialog_new();
    gtk_file_dialog_set_title(dialog, "Add library folder");
    gtk_file_dialog_set_modal(dialog, TRUE);
    gtk_file_dialog_select_folder(dialog, window, nullptr,
                                  on_folder_dialog_done, this);
}

void SettingsPage::finish_add_folder(GFile* file) {
    if (!file || !library_service_) return;
    gchar* path = g_file_get_path(file);
    if (path) {
        library_service_->add_library_root(path);
        g_free(path);
    }
    rebuild_roots();
}

void SettingsPage::on_folder_dialog_done(GObject* source, GAsyncResult* result,
                                         gpointer user_data) {
    auto* self = static_cast<SettingsPage*>(user_data);
    auto* dialog = GTK_FILE_DIALOG(source);
    GError* error = nullptr;
    GFile* file = gtk_file_dialog_select_folder_finish(dialog, result, &error);
    g_clear_error(&error);
    if (self) self->finish_add_folder(file);
    if (file) g_object_unref(file);
    g_object_unref(dialog);
}

void SettingsPage::on_rescan_all_clicked(GtkButton* /*button*/, gpointer user_data) {
    auto* self = static_cast<SettingsPage*>(user_data);
    if (self && self->library_service_) self->library_service_->rescan_library();
}

void SettingsPage::on_root_rescan_clicked(GtkButton* button, gpointer user_data) {
    auto* self = static_cast<SettingsPage*>(user_data);
    const char* path = static_cast<const char*>(
        g_object_get_data(G_OBJECT(button), "library-root"));
    if (!self || !path || !self->library_service_) return;
    // Rescan just this folder by re-adding it (registration is idempotent)
    // which also starts its scan.
    self->library_service_->add_library_root(path);
}

void SettingsPage::on_root_remove_clicked(GtkButton* button, gpointer user_data) {
    auto* self = static_cast<SettingsPage*>(user_data);
    const char* path = static_cast<const char*>(
        g_object_get_data(G_OBJECT(button), "library-root"));
    if (!self || !path || !self->library_service_) return;
    self->library_service_->remove_library_root(path);
    self->rebuild_roots();
}

} // namespace lollypop
