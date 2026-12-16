#define G_LOG_DOMAIN "fsearch-drives"

#include "fsearch_drives.h"

#include <gio/gunixmounts.h>
#include <string.h>

bool
fsearch_drives_is_mount_candidate(const FsearchDriveInfo *info) {
    g_return_val_if_fail(info, false);
    return info->can_mount && !info->is_mounted && info->should_automount;
}

typedef struct {
    guint pending;
    uint32_t num_candidates;
    uint32_t num_mounted;
    GPtrArray *errors;
} MountAllData;

static void
mount_all_data_free(MountAllData *data) {
    g_clear_pointer(&data->errors, g_ptr_array_unref);
    g_free(data);
}

static void
mount_all_one_done(GTask *task) {
    MountAllData *data = g_task_get_task_data(task);
    g_assert(data->pending > 0);
    if (--data->pending == 0) {
        g_task_return_boolean(task, TRUE);
    }
}

static void
on_volume_mounted(GObject *source, GAsyncResult *result, gpointer user_data) {
    g_autoptr(GTask) task = user_data;
    MountAllData *data = g_task_get_task_data(task);
    GVolume *volume = G_VOLUME(source);

    g_autoptr(GError) error = NULL;
    g_autofree char *name = g_volume_get_name(volume);
    if (g_volume_mount_finish(volume, result, &error)) {
        g_debug("mounted: %s", name);
        data->num_mounted++;
    }
    else if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_FAILED_HANDLED)
             || g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        // The user cancelled a password prompt, or was already told what went wrong
        g_debug("not mounted: %s: %s", name, error->message);
    }
    else {
        g_debug("failed to mount %s: %s", name, error->message);
        g_ptr_array_add(data->errors, g_strdup_printf("%s: %s", name, error->message));
    }
    mount_all_one_done(task);
}

void
fsearch_drives_mount_all(FsearchDrivesMountOperationFunc make_operation,
                         gpointer make_operation_data,
                         GCancellable *cancellable,
                         GAsyncReadyCallback callback,
                         gpointer user_data) {
    g_autoptr(GTask) task = g_task_new(NULL, cancellable, callback, user_data);
    MountAllData *data = g_new0(MountAllData, 1);
    data->errors = g_ptr_array_new_with_free_func(g_free);
    g_task_set_task_data(task, data, (GDestroyNotify)mount_all_data_free);

    // Held until all mounts have been started, so the task can't finish in between
    data->pending = 1;

    g_autoptr(GVolumeMonitor) monitor = g_volume_monitor_get();
    GList *volumes = g_volume_monitor_get_volumes(monitor);
    for (GList *l = volumes; l != NULL; l = l->next) {
        GVolume *volume = G_VOLUME(l->data);
        g_autoptr(GMount) mount = g_volume_get_mount(volume);
        const FsearchDriveInfo info = {
            .can_mount = g_volume_can_mount(volume),
            .is_mounted = mount != NULL,
            .should_automount = g_volume_should_automount(volume),
        };
        if (!fsearch_drives_is_mount_candidate(&info)) {
            continue;
        }
        g_autofree char *name = g_volume_get_name(volume);
        g_debug("mounting: %s", name);

        data->num_candidates++;
        data->pending++;
        g_autoptr(GMountOperation) operation = make_operation ? make_operation(make_operation_data) : NULL;
        g_volume_mount(volume, G_MOUNT_MOUNT_NONE, operation, cancellable, on_volume_mounted, g_object_ref(task));
    }
    g_list_free_full(volumes, g_object_unref);

    mount_all_one_done(task);
}

void
fsearch_drives_mount_all_finish(GAsyncResult *result,
                                uint32_t *num_candidates,
                                uint32_t *num_mounted,
                                GPtrArray **errors) {
    g_return_if_fail(G_IS_TASK(result));
    GTask *task = G_TASK(result);
    MountAllData *data = g_task_get_task_data(task);
    g_task_propagate_boolean(task, NULL);
    if (num_candidates) {
        *num_candidates = data->num_candidates;
    }
    if (num_mounted) {
        *num_mounted = data->num_mounted;
    }
    if (errors) {
        *errors = g_ptr_array_ref(data->errors);
    }
}

// Whether `path` is `dir` or somewhere below it
static bool
path_is_at_or_below(const char *path, const char *dir) {
    if (g_strcmp0(dir, "/") == 0) {
        return path[0] == '/';
    }
    const size_t dir_len = strlen(dir);
    if (dir_len > 1 && dir[dir_len - 1] == '/') {
        // Ignore a separator at the end
        return strncmp(path, dir, dir_len - 1) == 0 && (path[dir_len - 1] == '/' || path[dir_len - 1] == '\0');
    }
    return strncmp(path, dir, dir_len) == 0 && (path[dir_len] == '/' || path[dir_len] == '\0');
}

bool
fsearch_drives_mount_affects_folder(const char *mount_path, const char *include_path, bool one_file_system) {
    g_return_val_if_fail(mount_path, false);
    g_return_val_if_fail(include_path, false);

    // The folder is on the drive (or is where it gets mounted)
    if (path_is_at_or_below(include_path, mount_path)) {
        return true;
    }
    // The drive gets mounted inside the folder
    return !one_file_system && path_is_at_or_below(mount_path, include_path);
}

GHashTable *
fsearch_drives_get_mount_paths(void) {
    GHashTable *paths = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    GList *mounts = g_unix_mounts_get(NULL);
    for (GList *l = mounts; l != NULL; l = l->next) {
        GUnixMountEntry *entry = l->data;
        const char *device = g_unix_mount_get_device_path(entry);
        const char *fs_type = g_unix_mount_get_fs_type(entry);
        if (!device || !g_str_has_prefix(device, "/dev/") || g_unix_mount_is_system_internal(entry)
            || g_strcmp0(fs_type, "squashfs") == 0) {
            continue;
        }
        g_hash_table_add(paths, g_strdup(g_unix_mount_get_mount_path(entry)));
    }
    g_list_free_full(mounts, (GDestroyNotify)g_unix_mount_free);
    return paths;
}
