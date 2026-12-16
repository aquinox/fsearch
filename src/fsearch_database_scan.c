#define G_LOG_DOMAIN "fsearch-database-scan"

#include "fsearch_database_scan.h"

#include "fsearch_database_entry.h"
#include "fsearch_disk_utils.h"

#include <config.h>
#include <dirent.h>
#include <fcntl.h>
#include <glib/gi18n.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

enum {
    WALK_OK = 0,
    WALK_BADIO,
    WALK_CANCEL,
};

typedef struct DatabaseWalkContext {
    GString *path;
    FsearchDatabaseExcludeManager *exclude_manager;
    DynamicArray *folders;
    DynamicArray *files;
    FsearchFolderMonitorFanotify *fanotify_monitor;
    FsearchFolderMonitorInotify *inotify_monitor;
    bool one_file_system;
    GTimer *timer;
    GMutex *monitor_lock;
    GCancellable *cancellable;
    void (*status_cb)(const char *, gpointer);
    gpointer status_cb_data;
    ssize_t file_handle_payload;
    dev_t root_device_id;
} DatabaseWalkContext;

static void
watch_folder(DatabaseWalkContext *walk_context, FsearchDatabaseEntry *folder, const char *path) {
#ifdef HAVE_FANOTIFY
    if (walk_context->fanotify_monitor) {
        if (fsearch_folder_monitor_fanotify_watch(walk_context->fanotify_monitor, folder, path)) {
            return;
        }
    }
#endif
#ifdef HAVE_INOTIFY
    if (walk_context->inotify_monitor) {
        if (fsearch_folder_monitor_inotify_watch(walk_context->inotify_monitor, folder, path)) {
            return;
        }
    }
#endif
    if (walk_context->fanotify_monitor || walk_context->inotify_monitor) {
        db_entry_set_monitored_failed(folder);
    }
}

static void
unwatch_folder(DatabaseWalkContext *walk_context, FsearchDatabaseEntry *folder) {
#ifdef HAVE_FANOTIFY
    if (walk_context->fanotify_monitor && db_entry_is_monitored_fanotify(folder)) {
        fsearch_folder_monitor_fanotify_unwatch(walk_context->fanotify_monitor, folder);
    }
#endif
#ifdef HAVE_INOTIFY
    if (walk_context->inotify_monitor && db_entry_is_monitored_inotify(folder)) {
        fsearch_folder_monitor_inotify_unwatch(walk_context->inotify_monitor, folder);
    }
#endif
}

static FsearchDatabaseEntry *
add_folder(DatabaseWalkContext *walk_context,
           const char *name,
           size_t name_len,
           const char *path,
           time_t mtime,
           FsearchDatabaseEntry *parent) {
    FsearchDatabaseEntry *folder_entry = db_entry_new_with_attributes_len(DATABASE_INDEX_PROPERTY_FLAG_DEFAULT,
                                                                          name,
                                                                          name_len,
                                                                          parent,
                                                                          DATABASE_ENTRY_TYPE_FOLDER,
                                                                          DATABASE_INDEX_PROPERTY_MODIFICATION_TIME,
                                                                          mtime,
                                                                          DATABASE_INDEX_PROPERTY_NONE);
    if (!folder_entry) {
        return NULL;
    }
    const char *n = NULL;
    if (db_entry_get_attribute_name(folder_entry, &n)) {
        g_assert_cmpstr(name, ==, n);
    }
    time_t t = 0;
    if (db_entry_get_attribute(folder_entry, DATABASE_INDEX_PROPERTY_MODIFICATION_TIME, (void *)&t, sizeof(time_t))) {
        g_assert(t == mtime);
    }
    watch_folder(walk_context, folder_entry, path);
    darray_add_item(walk_context->folders, folder_entry);

    return folder_entry;
}

