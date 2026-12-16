/*
 * Compares the directory scans with each other and with a simple reference walk.
 *
 * Both walks run over the same generated tree (nested folders, files of random sizes, empty folders,
 * hidden entries, symlinks to files and folders, excluded entries, names with spaces and UTF-8) and must
 * produce exactly the same entries: same paths, types, sizes and modification times, the same
 * per-folder file and folder counts, and the same recursive folder sizes. The parallel walk sums
 * folder sizes up after the scan instead of while scanning, so the folder sizes are the main thing
 * under test here, together with the absence of lost or duplicated entries.
 *
 * It also checks that a cancelled parallel scan reports failure and leaves nothing behind, and that a
 * root folder that doesn't exist fails both walks the same way.
 *
 * Quick rescans (which take unchanged folders from a snapshot of the previous scan) must give the same
 * result as a full scan after all kinds of changes: new, deleted and renamed files and folders, a file
 * replaced by a folder, a folder whose modification time got set back, a recently written file that got
 * longer. The one documented exception, a file overwritten in place in an unchanged folder, is checked too.
 */

#include "fsearch_array.h"
#include "fsearch_database_entry.h"
#include "fsearch_database_exclude.h"
#include "fsearch_database_exclude_manager.h"
#include "fsearch_database_scan.h"

#include <gio/gio.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>

typedef struct {
    char *tmp_dir;
    uint32_t num_files_created;
    uint32_t num_dirs_created;
} Fixture;

static void
write_file(const char *path, uint32_t size) {
    g_autofree char *data = g_malloc0(size + 1);
    g_assert_true(g_file_set_contents(path, data, size, NULL));
}

static void
create_tree(Fixture *f, GRand *rand, const char *dir, uint32_t depth) {
    const uint32_t num_files = g_rand_int_range(rand, 0, 14);
    for (uint32_t i = 0; i < num_files; ++i) {
        static const char *names[] = {"clip_%u.mp4", "foto %u.jpg", "Ünïcödé_%u.txt", ".hidden_%u", "skip_me_%u.tmp"};
        g_autofree char *name = g_strdup_printf(names[g_rand_int_range(rand, 0, G_N_ELEMENTS(names))], i);
        g_autofree char *path = g_build_filename(dir, name, NULL);
        write_file(path, g_rand_int_range(rand, 0, 5000));
        f->num_files_created++;
    }
    if (g_rand_int_range(rand, 0, 6) == 0) {
        g_autofree char *link = g_build_filename(dir, "link_to_parent", NULL);
        g_assert_cmpint(symlink("..", link), ==, 0);
    }
    if (depth == 0) {
        return;
    }
    const uint32_t num_dirs = depth > 3 ? g_rand_int_range(rand, 2, 6) : g_rand_int_range(rand, 0, 4);
    for (uint32_t i = 0; i < num_dirs; ++i) {
        g_autofree char *name = g_strdup_printf(i % 5 == 4 ? ".hidden dir %u" : "map %u", i);
        g_autofree char *path = g_build_filename(dir, name, NULL);
        g_assert_cmpint(g_mkdir(path, 0755), ==, 0);
        f->num_dirs_created++;
        create_tree(f, rand, path, depth - 1);
    }
}

static void
fixture_setup(Fixture *f, gconstpointer data) {
    (void)data;
    f->tmp_dir = g_dir_make_tmp("fsearch_test_scan_XXXXXX", NULL);
    g_assert_nonnull(f->tmp_dir);
    g_autoptr(GRand) rand = g_rand_new_with_seed(1234);
    create_tree(f, rand, f->tmp_dir, 6);
    g_assert_cmpuint(f->num_files_created, >, 500);
    g_assert_cmpuint(f->num_dirs_created, >, 100);
}

static void
fixture_teardown(Fixture *f, gconstpointer data) {
    (void)data;
    g_autofree char *cmd = g_strdup_printf("rm -rf '%s'", f->tmp_dir);
    g_assert_cmpint(system(cmd), ==, 0);
    g_clear_pointer(&f->tmp_dir, g_free);
}

