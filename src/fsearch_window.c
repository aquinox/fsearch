/*
   FSearch - A fast file search utility
   Copyright © 2026 Christian Boxdörfer

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; either version 2 of the License, or
   (at your option) any later version.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, see <http://www.gnu.org/licenses/>.
   */

#define G_LOG_DOMAIN "fsearch-window"

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include "fsearch_config.h"
#include "fsearch_database.h"
#include "fsearch_database_entry.h"
#include "fsearch_database_info.h"
#include "fsearch_database_search_info.h"
#include "fsearch_grid_view.h"
#include "fsearch_list_view.h"
#include "fsearch_listview_popup.h"
#include "fsearch_result_view.h"
#include "fsearch_undo_stack.h"
#include "fsearch_statusbar.h"
#include "fsearch_window.h"
#include "fsearch_window_actions.h"
#include <glib/gi18n.h>

struct _FsearchApplicationWindow {
    GtkApplicationWindow parent_instance;

    // The results as thumbnails
    GtkWidget *results_stack;
    GtkWidget *gridview_scrolled_window;
    GtkWidget *view_mode_button;
    GtkWidget *view_mode_image;
    FsearchGridView *grid_view;

    // Ctrl+Z / Ctrl+Y in the search field, and when a search counts as used for the history
    FsearchUndoStack *search_undo;
    bool applying_undo;
    guint search_history_timeout_id;

    GtkWidget *app_menu;
    GtkWidget *filter_combobox;
    GtkWidget *filter_revealer;
    GtkWidget *headerbar_box;
    GtkWidget *listview_scrolled_window;
    GtkWidget *main_box;
    GtkWidget *menu_box;
    GtkWidget *overlay_database_empty;
    GtkWidget *overlay_database_loading;
    GtkWidget *overlay_database_updating;
    GtkWidget *overlay_query_empty;
    GtkWidget *overlay_results_empty;
    GtkWidget *overlay_results_sorting;
    GtkWidget *popover_update_button_stack;
    GtkWidget *search_box;
    GtkWidget *search_button_revealer;
    GtkWidget *search_entry;
    GtkWidget *main_stack;
    GtkWidget *main_database_overlay_stack;
    GtkWidget *main_result_overlay;
    GtkWidget *main_search_overlay_stack;

    GtkWidget *statusbar;

    char *active_filter_name;

    FsearchDatabase *db;
    FsearchDatabaseWork *work_search;
    FsearchDatabaseWork *work_sort;

    guint apply_overlay_timeout_id;
    int32_t apply_depth;
    bool applying_overlay_shown;

    uint32_t num_files_selected;
    uint32_t num_folders_selected;

    FsearchResultView *result_view;
};

typedef enum {
    OVERLAY_DATABASE,
    OVERLAY_DATABASE_EMPTY,
    OVERLAY_DATABASE_LOADING,
    OVERLAY_DATABASE_UPDATING,
    OVERLAY_QUERY_EMPTY,
    OVERLAY_RESULTS,
    OVERLAY_RESULTS_EMPTY,
    OVERLAY_RESULTS_SORTING,
    NUM_OVERLAYS,
} FsearchOverlay;

G_DEFINE_TYPE(FsearchApplicationWindow, fsearch_application_window, GTK_TYPE_APPLICATION_WINDOW)

static void
commit_search_to_history(FsearchApplicationWindow *win, bool extends_previous);

static gboolean
on_fsearch_window_key_press_event(GtkWidget *widget, GdkEventKey *event, gpointer user_data);

static void
perform_search(FsearchApplicationWindow *win);

static void
show_overlay(FsearchApplicationWindow *win, FsearchOverlay overlay);

static void
fsearch_window_set_overlay_for_database_state(FsearchApplicationWindow *win, uint32_t num_items);

static void
on_filter_combobox_changed(GtkComboBox *widget, gpointer user_data);

static void
modify_selection(FsearchApplicationWindow *self, FsearchSelectionType type, int32_t start_idx, int32_t end_idx) {
    const guint win_id = gtk_application_window_get_id(GTK_APPLICATION_WINDOW(self));
    g_autoptr(FsearchDatabaseWork) work = fsearch_database_work_new_modify_selection(win_id, type, start_idx, end_idx);
    fsearch_database_queue_work(self->db, work);
}

static void
redraw_listview(FsearchApplicationWindow *self) {
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(self));
    gtk_widget_queue_draw(GTK_WIDGET(self->result_view->list_view));
    if (self->grid_view) {
        gtk_widget_queue_draw(GTK_WIDGET(self->grid_view));
    }
}

static bool
showing_thumbnails(FsearchApplicationWindow *self) {
    return self->results_stack
        && gtk_stack_get_visible_child(GTK_STACK(self->results_stack)) == self->gridview_scrolled_window;
}

// Moves the keyboard focus to the results, with the cursor on a result (the first one if there was none)
static void
focus_results(FsearchApplicationWindow *self) {
    if (showing_thumbnails(self)) {
        const uint32_t num_items = fsearch_grid_view_get_num_items(self->grid_view);
        gtk_widget_grab_focus(GTK_WIDGET(self->grid_view));
        if (num_items == 0) {
            return;
        }
        const int cursor = fsearch_grid_view_get_cursor(self->grid_view);
        const int idx = cursor >= 0 ? cursor : 0;
        fsearch_grid_view_set_cursor(self->grid_view, idx);
        const guint win_id = gtk_application_window_get_id(GTK_APPLICATION_WINDOW(self));
        g_autoptr(FsearchDatabaseWork) work = fsearch_database_work_new_modify_selection(win_id,
                                                                                       FSEARCH_SELECTION_TYPE_SELECT,
                                                                                       idx,
                                                                                       0);
        fsearch_database_queue_work(self->db, work);
        return;
    }
    const gint cursor_idx = fsearch_list_view_get_cursor(self->result_view->list_view);
    gtk_widget_grab_focus(GTK_WIDGET(self->result_view->list_view));
    fsearch_list_view_set_cursor(self->result_view->list_view, cursor_idx);
}

static FsearchFilter *
get_active_filter(FsearchApplicationWindow *win) {
    FsearchApplication *app = FSEARCH_APPLICATION_DEFAULT;
    FsearchConfig *config = fsearch_application_get_config(app);
    const uint32_t active_filter = gtk_combo_box_get_active(GTK_COMBO_BOX(win->filter_combobox));
    return fsearch_filter_manager_get_filter(config->filters, active_filter);
}

static FsearchQueryFlags
get_query_flags() {
    FsearchApplication *app = FSEARCH_APPLICATION_DEFAULT;
    FsearchConfig *config = fsearch_application_get_config(app);
    FsearchQueryFlags flags = 0;
    if (config->match_case) {
        flags |= QUERY_FLAG_MATCH_CASE;
    }
    if (config->auto_match_case) {
        flags |= QUERY_FLAG_AUTO_MATCH_CASE;
    }
    if (config->enable_regex) {
        flags |= QUERY_FLAG_REGEX;
    }
    if (config->search_in_path) {
        flags |= QUERY_FLAG_SEARCH_IN_PATH;
    }
    if (config->auto_search_in_path) {
        flags |= QUERY_FLAG_AUTO_SEARCH_IN_PATH;
    }
    return flags;
}

static const char *
get_query_text(FsearchApplicationWindow *win) {
    return gtk_entry_get_text(GTK_ENTRY(win->search_entry));
}

static FsearchApplicationWindow *
get_window_for_id(uint32_t win_id) {
    FsearchApplication *app = FSEARCH_APPLICATION_DEFAULT;
    return FSEARCH_APPLICATION_WINDOW(gtk_application_get_window_by_id(GTK_APPLICATION(app), win_id));
}

static gboolean
is_empty_search(FsearchApplicationWindow *win) {
    const gchar *text = gtk_entry_get_text(GTK_ENTRY(win->search_entry));

    FsearchApplication *app = FSEARCH_APPLICATION_DEFAULT;
    FsearchConfig *config = fsearch_application_get_config(app);

    if (text && text[0] == '\0' && config->hide_results_on_empty_search) {
        return TRUE;
    }
    return FALSE;
}

static void
fsearch_window_listview_set_empty(FsearchApplicationWindow *self) {
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(self));
    self->result_view->sort_order = fsearch_list_view_get_sort_order(self->result_view->list_view);
    self->result_view->sort_direction = fsearch_list_view_get_sort_direction(self->result_view->list_view);
    fsearch_list_view_set_config(self->result_view->list_view,
                                 0,
                                 self->result_view->sort_order,
                                 self->result_view->sort_direction);
    if (self->grid_view) {
        fsearch_grid_view_set_num_items(self->grid_view, 0, TRUE);
    }
}

static void
apply_overlay_reset(FsearchApplicationWindow *win) {
    if (win->apply_overlay_timeout_id) {
        g_source_remove(win->apply_overlay_timeout_id);
        win->apply_overlay_timeout_id = 0;
    }
    win->apply_depth = 0;
    win->applying_overlay_shown = false;
}

static gboolean
on_apply_overlay_timeout(gpointer user_data) {
    FsearchApplicationWindow *win = user_data;
    win->apply_overlay_timeout_id = 0;
    win->applying_overlay_shown = true;
    // Bring the database overlay stack to the front (over the results), then show the updating page.
    show_overlay(win, OVERLAY_DATABASE);
    show_overlay(win, OVERLAY_DATABASE_UPDATING);
    return G_SOURCE_REMOVE;
}

static void
on_database_apply_started(FsearchDatabase *db, gpointer user_data) {
    FsearchApplicationWindow *win = user_data;
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(win));

    win->apply_depth++;
    if (win->apply_depth == 1 && !win->apply_overlay_timeout_id && !win->applying_overlay_shown) {
        win->apply_overlay_timeout_id = g_timeout_add(500, on_apply_overlay_timeout, win);
    }
}

static void
on_database_apply_finished(FsearchDatabase *db, gpointer user_data) {
    FsearchApplicationWindow *win = user_data;
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(win));

    if (win->apply_depth > 0) {
        win->apply_depth--;
    }
    if (win->apply_depth > 0) {
        // Probably won't ever be reached in practice, since no two index updates will be applied simultanously
        // But still we should correctly handle this case and still keep the overlay up
        return;
    }

    if (win->apply_overlay_timeout_id) {
        g_source_remove(win->apply_overlay_timeout_id);
        win->apply_overlay_timeout_id = 0;
    }
    if (win->applying_overlay_shown) {
        win->applying_overlay_shown = false;
        // No need to perform a new search here, the results will be updated inplace and we receive a content changed
        // signal
        FsearchApplication *app = FSEARCH_APPLICATION_DEFAULT;
        fsearch_window_set_overlay_for_database_state(win, fsearch_application_get_num_db_entries(app));
    }
}

static void
database_load_started(FsearchApplicationWindow *win) {
    apply_overlay_reset(win);
    show_overlay(win, OVERLAY_DATABASE_LOADING);
}

static void
database_scan_started(FsearchApplicationWindow *win) {
    apply_overlay_reset(win);
    show_overlay(win, OVERLAY_DATABASE_UPDATING);

    GtkWidget *cancel_update_button = gtk_stack_get_child_by_name(GTK_STACK(win->popover_update_button_stack),
                                                                  "cancel_database_update");
    if (cancel_update_button) {
        gtk_stack_set_visible_child(GTK_STACK(win->popover_update_button_stack), cancel_update_button);
    }
}