FsearchDatabaseEntry *
add_file(DatabaseWalkContext *walk_context,
         const char *name,
         size_t name_len,
         off_t size,
         time_t mtime,
         FsearchDatabaseEntry *parent) {
    FsearchDatabaseEntry *file_entry = db_entry_new_with_attributes_len(DATABASE_INDEX_PROPERTY_FLAG_DEFAULT,
                                                                        name,
                                                                        name_len,
                                                                        parent,
                                                                        DATABASE_ENTRY_TYPE_FILE,
                                                                        DATABASE_INDEX_PROPERTY_SIZE,
                                                                        size,
                                                                        DATABASE_INDEX_PROPERTY_MODIFICATION_TIME,
                                                                        mtime,
                                                                        DATABASE_INDEX_PROPERTY_NONE);
    if (!file_entry) {
        return NULL;
    }
    const char *n = NULL;
    if (db_entry_get_attribute_name(file_entry, &n)) {
        g_assert_cmpstr(name, ==, n);
    }
    off_t s = 0;
    if (db_entry_get_attribute(file_entry, DATABASE_INDEX_PROPERTY_SIZE, (void *)&s, sizeof(off_t))) {
        g_assert(s == size);
    }
    time_t t = 0;
    if (db_entry_get_attribute(file_entry, DATABASE_INDEX_PROPERTY_MODIFICATION_TIME, (void *)&t, sizeof(time_t))) {
        g_assert(t == mtime);
    }
    darray_add_item(walk_context->files, file_entry);

    return file_entry;
}

static int
db_folder_scan_recursive(DatabaseWalkContext *walk_context, FsearchDatabaseEntry *parent) {
    if (g_cancellable_is_cancelled(walk_context->cancellable)) {
        g_debug("[db_scan] cancelled");
        return WALK_CANCEL;
    }

    GString *path = walk_context->path;
    g_string_append_c(path, G_DIR_SEPARATOR);

    // remember end of parent path
    const gsize path_len = path->len;

    DIR *dir = opendir(path->str);
    if (!dir) {
        g_debug("[db_scan] failed to open directory: %s", path->str);
        return WALK_BADIO;
    }

    const int dir_fd = dirfd(dir);

    const double elapsed_seconds = g_timer_elapsed(walk_context->timer, NULL);
    if (elapsed_seconds > 0.1) {
        if (walk_context->status_cb) {
            walk_context->status_cb(path->str, walk_context->status_cb_data);
        }
        g_timer_start(walk_context->timer);
    }

    struct dirent *dent = NULL;
    while ((dent = readdir(dir))) {
        if (g_cancellable_is_cancelled(walk_context->cancellable)) {
            g_debug("[db_scan] cancelled");
            g_clear_pointer(&dir, closedir);
            return WALK_CANCEL;
        }

        // TODO: we can test for hidden here to avoid stat call

        if (!strcmp(dent->d_name, ".") || !strcmp(dent->d_name, "..")) {
            continue;
        }
        const size_t d_name_len = strlen(dent->d_name);
        if (d_name_len > UINT16_MAX) {
            g_warning("[db_scan] file name too long, skipping: \"%s\" (len: %zd)", dent->d_name, d_name_len);
            continue;
        }

        // create full path of file/folder
        g_string_truncate(path, path_len);
        g_string_append_len(path, dent->d_name, d_name_len);

        struct stat st;
        int stat_flags = AT_SYMLINK_NOFOLLOW;
#ifdef AT_NO_AUTOMOUNT
        stat_flags |= AT_NO_AUTOMOUNT;
#endif
        if (fstatat(dir_fd, dent->d_name, &st, stat_flags)) {
            g_debug("[db_scan] can't stat: %s", path->str);
            continue;
        }

        if (walk_context->one_file_system && walk_context->root_device_id != st.st_dev) {
            g_debug("[db_scan] different filesystem, skipping: %s", path->str);
            continue;
        }

        const bool is_dir = S_ISDIR(st.st_mode);
        if (fsearch_database_exclude_manager_excludes(walk_context->exclude_manager, path->str, dent->d_name, is_dir)) {
            g_debug("[db_scan] excluded: %s", path->str);
            continue;
        }

        if (is_dir) {
            db_folder_scan_recursive(
                walk_context,
                add_folder(walk_context, dent->d_name, d_name_len, path->str, st.st_mtime, parent));
        }
        else {
            add_file(walk_context, dent->d_name, d_name_len, st.st_size, st.st_mtime, parent);
        }
    }

    g_clear_pointer(&dir, closedir);
    return WALK_OK;
}

