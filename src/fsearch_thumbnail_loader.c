#define G_LOG_DOMAIN "fsearch-thumbnail-loader"

#include "fsearch_thumbnail_loader.h"
#include "fsearch_thumbnail_cache.h"
#include "fsearch_thumbnail_utils.h"

#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>

// A video thumbnailer that takes longer than this is given up on
#define THUMBNAILER_TIMEOUT_MS (20 * 1000)
#define DEFAULT_MEMORY_LIMIT (256 * 1024 * 1024)

typedef struct {
    char *key;
    char *path;
    int64_t mtime;
    int size;

    // result
    cairo_surface_t *surface;
} Job;

typedef struct {
    char *key;
    int64_t mtime;
    cairo_surface_t *surface; // NULL: there's no thumbnail
    size_t bytes;
    GList link; // in the LRU queue, data points to the entry
} CacheEntry;

struct FsearchThumbnailLoader {
    gint ref_count;

    // Shared with the worker threads
    GMutex mutex;
    GCond cond;
    GQueue pending; // Job *, waiting
    GHashTable *in_progress; // keys of jobs being worked on
    GQueue done; // Job *, finished, waiting to be handed to the main thread
    bool idle_scheduled;
    bool quit;
    guint num_threads;
    guint max_threads;

    // Set once
    char *cache_dir;
    char *shared_cache_dir;
    GMainContext *main_context;

    // Main thread only
    FsearchThumbnailLoaderReadyFunc ready_func;
    gpointer ready_func_data;
    GHashTable *cache; // key → CacheEntry
    GQueue lru; // least recently used first
    size_t cache_bytes;
    size_t memory_limit;
    GPtrArray *batch; // Job *, requested since the last commit
    GHashTable *batch_keys;
};

static FsearchThumbnailers *
get_thumbnailers(void) {
    static FsearchThumbnailers *thumbnailers = NULL;
    if (g_once_init_enter(&thumbnailers)) {
        g_once_init_leave(&thumbnailers, fsearch_thumbnailers_new(NULL));
    }
    return thumbnailers;
}

static char *
make_key(const char *path, int size) {
    return g_strdup_printf("%d:%s", size, path);
}

static void
job_free(Job *job) {
    if (!job) {
        return;
    }
    g_clear_pointer(&job->key, g_free);
    g_clear_pointer(&job->path, g_free);
    g_clear_pointer(&job->surface, cairo_surface_destroy);
    g_free(job);
}

static void
cache_entry_free(CacheEntry *entry) {
    g_clear_pointer(&entry->key, g_free);
    g_clear_pointer(&entry->surface, cairo_surface_destroy);
    g_free(entry);
}

static FsearchThumbnailLoader *
loader_ref(FsearchThumbnailLoader *self) {
    g_atomic_int_inc(&self->ref_count);
    return self;
}

static void
loader_unref(FsearchThumbnailLoader *self) {
    if (!g_atomic_int_dec_and_test(&self->ref_count)) {
        return;
    }
    g_queue_clear_full(&self->pending, (GDestroyNotify)job_free);
    g_queue_clear_full(&self->done, (GDestroyNotify)job_free);
    g_clear_pointer(&self->in_progress, g_hash_table_unref);
    g_clear_pointer(&self->cache_dir, g_free);
    g_clear_pointer(&self->shared_cache_dir, g_free);
    g_clear_pointer(&self->main_context, g_main_context_unref);
    g_mutex_clear(&self->mutex);
    g_cond_clear(&self->cond);
    g_free(self);
}

// region Worker threads

