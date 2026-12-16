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
#include <unistd.h>

enum {
    WALK_OK = 0,
    WALK_BADIO,
    WALK_CANCEL,
    // Quick rescan: a folder that looked unchanged turned out to be different, read it after all
    WALK_CHANGED,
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
    // Quick rescans only
    FsearchScanSnapshot *snapshot;
    GArray *device_reliability; // DeviceReliability, cache for fsearch_disk_utils_folder_times_reliable()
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

static const int stat_flags = AT_SYMLINK_NOFOLLOW
#ifdef AT_NO_AUTOMOUNT
                               | AT_NO_AUTOMOUNT
#endif
    ;

/*
 * Folder listings
 * ===============
 * For the sequential walk, i.e. spinning disks: a folder's entries are read first and then stat-ed in the order of
 * their inode numbers. Inode numbers roughly follow where the inodes are stored (ext4, XFS and btrfs; on NTFS they
 * are the MFT record numbers), so the inode tables get read more or less front to back instead of in name hash
 * order, which saves seeks in big folders. The parallel walk for SSDs doesn't do this, there it only costs time.
 */
typedef struct {
    ino_t ino;
    uint32_t name_offset;
    uint16_t name_len;
} FolderListEntry;

typedef struct {
    GArray *entries;
    GString *names; // NUL terminated names, one after the other
} FolderListing;

static void
folder_listing_init(FolderListing *listing) {
    listing->entries = g_array_new(FALSE, FALSE, sizeof(FolderListEntry));
    listing->names = g_string_sized_new(1024);
}

static void
folder_listing_clear(FolderListing *listing) {
    g_clear_pointer(&listing->entries, g_array_unref);
    if (listing->names) {
        g_string_free(listing->names, TRUE);
        listing->names = NULL;
    }
}

static inline const char *
folder_listing_get_name(FolderListing *listing, const FolderListEntry *entry) {
    return listing->names->str + entry->name_offset;
}

static int
compare_folder_list_entries(gconstpointer a, gconstpointer b) {
    const ino_t ino_a = ((const FolderListEntry *)a)->ino;
    const ino_t ino_b = ((const FolderListEntry *)b)->ino;
    return (ino_a > ino_b) - (ino_a < ino_b);
}

// Reads all entries of `dir` except "." and "..", sorted by inode number. Returns false if cancelled.
static bool
folder_listing_read(FolderListing *listing, DIR *dir, GCancellable *cancellable) {
    struct dirent *dent = NULL;
    while ((dent = readdir(dir))) {
        if (g_cancellable_is_cancelled(cancellable)) {
            return false;
        }
        if (!strcmp(dent->d_name, ".") || !strcmp(dent->d_name, "..")) {
            continue;
        }
        const size_t name_len = strlen(dent->d_name);
        if (name_len > UINT16_MAX) {
            g_warning("[db_scan] file name too long, skipping: \"%s\" (len: %zd)", dent->d_name, name_len);
            continue;
        }
        const FolderListEntry entry = {
            .ino = dent->d_ino,
            .name_offset = (uint32_t)listing->names->len,
            .name_len = (uint16_t)name_len,
        };
        g_string_append_len(listing->names, dent->d_name, (gssize)name_len);
        g_string_append_c(listing->names, '\0');
        g_array_append_val(listing->entries, entry);
    }
    g_array_sort(listing->entries, compare_folder_list_entries);
    return true;
}

/*
 * Quick rescans
 * =============
 * A snapshot holds what the previous scan found. A folder whose modification time is still the one from the
 * snapshot and whose change time (ctime: bumped by every create, delete or rename inside the folder, and unlike
 * the modification time not something programs can set back) is older than the previous scan still has the same
 * entries. Those are taken from the snapshot instead of being read and stat-ed again; only its subfolders get
 * stat-ed, to find changes further down. A walk over a mostly unchanged disk then costs one stat per folder
 * instead of one per file and folder, plus reading every folder.
 *
 * What it can't see: a file that got overwritten in place (same name, same folder) keeps its old size and date,
 * since that doesn't touch the folder. Files that were new or recently changed around the previous scan are
 * stat-ed again, which covers files that were still being written. File systems whose folder times can't be
 * trusted (FAT, exFAT, network shares, anything unknown) are always read in full.
 */
typedef struct {
    size_t name_offset;
    int64_t mtime;
    uint32_t first_child; // into FsearchScanSnapshot.children
    uint32_t num_children;
    uint32_t first_file; // into FsearchScanSnapshot.files
    uint32_t num_files;
    uint16_t name_len;
} SnapshotFolder;

typedef struct {
    size_t name_offset;
    int64_t size;
    int64_t mtime;
    uint16_t name_len;
} SnapshotFile;

struct FsearchScanSnapshot {
    SnapshotFolder *folders; // [0] is the root
    uint32_t num_folders;
    uint32_t *children; // folder indices, grouped by parent
    SnapshotFile *files; // grouped by parent
    uint32_t num_files;
    char *names;
    int64_t reference_time;