/*
 * Parallel scan
 * =============
 * Directories are handed out as jobs to a small pool of threads. Every device (file system) gets its own
 * job stack and a limit of how many of its directories may be read at the same time: one for spinning
 * disks (parallel reads there mostly add seeks), the thread count for SSDs. That way a scan of "/" that
 * crosses into an external hard disk reads the SSD part in parallel, while the hard disk is read the
 * classic way, but at the same time as the rest.
 *
 * Each job is owned by exactly one thread while it runs, and only that thread creates the children of
 * its directory, so linking children to their parent needs no locks. Folder sizes, which would need an
 * update of every ancestor for every file, are summed up in one pass after all threads are done.
 */

typedef struct {
    char *path; // without trailing separator, "" for the root directory
    FsearchDatabaseEntry *folder;
    dev_t dev;
} ScanJob;

typedef struct {
    dev_t dev;
    uint32_t limit;
    uint32_t active;
    GPtrArray *jobs; // LIFO, keeps the walk depth-first-ish and the number of pending jobs low
} ScanDeviceQueue;

typedef struct {
    GMutex lock;
    GCond cond;
    GHashTable *device_queues; // dev_t* -> ScanDeviceQueue*
    GPtrArray *device_list;
    uint32_t num_pending;
    uint32_t num_active;
    uint32_t num_threads;
    bool aborted;

    FsearchDatabaseExcludeManager *exclude_manager;
    FsearchFolderMonitorFanotify *fanotify_monitor;
    FsearchFolderMonitorInotify *inotify_monitor;
    bool one_file_system;
    dev_t root_device_id;
    GCancellable *cancellable;

    GMutex progress_lock;
    GTimer *timer;
    void (*status_cb)(const char *, gpointer);
    gpointer status_cb_data;
} ParallelWalk;

typedef struct {
    ParallelWalk *walk;
    DynamicArray *folders;
    DynamicArray *files;
    GPtrArray *new_jobs;
    GString *path;
    GThread *thread;
} ParallelWalkWorker;

static ScanJob *
scan_job_new(const char *path, FsearchDatabaseEntry *folder, dev_t dev) {
    ScanJob *job = g_new0(ScanJob, 1);
    job->path = g_strdup(path);
    job->folder = folder;
    job->dev = dev;
    return job;
}

static void
scan_job_free(ScanJob *job) {
    if (!job) {
        return;
    }
    g_clear_pointer(&job->path, g_free);
    g_free(job);
}

static void
scan_device_queue_free(ScanDeviceQueue *queue) {
    g_clear_pointer(&queue->jobs, g_ptr_array_unref);
    g_free(queue);
}

static ScanDeviceQueue *
walk_get_device_queue_locked(ParallelWalk *walk, dev_t dev) {
    ScanDeviceQueue *queue = g_hash_table_lookup(walk->device_queues, &dev);
    if (queue) {
        return queue;
    }
    const FsearchDiskInfo info = fsearch_disk_info_for_device(dev);
    queue = g_new0(ScanDeviceQueue, 1);
    queue->dev = dev;
    queue->limit = info.rotational ? 1 : walk->num_threads;
    queue->jobs = g_ptr_array_new_with_free_func((GDestroyNotify)scan_job_free);
    g_hash_table_insert(walk->device_queues, &queue->dev, queue);
    g_ptr_array_add(walk->device_list, queue);
    g_debug("[db_scan] device %u:%u: %s, up to %u folder(s) at a time",
            major(dev),
            minor(dev),
            info.known ? (info.rotational ? "rotational" : "non-rotational") : "unknown",
            queue->limit);
    return queue;
}

