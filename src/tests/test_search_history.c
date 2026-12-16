/*
 * Recent searches and undo/redo for the search field
 */

#include <glib.h>
#include <glib/gstdio.h>

#include <src/fsearch_search_history.h>
#include <src/fsearch_undo_stack.h>

static const char *
item(FsearchSearchHistory *h, guint i) {
    GPtrArray *items = fsearch_search_history_get_items(h);
    return i < items->len ? g_ptr_array_index(items, i) : NULL;
}

static void
test_history(void) {
    g_autoptr(FsearchSearchHistory) h = fsearch_search_history_new(3);

    g_assert_true(fsearch_search_history_add(h, "jpg", false));
    g_assert_true(fsearch_search_history_add(h, "  mov  ", false));
    g_assert_cmpstr(item(h, 0), ==, "mov");
    g_assert_cmpstr(item(h, 1), ==, "jpg");

    // empty and repeated queries
    g_assert_false(fsearch_search_history_add(h, "   ", false));
    g_assert_false(fsearch_search_history_add(h, "mov", false));
    // an older one moves up instead of being there twice
    g_assert_true(fsearch_search_history_add(h, "jpg", false));
    g_assert_cmpstr(item(h, 0), ==, "jpg");
    g_assert_cmpstr(item(h, 1), ==, "mov");
    g_assert_cmpuint(fsearch_search_history_get_items(h)->len, ==, 2);

    // typing on after a pause replaces the shorter query
    g_assert_true(fsearch_search_history_add(h, "jpg date:2025", true));
    g_assert_cmpstr(item(h, 0), ==, "jpg date:2025");
    g_assert_cmpstr(item(h, 1), ==, "mov");
    // ... but not when it's something else
    g_assert_true(fsearch_search_history_add(h, "wav", true));
    g_assert_cmpstr(item(h, 1), ==, "jpg date:2025");
    // ... and not when the shorter one was searched a while ago
    const int64_t now = g_get_monotonic_time();
    g_assert_true(fsearch_search_history_add_at(h, "flac", false, now));
    g_assert_true(fsearch_search_history_add_at(h, "flac 2024", true, now + 61 * G_USEC_PER_SEC));
    g_assert_cmpstr(item(h, 0), ==, "flac 2024");
    g_assert_cmpstr(item(h, 1), ==, "flac");
    fsearch_search_history_set_max_items(h, 3);
    fsearch_search_history_clear(h);
    g_assert_true(fsearch_search_history_add(h, "jpg", false));
    g_assert_true(fsearch_search_history_add(h, "mov", false));
    g_assert_true(fsearch_search_history_add(h, "jpg date:2025", false));
    g_assert_true(fsearch_search_history_add(h, "wav", false));
    g_assert_cmpstr(item(h, 1), ==, "jpg date:2025");

    // only the newest ones are kept
    g_assert_true(fsearch_search_history_add(h, "pdf", false));
    g_assert_cmpuint(fsearch_search_history_get_items(h)->len, ==, 3);
    g_assert_cmpstr(item(h, 2), ==, "jpg date:2025");
    fsearch_search_history_set_max_items(h, 2);
    g_assert_cmpuint(fsearch_search_history_get_items(h)->len, ==, 2);

    // saved and loaded, special characters included
    g_assert_true(fsearch_search_history_add(h, "a;b \"c\" \\d", false));
    g_autofree char *dir = g_dir_make_tmp("fsearch_history_XXXXXX", NULL);
    g_autofree char *path = g_build_filename(dir, "sub", "search_history", NULL);
    g_assert_true(fsearch_search_history_save(h, path));
    g_autoptr(FsearchSearchHistory) loaded = fsearch_search_history_new(10);
    g_assert_true(fsearch_search_history_load(loaded, path));
    g_assert_cmpuint(fsearch_search_history_get_items(loaded)->len, ==, 2);
    g_assert_cmpstr(item(loaded, 0), ==, "a;b \"c\" \\d");
    g_assert_cmpstr(item(loaded, 1), ==, "pdf");

    // turned off: forgets everything, and the file goes away
    fsearch_search_history_set_max_items(h, 0);
    g_assert_false(fsearch_search_history_add(h, "x", false));
    g_assert_true(fsearch_search_history_save(h, path));
    g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));

    g_autofree char *sub = g_path_get_dirname(path);
    g_rmdir(sub);
    g_rmdir(dir);
}

