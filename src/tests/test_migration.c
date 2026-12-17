/*
 * The first start of FSearch Everything takes over FSearch's settings
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <string.h>

#include <config.h>
#include <src/fsearch_migration.h>

static char *root = NULL;

static char *
path_in(const char *first, ...) {
    va_list args;
    va_start(args, first);
    GString *path = g_string_new(root);
    for (const char *part = first; part; part = va_arg(args, const char *)) {
        g_string_append_c(path, G_DIR_SEPARATOR);
        g_string_append(path, part);
    }
    va_end(args);
    return g_string_free(path, FALSE);
}

static void
write_file(const char *path, const char *content) {
    g_autofree char *dir = g_path_get_dirname(path);
    g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
    g_assert_true(g_file_set_contents(path, content, -1, NULL));
}

static void
assert_file(const char *path, const char *expected) {
    g_autofree char *content = NULL;
    if (!g_file_get_contents(path, &content, NULL, NULL)) {
        g_error("%s is missing", path);
    }
    g_assert_cmpstr(content, ==, expected);
}

static void
test_nothing_to_take_over(void) {
    fsearch_migration_import_fsearch_data();
    g_autofree char *config_dir = path_in("config", APP_FOLDER_NAME, NULL);
    g_assert_false(g_file_test(config_dir, G_FILE_TEST_EXISTS));
}

static void
test_take_over(void) {
    g_autofree char *old_config = path_in("config", "fsearch", "fsearch.conf", NULL);
    g_autofree char *old_db = path_in("data", "fsearch", "fsearch.db", NULL);
    g_autofree char *old_ini = path_in("state", "fsearch", "fsearch.ini", NULL);
    g_autofree char *old_history = path_in("state", "fsearch", "search_history", NULL);
    g_autofree char *old_thumbnail = path_in("cache", "fsearch", "thumbnails", "large", "abc.png", NULL);
    g_autofree char *old_autostart = path_in("config", "autostart", "io.github.cboxdoerfer.FSearch.desktop", NULL);
    write_file(old_config, "[Interface]\nview_mode=1\n");
    write_file(old_db, "database");
    write_file(old_ini, "[State]\nlast_seen_version=0.3\n");
    write_file(old_history, "[History]\nsearches=*.arw;\n");
    write_file(old_thumbnail, "png");
    write_file(old_autostart, "[Desktop Entry]\nType=Application\nName=FSearch\nExec=/usr/bin/fsearch --background\n");

    fsearch_migration_import_fsearch_data();

    g_autofree char *new_config = path_in("config", APP_FOLDER_NAME, "fsearch.conf", NULL);
    g_autofree char *new_db = path_in("data", APP_FOLDER_NAME, "fsearch.db", NULL);
    g_autofree char *new_ini = path_in("state", APP_FOLDER_NAME, "fsearch.ini", NULL);
    g_autofree char *new_history = path_in("state", APP_FOLDER_NAME, "search_history", NULL);
    g_autofree char *new_thumbnail = path_in("cache", APP_FOLDER_NAME, "thumbnails", "large", "abc.png", NULL);
    g_autofree char *new_autostart = path_in("config", "autostart", APP_ID ".desktop", NULL);
    assert_file(new_config, "[Interface]\nview_mode=1\n");
    assert_file(new_db, "database");
    assert_file(new_ini, "[State]\nlast_seen_version=0.3\n");
    assert_file(new_history, "[History]\nsearches=*.arw;\n");
    assert_file(new_thumbnail, "png");

    // FSearch keeps its own settings and database
    assert_file(old_config, "[Interface]\nview_mode=1\n");
    assert_file(old_db, "database");
    // thumbnails and the login entry moved
    g_autofree char *old_cache = path_in("cache", "fsearch", NULL);
    g_assert_false(g_file_test(old_cache, G_FILE_TEST_EXISTS));
    g_assert_false(g_file_test(old_autostart, G_FILE_TEST_EXISTS));
    g_autoptr(GKeyFile) autostart = g_key_file_new();
    g_assert_true(g_key_file_load_from_file(autostart, new_autostart, G_KEY_FILE_NONE, NULL));
    g_autofree char *exec = g_key_file_get_string(autostart, "Desktop Entry", "Exec", NULL);
    // with the full path when FSearch Everything is installed on the machine running the test
    g_assert_true(g_str_has_suffix(exec, APP_BINARY_NAME " --background"));
    g_assert_true(g_strcmp0(exec, APP_BINARY_NAME " --background") == 0 || g_str_has_prefix(exec, "/"));

    // Only once: later changes to FSearch's settings aren't copied again
    write_file(old_config, "[Interface]\nview_mode=0\n");
    fsearch_migration_import_fsearch_data();
    assert_file(new_config, "[Interface]\nview_mode=1\n");
}

static void
test_foreign_autostart_entry(void) {
    // A fresh start again, with a login entry FSearch Everything didn't make
    g_autofree char *new_config = path_in("config", APP_FOLDER_NAME, "fsearch.conf", NULL);
    g_autofree char *new_config_dir = path_in("config", APP_FOLDER_NAME, NULL);
    g_unlink(new_config);
    g_rmdir(new_config_dir);
    g_autofree char *new_autostart = path_in("config", "autostart", APP_ID ".desktop", NULL);
    g_unlink(new_autostart);
    g_autofree char *old_autostart = path_in("config", "autostart", "io.github.cboxdoerfer.FSearch.desktop", NULL);
    write_file(old_autostart, "[Desktop Entry]\nType=Application\nName=FSearch\nExec=fsearch --minimized\n");

    fsearch_migration_import_fsearch_data();

    g_assert_true(g_file_test(new_config, G_FILE_TEST_IS_REGULAR));
    g_assert_true(g_file_test(old_autostart, G_FILE_TEST_IS_REGULAR));
    g_assert_false(g_file_test(new_autostart, G_FILE_TEST_EXISTS));
}

int
main(int argc, char *argv[]) {
    // before anything asks GLib for these folders
    root = g_dir_make_tmp("fsearch_migration_XXXXXX", NULL);
    const char *folders[][2] = {{"XDG_CONFIG_HOME", "config"},
                                {"XDG_DATA_HOME", "data"},
                                {"XDG_STATE_HOME", "state"},
                                {"XDG_CACHE_HOME", "cache"}};
    for (guint i = 0; i < G_N_ELEMENTS(folders); ++i) {
        g_autofree char *path = g_build_filename(root, folders[i][1], NULL);
        g_setenv(folders[i][0], path, TRUE);
    }
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/FSearch/migration/nothing_to_take_over", test_nothing_to_take_over);
    g_test_add_func("/FSearch/migration/take_over", test_take_over);
    g_test_add_func("/FSearch/migration/foreign_autostart_entry", test_foreign_autostart_entry);
    const int result = g_test_run();

    g_autofree char *command = g_strdup_printf("rm -rf '%s'", root);
    g_assert_cmpint(system(command), ==, 0);
    g_free(root);
    return result;
}