static void
walk_push_jobs(ParallelWalk *walk, GPtrArray *jobs) {
    g_mutex_lock(&walk->lock);
    ScanDeviceQueue *last_queue = NULL;
    for (guint i = 0; i < jobs->len; ++i) {
        ScanJob *job = g_ptr_array_index(jobs, i);
        ScanDeviceQueue *queue = last_queue && last_queue->dev == job->dev
                                   ? last_queue
                                   : walk_get_device_queue_locked(walk, job->dev);
        g_ptr_array_add(queue->jobs, job);
        last_queue = queue;
    }
    walk->num_pending += jobs->len;
    g_ptr_array_set_size(jobs, 0);

    // Only wake as many threads as can actually start on something. On a spinning disk the slot is usually
    // taken by the thread that just pushed these jobs, so nobody gets woken up for nothing.
    guint num_startable = 0;
    for (guint i = 0; i < walk->device_list->len && num_startable < walk->num_threads; ++i) {
        ScanDeviceQueue *queue = g_ptr_array_index(walk->device_list, i);
        if (queue->active < queue->limit) {
            num_startable += MIN(queue->jobs->len, queue->limit - queue->active);
        }
    }
    num_startable = MIN(num_startable, walk->num_threads);
    for (guint i = 0; i < num_startable; ++i) {
        g_cond_signal(&walk->cond);
    }
    g_mutex_unlock(&walk->lock);
}

static ScanJob *
walk_pick_job_locked(ParallelWalk *walk, ScanDeviceQueue **queue_out) {
    for (guint i = 0; i < walk->device_list->len; ++i) {
        ScanDeviceQueue *queue = g_ptr_array_index(walk->device_list, i);
        if (queue->jobs->len > 0 && queue->active < queue->limit) {
            ScanJob *job = g_ptr_array_steal_index(queue->jobs, queue->jobs->len - 1);
            queue->active++;
            *queue_out = queue;
            return job;
        }
    }
    return NULL;
}

static void
walk_report_progress(ParallelWalk *walk, const char *path) {
    if (!walk->status_cb) {
        return;
    }
    if (!g_mutex_trylock(&walk->progress_lock)) {
        return;
    }
    if (g_timer_elapsed(walk->timer, NULL) > 0.1) {
        walk->status_cb(path, walk->status_cb_data);
        g_timer_start(walk->timer);
    }
    g_mutex_unlock(&walk->progress_lock);
}

static void
walk_watch_folder(ParallelWalk *walk, FsearchDatabaseEntry *folder, const char *path) {
#ifdef HAVE_FANOTIFY
    if (walk->fanotify_monitor) {
        if (fsearch_folder_monitor_fanotify_watch(walk->fanotify_monitor, folder, path)) {
            return;
        }
    }
#endif
#ifdef HAVE_INOTIFY
    if (walk->inotify_monitor) {
        if (fsearch_folder_monitor_inotify_watch(walk->inotify_monitor, folder, path)) {
            return;
        }
    }
#endif
    if (walk->fanotify_monitor || walk->inotify_monitor) {
        db_entry_set_monitored_failed(folder);
    }
}

