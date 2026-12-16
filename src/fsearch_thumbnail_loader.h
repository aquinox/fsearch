#pragma once

#include <cairo.h>
#include <glib.h>
#include <stdbool.h>
#include <stdint.h>

// Makes thumbnails in background threads and keeps the recently used ones in memory, ready to draw.
//
// All functions are called from the thread that created the loader (the GTK main thread). Every time a few
// thumbnails got ready, `ready_func` is called on that thread.
typedef struct FsearchThumbnailLoader FsearchThumbnailLoader;

typedef void (*FsearchThumbnailLoaderReadyFunc)(gpointer user_data);

typedef enum {
    FSEARCH_THUMBNAIL_STATE_NOT_READY, // not made yet (or the file changed since)
    FSEARCH_THUMBNAIL_STATE_READY,
    FSEARCH_THUMBNAIL_STATE_NONE, // there's no thumbnail for this file
} FsearchThumbnailState;

// `cache_dir`: where thumbnails are stored; `shared_cache_dir` (may be NULL): another cache that's only read
FsearchThumbnailLoader *
fsearch_thumbnail_loader_new(const char *cache_dir,
                             const char *shared_cache_dir,
                             FsearchThumbnailLoaderReadyFunc ready_func,
                             gpointer ready_func_data);

// Background work still running finishes on its own, its results are dropped
void
fsearch_thumbnail_loader_free(FsearchThumbnailLoader *loader);

// Whether a thumbnail can be made for a file with this name at all (pictures, RAW photos, videos, ...)
bool
fsearch_thumbnail_loader_can_thumbnail(FsearchThumbnailLoader *loader, const char *file_name);

// The thumbnail of `path` that fits in `size` x `size` pixels. `surface` is owned by the loader and stays valid
// until the next call of a loader function.
FsearchThumbnailState
fsearch_thumbnail_loader_lookup(FsearchThumbnailLoader *loader,
                                const char *path,
                                int64_t mtime,
                                int size,
                                cairo_surface_t **surface);

// Asks for the thumbnail of `path`. Requests are collected until fsearch_thumbnail_loader_commit() is called.
void
fsearch_thumbnail_loader_request(FsearchThumbnailLoader *loader, const char *path, int64_t mtime, int size);

// Replaces the waiting requests with the ones made since the last commit, in that order. So when the view moves,
// files scrolled out of view are skipped and the visible ones come first.
void
fsearch_thumbnail_loader_commit(FsearchThumbnailLoader *loader);

// Forgets the thumbnails in memory, e.g. after the thumbnails on disk were removed
void
fsearch_thumbnail_loader_clear(FsearchThumbnailLoader *loader);

// How much memory the thumbnails kept ready for drawing may take
void
fsearch_thumbnail_loader_set_memory_limit(FsearchThumbnailLoader *loader, size_t bytes);