static FsearchDatabaseExcludeManager *
make_excludes(bool exclude_hidden) {
    FsearchDatabaseExcludeManager *manager = fsearch_database_exclude_manager_new();
    g_autoptr(FsearchDatabaseExclude) exclude = fsearch_database_exclude_new("skip_me_*",
                                                                            TRUE,
                                                                            FSEARCH_DATABASE_EXCLUDE_TYPE_WILDCARD,
                                                                            FSEARCH_DATABASE_EXCLUDE_MATCH_SCOPE_BASENAME,
                                                                            FSEARCH_DATABASE_EXCLUDE_TARGET_FILES);
    fsearch_database_exclude_manager_add(manager, exclude);
    fsearch_database_exclude_manager_set_exclude_hidden(manager, exclude_hidden);
    return manager;
}

typedef struct {
    DynamicArray *folders;
    DynamicArray *files;
} ScanResult;

static void
scan_result_clear(ScanResult *r) {
    if (r->files) {
        for (uint32_t i = 0; i < darray_get_num_items(r->files); ++i) {
            db_entry_free_no_unparent(darray_get_item(r->files, i));
        }
    }
    if (r->folders) {
        for (uint32_t i = 0; i < darray_get_num_items(r->folders); ++i) {
            db_entry_free_no_unparent(darray_get_item(r->folders, i));
        }
    }
    g_clear_pointer(&r->files, darray_unref);
    g_clear_pointer(&r->folders, darray_unref);
}

static bool
scan_with_snapshot(const char *path,
                   uint32_t num_threads,
                   bool exclude_hidden,
                   FsearchScanSnapshot *snapshot,
                   GCancellable *cancellable,
                   ScanResult *out) {
    g_autoptr(FsearchDatabaseExcludeManager) excludes = make_excludes(exclude_hidden);
    out->folders = darray_new(128);
    out->files = darray_new(128);
    return db_scan_folder(path,
                          NULL,
                          out->folders,
                          out->files,
                          excludes,
                          NULL,
                          NULL,
                          false,
                          num_threads,
                          snapshot,
                          cancellable,
                          NULL,
                          NULL);
}

static bool
scan(const char *path, uint32_t num_threads, bool exclude_hidden, GCancellable *cancellable, ScanResult *out) {
    return scan_with_snapshot(path, num_threads, exclude_hidden, NULL, cancellable, out);
}

// path -> "type size mtime [num_files num_folders]"
static GHashTable *
describe(ScanResult *r) {
    GHashTable *table = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    DynamicArray *arrays[] = {r->folders, r->files};
    for (uint32_t a = 0; a < G_N_ELEMENTS(arrays); ++a) {
        for (uint32_t i = 0; i < darray_get_num_items(arrays[a]); ++i) {
            FsearchDatabaseEntry *e = darray_get_item(arrays[a], i);
            GString *path = db_entry_get_path_full(e);
            const bool is_folder = db_entry_get_type(e) == DATABASE_ENTRY_TYPE_FOLDER;
            char *desc = g_strdup_printf("%s size=%" G_GINT64_FORMAT " mtime=%" G_GINT64_FORMAT " files=%u folders=%u",
                                         is_folder ? "folder" : "file",
                                         (gint64)db_entry_get_size(e),
                                         (gint64)db_entry_get_mtime(e),
                                         is_folder ? db_entry_folder_get_num_files(e) : 0,
                                         is_folder ? db_entry_folder_get_num_folders(e) : 0);
            // No path may show up twice
            g_assert_false(g_hash_table_contains(table, path->str));
            g_hash_table_insert(table, g_string_free(path, FALSE), desc);
        }
    }
    return table;
}

// The same description as describe(), from a plain recursive walk with lstat
static off_t
reference_walk(const char *path, bool exclude_hidden, GHashTable *table) {
    g_autoptr(GDir) dir = g_dir_open(path, 0, NULL);
    g_assert_nonnull(dir);
    off_t total = 0;
    uint32_t num_files = 0;
    uint32_t num_folders = 0;
    const char *name = NULL;
    while ((name = g_dir_read_name(dir))) {
        if (exclude_hidden && name[0] == '.') {
            continue;
        }
        g_autofree char *child = g_build_filename(path, name, NULL);
        struct stat st;
        g_assert_cmpint(lstat(child, &st), ==, 0);
        if (S_ISDIR(st.st_mode)) {
            total += reference_walk(child, exclude_hidden, table);
            num_folders++;
        }
        else if (!g_pattern_match_simple("skip_me_*", name)) {
            g_hash_table_insert(table,
                                g_strdup(child),
                                g_strdup_printf("file size=%" G_GINT64_FORMAT " mtime=%" G_GINT64_FORMAT " files=0 folders=0",
                                                (gint64)st.st_size,
                                                (gint64)st.st_mtime));
            total += st.st_size;
            num_files++;
        }
    }
    struct stat st;
    g_assert_cmpint(lstat(path, &st), ==, 0);
    g_hash_table_insert(table,
                        g_strdup(path),
                        g_strdup_printf("folder size=%" G_GINT64_FORMAT " mtime=%" G_GINT64_FORMAT " files=%u folders=%u",
                                        (gint64)total,
                                        (gint64)st.st_mtime,
                                        num_files,
                                        num_folders));
    return total;
}

