#include "fsearch_preferences_dialog.h"
#include "fsearch.h"
#include "fsearch_thumbnail_cache.h"

#include "fsearch_autostart.h"
#include "fsearch_config.h"
#include "fsearch_database_preferences_widget.h"
#include "fsearch_filter_manager.h"
#include "fsearch_filter_preferences_widget.h"

#include <gdk/gdkevents.h>
#include <glib-object.h>
#include <glib.h>
#include <glib/gi18n.h>
#include <gtk/gtk.h>
#include <stdio.h>

struct _FsearchPreferencesDialog {
    GtkDialog parent_instance;

    FsearchConfig *config;
    FsearchConfig *config_old;

    // Interface page
    GtkWidget *help_stack;
    GtkWidget *help_description;
    GtkWidget *help_expander;

    FsearchFilterPreferencesWidget *filter_pref_widget;
    FsearchDatabasePreferencesWidget *database_pref_widget;

    guint help_reset_timeout_id;

    GtkNotebook *main_notebook;

    // Interface page
    GtkToggleButton *enable_dark_theme_button;
    GtkToggleButton *show_menubar_button;
    GtkToggleButton *show_tooltips_button;
    GtkToggleButton *restore_win_size_button;
    GtkToggleButton *exit_on_escape_button;
    GtkToggleButton *restore_sort_order_button;
    GtkToggleButton *restore_column_config_button;
    GtkToggleButton *double_click_path_button;
    GtkToggleButton *single_click_open_button;
    GtkToggleButton *launch_desktop_files_button;
    GtkToggleButton *show_icons_button;
    GtkToggleButton *highlight_search_terms;
    GtkToggleButton *show_base_2_units;
    GtkComboBox *action_after_file_open;
    GtkToggleButton *action_after_file_open_keyboard;
    GtkToggleButton *action_after_file_open_mouse;
    GtkToggleButton *show_indexing_status_button;
    GtkToggleButton *keep_running_button;
    GtkToggleButton *autostart_button;
    GtkToggleButton *quick_rescan_button;
    GtkToggleButton *mount_drives_button;
    GtkToggleButton *size_date_descending_button;
    GtkComboBox *folder_sort_mode_combo;

    // Search page
    GtkToggleButton *auto_search_in_path_button;
    GtkToggleButton *auto_match_case_button;
    GtkToggleButton *search_as_you_type_button;
    GtkSpinButton *search_history_spin;
    GtkToggleButton *thumbnail_cleanup_button;
    GtkSpinButton *thumbnail_cleanup_days_spin;
    GtkWidget *clear_thumbnails_button;
    GtkLabel *thumbnail_usage_label;
    GCancellable *thumbnail_cancellable;
    GtkToggleButton *hide_results_button;

    GtkFrame *filter_frame;

    // Dialog page
    GtkToggleButton *show_dialog_failed_opening;
};

enum { PROP_0, PROP_CONFIG, NUM_PROPERTIES };

static GParamSpec *properties[NUM_PROPERTIES];

G_DEFINE_TYPE(FsearchPreferencesDialog, fsearch_preferences_dialog, GTK_TYPE_DIALOG)

static gboolean
help_reset(gpointer user_data) {
    FsearchPreferencesDialog *self = FSEARCH_PREFERENCES_DIALOG(user_data);
    if (self->help_stack != NULL) {
        gtk_stack_set_visible_child(GTK_STACK(self->help_stack), GTK_WIDGET(self->help_description));
    }
    g_source_remove(self->help_reset_timeout_id);
    self->help_reset_timeout_id = 0;
    return G_SOURCE_REMOVE;
}

static gboolean
on_help_reset(GtkWidget *widget, GdkEvent *event, gpointer user_data) {
    FsearchPreferencesDialog *self = FSEARCH_PREFERENCES_DIALOG(user_data);
    if (self->help_expander && !gtk_expander_get_expanded(GTK_EXPANDER(self->help_expander))) {
        return GDK_EVENT_PROPAGATE;
    }
    self->help_reset_timeout_id = g_timeout_add(200, help_reset, self);
    return GDK_EVENT_PROPAGATE;
}

