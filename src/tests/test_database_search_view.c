/*
 * Tests the order in which a search view returns its entries for every folder sort mode
 * (classic, folders always first, mixed, mixed for size/date) and both sort directions.
 *
 * The mixed modes don't build a merged list; they find the k-th entry of the sorted folder and
 * file arrays with a binary search. These tests check, for every sort property, that the result:
 *   - contains every entry exactly once,
 *   - is sorted in the requested direction across folders and files,
 *   - puts a folder before a file with an identical sort key when ascending (and after when descending),
 *   - keeps the classic grouping where mixing makes no sense (extension).
 * The data set spans several chunks of the chunked arrays (chunk size 2048) to cover index
 * lookups across chunk boundaries.
 */

#include "fsearch_array.h"
#include "fsearch_database_chunked_array.h"
#include "fsearch_database_entry.h"
#include "fsearch_database_search_view.h"
#include "fsearch_database_sort.h"
#include "fsearch_filter_manager.h"
#include "fsearch_folder_sort_mode.h"
#include "fsearch_query.h"

#include <glib.h>

#define NUM_FOLDERS 4500
#define NUM_FILES 5200

typedef struct {
    DynamicArray *folders;
    DynamicArray *files;
    GRand *rand;
} Fixture;

static FsearchDatabaseEntry *
new_file(Fixture *f, const char *name, FsearchDatabaseEntry *parent, off_t size) {
    // A small range of sizes and times produces plenty of equal keys, which exercises the tie-breakers
    const time_t mtime = 1700000000 + g_rand_int_range(f->rand, 0, 50);
    return db_entry_new_with_attributes(DATABASE_INDEX_PROPERTY_FLAG_DEFAULT,
                                        name,
                                        parent,
                                        DATABASE_ENTRY_TYPE_FILE,
                                        DATABASE_INDEX_PROPERTY_SIZE,
                                        (int64_t)size,
                                        DATABASE_INDEX_PROPERTY_MODIFICATION_TIME,
                                        (int64_t)mtime,
                                        DATABASE_INDEX_PROPERTY_NONE);
}

static FsearchDatabaseEntry *
new_folder(Fixture *f, const char *name, FsearchDatabaseEntry *parent) {
    const time_t mtime = 1700000000 + g_rand_int_range(f->rand, 0, 50);
    return db_entry_new_with_attributes(DATABASE_INDEX_PROPERTY_FLAG_DEFAULT,
                                        name,
                                        parent,
                                        DATABASE_ENTRY_TYPE_FOLDER,
                                        DATABASE_INDEX_PROPERTY_MODIFICATION_TIME,
                                        (int64_t)mtime,
                                        DATABASE_INDEX_PROPERTY_NONE);
}

static void
fixture_setup(Fixture *f, gconstpointer data) {
    (void)data;
    f->rand = g_rand_new_with_seed(4711);
    f->folders = darray_new(NUM_FOLDERS + 2);
    f->files = darray_new(NUM_FILES + 2);

    FsearchDatabaseEntry *root = new_folder(f, "/root", NULL);
    darray_add_item(f->folders, root);

    for (uint32_t i = 0; i < NUM_FOLDERS; ++i) {
        g_autofree char *name = g_strdup_printf("item_%05u", g_rand_int_range(f->rand, 0, 3000));
        darray_add_item(f->folders, new_folder(f, name, root));
    }
    for (uint32_t i = 0; i < NUM_FILES; ++i) {
        // Files go into random folders, so folder sizes are sums with lots of overlap with file sizes
        FsearchDatabaseEntry *parent = darray_get_item(f->folders, g_rand_int_range(f->rand, 0, NUM_FOLDERS + 1));
        g_autofree char *name = g_strdup_printf("item_%05u.%s",
                                                g_rand_int_range(f->rand, 0, 3000),
                                                g_rand_boolean(f->rand) ? "mov" : "jpg");
        darray_add_item(f->files, new_file(f, name, parent, g_rand_int_range(f->rand, 0, 40) * 1000));
    }

    // An exact tie between a folder and a file: same parent, same name, same size and time
    FsearchDatabaseEntry *tie_folder = new_folder(f, "tie", root);
    FsearchDatabaseEntry *tie_content = new_file(f, "content", tie_folder, 123456);
    darray_add_item(f->folders, tie_folder);
    darray_add_item(f->files, tie_content);
    FsearchDatabaseEntry *tie_file = new_file(f, "tie", root, 123456);
    db_entry_set_mtime(tie_folder, 1650000000);
    db_entry_set_mtime(tie_file, 1650000000);
    darray_add_item(f->files, tie_file);
}

