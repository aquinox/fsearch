#define G_LOG_DOMAIN "fsearch-autostart"

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include "fsearch_autostart.h"

#include <errno.h>
#include <gio/gio.h>
#include <glib/gi18n.h>
#include <glib/gstdio.h>
#include <string.h>

#define FSEARCH_AUTOSTART_APP_ID APP_ID

static char *
autostart_file_path(void) {
    return g_build_filename(g_get_user_config_dir(), "autostart", FSEARCH_AUTOSTART_APP_ID ".desktop", NULL);
}

static char *
autostart_exec_line(void) {
    if (g_file_test("/.flatpak-info", G_FILE_TEST_EXISTS)) {
        return g_strdup("flatpak run " FSEARCH_AUTOSTART_APP_ID " --background");
    }
    g_autofree char *binary = g_find_program_in_path(APP_BINARY_NAME);
    if (!binary) {
        return g_strdup(APP_BINARY_NAME " --background");
    }
    // The desktop entry spec only knows double quotes, and only needs them for reserved characters
    if (!strpbrk(binary, " \t\n\"'\\><~|&;$*?#()`")) {
        return g_strdup_printf("%s --background", binary);
    }
    GString *quoted = g_string_new("\"");
    for (const char *c = binary; *c; ++c) {
        if (*c == '"' || *c == '`' || *c == '$' || *c == '\\') {
            g_string_append_c(quoted, '\\');
        }
        g_string_append_c(quoted, *c);
    }
    g_string_append(quoted, "\" --background");
    return g_string_free(quoted, FALSE);
}

bool
fsearch_autostart_is_enabled(void) {
    g_autofree char *path = autostart_file_path();
    g_autoptr(GKeyFile) key_file = g_key_file_new();
    if (!g_key_file_load_from_file(key_file, path, G_KEY_FILE_NONE, NULL)) {
        return false;
    }
    const char *group = G_KEY_FILE_DESKTOP_GROUP;
    if (g_key_file_get_boolean(key_file, group, G_KEY_FILE_DESKTOP_KEY_HIDDEN, NULL)) {
        return false;
    }
    g_autoptr(GError) error = NULL;
    const gboolean enabled = g_key_file_get_boolean(key_file, group, "X-GNOME-Autostart-enabled", &error);
    if (error) {
        // Key not present: the entry is active
        return true;
    }
    return enabled;
}

bool
fsearch_autostart_set_enabled(bool enabled, GError **error) {
    g_autofree char *path = autostart_file_path();

    if (!enabled) {
        if (g_file_test(path, G_FILE_TEST_EXISTS) && g_unlink(path) != 0) {
            g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno), _("Failed to remove %s"), path);
            return false;
        }
        return true;
    }

    g_autofree char *dir = g_path_get_dirname(path);
    if (g_mkdir_with_parents(dir, 0700) != 0) {
        g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno), _("Failed to create %s"), dir);
        return false;
    }

    g_autofree char *exec = autostart_exec_line();
    g_autoptr(GKeyFile) key_file = g_key_file_new();
    const char *group = G_KEY_FILE_DESKTOP_GROUP;
    g_key_file_set_string(key_file, group, G_KEY_FILE_DESKTOP_KEY_TYPE, G_KEY_FILE_DESKTOP_TYPE_APPLICATION);
    g_key_file_set_string(key_file, group, G_KEY_FILE_DESKTOP_KEY_NAME, PACKAGE_NAME);
    g_key_file_set_string(key_file,
                          group,
                          G_KEY_FILE_DESKTOP_KEY_COMMENT,
                          "Keeps the " PACKAGE_NAME " database up to date in the background");
    g_key_file_set_string(key_file, group, G_KEY_FILE_DESKTOP_KEY_EXEC, exec);
    g_key_file_set_string(key_file, group, G_KEY_FILE_DESKTOP_KEY_ICON, FSEARCH_AUTOSTART_APP_ID);
    g_key_file_set_boolean(key_file, group, G_KEY_FILE_DESKTOP_KEY_TERMINAL, FALSE);
    g_key_file_set_boolean(key_file, group, "X-GNOME-Autostart-enabled", TRUE);
    // Don't compete with the rest of the desktop for disk access right at login
    g_key_file_set_string(key_file, group, "X-GNOME-Autostart-Delay", "5");

    return g_key_file_save_to_file(key_file, path, error);
}