// Reads one directory. Returns false if the scan got cancelled.
static bool
walk_process_job(ParallelWalkWorker *worker, ScanJob *job) {
    ParallelWalk *walk = worker->walk;
    if (g_cancellable_is_cancelled(walk->cancellable)) {
        return false;
    }

    GString *path = worker->path;
    g_string_assign(path, job->path);
    g_string_append_c(path, G_DIR_SEPARATOR);
    const gsize path_len = path->len;

    DIR *dir = opendir(path->str);
    if (!dir) {
        g_debug("[db_scan] failed to open directory: %s", path->str);
        return true;
    }
    const int dir_fd = dirfd(dir);

    walk_report_progress(walk, path->str);

    struct dirent *dent = NULL;
    while ((dent = readdir(dir))) {
        if (g_cancellable_is_cancelled(walk->cancellable)) {
            g_clear_pointer(&dir, closedir);
            return false;
        }
        if (!strcmp(dent->d_name, ".") || !strcmp(dent->d_name, "..")) {
            continue;
        }
        const size_t d_name_len = strlen(dent->d_name);
        if (d_name_len > UINT16_MAX) {
            g_warning("[db_scan] file name too long, skipping: \"%s\" (len: %zd)", dent->d_name, d_name_len);
            continue;
        }

        g_string_truncate(path, path_len);
        g_string_append_len(path, dent->d_name, d_name_len);

        struct stat st;
        int stat_flags = AT_SYMLINK_NOFOLLOW;
#ifdef AT_NO_AUTOMOUNT
        stat_flags |= AT_NO_AUTOMOUNT;
#endif
        if (fstatat(dir_fd, dent->d_name, &st, stat_flags)) {
            g_debug("[db_scan] can't stat: %s", path->str);
            continue;
        }

        if (walk->one_file_system && walk->root_device_id != st.st_dev) {
            g_debug("[db_scan] different filesystem, skipping: %s", path->str);
            continue;
        }

        const bool is_dir = S_ISDIR(st.st_mode);
        if (fsearch_database_exclude_manager_excludes(walk->exclude_manager, path->str, dent->d_name, is_dir)) {
            g_debug("[db_scan] excluded: %s", path->str);
            continue;
        }

        if (is_dir) {
            FsearchDatabaseEntry *folder = db_entry_new_with_attributes_len(DATABASE_INDEX_PROPERTY_FLAG_DEFAULT,
                                                                            dent->d_name,
                                                                            d_name_len,
                                                                            NULL,
                                                                            DATABASE_ENTRY_TYPE_FOLDER,
                                                                            DATABASE_INDEX_PROPERTY_MODIFICATION_TIME,
                                                                            st.st_mtime,
                                                                            DATABASE_INDEX_PROPERTY_NONE);
            if (!folder) {
                continue;
            }
            // Only this thread creates children of job->folder, so this needs no lock. Sizes come later.
            db_entry_set_parent_update_childcount(folder, job->folder);
            darray_add_item(worker->folders, folder);
            walk_watch_folder(walk, folder, path->str);
            g_ptr_array_add(worker->new_jobs, scan_job_new(path->str, folder, st.st_dev));
        }
        else {
            FsearchDatabaseEntry *file = db_entry_new_with_attributes_len(DATABASE_INDEX_PROPERTY_FLAG_DEFAULT,
                                                                          dent->d_name,
                                                                          d_name_len,
                                                                          NULL,
                                                                          DATABASE_ENTRY_TYPE_FILE,
                                                                          DATABASE_INDEX_PROPERTY_SIZE,
                                                                          st.st_size,
                                                                          DATABASE_INDEX_PROPERTY_MODIFICATION_TIME,
                                                                          st.st_mtime,
                                                                          DATABASE_INDEX_PROPERTY_NONE);
            if (!file) {
                continue;
            }
            db_entry_set_parent_update_childcount(file, job->folder);
            darray_add_item(worker->files, file);
        }
    }
    g_clear_pointer(&dir, closedir);
    return true;
}

// Takes the most recently found subfolder on `dev` out of the worker's new jobs, so the worker can go on
// with it right away (depth first, without a round trip through the shared queue and another thread).
static ScanJob *
worker_take_own_next_job(ParallelWalkWorker *worker, dev_t dev) {
    GPtrArray *jobs = worker->new_jobs;
    for (guint i = jobs->len; i > 0; --i) {
        ScanJob *job = g_ptr_array_index(jobs, i - 1);
        if (job->dev == dev) {
            return g_ptr_array_steal_index(jobs, i - 1);
        }
    }
    return NULL;
}