static GHashTable *
describe_reference(const char *path, bool exclude_hidden) {
    GHashTable *table = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    reference_walk(path, exclude_hidden, table);
    return table;
}

static void
assert_same(GHashTable *expected, GHashTable *actual) {
    g_assert_cmpuint(g_hash_table_size(expected), ==, g_hash_table_size(actual));
    GHashTableIter iter;
    gpointer key = NULL;
    gpointer value = NULL;
    g_hash_table_iter_init(&iter, expected);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        const char *other = g_hash_table_lookup(actual, key);
        if (g_strcmp0(other, value) != 0) {
            g_printerr("mismatch for %s:\n  expected: %s\n  actual:   %s\n", (char *)key, (char *)value, other);
        }
        g_assert_cmpstr(other, ==, value);
    }
}

static void
test_parallel_matches_sequential(Fixture *f, gconstpointer data) {
    (void)data;
    for (int hidden = 0; hidden <= 1; ++hidden) {
        ScanResult seq = {0};
        g_assert_true(scan(f->tmp_dir, 1, hidden, NULL, &seq));
        g_autoptr(GHashTable) expected = describe(&seq);
        g_autoptr(GHashTable) reference = describe_reference(f->tmp_dir, hidden);
        assert_same(reference, expected);

        // A sanity check of the expected data itself: the root folder size is the sum of all file sizes
        off_t total = 0;
        for (uint32_t i = 0; i < darray_get_num_items(seq.files); ++i) {
            total += db_entry_get_size(darray_get_item(seq.files, i));
        }
        g_assert_cmpint(db_entry_get_size(darray_get_item(seq.folders, 0)), ==, total);

        const uint32_t thread_counts[] = {2, 3, 8, 16};
        for (uint32_t t = 0; t < G_N_ELEMENTS(thread_counts); ++t) {
            // Several runs, since thread scheduling differs from run to run
            for (int run = 0; run < 3; ++run) {
                ScanResult par = {0};
                g_assert_true(scan(f->tmp_dir, thread_counts[t], hidden, NULL, &par));
                g_autoptr(GHashTable) actual = describe(&par);
                assert_same(expected, actual);
                scan_result_clear(&par);
            }
        }
        scan_result_clear(&seq);
    }
}

static void
test_cancelled_parallel_scan(Fixture *f, gconstpointer data) {
    (void)data;
    g_autoptr(GCancellable) cancellable = g_cancellable_new();
    g_cancellable_cancel(cancellable);
    ScanResult r = {0};
    g_assert_false(scan(f->tmp_dir, 4, false, cancellable, &r));
    g_assert_cmpuint(darray_get_num_items(r.folders), ==, 0);
    g_assert_cmpuint(darray_get_num_items(r.files), ==, 0);
    scan_result_clear(&r);
}

static void
test_missing_root(void) {
    ScanResult a = {0};
    ScanResult b = {0};
    g_test_expect_message("fsearch-database-scan", G_LOG_LEVEL_WARNING, "*doesn't exist");
    g_assert_false(scan("/nonexistent/fsearch/test/path", 1, false, NULL, &a));
    g_test_assert_expected_messages();
    g_test_expect_message("fsearch-database-scan", G_LOG_LEVEL_WARNING, "*doesn't exist");
    g_assert_false(scan("/nonexistent/fsearch/test/path", 4, false, NULL, &b));
    g_test_assert_expected_messages();
    scan_result_clear(&a);
    scan_result_clear(&b);
}


static int64_t
now_sec(void) {
    return g_get_real_time() / G_USEC_PER_SEC;
}