    uint32_t num_folders_reused;
    uint32_t num_folders_read;
};

static size_t
snapshot_copy_name(FsearchScanSnapshot *snapshot, size_t pos, FsearchDatabaseEntry *entry, uint16_t *name_len_out) {
    const uint16_t name_len = db_entry_get_name_len(entry);
    memcpy(snapshot->names + pos, db_entry_get_name_raw(entry), name_len);
    snapshot->names[pos + name_len] = '\0';
    *name_len_out = name_len;
    return pos + name_len + 1;
}

FsearchScanSnapshot *
fsearch_scan_snapshot_new(DynamicArray *folders, DynamicArray *files, int64_t reference_time) {
    const uint32_t num_folders = folders ? darray_get_num_items(folders) : 0;
    const uint32_t num_files = files ? darray_get_num_items(files) : 0;
    if (num_folders == 0) {
        return NULL;
    }

    g_autoptr(GHashTable) folder_indices = g_hash_table_new(g_direct_hash, g_direct_equal);
    size_t names_size = 0;
    for (uint32_t i = 0; i < num_folders; ++i) {
        FsearchDatabaseEntry *folder = darray_get_item(folders, i);
        g_hash_table_insert(folder_indices, folder, GUINT_TO_POINTER(i + 1));
        names_size += db_entry_get_name_len(folder) + 1;
    }

    // Parent of every folder and file, as folder index
    g_autofree uint32_t *folder_parents = g_new(uint32_t, num_folders);
    g_autofree uint32_t *file_parents = g_new(uint32_t, MAX(num_files, 1));
    g_autofree uint32_t *num_children = g_new0(uint32_t, num_folders);
    g_autofree uint32_t *num_files_in = g_new0(uint32_t, num_folders);

    folder_parents[0] = UINT32_MAX;
    for (uint32_t i = 1; i < num_folders; ++i) {
        const guint parent = GPOINTER_TO_UINT(
            g_hash_table_lookup(folder_indices, db_entry_get_parent(darray_get_item(folders, i))));
        if (parent == 0) {
            g_debug("[db_scan] snapshot: folder outside of the tree, not using it");
            return NULL;
        }
        folder_parents[i] = parent - 1;
        num_children[parent - 1]++;
    }
    FsearchDatabaseEntry *last_parent_entry = NULL;
    uint32_t last_parent = 0;
    for (uint32_t i = 0; i < num_files; ++i) {
        FsearchDatabaseEntry *file = darray_get_item(files, i);
        FsearchDatabaseEntry *parent_entry = db_entry_get_parent(file);
        if (parent_entry != last_parent_entry || !last_parent_entry) {
            const guint parent = GPOINTER_TO_UINT(g_hash_table_lookup(folder_indices, parent_entry));
            if (parent == 0) {
                g_debug("[db_scan] snapshot: file outside of the tree, not using it");
                return NULL;
            }
            last_parent_entry = parent_entry;
            last_parent = parent - 1;
        }
        file_parents[i] = last_parent;
        num_files_in[last_parent]++;
        names_size += db_entry_get_name_len(file) + 1;
    }

    FsearchScanSnapshot *snapshot = g_new0(FsearchScanSnapshot, 1);
    snapshot->num_folders = num_folders;
    snapshot->num_files = num_files;
    snapshot->reference_time = reference_time;
    snapshot->folders = g_new0(SnapshotFolder, num_folders);
    snapshot->children = g_new(uint32_t, num_folders);
    snapshot->files = g_new(SnapshotFile, MAX(num_files, 1));
    snapshot->names = g_malloc(MAX(names_size, 1));

    // Lay out the children and files of every folder one after the other
    uint32_t next_child = 0;
    uint32_t next_file = 0;
    for (uint32_t i = 0; i < num_folders; ++i) {
        snapshot->folders[i].first_child = next_child;
        snapshot->folders[i].first_file = next_file;
        next_child += num_children[i];
        next_file += num_files_in[i];
    }

    size_t name_pos = 0;
    for (uint32_t i = 0; i < num_folders; ++i) {
        FsearchDatabaseEntry *folder = darray_get_item(folders, i);
        SnapshotFolder *snapshot_folder = &snapshot->folders[i];
        snapshot_folder->name_offset = name_pos;
        name_pos = snapshot_copy_name(snapshot, name_pos, folder, &snapshot_folder->name_len);
        snapshot_folder->mtime = db_entry_get_mtime(folder);
        if (i > 0) {
            SnapshotFolder *parent = &snapshot->folders[folder_parents[i]];
            snapshot->children[parent->first_child + parent->num_children++] = i;
        }
    }
    for (uint32_t i = 0; i < num_files; ++i) {
        FsearchDatabaseEntry *file = darray_get_item(files, i);
        SnapshotFolder *parent = &snapshot->folders[file_parents[i]];
        SnapshotFile *snapshot_file = &snapshot->files[parent->first_file + parent->num_files++];
        snapshot_file->name_offset = name_pos;
        name_pos = snapshot_copy_name(snapshot, name_pos, file, &snapshot_file->name_len);
        snapshot_file->size = db_entry_get_size(file);
        snapshot_file->mtime = db_entry_get_mtime(file);
    }

    return snapshot;
}

void
fsearch_scan_snapshot_free(FsearchScanSnapshot *snapshot) {
    if (!snapshot) {
        return;
    }
    g_clear_pointer(&snapshot->folders, g_free);
    g_clear_pointer(&snapshot->children, g_free);
    g_clear_pointer(&snapshot->files, g_free);
    g_clear_pointer(&snapshot->names, g_free);
    g_free(snapshot);
}

void
fsearch_scan_snapshot_get_stats(FsearchScanSnapshot *snapshot, uint32_t *num_folders_reused, uint32_t *num_folders_read) {
    g_return_if_fail(snapshot);
    if (num_folders_reused) {
        *num_folders_reused = snapshot->num_folders_reused;
    }
    if (num_folders_read) {
        *num_folders_read = snapshot->num_folders_read;
    }
}

/*
 * Sequential walk
 * ===============
 * One folder at a time, depth first: all entries of a folder are stat-ed (in inode order) before going down into
 * its subfolders (in inode order as well). Also does quick rescans, when there's a snapshot.
 */
typedef struct {
    const char *name; // points into the parent's listing or the snapshot
    uint16_t name_len;
    FsearchDatabaseEntry *folder;
    int64_t snapshot_idx; // -1 if the previous scan didn't have this folder
    ino_t ino;
    dev_t dev;
    nlink_t nlink;
    time_t mtime;
    time_t ctime;
} SubfolderJob;

typedef struct {
    dev_t dev;
    bool times_reliable;
    bool link_count_reliable;
} DeviceReliability;

static int
compare_subfolder_jobs(gconstpointer a, gconstpointer b) {
    const ino_t ino_a = ((const SubfolderJob *)a)->ino;
    const ino_t ino_b = ((const SubfolderJob *)b)->ino;
    return (ino_a > ino_b) - (ino_a < ino_b);
}

static void
walk_report_progress_sequential(DatabaseWalkContext *walk_context) {
    if (g_timer_elapsed(walk_context->timer, NULL) > 0.1) {
        if (walk_context->status_cb) {
            walk_context->status_cb(walk_context->path->str, walk_context->status_cb_data);
        }
        g_timer_start(walk_context->timer);
    }
}

static const DeviceReliability *
walk_get_device_reliability(DatabaseWalkContext *walk_context, int fd, dev_t dev) {
    if (!walk_context->device_reliability) {
        walk_context->device_reliability = g_array_new(FALSE, FALSE, sizeof(DeviceReliability));
    }
    for (guint i = 0; i < walk_context->device_reliability->len; ++i) {
        const DeviceReliability *known = &g_array_index(walk_context->device_reliability, DeviceReliability, i);
        if (known->dev == dev) {
            return known;
        }
    }
    const DeviceReliability entry = {
        .dev = dev,
        .times_reliable = fsearch_disk_utils_folder_times_reliable(fd, dev),
        .link_count_reliable = fsearch_disk_utils_folder_link_count_reliable(fd),
    };
    g_debug("[db_scan] quick rescan: folder times on device %u:%u %s",
            major(dev),
            minor(dev),
            entry.times_reliable ? "can be trusted" : "can't be trusted, reading every folder");
    g_array_append_val(walk_context->device_reliability, entry);
    return &g_array_index(walk_context->device_reliability, DeviceReliability, walk_context->device_reliability->len - 1);
}

static int
walk_folder(DatabaseWalkContext *walk_context, int parent_fd, const SubfolderJob *job, bool is_top);

// Reads the folder and stats everything in it
static int
walk_folder_read(DatabaseWalkContext *walk_context, int parent_fd, const SubfolderJob *job, bool is_top) {
    GString *path = walk_context->path;
    // `path` ends with a separator
    const gsize path_len = path->len;

    const int fd = is_top ? open(path->str, O_RDONLY | O_DIRECTORY | O_CLOEXEC)
                          : openat(parent_fd, job->name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        g_debug("[db_scan] failed to open directory: %s", path->str);
        return WALK_BADIO;
    }
    DIR *dir = fdopendir(fd);
    if (!dir) {
        g_debug("[db_scan] failed to open directory: %s", path->str);
        close(fd);
        return WALK_BADIO;
    }
    if (walk_context->snapshot) {
        walk_context->snapshot->num_folders_read++;
    }

    walk_report_progress_sequential(walk_context);

    FolderListing listing;
    folder_listing_init(&listing);
    if (!folder_listing_read(&listing, dir, walk_context->cancellable)) {
        folder_listing_clear(&listing);
        g_clear_pointer(&dir, closedir);
        return WALK_CANCEL;
    }

    // The subfolders the previous scan found here, by name, so changes further down can still be found quickly
    g_autoptr(GHashTable) known_subfolders = NULL;
    FsearchScanSnapshot *snapshot = walk_context->snapshot;
    if (snapshot && job->snapshot_idx >= 0) {
        const SnapshotFolder *snapshot_folder = &snapshot->folders[job->snapshot_idx];
        if (snapshot_folder->num_children > 0) {
            known_subfolders = g_hash_table_new(g_str_hash, g_str_equal);
            for (uint32_t i = 0; i < snapshot_folder->num_children; ++i) {
                const uint32_t child_idx = snapshot->children[snapshot_folder->first_child + i];
                g_hash_table_insert(known_subfolders,
                                    snapshot->names + snapshot->folders[child_idx].name_offset,
                                    GUINT_TO_POINTER(child_idx + 1));
            }
        }
    }

    g_autoptr(GArray) subfolders = g_array_new(FALSE, FALSE, sizeof(SubfolderJob));
    const int dir_fd = dirfd(dir);
    int res = WALK_OK;
    for (guint i = 0; i < listing.entries->len; ++i) {
        if (g_cancellable_is_cancelled(walk_context->cancellable)) {
            g_debug("[db_scan] cancelled");
            res = WALK_CANCEL;
            break;
        }
        const FolderListEntry *entry = &g_array_index(listing.entries, FolderListEntry, i);
        const char *name = folder_listing_get_name(&listing, entry);

        // create full path of file/folder
        g_string_truncate(path, path_len);
        g_string_append_len(path, name, entry->name_len);

        struct stat st;
        if (fstatat(dir_fd, name, &st, stat_flags)) {
            g_debug("[db_scan] can't stat: %s", path->str);
            continue;
        }

        if (walk_context->one_file_system && walk_context->root_device_id != st.st_dev) {
            g_debug("[db_scan] different filesystem, skipping: %s", path->str);
            continue;
        }

        const bool is_dir = S_ISDIR(st.st_mode);
        if (fsearch_database_exclude_manager_excludes(walk_context->exclude_manager, path->str, name, is_dir)) {
            g_debug("[db_scan] excluded: %s", path->str);
            continue;
        }

        if (is_dir) {
            FsearchDatabaseEntry *folder = add_folder(walk_context, name, entry->name_len, path->str, st.st_mtime, job->folder);
            if (!folder) {
                continue;
            }
            SubfolderJob subfolder = {
                .name = name,
                .name_len = entry->name_len,
                .folder = folder,
                .snapshot_idx = -1,
                .ino = st.st_ino,
                .dev = st.st_dev,
                .nlink = st.st_nlink,
                .mtime = st.st_mtime,
                .ctime = st.st_ctime,
            };
            if (known_subfolders) {
                const guint child_idx = GPOINTER_TO_UINT(g_hash_table_lookup(known_subfolders, name));
                if (child_idx > 0) {
                    subfolder.snapshot_idx = child_idx - 1;
                }
            }
            g_array_append_val(subfolders, subfolder);
        }
        else {
            add_file(walk_context, name, entry->name_len, st.st_size, st.st_mtime, job->folder);
        }
    }

    // `subfolders` is in inode order already
    for (guint i = 0; i < subfolders->len && res == WALK_OK; ++i) {
        const SubfolderJob *subfolder = &g_array_index(subfolders, SubfolderJob, i);
        g_string_truncate(path, path_len);
        g_string_append_len(path, subfolder->name, subfolder->name_len);
        if (walk_folder(walk_context, dir_fd, subfolder, false) == WALK_CANCEL) {
            res = WALK_CANCEL;
        }
    }

    folder_listing_clear(&listing);
    g_clear_pointer(&dir, closedir);
    return res;
}

typedef struct {
    uint32_t file_idx;
    off_t size;
    time_t mtime;
} RefreshedFile;

// Quick rescan of a folder that looks unchanged: takes its entries from the snapshot. Checks everything first and
// returns WALK_CHANGED, before adding anything, if the folder turns out to be different after all.
static int
walk_folder_reuse(DatabaseWalkContext *walk_context, int parent_fd, const SubfolderJob *job) {
    FsearchScanSnapshot *snapshot = walk_context->snapshot;
    const SnapshotFolder *snapshot_folder = &snapshot->folders[job->snapshot_idx];
    GString *path = walk_context->path;
    const gsize path_len = path->len;

    // O_PATH: no need to open the folder for reading (and no open/close round trip on FUSE file systems)
    const int fd = openat(parent_fd, job->name, O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return WALK_CHANGED;
    }
    const DeviceReliability *device = walk_get_device_reliability(walk_context, fd, job->dev);
    if (!device->times_reliable) {
        close(fd);
        return WALK_CHANGED;
    }
    // Staying on one file system: a subfolder that had a drive mounted on it was left out of the snapshot. Once
    // the drive is gone, the folder underneath belongs in the index, and nothing about this folder changed except
    // that it now has a subfolder we don't know. Its link count (2 plus its number of subfolders) shows that, on
    // file systems that keep it. Subfolders left out by exclude rules make it differ too, which only costs a read.
    if (walk_context->one_file_system
        && (!device->link_count_reliable || job->nlink != 2 + (nlink_t)snapshot_folder->num_children)) {
        close(fd);
        return WALK_CHANGED;
    }

    g_autoptr(GArray) subfolders = g_array_sized_new(FALSE, FALSE, sizeof(SubfolderJob), snapshot_folder->num_children);
    for (uint32_t i = 0; i < snapshot_folder->num_children; ++i) {
        const uint32_t child_idx = snapshot->children[snapshot_folder->first_child + i];
        const SnapshotFolder *child = &snapshot->folders[child_idx];
        const char *name = snapshot->names + child->name_offset;
        struct stat st;
        if (fstatat(fd, name, &st, stat_flags) || !S_ISDIR(st.st_mode)
            || (walk_context->one_file_system && st.st_dev != walk_context->root_device_id)) {
            close(fd);
            return WALK_CHANGED;
        }
        const SubfolderJob subfolder = {
            .name = name,
            .name_len = child->name_len,
            .snapshot_idx = child_idx,
            .ino = st.st_ino,
            .dev = st.st_dev,
            .nlink = st.st_nlink,
            .mtime = st.st_mtime,
            .ctime = st.st_ctime,
        };
        g_array_append_val(subfolders, subfolder);
    }

    // Files that were new or changed around the previous scan may have been written to since then
    g_autoptr(GArray) refreshed = g_array_new(FALSE, FALSE, sizeof(RefreshedFile));
    for (uint32_t i = 0; i < snapshot_folder->num_files; ++i) {
        const uint32_t file_idx = snapshot_folder->first_file + i;
        const SnapshotFile *file = &snapshot->files[file_idx];
        if (file->mtime < snapshot->reference_time) {
            continue;
        }
        struct stat st;
        if (fstatat(fd, snapshot->names + file->name_offset, &st, stat_flags) || S_ISDIR(st.st_mode)) {
            close(fd);
            return WALK_CHANGED;
        }
        const RefreshedFile refreshed_file = {.file_idx = file_idx, .size = st.st_size, .mtime = st.st_mtime};
        g_array_append_val(refreshed, refreshed_file);
    }

    if (g_cancellable_is_cancelled(walk_context->cancellable)) {
        close(fd);
        return WALK_CANCEL;
    }

    snapshot->num_folders_reused++;
    walk_report_progress_sequential(walk_context);

    guint next_refreshed = 0;
    for (uint32_t i = 0; i < snapshot_folder->num_files; ++i) {
        const uint32_t file_idx = snapshot_folder->first_file + i;
        const SnapshotFile *file = &snapshot->files[file_idx];
        off_t size = file->size;
        time_t mtime = file->mtime;
        if (next_refreshed < refreshed->len) {
            const RefreshedFile *refreshed_file = &g_array_index(refreshed, RefreshedFile, next_refreshed);
            if (refreshed_file->file_idx == file_idx) {
                size = refreshed_file->size;
                mtime = refreshed_file->mtime;
                next_refreshed++;
            }
        }
        add_file(walk_context, snapshot->names + file->name_offset, file->name_len, size, mtime, job->folder);
    }

    g_array_sort(subfolders, compare_subfolder_jobs);
    for (guint i = 0; i < subfolders->len; ++i) {
        SubfolderJob *subfolder = &g_array_index(subfolders, SubfolderJob, i);
        g_string_truncate(path, path_len);
        g_string_append_len(path, subfolder->name, subfolder->name_len);
        subfolder->folder = add_folder(walk_context, subfolder->name, subfolder->name_len, path->str, subfolder->mtime, job->folder);
    }

    int res = WALK_OK;
    for (guint i = 0; i < subfolders->len && res == WALK_OK; ++i) {
        const SubfolderJob *subfolder = &g_array_index(subfolders, SubfolderJob, i);
        if (!subfolder->folder) {
            continue;
        }
        g_string_truncate(path, path_len);
        g_string_append_len(path, subfolder->name, subfolder->name_len);
        if (walk_folder(walk_context, fd, subfolder, false) == WALK_CANCEL) {
            res = WALK_CANCEL;
        }
    }
    close(fd);
    return res;
}

// Walks the folder of `job`, whose entry already exists. `walk_context->path` holds its path (without a
// separator at the end). The top folder of a scan is opened by that path, everything else relative to
// `parent_fd`, the parent folder.
static int
walk_folder(DatabaseWalkContext *walk_context, int parent_fd, const SubfolderJob *job, bool is_top) {
    if (g_cancellable_is_cancelled(walk_context->cancellable)) {
        g_debug("[db_scan] cancelled");
        return WALK_CANCEL;
    }

    GString *path = walk_context->path;
    g_string_append_c(path, G_DIR_SEPARATOR);
    const gsize path_len = path->len;

    // The top folder is always read: that's cheap and spares us special cases (a symlink as include, ...)
    FsearchScanSnapshot *snapshot = walk_context->snapshot;
    if (snapshot && !is_top && job->snapshot_idx >= 0) {
        const SnapshotFolder *snapshot_folder = &snapshot->folders[job->snapshot_idx];
        if (job->mtime == snapshot_folder->mtime && job->ctime < snapshot->reference_time) {
            const int res = walk_folder_reuse(walk_context, parent_fd, job);
            if (res != WALK_CHANGED) {
                return res;
            }
            g_string_truncate(path, path_len);
        }
    }
    return walk_folder_read(walk_context, parent_fd, job, is_top);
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
               FsearchScanSnapshot *snapshot,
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

    int res = WALK_OK;
    if (snapshot && !top_has_external_parent) {
        // Quick rescan. Mostly stats folders, which needs no parallel walk.
        walk_context.snapshot = snapshot;
        snapshot->num_folders_reused = 0;
        snapshot->num_folders_read = 0;
        const SubfolderJob top = {.folder = parent, .snapshot_idx = 0};
        res = walk_folder(&walk_context, AT_FDCWD, &top, true);
        g_debug("[db_scan] quick rescan of %s: %u folders unchanged, %u folders read",
                path,
                snapshot->num_folders_reused,
                snapshot->num_folders_read);
    }
    // The parallel walk sums up folder sizes at the end, which only works when this scan owns the whole
    // tree up to its root. Rescans of a subfolder (linked into an existing tree) use the sequential walk.
    else if (num_threads > 1 && !top_has_external_parent) {
        g_debug("[db_scan] parallel scan with %u threads: %s", num_threads, path);
        res = db_scan_folder_parallel(&walk_context, parent, path, num_threads);
    }
    else {
        const SubfolderJob top = {.folder = parent, .snapshot_idx = -1};
        res = walk_folder(&walk_context, AT_FDCWD, &top, true);
    }
    g_clear_pointer(&walk_context.device_reliability, g_array_unref);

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