static void
test_classify(void) {
    g_assert_cmpint(fsearch_undo_classify_change("jp", "jpg"), ==, FSEARCH_UNDO_CHANGE_INSERT_CHAR);
    g_assert_cmpint(fsearch_undo_classify_change("jpg", "jg"), ==, FSEARCH_UNDO_CHANGE_DELETE_CHAR);
    g_assert_cmpint(fsearch_undo_classify_change("jpg", "xjpg"), ==, FSEARCH_UNDO_CHANGE_INSERT_CHAR);
    g_assert_cmpint(fsearch_undo_classify_change("fot", "fotö"), ==, FSEARCH_UNDO_CHANGE_INSERT_CHAR);
    g_assert_cmpint(fsearch_undo_classify_change("jpg", "jpg date"), ==, FSEARCH_UNDO_CHANGE_OTHER);
    g_assert_cmpint(fsearch_undo_classify_change("abc", "abd"), ==, FSEARCH_UNDO_CHANGE_REPLACE_WITH_CHAR);
    g_assert_cmpint(fsearch_undo_classify_change("*.jpg date:2025", "m"), ==, FSEARCH_UNDO_CHANGE_REPLACE_WITH_CHAR);
    g_assert_cmpint(fsearch_undo_classify_change("aa", "aaa"), ==, FSEARCH_UNDO_CHANGE_INSERT_CHAR);
    g_assert_cmpint(fsearch_undo_classify_change("aaa", "aa"), ==, FSEARCH_UNDO_CHANGE_DELETE_CHAR);
    g_assert_cmpint(fsearch_undo_classify_change("ab", "ba"), ==, FSEARCH_UNDO_CHANGE_OTHER);
    g_assert_cmpint(fsearch_undo_classify_change("abc", ""), ==, FSEARCH_UNDO_CHANGE_OTHER);
}

static void
type(FsearchUndoStack *s, const char *text_after_each_key[], int64_t *t) {
    for (guint i = 0; text_after_each_key[i]; ++i) {
        *t += 100 * 1000; // 0.1 s between keys
        fsearch_undo_stack_record(s, text_after_each_key[i], *t);
    }
}

