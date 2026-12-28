/**
 * Lollypop C++ - SearchResultsPage.ConfigPersistence.cpp
 * search.ini load/save persistence.
 */

#include "ui/pages/SearchResultsPage.hpp"
#include "SearchResultsPage.ConfigPersistence.hpp"

#include <cstring>
#include <gtk/gtk.h>
#include <string>

namespace lollypop {

// ============================================================================
// CONFIG PERSISTENCE (search.ini)
// ============================================================================
void SearchResultsPage::load_search_config() {
    std::string config_path = std::string(g_get_user_config_dir()) + "/lollypop-cpp/search.ini";

    GKeyFile* key_file = g_key_file_new();
    if (!g_key_file_load_from_file(key_file, config_path.c_str(), G_KEY_FILE_NONE, nullptr)) {
        g_key_file_unref(key_file);
        return; // Use defaults
    }

    const char* group = "search";

    // Scope
    if (gchar* scope = g_key_file_get_string(key_file, group, "scope", nullptr)) {
        if (strcmp(scope, "songs") == 0) config_.scope = SearchScope::Songs;
        else if (strcmp(scope, "albums") == 0) config_.scope = SearchScope::Albums;
        else if (strcmp(scope, "artists") == 0) config_.scope = SearchScope::Artists;
        else if (strcmp(scope, "playlists") == 0) config_.scope = SearchScope::Playlists;
        else if (strcmp(scope, "genres") == 0) config_.scope = SearchScope::Genres;
        else config_.scope = SearchScope::All;
        g_free(scope);
    }

    // Source filter
    if (gchar* filter = g_key_file_get_string(key_file, group, "source_filter", nullptr)) {
        config_.source_filter = filter;
        g_free(filter);
    }

    // Sort
    if (gchar* sort = g_key_file_get_string(key_file, group, "sort_column", nullptr)) {
        config_.sort_column = sort;
        g_free(sort);
    }
    if (g_key_file_has_key(key_file, group, "sort_ascending", nullptr)) {
        config_.sort_ascending = g_key_file_get_boolean(key_file, group, "sort_ascending", nullptr);
    }

    // Genre filter
    if (gchar* genre = g_key_file_get_string(key_file, group, "genre_filter", nullptr)) {
        config_.genre_filter = genre;
        g_free(genre);
    }

    // Cloud browse mode
    config_.cloud_browse_mode = g_key_file_get_boolean(key_file, group, "cloud_browse_mode", nullptr);

    // Column visibility
    auto load_bool = [&](const char* key, bool& target) {
        if (g_key_file_has_key(key_file, group, key, nullptr)) {
            target = g_key_file_get_boolean(key_file, group, key, nullptr);
        }
    };
    load_bool("col_artist", config_.col_artist);
    load_bool("col_album", config_.col_album);
    load_bool("col_year", config_.col_year);
    load_bool("col_genre", config_.col_genre);
    load_bool("col_date_added", config_.col_date_added);
    load_bool("col_duration", config_.col_duration);
    load_bool("col_play_count", config_.col_play_count);
    load_bool("col_favourite", config_.col_favourite);

    // Column widths
    auto load_int = [&](const char* key, int& target) {
        if (g_key_file_has_key(key_file, group, key, nullptr)) {
            target = g_key_file_get_integer(key_file, group, key, nullptr);
        }
    };
    load_int("colwidth_title", config_.colwidth_title);
    load_int("colwidth_artist", config_.colwidth_artist);
    load_int("colwidth_album", config_.colwidth_album);
    load_int("colwidth_year", config_.colwidth_year);
    load_int("colwidth_genre", config_.colwidth_genre);
    load_int("colwidth_date_added", config_.colwidth_date_added);
    load_int("colwidth_duration", config_.colwidth_duration);
    load_int("colwidth_play_count", config_.colwidth_play_count);

    // Recent queries
    if (gchar* queries = g_key_file_get_string(key_file, group, "recent_queries", nullptr)) {
        // Parse JSON array or comma-separated
        std::string qs = queries;
        // Simple comma-separated parsing (or use JSON parser if available)
        size_t start = 0;
        while (start < qs.size()) {
            size_t end = qs.find(',', start);
            if (end == std::string::npos) end = qs.size();
            std::string q = qs.substr(start, end - start);
            // Trim quotes and whitespace
            q.erase(0, q.find_first_not_of(" \t\"'"));
            q.erase(q.find_last_not_of(" \t\"'") + 1);
            if (!q.empty()) config_.recent_queries.push_back(q);
            start = end + 1;
        }
        g_free(queries);
    }

    g_key_file_unref(key_file);
}

void SearchResultsPage::save_search_config() {
    std::string config_path = std::string(g_get_user_config_dir()) + "/lollypop-cpp/search.ini";

    GKeyFile* key_file = g_key_file_new();
    g_key_file_load_from_file(key_file, config_path.c_str(), G_KEY_FILE_KEEP_COMMENTS, nullptr);

    const char* group = "search";

    // Scope
    const char* scope_str = "all";
    switch (config_.scope) {
        case SearchScope::Songs: scope_str = "songs"; break;
        case SearchScope::Albums: scope_str = "albums"; break;
        case SearchScope::Artists: scope_str = "artists"; break;
        case SearchScope::Playlists: scope_str = "playlists"; break;
        case SearchScope::Genres: scope_str = "genres"; break;
    }
    g_key_file_set_string(key_file, group, "scope", scope_str);

    // Source filter
    g_key_file_set_string(key_file, group, "source_filter", config_.source_filter.c_str());

    // Sort
    g_key_file_set_string(key_file, group, "sort_column", config_.sort_column.c_str());
    g_key_file_set_boolean(key_file, group, "sort_ascending", config_.sort_ascending);

    // Genre filter
    g_key_file_set_string(key_file, group, "genre_filter", config_.genre_filter.c_str());

    // Cloud browse mode
    config_.cloud_browse_mode = cloud_browse_mode_;
    g_key_file_set_boolean(key_file, group, "cloud_browse_mode", config_.cloud_browse_mode);

    // Column visibility
    auto save_bool = [&](const char* key, bool value) {
        g_key_file_set_boolean(key_file, group, key, value);
    };
    save_bool("col_artist", config_.col_artist);
    save_bool("col_album", config_.col_album);
    save_bool("col_year", config_.col_year);
    save_bool("col_genre", config_.col_genre);
    save_bool("col_date_added", config_.col_date_added);
    save_bool("col_duration", config_.col_duration);
    save_bool("col_play_count", config_.col_play_count);
    save_bool("col_favourite", config_.col_favourite);

    // Column widths
    auto save_int = [&](const char* key, int value) {
        g_key_file_set_integer(key_file, group, key, value);
    };
    save_int("colwidth_title", config_.colwidth_title);
    save_int("colwidth_artist", config_.colwidth_artist);
    save_int("colwidth_album", config_.colwidth_album);
    save_int("colwidth_year", config_.colwidth_year);
    save_int("colwidth_genre", config_.colwidth_genre);
    save_int("colwidth_date_added", config_.colwidth_date_added);
    save_int("colwidth_duration", config_.colwidth_duration);
    save_int("colwidth_play_count", config_.colwidth_play_count);

    // Recent queries (comma-separated)
    std::string queries_str;
    for (size_t i = 0; i < config_.recent_queries.size(); ++i) {
        if (i > 0) queries_str += ",";
        queries_str += "\"" + config_.recent_queries[i] + "\"";
    }
    g_key_file_set_string(key_file, group, "recent_queries", queries_str.c_str());

    g_key_file_save_to_file(key_file, config_path.c_str(), nullptr);
    g_key_file_unref(key_file);
}

} // namespace lollypop
