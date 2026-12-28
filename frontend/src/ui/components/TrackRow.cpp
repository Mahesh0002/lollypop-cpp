/**
 * Lollypop C++ - TrackRow Implementation
 * Shared track row: the whole row plays, the trailing star toggles like.
 * Press feedback only; no hover state.
 */

#include "ui/components/TrackRow.hpp"
#include "ui/components/ArtworkView.hpp"
#include "util/accessibility.hpp"
#include "ui/components/EqualizerIndicator.hpp"
#include "ui/components/TrackListMetrics.hpp"
#include "services/IPlayerService.hpp"
#include "main_window.hpp"
#include "ui/animation/SpringAnimation.hpp"

#include <gtk/gtk.h>
#include <gio/gio.h>
#include <algorithm>
#include <chrono>
#include <ctime>
#include <iostream>
#include <vector>
#include <string>

namespace lollypop {

std::unordered_set<TrackRow*> TrackRow::live_rows_;

namespace {
constexpr char kLiveRowKey[] = "lollypop-live-track-row";
}  // namespace

namespace {

std::string format_date_added(gint64 timestamp) {
    if (timestamp <= 0) return std::string();
    const auto now = std::chrono::system_clock::now();
    const gint64 now_seconds =
        std::chrono::duration_cast<std::chrono::seconds>(
            now.time_since_epoch()).count();
    const gint64 elapsed = now_seconds - timestamp;
    if (elapsed >= 0 && elapsed < 7 * 24 * 60 * 60) {
        if (elapsed < 60) return "now";
        if (elapsed < 60 * 60) {
            return std::to_string(elapsed / 60) + "m ago";
        }
        if (elapsed < 24 * 60 * 60) {
            return std::to_string(elapsed / (60 * 60)) + "h ago";
        }
        return std::to_string(elapsed / (24 * 60 * 60)) + "d ago";
    }
    const std::time_t time = static_cast<std::time_t>(timestamp);
    std::tm local_time{};
    if (localtime_r(&time, &local_time) == nullptr) return std::string();
    char buffer[16];
    if (std::strftime(buffer, sizeof(buffer), "%d %b %y", &local_time) == 0) {
        return std::string();
    }
    return std::string(buffer);
}

constexpr int kColumnSpacing = track_list_metrics::kColumnGap;
constexpr const char* kTrackColumnRoleKey = "track-column-role";
constexpr const char* kTrackColumnSquareKey = "track-column-square";
constexpr const char* kTrackRowBoxKey = "track-row-box";
constexpr int kTitleShare = 20;
constexpr int kArtistShare = 30;
constexpr int kAlbumShare = 25;
constexpr int kTotalShare = kTitleShare + kArtistShare + kAlbumShare;

int g_column_width_overrides[8] = {};

int role_width_index(TrackColumnRole role) {
    switch (role) {
        case TrackColumnRole::Title: return 0;
        case TrackColumnRole::Artist: return 1;
        case TrackColumnRole::Album: return 2;
        case TrackColumnRole::Year: return 3;
        case TrackColumnRole::Genre: return 4;
        case TrackColumnRole::DateAdded: return 5;
        case TrackColumnRole::Duration: return 6;
        case TrackColumnRole::PlayCount: return 7;
        case TrackColumnRole::Fixed:
        case TrackColumnRole::Favourite:
            return -1;
    }
    return -1;
}

int role_index(TrackColumnRole role) {
    switch (role) {
        case TrackColumnRole::Title:  return 0;
        case TrackColumnRole::Artist: return 1;
        case TrackColumnRole::Album:  return 2;
        case TrackColumnRole::Fixed:
        case TrackColumnRole::Year:
        case TrackColumnRole::Genre:
        case TrackColumnRole::DateAdded:
        case TrackColumnRole::Duration:
        case TrackColumnRole::PlayCount:
        case TrackColumnRole::Favourite:
            break;
    }
    return -1;
}

TrackColumnRole column_role(GtkWidget* widget) {
    return static_cast<TrackColumnRole>(
        GPOINTER_TO_INT(g_object_get_data(G_OBJECT(widget),
                                          kTrackColumnRoleKey)));
}

GtkSizeRequestMode track_columns_request_mode(GtkWidget*) {
    return GTK_SIZE_REQUEST_HEIGHT_FOR_WIDTH;
}

void track_columns_measure(GtkWidget* widget, GtkOrientation orientation,
                           int for_size, int* minimum, int* natural,
                           int* minimum_baseline, int* natural_baseline) {
    int min_size = 0;
    int nat_size = 0;
    int min_baseline = -1;
    int nat_baseline = -1;
    int visible_children = 0;

    // Track rows have a fixed height. Measuring children vertically would ask
    // the like button for 22px while its CSS/theme minimum is larger, which
    // emits Gtk-WARNING spam. Since the custom allocate() assigns child heights
    // directly, a fixed report here is both accurate and warning-free.
    if (orientation == GTK_ORIENTATION_VERTICAL &&
        g_object_get_data(G_OBJECT(widget), kTrackRowBoxKey)) {
        if (minimum) *minimum = track_list_metrics::kRowHeight;
        if (natural) *natural = track_list_metrics::kRowHeight;
        if (minimum_baseline) *minimum_baseline = -1;
        if (natural_baseline) *natural_baseline = -1;
        return;
    }

    for (GtkWidget* child = gtk_widget_get_first_child(widget); child;
         child = gtk_widget_get_next_sibling(child)) {
        if (!gtk_widget_get_visible(child)) continue;
        ++visible_children;

        int child_min = 0;
        int child_nat = 0;
        int child_min_baseline = -1;
        int child_nat_baseline = -1;
        if (g_object_get_data(G_OBJECT(child), kTrackColumnSquareKey)) {
            // GtkPicture reports the texture's natural size for large
            // for_size values; pin the thumbnail to its configured square.
            child_min = child_nat = track_list_metrics::kArtworkSize;
        } else {
            // Row children are laid out at a fixed height; measuring width
            // against that height makes GTK warn that the button needs at
            // least its CSS minimum height. Width is independent of the row
            // height here, so measure without a height constraint.
            const int measure_for = orientation == GTK_ORIENTATION_HORIZONTAL
                                        ? -1 : for_size;
            gtk_widget_measure(child, orientation, measure_for,
                               &child_min, &child_nat,
                               &child_min_baseline, &child_nat_baseline);
        }

        if (orientation == GTK_ORIENTATION_HORIZONTAL) {
            min_size += child_min;
            nat_size += child_nat;
        } else {
            min_size = std::max(min_size, child_min);
            nat_size = std::max(nat_size, child_nat);
        }
        min_baseline = std::max(min_baseline, child_min_baseline);
        nat_baseline = std::max(nat_baseline, child_nat_baseline);
    }

    if (orientation == GTK_ORIENTATION_HORIZONTAL && visible_children > 1) {
        const int gaps = (visible_children - 1) * kColumnSpacing;
        min_size += gaps;
        nat_size += gaps;
    }

    if (minimum) *minimum = min_size;
    if (natural) *natural = nat_size;
    if (minimum_baseline) {
        *minimum_baseline = orientation == GTK_ORIENTATION_HORIZONTAL
                                ? -1 : min_baseline;
    }
    if (natural_baseline) {
        *natural_baseline = orientation == GTK_ORIENTATION_HORIZONTAL
                                ? -1 : nat_baseline;
    }
}

void track_columns_allocate(GtkWidget* widget, int width, int height,
                            int baseline) {
    std::vector<GtkWidget*> children;
    for (GtkWidget* child = gtk_widget_get_first_child(widget); child;
         child = gtk_widget_get_next_sibling(child)) {
        if (gtk_widget_get_visible(child)) children.push_back(child);
    }
    if (children.empty()) return;

    const int gaps = static_cast<int>(children.size() - 1) * kColumnSpacing;
    std::vector<int> widths(children.size(), 0);
    int fixed_total = 0;
    int flex_minimum[3] = {0, 0, 0};

    for (size_t i = 0; i < children.size(); ++i) {
        int child_min = 0;
        int child_nat = 0;
        gtk_widget_measure(children[i], GTK_ORIENTATION_HORIZONTAL, -1,
                           &child_min, &child_nat, nullptr, nullptr);
        const int idx = role_index(column_role(children[i]));
        if (idx < 0) {
            // Fixed columns use their configured metric width, never the
            // child's natural text width. A header label such as "Duration"
            // is wider than the 58px value column; letting it win would widen
            // only the header and shift every flexible column out of line
            // with the rows below.
            const int override_width =
                track_column_width_override(column_role(children[i]));
            switch (column_role(children[i])) {
                case TrackColumnRole::Year:
                    widths[i] = override_width > 0
                        ? override_width : track_list_metrics::kYearWidth;
                    break;
                case TrackColumnRole::Genre:
                    widths[i] = override_width > 0
                        ? override_width : track_list_metrics::kGenreWidth;
                    break;
                case TrackColumnRole::DateAdded:
                    widths[i] = override_width > 0
                        ? override_width : track_list_metrics::kDateAddedWidth;
                    break;
                case TrackColumnRole::Duration:
                    widths[i] = override_width > 0
                        ? override_width : track_list_metrics::kDurationWidth;
                    break;
                case TrackColumnRole::PlayCount:
                    widths[i] = override_width > 0
                        ? override_width : track_list_metrics::kPlayCountWidth;
                    break;
                case TrackColumnRole::Favourite:
                    widths[i] = track_list_metrics::kLikeColumnWidth;
                    break;
                case TrackColumnRole::Fixed:
                case TrackColumnRole::Title:
                case TrackColumnRole::Artist:
                case TrackColumnRole::Album:
                    widths[i] = child_min > 0 ? child_min : child_nat;
                    break;
            }
            fixed_total += widths[i];
        } else {
            flex_minimum[idx] = child_min;
        }
    }

    int available = width - fixed_total - gaps;
    int shares[3] = {0, 0, 0};
    const bool has_flex[3] = {
        std::any_of(children.begin(), children.end(), [](GtkWidget* child) {
            return column_role(child) == TrackColumnRole::Title;
        }),
        std::any_of(children.begin(), children.end(), [](GtkWidget* child) {
            return column_role(child) == TrackColumnRole::Artist;
        }),
        std::any_of(children.begin(), children.end(), [](GtkWidget* child) {
            return column_role(child) == TrackColumnRole::Album;
        })};
    // Base proportional shares; custom-width columns (dragged on the Songs
    // page) keep their width and the rest split what remains.
    int base_shares[3] = {kTitleShare, kArtistShare, kAlbumShare};
    if (!has_flex[2] && has_flex[1]) {
        base_shares[0] = 40;
        base_shares[1] = 60;
    } else if (!has_flex[1] && !has_flex[2]) {
        base_shares[0] = 100;
    }
    const TrackColumnRole flex_roles[3] = {TrackColumnRole::Title,
                                           TrackColumnRole::Artist,
                                           TrackColumnRole::Album};
    int custom[3] = {0, 0, 0};
    int custom_total = 0;
    for (int i = 0; i < 3; ++i) {
        if (has_flex[i]) {
            custom[i] = track_column_width_override(flex_roles[i]);
            custom_total += custom[i];
        }
    }
    const int remaining = available - custom_total;
    int auto_share_total = 0;
    for (int i = 0; i < 3; ++i) {
        if (has_flex[i] && custom[i] <= 0) auto_share_total += base_shares[i];
    }
    int auto_assigned = 0;
    int last_auto = -1;
    for (int i = 0; i < 3; ++i) {
        if (!has_flex[i]) continue;
        if (custom[i] > 0) {
            shares[i] = custom[i];
        } else {
            shares[i] = (remaining > 0 && auto_share_total > 0)
                ? remaining * base_shares[i] / auto_share_total : 0;
            auto_assigned += shares[i];
            last_auto = i;
        }
    }
    if (last_auto >= 0 && remaining > 0) {
        shares[last_auto] += remaining - auto_assigned;
    }
    for (int i = 0; i < 3; ++i) {
        if (custom[i] <= 0) {
            shares[i] = std::max(shares[i], flex_minimum[i]);
        }
    }

    int flex_total = shares[0] + shares[1] + shares[2];
    while (available >= 0 && flex_total > available) {
        int largest = -1;
        int largest_excess = 0;
        for (int i = 0; i < 3; ++i) {
            const int excess = shares[i] - flex_minimum[i];
            if (custom[i] > 0) continue;
            if (excess > largest_excess) {
                largest_excess = excess;
                largest = i;
            }
        }
        if (largest < 0) break;
        const int reduction = std::min(largest_excess, flex_total - available);
        shares[largest] -= reduction;
        flex_total -= reduction;
    }
    // Guarantee fit: never let flexible minimums push fixed columns (e.g.
    // Favourite) past the right edge. Shrink flex columns toward a floor.
    while (available >= 0 && flex_total > available) {
        int largest = -1;
        int largest_width = 40;
        for (int i = 0; i < 3; ++i) {
            if (has_flex[i] && shares[i] > largest_width) {
                largest_width = shares[i];
                largest = i;
            }
        }
        if (largest < 0) break;
        const int reduction =
            std::min(shares[largest] - 40, flex_total - available);
        shares[largest] -= reduction;
        flex_total -= reduction;
    }

    int x = 0;
    for (size_t i = 0; i < children.size(); ++i) {
        const int idx = role_index(column_role(children[i]));
        if (idx >= 0) widths[i] = shares[idx];
        const int child_width = std::max(0, widths[i]);

        // Artwork is a fixed square: give it its natural size and center it
        // vertically instead of stretching it over the full row height.
        const bool square = GPOINTER_TO_INT(
            g_object_get_data(G_OBJECT(children[i]), kTrackColumnSquareKey)) != 0;
        const int child_height = square ? std::min(height, child_width) : height;
        const int y = square ? (height - child_height) / 2 : 0;
        graphene_point_t position = {static_cast<float>(x),
                                     static_cast<float>(y)};
        gtk_widget_allocate(children[i], child_width, child_height,
                            square ? -1 : baseline,
                            gsk_transform_translate(nullptr, &position));
        x += child_width + kColumnSpacing;
    }
    (void)widget;
}

}  // namespace

void set_track_column_role(GtkWidget* widget, TrackColumnRole role) {
    if (!widget) return;
    g_object_set_data(G_OBJECT(widget), kTrackColumnRoleKey,
                      GINT_TO_POINTER(static_cast<int>(role)));
}

GtkLayoutManager* create_track_columns_layout() {
    return gtk_custom_layout_new(track_columns_request_mode,
                                 track_columns_measure,
                                 track_columns_allocate);
}

void set_track_column_width_override(TrackColumnRole role, int width) {
    const int idx = role_width_index(role);
    if (idx >= 0) g_column_width_overrides[idx] = std::max(0, width);
}

int track_column_width_override(TrackColumnRole role) {
    const int idx = role_width_index(role);
    return idx >= 0 ? g_column_width_overrides[idx] : 0;
}

TrackRow::TrackRow(MainWindow* main_window, TrackRowOptions options)
    : main_window_(main_window),
      track_{},
      options_(std::move(options)),
      display_track_number_(0) {
    liked_ = false;
    setup_ui();
    create_context_menu();
    live_rows_.insert(this);
    // If a container destroys the widget before this row is deleted, the
    // destroy notify removes the row from the registry.
    g_object_set_data_full(G_OBJECT(widget_.get()), kLiveRowKey, this,
                           &TrackRow::on_widget_destroyed);
}

TrackRow::TrackRow(MainWindow* main_window, const Track& track, int track_number,
                   TrackRowOptions options)
    : TrackRow(main_window, std::move(options)) {
    bind_track(track, track_number);

    // Seed from the authoritative backend so rows created after playback
    // started still show the equalizer immediately.
    if (main_window_) {
        if (auto* backend = main_window_->get_backend()) {
            set_playing(backend->is_playing() &&
                        backend->get_current_track().id == track_.id);
        }
    }
}

TrackRow::~TrackRow() {
    if (widget_) {
        g_object_set_data(G_OBJECT(widget_.get()), kLiveRowKey, nullptr);
    }
    live_rows_.erase(this);
}

void TrackRow::bind_track(const Track& track, int track_number) {
    track_ = track;
    artwork_sha256_ = track.artwork_sha256;
    display_track_number_ = track.track_number > 0 ? track.track_number : track_number;
    liked_ = track_.liked;

    // Track number
    if (number_label_) {
        gtk_label_set_text(GTK_LABEL(number_label_.get()),
                           std::to_string(display_track_number_).c_str());
    }

    // Artwork
    if (artwork_view_) {
        artwork_view_->set_artwork_path(track_.artwork_path);
    }

    // Source badge for remote tracks. Only rows with an artwork slot can
    // overlay the badge; numbered rows (show_track_number) have no artwork.
    bool is_remote = (track_.id.rfind("remote:", 0) == 0);
    if (is_remote && !source_badge_ && artwork_view_) {
        source_badge_.reset(gtk_label_new("☁"));
        g_object_ref_sink(source_badge_.get());
        gtk_widget_add_css_class(source_badge_.get(),
                                 "track-row-source-badge");
        gtk_widget_set_valign(source_badge_.get(), GTK_ALIGN_END);
        gtk_widget_set_halign(source_badge_.get(), GTK_ALIGN_END);
        gtk_widget_set_margin_end(source_badge_.get(), 4);
        gtk_widget_set_margin_bottom(source_badge_.get(), 4);
        if (auto* stack = gtk_widget_get_parent(artwork_view_->get_widget())) {
            gtk_overlay_add_overlay(GTK_OVERLAY(stack),
                                    source_badge_.get());
            gtk_overlay_set_measure_overlay(GTK_OVERLAY(stack),
                                            source_badge_.get(), FALSE);
        }
    }
    if (source_badge_) {
        gtk_widget_set_visible(source_badge_.get(), is_remote ? TRUE : FALSE);
    }

    // Title
    if (title_label_) {
        gtk_label_set_text(GTK_LABEL(title_label_.get()), track_.title.c_str());
    }

    // Artist
    if (artist_label_) {
        gtk_label_set_text(GTK_LABEL(artist_label_.get()), track_.artist.c_str());
    }

    // Album
    if (album_label_) {
        gtk_label_set_text(GTK_LABEL(album_label_.get()), track_.album.c_str());
    }

    // Year
    if (year_label_) {
        int year = track_.year;
        if (year > 9999) year /= 10000;
        const std::string year_text = year > 0 ? std::to_string(year) : std::string();
        gtk_label_set_text(GTK_LABEL(year_label_.get()), year_text.c_str());
    }

    // Genre
    if (genre_label_) {
        gtk_label_set_text(GTK_LABEL(genre_label_.get()), track_.genre.c_str());
    }

    // Date added
    if (date_added_label_) {
        const std::string date_added_text = format_date_added(track_.date_added);
        gtk_label_set_text(GTK_LABEL(date_added_label_.get()), date_added_text.c_str());
    }

    // Duration
    if (duration_label_) {
        int dur_min = track_.duration / 60;
        int dur_sec = track_.duration % 60;
        char dur_str[16];
        snprintf(dur_str, sizeof(dur_str), "%d:%02d", dur_min, dur_sec);
        gtk_label_set_text(GTK_LABEL(duration_label_.get()), dur_str);
    }

    // Play count
    if (play_count_label_) {
        const std::string plays_text = std::to_string(track_.play_count);
        gtk_label_set_text(GTK_LABEL(play_count_label_.get()), plays_text.c_str());
    }

    // Like button
    if (like_button_) {
        const std::string like_label =
            std::string(liked_ ? "Unlike " : "Like ") + track_.title;
        gtk_widget_set_tooltip_text(like_button_.get(), like_label.c_str());
        accessibility::set_label(like_button_.get(), like_label.c_str());
        GtkWidget* child = gtk_button_get_child(GTK_BUTTON(like_button_.get()));
        if (GTK_IS_IMAGE(child)) {
            gtk_image_set_from_icon_name(GTK_IMAGE(child),
                                         liked_ ? "starred-symbolic" : "non-starred-symbolic");
        }
        if (liked_) {
            gtk_widget_add_css_class(like_button_.get(), "liked");
        } else {
            gtk_widget_remove_css_class(like_button_.get(), "liked");
        }
    }

    // Accessibility label
    const std::string track_label =
        track_.title + " by " +
        (track_.artist.empty() ? "Unknown Artist" : track_.artist);
    accessibility::set_label(widget_.get(), track_label.c_str());

    // Seed playing state
    if (main_window_) {
        if (auto* backend = main_window_->get_backend()) {
            set_playing(backend->is_playing() &&
                        backend->get_current_track().id == track_.id);
        }
    }
}

void TrackRow::refresh_artwork(const std::string& sha, const std::string& path) {
    // Only refresh this row if the broadcast artwork belongs to it and we have
    // a real path to show.
    if (sha.empty() || path.empty() || sha != artwork_sha256_) return;
    if (artwork_view_) artwork_view_->set_artwork_path(path);
}

void TrackRow::unbind_track() {
    track_ = Track{};
    display_track_number_ = 0;
    liked_ = false;
    artwork_sha256_.clear();

    if (number_label_) {
        gtk_label_set_text(GTK_LABEL(number_label_.get()), "");
    }
    if (artwork_view_) {
        artwork_view_->set_artwork_path("");
    }
    if (source_badge_) {
        gtk_widget_set_visible(source_badge_.get(), FALSE);
    }
    if (title_label_) {
        gtk_label_set_text(GTK_LABEL(title_label_.get()), "");
    }
    if (artist_label_) {
        gtk_label_set_text(GTK_LABEL(artist_label_.get()), "");
    }
    if (album_label_) {
        gtk_label_set_text(GTK_LABEL(album_label_.get()), "");
    }
    if (year_label_) {
        gtk_label_set_text(GTK_LABEL(year_label_.get()), "");
    }
    if (genre_label_) {
        gtk_label_set_text(GTK_LABEL(genre_label_.get()), "");
    }
    if (date_added_label_) {
        gtk_label_set_text(GTK_LABEL(date_added_label_.get()), "");
    }
    if (duration_label_) {
        gtk_label_set_text(GTK_LABEL(duration_label_.get()), "");
    }
    if (play_count_label_) {
        gtk_label_set_text(GTK_LABEL(play_count_label_.get()), "");
    }
    if (like_button_) {
        gtk_widget_set_tooltip_text(like_button_.get(), "");
        GtkWidget* child = gtk_button_get_child(GTK_BUTTON(like_button_.get()));
        if (GTK_IS_IMAGE(child)) {
            gtk_image_set_from_icon_name(GTK_IMAGE(child), "non-starred-symbolic");
        }
        gtk_widget_remove_css_class(like_button_.get(), "liked");
    }
    accessibility::set_label(widget_.get(), "");
}

void TrackRow::on_widget_destroyed(gpointer data) {
    live_rows_.erase(static_cast<TrackRow*>(data));
}

void TrackRow::setup_ui() {
    widget_.reset(gtk_list_box_row_new());
    g_object_ref_sink(widget_.get());
    gtk_widget_add_css_class(widget_.get(), "track-row");
    gtk_widget_set_hexpand(widget_.get(), TRUE);
    gtk_widget_set_size_request(widget_.get(), -1,
                                track_list_metrics::kRowHeight);
    gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(widget_.get()), TRUE);
    gtk_widget_set_cursor_from_name(widget_.get(), "pointer");
    gtk_widget_set_visible(widget_.get(), TRUE);