// File system times come from a coarse clock that can lag a little: stay a whole second away from them
static int64_t
wait_until_tree_is_old(int64_t tree_time) {
    while (now_sec() < tree_time + 2) {
        g_usleep(20 * 1000);
    }
    return now_sec() - 1;
}

static GPtrArray *
list_folders_sorted(const char *root) {
    g_autoptr(GHashTable) table = describe_reference(root, false);
    GPtrArray *folders = g_ptr_array_new_with_free_func(g_free);
    GHashTableIter iter;
    gpointer key = NULL;
    gpointer value = NULL;
    g_hash_table_iter_init(&iter, table);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        if (g_str_has_prefix(value, "folder") && g_strcmp0(key, root) != 0 && !strstr(key, "/.")) {
            g_ptr_array_add(folders, g_strdup(key));
        }
    }
    g_ptr_array_sort(folders, (GCompareFunc)g_ascii_strcasecmp);
    g_ptr_array_sort_values(folders, (GCompareFunc)g_strcmp0);
    return folders;
}

// A plain file in `dir`, or NULL
static char *
find_file_in(const char *dir) {
    g_autoptr(GDir) d = g_dir_open(dir, 0, NULL);
    const char *name = NULL;
    while ((name = g_dir_read_name(d))) {
        g_autofree char *path = g_build_filename(dir, name, NULL);
        if (g_file_test(path, G_FILE_TEST_IS_REGULAR) && !g_file_test(path, G_FILE_TEST_IS_SYMLINK)) {
            return g_steal_pointer(&path);
        }
    }
    return NULL;
}

static bool
is_below(const char *path, const char *dir) {
    const size_t len = strlen(dir);
    return strncmp(path, dir, len) == 0 && (path[len] == '/' || path[len] == '\0');
}

// Picks `count` folders that don't contain each other, so changing one doesn't affect another
static GPtrArray *
pick_independent_folders(const char *root, uint32_t count) {
    g_autoptr(GPtrArray) all = list_folders_sorted(root);
    GPtrArray *picked = g_ptr_array_new_with_free_func(g_free);
    for (guint i = 0; i < all->len && picked->len < count; i += 3) {
        const char *candidate = g_ptr_array_index(all, i);
        g_autofree char *some_file = find_file_in(candidate);
        bool ok = some_file != NULL;
        for (guint j = 0; j < picked->len && ok; ++j) {
            const char *other = g_ptr_array_index(picked, j);
            ok = !is_below(candidate, other) && !is_below(other, candidate);
        }
        if (ok) {
            g_ptr_array_add(picked, g_strdup(candidate));
        }
    }
    g_assert_cmpuint(picked->len, ==, count);
    return picked;
}

static void
append_to_file(const char *path, const char *data) {
    FILE *fp = fopen(path, "a");
    g_assert_nonnull(fp);
    fputs(data, fp);
    fclose(fp);
}