static gboolean
on_help_show(GtkWidget *widget, int x, int y, gboolean keyboard_mode, GtkTooltip *tooltip, gpointer user_data) {
    FsearchPreferencesDialog *self = FSEARCH_PREFERENCES_DIALOG(gtk_widget_get_toplevel(widget));
    g_return_val_if_fail(self, GDK_EVENT_PROPAGATE);

    if (self->help_expander && !gtk_expander_get_expanded(GTK_EXPANDER(self->help_expander))) {
        return GDK_EVENT_PROPAGATE;
    }

    if (self->help_reset_timeout_id != 0) {
        g_source_remove(self->help_reset_timeout_id);
        self->help_reset_timeout_id = 0;
    }
    if (self->help_stack != NULL) {
        gtk_stack_set_visible_child(GTK_STACK(self->help_stack), GTK_WIDGET(user_data));
    }
    return GDK_EVENT_PROPAGATE;
}

void
fsearch_preferences_dialog_bind_help(FsearchPreferencesDialog *self, GtkWidget *control, const char *help_page_name) {
    g_return_if_fail(FSEARCH_IS_PREFERENCES_DIALOG(self));
    g_return_if_fail(GTK_IS_WIDGET(control));

    GtkWidget *page = gtk_stack_get_child_by_name(GTK_STACK(self->help_stack), help_page_name);
    g_return_if_fail(page);

    // drop any static tooltip so only the dynamic help panel responds
    gtk_widget_set_tooltip_text(control, NULL);
    gtk_widget_set_tooltip_markup(control, NULL);
    gtk_widget_set_has_tooltip(control, TRUE);

    g_signal_connect(control, "query-tooltip", G_CALLBACK(on_help_show), page);
    g_signal_connect(control, "leave-notify-event", G_CALLBACK(on_help_reset), self);
    g_signal_connect(control, "focus-out-event", G_CALLBACK(on_help_reset), self);
}

// region Thumbnails

typedef struct {
    uint64_t bytes;
    guint num_files;
    guint num_removed;
} ThumbnailCacheInfo;

static void
thumbnail_cache_thread(GTask *task, gpointer source_object, gpointer task_data, GCancellable *cancellable) {
    const bool clear = GPOINTER_TO_INT(task_data);
    g_autofree char *cache_dir = fsearch_thumbnail_cache_get_dir();
    ThumbnailCacheInfo *info = g_new0(ThumbnailCacheInfo, 1);
    if (clear) {
        info->num_removed = fsearch_thumbnail_cache_clear(cache_dir);
    }
    info->bytes = fsearch_thumbnail_cache_get_disk_usage(cache_dir, &info->num_files);
    g_task_return_pointer(task, info, g_free);
}

static void
on_thumbnail_cache_info(GObject *source, GAsyncResult *result, gpointer user_data) {
    g_autofree ThumbnailCacheInfo *info = g_task_propagate_pointer(G_TASK(result), NULL);
    if (!info) {
        return;
    }
    if (GPOINTER_TO_INT(g_task_get_task_data(G_TASK(result)))) {
        // the thumbnails in memory are gone too
        fsearch_application_thumbnails_cleared(FSEARCH_APPLICATION_DEFAULT);
    }
    FsearchPreferencesDialog *self = FSEARCH_PREFERENCES_DIALOG(source);
    if (g_cancellable_is_cancelled(self->thumbnail_cancellable)) {
        // the dialog was closed meanwhile
        return;
    }
    g_autofree char *size = g_format_size(info->bytes);
    g_autofree char *text = g_strdup_printf(ngettext("%s in use (%u file)", "%s in use (%u files)", info->num_files),
                                            size,
                                            info->num_files);
    gtk_label_set_text(self->thumbnail_usage_label, text);
    gtk_widget_set_sensitive(self->clear_thumbnails_button, info->num_files > 0);
}

static void
run_thumbnail_cache_task(FsearchPreferencesDialog *self, bool clear) {
    GTask *task = g_task_new(self, NULL, on_thumbnail_cache_info, NULL);
    g_task_set_task_data(task, GINT_TO_POINTER(clear), NULL);
    g_task_run_in_thread(task, thumbnail_cache_thread);
    g_object_unref(task);
}

static void
on_dialog_destroy(GtkWidget *widget, gpointer user_data) {
    // Its labels are gone now: thumbnail work that finishes later must not touch them
    FsearchPreferencesDialog *self = FSEARCH_PREFERENCES_DIALOG(widget);
    if (self->thumbnail_cancellable) {
        g_cancellable_cancel(self->thumbnail_cancellable);
    }
}

static void
update_thumbnail_usage(FsearchPreferencesDialog *self) {
    gtk_label_set_text(self->thumbnail_usage_label, "");
    run_thumbnail_cache_task(self, false);
}