    GtkWidget* box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL,
                                 track_list_metrics::kColumnGap);
    gtk_widget_set_layout_manager(box, create_track_columns_layout());
    g_object_set_data(G_OBJECT(box), kTrackRowBoxKey, GINT_TO_POINTER(1));
    gtk_widget_set_margin_start(box, track_list_metrics::kSideMargin);
    gtk_widget_set_margin_end(box, track_list_metrics::kSideMargin);
    gtk_widget_set_margin_top(box, 0);
    gtk_widget_set_margin_bottom(box, 0);
    gtk_widget_set_visible(box, TRUE);

    if (options_.show_track_number) {
        number_label_.reset(gtk_label_new(""));
        g_object_ref_sink(number_label_.get());
        gtk_widget_add_css_class(number_label_.get(), "track-row-number");
        gtk_label_set_xalign(GTK_LABEL(number_label_.get()), 0.5);
        gtk_widget_set_size_request(number_label_.get(),
                                    track_list_metrics::kNumberWidth, -1);
        gtk_widget_set_valign(number_label_.get(), GTK_ALIGN_CENTER);
        gtk_widget_set_visible(number_label_.get(), TRUE);
        gtk_box_append(GTK_BOX(box), number_label_.get());
    } else {
        artwork_view_ = std::make_unique<ArtworkView>();
        artwork_view_->set_preferred_size(track_list_metrics::kArtworkSize,
                                          track_list_metrics::kArtworkSize);
        artwork_view_->set_corner_radius(
            track_list_metrics::kArtworkCornerRadius);
        gtk_widget_add_css_class(artwork_view_->get_widget(), "track-row-artwork");
        artwork_view_->set_artwork_path("");
        gtk_widget_set_visible(artwork_view_->get_widget(), TRUE);

        GtkWidget* artwork_stack = gtk_overlay_new();
        gtk_widget_set_size_request(artwork_stack,
                                    track_list_metrics::kArtworkSize,
                                    track_list_metrics::kArtworkSize);
        g_object_set_data(G_OBJECT(artwork_stack), kTrackColumnSquareKey,
                          GINT_TO_POINTER(1));
        gtk_widget_set_visible(artwork_stack, TRUE);
        gtk_overlay_set_child(GTK_OVERLAY(artwork_stack),
                              artwork_view_->get_widget());

        equalizer_ = std::make_unique<EqualizerIndicator>();
        gtk_overlay_add_overlay(GTK_OVERLAY(artwork_stack),
                                equalizer_->get_widget());
        gtk_overlay_set_measure_overlay(GTK_OVERLAY(artwork_stack),
                                        equalizer_->get_widget(), FALSE);

        gtk_box_append(GTK_BOX(box), artwork_stack);
    }

    // Title/artist. Most rows use two columns; right-panel queue rows stack
    // them as one flexible column so the artwork can lead the row.
    GtkWidget* text_parent = box;
    if (options_.stack_title_artist) {
        text_parent = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
        gtk_widget_add_css_class(text_parent, "track-row-stacked-text");
        gtk_widget_set_halign(text_parent, GTK_ALIGN_FILL);
        gtk_widget_set_valign(text_parent, GTK_ALIGN_CENTER);
        gtk_widget_set_visible(text_parent, TRUE);
        set_track_column_role(text_parent, TrackColumnRole::Title);
        gtk_box_append(GTK_BOX(box), text_parent);
    }

    // Title
    title_label_.reset(gtk_label_new(""));
    g_object_ref_sink(title_label_.get());
    gtk_widget_add_css_class(title_label_.get(), "track-row-title");
    gtk_label_set_xalign(GTK_LABEL(title_label_.get()), 0.0);
    gtk_label_set_ellipsize(GTK_LABEL(title_label_.get()),
                            PANGO_ELLIPSIZE_END);
    gtk_widget_set_hexpand(title_label_.get(), options_.stack_title_artist);
    gtk_widget_set_valign(title_label_.get(), GTK_ALIGN_CENTER);
    if (!options_.stack_title_artist) {
        set_track_column_role(title_label_.get(), TrackColumnRole::Title);
    }
    gtk_widget_set_visible(title_label_.get(), TRUE);
    gtk_box_append(GTK_BOX(text_parent), title_label_.get());

    // Artist
    artist_label_.reset(gtk_label_new(""));
    g_object_ref_sink(artist_label_.get());
    gtk_widget_add_css_class(artist_label_.get(), "track-row-artist");
    gtk_label_set_xalign(GTK_LABEL(artist_label_.get()), 0.0);
    gtk_label_set_ellipsize(GTK_LABEL(artist_label_.get()),
                            PANGO_ELLIPSIZE_END);
    gtk_widget_set_hexpand(artist_label_.get(), options_.stack_title_artist);
    gtk_widget_set_valign(artist_label_.get(), GTK_ALIGN_CENTER);
    if (!options_.stack_title_artist) {
        set_track_column_role(artist_label_.get(), TrackColumnRole::Artist);
    }
    gtk_widget_set_visible(artist_label_.get(), TRUE);
    gtk_box_append(GTK_BOX(text_parent), artist_label_.get());

    if (options_.show_album) {
        // Album
        album_label_.reset(gtk_label_new(""));
        g_object_ref_sink(album_label_.get());
        gtk_widget_add_css_class(album_label_.get(), "track-row-album");
        gtk_label_set_xalign(GTK_LABEL(album_label_.get()), 0.0);
        gtk_label_set_ellipsize(GTK_LABEL(album_label_.get()),
                                PANGO_ELLIPSIZE_END);
        gtk_widget_set_hexpand(album_label_.get(), FALSE);
        gtk_widget_set_valign(album_label_.get(), GTK_ALIGN_CENTER);
        set_track_column_role(album_label_.get(), TrackColumnRole::Album);
        gtk_widget_set_visible(album_label_.get(), TRUE);
        gtk_box_append(GTK_BOX(box), album_label_.get());
    }

    if (options_.show_year) {
        year_label_.reset(gtk_label_new(""));
        g_object_ref_sink(year_label_.get());
        gtk_widget_add_css_class(year_label_.get(), "track-row-year");
        gtk_label_set_xalign(GTK_LABEL(year_label_.get()), 0.0);
        gtk_widget_set_size_request(year_label_.get(),
                                    track_list_metrics::kYearWidth, -1);
        gtk_widget_set_valign(year_label_.get(), GTK_ALIGN_CENTER);
        set_track_column_role(year_label_.get(), TrackColumnRole::Year);
        gtk_widget_set_visible(year_label_.get(), TRUE);
        gtk_box_append(GTK_BOX(box), year_label_.get());
    }

    if (options_.show_genre) {
        genre_label_.reset(gtk_label_new(""));
        g_object_ref_sink(genre_label_.get());
        gtk_widget_add_css_class(genre_label_.get(), "track-row-genre");
        gtk_label_set_xalign(GTK_LABEL(genre_label_.get()), 0.0);
        gtk_label_set_ellipsize(GTK_LABEL(genre_label_.get()),
                                PANGO_ELLIPSIZE_END);
        gtk_widget_set_size_request(genre_label_.get(),
                                    track_list_metrics::kGenreWidth, -1);
        gtk_widget_set_valign(genre_label_.get(), GTK_ALIGN_CENTER);
        set_track_column_role(genre_label_.get(), TrackColumnRole::Genre);
        gtk_widget_set_visible(genre_label_.get(), TRUE);
        gtk_box_append(GTK_BOX(box), genre_label_.get());
    }

    if (options_.show_date_added) {
        date_added_label_.reset(gtk_label_new(""));
        g_object_ref_sink(date_added_label_.get());
        gtk_widget_add_css_class(date_added_label_.get(),
                                 "track-row-date-added");
        gtk_label_set_xalign(GTK_LABEL(date_added_label_.get()), 0.0);
        gtk_widget_set_size_request(date_added_label_.get(),
                                    track_list_metrics::kDateAddedWidth, -1);
        gtk_widget_set_valign(date_added_label_.get(), GTK_ALIGN_CENTER);
        set_track_column_role(date_added_label_.get(),
                              TrackColumnRole::DateAdded);
        gtk_widget_set_visible(date_added_label_.get(), TRUE);
        gtk_box_append(GTK_BOX(box), date_added_label_.get());
    }

    // Duration
    if (options_.show_duration) {
        duration_label_.reset(gtk_label_new(""));
        g_object_ref_sink(duration_label_.get());
        gtk_widget_add_css_class(duration_label_.get(), "track-row-duration");
        gtk_label_set_xalign(GTK_LABEL(duration_label_.get()), 1.0);
        gtk_widget_set_size_request(duration_label_.get(),
                                    track_list_metrics::kDurationWidth, -1);
        gtk_widget_set_valign(duration_label_.get(), GTK_ALIGN_CENTER);
        set_track_column_role(duration_label_.get(), TrackColumnRole::Duration);
        gtk_widget_set_visible(duration_label_.get(), TRUE);
        gtk_box_append(GTK_BOX(box), duration_label_.get());
    }

    // Play count
    if (options_.show_play_count) {
        play_count_label_.reset(gtk_label_new(""));
        g_object_ref_sink(play_count_label_.get());
        gtk_widget_add_css_class(play_count_label_.get(),
                                 "track-row-play-count");
        gtk_label_set_xalign(GTK_LABEL(play_count_label_.get()), 1.0);
        gtk_widget_set_size_request(play_count_label_.get(),
                                    track_list_metrics::kPlayCountWidth, -1);
        gtk_widget_set_valign(play_count_label_.get(), GTK_ALIGN_CENTER);
        gtk_widget_set_tooltip_text(play_count_label_.get(), "Play count");
        set_track_column_role(play_count_label_.get(), TrackColumnRole::PlayCount);
        gtk_widget_set_visible(play_count_label_.get(), TRUE);
        gtk_box_append(GTK_BOX(box), play_count_label_.get());
    }

    // Like button
    if (options_.show_favourite) {
        like_button_.reset(gtk_button_new());
        g_object_ref_sink(like_button_.get());
        gtk_button_set_has_frame(GTK_BUTTON(like_button_.get()), FALSE);
        gtk_widget_set_size_request(like_button_.get(),
                                    track_list_metrics::kLikeButtonSize,
                                    track_list_metrics::kLikeButtonSize);
        gtk_widget_add_css_class(like_button_.get(), "track-row-like-button");
        GtkWidget* like_icon = gtk_image_new_from_icon_name(
            "non-starred-symbolic");
        gtk_image_set_pixel_size(GTK_IMAGE(like_icon),
                                 track_list_metrics::kLikeIconSize);
        gtk_button_set_child(GTK_BUTTON(like_button_.get()), like_icon);
        gtk_widget_set_halign(like_button_.get(), GTK_ALIGN_END);
        // Consistent spacing on all four sides.
        gtk_widget_set_margin_start(like_button_.get(),
                                    track_list_metrics::kLikeMargin);
        gtk_widget_set_margin_end(like_button_.get(),
                                  track_list_metrics::kLikeMargin);
        gtk_widget_set_margin_top(like_button_.get(), 0);
        gtk_widget_set_margin_bottom(like_button_.get(), 0);
        g_signal_connect(like_button_.get(), "clicked",
                         G_CALLBACK(on_like_clicked), this);
        // Remember star presses so the row's activate signal doesn't also play.
        auto* like_gesture = gtk_gesture_click_new();
        gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(like_gesture),
                                      GDK_BUTTON_PRIMARY);
        g_signal_connect(like_gesture, "pressed",
                         G_CALLBACK(on_like_pressed), this);
        gtk_widget_add_controller(like_button_.get(),
                                  GTK_EVENT_CONTROLLER(like_gesture));
        set_track_column_role(like_button_.get(), TrackColumnRole::Favourite);
        gtk_widget_set_visible(like_button_.get(), TRUE);
        gtk_box_append(GTK_BOX(box), like_button_.get());
    }

    gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(widget_.get()), box);

    g_signal_connect(widget_.get(), "activate",
                     G_CALLBACK(on_row_activated), this);

    // Press gesture for click feedback
    auto* click_gesture = gtk_gesture_click_new();
    // Primary only: claiming secondary presses here would deny them to the
    // right-click gesture and suppress the context menu.
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click_gesture),
                                  GDK_BUTTON_PRIMARY);
    g_signal_connect(click_gesture, "pressed", G_CALLBACK(on_pressed), this);
    g_signal_connect(click_gesture, "released", G_CALLBACK(on_released), this);
    gtk_widget_add_controller(widget_.get(), GTK_EVENT_CONTROLLER(click_gesture));
}