static cairo_surface_t *
surface_from_pixbuf(GdkPixbuf *pixbuf) {
    const int width = gdk_pixbuf_get_width(pixbuf);
    const int height = gdk_pixbuf_get_height(pixbuf);
    const int channels = gdk_pixbuf_get_n_channels(pixbuf);
    const int src_stride = gdk_pixbuf_get_rowstride(pixbuf);
    const bool has_alpha = gdk_pixbuf_get_has_alpha(pixbuf);
    const guint8 *src_pixels = gdk_pixbuf_read_pixels(pixbuf);

    cairo_surface_t *surface = cairo_image_surface_create(has_alpha ? CAIRO_FORMAT_ARGB32 : CAIRO_FORMAT_RGB24,
                                                          width,
                                                          height);
    if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surface);
        return NULL;
    }
    cairo_surface_flush(surface);
    uint8_t *dst_pixels = cairo_image_surface_get_data(surface);
    const int dst_stride = cairo_image_surface_get_stride(surface);
    for (int y = 0; y < height; ++y) {
        const guint8 *src = src_pixels + (size_t)y * src_stride;
        uint32_t *dst = (uint32_t *)(dst_pixels + (size_t)y * dst_stride);
        for (int x = 0; x < width; ++x, src += channels) {
            if (has_alpha) {
                // cairo wants the colors multiplied by the alpha value
                const uint32_t a = src[3];
                dst[x] = a << 24 | ((src[0] * a + 127) / 255) << 16 | ((src[1] * a + 127) / 255) << 8
                       | ((src[2] * a + 127) / 255);
            }
            else {
                dst[x] = 0xFF000000u | (uint32_t)src[0] << 16 | (uint32_t)src[1] << 8 | src[2];
            }
        }
    }
    cairo_surface_mark_dirty(surface);
    return surface;
}

static const char *
get_extension(const char *name) {
    const char *dot = strrchr(name, '.');
    return dot ? dot + 1 : NULL;
}

static bool
is_raw_file(const char *name) {
    return fsearch_thumbnail_is_raw_extension(get_extension(name));
}

static GdkPixbuf *
generate_thumbnail(const char *path, int size, bool *attempted) {
    g_autofree char *name = g_path_get_basename(path);
    g_autofree char *mime_type = fsearch_thumbnail_guess_mime_type(name);
    GdkPixbuf *pixbuf = NULL;
    if (is_raw_file(name)) {
        *attempted = true;
        pixbuf = fsearch_thumbnail_load_raw_preview(path, size, NULL);
    }
    else if (g_str_has_prefix(mime_type, "image/")) {
        *attempted = true;
        pixbuf = fsearch_thumbnail_load_image(path, size, NULL);
    }
    if (!pixbuf && fsearch_thumbnailers_can_thumbnail(get_thumbnailers(), mime_type)) {
        *attempted = true;
        pixbuf = fsearch_thumbnailers_run(get_thumbnailers(), mime_type, path, size, THUMBNAILER_TIMEOUT_MS, NULL);
    }
    return pixbuf;
}

// A thumbnail at least `size` big from a cache, or NULL
static GdkPixbuf *
load_from_cache(const char *cache_dir, int size, const char *uri, int64_t mtime, bool mark_used) {
    if (!cache_dir) {
        return NULL;
    }
    for (int s = size; s <= FSEARCH_THUMBNAIL_SIZE_XX_LARGE; s *= 2) {
        g_autofree char *thumbnail_path = fsearch_thumbnail_cache_get_path(cache_dir, s, uri);
        GdkPixbuf *pixbuf = fsearch_thumbnail_file_load(thumbnail_path, uri, mtime);
        if (pixbuf) {
            if (mark_used) {
                fsearch_thumbnail_cache_mark_used(thumbnail_path);
            }
            return pixbuf;
        }
    }
    return NULL;
}

