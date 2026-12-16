#define G_LOG_DOMAIN "fsearch-disk-utils"

#include "fsearch_disk_utils.h"

#include <gio/gio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>

static bool
read_sysfs_int(const char *path, int *value_out) {
    g_autofree char *contents = NULL;
    if (!g_file_get_contents(path, &contents, NULL, NULL)) {
        return false;
    }
    *value_out = (int)strtol(contents, NULL, 10);
    return true;
}

static bool
read_sysfs_dev(const char *path, dev_t *dev_out) {
    g_autofree char *contents = NULL;
    if (!g_file_get_contents(path, &contents, NULL, NULL)) {
        return false;
    }
    unsigned int maj = 0;
    unsigned int min = 0;
    if (sscanf(contents, "%u:%u", &maj, &min) != 2) {
        return false;
    }
    *dev_out = makedev(maj, min);
    return true;
}

// Looks up a block device in sysfs. Partitions are resolved to their disk, since the disk is what
// determines both the rotational flag and whether two scans compete for the same hardware.
static bool
disk_info_from_sysfs(dev_t dev, FsearchDiskInfo *info) {
    g_autofree char *link = g_strdup_printf("/sys/dev/block/%u:%u", major(dev), minor(dev));
    g_autofree char *resolved = realpath(link, NULL);
    if (!resolved) {
        return false;
    }

    g_autofree char *disk_dir = NULL;
    g_autofree char *partition_file = g_build_filename(resolved, "partition", NULL);
    if (g_file_test(partition_file, G_FILE_TEST_EXISTS)) {
        disk_dir = g_path_get_dirname(resolved);
    }
    else {
        disk_dir = g_strdup(resolved);
    }

    g_autofree char *rotational_file = g_build_filename(disk_dir, "queue", "rotational", NULL);
    int rotational = 1;
    if (!read_sysfs_int(rotational_file, &rotational)) {
        return false;
    }

    g_autofree char *dev_file = g_build_filename(disk_dir, "dev", NULL);
    dev_t disk_id = dev;
    if (!read_sysfs_dev(dev_file, &disk_id)) {
        disk_id = dev;
    }

    info->disk_id = disk_id;
    info->rotational = rotational != 0;
    info->known = true;
    return true;
}

// File systems like btrfs or FUSE (e.g. ntfs-3g) report an anonymous device id. The mount table tells
// which block device actually backs them.
static bool
backing_block_device_from_mountinfo(dev_t dev, dev_t *block_dev_out) {
    g_autofree char *contents = NULL;
    if (!g_file_get_contents("/proc/self/mountinfo", &contents, NULL, NULL)) {
        return false;
    }
    g_auto(GStrv) lines = g_strsplit(contents, "\n", -1);
    for (guint i = 0; lines[i]; ++i) {
        // Format: id parent major:minor root mount_point options [optional fields...] - fstype source super_options
        unsigned int maj = 0;
        unsigned int min = 0;
        if (sscanf(lines[i], "%*u %*u %u:%u", &maj, &min) != 2) {
            continue;
        }
        if (makedev(maj, min) != dev) {
            continue;
        }
        const char *separator = strstr(lines[i], " - ");
        if (!separator) {
            continue;
        }
        char fstype[256] = "";
        char source[4096] = "";
        if (sscanf(separator + 3, "%255s %4095s", fstype, source) != 2) {
            continue;
        }
        if (!g_str_has_prefix(source, "/dev/")) {
            continue;
        }
        struct stat st;
        if (stat(source, &st) == 0 && S_ISBLK(st.st_mode)) {
            *block_dev_out = st.st_rdev;
            return true;
        }
    }
    return false;
}

FsearchDiskInfo
fsearch_disk_info_for_device(dev_t dev) {
    FsearchDiskInfo info = {.disk_id = dev, .rotational = true, .known = false};
    if (!disk_info_from_sysfs(dev, &info)) {
        dev_t block_dev = 0;
        if (!backing_block_device_from_mountinfo(dev, &block_dev) || !disk_info_from_sysfs(block_dev, &info)) {
            // Unknown: treat it like a spinning disk, i.e. scan it the classic way, one folder at a time
            info.disk_id = dev;
            info.rotational = true;
            info.known = false;
        }
    }
    // Some USB-SATA bridges and virtual disks report SSDs as rotational. This lets users (and benchmarks)
    // override the detection.
    const char *assume = g_getenv("FSEARCH_SCAN_ASSUME_NONROTATIONAL");
    if (assume && g_strcmp0(assume, "1") == 0) {
        info.rotational = false;
    }
    return info;
}

bool
fsearch_disk_info_for_path(const char *path, FsearchDiskInfo *info_out) {
    g_return_val_if_fail(path, false);
    g_return_val_if_fail(info_out, false);
    struct stat st;
    if (stat(path, &st) != 0) {
        return false;
    }
    *info_out = fsearch_disk_info_for_device(st.st_dev);
    return true;
}

uint32_t
fsearch_disk_utils_get_num_scan_threads(void) {
    const char *override = g_getenv("FSEARCH_SCAN_THREADS");
    if (override) {
        const long n = strtol(override, NULL, 10);
        if (n >= 1 && n <= 64) {
            return (uint32_t)n;
        }
    }
    // Directory scans are mostly waiting for the disk; more requests in flight help SSDs, but past a dozen
    // threads there's little left to gain
    return CLAMP(g_get_num_processors(), 4, 12);
}