static void
fsearch_window_apply_menubar_config(FsearchApplicationWindow *win) {
    FsearchConfig *config = fsearch_application_get_config(FSEARCH_APPLICATION_DEFAULT);
    gtk_widget_set_visible(win->menu_box, config->show_menubar);
    gtk_widget_set_visible(win->app_menu, !config->show_menubar);

    if (config->show_menubar) {
        gtk_window_set_titlebar(GTK_WINDOW(win), NULL);
        gtk_window_set_title(GTK_WINDOW(win), g_get_application_name());

        g_object_ref(G_OBJECT(win->search_box));
        gtk_container_remove(GTK_CONTAINER(win->headerbar_box), win->search_box);
        gtk_box_pack_start(GTK_BOX(win->menu_box), win->search_box, TRUE, TRUE, 0);
        gtk_box_reorder_child(GTK_BOX(win->menu_box), win->search_box, 0);
        g_object_unref(G_OBJECT(win->search_box));
    }
    else {
        GtkStyleContext *list_style = gtk_widget_get_style_context(win->listview_scrolled_window);
        gtk_style_context_add_class(list_style, "results_frame_csd_mode");
    }
    // ensure search entry still has focus after reordering the search_box
    gtk_widget_grab_focus(win->search_entry);
}

static void
fsearch_window_set_overlay_for_database_state(FsearchApplicationWindow *win, uint32_t num_items) {
    FsearchApplication *app = FSEARCH_APPLICATION_DEFAULT;
    if (num_items > 0) {
        show_overlay(win, OVERLAY_RESULTS);
        return;
    }

    FsearchDatabaseState state = fsearch_application_get_db_state(app);
    show_overlay(win, OVERLAY_DATABASE);
    if (state == FSEARCH_DATABASE_STATE_LOADING) {
        show_overlay(win, OVERLAY_DATABASE_LOADING);
    }
    else if (state == FSEARCH_DATABASE_STATE_SCANNING) {
        show_overlay(win, OVERLAY_DATABASE_UPDATING);
    }
    else {
        show_overlay(win, OVERLAY_DATABASE_EMPTY);
    }
}

static void
apply_filter_config(FsearchApplicationWindow *win) {
    FsearchApplication *app = FSEARCH_APPLICATION_DEFAULT;
    FsearchConfig *config = fsearch_application_get_config(app);
    g_signal_handlers_block_by_func(win->filter_combobox, on_filter_combobox_changed, win);
    gtk_combo_box_text_remove_all(GTK_COMBO_BOX_TEXT(win->filter_combobox));

    uint32_t active_filter = 0;
    for (uint32_t i = 0; i < fsearch_filter_manager_get_num_filters(config->filters); ++i) {
        FsearchFilter *filter = fsearch_filter_manager_get_filter(config->filters, i);
        if (filter && filter->name) {
            if (win->active_filter_name && !strcmp(win->active_filter_name, filter->name)) {
                // in order to restore the previously active filter we remember the index of the filter which matches
                // the active filter name
                active_filter = i;
            }
            gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(win->filter_combobox), NULL, filter->name);
            g_clear_pointer(&filter, fsearch_filter_unref);
        }
    }
    g_signal_handlers_unblock_by_func(win->filter_combobox, on_filter_combobox_changed, win);
    gtk_combo_box_set_active(GTK_COMBO_BOX(win->filter_combobox), (int32_t)active_filter);

    perform_search(win);
}

static void
fsearch_window_apply_config(FsearchApplicationWindow *self) {
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(self));
    FsearchApplication *app = FSEARCH_APPLICATION_DEFAULT;
    FsearchConfig *config = fsearch_application_get_config(app);

    if (config->restore_window_size) {
        gtk_window_set_default_size(GTK_WINDOW(self), config->window_width, config->window_height);
    }
    fsearch_application_window_apply_search_revealer_config(self);
    fsearch_application_window_apply_statusbar_revealer_config(self);
    apply_filter_config(self);

    const uint32_t num_items = fsearch_application_get_num_db_entries(app);
    fsearch_window_set_overlay_for_database_state(self, num_items);
}

static void
fsearch_application_window_constructed(GObject *object) {
    FsearchApplicationWindow *self = (FsearchApplicationWindow *)object;
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(self));

    G_OBJECT_CLASS(fsearch_application_window_parent_class)->constructed(object);

    FsearchApplication *app = FSEARCH_APPLICATION_DEFAULT;
    self->work_search = NULL;
    self->work_sort = NULL;

    fsearch_window_apply_menubar_config(self);

    switch (fsearch_application_get_db_state(app)) {
    case FSEARCH_DATABASE_STATE_LOADING:
        database_load_started(self);
        break;
    case FSEARCH_DATABASE_STATE_SCANNING:
        database_scan_started(self);
        break;
    default:
        break;
    }
}

static void
fsearch_application_window_finalize(GObject *object) {
    FsearchApplicationWindow *self = (FsearchApplicationWindow *)object;
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(self));

    if (self->apply_overlay_timeout_id) {
        g_source_remove(self->apply_overlay_timeout_id);
        self->apply_overlay_timeout_id = 0;
    }
    g_clear_handle_id(&self->search_history_timeout_id, g_source_remove);
    g_clear_pointer(&self->search_undo, fsearch_undo_stack_free);
    g_clear_pointer(&self->active_filter_name, free);
    g_clear_pointer(&self->result_view, fsearch_result_view_free);
    g_clear_pointer(&self->work_search, fsearch_database_work_unref);
    g_clear_pointer(&self->work_sort, fsearch_database_work_unref);
    g_clear_object(&self->db);

    G_OBJECT_CLASS(fsearch_application_window_parent_class)->finalize(object);
}

static void
show_overlay(FsearchApplicationWindow *win, FsearchOverlay overlay) {
    switch (overlay) {
    case OVERLAY_RESULTS:
        gtk_stack_set_visible_child(GTK_STACK(win->main_stack), win->main_result_overlay);
        break;
    case OVERLAY_RESULTS_EMPTY:
        gtk_stack_set_visible_child(GTK_STACK(win->main_search_overlay_stack), win->overlay_results_empty);
        break;
    case OVERLAY_RESULTS_SORTING:
        gtk_stack_set_visible_child(GTK_STACK(win->main_stack), win->overlay_results_sorting);
        break;
    case OVERLAY_DATABASE:
        gtk_stack_set_visible_child(GTK_STACK(win->main_stack), win->main_database_overlay_stack);
        break;
    case OVERLAY_DATABASE_EMPTY:
        gtk_stack_set_visible_child(GTK_STACK(win->main_database_overlay_stack), win->overlay_database_empty);
        break;
    case OVERLAY_QUERY_EMPTY:
        gtk_stack_set_visible_child(GTK_STACK(win->main_search_overlay_stack), win->overlay_query_empty);
        break;
    case OVERLAY_DATABASE_LOADING:
        gtk_stack_set_visible_child(GTK_STACK(win->main_database_overlay_stack), win->overlay_database_loading);
        break;
    case OVERLAY_DATABASE_UPDATING:
        gtk_stack_set_visible_child(GTK_STACK(win->main_database_overlay_stack), win->overlay_database_updating);
        break;
    default:
        gtk_stack_set_visible_child(GTK_STACK(win->main_stack), win->main_result_overlay);
        g_debug("[win] overlay %d unknown", overlay);
    }
}

static void
apply_search_info(FsearchApplicationWindow *win, FsearchDatabaseSearchInfo *info, bool reset_view) {
    if (!info) {
        return;
    }
    g_autoptr(FsearchQuery) query = fsearch_database_search_info_get_query(info);
    if (query) {
        fsearch_statusbar_set_revealer_visibility(FSEARCH_STATUSBAR(win->statusbar),
                                                  FSEARCH_STATUSBAR_REVEALER_SMART_MATCH_CASE,
                                                  query->triggers_auto_match_case);
        fsearch_statusbar_set_revealer_visibility(FSEARCH_STATUSBAR(win->statusbar),
                                                  FSEARCH_STATUSBAR_REVEALER_SMART_SEARCH_IN_PATH,
                                                  query->triggers_auto_match_path);
    }
    fsearch_statusbar_set_revealer_visibility(FSEARCH_STATUSBAR(win->statusbar),
                                              FSEARCH_STATUSBAR_REVEALER_PARTIAL_RESULTS,
                                              !fsearch_database_search_info_get_is_complete(info));

    win->num_files_selected = fsearch_database_search_info_get_num_files_selected(info);
    win->num_folders_selected = fsearch_database_search_info_get_num_folders_selected(info);

    win->result_view->sort_order = fsearch_database_search_info_get_sort_order(info);
    win->result_view->sort_direction = fsearch_database_search_info_get_sort_direction(info);

    const uint32_t num_rows = fsearch_database_search_info_get_num_entries(info);
    fsearch_statusbar_set_num_search_results(FSEARCH_STATUSBAR(win->statusbar), num_rows);

    const uint32_t num_files = fsearch_database_search_info_get_num_files(info);
    const uint32_t num_folders = fsearch_database_search_info_get_num_folders(info);
    fsearch_statusbar_set_selection(FSEARCH_STATUSBAR(win->statusbar),
                                    win->num_files_selected,
                                    win->num_folders_selected,
                                    num_files,
                                    num_folders);

    fsearch_result_view_row_cache_reset(win->result_view);

    const bool empty_search = is_empty_search(win);
    if (reset_view) {
        fsearch_list_view_set_config(win->result_view->list_view,
                                     empty_search ? 0 : num_rows,
                                     win->result_view->sort_order,
                                     win->result_view->sort_direction);
    }
    else {
        fsearch_list_view_update(win->result_view->list_view,
                                 empty_search ? 0 : num_rows,
                                 win->result_view->sort_order,
                                 win->result_view->sort_direction);
    }
    if (win->grid_view) {
        fsearch_grid_view_set_num_items(win->grid_view, empty_search ? 0 : num_rows, reset_view);
    }
    fsearch_window_actions_update(win);

    if (empty_search) {
        show_overlay(win, OVERLAY_QUERY_EMPTY);
        gtk_widget_show(win->main_search_overlay_stack);
    }
    else if (num_rows == 0) {
        show_overlay(win, OVERLAY_RESULTS_EMPTY);
        gtk_widget_show(win->main_search_overlay_stack);
    }
    else {
        gtk_widget_hide(win->main_search_overlay_stack);
    }
}

// Detects a finished signal from a sort that was already superseded by a newer one.
static bool
sort_info_matches_tracked_work(FsearchApplicationWindow *win, FsearchDatabaseSearchInfo *info) {
    if (!win->work_sort) {
        return false;
    }
    return fsearch_database_work_sort_get_sort_order(win->work_sort) == fsearch_database_search_info_get_sort_order(info)
        && fsearch_database_work_sort_get_sort_direction(win->work_sort) == fsearch_database_search_info_get_sort_direction(info);
}