static void
on_clear_thumbnails_response(GtkDialog *dialog, int response, gpointer user_data) {
    FsearchPreferencesDialog *self = user_data;
    gtk_widget_destroy(GTK_WIDGET(dialog));
    if (response != GTK_RESPONSE_OK) {
        return;
    }
    gtk_widget_set_sensitive(self->clear_thumbnails_button, FALSE);
    gtk_label_set_text(self->thumbnail_usage_label, _("Clearing…"));
    run_thumbnail_cache_task(self, true);
}

static void
on_clear_thumbnails_button_clicked(GtkButton *button, gpointer user_data) {
    FsearchPreferencesDialog *self = FSEARCH_PREFERENCES_DIALOG(user_data);
    GtkWidget *dialog = gtk_message_dialog_new(GTK_WINDOW(self),
                                               GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
                                               GTK_MESSAGE_QUESTION,
                                               GTK_BUTTONS_NONE,
                                               "%s",
                                               _("Clear all thumbnails?"));
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog),
                                             "%s",
                                             _("They are made again when you look at the pictures and videos again, "
                                               "which takes a moment for each one. Thumbnails of your file manager "
                                               "aren't affected."));
    gtk_dialog_add_buttons(GTK_DIALOG(dialog), _("_Cancel"), GTK_RESPONSE_CANCEL, _("Clear"), GTK_RESPONSE_OK, NULL);
    GtkWidget *clear_button = gtk_dialog_get_widget_for_response(GTK_DIALOG(dialog), GTK_RESPONSE_OK);
    gtk_style_context_add_class(gtk_widget_get_style_context(clear_button), GTK_STYLE_CLASS_DESTRUCTIVE_ACTION);
    g_signal_connect(dialog, "response", G_CALLBACK(on_clear_thumbnails_response), self);
    gtk_widget_show(dialog);
}

// endregion

static void
update_config(FsearchPreferencesDialog *self) {
    self->config->enable_dark_theme = gtk_toggle_button_get_active(self->enable_dark_theme_button);
    self->config->show_menubar = !gtk_toggle_button_get_active(self->show_menubar_button);
    self->config->enable_list_tooltips = gtk_toggle_button_get_active(self->show_tooltips_button);
    self->config->restore_window_size = gtk_toggle_button_get_active(self->restore_win_size_button);
    self->config->restore_column_config = gtk_toggle_button_get_active(self->restore_column_config_button);
    self->config->restore_sort_order = gtk_toggle_button_get_active(self->restore_sort_order_button);
    self->config->exit_on_escape = gtk_toggle_button_get_active(self->exit_on_escape_button);
    self->config->double_click_path = gtk_toggle_button_get_active(self->double_click_path_button);
    self->config->single_click_open = gtk_toggle_button_get_active(self->single_click_open_button);
    self->config->launch_desktop_files = gtk_toggle_button_get_active(self->launch_desktop_files_button);
    self->config->show_listview_icons = gtk_toggle_button_get_active(self->show_icons_button);
    self->config->highlight_search_terms = gtk_toggle_button_get_active(self->highlight_search_terms);
    self->config->show_base_2_units = gtk_toggle_button_get_active(self->show_base_2_units);
    self->config->action_after_file_open_keyboard = gtk_toggle_button_get_active(self->action_after_file_open_keyboard);
    self->config->action_after_file_open_mouse = gtk_toggle_button_get_active(self->action_after_file_open_mouse);
    self->config->show_indexing_status = gtk_toggle_button_get_active(self->show_indexing_status_button);
    self->config->auto_search_in_path = gtk_toggle_button_get_active(self->auto_search_in_path_button);
    self->config->auto_match_case = gtk_toggle_button_get_active(self->auto_match_case_button);
    self->config->search_as_you_type = gtk_toggle_button_get_active(self->search_as_you_type_button);
    // take a number that was typed but not confirmed yet
    gtk_spin_button_update(self->search_history_spin);
    self->config->search_history_size = gtk_spin_button_get_value_as_int(self->search_history_spin);
    self->config->thumbnail_cleanup = gtk_toggle_button_get_active(self->thumbnail_cleanup_button);
    gtk_spin_button_update(self->thumbnail_cleanup_days_spin);
    self->config->thumbnail_cleanup_days = gtk_spin_button_get_value_as_int(self->thumbnail_cleanup_days_spin);
    self->config->hide_results_on_empty_search = gtk_toggle_button_get_active(self->hide_results_button);
    self->config->show_dialog_failed_opening = gtk_toggle_button_get_active(self->show_dialog_failed_opening);

    self->config->action_after_file_open = gtk_combo_box_get_active(self->action_after_file_open);
    self->config->keep_running_in_background = gtk_toggle_button_get_active(self->keep_running_button);
    self->config->quick_rescan = gtk_toggle_button_get_active(self->quick_rescan_button);
    self->config->mount_drives_on_startup = gtk_toggle_button_get_active(self->mount_drives_button);
    self->config->sort_size_and_date_descending_first = gtk_toggle_button_get_active(self->size_date_descending_button);
    self->config->folder_sort_mode = fsearch_folder_sort_mode_sanitize(
        gtk_combo_box_get_active(self->folder_sort_mode_combo));

    // Autostart lives outside the config file (it's an XDG autostart entry), so only touch it when it changed
    const bool autostart = gtk_toggle_button_get_active(self->autostart_button);
    if (autostart != fsearch_autostart_is_enabled()) {
        g_autoptr(GError) error = NULL;
        if (!fsearch_autostart_set_enabled(autostart, &error)) {
            g_warning("[preferences] failed to update autostart entry: %s", error ? error->message : "unknown error");
        }
    }

    g_clear_pointer(&self->config->filters, fsearch_filter_manager_unref);
    self->config->filters = fsearch_filter_preferences_widget_get_filter_manager(self->filter_pref_widget);

    g_clear_object(&self->config->includes);
    self->config->includes = fsearch_database_preferences_widget_get_include_manager(self->database_pref_widget);

    g_clear_object(&self->config->excludes);
    self->config->excludes = fsearch_database_preferences_widget_get_exclude_manager(self->database_pref_widget);
}