static gpointer
walk_worker_thread(gpointer data) {
    ParallelWalkWorker *worker = data;
    ParallelWalk *walk = worker->walk;

    g_mutex_lock(&walk->lock);
    while (!walk->aborted) {
        ScanDeviceQueue *queue = NULL;
        ScanJob *job = walk_pick_job_locked(walk, &queue);
        if (!job) {
            if (walk->num_pending == 0 && walk->num_active == 0) {
                // Nothing queued and nobody left who could queue more: done
                break;
            }
            g_cond_wait(&walk->cond, &walk->lock);
            continue;
        }
        walk->num_pending--;
        walk->num_active++;
        g_mutex_unlock(&walk->lock);

        // Keep the device slot and walk down one branch; siblings go to the shared queue for other threads
        bool ok = true;
        while (job) {
            ok = walk_process_job(worker, job);
            scan_job_free(job);
            job = NULL;
            if (!ok) {
                break;
            }
            job = worker_take_own_next_job(worker, queue->dev);
            if (worker->new_jobs->len > 0) {
                walk_push_jobs(walk, worker->new_jobs);
            }
        }
        scan_job_free(job);

        g_mutex_lock(&walk->lock);
        queue->active--;
        walk->num_active--;
        if (!ok) {
            walk->aborted = true;
        }
        if (walk->aborted || (walk->num_pending == 0 && walk->num_active == 0)) {
            g_cond_broadcast(&walk->cond);
        }
        else if (queue->jobs->len > 0) {
            // Our slot on this device is free again
            g_cond_signal(&walk->cond);
        }
    }
    g_cond_broadcast(&walk->cond);
    g_mutex_unlock(&walk->lock);
    return NULL;
}

// Sums up folder sizes in one pass: every file adds its size to its folder, then folders add their total to
// their parent, deepest folders first, so every folder is complete before it gets added to its parent.
static void
compute_folder_sizes(DynamicArray *folders, DynamicArray *files) {
    const uint32_t num_files = darray_get_num_items(files);
    for (uint32_t i = 0; i < num_files; ++i) {
        FsearchDatabaseEntry *file = darray_get_item(files, i);
        FsearchDatabaseEntry *parent = db_entry_get_parent(file);
        if (parent) {
            db_entry_folder_add_size_no_propagate(parent, db_entry_get_size(file));
        }
    }

    const uint32_t num_folders = darray_get_num_items(folders);
    uint32_t max_depth = 0;
    g_autofree uint32_t *depths = g_new0(uint32_t, num_folders);
    for (uint32_t i = 0; i < num_folders; ++i) {
        depths[i] = db_entry_get_depth(darray_get_item(folders, i));
        max_depth = MAX(max_depth, depths[i]);
    }

    // Bucket the folders by depth (counting sort), then process the buckets from the deepest one up
    g_autofree uint32_t *bucket_start = g_new0(uint32_t, max_depth + 2);
    for (uint32_t i = 0; i < num_folders; ++i) {
        bucket_start[depths[i] + 1]++;
    }
    for (uint32_t d = 1; d <= max_depth + 1; ++d) {
        bucket_start[d] += bucket_start[d - 1];
    }
    g_autofree uint32_t *fill = g_memdup2(bucket_start, (max_depth + 2) * sizeof(uint32_t));
    g_autofree FsearchDatabaseEntry **by_depth = g_new0(FsearchDatabaseEntry *, num_folders);
    for (uint32_t i = 0; i < num_folders; ++i) {
        by_depth[fill[depths[i]]++] = darray_get_item(folders, i);
    }
    for (int64_t i = (int64_t)num_folders - 1; i >= 0; --i) {
        FsearchDatabaseEntry *folder = by_depth[i];
        FsearchDatabaseEntry *parent = db_entry_get_parent(folder);
        if (parent) {
            db_entry_folder_add_size_no_propagate(parent, db_entry_get_size(folder));
        }
    }
}