static void
on_sort_finished(FsearchDatabase *db, guint id, FsearchDatabaseSearchInfo *info, gpointer user_data) {
    FsearchApplicationWindow *win = get_window_for_id(id);

    if (win) {
        if (!sort_info_matches_tracked_work(win, info)) {
            return;
        }
        apply_search_info(win, info, true);

        g_clear_pointer(&win->work_sort, fsearch_database_work_unref);
    }
}

static void
on_sort_started(FsearchDatabase *db, gpointer data, gpointer user_data) {
    const guint win_id = GPOINTER_TO_UINT(data);
    FsearchApplicationWindow *win = get_window_for_id(win_id);
    if (win) {
        fsearch_statusbar_set_sort_status_delayed(FSEARCH_STATUSBAR(win->statusbar));
    }
}

static void
on_selection_changed(FsearchDatabase *db, guint id, FsearchDatabaseSearchInfo *info, gpointer self) {
    FsearchApplicationWindow *win = get_window_for_id(id);

    if (win) {
        apply_search_info(win, info, false);
    }
}

// Detects a finished signal from a search that was already superseded by a newer one.
static bool
search_info_matches_tracked_work(FsearchApplicationWindow *win, FsearchDatabaseSearchInfo *info) {
    if (!win->work_search) {
        return false;
    }
    g_autoptr(FsearchQuery) tracked_query = fsearch_database_work_search_get_query(win->work_search);
    g_autoptr(FsearchQuery) info_query = fsearch_database_search_info_get_query(info);
    return tracked_query == info_query;
}

static void
on_search_finished(FsearchDatabase *db, guint id, FsearchDatabaseSearchInfo *info, gpointer self) {
    FsearchApplicationWindow *win = get_window_for_id(id);

    if (win) {
        if (!search_info_matches_tracked_work(win, info)) {
            return;
        }
        apply_search_info(win, info, true);
        g_clear_pointer(&win->work_search, fsearch_database_work_unref);
    }
}

static void
on_search_started(FsearchDatabase *db, gpointer data, gpointer user_data) {
    const guint win_id = GPOINTER_TO_UINT(data);
    FsearchApplicationWindow *win = get_window_for_id(win_id);

    if (win) {
        fsearch_statusbar_set_query_status_delayed(FSEARCH_STATUSBAR(win->statusbar));
    }
    return;
}

static void
perform_search(FsearchApplicationWindow *win) {
    if (!win) {
        return;
    }

    const gchar *text = get_query_text(win);
    const guint win_id = gtk_application_window_get_id(GTK_APPLICATION_WINDOW(win));
    FsearchFilter *filter = get_active_filter(win);
    FsearchConfig *config = fsearch_application_get_config(FSEARCH_APPLICATION_DEFAULT);
    g_autoptr(FsearchQuery) query = fsearch_query_new(text, filter, config->filters, get_query_flags(), "test");
    if (win->work_search) {
        fsearch_database_work_cancel(win->work_search);
    }
    g_clear_pointer(&win->work_search, fsearch_database_work_unref);
    win->work_search = fsearch_database_work_new_search(win_id,
                                                        query,
                                                        fsearch_list_view_get_sort_order(win->result_view->list_view),
                                                        fsearch_list_view_get_sort_direction(win->result_view->list_view));
    g_clear_pointer(&filter, fsearch_filter_unref);
    fsearch_database_queue_work(win->db, win->work_search);
}

static gboolean
on_fsearch_list_view_popup(FsearchListView *view, gpointer user_data) {
    FsearchApplicationWindow *win = user_data;
    const guint win_id = gtk_application_window_get_id(GTK_APPLICATION_WINDOW(win));

    return listview_popup_menu(user_data, win->db, win_id);
}

enum { DRAG_TARGET_URI_LIST = 1 };

static void
add_full_path_to_array(FsearchDatabaseEntry *entry, gpointer user_data) {
    GPtrArray *paths = user_data;
    GString *path = db_entry_get_path_full(entry);
    if (path) {
        g_ptr_array_add(paths, g_string_free(path, FALSE));
    }
}

static int
compare_paths(gconstpointer a, gconstpointer b) {
    return g_strcmp0(*(const char **)a, *(const char **)b);
}

// Full paths of the selected results, sorted, so e.g. numbered clips arrive in order
static GPtrArray *
get_selected_paths(FsearchApplicationWindow *win) {
    GPtrArray *paths = g_ptr_array_new_with_free_func(g_free);
    fsearch_application_window_selection_for_each(win, add_full_path_to_array, paths);
    g_ptr_array_sort(paths, compare_paths);
    return paths;
}

static void
on_listview_drag_begin(GtkWidget *widget, GdkDragContext *context, gpointer user_data) {
    FsearchApplicationWindow *win = user_data;
    g_autoptr(GPtrArray) paths = get_selected_paths(win);
    if (paths->len == 0) {
        return;
    }
    // Show the icon of the (first) dragged file under the pointer
    g_autoptr(GFile) file = g_file_new_for_path(g_ptr_array_index(paths, 0));
    g_autoptr(GFileInfo) info = g_file_query_info(file,
                                                  G_FILE_ATTRIBUTE_STANDARD_ICON,
                                                  G_FILE_QUERY_INFO_NONE,
                                                  NULL,
                                                  NULL);
    GIcon *icon = info ? g_file_info_get_icon(info) : NULL;
    if (icon) {
        gtk_drag_set_icon_gicon(context, icon, 0, 0);
    }
    else {
        gtk_drag_set_icon_name(context, paths->len > 1 ? "edit-copy" : "text-x-generic", 0, 0);
    }
}

static void
on_listview_drag_data_get(GtkWidget *widget,
                          GdkDragContext *context,
                          GtkSelectionData *data,
                          guint info,
                          guint time,
                          gpointer user_data) {
    FsearchApplicationWindow *win = user_data;
    g_autoptr(GPtrArray) paths = get_selected_paths(win);
    if (paths->len == 0) {
        return;
    }

    if (info == DRAG_TARGET_URI_LIST) {
        g_auto(GStrv) uris = g_new0(char *, paths->len + 1);
        guint num_uris = 0;
        for (guint i = 0; i < paths->len; ++i) {
            char *uri = g_filename_to_uri(g_ptr_array_index(paths, i), NULL, NULL);
            if (uri) {
                uris[num_uris++] = uri;
            }
        }
        gtk_selection_data_set_uris(data, uris);
    }
    else if (info == FSEARCH_LIST_VIEW_DRAG_TARGET_TEXT) {
        // Dropped into a terminal or text field: the paths, one per line
        g_autoptr(GString) text = g_string_new(NULL);
        for (guint i = 0; i < paths->len; ++i) {
            g_autofree char *display = g_filename_display_name(g_ptr_array_index(paths, i));
            g_string_append(text, display);
            if (i + 1 < paths->len) {
                g_string_append_c(text, '\n');
            }
        }
        gtk_selection_data_set_text(data, text->str, (gint)text->len);
    }
}

static gboolean
on_listview_key_press_event(GtkWidget *widget, GdkEvent *event, gpointer user_data) {
    FsearchApplicationWindow *win = user_data;
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(win));
    GActionGroup *group = G_ACTION_GROUP(win);

    GdkModifierType default_modifiers = gtk_accelerator_get_default_mod_mask();
    guint keyval;
    GdkModifierType state;

    gdk_event_get_state(event, &state);
    gdk_event_get_keyval(event, &keyval);

    if ((state & default_modifiers) == (GDK_CONTROL_MASK | GDK_SHIFT_MASK)) {
        switch (keyval) {
        case GDK_KEY_C:
            g_action_group_activate_action(group, "copy_filepath_clipboard", NULL);
            return GDK_EVENT_STOP;
        default:
            return GDK_EVENT_PROPAGATE;
        }
    }
    else if ((state & default_modifiers) == GDK_CONTROL_MASK) {
        switch (keyval) {
        case GDK_KEY_Return:
        case GDK_KEY_KP_Enter:
            g_action_group_activate_action(group, "open_folder", NULL);
            return GDK_EVENT_STOP;
        case GDK_KEY_c:
            g_action_group_activate_action(group, "copy_clipboard", NULL);
            return GDK_EVENT_STOP;
        case GDK_KEY_x:
            g_action_group_activate_action(group, "cut_clipboard", NULL);
            return GDK_EVENT_STOP;
        default:
            return GDK_EVENT_PROPAGATE;
        }
    }
    else if ((state & default_modifiers) == GDK_SHIFT_MASK) {
        switch (keyval) {
        case GDK_KEY_Delete:
            g_action_group_activate_action(group, "delete_selection", NULL);
            return GDK_EVENT_STOP;
        default:
            return GDK_EVENT_PROPAGATE;
        }
    }
    else {
        switch (keyval) {
        case GDK_KEY_Delete:
            g_action_group_activate_action(group, "move_to_trash", NULL);
            return GDK_EVENT_STOP;
        case GDK_KEY_Return:
        case GDK_KEY_KP_Enter:
            g_action_group_activate_action(group, "open", NULL);
            return GDK_EVENT_STOP;
        case GDK_KEY_space:
            g_action_group_activate_action(group, "preview", NULL);
            return GDK_EVENT_STOP;
        default:
            return GDK_EVENT_PROPAGATE;
        }
    }
    return GDK_EVENT_PROPAGATE;
}

static void
on_fsearch_list_view_row_activated(FsearchListView *view, FsearchDatabaseIndexProperty col, int row_idx, gpointer user_data) {
    FsearchApplicationWindow *self = user_data;

    // Opening a result means the search did its job
    commit_search_to_history(self, true);

    FsearchConfig *config = fsearch_application_get_config(FSEARCH_APPLICATION_DEFAULT);
    const bool launch_folder = config->double_click_path && col == DATABASE_INDEX_PROPERTY_PATH;

    fsearch_window_action_open_row(self, (uint32_t)row_idx, launch_folder);
}

// region Search history and undo

// A search counts as used when it stays the same this long
#define SEARCH_HISTORY_COMMIT_DELAY_SEC 3

static void
commit_search_to_history(FsearchApplicationWindow *win, bool extends_previous) {
    g_clear_handle_id(&win->search_history_timeout_id, g_source_remove);
    const char *text = gtk_entry_get_text(GTK_ENTRY(win->search_entry));
    fsearch_application_add_to_search_history(FSEARCH_APPLICATION_DEFAULT, text, extends_previous);
}

static gboolean
on_search_history_timeout(gpointer user_data) {
    FsearchApplicationWindow *win = user_data;
    win->search_history_timeout_id = 0;
    const char *text = gtk_entry_get_text(GTK_ENTRY(win->search_entry));
    // Too short to be worth remembering after a pause
    if (g_utf8_strlen(text, -1) >= 2) {
        commit_search_to_history(win, true);
    }
    return G_SOURCE_REMOVE;
}

static void
set_search_text(FsearchApplicationWindow *win, const char *text) {
    gtk_entry_set_text(GTK_ENTRY(win->search_entry), text);
    gtk_editable_set_position(GTK_EDITABLE(win->search_entry), -1);
}

static void
on_search_history_item_activate(GtkMenuItem *item, gpointer user_data) {
    FsearchApplicationWindow *win = user_data;
    const char *query = g_object_get_data(G_OBJECT(item), "query");
    if (query) {
        g_autofree char *text = g_strdup(query);
        set_search_text(win, text);
        commit_search_to_history(win, false);
    }
    gtk_widget_grab_focus(win->search_entry);
    gtk_editable_set_position(GTK_EDITABLE(win->search_entry), -1);
}