static void
process_job(FsearchThumbnailLoader *self, Job *job) {
    int64_t mtime = job->mtime;
    if (mtime <= 0) {
        // the database doesn't know the modification time
        GStatBuf st;
        if (g_stat(job->path, &st) == 0) {
            mtime = st.st_mtime;
        }
    }
    g_autofree char *uri = g_filename_to_uri(job->path, NULL, NULL);
    if (!uri) {
        return;
    }
    const int size = fsearch_thumbnail_size_for_pixels(job->size);

    g_autoptr(GdkPixbuf) pixbuf = load_from_cache(self->cache_dir, size, uri, mtime, true);
    if (!pixbuf) {
        pixbuf = load_from_cache(self->shared_cache_dir, size, uri, mtime, false);
    }
    if (!pixbuf) {
        g_autofree char *fail_path = fsearch_thumbnail_cache_get_fail_path(self->cache_dir, uri);
        g_autoptr(GdkPixbuf) fail_marker = fsearch_thumbnail_file_load(fail_path, uri, mtime);
        if (fail_marker) {
            // tried before, didn't work
            fsearch_thumbnail_cache_mark_used(fail_path);
            return;
        }
        bool attempted = false;
        pixbuf = generate_thumbnail(job->path, size, &attempted);
        if (pixbuf) {
            g_autofree char *thumbnail_path = fsearch_thumbnail_cache_get_path(self->cache_dir, size, uri);
            fsearch_thumbnail_file_save(pixbuf, thumbnail_path, uri, mtime, NULL);
        }
        else if (attempted && g_file_test(job->path, G_FILE_TEST_IS_REGULAR)) {
            // Don't try again until the file changes. Missing files (e.g. on a drive that isn't connected) aren't
            // noted, they might come back.
            g_autoptr(GdkPixbuf) marker = gdk_pixbuf_new(GDK_COLORSPACE_RGB, TRUE, 8, 1, 1);
            gdk_pixbuf_fill(marker, 0);
            fsearch_thumbnail_file_save(marker, fail_path, uri, mtime, NULL);
        }
    }
    if (!pixbuf) {
        return;
    }
    // Previews of RAW photos are often smaller than the photo, so they may be scaled up. Real images aren't.
    g_autofree char *name = g_path_get_basename(job->path);
    g_autoptr(GdkPixbuf) scaled = fsearch_thumbnail_scale_to_fit(pixbuf, job->size, is_raw_file(name));
    if (scaled) {
        job->surface = surface_from_pixbuf(scaled);
    }
}

static gboolean
dispatch_done(gpointer user_data);

static gpointer
worker_thread(gpointer user_data) {
    FsearchThumbnailLoader *self = user_data;
    g_mutex_lock(&self->mutex);
    while (true) {
        while (!self->quit && g_queue_is_empty(&self->pending)) {
            g_cond_wait(&self->cond, &self->mutex);
        }
        if (self->quit) {
            break;
        }
        Job *job = g_queue_pop_head(&self->pending);
        g_hash_table_add(self->in_progress, g_strdup(job->key));
        g_mutex_unlock(&self->mutex);

        process_job(self, job);

        g_mutex_lock(&self->mutex);
        g_hash_table_remove(self->in_progress, job->key);
        g_queue_push_tail(&self->done, job);
        if (!self->idle_scheduled && !self->quit) {
            self->idle_scheduled = true;
            GSource *source = g_idle_source_new();
            g_source_set_priority(source, G_PRIORITY_DEFAULT_IDLE);
            g_source_set_callback(source, dispatch_done, loader_ref(self), (GDestroyNotify)loader_unref);
            g_source_attach(source, self->main_context);
            g_source_unref(source);
        }
    }
    self->num_threads--;
    g_mutex_unlock(&self->mutex);
    loader_unref(self);
    return NULL;
}

// endregion

// region Memory cache (main thread)

static void
cache_remove_entry(FsearchThumbnailLoader *self, CacheEntry *entry) {
    g_queue_unlink(&self->lru, &entry->link);
    self->cache_bytes -= entry->bytes;
    g_hash_table_remove(self->cache, entry->key);
}

static void
cache_trim(FsearchThumbnailLoader *self) {
    while (self->cache_bytes > self->memory_limit && self->lru.head) {
        cache_remove_entry(self, self->lru.head->data);
    }
}