static void
test_undo(void) {
    g_autoptr(FsearchUndoStack) s = fsearch_undo_stack_new(50);
    int64_t t = 0;

    // typing "jpg date" undoes per word
    const char *keys[] = {"j", "jp", "jpg", "jpg ", "jpg d", "jpg da", "jpg dat", "jpg date", NULL};
    type(s, keys, &t);
    g_autofree char *u1 = fsearch_undo_stack_undo(s);
    g_assert_cmpstr(u1, ==, "jpg ");
    g_autofree char *u2 = fsearch_undo_stack_undo(s);
    g_assert_cmpstr(u2, ==, "");
    g_assert_null(fsearch_undo_stack_undo(s));

    // and redo goes forward again
    g_autofree char *r1 = fsearch_undo_stack_redo(s);
    g_assert_cmpstr(r1, ==, "jpg ");
    g_autofree char *r2 = fsearch_undo_stack_redo(s);
    g_assert_cmpstr(r2, ==, "jpg date");
    g_assert_null(fsearch_undo_stack_redo(s));

    // a pause starts a new step
    t += 3 * 1000 * 1000;
    fsearch_undo_stack_record(s, "jpg date:", t);
    t += 100 * 1000;
    fsearch_undo_stack_record(s, "jpg date:2", t);
    g_autofree char *u3 = fsearch_undo_stack_undo(s);
    g_assert_cmpstr(u3, ==, "jpg date");

    // a new change after undo drops what could have been redone
    t += 100 * 1000;
    fsearch_undo_stack_record(s, "mov", t); // e.g. picked from the history
    g_assert_null(fsearch_undo_stack_redo(s));
    g_autofree char *u4 = fsearch_undo_stack_undo(s);
    g_assert_cmpstr(u4, ==, "jpg date");

    // clearing the field is its own step
    fsearch_undo_stack_reset(s, "abc");
    t += 100 * 1000;
    fsearch_undo_stack_record(s, "", t);
    g_autofree char *u5 = fsearch_undo_stack_undo(s);
    g_assert_cmpstr(u5, ==, "abc");

    // typing over selected text is one step together with the rest of the word
    fsearch_undo_stack_reset(s, "*.jpg date:2025");
    const char *keys3[] = {"m", "ma", "map", "map:", NULL};
    type(s, keys3, &t);
    g_autofree char *u8 = fsearch_undo_stack_undo(s);
    g_assert_cmpstr(u8, ==, "*.jpg date:2025");
    g_assert_null(fsearch_undo_stack_undo(s));

    // ... also when it arrives as two changes: the selection removed, then the character typed
    fsearch_undo_stack_reset(s, "*.jpg date:2025");
    t += 2 * G_USEC_PER_SEC;
    fsearch_undo_stack_record(s, "", t);
    fsearch_undo_stack_record(s, "m", t + 200);
    const char *keys6[] = {"ma", "map", "map:", NULL};
    type(s, keys6, &t);
    g_autofree char *u11 = fsearch_undo_stack_undo(s);
    g_assert_cmpstr(u11, ==, "*.jpg date:2025");
    // ... but clearing the field and typing later are two steps
    fsearch_undo_stack_reset(s, "abc");
    t += 2 * G_USEC_PER_SEC;
    fsearch_undo_stack_record(s, "", t);
    t += 500 * 1000;
    fsearch_undo_stack_record(s, "x", t);
    g_autofree char *u12 = fsearch_undo_stack_undo(s);
    g_assert_cmpstr(u12, ==, "");

    // a space typed after a pause sticks to the word before it
    fsearch_undo_stack_reset(s, "");
    const char *keys4[] = {"j", "jp", "jpg", NULL};
    type(s, keys4, &t);
    t += 4 * G_USEC_PER_SEC;
    const char *keys5[] = {"jpg ", "jpg d", "jpg da", NULL};
    type(s, keys5, &t);
    g_autofree char *u9 = fsearch_undo_stack_undo(s);
    g_assert_cmpstr(u9, ==, "jpg ");
    g_autofree char *u10 = fsearch_undo_stack_undo(s);
    g_assert_cmpstr(u10, ==, "");

    // deleting groups like typing; switching from typing to deleting starts a new step
    fsearch_undo_stack_reset(s, "");
    const char *keys2[] = {"a", "ab", "abc", "ab", "a", NULL};
    type(s, keys2, &t);
    g_autofree char *u6 = fsearch_undo_stack_undo(s);
    g_assert_cmpstr(u6, ==, "abc");
    g_autofree char *u7 = fsearch_undo_stack_undo(s);
    g_assert_cmpstr(u7, ==, "");
}

static void
test_undo_limit(void) {
    g_autoptr(FsearchUndoStack) s = fsearch_undo_stack_new(3);
    int64_t t = 0;
    const char *states[] = {"one", "two", "three", "four", "five"};
    for (guint i = 0; i < G_N_ELEMENTS(states); ++i) {
        t += 10 * 1000 * 1000;
        fsearch_undo_stack_record(s, states[i], t);
    }
    guint undos = 0;
    g_autofree char *last = NULL;
    char *text = NULL;
    while ((text = fsearch_undo_stack_undo(s))) {
        g_free(last);
        last = text;
        undos++;
    }
    g_assert_cmpuint(undos, ==, 3);
    g_assert_cmpstr(last, ==, "two");
}

int
main(int argc, char *argv[]) {
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/FSearch/search_history/history", test_history);
    g_test_add_func("/FSearch/search_history/classify", test_classify);
    g_test_add_func("/FSearch/search_history/undo", test_undo);
    g_test_add_func("/FSearch/search_history/undo_limit", test_undo_limit);
    return g_test_run();
}