static void
on_search_history_clear_activate(GtkMenuItem *item, gpointer user_data) {
    FsearchApplicationWindow *win = user_data;
    // the search in the field shouldn't come right back a moment later
    g_clear_handle_id(&win->search_history_timeout_id, g_source_remove);
    fsearch_application_clear_search_history(FSEARCH_APPLICATION_DEFAULT);
}

static gboolean
destroy_menu_idle(gpointer menu) {
    gtk_widget_destroy(menu);
    return G_SOURCE_REMOVE;
}

static void
on_search_history_menu_deactivate(GtkMenuShell *menu, gpointer user_data) {
    // Not right away: GTK deactivates the menu before it activates the chosen item
    g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, destroy_menu_idle, g_object_ref(menu), g_object_unref);
}

static void
show_search_history_menu(FsearchApplicationWindow *win, const GdkEvent *trigger_event) {
    GtkWidget *menu = gtk_menu_new();
    FsearchSearchHistory *history = fsearch_application_get_search_history(FSEARCH_APPLICATION_DEFAULT);
    GPtrArray *items = fsearch_search_history_get_items(history);

    if (items->len == 0) {
        GtkWidget *empty = gtk_menu_item_new_with_label(fsearch_search_history_get_max_items(history) > 0
                                                            ? _("No recent searches yet")
                                                            : _("Recent searches are turned off in the preferences"));
        gtk_widget_set_sensitive(empty, FALSE);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), empty);
    }
    for (guint i = 0; i < items->len; ++i) {
        const char *query = g_ptr_array_index(items, i);
        GtkWidget *item = gtk_menu_item_new_with_label(query);
        GtkWidget *label = gtk_bin_get_child(GTK_BIN(item));
        gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
        gtk_label_set_max_width_chars(GTK_LABEL(label), 60);
        g_object_set_data_full(G_OBJECT(item), "query", g_strdup(query), g_free);
        g_signal_connect(item, "activate", G_CALLBACK(on_search_history_item_activate), win);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
    }
    if (items->len > 0) {
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
        GtkWidget *clear = gtk_menu_item_new_with_label(_("Clear Recent Searches"));
        g_signal_connect(clear, "activate", G_CALLBACK(on_search_history_clear_activate), win);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), clear);
    }

    gtk_widget_show_all(menu);
    gtk_menu_attach_to_widget(GTK_MENU(menu), win->search_entry, NULL);
    g_signal_connect(menu, "deactivate", G_CALLBACK(on_search_history_menu_deactivate), NULL);
    gtk_menu_popup_at_widget(GTK_MENU(menu), win->search_entry, GDK_GRAVITY_SOUTH_WEST, GDK_GRAVITY_NORTH_WEST, trigger_event);
    if (items->len > 0 && !trigger_event) {
        // opened with the keyboard: start on the first search
        gtk_menu_shell_select_first(GTK_MENU_SHELL(menu), FALSE);
    }
}

static void
on_search_entry_icon_press(GtkEntry *entry, GtkEntryIconPosition icon_pos, GdkEvent *event, gpointer user_data) {
    if (icon_pos == GTK_ENTRY_ICON_PRIMARY) {
        show_search_history_menu(user_data, event);
    }
}

static bool
undo_search_text(FsearchApplicationWindow *win, bool redo) {
    g_autofree char *text = redo ? fsearch_undo_stack_redo(win->search_undo) : fsearch_undo_stack_undo(win->search_undo);
    if (!text) {
        return false;
    }
    win->applying_undo = true;
    set_search_text(win, text);
    win->applying_undo = false;
    return true;
}

static void
search_text_changed_for_history(FsearchApplicationWindow *win) {
    const char *text = gtk_entry_get_text(GTK_ENTRY(win->search_entry));
    if (!win->applying_undo) {
        fsearch_undo_stack_record(win->search_undo, text, g_get_monotonic_time());
    }
    g_clear_handle_id(&win->search_history_timeout_id, g_source_remove);
    if (text[0] != '\0') {
        win->search_history_timeout_id = g_timeout_add_seconds(SEARCH_HISTORY_COMMIT_DELAY_SEC, on_search_history_timeout, win);
    }
}

// endregion

static void
on_search_entry_changed(GtkEntry *entry, gpointer user_data) {
    FsearchApplicationWindow *win = user_data;
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(win));

    FsearchConfig *config = fsearch_application_get_config(FSEARCH_APPLICATION_DEFAULT);

    search_text_changed_for_history(win);

    if (config->search_as_you_type) {
        perform_search(win);
    }
}

static char *
on_listview_query_tooltip(PangoLayout *layout,
                          uint32_t row_height,
                          uint32_t row_idx,
                          FsearchListViewColumn *col,
                          gpointer user_data) {
    FsearchApplicationWindow *win = FSEARCH_APPLICATION_WINDOW(user_data);
    return fsearch_result_view_query_tooltip(win->result_view, row_idx, col, layout, row_height);
}

static void
on_listview_draw_row(cairo_t *cr,
                     GdkWindow *bin_window,
                     PangoLayout *layout,
                     GtkStyleContext *context,
                     GList *columns,
                     cairo_rectangle_int_t *rect,
                     uint32_t row,
                     gboolean row_selected,
                     gboolean row_focused,
                     gboolean row_hovered,
                     gboolean right_to_left_text,
                     gpointer user_data) {
    if (!columns) {
        return;
    }

    FsearchApplicationWindow *win = FSEARCH_APPLICATION_WINDOW(user_data);

    fsearch_result_view_draw_row(win->result_view,
                                 cr,
                                 bin_window,
                                 layout,
                                 context,
                                 columns,
                                 rect,
                                 row,
                                 row_selected,
                                 row_focused,
                                 row_hovered,
                                 right_to_left_text);
}

static void
on_listview_sort(int sort_order, FsearchSortDirection sort_direction, gpointer user_data) {
    FsearchApplicationWindow *win = FSEARCH_APPLICATION_WINDOW(user_data);
    const guint win_id = gtk_application_window_get_id(GTK_APPLICATION_WINDOW(win));

    if (win->work_sort) {
        fsearch_database_work_cancel(win->work_sort);
    }
    g_clear_pointer(&win->work_sort, fsearch_database_work_unref);
    win->work_sort = fsearch_database_work_new_sort(win_id, sort_order, sort_direction);

    fsearch_database_queue_work(win->db, win->work_sort);
}

static void
apply_initial_sort_directions(FsearchListView *view, FsearchConfig *config) {
    // Like Everything: the first click on Size or Date Modified shows the largest/newest entries first
    const FsearchSortDirection direction = config->sort_size_and_date_descending_first
                                             ? FSEARCH_SORT_DIRECTION_DESCENDING
                                             : FSEARCH_SORT_DIRECTION_ASCENDING;
    const int types[] = {DATABASE_INDEX_PROPERTY_SIZE, DATABASE_INDEX_PROPERTY_MODIFICATION_TIME};
    for (uint32_t i = 0; i < G_N_ELEMENTS(types); ++i) {
        FsearchListViewColumn *col = fsearch_list_view_get_first_column_for_type(view, types[i]);
        if (col) {
            fsearch_list_view_column_set_initial_sort_direction(col, direction);
        }
    }
}

static void
add_columns(FsearchListView *view, FsearchConfig *config) {
    const bool restore = config->restore_column_config;
    FsearchListViewColumn *name_col = fsearch_list_view_column_new(DATABASE_INDEX_PROPERTY_NAME,
                                                                   _("Name"),
                                                                   PANGO_ALIGN_LEFT,
                                                                   PANGO_ELLIPSIZE_END,
                                                                   TRUE,
                                                                   TRUE,
                                                                   restore ? config->name_column_width : 250);
    FsearchListViewColumn *path_col = fsearch_list_view_column_new(DATABASE_INDEX_PROPERTY_PATH,
                                                                   _("Path"),
                                                                   PANGO_ALIGN_LEFT,
                                                                   PANGO_ELLIPSIZE_END,
                                                                   restore ? config->show_path_column : TRUE,
                                                                   FALSE,
                                                                   restore ? config->path_column_width : 250);
    FsearchListViewColumn *size_col = fsearch_list_view_column_new(DATABASE_INDEX_PROPERTY_SIZE,
                                                                   _("Size"),
                                                                   PANGO_ALIGN_RIGHT,
                                                                   PANGO_ELLIPSIZE_END,
                                                                   restore ? config->show_size_column : TRUE,
                                                                   FALSE,
                                                                   restore ? config->size_column_width : 75);
    FsearchListViewColumn *type_col = fsearch_list_view_column_new(DATABASE_INDEX_PROPERTY_FILETYPE,
                                                                   _("Type"),
                                                                   PANGO_ALIGN_LEFT,
                                                                   PANGO_ELLIPSIZE_END,
                                                                   restore ? config->show_type_column : FALSE,
                                                                   FALSE,
                                                                   restore ? config->type_column_width : 100);
    FsearchListViewColumn *ext_col = fsearch_list_view_column_new(DATABASE_INDEX_PROPERTY_EXTENSION,
                                                                  _("Extension"),
                                                                  PANGO_ALIGN_LEFT,
                                                                  PANGO_ELLIPSIZE_END,
                                                                  restore ? config->show_extension_column : TRUE,
                                                                  FALSE,
                                                                  restore ? config->extension_column_width : 100);
    FsearchListViewColumn *changed_col = fsearch_list_view_column_new(DATABASE_INDEX_PROPERTY_MODIFICATION_TIME,
                                                                      _("Date Modified"),
                                                                      PANGO_ALIGN_RIGHT,
                                                                      PANGO_ELLIPSIZE_END,
                                                                      restore ? config->show_modified_column : TRUE,
                                                                      FALSE,
                                                                      restore ? config->modified_column_width : 125);

    fsearch_list_view_append_column(FSEARCH_LIST_VIEW(view), name_col);
    fsearch_list_view_append_column(FSEARCH_LIST_VIEW(view), path_col);
    fsearch_list_view_append_column(FSEARCH_LIST_VIEW(view), ext_col);
    fsearch_list_view_append_column(FSEARCH_LIST_VIEW(view), type_col);
    fsearch_list_view_append_column(FSEARCH_LIST_VIEW(view), size_col);
    fsearch_list_view_append_column(FSEARCH_LIST_VIEW(view), changed_col);
    fsearch_list_view_column_set_tooltip(type_col,
                                         _("Sorting by <b>Type</b> can take a few seconds with many results.\n\n"
                                           "This sort order is not persistent, it will be reset when the search term "
                                           "changes."));
    fsearch_list_view_column_set_emblem(type_col, "emblem-important-symbolic", TRUE);
    apply_initial_sort_directions(view, config);
}

static guint
on_listview_row_num_selected(gpointer user_data) {
    FsearchApplicationWindow *win = FSEARCH_APPLICATION_WINDOW(user_data);
    return fsearch_application_window_get_num_selected(win);
}

