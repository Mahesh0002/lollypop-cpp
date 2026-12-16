/**
 * Lollypop C++ - Statistics Page Implementation
 */

#include "ui/pages/StatisticsPage.hpp"
#include "main_window.hpp"
#include "util/safe_gtk.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <map>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lollypop {

namespace {

std::string format_duration(int64_t seconds) {
    const int64_t hours = seconds / 3600;
    const int64_t mins = (seconds % 3600) / 60;
    char buf[32];
    if (hours > 0) {
        std::snprintf(buf, sizeof(buf), "%lld h %02lld min",
                      static_cast<long long>(hours),
                      static_cast<long long>(mins));
    } else {
        std::snprintf(buf, sizeof(buf), "%lld min",
                      static_cast<long long>(mins));
    }
    return buf;
}

GtkWidget* section_label(const char* text) {
    GtkWidget* label = gtk_label_new(text);
    gtk_widget_add_css_class(label, "settings-section-title");
    gtk_label_set_xalign(GTK_LABEL(label), 0.0);
    gtk_widget_set_margin_top(label, 14);
    gtk_widget_set_visible(label, TRUE);
    return label;
}

GtkWidget* stat_row(const std::string& name, const std::string& value) {
    GtkWidget* row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_set_visible(row, TRUE);
    GtkWidget* name_label = gtk_label_new(name.c_str());
    gtk_widget_add_css_class(name_label, "settings-row-label");
    gtk_label_set_xalign(GTK_LABEL(name_label), 0.0);
    gtk_widget_set_hexpand(name_label, TRUE);
    gtk_widget_set_visible(name_label, TRUE);
    gtk_box_append(GTK_BOX(row), name_label);
    GtkWidget* value_label = gtk_label_new(value.c_str());
    gtk_widget_add_css_class(value_label, "settings-row-value");
    gtk_widget_set_visible(value_label, TRUE);
    gtk_box_append(GTK_BOX(row), value_label);
    return row;
}

} // namespace

StatisticsPage::StatisticsPage(MainWindow* main_window,
                               ILibraryService* library_service)
    : main_window_(main_window), library_service_(library_service) {
    setup_ui();
    rebuild();
}

StatisticsPage::~StatisticsPage() = default;

void StatisticsPage::setup_ui() {
    root_.reset(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0));
    g_object_ref_sink(root_.get());
    gtk_widget_add_css_class(root_.get(), "statistics-page");
    gtk_widget_set_margin_start(root_.get(), 24);
    gtk_widget_set_margin_end(root_.get(), 24);
    gtk_widget_set_margin_top(root_.get(), 16);
    gtk_widget_set_margin_bottom(root_.get(), 24);
    gtk_widget_set_hexpand(root_.get(), TRUE);
    gtk_widget_set_visible(root_.get(), TRUE);

    GtkWidget* title = gtk_label_new("Listening statistics");
    gtk_widget_add_css_class(title, "library-page-title");
    gtk_label_set_xalign(GTK_LABEL(title), 0.0);
    gtk_widget_set_halign(title, GTK_ALIGN_START);
    gtk_widget_set_visible(title, TRUE);
    safe_box_append(GTK_BOX(root_.get()), title);

    content_box_.reset(gtk_box_new(GTK_ORIENTATION_VERTICAL, 4));
    g_object_ref_sink(content_box_.get());
    gtk_widget_set_visible(content_box_.get(), TRUE);
    safe_box_append(GTK_BOX(root_.get()), content_box_.get());
}

void StatisticsPage::refresh() {
    rebuild();
}