static void
on_action_after_file_open_changed(GtkComboBox *widget, gpointer user_data) {
    int active = gtk_combo_box_get_active(widget);
    if (active != ACTION_AFTER_OPEN_NOTHING) {
        gtk_widget_set_sensitive(GTK_WIDGET(user_data), TRUE);
    }
    else {
        gtk_widget_set_sensitive(GTK_WIDGET(user_data), FALSE);
    }
}

static void
fsearch_preferences_dialog_get_property(GObject *object, guint prop_id, GValue *value, GParamSpec *pspec) {
    FsearchPreferencesDialog *self = FSEARCH_PREFERENCES_DIALOG(object);

    switch (prop_id) {
    case PROP_CONFIG:
        g_value_set_pointer(value, self->config);
        break;
    default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
        break;
    }
}

static void
fsearch_preferences_dialog_set_property(GObject *object, guint prop_id, const GValue *value, GParamSpec *pspec) {
    FsearchPreferencesDialog *self = FSEARCH_PREFERENCES_DIALOG(object);

    switch (prop_id) {
    case PROP_CONFIG:
        self->config = config_copy(g_value_get_pointer(value));
        self->config_old = config_copy(g_value_get_pointer(value));
        break;
    default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
        break;
    }
}

static void
fsearch_preferences_dialog_dispose(GObject *object) {
    FsearchPreferencesDialog *self = FSEARCH_PREFERENCES_DIALOG(object);

    g_clear_pointer(&self->config, config_free);
    g_clear_pointer(&self->config_old, config_free);

    G_OBJECT_CLASS(fsearch_preferences_dialog_parent_class)->dispose(object);
}

static void
fsearch_preferences_dialog_finalize(GObject *object) {
    FsearchPreferencesDialog *self = FSEARCH_PREFERENCES_DIALOG(object);
    g_clear_object(&self->thumbnail_cancellable);

    if (self->help_reset_timeout_id) {
        g_source_remove(self->help_reset_timeout_id);
        self->help_reset_timeout_id = 0;
    }

    G_OBJECT_CLASS(fsearch_preferences_dialog_parent_class)->finalize(object);
}