static void
on_listview_row_unselect_all(gpointer user_data) {
    FsearchApplicationWindow *win = FSEARCH_APPLICATION_WINDOW(user_data);
    modify_selection(win, FSEARCH_SELECTION_TYPE_CLEAR, 0, 0);
}

static void
on_listview_row_toggle_range(int start_row, int end_row, gpointer user_data) {
    FsearchApplicationWindow *win = FSEARCH_APPLICATION_WINDOW(user_data);
    modify_selection(win, FSEARCH_SELECTION_TYPE_TOGGLE_RANGE, start_row, end_row);
}

static void
on_listview_row_select_range(int start_row, int end_row, gpointer user_data) {
    FsearchApplicationWindow *win = FSEARCH_APPLICATION_WINDOW(user_data);
    modify_selection(win, FSEARCH_SELECTION_TYPE_SELECT_RANGE, start_row, end_row);
}

static void
on_listview_row_select_toggle(int row, gpointer user_data) {
    FsearchApplicationWindow *win = FSEARCH_APPLICATION_WINDOW(user_data);
    modify_selection(win, FSEARCH_SELECTION_TYPE_TOGGLE, row, 0);
}

static void
on_listview_row_select(int row, gpointer user_data) {
    FsearchApplicationWindow *win = FSEARCH_APPLICATION_WINDOW(user_data);
    modify_selection(win, FSEARCH_SELECTION_TYPE_SELECT, row, 0);
}

static gboolean
on_listview_row_is_selected(int row, gpointer user_data) {
    FsearchApplicationWindow *win = FSEARCH_APPLICATION_WINDOW(user_data);

    g_autoptr(FsearchDatabaseEntryInfo) info = NULL;
    // TODO: handle async case where entry info isn't ready yet or maybe use blocking call?
    if (fsearch_database_try_get_item_info(win->result_view->db,
                                           win->result_view->view_id,
                                           row,
                                           FSEARCH_DATABASE_ENTRY_INFO_FLAG_SELECTED,
                                           &info)
        == FSEARCH_RESULT_SUCCESS) {
        return info ? fsearch_database_entry_info_get_selected(info) : FALSE;
    }
    return FALSE;
}

static void
fsearch_application_window_init_overlays(FsearchApplicationWindow *win) {
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(win));

    g_autoptr(GtkBuilder) builder = gtk_builder_new_from_resource("/io/github/cboxdoerfer/fsearch/ui/"
                                                                  "fsearch_overlay.ui");

    win->main_database_overlay_stack = GTK_WIDGET(gtk_builder_get_object(builder, "main_database_overlay_stack"));
    win->main_search_overlay_stack = GTK_WIDGET(gtk_builder_get_object(builder, "main_search_overlay_stack"));

    // Overlay when no search results are found
    win->overlay_results_empty = GTK_WIDGET(gtk_builder_get_object(builder, "overlay_results_empty"));

    // Overlay when database is empty
    win->overlay_database_empty = GTK_WIDGET(gtk_builder_get_object(builder, "overlay_database_empty"));

    // Overlay when search query is empty
    win->overlay_query_empty = GTK_WIDGET(gtk_builder_get_object(builder, "overlay_query_empty"));

    // Overlay when database is updating
    win->overlay_database_updating = GTK_WIDGET(gtk_builder_get_object(builder, "overlay_database_updating"));

    // Overlay when database is loading
    win->overlay_database_loading = GTK_WIDGET(gtk_builder_get_object(builder, "overlay_database_loading"));

    // Overlay when results are being sorted
    win->overlay_results_sorting = GTK_WIDGET(gtk_builder_get_object(builder, "overlay_results_sorting"));

    gtk_stack_add_named(GTK_STACK(win->main_stack), win->overlay_results_sorting, "overlay_results_sorting");
    gtk_stack_add_named(GTK_STACK(win->main_stack), win->main_database_overlay_stack, "overlay_database_stack");

    gtk_overlay_add_overlay(GTK_OVERLAY(win->main_result_overlay), win->main_search_overlay_stack);
    gtk_stack_set_visible_child(GTK_STACK(win->main_stack), win->main_database_overlay_stack);

    gtk_widget_show(win->main_stack);
}

static void
fsearch_application_window_init_listview(FsearchApplicationWindow *win) {
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(win));

    FsearchConfig *config = fsearch_application_get_config(FSEARCH_APPLICATION_DEFAULT);

    GtkAdjustment *hadj = gtk_scrolled_window_get_hadjustment(GTK_SCROLLED_WINDOW(win->listview_scrolled_window));
    GtkAdjustment *vadj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(win->listview_scrolled_window));
    FsearchListView *list_view = fsearch_list_view_new(hadj, vadj);
    gtk_container_add(GTK_CONTAINER(win->listview_scrolled_window), GTK_WIDGET(list_view));

    gtk_widget_show(GTK_WIDGET(list_view));
    fsearch_list_view_set_query_tooltip_func(list_view, on_listview_query_tooltip, win);
    fsearch_list_view_set_draw_row_func(list_view, on_listview_draw_row, win);
    fsearch_list_view_set_sort_func(list_view, on_listview_sort, win);
    fsearch_list_view_set_selection_handlers(list_view,
                                             on_listview_row_is_selected,
                                             on_listview_row_select,
                                             on_listview_row_select_toggle,
                                             on_listview_row_select_range,
                                             on_listview_row_toggle_range,
                                             on_listview_row_unselect_all,
                                             on_listview_row_num_selected,
                                             win);
    fsearch_list_view_set_single_click_activate(list_view, config->single_click_open);
    gtk_widget_set_has_tooltip(GTK_WIDGET(list_view), config->enable_list_tooltips);

    add_columns(list_view, config);

    g_signal_connect_object(list_view, "row-popup", G_CALLBACK(on_fsearch_list_view_popup), win, G_CONNECT_AFTER);
    g_signal_connect_object(list_view, "row-activated", G_CALLBACK(on_fsearch_list_view_row_activated), win, G_CONNECT_AFTER);
    g_signal_connect(list_view, "key-press-event", G_CALLBACK(on_listview_key_press_event), win);

    // Drag selected results into other applications (file manager, video editor, browser uploads, chat apps...)
    // by grabbing them in the Name column, like in Everything. The receiving side decides between copy and move,
    // the same way as for a drag from the file manager.
    static const GtkTargetEntry drag_targets[] = {{"text/uri-list", 0, DRAG_TARGET_URI_LIST}};
    fsearch_list_view_enable_row_drag(list_view,
                                      drag_targets,
                                      G_N_ELEMENTS(drag_targets),
                                      GDK_ACTION_COPY | GDK_ACTION_MOVE | GDK_ACTION_LINK | GDK_ACTION_ASK,
                                      DATABASE_INDEX_PROPERTY_NAME);
    g_signal_connect(list_view, "drag-begin", G_CALLBACK(on_listview_drag_begin), win);
    g_signal_connect(list_view, "drag-data-get", G_CALLBACK(on_listview_drag_data_get), win);

    win->result_view->list_view = list_view;
}

// region Thumbnail view

static const int thumbnail_sizes[] = {64, 80, 96, 128, 160, 192, 256, 320, 384, 512};

static void
on_grid_view_draw_item(cairo_t *cr,
                       GtkWidget *widget,
                       PangoLayout *layout,
                       GtkStyleContext *context,
                       const GdkRectangle *thumbnail_rect,
                       const GdkRectangle *label_rect,
                       uint32_t idx,
                       gboolean hovered,
                       gpointer user_data) {
    FsearchApplicationWindow *win = user_data;
    fsearch_result_view_draw_grid_item(win->result_view,
                                       cr,
                                       widget,
                                       layout,
                                       context,
                                       thumbnail_rect,
                                       label_rect,
                                       idx,
                                       hovered);
}

static void
on_grid_view_visible_range(uint32_t first_idx, uint32_t last_idx, uint32_t num_columns, gpointer user_data) {
    FsearchApplicationWindow *win = user_data;
    fsearch_result_view_grid_visible_range(win->result_view, first_idx, last_idx, num_columns);
}

static char *
on_grid_view_query_tooltip(uint32_t idx, gpointer user_data) {
    FsearchApplicationWindow *win = user_data;
    return fsearch_result_view_grid_query_tooltip(win->result_view, idx);
}

static void
on_grid_view_item_activated(FsearchGridView *view, int idx, gpointer user_data) {
    FsearchApplicationWindow *win = user_data;
    commit_search_to_history(win, true);
    fsearch_window_action_open_row(win, (uint32_t)idx, false);
}

static void
on_grid_view_zoom(FsearchGridView *view, int steps, gpointer user_data) {
    fsearch_application_window_zoom_thumbnails(user_data, steps);
}

static void
on_grid_view_drag_begin(GtkWidget *widget, GdkDragContext *context, gpointer user_data) {
    FsearchApplicationWindow *win = user_data;
    // The picture that's being dragged, a bit smaller and see-through so the drop target stays visible
    const int cursor = fsearch_grid_view_get_cursor(win->grid_view);
    cairo_surface_t *thumbnail = cursor >= 0 ? fsearch_result_view_get_thumbnail(win->result_view, (uint32_t)cursor)
                                             : NULL;
    if (!thumbnail) {
        on_listview_drag_begin(widget, context, user_data);
        return;
    }
    const int width = cairo_image_surface_get_width(thumbnail);
    const int height = cairo_image_surface_get_height(thumbnail);
    const double scale = MIN(1.0, 128.0 / MAX(width, height));
    const int icon_width = MAX(1, (int)(width * scale));
    const int icon_height = MAX(1, (int)(height * scale));
    cairo_surface_t *icon = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, icon_width, icon_height);
    cairo_t *cr = cairo_create(icon);
    cairo_scale(cr, scale, scale);
    cairo_set_source_surface(cr, thumbnail, 0, 0);
    cairo_paint_with_alpha(cr, 0.8);
    cairo_destroy(cr);
    cairo_surface_set_device_offset(icon, -icon_width / 2.0, -icon_height / 2.0);
    gtk_drag_set_icon_surface(context, icon);
    cairo_surface_destroy(icon);
}

static int
clamp_thumbnail_size(int size) {
    return CLAMP(size, thumbnail_sizes[0], thumbnail_sizes[G_N_ELEMENTS(thumbnail_sizes) - 1]);
}

