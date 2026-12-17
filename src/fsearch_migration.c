#define G_LOG_DOMAIN "fsearch-migration"

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include "fsearch_migration.h"
#include "fsearch_autostart.h"

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <string.h>

static void
copy_file(const char *from, const char *to) {
    if (!g_file_test(from, G_FILE_TEST_IS_REGULAR) || g_file_test(to, G_FILE_TEST_EXISTS)) {
        return;
    }
    g_autofree char *dir = g_path_get_dirname(to);
    g_mkdir_with_parents(dir, 0700);
    g_autoptr(GFile) source = g_file_new_for_path(from);
    g_autoptr(GFile) destination = g_file_new_for_path(to);
    g_autoptr(GError) error = NULL;
    if (!g_file_copy(source, destination, G_FILE_COPY_NONE, NULL, NULL, NULL, &error)) {
        g_warning("[migration] failed to copy %s: %s", from, error->message);
    }
}

// Only FSearch Everything made thumbnails, so they move instead of being copied
static void
move_thumbnails(void) {
    g_autofree char *old_cache = g_build_filename(g_get_user_cache_dir(), FSEARCH_FOLDER_NAME, NULL);
    g_autofree char *old_thumbnails = g_build_filename(old_cache, "thumbnails", NULL);
    g_autofree char *new_thumbnails = g_build_filename(g_get_user_cache_dir(), APP_FOLDER_NAME, "thumbnails", NULL);
    if (!g_file_test(old_thumbnails, G_FILE_TEST_IS_DIR) || g_file_test(new_thumbnails, G_FILE_TEST_EXISTS)) {
        return;
    }
    g_autofree char *parent = g_path_get_dirname(new_thumbnails);
    g_mkdir_with_parents(parent, 0700);
    if (g_rename(old_thumbnails, new_thumbnails) == 0) {
        // only removed if nothing else is in it
        g_rmdir(old_cache);
    }
}

// The login entry of the FSearch builds that could start in the background (FSearch itself has no --background)
static void
move_autostart_entry(void) {
    g_autofree char *old_path = g_build_filename(g_get_user_config_dir(), "autostart", FSEARCH_APP_ID ".desktop", NULL);
    g_autoptr(GKeyFile) key_file = g_key_file_new();
    if (!g_key_file_load_from_file(key_file, old_path, G_KEY_FILE_NONE, NULL)) {
        return;
    }
    g_autofree char *exec = g_key_file_get_string(key_file, G_KEY_FILE_DESKTOP_GROUP, G_KEY_FILE_DESKTOP_KEY_EXEC, NULL);
    if (!exec || !strstr(exec, "--background")) {
        // someone else's entry
        return;
    }
    const bool hidden = g_key_file_get_boolean(key_file, G_KEY_FILE_DESKTOP_GROUP, G_KEY_FILE_DESKTOP_KEY_HIDDEN, NULL);
    g_autoptr(GError) error = NULL;
    const gboolean disabled = !g_key_file_get_boolean(key_file, G_KEY_FILE_DESKTOP_GROUP, "X-GNOME-Autostart-enabled", &error)
                           && !error;
    if (!hidden && !disabled && !fsearch_autostart_set_enabled(true, NULL)) {
        // keep the old entry rather than losing the setting
        return;
    }
    g_unlink(old_path);
}

void
fsearch_migration_import_fsearch_data(void) {
    g_autofree char *config_dir = g_build_filename(g_get_user_config_dir(), APP_FOLDER_NAME, NULL);
    if (g_file_test(config_dir, G_FILE_TEST_EXISTS)) {
        return;
    }
    g_autofree char *old_config = g_build_filename(g_get_user_config_dir(), FSEARCH_FOLDER_NAME, "fsearch.conf", NULL);
    if (!g_file_test(old_config, G_FILE_TEST_IS_REGULAR)) {
        return;
    }
    g_message("[migration] taking over the settings and database of FSearch");

    g_autofree char *old_db = g_build_filename(g_get_user_data_dir(), FSEARCH_FOLDER_NAME, "fsearch.db", NULL);
    g_autofree char *new_db = g_build_filename(g_get_user_data_dir(), APP_FOLDER_NAME, "fsearch.db", NULL);
    copy_file(old_db, new_db);

    const char *state_files[] = {"fsearch.ini", "search_history"};
    for (guint i = 0; i < G_N_ELEMENTS(state_files); ++i) {
        g_autofree char *from = g_build_filename(g_get_user_state_dir(), FSEARCH_FOLDER_NAME, state_files[i], NULL);
        g_autofree char *to = g_build_filename(g_get_user_state_dir(), APP_FOLDER_NAME, state_files[i], NULL);
        copy_file(from, to);
    }

    move_thumbnails();
    move_autostart_entry();

    // Last: the settings folder existing means the import is done, so an interrupted import is finished next time
    g_autofree char *new_config = g_build_filename(config_dir, "fsearch.conf", NULL);
    copy_file(old_config, new_config);
}