static int
db_scan_folder_parallel(DatabaseWalkContext *walk_context,
                        FsearchDatabaseEntry *root,
                        const char *root_path,
                        uint32_t num_threads) {
    // Like the classic walk, a root folder that can't be read fails the whole scan
    DIR *root_dir = opendir(root_path);
    if (!root_dir) {
        g_debug("[db_scan] failed to open directory: %s", root_path);
        return WALK_BADIO;
    }
    g_clear_pointer(&root_dir, closedir);

    ParallelWalk walk = {
        .device_queues = g_hash_table_new_full(g_int64_hash, g_int64_equal, NULL, (GDestroyNotify)scan_device_queue_free),
        .device_list = g_ptr_array_new(),
        .num_threads = num_threads,
        .exclude_manager = walk_context->exclude_manager,
        .fanotify_monitor = walk_context->fanotify_monitor,
        .inotify_monitor = walk_context->inotify_monitor,
        .one_file_system = walk_context->one_file_system,
        .root_device_id = walk_context->root_device_id,
        .cancellable = walk_context->cancellable,
        .timer = walk_context->timer,
        .status_cb = walk_context->status_cb,
        .status_cb_data = walk_context->status_cb_data,
    };
    g_mutex_init(&walk.lock);
    g_cond_init(&walk.cond);
    g_mutex_init(&walk.progress_lock);

    // g_int64_hash needs dev_t to be 64 bit, which it is on all platforms we support
    G_STATIC_ASSERT(sizeof(dev_t) == sizeof(gint64));

    g_autoptr(GPtrArray) first = g_ptr_array_new();
    g_ptr_array_add(first, scan_job_new(walk_context->path->str, root, walk_context->root_device_id));
    walk_push_jobs(&walk, first);

    ParallelWalkWorker *workers = g_new0(ParallelWalkWorker, num_threads);
    for (uint32_t i = 0; i < num_threads; ++i) {
        workers[i].walk = &walk;
        workers[i].folders = darray_new(1024);
        workers[i].files = darray_new(4096);
        workers[i].new_jobs = g_ptr_array_new();
        workers[i].path = g_string_sized_new(PATH_MAX);
        workers[i].thread = g_thread_new("FsearchScan", walk_worker_thread, &workers[i]);
    }
    for (uint32_t i = 0; i < num_threads; ++i) {
        g_thread_join(workers[i].thread);
    }

    const bool cancelled = walk.aborted || g_cancellable_is_cancelled(walk.cancellable);

    for (uint32_t i = 0; i < num_threads; ++i) {
        darray_add_array(walk_context->folders, workers[i].folders);
        darray_add_array(walk_context->files, workers[i].files);
        g_clear_pointer(&workers[i].folders, darray_unref);
        g_clear_pointer(&workers[i].files, darray_unref);
        // Jobs of a cancelled walk that never got pushed
        for (guint j = 0; j < workers[i].new_jobs->len; ++j) {
            scan_job_free(g_ptr_array_index(workers[i].new_jobs, j));
        }
        g_clear_pointer(&workers[i].new_jobs, g_ptr_array_unref);
        g_string_free(workers[i].path, TRUE);
    }
    g_free(workers);

    // Frees any jobs that were still queued
    g_clear_pointer(&walk.device_list, g_ptr_array_unref);
    g_clear_pointer(&walk.device_queues, g_hash_table_unref);
    g_mutex_clear(&walk.lock);
    g_cond_clear(&walk.cond);
    g_mutex_clear(&walk.progress_lock);

    if (cancelled) {
        return WALK_CANCEL;
    }

    compute_folder_sizes(walk_context->folders, walk_context->files);
    return WALK_OK;
}