static void
fsearch_application_window_init_grid_view(FsearchApplicationWindow *win) {
    FsearchConfig *config = fsearch_application_get_config(FSEARCH_APPLICATION_DEFAULT);
    GtkAdjustment *hadj = gtk_scrolled_window_get_hadjustment(GTK_SCROLLED_WINDOW(win->gridview_scrolled_window));
    GtkAdjustment *vadj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(win->gridview_scrolled_window));
    FsearchGridView *grid_view = fsearch_grid_view_new(hadj, vadj);
    gtk_container_add(GTK_CONTAINER(win->gridview_scrolled_window), GTK_WIDGET(grid_view));
    gtk_widget_show(GTK_WIDGET(grid_view));

    fsearch_grid_view_set_thumbnail_size(grid_view, clamp_thumbnail_size(config->thumbnail_size));
    fsearch_grid_view_set_draw_item_func(grid_view, on_grid_view_draw_item, win);
    fsearch_grid_view_set_visible_range_func(grid_view, on_grid_view_visible_range, win);
    fsearch_grid_view_set_query_tooltip_func(grid_view, on_grid_view_query_tooltip, win);
    fsearch_grid_view_set_selection_handlers(grid_view,
                                             on_listview_row_is_selected,
                                             on_listview_row_select,
                                             on_listview_row_select_toggle,
                                             on_listview_row_select_range,
                                             on_listview_row_unselect_all,
                                             win);
    fsearch_grid_view_set_single_click_activate(grid_view, config->single_click_open);
    gtk_widget_set_has_tooltip(GTK_WIDGET(grid_view), config->enable_list_tooltips);

    g_signal_connect_object(grid_view, "item-popup", G_CALLBACK(on_fsearch_list_view_popup), win, G_CONNECT_AFTER);
    g_signal_connect_object(grid_view, "item-activated", G_CALLBACK(on_grid_view_item_activated), win, G_CONNECT_AFTER);
    g_signal_connect_object(grid_view, "zoom", G_CALLBACK(on_grid_view_zoom), win, G_CONNECT_AFTER);
    g_signal_connect(grid_view, "key-press-event", G_CALLBACK(on_listview_key_press_event), win);

    static const GtkTargetEntry drag_targets[] = {{"text/uri-list", 0, DRAG_TARGET_URI_LIST}};
    fsearch_grid_view_enable_item_drag(grid_view,
                                       drag_targets,
                                       G_N_ELEMENTS(drag_targets),
                                       GDK_ACTION_COPY | GDK_ACTION_MOVE | GDK_ACTION_LINK | GDK_ACTION_ASK);
    g_signal_connect(grid_view, "drag-begin", G_CALLBACK(on_grid_view_drag_begin), win);
    g_signal_connect(grid_view, "drag-data-get", G_CALLBACK(on_listview_drag_data_get), win);

    win->grid_view = grid_view;
    fsearch_result_view_set_grid_view(win->result_view, GTK_WIDGET(grid_view));
}

static void
update_view_mode_button(FsearchApplicationWindow *win) {
    const bool thumbnails = showing_thumbnails(win);
    gtk_image_set_from_icon_name(GTK_IMAGE(win->view_mode_image),
                                 thumbnails ? "view-list-symbolic" : "view-grid-symbolic",
                                 GTK_ICON_SIZE_BUTTON);
    gtk_widget_set_tooltip_text(win->view_mode_button,
                                thumbnails ? _("Show as List (Ctrl+Shift+6)") : _("Show Thumbnails (Ctrl+Shift+2)"));
}

FsearchViewMode
fsearch_application_window_get_view_mode(FsearchApplicationWindow *win) {
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(win));
    return showing_thumbnails(win) ? FSEARCH_VIEW_MODE_THUMBNAILS : FSEARCH_VIEW_MODE_LIST;
}

int
fsearch_application_window_get_thumbnail_size(FsearchApplicationWindow *win) {
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(win));
    return fsearch_grid_view_get_thumbnail_size(win->grid_view);
}

void
fsearch_application_window_set_view_mode(FsearchApplicationWindow *win, FsearchViewMode mode, int thumbnail_size) {
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(win));
    FsearchConfig *config = fsearch_application_get_config(FSEARCH_APPLICATION_DEFAULT);
    if (thumbnail_size > 0) {
        thumbnail_size = clamp_thumbnail_size(thumbnail_size);
        fsearch_grid_view_set_thumbnail_size(win->grid_view, thumbnail_size);
        config->thumbnail_size = thumbnail_size;
    }
    config->view_mode = mode;

    const bool to_thumbnails = mode == FSEARCH_VIEW_MODE_THUMBNAILS;
    if (to_thumbnails != showing_thumbnails(win)) {
        // Keep the cursor and the keyboard focus
        GtkWidget *from = to_thumbnails ? GTK_WIDGET(win->result_view->list_view) : GTK_WIDGET(win->grid_view);
        GtkWidget *to = to_thumbnails ? GTK_WIDGET(win->grid_view) : GTK_WIDGET(win->result_view->list_view);
        const bool had_focus = gtk_widget_has_focus(from);
        const int cursor = to_thumbnails ? fsearch_list_view_get_cursor(win->result_view->list_view)
                                         : fsearch_grid_view_get_cursor(win->grid_view);
        gtk_stack_set_visible_child(GTK_STACK(win->results_stack),
                                    to_thumbnails ? win->gridview_scrolled_window : win->listview_scrolled_window);
        if (cursor >= 0) {
            if (to_thumbnails) {
                fsearch_grid_view_set_cursor(win->grid_view, cursor);
            }
            else {
                fsearch_list_view_set_cursor(win->result_view->list_view, cursor);
            }
        }
        if (had_focus) {
            gtk_widget_grab_focus(to);
        }
    }
    update_view_mode_button(win);
    fsearch_window_actions_update(win);
}

void
fsearch_application_window_zoom_thumbnails(FsearchApplicationWindow *win, int steps) {
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(win));
    if (!showing_thumbnails(win)) {
        if (steps > 0) {
            fsearch_application_window_set_view_mode(win, FSEARCH_VIEW_MODE_THUMBNAILS, -1);
        }
        return;
    }
    // the step closest to the current size, then up or down from there
    const int current = fsearch_grid_view_get_thumbnail_size(win->grid_view);
    guint closest = 0;
    for (guint i = 1; i < G_N_ELEMENTS(thumbnail_sizes); ++i) {
        if (ABS(thumbnail_sizes[i] - current) < ABS(thumbnail_sizes[closest] - current)) {
            closest = i;
        }
    }
    const int target = CLAMP((int)closest + steps, 0, (int)G_N_ELEMENTS(thumbnail_sizes) - 1);
    fsearch_application_window_set_view_mode(win, FSEARCH_VIEW_MODE_THUMBNAILS, thumbnail_sizes[target]);
}

void
fsearch_application_window_toggle_view_mode(FsearchApplicationWindow *win) {
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(win));
    fsearch_application_window_set_view_mode(win,
                                             showing_thumbnails(win) ? FSEARCH_VIEW_MODE_LIST
                                                                     : FSEARCH_VIEW_MODE_THUMBNAILS,
                                             -1);
}

GtkWidget *
fsearch_application_window_get_results_widget(FsearchApplicationWindow *win) {
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(win));
    return showing_thumbnails(win) ? GTK_WIDGET(win->grid_view) : GTK_WIDGET(win->result_view->list_view);
}

void
fsearch_application_window_sort_results(FsearchApplicationWindow *win,
                                        FsearchDatabaseIndexProperty sort_order,
                                        FsearchSortDirection sort_direction) {
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(win));
    on_listview_sort(sort_order, sort_direction, win);
}

FsearchDatabaseIndexProperty
fsearch_application_window_get_sort_order(FsearchApplicationWindow *win) {
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(win));
    return win->result_view->sort_order;
}

FsearchSortDirection
fsearch_application_window_get_sort_direction(FsearchApplicationWindow *win) {
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(win));
    return win->result_view->sort_direction;
}

void
fsearch_application_window_reset_thumbnails(FsearchApplicationWindow *win) {
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(win));
    fsearch_result_view_reset_thumbnails(win->result_view);
}

// endregion

static void
on_database_changed(FsearchDatabase *db2, FsearchDatabaseInfo *info, gpointer user_data) {
    FsearchApplicationWindow *win = (FsearchApplicationWindow *)user_data;
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(win));

    const uint32_t num_items = fsearch_database_info_get_num_entries(info);

    fsearch_window_set_overlay_for_database_state(win, num_items);
}

static void
on_database_update_finished(FsearchDatabase *db2, FsearchDatabaseInfo *info, gpointer user_data) {
    FsearchApplicationWindow *win = (FsearchApplicationWindow *)user_data;
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(win));

    fsearch_window_listview_set_empty(win);
    fsearch_statusbar_set_num_search_results(FSEARCH_STATUSBAR(win->statusbar), 0);

    GtkWidget *update_database_button = gtk_stack_get_child_by_name(GTK_STACK(win->popover_update_button_stack),
                                                                    "update_database");
    if (update_database_button) {
        gtk_stack_set_visible_child(GTK_STACK(win->popover_update_button_stack), update_database_button);
    }

    const uint32_t num_items = fsearch_database_info_get_num_entries(info);

    fsearch_window_set_overlay_for_database_state(win, num_items);

    perform_search(win);
}

static void
on_database_load_started(FsearchDatabase *db2, gpointer user_data) {
    FsearchApplicationWindow *win = (FsearchApplicationWindow *)user_data;
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(win));

    database_load_started(win);
}

static void
on_database_scan_started(FsearchDatabase *db2, gpointer user_data) {
    FsearchApplicationWindow *win = (FsearchApplicationWindow *)user_data;
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(win));

    database_scan_started(win);
}

static void
fsearch_application_window_init(FsearchApplicationWindow *self) {
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(self));

    gtk_widget_init_template(GTK_WIDGET(self));

    guint id = gtk_application_window_get_id(GTK_APPLICATION_WINDOW(self));
    self->result_view = fsearch_result_view_new(id);

    self->search_undo = fsearch_undo_stack_new(100);
    g_signal_connect(self, "key-press-event", G_CALLBACK(on_fsearch_window_key_press_event), NULL);
    g_signal_connect(self->search_entry, "icon-press", G_CALLBACK(on_search_entry_icon_press), self);

    self->statusbar = GTK_WIDGET(fsearch_statusbar_new());
    gtk_box_pack_end(GTK_BOX(self->main_box), self->statusbar, FALSE, TRUE, 0);

    fsearch_window_actions_init(self);
    fsearch_application_window_init_listview(self);
    fsearch_application_window_init_grid_view(self);
    fsearch_application_window_init_overlays(self);
    {
        FsearchConfig *config = fsearch_application_get_config(FSEARCH_APPLICATION_DEFAULT);
        fsearch_application_window_set_view_mode(self, config->view_mode, config->thumbnail_size);
    }

    FsearchApplication *app = FSEARCH_APPLICATION_DEFAULT;
    self->db = fsearch_application_get_db(app);
    g_signal_connect_object(self->db, "search-started", G_CALLBACK(on_search_started), self, G_CONNECT_AFTER);
    g_signal_connect_object(self->db, "search-finished", G_CALLBACK(on_search_finished), self, G_CONNECT_AFTER);
    g_signal_connect_object(self->db, "sort-started", G_CALLBACK(on_sort_started), self, G_CONNECT_AFTER);
    g_signal_connect_object(self->db, "sort-finished", G_CALLBACK(on_sort_finished), self, G_CONNECT_AFTER);
    g_signal_connect_object(self->db, "scan-started", G_CALLBACK(on_database_scan_started), self, G_CONNECT_AFTER);
    g_signal_connect_object(self->db, "scan-finished", G_CALLBACK(on_database_update_finished), self, G_CONNECT_AFTER);
    g_signal_connect_object(self->db, "database-changed", G_CALLBACK(on_database_changed), self, G_CONNECT_AFTER);
    g_signal_connect_object(self->db, "load-started", G_CALLBACK(on_database_load_started), self, G_CONNECT_AFTER);
    g_signal_connect_object(self->db, "load-finished", G_CALLBACK(on_database_update_finished), self, G_CONNECT_AFTER);
    g_signal_connect_object(self->db, "selection-changed", G_CALLBACK(on_selection_changed), self, G_CONNECT_AFTER);
    g_signal_connect_object(self->db, "apply-started", G_CALLBACK(on_database_apply_started), self, G_CONNECT_AFTER);
    g_signal_connect_object(self->db, "apply-finished", G_CALLBACK(on_database_apply_finished), self, G_CONNECT_AFTER);
}