static void
fsearch_preferences_dialog_constructed(GObject *object) {
    FsearchPreferencesDialog *self = FSEARCH_PREFERENCES_DIALOG(object);

    G_OBJECT_CLASS(fsearch_preferences_dialog_parent_class)->constructed(object);

    self->filter_pref_widget = fsearch_filter_preferences_widget_new(self->config_old->filters);
    gtk_container_add(GTK_CONTAINER(self->filter_frame), GTK_WIDGET(self->filter_pref_widget));
    gtk_widget_show(GTK_WIDGET(self->filter_pref_widget));

    self->database_pref_widget = fsearch_database_preferences_widget_new(self->config_old->includes,
                                                                          self->config_old->excludes);
    gtk_notebook_append_page(self->main_notebook, GTK_WIDGET(self->database_pref_widget), gtk_label_new(_("Database")));
    gtk_widget_show(GTK_WIDGET(self->database_pref_widget));
    fsearch_database_preferences_widget_setup_help(self->database_pref_widget, self);

    gtk_toggle_button_set_active(self->enable_dark_theme_button, self->config_old->enable_dark_theme);
    gtk_toggle_button_set_active(self->show_menubar_button, !self->config_old->show_menubar);
    gtk_toggle_button_set_active(self->show_tooltips_button, self->config_old->enable_list_tooltips);
    gtk_toggle_button_set_active(self->restore_win_size_button, self->config_old->restore_window_size);
    gtk_toggle_button_set_active(self->restore_column_config_button, self->config_old->restore_column_config);
    gtk_toggle_button_set_active(self->restore_sort_order_button, self->config_old->restore_sort_order);
    gtk_toggle_button_set_active(self->exit_on_escape_button, self->config_old->exit_on_escape);
    gtk_toggle_button_set_active(self->double_click_path_button, self->config_old->double_click_path);
    gtk_toggle_button_set_active(self->single_click_open_button, self->config_old->single_click_open);
    gtk_toggle_button_set_active(self->launch_desktop_files_button, self->config_old->launch_desktop_files);
    gtk_toggle_button_set_active(self->show_icons_button, self->config_old->show_listview_icons);
    gtk_toggle_button_set_active(self->highlight_search_terms, self->config_old->highlight_search_terms);
    gtk_toggle_button_set_active(self->show_base_2_units, self->config_old->show_base_2_units);
    gtk_toggle_button_set_active(self->action_after_file_open_keyboard,
                                 self->config_old->action_after_file_open_keyboard);
    gtk_toggle_button_set_active(self->action_after_file_open_mouse, self->config_old->action_after_file_open_mouse);
    gtk_toggle_button_set_active(self->show_indexing_status_button, self->config_old->show_indexing_status);
    gtk_toggle_button_set_active(self->auto_search_in_path_button, self->config_old->auto_search_in_path);
    gtk_toggle_button_set_active(self->auto_match_case_button, self->config_old->auto_match_case);
    gtk_toggle_button_set_active(self->search_as_you_type_button, self->config_old->search_as_you_type);
    gtk_spin_button_set_value(self->search_history_spin, self->config_old->search_history_size);
    gtk_toggle_button_set_active(self->thumbnail_cleanup_button, self->config_old->thumbnail_cleanup);
    gtk_spin_button_set_value(self->thumbnail_cleanup_days_spin, MAX(1, self->config_old->thumbnail_cleanup_days));
    g_object_bind_property(self->thumbnail_cleanup_button,
                           "active",
                           self->thumbnail_cleanup_days_spin,
                           "sensitive",
                           G_BINDING_SYNC_CREATE);
    self->thumbnail_cancellable = g_cancellable_new();
    g_signal_connect(self, "destroy", G_CALLBACK(on_dialog_destroy), NULL);
    update_thumbnail_usage(self);
    gtk_toggle_button_set_active(self->hide_results_button, self->config_old->hide_results_on_empty_search);
    gtk_toggle_button_set_active(self->show_dialog_failed_opening, self->config_old->show_dialog_failed_opening);

    gtk_combo_box_set_active(self->action_after_file_open, self->config_old->action_after_file_open);

    gtk_toggle_button_set_active(self->keep_running_button, self->config_old->keep_running_in_background);
    gtk_toggle_button_set_active(self->autostart_button, fsearch_autostart_is_enabled());
    gtk_toggle_button_set_active(self->quick_rescan_button, self->config_old->quick_rescan);
    gtk_toggle_button_set_active(self->mount_drives_button, self->config_old->mount_drives_on_startup);
    gtk_toggle_button_set_active(self->size_date_descending_button,
                                 self->config_old->sort_size_and_date_descending_first);
    gtk_combo_box_set_active(self->folder_sort_mode_combo, self->config_old->folder_sort_mode);
}