static void
cache_insert(FsearchThumbnailLoader *self, const char *key, int64_t mtime, cairo_surface_t *surface) {
    CacheEntry *old = g_hash_table_lookup(self->cache, key);
    if (old) {
        cache_remove_entry(self, old);
    }
    CacheEntry *entry = g_new0(CacheEntry, 1);
    entry->key = g_strdup(key);
    entry->mtime = mtime;
    entry->surface = surface;
    entry->bytes = 64 + strlen(key);
    if (surface) {
        entry->bytes += (size_t)cairo_image_surface_get_stride(surface) * cairo_image_surface_get_height(surface);
    }
    entry->link.data = entry;
    g_queue_push_tail_link(&self->lru, &entry->link);
    self->cache_bytes += entry->bytes;
    g_hash_table_insert(self->cache, entry->key, entry);
    cache_trim(self);
}

static gboolean
dispatch_done(gpointer user_data) {
    FsearchThumbnailLoader *self = user_data;
    g_mutex_lock(&self->mutex);
    self->idle_scheduled = false;
    GQueue done = self->done;
    g_queue_init(&self->done);
    const bool quit = self->quit;
    g_mutex_unlock(&self->mutex);

    bool got_results = false;
    Job *job = NULL;
    while ((job = g_queue_pop_head(&done))) {
        if (!quit) {
            cache_insert(self, job->key, job->mtime, g_steal_pointer(&job->surface));
            got_results = true;
        }
        job_free(job);
    }
    if (got_results && self->ready_func) {
        self->ready_func(self->ready_func_data);
    }
    return G_SOURCE_REMOVE;
}

// endregion

FsearchThumbnailLoader *
fsearch_thumbnail_loader_new(const char *cache_dir,
                             const char *shared_cache_dir,
                             FsearchThumbnailLoaderReadyFunc ready_func,
                             gpointer ready_func_data) {
    g_return_val_if_fail(cache_dir, NULL);
    FsearchThumbnailLoader *self = g_new0(FsearchThumbnailLoader, 1);
    self->ref_count = 1;
    g_mutex_init(&self->mutex);
    g_cond_init(&self->cond);
    g_queue_init(&self->pending);
    g_queue_init(&self->done);
    self->in_progress = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    // A couple of threads: enough to keep a disk busy, without making the computer sluggish
    self->max_threads = CLAMP(g_get_num_processors() - 1, 2, 4);

    self->cache_dir = g_strdup(cache_dir);
    self->shared_cache_dir = g_strdup(shared_cache_dir);
    self->main_context = g_main_context_ref_thread_default();

    self->ready_func = ready_func;
    self->ready_func_data = ready_func_data;
    self->cache = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, (GDestroyNotify)cache_entry_free);
    g_queue_init(&self->lru);
    self->memory_limit = DEFAULT_MEMORY_LIMIT;
    self->batch = g_ptr_array_new_with_free_func((GDestroyNotify)job_free);
    self->batch_keys = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    return self;
}

void
fsearch_thumbnail_loader_free(FsearchThumbnailLoader *self) {
    if (!self) {
        return;
    }
    g_mutex_lock(&self->mutex);
    self->quit = true;
    g_queue_clear_full(&self->pending, (GDestroyNotify)job_free);
    g_queue_init(&self->pending);
    g_cond_broadcast(&self->cond);
    g_mutex_unlock(&self->mutex);

    // main thread state
    self->ready_func = NULL;
    g_clear_pointer(&self->batch, g_ptr_array_unref);
    g_clear_pointer(&self->batch_keys, g_hash_table_unref);
    g_queue_init(&self->lru);
    g_clear_pointer(&self->cache, g_hash_table_unref);
    self->cache_bytes = 0;

    loader_unref(self);
}