static void
fixture_teardown(Fixture *f, gconstpointer data) {
    (void)data;
    for (uint32_t i = 0; i < darray_get_num_items(f->files); ++i) {
        db_entry_free_no_unparent(darray_get_item(f->files, i));
    }
    for (uint32_t i = 0; i < darray_get_num_items(f->folders); ++i) {
        db_entry_free_no_unparent(darray_get_item(f->folders, i));
    }
    g_clear_pointer(&f->files, darray_unref);
    g_clear_pointer(&f->folders, darray_unref);
    g_clear_pointer(&f->rand, g_rand_free);
}

static FsearchDatabaseSearchView *
new_view(Fixture *f, FsearchDatabaseSortOrderChain chain, FsearchSortDirection direction) {
    FsearchFilterManager *filters = fsearch_filter_manager_new_with_defaults();
    g_autoptr(FsearchQuery) query = fsearch_query_new("", NULL, filters, 0, "test");
    fsearch_filter_manager_unref(filters);

    // The chunked arrays copy what they need, the input arrays stay ours
    g_autoptr(DynamicArray) folders = darray_copy(f->folders);
    g_autoptr(DynamicArray) files = darray_copy(f->files);
    FsearchDatabaseChunkedArray *folder_chunks = fsearch_database_chunked_array_new(folders,
                                                                                    FALSE,
                                                                                    chain,
                                                                                    DATABASE_ENTRY_TYPE_FOLDER,
                                                                                    NULL,
                                                                                    NULL);
    FsearchDatabaseChunkedArray *file_chunks = fsearch_database_chunked_array_new(files,
                                                                                  FALSE,
                                                                                  chain,
                                                                                  DATABASE_ENTRY_TYPE_FILE,
                                                                                  NULL,
                                                                                  NULL);
    return fsearch_database_search_view_new(1, query, file_chunks, folder_chunks, NULL, chain, direction, true);
}

static int
compare(FsearchDatabaseEntry *a, FsearchDatabaseEntry *b, FsearchDatabaseEntryCompareContext *ctx) {
    return db_entry_compare_entries_by_chain(&a, &b, ctx);
}

static void
check_view(Fixture *f, FsearchDatabaseIndexProperty property, FsearchFolderSortMode mode, FsearchSortDirection dir) {
    const FsearchDatabaseSortOrderChain chain = fsearch_database_sort_order_chain_for_property(property);
    g_autoptr(FsearchDatabaseEntryCompareContext) ctx = db_entry_compare_context_new(chain);
    FsearchDatabaseSearchView *view = new_view(f, chain, dir);
    fsearch_database_search_view_set_folder_sort_mode(mode);

    const uint32_t num_folders = darray_get_num_items(f->folders);
    const uint32_t num_files = darray_get_num_items(f->files);
    const uint32_t n = num_folders + num_files;
    const bool descending = dir == FSEARCH_SORT_DIRECTION_DESCENDING;
    const bool mixes = fsearch_folder_sort_mode_mixes(mode, property);

    g_autoptr(GHashTable) seen = g_hash_table_new(NULL, NULL);
    FsearchDatabaseEntry *prev = NULL;
    for (uint32_t k = 0; k < n; ++k) {
        FsearchDatabaseEntry *e = fsearch_database_search_view_get_entry_for_idx(view, k);
        g_assert_nonnull(e);
        g_assert_false(g_hash_table_contains(seen, e));
        g_hash_table_add(seen, e);

        const bool is_folder = db_entry_get_type(e) == DATABASE_ENTRY_TYPE_FOLDER;
        if (!mixes) {
            // Grouped: where do folders go?
            const bool folders_first = mode == FSEARCH_FOLDER_SORT_MODE_ALWAYS_FIRST || !descending;
            const bool expect_folder = folders_first ? k < num_folders : k >= num_files;
            g_assert_cmpint(is_folder, ==, expect_folder);
        }

        if (prev) {
            const bool prev_is_folder = db_entry_get_type(prev) == DATABASE_ENTRY_TYPE_FOLDER;
            const bool same_group = prev_is_folder == is_folder;
            if (mixes || same_group) {
                const int res = compare(prev, e, ctx);
                if (descending) {
                    g_assert_cmpint(res, >=, 0);
                }
                else {
                    g_assert_cmpint(res, <=, 0);
                }
                if (res == 0 && !same_group) {
                    // Ties between a folder and a file: folder first ascending, file first descending
                    g_assert_cmpint(prev_is_folder, ==, !descending);
                }
            }
        }
        prev = e;
    }
    g_assert_cmpuint(g_hash_table_size(seen), ==, n);
    g_assert_null(fsearch_database_search_view_get_entry_for_idx(view, n));
    g_assert_null(fsearch_database_search_view_get_entry_for_idx(view, n + 100));

    fsearch_database_search_view_set_folder_sort_mode(FSEARCH_FOLDER_SORT_MODE_FIRST_WHEN_ASCENDING);
    fsearch_database_search_view_free(view);
}