static char *
unescape_mountinfo_path(const char *escaped) {
    // Spaces, tabs, newlines and backslashes are written as octal escapes (\040 etc.)
    GString *out = g_string_sized_new(strlen(escaped));
    for (const char *p = escaped; *p; ++p) {
        if (p[0] == '\\' && p[1] >= '0' && p[1] <= '7' && p[2] >= '0' && p[2] <= '7' && p[3] >= '0' && p[3] <= '7') {
            g_string_append_c(out, (char)(((p[1] - '0') << 6) | ((p[2] - '0') << 3) | (p[3] - '0')));
            p += 3;
        }
        else {
            g_string_append_c(out, *p);
        }
    }
    return g_string_free(out, FALSE);
}

bool
fsearch_disk_utils_path_has_mounts_below(const char *path) {
    g_return_val_if_fail(path, false);
    g_autofree char *contents = NULL;
    if (!g_file_get_contents("/proc/self/mountinfo", &contents, NULL, NULL)) {
        // Can't tell, assume there might be
        return true;
    }
    g_autofree char *prefix = g_str_has_suffix(path, G_DIR_SEPARATOR_S) ? g_strdup(path)
                                                                        : g_strconcat(path, G_DIR_SEPARATOR_S, NULL);
    g_auto(GStrv) lines = g_strsplit(contents, "\n", -1);
    for (guint i = 0; lines[i]; ++i) {
        char mount_point[4096] = "";
        if (sscanf(lines[i], "%*u %*u %*u:%*u %*s %4095s", mount_point) != 1) {
            continue;
        }
        g_autofree char *unescaped = unescape_mountinfo_path(mount_point);
        if (g_str_has_prefix(unescaped, prefix) && strlen(unescaped) > strlen(prefix)) {
            return true;
        }
    }
    return false;
}

// For FUSE: whether the file system with device id `dev` is NTFS mounted through ntfs-3g ("fuseblk"). Other FUSE
// file systems (sshfs, exFAT through exfat-fuse, ...) can't be relied on.
static bool
fuse_file_system_is_ntfs(dev_t dev) {
    g_autofree char *contents = NULL;
    if (!g_file_get_contents("/proc/self/mountinfo", &contents, NULL, NULL)) {
        return false;
    }
    g_auto(GStrv) lines = g_strsplit(contents, "\n", -1);
    for (guint i = 0; lines[i]; ++i) {
        unsigned int maj = 0;
        unsigned int min = 0;
        if (sscanf(lines[i], "%*u %*u %u:%u", &maj, &min) != 2 || makedev(maj, min) != dev) {
            continue;
        }
        const char *separator = strstr(lines[i], " - ");
        char fstype[256] = "";
        char source[4096] = "";
        if (!separator || sscanf(separator + 3, "%255s %4095s", fstype, source) != 2) {
            return false;
        }
        if (strcmp(fstype, "fuseblk") != 0 || !g_str_has_prefix(source, "/dev/")) {
            return false;
        }
        struct stat st;
        if (stat(source, &st) != 0 || !S_ISBLK(st.st_mode)) {
            return false;
        }
        // fuseblk is also used by exfat-fuse, so ask udev what's on the device
        g_autofree char *udev_path = g_strdup_printf("/run/udev/data/b%u:%u", major(st.st_rdev), minor(st.st_rdev));
        g_autofree char *udev_data = NULL;
        if (!g_file_get_contents(udev_path, &udev_data, NULL, NULL)) {
            return false;
        }
        g_auto(GStrv) udev_lines = g_strsplit(udev_data, "\n", -1);
        for (guint j = 0; udev_lines[j]; ++j) {
            if (strcmp(udev_lines[j], "E:ID_FS_TYPE=ntfs") == 0) {
                return true;
            }
        }
        return false;
    }
    return false;
}

bool
fsearch_disk_utils_folder_times_reliable(int fd, dev_t dev) {
    const char *assume = g_getenv("FSEARCH_SCAN_ASSUME_UNRELIABLE_FOLDER_TIMES");
    if (assume && g_strcmp0(assume, "1") == 0) {
        return false;
    }

    struct statfs sfs;
    if (fstatfs(fd, &sfs) != 0) {
        return false;
    }
    switch ((unsigned long)sfs.f_type) {
    case 0xEF53UL:     // ext2, ext3, ext4
    case 0x58465342UL: // XFS
    case 0x9123683EUL: // btrfs
    case 0xF2F52010UL: // F2FS
    case 0x7366746EUL: // NTFS (ntfs3)
    case 0x5346544EUL: // NTFS (old kernel driver)
    case 0x2FC12FC1UL: // ZFS
    case 0xCA451A4EUL: // bcachefs
    case 0x3153464AUL: // JFS
    case 0x3434UL:     // NILFS
    case 0x52654973UL: // ReiserFS
    case 0x01021994UL: // tmpfs
        return true;
    case 0x65735546UL: // FUSE
        return fuse_file_system_is_ntfs(dev);
    default:
        return false;
    }
}

bool
fsearch_disk_utils_folder_link_count_reliable(int fd) {
    struct statfs sfs;
    if (fstatfs(fd, &sfs) != 0) {
        return false;
    }
    switch ((unsigned long)sfs.f_type) {
    case 0xEF53UL:     // ext2, ext3, ext4
    case 0x58465342UL: // XFS
    case 0xF2F52010UL: // F2FS
    case 0x3153464AUL: // JFS
    case 0x52654973UL: // ReiserFS
    case 0x01021994UL: // tmpfs
        return true;
    default:
        return false;
    }
}