bool
fsearch_thumbnail_loader_can_thumbnail(FsearchThumbnailLoader *self, const char *file_name) {
    g_return_val_if_fail(file_name, false);
    if (is_raw_file(file_name)) {
        return true;
    }
    g_autofree char *mime_type = fsearch_thumbnail_guess_mime_type(file_name);
    return g_str_has_prefix(mime_type, "image/") || fsearch_thumbnailers_can_thumbnail(get_thumbnailers(), mime_type);
}

FsearchThumbnailState
fsearch_thumbnail_loader_lookup(FsearchThumbnailLoader *self,
                                const char *path,
                                int64_t mtime,
                                int size,
                                cairo_surface_t **surface) {
    g_return_val_if_fail(self, FSEARCH_THUMBNAIL_STATE_NONE);
    g_return_val_if_fail(path, FSEARCH_THUMBNAIL_STATE_NONE);
    if (surface) {
        *surface = NULL;
    }
    g_autofree char *key = make_key(path, size);
    CacheEntry *entry = g_hash_table_lookup(self->cache, key);
    if (!entry || entry->mtime != mtime) {
        return FSEARCH_THUMBNAIL_STATE_NOT_READY;
    }
    // recently used
    g_queue_unlink(&self->lru, &entry->link);
    g_queue_push_tail_link(&self->lru, &entry->link);
    if (!entry->surface) {
        return FSEARCH_THUMBNAIL_STATE_NONE;
    }
    if (surface) {
        *surface = entry->surface;
    }
    return FSEARCH_THUMBNAIL_STATE_READY;
}

void
fsearch_thumbnail_loader_request(FsearchThumbnailLoader *self, const char *path, int64_t mtime, int size) {
    g_return_if_fail(self);
    g_return_if_fail(path);
    g_autofree char *key = make_key(path, size);
    CacheEntry *entry = g_hash_table_lookup(self->cache, key);
    if ((entry && entry->mtime == mtime) || g_hash_table_contains(self->batch_keys, key)) {
        return;
    }
    g_autofree char *name = g_path_get_basename(path);
    if (!fsearch_thumbnail_loader_can_thumbnail(self, name)) {
        cache_insert(self, key, mtime, NULL);
        return;
    }
    Job *job = g_new0(Job, 1);
    job->key = g_strdup(key);
    job->path = g_strdup(path);
    job->mtime = mtime;
    job->size = size;
    g_ptr_array_add(self->batch, job);
    g_hash_table_add(self->batch_keys, g_steal_pointer(&key));
}

void
fsearch_thumbnail_loader_commit(FsearchThumbnailLoader *self) {
    g_return_if_fail(self);
    g_mutex_lock(&self->mutex);
    // Whatever wasn't started yet and isn't asked for anymore is dropped
    g_queue_clear_full(&self->pending, (GDestroyNotify)job_free);
    g_queue_init(&self->pending);
    for (guint i = 0; i < self->batch->len; ++i) {
        Job *job = g_ptr_array_index(self->batch, i);
        if (g_hash_table_contains(self->in_progress, job->key)) {
            continue;
        }
        g_queue_push_tail(&self->pending, g_steal_pointer(&self->batch->pdata[i]));
    }
    while (self->num_threads < self->max_threads && self->num_threads < self->pending.length) {
        self->num_threads++;
        g_thread_unref(g_thread_new("fsearch-thumbnails", worker_thread, loader_ref(self)));
    }
    g_cond_broadcast(&self->cond);
    g_mutex_unlock(&self->mutex);

    g_ptr_array_set_size(self->batch, 0);
    g_hash_table_remove_all(self->batch_keys);
}

void
fsearch_thumbnail_loader_clear(FsearchThumbnailLoader *self) {
    g_return_if_fail(self);
    g_queue_init(&self->lru);
    g_hash_table_remove_all(self->cache);
    self->cache_bytes = 0;
}

void
fsearch_thumbnail_loader_set_memory_limit(FsearchThumbnailLoader *self, size_t bytes) {
    g_return_if_fail(self);
    self->memory_limit = bytes;
    cache_trim(self);
}