static void
test_all_modes(Fixture *f, gconstpointer data) {
    (void)data;
    const FsearchDatabaseIndexProperty properties[] = {
        DATABASE_INDEX_PROPERTY_NAME,
        DATABASE_INDEX_PROPERTY_PATH,
        DATABASE_INDEX_PROPERTY_SIZE,
        DATABASE_INDEX_PROPERTY_MODIFICATION_TIME,
        DATABASE_INDEX_PROPERTY_EXTENSION,
    };
    for (uint32_t p = 0; p < G_N_ELEMENTS(properties); ++p) {
        for (int mode = 0; mode < NUM_FSEARCH_FOLDER_SORT_MODES; ++mode) {
            check_view(f, properties[p], mode, FSEARCH_SORT_DIRECTION_ASCENDING);
            check_view(f, properties[p], mode, FSEARCH_SORT_DIRECTION_DESCENDING);
        }
    }
}

static void
test_largest_folders_on_top(Fixture *f, gconstpointer data) {
    (void)data;
    // The case from the bug report: sorting by size, largest first, must show the root folder (which
    // contains everything) at the very top instead of after all files.
    const FsearchDatabaseSortOrderChain chain = fsearch_database_sort_order_chain_for_property(DATABASE_INDEX_PROPERTY_SIZE);
    FsearchDatabaseSearchView *view = new_view(f, chain, FSEARCH_SORT_DIRECTION_DESCENDING);

    fsearch_database_search_view_set_folder_sort_mode(FSEARCH_FOLDER_SORT_MODE_FIRST_WHEN_ASCENDING);
    FsearchDatabaseEntry *top = fsearch_database_search_view_get_entry_for_idx(view, 0);
    g_assert_cmpint(db_entry_get_type(top), ==, DATABASE_ENTRY_TYPE_FILE);

    fsearch_database_search_view_set_folder_sort_mode(FSEARCH_FOLDER_SORT_MODE_MIXED_FOR_SIZE_AND_DATE);
    top = fsearch_database_search_view_get_entry_for_idx(view, 0);
    g_assert_true(top == darray_get_item(f->folders, 0));

    fsearch_database_search_view_set_folder_sort_mode(FSEARCH_FOLDER_SORT_MODE_ALWAYS_FIRST);
    top = fsearch_database_search_view_get_entry_for_idx(view, 0);
    g_assert_true(top == darray_get_item(f->folders, 0));

    fsearch_database_search_view_set_folder_sort_mode(FSEARCH_FOLDER_SORT_MODE_FIRST_WHEN_ASCENDING);
    fsearch_database_search_view_free(view);
}

static void
test_empty_groups(void) {
    // Only files, only folders, or nothing at all must not trip up the mixed lookup
    g_autoptr(GRand) rand = g_rand_new_with_seed(1);
    Fixture f = {.rand = rand, .folders = darray_new(8), .files = darray_new(8)};
    const FsearchDatabaseSortOrderChain chain = fsearch_database_sort_order_chain_for_property(DATABASE_INDEX_PROPERTY_SIZE);
    fsearch_database_search_view_set_folder_sort_mode(FSEARCH_FOLDER_SORT_MODE_MIXED);

    FsearchDatabaseSearchView *view = new_view(&f, chain, FSEARCH_SORT_DIRECTION_DESCENDING);
    g_assert_null(fsearch_database_search_view_get_entry_for_idx(view, 0));
    fsearch_database_search_view_free(view);

    for (int i = 0; i < 5; ++i) {
        g_autofree char *name = g_strdup_printf("f%d", i);
        darray_add_item(f.files, new_file(&f, name, NULL, i * 10));
    }
    view = new_view(&f, chain, FSEARCH_SORT_DIRECTION_DESCENDING);
    for (uint32_t k = 0; k < 5; ++k) {
        FsearchDatabaseEntry *e = fsearch_database_search_view_get_entry_for_idx(view, k);
        g_assert_nonnull(e);
        g_assert_cmpint(db_entry_get_size(e), ==, (4 - (int)k) * 10);
    }
    g_assert_null(fsearch_database_search_view_get_entry_for_idx(view, 5));
    fsearch_database_search_view_free(view);

    fsearch_database_search_view_set_folder_sort_mode(FSEARCH_FOLDER_SORT_MODE_FIRST_WHEN_ASCENDING);
    f.rand = NULL;
    fixture_teardown(&f, NULL);
}

int
main(int argc, char *argv[]) {
    g_test_init(&argc, &argv, NULL);
    g_test_add("/FSearch/database/search_view/all_modes",
               Fixture,
               NULL,
               fixture_setup,
               test_all_modes,
               fixture_teardown);
    g_test_add("/FSearch/database/search_view/largest_folders_on_top",
               Fixture,
               NULL,
               fixture_setup,
               test_largest_folders_on_top,
               fixture_teardown);
    g_test_add_func("/FSearch/database/search_view/empty_groups", test_empty_groups);
    return g_test_run();
}