static void
fsearch_preferences_dialog_class_init(FsearchPreferencesDialogClass *klass) {
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    GtkWidgetClass *widget_class = GTK_WIDGET_CLASS(klass);

    object_class->finalize = fsearch_preferences_dialog_finalize;
    object_class->dispose = fsearch_preferences_dialog_dispose;
    object_class->constructed = fsearch_preferences_dialog_constructed;
    object_class->set_property = fsearch_preferences_dialog_set_property;
    object_class->get_property = fsearch_preferences_dialog_get_property;

    properties[PROP_CONFIG] = g_param_spec_pointer("config",
                                                   "Configuration",
                                                   "The configuration which will be used to fill the dialog with and "
                                                   "which will be modified by the dialog"
                                                   "default",
                                                   (G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY |
                                                    G_PARAM_STATIC_STRINGS));

    g_object_class_install_properties(object_class, NUM_PROPERTIES, properties);

    gtk_widget_class_set_template_from_resource(widget_class,
                                                "/io/github/cboxdoerfer/fsearch/ui/fsearch_preferences.ui");

    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, help_stack);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, help_description);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, help_expander);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, main_notebook);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, enable_dark_theme_button);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, show_menubar_button);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, show_tooltips_button);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, restore_win_size_button);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, exit_on_escape_button);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, restore_sort_order_button);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, restore_column_config_button);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, double_click_path_button);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, single_click_open_button);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, launch_desktop_files_button);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, show_icons_button);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, highlight_search_terms);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, show_base_2_units);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, action_after_file_open);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, action_after_file_open_keyboard);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, action_after_file_open_mouse);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, show_indexing_status_button);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, keep_running_button);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, autostart_button);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, quick_rescan_button);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, mount_drives_button);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, size_date_descending_button);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, folder_sort_mode_combo);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, auto_search_in_path_button);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, auto_match_case_button);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, search_as_you_type_button);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, search_history_spin);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, thumbnail_cleanup_button);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, thumbnail_cleanup_days_spin);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, clear_thumbnails_button);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, thumbnail_usage_label);
    gtk_widget_class_bind_template_callback(widget_class, on_clear_thumbnails_button_clicked);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, hide_results_button);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, filter_frame);
    gtk_widget_class_bind_template_child(widget_class, FsearchPreferencesDialog, show_dialog_failed_opening);

    gtk_widget_class_bind_template_callback(widget_class, on_help_show);
    gtk_widget_class_bind_template_callback(widget_class, on_help_reset);
    gtk_widget_class_bind_template_callback(widget_class, on_action_after_file_open_changed);
}

static void
fsearch_preferences_dialog_init(FsearchPreferencesDialog *self) {
    g_assert(FSEARCH_IS_PREFERENCES_DIALOG(self));

    gtk_widget_init_template(GTK_WIDGET(self));

    gtk_dialog_add_button(GTK_DIALOG(self), _("_Cancel"), GTK_RESPONSE_CANCEL);
    gtk_dialog_add_button(GTK_DIALOG(self), _("_OK"), GTK_RESPONSE_OK);
}

FsearchPreferencesDialog *
fsearch_preferences_dialog_new(GtkWindow *parent, FsearchConfig *config) {
    FsearchPreferencesDialog *self = g_object_new(FSEARCH_PREFERENCES_DIALOG_TYPE, "config", config, NULL);
    if (parent) {
        gtk_window_set_transient_for(GTK_WINDOW(self), parent);
    }
    return self;
}

FsearchConfig *
fsearch_preferences_dialog_get_config(FsearchPreferencesDialog *self) {
    g_return_val_if_fail(self, NULL);
    update_config(self);
    return config_copy(self->config);
}

void
fsearch_preferences_dialog_set_page(FsearchPreferencesDialog *self, FsearchPreferencesDialogPage page) {
    g_return_if_fail(self);

    switch (page) {
    case FSEARCH_PREFERENCES_DIALOG_PAGE_GENERAL:
        gtk_notebook_set_current_page(GTK_NOTEBOOK(self->main_notebook), 0);
        break;
    case FSEARCH_PREFERENCES_DIALOG_PAGE_SEARCH:
        gtk_notebook_set_current_page(GTK_NOTEBOOK(self->main_notebook), 1);
        break;
    case FSEARCH_PREFERENCES_DIALOG_PAGE_DATABASE:
        gtk_notebook_set_current_page(GTK_NOTEBOOK(self->main_notebook), 2);
        break;
    default:
        gtk_notebook_set_current_page(GTK_NOTEBOOK(self->main_notebook), 0);
    }
}