static void
on_filter_combobox_changed(GtkComboBox *widget, gpointer user_data) {
    FsearchApplicationWindow *win = user_data;
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(win));

    int active = gtk_combo_box_get_active(GTK_COMBO_BOX(win->filter_combobox));
    char *active_filter_name = gtk_combo_box_text_get_active_text(GTK_COMBO_BOX_TEXT(win->filter_combobox));
    if (active_filter_name) {
        g_clear_pointer(&win->active_filter_name, free);
        win->active_filter_name = active_filter_name;
    }
    fsearch_statusbar_set_filter(FSEARCH_STATUSBAR(win->statusbar), active ? active_filter_name : NULL);

    perform_search(win);
}

static gboolean
on_search_entry_key_press_event(GtkWidget *widget, GdkEvent *event, gpointer user_data) {
    FsearchApplicationWindow *win = user_data;
    guint keyval;
    gdk_event_get_keyval(event, &keyval);
    GdkModifierType state = 0;
    gdk_event_get_state(event, &state);
    const GdkModifierType modifiers = state & gtk_accelerator_get_default_mod_mask();

    if (modifiers == GDK_CONTROL_MASK && gdk_keyval_to_lower(keyval) == GDK_KEY_c
        && !gtk_editable_get_selection_bounds(GTK_EDITABLE(widget), NULL, NULL)
        && fsearch_application_window_get_num_selected(win) > 0) {
        // Like in Everything: with no text selected in the search field, Ctrl+C copies the selected results,
        // so they can be pasted in the file manager right after typing a search
        g_action_group_activate_action(G_ACTION_GROUP(win), "copy_clipboard", NULL);
        return TRUE;
    }

    if (modifiers == GDK_CONTROL_MASK && gdk_keyval_to_lower(keyval) == GDK_KEY_z) {
        undo_search_text(win, false);
        return TRUE;
    }
    if ((modifiers == GDK_CONTROL_MASK && gdk_keyval_to_lower(keyval) == GDK_KEY_y)
        || (modifiers == (GDK_CONTROL_MASK | GDK_SHIFT_MASK) && gdk_keyval_to_lower(keyval) == GDK_KEY_z)) {
        undo_search_text(win, true);
        return TRUE;
    }
    if (modifiers == GDK_MOD1_MASK && (keyval == GDK_KEY_Down || keyval == GDK_KEY_KP_Down)) {
        show_search_history_menu(win, NULL);
        return TRUE;
    }

    if (keyval == GDK_KEY_Down) {
        focus_results(win);
        return TRUE;
    }
    return FALSE;
}

static void
on_search_entry_activate(GtkButton *widget, gpointer user_data) {
    FsearchApplicationWindow *win = user_data;
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(win));

    commit_search_to_history(win, true);

    FsearchConfig *config = fsearch_application_get_config(FSEARCH_APPLICATION_DEFAULT);
    if (config->search_as_you_type) {
        // select the first entry in the result list if the selection is empty
        fsearch_window_actions_update(win);
        GActionGroup *group = G_ACTION_GROUP(win);
        g_action_group_activate_action(group, "open", NULL);
        gtk_widget_grab_focus(showing_thumbnails(win) ? GTK_WIDGET(win->grid_view)
                                                      : GTK_WIDGET(win->result_view->list_view));
    }
    else {
        perform_search(win);
    }
}

static int
get_digit_for_keyval(guint keyval) {
    if (keyval >= GDK_KEY_1 && keyval <= GDK_KEY_9) {
        return (int)(keyval - GDK_KEY_0);
    }
    if (keyval >= GDK_KEY_KP_1 && keyval <= GDK_KEY_KP_9) {
        return (int)(keyval - GDK_KEY_KP_0);
    }
    return 0;
}

// Ctrl+Shift+1...6 switch between list and thumbnails like in Everything. Handled here and not as accelerators,
// because with Shift held the number keys produce !, @, # ... and those differ per keyboard layout.
static gboolean
on_fsearch_window_key_press_event(GtkWidget *widget, GdkEventKey *event, gpointer user_data) {
    const GdkModifierType modifiers = event->state & gtk_accelerator_get_default_mod_mask();
    if (modifiers != (GDK_CONTROL_MASK | GDK_SHIFT_MASK)) {
        return GDK_EVENT_PROPAGATE;
    }
    GdkKeymap *keymap = gdk_keymap_get_for_display(gtk_widget_get_display(widget));
    guint base_keyval = 0;
    guint shifted_keyval = 0;
    gdk_keymap_translate_keyboard_state(keymap, event->hardware_keycode, 0, event->group, &base_keyval, NULL, NULL, NULL);
    gdk_keymap_translate_keyboard_state(keymap,
                                        event->hardware_keycode,
                                        GDK_SHIFT_MASK,
                                        event->group,
                                        &shifted_keyval,
                                        NULL,
                                        NULL,
                                        NULL);
    int digit = get_digit_for_keyval(base_keyval);
    if (digit == 0) {
        // e.g. AZERTY, where the digits need Shift
        digit = get_digit_for_keyval(shifted_keyval);
    }
    const char *view = NULL;
    switch (digit) {
    case 1:
        view = "thumbnails-384";
        break;
    case 2:
        view = "thumbnails-256";
        break;
    case 3:
        view = "thumbnails-160";
        break;
    case 4:
        view = "thumbnails-96";
        break;
    case 6:
        view = "list";
        break;
    default:
        return GDK_EVENT_PROPAGATE;
    }
    g_action_group_activate_action(G_ACTION_GROUP(widget), "view", g_variant_new_string(view));
    return GDK_EVENT_STOP;
}

static gboolean
on_fsearch_window_delete_event(GtkWidget *widget, GdkEvent *event, gpointer user_data) {
    FsearchApplicationWindow *win = FSEARCH_APPLICATION_WINDOW(widget);
    FsearchApplication *app = FSEARCH_APPLICATION_DEFAULT;
    // Stores window size, column widths and sort order in the config
    fsearch_application_window_prepare_shutdown(win);
    if (fsearch_application_should_hide_on_close(app, GTK_WINDOW(widget))) {
        gtk_widget_hide(widget);
        fsearch_application_window_hidden_to_background(app);
        return TRUE;
    }
    g_clear_pointer(&widget, gtk_widget_destroy);
    return TRUE;
}

static void
fsearch_application_window_class_init(FsearchApplicationWindowClass *klass) {
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    GtkWidgetClass *widget_class = GTK_WIDGET_CLASS(klass);

    object_class->constructed = fsearch_application_window_constructed;
    object_class->finalize = fsearch_application_window_finalize;

    gtk_widget_class_set_template_from_resource(widget_class, "/io/github/cboxdoerfer/fsearch/ui/fsearch_window.ui");
    gtk_widget_class_bind_template_child(widget_class, FsearchApplicationWindow, app_menu);
    gtk_widget_class_bind_template_child(widget_class, FsearchApplicationWindow, filter_combobox);
    gtk_widget_class_bind_template_child(widget_class, FsearchApplicationWindow, filter_revealer);
    gtk_widget_class_bind_template_child(widget_class, FsearchApplicationWindow, headerbar_box);
    gtk_widget_class_bind_template_child(widget_class, FsearchApplicationWindow, listview_scrolled_window);
    gtk_widget_class_bind_template_child(widget_class, FsearchApplicationWindow, main_box);
    gtk_widget_class_bind_template_child(widget_class, FsearchApplicationWindow, main_stack);
    gtk_widget_class_bind_template_child(widget_class, FsearchApplicationWindow, main_result_overlay);
    gtk_widget_class_bind_template_child(widget_class, FsearchApplicationWindow, menu_box);
    gtk_widget_class_bind_template_child(widget_class, FsearchApplicationWindow, popover_update_button_stack);
    gtk_widget_class_bind_template_child(widget_class, FsearchApplicationWindow, search_box);
    gtk_widget_class_bind_template_child(widget_class, FsearchApplicationWindow, search_button_revealer);
    gtk_widget_class_bind_template_child(widget_class, FsearchApplicationWindow, search_entry);

    gtk_widget_class_bind_template_callback(widget_class, on_filter_combobox_changed);
    gtk_widget_class_bind_template_callback(widget_class, on_fsearch_window_delete_event);
    gtk_widget_class_bind_template_child(widget_class, FsearchApplicationWindow, results_stack);
    gtk_widget_class_bind_template_child(widget_class, FsearchApplicationWindow, gridview_scrolled_window);
    gtk_widget_class_bind_template_child(widget_class, FsearchApplicationWindow, view_mode_button);
    gtk_widget_class_bind_template_child(widget_class, FsearchApplicationWindow, view_mode_image);
    gtk_widget_class_bind_template_callback(widget_class, on_search_entry_activate);
    gtk_widget_class_bind_template_callback(widget_class, on_search_entry_changed);
    gtk_widget_class_bind_template_callback(widget_class, on_search_entry_key_press_event);
}

void
fsearch_application_window_apply_statusbar_revealer_config(FsearchApplicationWindow *win) {
    FsearchApplication *app = FSEARCH_APPLICATION_DEFAULT;
    FsearchConfig *config = fsearch_application_get_config(app);
    GtkWidget *frames[] = {win->listview_scrolled_window, win->gridview_scrolled_window};
    for (guint i = 0; i < G_N_ELEMENTS(frames); ++i) {
        GtkStyleContext *frame_style = gtk_widget_get_style_context(frames[i]);
        if (!config->show_statusbar) {
            gtk_style_context_add_class(frame_style, "results_frame_last");
        }
        else {
            gtk_style_context_remove_class(frame_style, "results_frame_last");
        }
    }
    gtk_revealer_set_reveal_child(GTK_REVEALER(win->statusbar), config->show_statusbar);

    fsearch_statusbar_set_revealer_visibility(FSEARCH_STATUSBAR(win->statusbar),
                                              FSEARCH_STATUSBAR_REVEALER_MATCH_CASE,
                                              config->match_case);
    fsearch_statusbar_set_revealer_visibility(FSEARCH_STATUSBAR(win->statusbar),
                                              FSEARCH_STATUSBAR_REVEALER_REGEX,
                                              config->enable_regex);
    fsearch_statusbar_set_revealer_visibility(FSEARCH_STATUSBAR(win->statusbar),
                                              FSEARCH_STATUSBAR_REVEALER_SEARCH_IN_PATH,
                                              config->search_in_path);
}