void TrackRow::update_playing_state(const std::string& track_id, bool playing) {
    for (TrackRow* row : live_rows_) {
        if (row) row->set_playing(playing && row->track_.id == track_id);
    }
}

void TrackRow::update_liked_state(const std::string& track_id, bool liked) {
    for (TrackRow* row : live_rows_) {
        if (row && row->track_.id == track_id) row->set_liked(liked);
    }
}

void TrackRow::set_playing(bool playing) {
    playing_ = playing;
    if (equalizer_) equalizer_->set_playing(playing);
    if (playing) {
        gtk_widget_add_css_class(widget_.get(), "playing");
    } else {
        gtk_widget_remove_css_class(widget_.get(), "playing");
    }
}

void TrackRow::set_liked(bool liked) {
    liked_ = liked;
    if (!like_button_) return;
    if (liked_) {
        gtk_widget_add_css_class(like_button_.get(), "liked");
    } else {
        gtk_widget_remove_css_class(like_button_.get(), "liked");
    }
    const std::string like_label =
        std::string(liked_ ? "Unlike " : "Like ") + track_.title;
    gtk_widget_set_tooltip_text(like_button_.get(), like_label.c_str());
    accessibility::set_label(like_button_.get(), like_label.c_str());
    GtkWidget* child = gtk_button_get_child(GTK_BUTTON(like_button_.get()));
    if (GTK_IS_IMAGE(child)) {
        gtk_image_set_from_icon_name(GTK_IMAGE(child),
                                     liked_ ? "starred-symbolic" : "non-starred-symbolic");
    } else {
        GtkWidget* new_icon = gtk_image_new_from_icon_name(
            liked_ ? "starred-symbolic" : "non-starred-symbolic");
        gtk_image_set_pixel_size(GTK_IMAGE(new_icon),
                                  track_list_metrics::kLikeIconSize);
        gtk_button_set_child(GTK_BUTTON(like_button_.get()), new_icon);
    }
}