void StatisticsPage::rebuild() {
    GtkWidget* child = nullptr;
    while ((child = gtk_widget_get_first_child(content_box_.get())) != nullptr) {
        gtk_box_remove(GTK_BOX(content_box_.get()), child);
    }
    auto append = [this](GtkWidget* w) {
        safe_box_append(GTK_BOX(content_box_.get()), w);
    };

    if (!library_service_) {
        append(stat_row("Library", "Unavailable"));
        return;
    }

    const std::vector<Track> tracks = library_service_->get_all_tracks();
    if (tracks.empty()) {
        GtkWidget* empty = gtk_label_new(
            "No listening statistics yet — play some music first.");
        gtk_widget_add_css_class(empty, "empty-state-description");
        gtk_label_set_xalign(GTK_LABEL(empty), 0.0);
        gtk_widget_set_margin_top(empty, 12);
        gtk_widget_set_visible(empty, TRUE);
        append(empty);
        return;
    }

    std::set<std::string> artists;
    std::set<std::string> albums;
    std::set<std::string> genres;
    int64_t total_seconds = 0;
    int64_t total_plays = 0;
    int liked = 0;
    int never_played = 0;
    const int64_t now = static_cast<int64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
    int added_last_7d = 0;

    std::unordered_map<std::string, int64_t> artist_plays;
    std::unordered_map<std::string, int64_t> genre_plays;
    int hour_buckets[24] = {};

    for (const Track& track : tracks) {
        if (!track.artist.empty()) artists.insert(track.artist);
        if (!track.album.empty()) {
            albums.insert(track.album_artist + "|" + track.album);
        }
        if (!track.genre.empty()) genres.insert(track.genre);
        total_seconds += track.duration;
        total_plays += track.play_count;
        if (track.liked) ++liked;
        if (track.play_count == 0) ++never_played;
        if (track.date_added > 0 && now - track.date_added < 7 * 86400) {
            ++added_last_7d;
        }
        if (track.play_count > 0) {
            artist_plays[track.artist] += track.play_count;
            if (!track.genre.empty()) genre_plays[track.genre] += track.play_count;
            if (track.last_played > 0) {
                const std::time_t when = static_cast<std::time_t>(track.last_played);
                std::tm local{};
                if (localtime_r(&when, &local) != nullptr) {
                    hour_buckets[local.tm_hour % 24]++;
                }
            }
        }
    }

    append(section_label("Library"));
    append(stat_row("Tracks", std::to_string(tracks.size())));
    append(stat_row("Artists", std::to_string(artists.size())));
    append(stat_row("Albums", std::to_string(albums.size())));
    append(stat_row("Genres", std::to_string(genres.size())));
    append(stat_row("Total listening time (all tracks)",
                    format_duration(total_seconds)));
    append(stat_row("Total plays", std::to_string(total_plays)));
    append(stat_row("Favourite tracks", std::to_string(liked)));
    append(stat_row("Never played", std::to_string(never_played)));
    append(stat_row("Added in the last 7 days", std::to_string(added_last_7d)));

    auto top_rows = [&append](const char* title,
                              std::vector<std::pair<std::string, int64_t>> ranked,
                              size_t limit) {
        if (ranked.empty()) return;
        std::sort(ranked.begin(), ranked.end(),
                  [](const auto& a, const auto& b) { return a.second > b.second; });
        append(section_label(title));
        const size_t count = std::min(limit, ranked.size());
        for (size_t i = 0; i < count; ++i) {
            append(stat_row(ranked[i].first,
                            std::to_string(ranked[i].second) +
                                (ranked[i].second == 1 ? " play" : " plays")));
        }
    };

    std::vector<std::pair<std::string, int64_t>> track_ranked;
    for (const Track& track : tracks) {
        if (track.play_count <= 0) continue;
        std::string label = track.title;
        if (!track.artist.empty()) label += " — " + track.artist;
        track_ranked.emplace_back(label, track.play_count);
    }
    top_rows("Most played tracks", std::move(track_ranked), 8);

    std::vector<std::pair<std::string, int64_t>> artist_ranked(
        artist_plays.begin(), artist_plays.end());
    top_rows("Top artists", std::move(artist_ranked), 8);

    std::vector<std::pair<std::string, int64_t>> genre_ranked(
        genre_plays.begin(), genre_plays.end());
    top_rows("Top genres", std::move(genre_ranked), 8);

    append(section_label("Last-played activity by hour"));
    int max_bucket = 0;
    for (int bucket : hour_buckets) max_bucket = std::max(max_bucket, bucket);
    if (max_bucket > 0) {
        const int peak_hour =
            static_cast<int>(std::max_element(std::begin(hour_buckets),
                                              std::end(hour_buckets)) -
                             std::begin(hour_buckets));
        char peak[8];
        std::snprintf(peak, sizeof(peak), "%02d:00", peak_hour);
        append(stat_row("Most active hour", peak));
        append(stat_row("Tracks last played then",
                        std::to_string(hour_buckets[peak_hour])));
    } else {
        append(stat_row("Activity", "No plays recorded yet"));
    }
}

} // namespace lollypop