static void
test_quick_rescan(Fixture *f, gconstpointer data) {
    (void)data;
    const int64_t tree_time = now_sec();
    g_autoptr(GPtrArray) dirs = pick_independent_folders(f->tmp_dir, 10);

    // A file that looks recently written to the previous scan (its date is in the future), for the refresh check
    g_autofree char *recent_file = find_file_in(g_ptr_array_index(dirs, 9));
    const struct utimbuf future = {.actime = tree_time + 3600, .modtime = tree_time + 3600};
    g_assert_cmpint(utime(recent_file, &future), ==, 0);

    for (int hidden = 0; hidden <= 1; ++hidden) {
        // The previous scan
        const int64_t reference_time = wait_until_tree_is_old(now_sec());
        ScanResult previous = {0};
        g_assert_true(scan(f->tmp_dir, 1, hidden, NULL, &previous));
        g_autoptr(FsearchScanSnapshot) snapshot = fsearch_scan_snapshot_new(previous.folders,
                                                                            previous.files,
                                                                            reference_time);
        g_assert_nonnull(snapshot);
        const uint32_t num_folders = darray_get_num_items(previous.folders);
        // The snapshot must not need the entries anymore
        scan_result_clear(&previous);

        // Nothing changed: only the top folder gets read
        ScanResult unchanged = {0};
        g_assert_true(scan_with_snapshot(f->tmp_dir, 1, hidden, snapshot, NULL, &unchanged));
        uint32_t reused = 0;
        uint32_t read = 0;
        fsearch_scan_snapshot_get_stats(snapshot, &reused, &read);
        g_assert_cmpuint(read, ==, 1);
        g_assert_cmpuint(reused, ==, num_folders - 1);
        {
            g_autoptr(GHashTable) expected = describe_reference(f->tmp_dir, hidden);
            g_autoptr(GHashTable) actual = describe(&unchanged);
            assert_same(expected, actual);
        }
        scan_result_clear(&unchanged);

        // Folder times that can't be trusted: everything gets read
        g_setenv("FSEARCH_SCAN_ASSUME_UNRELIABLE_FOLDER_TIMES", "1", TRUE);
        ScanResult untrusted = {0};
        g_assert_true(scan_with_snapshot(f->tmp_dir, 1, hidden, snapshot, NULL, &untrusted));
        g_unsetenv("FSEARCH_SCAN_ASSUME_UNRELIABLE_FOLDER_TIMES");
        fsearch_scan_snapshot_get_stats(snapshot, &reused, &read);
        g_assert_cmpuint(reused, ==, 0);
        g_assert_cmpuint(read, ==, num_folders);
        scan_result_clear(&untrusted);

        if (hidden) {
            break;
        }

        // Change things, each in a different part of the tree
        const char *d0 = g_ptr_array_index(dirs, 0);
        g_autofree char *new_file = g_build_filename(d0, "new file.txt", NULL);
        write_file(new_file, 123);

        g_autofree char *deleted = find_file_in(g_ptr_array_index(dirs, 1));
        g_assert_cmpint(g_unlink(deleted), ==, 0);

        g_autofree char *to_rename = find_file_in(g_ptr_array_index(dirs, 2));
        g_autofree char *renamed = g_strconcat(to_rename, " (renamed)", NULL);
        g_assert_cmpint(g_rename(to_rename, renamed), ==, 0);

        g_autofree char *nested = g_build_filename(g_ptr_array_index(dirs, 3), "new folder", "sub", NULL);
        g_assert_cmpint(g_mkdir_with_parents(nested, 0755), ==, 0);
        g_autofree char *nested_file = g_build_filename(nested, "x.dat", NULL);
        write_file(nested_file, 77);

        g_autofree char *rm_cmd = g_strdup_printf("rm -rf '%s'", (char *)g_ptr_array_index(dirs, 4));
        g_assert_cmpint(system(rm_cmd), ==, 0);

        g_autofree char *moved = g_strconcat(g_ptr_array_index(dirs, 5), " moved", NULL);
        g_assert_cmpint(g_rename(g_ptr_array_index(dirs, 5), moved), ==, 0);

        // A new file, then the folder's modification time set back to what it was: the ctime still changes
        const char *d6 = g_ptr_array_index(dirs, 6);
        struct stat st6;
        g_assert_cmpint(lstat(d6, &st6), ==, 0);
        g_autofree char *sneaky = g_build_filename(d6, "sneaky.txt", NULL);
        write_file(sneaky, 5);
        const struct utimbuf old_times = {.actime = st6.st_atime, .modtime = st6.st_mtime};
        g_assert_cmpint(utime(d6, &old_times), ==, 0);

        // A file replaced by a folder of the same name
        g_autofree char *swapped = find_file_in(g_ptr_array_index(dirs, 7));
        g_assert_cmpint(g_unlink(swapped), ==, 0);
        g_assert_cmpint(g_mkdir(swapped, 0755), ==, 0);
        g_autofree char *swapped_inner = g_build_filename(swapped, "inner.bin", NULL);
        write_file(swapped_inner, 9);

        // A new symlink to a folder (indexed as a file, like everywhere else)
        g_autofree char *link = g_build_filename(g_ptr_array_index(dirs, 8), "new link", NULL);
        g_assert_cmpint(symlink(f->tmp_dir, link), ==, 0);

        // The recently written file grows; its folder doesn't change
        append_to_file(recent_file, "more data");

        ScanResult quick = {0};
        g_assert_true(scan_with_snapshot(f->tmp_dir, 1, false, snapshot, NULL, &quick));
        fsearch_scan_snapshot_get_stats(snapshot, &reused, &read);
        g_test_message("after changes: %u folders reused, %u read", reused, read);
        g_assert_cmpuint(reused, >, num_folders / 2);
        g_assert_cmpuint(read, >=, 8);

        g_autoptr(GHashTable) expected = describe_reference(f->tmp_dir, false);
        g_autoptr(GHashTable) actual = describe(&quick);
        assert_same(expected, actual);
        scan_result_clear(&quick);

        ScanResult full = {0};
        g_assert_true(scan(f->tmp_dir, 1, false, NULL, &full));
        g_autoptr(GHashTable) full_desc = describe(&full);
        assert_same(expected, full_desc);
        scan_result_clear(&full);
    }
}