void TrackRow::on_like_clicked(GtkButton* button, gpointer user_data) {
    (void)button;
    TrackRow* self = static_cast<TrackRow*>(user_data);
    if (!self) return;
    const bool liked = !self->liked_;
    update_liked_state(self->track_.id, liked);
    if (self->like_cb_) self->like_cb_(self->track_, liked);
}

void TrackRow::on_like_pressed(GtkGestureClick* gesture, int n_press,
                               double x, double y, gpointer user_data) {
    (void)gesture; (void)n_press; (void)x; (void)y;
    TrackRow* self = static_cast<TrackRow*>(user_data);
    if (self) self->last_like_press_time_ = g_get_monotonic_time();
}

void TrackRow::on_row_activated(GtkListBoxRow* row, gpointer user_data) {
    (void)row;
    TrackRow* self = static_cast<TrackRow*>(user_data);
    if (!self) return;
    if (g_get_monotonic_time() - self->last_like_press_time_ < 300000) return;
    if (g_get_monotonic_time() - self->last_row_play_time_ < 300000) return;
    if (self->gesture_triggered_) {
        self->gesture_triggered_ = false;
        return;
    }
    if (self->play_cb_) self->play_cb_(self->track_);
}

gboolean TrackRow::on_pressed(GtkGestureClick* gesture, int n_press,
                              double x, double y, gpointer user_data) {
    (void)gesture; (void)n_press; (void)x; (void)y;
    TrackRow* self = static_cast<TrackRow*>(user_data);
    if (self) self->animate_press(true);
    return FALSE;
}

