#pragma once

#include <gio/gio.h>
#include <stdbool.h>
#include <stdint.h>

// Mounting drives the way the desktop does when they get plugged in.
//
// Linux desktops mount a USB drive when it gets plugged in, but drives that were already connected when the
// computer started stay unmounted until someone clicks them in the file manager. Until then FSearch can't see
// what's on them.

// What we need to know about a volume to decide whether to mount it
typedef struct {
    bool can_mount;
    bool is_mounted;
    // What the desktop would mount when it gets plugged in: USB and FireWire drives, memory cards. Not internal
    // disks (those need an administrator password and are often another system's partitions).
    bool should_automount;
} FsearchDriveInfo;

bool
fsearch_drives_is_mount_candidate(const FsearchDriveInfo *info);

// Returns a new mount operation (e.g. a GtkMountOperation) to ask the user for passwords, one per drive
typedef GMountOperation *(*FsearchDrivesMountOperationFunc)(gpointer user_data);

// Mounts all candidates. With `make_operation`, the user gets asked for passwords (encrypted drives) where
// needed; without one, drives that need a password are left alone.
void
fsearch_drives_mount_all(FsearchDrivesMountOperationFunc make_operation,
                         gpointer make_operation_data,
                         GCancellable *cancellable,
                         GAsyncReadyCallback callback,
                         gpointer user_data);

// `num_candidates`: drives it tried to mount, `num_mounted`: how many of them are mounted now. `errors`: one
// "drive name: message" string per drive that failed (not for ones where the user cancelled a password prompt).
void
fsearch_drives_mount_all_finish(GAsyncResult *result,
                                uint32_t *num_candidates,
                                uint32_t *num_mounted,
                                GPtrArray **errors);

// Whether mounting or unmounting something at `mount_path` changes what's in the folder `include_path`: the
// folder is on that drive, or the drive is mounted somewhere below it (unless the folder stays on one file system).
bool
fsearch_drives_mount_affects_folder(const char *mount_path, const char *include_path, bool one_file_system);

// Paths of the mounted drives that matter for indexing: backed by a device, not system internal (like /proc or
// /sys) and not a snap package
GHashTable *
fsearch_drives_get_mount_paths(void);
