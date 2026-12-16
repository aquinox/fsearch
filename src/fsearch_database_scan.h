#pragma once

#include "fsearch_database_exclude_manager.h"
#include "fsearch_folder_monitor_fanotify.h"
#include "fsearch_folder_monitor_inotify.h"

// The folders and files a previous scan of a folder found. A quick rescan uses it to skip the folders that
// haven't changed since.
typedef struct FsearchScanSnapshot FsearchScanSnapshot;

// `folders` must start with the root folder of the previous scan, followed by all folders below it, and `files`
// must hold all files below it. Folders whose change time (ctime) is at or after `reference_time` get read
// again; pass the start time of the previous scan, minus a margin for clock differences. Copies everything it
// needs, so the entries may change or go away afterwards. Returns NULL if the entries don't form one tree.
FsearchScanSnapshot *
fsearch_scan_snapshot_new(DynamicArray *folders, DynamicArray *files, int64_t reference_time);

void
fsearch_scan_snapshot_free(FsearchScanSnapshot *snapshot);

// After a quick rescan: how many folders were taken over unchanged and how many had to be read
void
fsearch_scan_snapshot_get_stats(FsearchScanSnapshot *snapshot, uint32_t *num_folders_reused, uint32_t *num_folders_read);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(FsearchScanSnapshot, fsearch_scan_snapshot_free)

// Scans `path`. With a `snapshot` of a previous scan of `path` (and no `parent`), folders that haven't changed
// since are taken from the snapshot instead of being read again (a quick rescan).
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
               gpointer status_cb_data);