gboolean TrackRow::on_released(GtkGestureClick* gesture, int n_press,
                               double x, double y, gpointer user_data) {
    (void)n_press; (void)x; (void)y;
    TrackRow* self = static_cast<TrackRow*>(user_data);
    if (!self) return FALSE;
    self->animate_press(false);
    if (gtk_gesture_single_get_current_button(GTK_GESTURE_SINGLE(gesture)) !=
        GDK_BUTTON_PRIMARY) {
        return FALSE;
    }
    if (g_get_monotonic_time() - self->last_like_press_time_ < 300000) {
        return FALSE;
    }
    self->gesture_triggered_ = true;
    self->last_row_play_time_ = g_get_monotonic_time();
    if (self->play_cb_) self->play_cb_(self->track_);
    return FALSE;
}
void TrackRow::animate_press(bool press) {
    // Use CSS class for press effect
    if (press) {
        gtk_widget_add_css_class(widget_.get(), "pressed");
    } else {
        gtk_widget_remove_css_class(widget_.get(), "pressed");
    }
}

void TrackRow::set_queue_position(int position) {
    display_track_number_ = position;
    if (number_label_) {
        gtk_label_set_text(GTK_LABEL(number_label_.get()), std::to_string(position).c_str());
    }
}


void TrackRow::create_context_menu() {
    /* Add right-click gesture for context menu */
    auto* right_click = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(right_click), GDK_BUTTON_SECONDARY);
    g_signal_connect(right_click, "pressed", G_CALLBACK(on_context_menu), this);
    gtk_widget_add_controller(widget_.get(), GTK_EVENT_CONTROLLER(right_click));

    /* Set up action group for menu items using GSimpleActionGroup */
    auto* action_group = g_simple_action_group_new();
    g_action_map_add_action_entries(G_ACTION_MAP(action_group),
        (GActionEntry[]){
            { "play", [](GSimpleAction*, GVariant*, gpointer self) {
                auto* row = static_cast<TrackRow*>(self);
                // The popover/action group can outlive this row; never
                // dereference a destroyed TrackRow (FE-6). Pointer-value
                // lookup only -- no dereference of `row` here.
                if (!row || live_rows_.find(row) == live_rows_.end()) return;
                if (row->play_cb_) {
                    row->play_cb_(row->track_);
                } else if (row->main_window_) {
                    if (auto* player = dynamic_cast<IPlayerService*>(
                            row->main_window_->get_backend())) {
                        player->play_track(row->track_.id);
                    }
                }
            }, nullptr, nullptr, nullptr },
            { "toggle-like", [](GSimpleAction*, GVariant*, gpointer self) {
                auto* row = static_cast<TrackRow*>(self);
                // The popover/action group can outlive this row; never
                // dereference a destroyed TrackRow (FE-6). Pointer-value
                // lookup only -- no dereference of `row` here.
                if (!row || live_rows_.find(row) == live_rows_.end()) return;
                const bool liked = !row->liked_;
                update_liked_state(row->track_.id, liked);
                if (row->like_cb_) row->like_cb_(row->track_, liked);
            }, nullptr, nullptr, nullptr },
            { "play-next", [](GSimpleAction*, GVariant*, gpointer self) {
                auto* row = static_cast<TrackRow*>(self);
                // The popover/action group can outlive this row; never
                // dereference a destroyed TrackRow (FE-6). Pointer-value
                // lookup only -- no dereference of `row` here.
                if (!row || live_rows_.find(row) == live_rows_.end()) return;
                if (row->queue_action_cb_) row->queue_action_cb_(row->track_, "play_next");
            }, nullptr, nullptr, nullptr },
            { "add-to-queue", [](GSimpleAction*, GVariant*, gpointer self) {
                auto* row = static_cast<TrackRow*>(self);
                // The popover/action group can outlive this row; never
                // dereference a destroyed TrackRow (FE-6). Pointer-value
                // lookup only -- no dereference of `row` here.
                if (!row || live_rows_.find(row) == live_rows_.end()) return;
                if (row->queue_action_cb_) row->queue_action_cb_(row->track_, "add_to_queue");
            }, nullptr, nullptr, nullptr },
            { "remove-from-queue", [](GSimpleAction*, GVariant*, gpointer self) {
                auto* row = static_cast<TrackRow*>(self);
                // The popover/action group can outlive this row; never
                // dereference a destroyed TrackRow (FE-6). Pointer-value
                // lookup only -- no dereference of `row` here.
                if (!row || live_rows_.find(row) == live_rows_.end()) return;
                if (row->queue_action_cb_) row->queue_action_cb_(row->track_, "remove_from_queue");
            }, nullptr, nullptr, nullptr },
            { "play-last", [](GSimpleAction*, GVariant*, gpointer self) {
                auto* row = static_cast<TrackRow*>(self);
                // The popover/action group can outlive this row; never
                // dereference a destroyed TrackRow (FE-6). Pointer-value
                // lookup only -- no dereference of `row` here.
                if (!row || live_rows_.find(row) == live_rows_.end()) return;
                if (row->queue_action_cb_) row->queue_action_cb_(row->track_, "play_last");
            }, nullptr, nullptr, nullptr },
            { "add-to-playlist", [](GSimpleAction*, GVariant*, gpointer self) {
                auto* row = static_cast<TrackRow*>(self);
                // The popover/action group can outlive this row; never
                // dereference a destroyed TrackRow (FE-6). Pointer-value
                // lookup only -- no dereference of `row` here.
                if (!row || live_rows_.find(row) == live_rows_.end()) return;
                if (row->queue_action_cb_) row->queue_action_cb_(row->track_, "add_to_playlist");
            }, nullptr, nullptr, nullptr },
        }, 7, this);
    gtk_widget_insert_action_group(widget_.get(), "track-row", G_ACTION_GROUP(action_group));
}