// The documented limit: a file overwritten in place in an unchanged folder keeps its old size
static void
test_quick_rescan_misses_in_place_changes(void) {
    g_autofree char *root = g_dir_make_tmp("fsearch_test_quick_XXXXXX", NULL);
    g_autofree char *sub = g_build_filename(root, "sub", NULL);
    g_assert_cmpint(g_mkdir(sub, 0755), ==, 0);
    g_autofree char *file = g_build_filename(sub, "old.dat", NULL);
    write_file(file, 10);

    const int64_t reference_time = wait_until_tree_is_old(now_sec());
    ScanResult previous = {0};
    g_assert_true(scan(root, 1, false, NULL, &previous));
    g_autoptr(FsearchScanSnapshot) snapshot = fsearch_scan_snapshot_new(previous.folders, previous.files, reference_time);
    scan_result_clear(&previous);

    append_to_file(file, "12345");

    ScanResult quick = {0};
    g_assert_true(scan_with_snapshot(root, 1, false, snapshot, NULL, &quick));
    g_autoptr(GHashTable) quick_desc = describe(&quick);
    g_assert_true(g_str_has_prefix(g_hash_table_lookup(quick_desc, file), "file size=10 "));
    scan_result_clear(&quick);

    ScanResult full = {0};
    g_assert_true(scan(root, 1, false, NULL, &full));
    g_autoptr(GHashTable) full_desc = describe(&full);
    g_assert_true(g_str_has_prefix(g_hash_table_lookup(full_desc, file), "file size=15 "));
    scan_result_clear(&full);

    g_autofree char *cmd = g_strdup_printf("rm -rf '%s'", root);
    g_assert_cmpint(system(cmd), ==, 0);
}

static void
test_snapshot_rejects_broken_tree(Fixture *f, gconstpointer data) {
    (void)data;
    ScanResult r = {0};
    g_assert_true(scan(f->tmp_dir, 1, false, NULL, &r));
    // The root plus a folder whose parent isn't part of the snapshot
    g_autoptr(DynamicArray) folders = darray_new(2);
    darray_add_item(folders, darray_get_item(r.folders, 0));
    for (uint32_t i = 1; i < darray_get_num_items(r.folders); ++i) {
        FsearchDatabaseEntry *folder = darray_get_item(r.folders, i);
        if (db_entry_get_parent(folder) != darray_get_item(r.folders, 0)) {
            darray_add_item(folders, folder);
            break;
        }
    }
    g_assert_cmpuint(darray_get_num_items(folders), ==, 2);
    g_assert_null(fsearch_scan_snapshot_new(folders, NULL, 0));
    // An empty snapshot
    g_autoptr(DynamicArray) empty = darray_new(1);
    g_assert_null(fsearch_scan_snapshot_new(empty, empty, 0));
    scan_result_clear(&r);
}

int
main(int argc, char *argv[]) {
    g_test_init(&argc, &argv, NULL);
    g_test_add("/FSearch/database/scan/parallel_matches_sequential",
               Fixture,
               NULL,
               fixture_setup,
               test_parallel_matches_sequential,
               fixture_teardown);
    g_test_add("/FSearch/database/scan/cancelled_parallel_scan",
               Fixture,
               NULL,
               fixture_setup,
               test_cancelled_parallel_scan,
               fixture_teardown);
    g_test_add_func("/FSearch/database/scan/missing_root", test_missing_root);
    g_test_add("/FSearch/database/scan/quick_rescan", Fixture, NULL, fixture_setup, test_quick_rescan, fixture_teardown);
    g_test_add_func("/FSearch/database/scan/quick_rescan_misses_in_place_changes",
                    test_quick_rescan_misses_in_place_changes);
    g_test_add("/FSearch/database/scan/snapshot_rejects_broken_tree",
               Fixture,
               NULL,
               fixture_setup,
               test_snapshot_rejects_broken_tree,
               fixture_teardown);
    return g_test_run();
}