void
fsearch_application_window_apply_search_revealer_config(FsearchApplicationWindow *win) {
    FsearchApplication *app = FSEARCH_APPLICATION_DEFAULT;
    FsearchConfig *config = fsearch_application_get_config(app);
    GtkStyleContext *filter_style = gtk_widget_get_style_context(win->filter_combobox);
    if (config->show_search_button && config->show_filter) {
        gtk_style_context_add_class(filter_style, "filter_centered");
    }
    else {
        gtk_style_context_remove_class(filter_style, "filter_centered");
    }
    GtkStyleContext *entry_style = gtk_widget_get_style_context(win->search_entry);
    if (config->show_search_button || config->show_filter) {
        gtk_style_context_add_class(entry_style, "search_entry_has_neighbours");
    }
    else {
        gtk_style_context_remove_class(entry_style, "search_entry_has_neighbours");
    }

    gtk_revealer_set_reveal_child(GTK_REVEALER(win->filter_revealer), config->show_filter);
    gtk_revealer_set_reveal_child(GTK_REVEALER(win->search_button_revealer), config->show_search_button);
}

void
fsearch_application_window_update_query_flags(FsearchApplicationWindow *win) {
    apply_filter_config(win);
}

static FsearchDatabaseIndexProperty
get_sort_order_for_name(const char *name) {
    if (!name) {
        g_warning("[get_sort_order_for_name] name is nullptr");
        return DATABASE_INDEX_PROPERTY_NAME;
    }
    if (!strcmp(name, DATABASE_INDEX_PROPERTY_NAME_STRING)) {
        return DATABASE_INDEX_PROPERTY_NAME;
    }
    else if (!strcmp(name, DATABASE_INDEX_PROPERTY_PATH_STRING)) {
        return DATABASE_INDEX_PROPERTY_PATH;
    }
    else if (!strcmp(name, DATABASE_INDEX_PROPERTY_SIZE_STRING)) {
        return DATABASE_INDEX_PROPERTY_SIZE;
    }
    else if (!strcmp(name, DATABASE_INDEX_PROPERTY_MODIFICATION_TIME_STRING)) {
        return DATABASE_INDEX_PROPERTY_MODIFICATION_TIME;
    }
    else if (!strcmp(name, DATABASE_INDEX_PROPERTY_EXTENSION_STRING)) {
        return DATABASE_INDEX_PROPERTY_EXTENSION;
    }
    else if (!strcmp(name, DATABASE_INDEX_PROPERTY_FILETYPE_STRING)) {
        return DATABASE_INDEX_PROPERTY_FILETYPE;
    }
    else {
        return DATABASE_INDEX_PROPERTY_NAME;
    }
}

static char *
get_sort_name_for_type(FsearchDatabaseIndexProperty type) {
    const char *name = NULL;
    switch (type) {
    case DATABASE_INDEX_PROPERTY_NAME:
        name = DATABASE_INDEX_PROPERTY_NAME_STRING;
        break;
    case DATABASE_INDEX_PROPERTY_PATH:
        name = DATABASE_INDEX_PROPERTY_PATH_STRING;
        break;
    case DATABASE_INDEX_PROPERTY_MODIFICATION_TIME:
        name = DATABASE_INDEX_PROPERTY_MODIFICATION_TIME_STRING;
        break;
    case DATABASE_INDEX_PROPERTY_EXTENSION:
        name = DATABASE_INDEX_PROPERTY_EXTENSION_STRING;
        break;
    case DATABASE_INDEX_PROPERTY_FILETYPE:
        name = DATABASE_INDEX_PROPERTY_FILETYPE_STRING;
        break;
    case DATABASE_INDEX_PROPERTY_SIZE:
        name = DATABASE_INDEX_PROPERTY_SIZE_STRING;
        break;
    default:
        name = DATABASE_INDEX_PROPERTY_NAME_STRING;
    }
    return g_strdup(name);
}

void
fsearch_application_window_prepare_shutdown(gpointer self) {
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(self));
    FsearchApplicationWindow *win = self;
    FsearchApplication *app = FSEARCH_APPLICATION_DEFAULT;
    FsearchConfig *config = fsearch_application_get_config(app);

    gint width = 850;
    gint height = 800;
    gtk_window_get_size(GTK_WINDOW(self), &width, &height);
    config->window_width = width;
    config->window_height = height;

    if (win->result_view && win->result_view->list_view) {
        FsearchListView *list_view = win->result_view->list_view;
        config->sort_ascending = fsearch_list_view_get_sort_direction(list_view) == FSEARCH_SORT_DIRECTION_ASCENDING ? true : false;

        if (config->sort_by) {
            g_clear_pointer(&config->sort_by, g_free);
        }
        config->sort_by = get_sort_name_for_type(fsearch_list_view_get_sort_order(list_view));

        // update the config with the widths of all columns whose width we can store
        const struct {
            int type;
            uint32_t *width;
        } columns[] = {
            {DATABASE_INDEX_PROPERTY_NAME, &config->name_column_width},
            {DATABASE_INDEX_PROPERTY_PATH, &config->path_column_width},
            {DATABASE_INDEX_PROPERTY_FILETYPE, &config->type_column_width},
            {DATABASE_INDEX_PROPERTY_EXTENSION, &config->extension_column_width},
            {DATABASE_INDEX_PROPERTY_SIZE, &config->size_column_width},
            {DATABASE_INDEX_PROPERTY_MODIFICATION_TIME, &config->modified_column_width},
        };
        for (int i = 0; i < G_N_ELEMENTS(columns); i++) {
            const FsearchListViewColumn *col = fsearch_list_view_get_first_column_for_type(list_view, columns[i].type);
            if (col) {
                *columns[i].width = col->width;
            }
        }
    }
}

void
fsearch_application_window_added(FsearchApplicationWindow *win, FsearchApplication *app) {
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(win));
    guint win_id = gtk_application_window_get_id(GTK_APPLICATION_WINDOW(win));

    if (win_id <= 0) {
        g_warning("[window_added] window isn't part of FsearchApplication");
        return;
    }

    win->result_view->view_id = win_id;

    FsearchConfig *config = fsearch_application_get_config(app);

    FsearchDatabaseIndexProperty sort_order = config->restore_sort_order ? get_sort_order_for_name(config->sort_by)
                                                                         : DATABASE_INDEX_PROPERTY_NAME;
    if (sort_order == DATABASE_INDEX_PROPERTY_FILETYPE) {
        // file type order is not indexed, so it would make startup really slow
        // -> fall back to sort by name instead
        sort_order = DATABASE_INDEX_PROPERTY_NAME;
    }
    const FsearchSortDirection sort_direction = config->restore_sort_order
                                    ? (config->sort_ascending ? FSEARCH_SORT_DIRECTION_ASCENDING : FSEARCH_SORT_DIRECTION_DESCENDING)
                                    : FSEARCH_SORT_DIRECTION_ASCENDING;

    fsearch_window_apply_config(win);
    fsearch_list_view_set_config(win->result_view->list_view, 0, sort_order, sort_direction);
    perform_search(win);
}

void
fsearch_application_window_cancel_current_task(FsearchApplicationWindow *win) {
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(win));
    if (win->work_search) {
        fsearch_database_work_cancel(win->work_search);
    }
    if (win->work_sort) {
        fsearch_database_work_cancel(win->work_sort);
    }
}

void
fsearch_application_window_invert_selection(FsearchApplicationWindow *self) {
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(self));
    modify_selection(self, FSEARCH_SELECTION_TYPE_INVERT, 0, 0);
}

void
fsearch_application_window_unselect_all(FsearchApplicationWindow *self) {
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(self));
    modify_selection(self, FSEARCH_SELECTION_TYPE_CLEAR, 0, 0);
}

void
fsearch_application_window_select_all(FsearchApplicationWindow *self) {
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(self));
    modify_selection(self, FSEARCH_SELECTION_TYPE_ALL, 0, 0);
}

uint32_t
fsearch_application_window_get_num_selected(FsearchApplicationWindow *self) {
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(self));

    return self->num_folders_selected + self->num_files_selected;
}

void
fsearch_application_window_selection_for_each(FsearchApplicationWindow *self,
                                              FsearchDatabaseForeachFunc func,
                                              gpointer user_data) {
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(self));

    const guint win_id = gtk_application_window_get_id(GTK_APPLICATION_WINDOW(self));
    fsearch_database_selection_foreach(self->db, win_id, func, user_data);
}

FsearchDatabaseEntryInfo *
fsearch_application_window_get_entry_info_for_row(FsearchApplicationWindow *self, uint32_t row_idx) {
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(self));

    return fsearch_result_view_get_entry_info(self->result_view, row_idx);
}

void
fsearch_application_window_focus_search_entry(FsearchApplicationWindow *win) {
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(win));
    // Make sure the entry also has focus and the text is selected
    gtk_widget_grab_focus(win->search_entry);
}

GtkEntry *
fsearch_application_window_get_search_entry(FsearchApplicationWindow *self) {
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(self));
    return GTK_ENTRY(self->search_entry);
}

FsearchStatusbar *
fsearch_application_window_get_statusbar(FsearchApplicationWindow *self) {
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(self));
    return FSEARCH_STATUSBAR(self->statusbar);
}

void
fsearch_application_window_set_database_index_progress(FsearchApplicationWindow *self, const char *text) {
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(self));
    fsearch_statusbar_set_database_index_text(FSEARCH_STATUSBAR(self->statusbar), text);
}

uint32_t
fsearch_application_window_get_num_rows(FsearchApplicationWindow *self) {
    if (self->result_view->list_view) {
        return fsearch_list_view_get_num_rows(self->result_view->list_view);
    }
    return 0;
}

gint
fsearch_application_window_get_active_filter(FsearchApplicationWindow *self) {
    return gtk_combo_box_get_active(GTK_COMBO_BOX(self->filter_combobox));
}

void
fsearch_application_window_set_active_filter(FsearchApplicationWindow *self, guint active_filter) {
    gtk_combo_box_set_active(GTK_COMBO_BOX(self->filter_combobox), (gint)active_filter);
}

void
fsearch_application_window_update_listview_config(FsearchApplicationWindow *win) {
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(win));

    FsearchConfig *config = fsearch_application_get_config(FSEARCH_APPLICATION_DEFAULT);
    fsearch_list_view_set_single_click_activate(win->result_view->list_view, config->single_click_open);
    gtk_widget_set_has_tooltip(GTK_WIDGET(win->result_view->list_view), config->enable_list_tooltips);
    apply_initial_sort_directions(win->result_view->list_view, config);
    if (win->grid_view) {
        fsearch_grid_view_set_single_click_activate(win->grid_view, config->single_click_open);
        gtk_widget_set_has_tooltip(GTK_WIDGET(win->grid_view), config->enable_list_tooltips);
    }

    redraw_listview(win);
}

void
fsearch_application_window_toggle_app_menu(FsearchApplicationWindow *self) {
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(self));
    GtkToggleButton *app_menu = GTK_TOGGLE_BUTTON(self->app_menu);
    gtk_toggle_button_set_active(app_menu, !gtk_toggle_button_get_active(app_menu));
}

FsearchListView *
fsearch_application_window_get_listview(FsearchApplicationWindow *self) {
    g_assert(FSEARCH_IS_APPLICATION_WINDOW(self));
    return self->result_view->list_view;
}

FsearchApplicationWindow *
fsearch_application_window_new(FsearchApplication *app) {
    g_assert(FSEARCH_IS_APPLICATION(app));
    return g_object_new(FSEARCH_APPLICATION_WINDOW_TYPE, "application", app, NULL);
}