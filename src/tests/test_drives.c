/*
 * Which drives "Mount All Drives" mounts, and which folders get rescanned when a drive gets mounted or unmounted.
 */

#include <fsearch_drives.h>
#include <glib.h>

static void
test_mount_candidates(void) {
    // External drive that isn't mounted: yes
    FsearchDriveInfo info = {.can_mount = true, .is_mounted = false, .should_automount = true};
    g_assert_true(fsearch_drives_is_mount_candidate(&info));

    // Mounted already
    info = (FsearchDriveInfo){.can_mount = true, .is_mounted = true, .should_automount = true};
    g_assert_false(fsearch_drives_is_mount_candidate(&info));

    // Internal disk (another system's partitions, needs an administrator password): no
    info = (FsearchDriveInfo){.can_mount = true, .is_mounted = false, .should_automount = false};
    g_assert_false(fsearch_drives_is_mount_candidate(&info));

    // Can't be mounted (e.g. an empty card reader)
    info = (FsearchDriveInfo){.can_mount = false, .is_mounted = false, .should_automount = true};
    g_assert_false(fsearch_drives_is_mount_candidate(&info));
}

static void
test_mount_affects_folder(void) {
    // A drive mounted below the folder
    g_assert_true(fsearch_drives_mount_affects_folder("/media/john/Footage", "/", false));
    g_assert_true(fsearch_drives_mount_affects_folder("/media/john/Footage", "/media", false));
    g_assert_true(fsearch_drives_mount_affects_folder("/media/john/Footage", "/media/", false));
    // ... unless the folder stays on one file system
    g_assert_false(fsearch_drives_mount_affects_folder("/media/john/Footage", "/", true));

    // The folder is the drive, or on it: always
    g_assert_true(fsearch_drives_mount_affects_folder("/media/john/Footage", "/media/john/Footage", true));
    g_assert_true(fsearch_drives_mount_affects_folder("/media/john/Footage", "/media/john/Footage/", false));
    g_assert_true(fsearch_drives_mount_affects_folder("/media/john/Footage", "/media/john/Footage/2026/Ecuador", true));

    // Similar names aren't the same folder
    g_assert_false(fsearch_drives_mount_affects_folder("/media/john/Footage", "/media/john/Footage2", false));
    g_assert_false(fsearch_drives_mount_affects_folder("/media/john/Footage2", "/media/john/Footage", false));
    // Unrelated
    g_assert_false(fsearch_drives_mount_affects_folder("/media/john/Footage", "/home/john", false));
}

static void
test_mount_paths(void) {
    g_autoptr(GHashTable) paths = fsearch_drives_get_mount_paths();
    g_assert_nonnull(paths);
    // Never the system's own pseudo file systems
    g_assert_false(g_hash_table_contains(paths, "/proc"));
    g_assert_false(g_hash_table_contains(paths, "/sys"));
    g_assert_false(g_hash_table_contains(paths, "/dev"));
}

int
main(int argc, char *argv[]) {
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/FSearch/drives/mount_candidates", test_mount_candidates);
    g_test_add_func("/FSearch/drives/mount_affects_folder", test_mount_affects_folder);
    g_test_add_func("/FSearch/drives/mount_paths", test_mount_paths);
    return g_test_run();
}
