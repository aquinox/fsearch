#define G_LOG_DOMAIN "fsearch-search-history"

#include "fsearch_search_history.h"

#include <glib/gstdio.h>
#include <string.h>

// A longer query replaces the one on top only if that one was added this recently
#define FSEARCH_SEARCH_HISTORY_EXTEND_WINDOW_US (60 * G_USEC_PER_SEC)

struct FsearchSearchHistory {
    GPtrArray *items; // char *, newest first
    guint max_items;
    // When the item on top was added (0: before this session)
    int64_t top_added_us;
};

FsearchSearchHistory *
fsearch_search_history_new(guint max_items) {
    FsearchSearchHistory *history = g_new0(FsearchSearchHistory, 1);
    history->items = g_ptr_array_new_with_free_func(g_free);
    history->max_items = max_items;
    return history;
}

void
fsearch_search_history_free(FsearchSearchHistory *history) {
    if (!history) {
        return;
    }
    g_clear_pointer(&history->items, g_ptr_array_unref);
    g_free(history);
}

static void
trim(FsearchSearchHistory *history) {
    if (history->items->len > history->max_items) {
        g_ptr_array_remove_range(history->items, history->max_items, history->items->len - history->max_items);
    }
}

void
fsearch_search_history_set_max_items(FsearchSearchHistory *history, guint max_items) {
    g_return_if_fail(history);
    history->max_items = max_items;
    trim(history);
}

guint
fsearch_search_history_get_max_items(FsearchSearchHistory *history) {
    g_return_val_if_fail(history, 0);
    return history->max_items;
}

bool
fsearch_search_history_add(FsearchSearchHistory *history, const char *query, bool extends_previous) {
    return fsearch_search_history_add_at(history, query, extends_previous, g_get_monotonic_time());
}

bool
fsearch_search_history_add_at(FsearchSearchHistory *history, const char *query, bool extends_previous, int64_t time_us) {
    g_return_val_if_fail(history, false);
    if (!query || history->max_items == 0) {
        return false;
    }
    g_autofree char *trimmed = g_strstrip(g_strdup(query));
    if (trimmed[0] == '\0') {
        return false;
    }
    if (history->items->len > 0 && strcmp(g_ptr_array_index(history->items, 0), trimmed) == 0) {
        history->top_added_us = time_us;
        return false;
    }

    // Typing on after a pause: the longer query replaces the shorter one on top
    if (extends_previous && history->items->len > 0 && history->top_added_us > 0
        && time_us - history->top_added_us < FSEARCH_SEARCH_HISTORY_EXTEND_WINDOW_US
        && g_str_has_prefix(trimmed, g_ptr_array_index(history->items, 0))) {
        g_ptr_array_remove_index(history->items, 0);
    }
    for (guint i = 0; i < history->items->len; ++i) {
        if (strcmp(g_ptr_array_index(history->items, i), trimmed) == 0) {
            g_ptr_array_remove_index(history->items, i);
            break;
        }
    }
    g_ptr_array_insert(history->items, 0, g_steal_pointer(&trimmed));
    history->top_added_us = time_us;
    trim(history);
    return true;
}

GPtrArray *
fsearch_search_history_get_items(FsearchSearchHistory *history) {
    g_return_val_if_fail(history, NULL);
    return history->items;
}

void
fsearch_search_history_clear(FsearchSearchHistory *history) {
    g_return_if_fail(history);
    g_ptr_array_set_size(history->items, 0);
    history->top_added_us = 0;
}

bool
fsearch_search_history_load(FsearchSearchHistory *history, const char *path) {
    g_return_val_if_fail(history, false);
    g_return_val_if_fail(path, false);
    g_autoptr(GKeyFile) key_file = g_key_file_new();
    if (!g_key_file_load_from_file(key_file, path, G_KEY_FILE_NONE, NULL)) {
        return false;
    }
    gsize num_items = 0;
    g_auto(GStrv) items = g_key_file_get_string_list(key_file, "History", "searches", &num_items, NULL);
    g_ptr_array_set_size(history->items, 0);
    history->top_added_us = 0;
    for (gsize i = 0; items && i < num_items && history->items->len < history->max_items; ++i) {
        if (items[i][0] != '\0') {
            g_ptr_array_add(history->items, g_strdup(items[i]));
        }
    }
    return true;
}

bool
fsearch_search_history_save(FsearchSearchHistory *history, const char *path) {
    g_return_val_if_fail(history, false);
    g_return_val_if_fail(path, false);
    if (history->items->len == 0) {
        // Nothing to remember: don't leave old searches on disk
        g_unlink(path);
        return true;
    }
    g_autofree char *dir = g_path_get_dirname(path);
    g_mkdir_with_parents(dir, 0700);
    g_autoptr(GKeyFile) key_file = g_key_file_new();
    g_key_file_set_string_list(key_file,
                               "History",
                               "searches",
                               (const char *const *)history->items->pdata,
                               history->items->len);
    g_autoptr(GError) error = NULL;
    if (!g_key_file_save_to_file(key_file, path, &error)) {
        g_warning("failed to save the search history: %s", error->message);
        return false;
    }
    g_chmod(path, 0600);
    return true;
}