void TrackRow::on_context_menu(GtkGestureClick* gesture, int n_press,
                               double x, double y, gpointer user_data) {
    (void)gesture; (void)n_press;
    TrackRow* self = static_cast<TrackRow*>(user_data);
    if (!self) return;

    // The popover refs the model, so the local menu can be released here.
    GMenu* menu = self->create_menu_model();
    GtkWidget* popover = gtk_popover_menu_new_from_model(G_MENU_MODEL(menu));
    g_object_unref(menu);
    gtk_widget_set_parent(popover, self->widget_.get());
    GdkRectangle rect = {static_cast<int>(x), static_cast<int>(y), 1, 1};
    gtk_popover_set_pointing_to(GTK_POPOVER(popover), &rect);
    gtk_popover_set_position(GTK_POPOVER(popover), GTK_POS_BOTTOM);
    gtk_widget_set_visible(popover, TRUE);
}

GMenu* TrackRow::create_menu_model() {
    GMenu* menu = g_menu_new();
    g_menu_append(menu, "Play", "track-row.play");
    g_menu_append(menu, liked_ ? "Unlike" : "Like", "track-row.toggle-like");
    if (queue_action_cb_) {
        g_menu_append(menu, "Play Next", "track-row.play-next");
        g_menu_append(menu, "Add to Queue", "track-row.add-to-queue");
        g_menu_append(menu, "Remove from Queue", "track-row.remove-from-queue");
        g_menu_append(menu, "Play Last", "track-row.play-last");
        g_menu_append(menu, "Add to Playlist...", "track-row.add-to-playlist");
    }
    return menu;
}

} // namespace lollypop
