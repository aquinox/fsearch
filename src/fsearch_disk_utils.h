#pragma once

#include <glib.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

G_BEGIN_DECLS

typedef struct {
    // Identifies the physical disk (the whole disk, not the partition). Scans of folders on different disks
    // can run at the same time without slowing each other down. Falls back to the file system's device id.
    dev_t disk_id;
    // Spinning disks (and anything we can't identify) are scanned one folder at a time, since parallel
    // directory reads on a single spinning disk mostly add seeks.
    bool rotational;
    // Whether the disk could be identified through sysfs
    bool known;
} FsearchDiskInfo;

// Information about the disk that holds the file system with device id `dev` (st_dev of a file on it)
FsearchDiskInfo
fsearch_disk_info_for_device(dev_t dev);

// Same, for the file system the given path lives on. Returns false if the path can't be accessed.
bool
fsearch_disk_info_for_path(const char *path, FsearchDiskInfo *info_out);

// Whether another file system is mounted somewhere below `path`, i.e. a scan of `path` can cross into it
bool
fsearch_disk_utils_path_has_mounts_below(const char *path);

// Number of threads for scanning a single non-rotational disk
uint32_t
fsearch_disk_utils_get_num_scan_threads(void);

G_END_DECLS