// Called when a scan didn't complete: undoes everything the partial scan did.
// `top` is the entry representing `path` itself; if it was linked to a caller-supplied
// parent, detach it again so that parent's file/folder count and size aren't left
// permanently wrong. Every entry only references other entries in `folders`/`files`,
// which are being discarded together, so they can all be freed directly. The arrays
// are left empty (not NULL) so callers don't need to special-case a failed scan.
static void
discard_scanned_entries(DatabaseWalkContext *walk_context, FsearchDatabaseEntry *top, bool top_has_external_parent) {
    for (uint32_t i = 0; i < darray_get_num_items(walk_context->folders); ++i) {
        unwatch_folder(walk_context, darray_get_item(walk_context->folders, i));
    }

    if (top_has_external_parent) {
        db_entry_set_parent(top, NULL);
    }

    for (uint32_t i = 0; i < darray_get_num_items(walk_context->folders); ++i) {
        FsearchDatabaseEntry *folder = darray_get_item(walk_context->folders, i);
        g_clear_pointer(&folder, db_entry_free_no_unparent);
    }
    darray_remove(walk_context->folders, 0, darray_get_num_items(walk_context->folders));

    for (uint32_t i = 0; i < darray_get_num_items(walk_context->files); ++i) {
        FsearchDatabaseEntry *file = darray_get_item(walk_context->files, i);
        g_clear_pointer(&file, db_entry_free_no_unparent);
    }
    darray_remove(walk_context->files, 0, darray_get_num_items(walk_context->files));
}

bool
db_scan_folder(const char *path,
               FsearchDatabaseEntry *parent,
               DynamicArray *folders,
               DynamicArray *files,
               FsearchDatabaseExcludeManager *exclude_manager,
               FsearchFolderMonitorFanotify *fanotify_monitor,
               FsearchFolderMonitorInotify *inotify_monitor,
               bool one_file_system,
               uint32_t num_threads,
               GCancellable *cancellable,
               void (*status_cb)(const char *, gpointer),
               gpointer status_cb_data) {
    g_assert(g_path_is_absolute(path));
    g_debug("[db_scan] scan path: %s", path);

    if (!g_file_test(path, G_FILE_TEST_IS_DIR)) {
        g_warning("[db_scan] %s doesn't exist", path);
        return false;
    }

    struct stat root_st;
    if (lstat(path, &root_st)) {
        g_debug("[db_scan] can't stat: %s", path);
        return false;
    }

    g_autoptr(GString) path_string = g_string_new(path);
    // remove leading path separator '/' for root directory
    if (strcmp(path_string->str, G_DIR_SEPARATOR_S) == 0) {
        g_string_erase(path_string, 0, 1);
    }

    g_autoptr(GTimer) timer = g_timer_new();

    DatabaseWalkContext walk_context = {
        .folders = folders,
        .files = files,
        .fanotify_monitor = fanotify_monitor,
        .inotify_monitor = inotify_monitor,
        .exclude_manager = exclude_manager,
        .path = path_string,
        .one_file_system = one_file_system,
        .timer = timer,
        .cancellable = cancellable,
        .status_cb = status_cb,
        .status_cb_data = status_cb_data,
        .root_device_id = root_st.st_dev,
        .file_handle_payload = 0,
    };

    const bool top_has_external_parent = parent != NULL;

    if (!parent) {
        parent = add_folder(&walk_context, path, strlen(path), path, root_st.st_mtime, NULL);
    }
    else {
        g_autofree char *name = g_path_get_basename(path);
        parent = add_folder(&walk_context, name, strlen(name), path, root_st.st_mtime, parent);
    }

    if (!parent) {
        return false;
    }

    uint32_t res = WALK_OK;
    // The parallel walk sums up folder sizes at the end, which only works when this scan owns the whole
    // tree up to its root. Rescans of a subfolder (linked into an existing tree) use the classic walk.
    if (num_threads > 1 && !top_has_external_parent) {
        g_debug("[db_scan] parallel scan with %u threads: %s", num_threads, path);
        res = db_scan_folder_parallel(&walk_context, parent, path, num_threads);
    }
    else {
        res = db_folder_scan_recursive(&walk_context, parent);
    }

    if (res == WALK_OK) {
        return true;
    }

    if (res == WALK_CANCEL) {
        g_debug("[db_scan] scan cancelled.");
    }
    else {
        g_warning("[db_scan] walk error: %d", res);
    }

    discard_scanned_entries(&walk_context, parent, top_has_external_parent);

    return false;
}
