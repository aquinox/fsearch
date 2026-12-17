#pragma once

#include <glib.h>
#include <stdbool.h>
#include <stdint.h>

// FSearch Everything's own thumbnails: ~/.cache/fsearch-everything/thumbnails
char *
fsearch_thumbnail_cache_get_dir(void);

// The thumbnails of the desktop (file managers): ~/.cache/thumbnails. Only read, never written.
char *
fsearch_thumbnail_cache_get_shared_dir(void);

// Path of the thumbnail of `uri` with `size` (128, 256, 512 or 1024) in the cache `cache_dir`
char *
fsearch_thumbnail_cache_get_path(const char *cache_dir, int size, const char *uri);

// Path of the note that no thumbnail could be made for `uri`
char *
fsearch_thumbnail_cache_get_fail_path(const char *cache_dir, const char *uri);

// Marks a thumbnail as used, so it isn't removed as unused. Updates its file time at most once a day.
void
fsearch_thumbnail_cache_mark_used(const char *thumbnail_path);

// How much space the thumbnails take
uint64_t
fsearch_thumbnail_cache_get_disk_usage(const char *cache_dir, guint *num_files);

// Removes all thumbnails. Returns how many files were removed.
guint
fsearch_thumbnail_cache_clear(const char *cache_dir);

// Removes the thumbnails that weren't used for `max_age_sec` seconds. Returns how many files were removed.
guint
fsearch_thumbnail_cache_remove_unused(const char *cache_dir, int64_t max_age_sec, int64_t now_sec);
