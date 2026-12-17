#define G_LOG_DOMAIN "fsearch-thumbnail-cache"

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include "fsearch_thumbnail_cache.h"
#include "fsearch_thumbnail_utils.h"

#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>
#include <utime.h>

// Only these folders get touched, never anything else in the cache folder
static const char *cache_folders[] = {"normal", "large", "x-large", "xx-large", "fail"};

char *
fsearch_thumbnail_cache_get_dir(void) {
    return g_build_filename(g_get_user_cache_dir(), APP_FOLDER_NAME, "thumbnails", NULL);
}

char *
fsearch_thumbnail_cache_get_shared_dir(void) {
    return g_build_filename(g_get_user_cache_dir(), "thumbnails", NULL);
}

char *
fsearch_thumbnail_cache_get_path(const char *cache_dir, int size, const char *uri) {
    g_return_val_if_fail(cache_dir, NULL);
    g_return_val_if_fail(uri, NULL);
    const char *folder = fsearch_thumbnail_size_get_folder_name(size);
    g_return_val_if_fail(folder, NULL);
    g_autofree char *file_name = fsearch_thumbnail_get_file_name(uri);
    return g_build_filename(cache_dir, folder, file_name, NULL);
}

char *
fsearch_thumbnail_cache_get_fail_path(const char *cache_dir, const char *uri) {
    g_return_val_if_fail(cache_dir, NULL);
    g_return_val_if_fail(uri, NULL);
    g_autofree char *file_name = fsearch_thumbnail_get_file_name(uri);
    return g_build_filename(cache_dir, "fail", file_name, NULL);
}

void
fsearch_thumbnail_cache_mark_used(const char *thumbnail_path) {
    g_return_if_fail(thumbnail_path);
    GStatBuf st;
    if (g_stat(thumbnail_path, &st) != 0) {
        return;
    }
    const int64_t now = g_get_real_time() / G_USEC_PER_SEC;
    if (now - st.st_mtime > 24 * 60 * 60) {
        // NULL sets both times to now
        g_utime(thumbnail_path, NULL);
    }
}

typedef void (*CacheFileFunc)(const char *path, GStatBuf *st, gpointer user_data);

static void
for_each_cache_file(const char *cache_dir, CacheFileFunc func, gpointer user_data) {
    for (guint i = 0; i < G_N_ELEMENTS(cache_folders); ++i) {
        g_autofree char *dir_path = g_build_filename(cache_dir, cache_folders[i], NULL);
        g_autoptr(GDir) dir = g_dir_open(dir_path, 0, NULL);
        if (!dir) {
            continue;
        }
        const char *name = NULL;
        while ((name = g_dir_read_name(dir))) {
            if (!g_str_has_suffix(name, ".png") && !g_str_has_suffix(name, ".tmp")) {
                continue;
            }
            g_autofree char *path = g_build_filename(dir_path, name, NULL);
            GStatBuf st;
            if (g_lstat(path, &st) == 0 && S_ISREG(st.st_mode)) {
                func(path, &st, user_data);
            }
        }
    }
}

typedef struct {
    uint64_t bytes;
    guint num_files;
} UsageData;

static void
add_usage(const char *path, GStatBuf *st, gpointer user_data) {
    UsageData *usage = user_data;
    usage->bytes += st->st_size;
    usage->num_files++;
}

uint64_t
fsearch_thumbnail_cache_get_disk_usage(const char *cache_dir, guint *num_files) {
    g_return_val_if_fail(cache_dir, 0);
    UsageData usage = {};
    for_each_cache_file(cache_dir, add_usage, &usage);
    if (num_files) {
        *num_files = usage.num_files;
    }
    return usage.bytes;
}

typedef struct {
    int64_t min_mtime; // remove files older than this (G_MAXINT64: all of them)
    guint num_removed;
} RemoveData;

static void
remove_if_old(const char *path, GStatBuf *st, gpointer user_data) {
    RemoveData *data = user_data;
    if (data->min_mtime == G_MAXINT64 || st->st_mtime < data->min_mtime) {
        if (g_unlink(path) == 0) {
            data->num_removed++;
        }
    }
}

guint
fsearch_thumbnail_cache_clear(const char *cache_dir) {
    g_return_val_if_fail(cache_dir, 0);
    RemoveData data = {.min_mtime = G_MAXINT64};
    for_each_cache_file(cache_dir, remove_if_old, &data);
    return data.num_removed;
}

guint
fsearch_thumbnail_cache_remove_unused(const char *cache_dir, int64_t max_age_sec, int64_t now_sec) {
    g_return_val_if_fail(cache_dir, 0);
    if (max_age_sec <= 0) {
        return 0;
    }
    RemoveData data = {.min_mtime = now_sec - max_age_sec};
    for_each_cache_file(cache_dir, remove_if_old, &data);
    return data.num_removed;
}
