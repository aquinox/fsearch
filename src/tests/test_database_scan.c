/*
 * Compares the parallel directory scan with the classic recursive one.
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
 */

#include "fsearch_array.h"
#include "fsearch_database_entry.h"
#include "fsearch_database_exclude.h"
#include "fsearch_database_exclude_manager.h"
#include "fsearch_database_scan.h"

#include <gio/gio.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <unistd.h>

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
scan(const char *path, uint32_t num_threads, bool exclude_hidden, GCancellable *cancellable, ScanResult *out) {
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
                          cancellable,
                          NULL,
                          NULL);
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
            g_printerr("mismatch for %s:\n  sequential: %s\n  parallel:   %s\n", (char *)key, (char *)value, other);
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
    return g_test_run();
}
