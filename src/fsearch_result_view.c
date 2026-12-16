#define G_LOG_DOMAIN "fsearch-result-view"

#include "fsearch_result_view.h"

#include "fsearch.h"
#include "fsearch_config.h"
#include "fsearch_database_entry_info.h"
#include "fsearch_file_utils.h"
#include "fsearch_grid_view.h"
#include "fsearch_thumbnail_cache.h"

#include <glib/gi18n.h>
#include <gtk/gtk.h>
#include <math.h>
#include <stdint.h>
#include <sys/stat.h>

static int32_t
get_icon_size_for_height(int32_t height) {
    if (height < 24) {
        return 16;
    }
    if (height < 32) {
        return 24;
    }
    if (height < 48) {
        return 32;
    }
    return 48;
}

static GdkPixbuf *
get_pixbuf_from_gicon(FsearchResultView *result_view, GIcon *icon, int32_t icon_size, int32_t scale_factor) {
    GdkPixbuf *pixbuf = g_hash_table_lookup(result_view->pixbuf_cache, icon);
    if (pixbuf) {
        return pixbuf;
    }

    GtkIconTheme *icon_theme = gtk_icon_theme_get_default();
    g_return_val_if_fail(icon_theme, NULL);

    if (G_IS_THEMED_ICON(icon)) {
        const char *const *names = g_themed_icon_get_names(G_THEMED_ICON(icon));
        if (!names) {
            return NULL;
        }

        g_autoptr(GtkIconInfo) icon_info = gtk_icon_theme_choose_icon_for_scale(icon_theme,
                                                                                (const char **)names,
                                                                                icon_size,
                                                                                scale_factor,
                                                                                GTK_ICON_LOOKUP_FORCE_SIZE);
        if (!icon_info) {
            return NULL;
        }

        pixbuf = gtk_icon_info_load_icon(icon_info, NULL);
    }
    else if (G_IS_LOADABLE_ICON(icon)) {
        g_autoptr(GInputStream) stream = g_loadable_icon_load(G_LOADABLE_ICON(icon), icon_size, NULL, NULL, NULL);
        if (stream) {
            pixbuf = gdk_pixbuf_new_from_stream_at_scale(stream, icon_size, icon_size, TRUE, NULL, NULL);
        }
    }

    if (pixbuf) {
        g_hash_table_insert(result_view->pixbuf_cache, g_object_ref(icon), pixbuf);
    }
    return pixbuf;
}

static gpointer
get_key_from_row_idx(uint32_t idx) {
    return GUINT_TO_POINTER(idx + 1);
}

static gboolean
try_get_entry_info(FsearchResultView *result_view, uint32_t row, FsearchDatabaseEntryInfo **info) {
    gpointer key = get_key_from_row_idx(row);
    if (g_hash_table_lookup_extended(result_view->item_info_cache, key, NULL, (gpointer *)info)) {
        return TRUE;
    }
    if (fsearch_database_try_get_item_info(result_view->db,
                                           result_view->view_id,
                                           row,
                                           FSEARCH_DATABASE_ENTRY_INFO_FLAG_ALL,
                                           info)
        == FSEARCH_RESULT_SUCCESS) {
        g_hash_table_insert(result_view->item_info_cache, key, *info);
        return TRUE;
    }
    g_autoptr(FsearchDatabaseWork) work = fsearch_database_work_new_get_item_info(result_view->view_id,
                                                                                  row,
                                                                                  FSEARCH_DATABASE_ENTRY_INFO_FLAG_ALL);
    fsearch_database_queue_work(result_view->db, work);
    g_hash_table_insert(result_view->item_info_cache, key, NULL);
    return FALSE;
}

static void
set_pango_layout_attributes(PangoLayout *layout, FsearchDatabaseEntryInfo *info, FsearchDatabaseIndexProperty idx) {
    if (!info) {
        return;
    }

    g_assert(idx >= 0 && idx < NUM_DATABASE_INDEX_PROPERTIES);
    GHashTable *highlights = fsearch_database_entry_info_get_highlights(info);
    if (!highlights) {
        return;
    }
    PangoAttrList *attrs = g_hash_table_lookup(highlights, GUINT_TO_POINTER(idx));
    if (!attrs) {
        return;
    }

    pango_layout_set_attributes(layout, attrs);
}

FsearchDatabaseEntryInfo *
fsearch_result_view_get_entry_info(FsearchResultView *view, uint32_t row) {
    FsearchDatabaseEntryInfo *info = NULL;
    if (!try_get_entry_info(view, row, &info) || !info) {
        return NULL;
    }
    return fsearch_database_entry_info_ref(info);
}

char *
fsearch_result_view_query_tooltip(FsearchResultView *view,
                                  uint32_t row,
                                  FsearchListViewColumn *col,
                                  PangoLayout *layout,
                                  uint32_t row_height) {
    FsearchConfig *config = fsearch_application_get_config(FSEARCH_APPLICATION_DEFAULT);

    FsearchDatabaseEntryInfo *info = NULL;
    if (try_get_entry_info(view, row, &info)) {
        if (!info) {
            // TODO: handle async case when info isn't ready yet
            return NULL;
        }
    }
    else {
        return NULL;
    }

    int32_t width = col->effective_width - 2 * ROW_PADDING_X;
    g_autofree char *text = NULL;

    switch (col->type) {
    case DATABASE_INDEX_PROPERTY_NAME: {
        if (config->show_listview_icons) {
            int32_t icon_size = get_icon_size_for_height((int32_t)row_height - ROW_PADDING_X);
            width -= 2 * ROW_PADDING_X + icon_size;
        }
        text = g_filename_display_name(fsearch_database_entry_info_get_name(info)->str);
        break;
    }
    case DATABASE_INDEX_PROPERTY_PATH: {
        text = g_filename_display_name(fsearch_database_entry_info_get_path(info)->str);
        break;
    }
    case DATABASE_INDEX_PROPERTY_EXTENSION: {
        text = g_strdup(fsearch_database_entry_info_get_extension(info)->str);
        break;
    }
    case DATABASE_INDEX_PROPERTY_FILETYPE: {
        text = fsearch_file_utils_get_file_type(
            fsearch_database_entry_info_get_name(info)->str,
            fsearch_database_entry_info_get_entry_type(info) == DATABASE_ENTRY_TYPE_FOLDER ? TRUE : FALSE);
        break;
    }
    case DATABASE_INDEX_PROPERTY_SIZE:
        text = fsearch_file_utils_get_size_formatted(fsearch_database_entry_info_get_size(info),
                                                     config->show_base_2_units);
        break;
    case DATABASE_INDEX_PROPERTY_MODIFICATION_TIME: {
        const time_t mtime = fsearch_database_entry_info_get_mtime(info);
        char mtime_formatted[100] = "";
        strftime(mtime_formatted,
                 sizeof(mtime_formatted),
                 "%Y-%m-%d %H:%M",
                 //"%Y-%m-%d %H:%M",
                 localtime(&mtime));
        text = g_strdup(mtime_formatted);
        break;
    }
    default:
        g_warning("[query_tooltip] unknown index type");
    }

    g_return_val_if_fail(text, NULL);

    pango_layout_set_text(layout, text, -1);

    int32_t layout_width = 0;
    pango_layout_get_pixel_size(layout, &layout_width, NULL);
    width -= layout_width;

    if (width < 0) {
        return g_steal_pointer(&text);
    }
    return NULL;
}

static cairo_surface_t *
get_cairo_surface_for_gicon(FsearchResultView *result_view,
                            GdkWindow *win,
                            GIcon *icon,
                            int32_t icon_size,
                            int32_t scale_factor) {
    GdkPixbuf *pixbuf = get_pixbuf_from_gicon(result_view, icon, icon_size, scale_factor);
    if (!pixbuf) {
        return NULL;
    }
    return gdk_cairo_surface_create_from_pixbuf(pixbuf, scale_factor, win);
}

typedef struct {
    FsearchResultView *view;
    char *path;
    GCancellable *cancellable;
    uint32_t idx;
} ResultViewIconLoadCtx;

static void
icon_load_free(ResultViewIconLoadCtx *icon_load_ctx) {
    icon_load_ctx->view = NULL;
    g_clear_object(&icon_load_ctx->cancellable);
    g_clear_pointer(&icon_load_ctx->path, g_free);
    g_free(icon_load_ctx);
}

static GIcon *
get_placeholder_icon(const char *name, gboolean is_dir) {
    if (is_dir) {
        return g_themed_icon_new("folder");
    }
    // Try to guess an icon from the name only first
    g_autofree char *content_type = g_content_type_guess(name, NULL, 0, NULL);
    if (!content_type) {
        // Use a blank file icon
        return g_themed_icon_new("application-octet-stream");
    }
    GIcon *icon = g_content_type_get_icon(content_type);
    return icon ? icon : g_themed_icon_new("application-octet-stream");
}

static void
on_icon_ready(GObject *source, GAsyncResult *res, gpointer user_data) {
    ResultViewIconLoadCtx *icon_load_ctx = user_data;

    if (!icon_load_ctx->view) {
        // Request was cancelled, free icon load context
        g_clear_pointer(&icon_load_ctx, icon_load_free);
        return;
    }

    g_autoptr(GError) error = NULL;
    g_autoptr(GFileInfo) file_info = g_file_query_info_finish(G_FILE(source), res, &error);

    FsearchResultView *view = icon_load_ctx->view;
    g_hash_table_remove(view->icon_loads, icon_load_ctx->path);

    // If the async call failed to load an icon we can probably assume that the entry doesn't exist anymore,
    // hence we cache an edit-delete icon instead
    GIcon *icon = file_info ? g_file_info_get_icon(file_info) : NULL;
    g_hash_table_insert(view->icon_cache,
                        g_strdup(icon_load_ctx->path),
                        icon ? g_object_ref(icon) : g_themed_icon_new("edit-delete"));
    fsearch_list_view_redraw_row(view->list_view, icon_load_ctx->idx);

    g_clear_pointer(&icon_load_ctx, icon_load_free);
}

static void
queue_icon_load(FsearchResultView *view, const char *path, uint32_t idx) {
    if (g_hash_table_contains(view->icon_loads, path)) {
        // Icon is already cached, no need to load again
        return;
    }

    ResultViewIconLoadCtx *icon_load_ctx = g_new0(ResultViewIconLoadCtx, 1);
    icon_load_ctx->view = view;
    icon_load_ctx->path = g_strdup(path);
    icon_load_ctx->idx = idx;
    icon_load_ctx->cancellable = g_cancellable_new();

    // Add IconLoadCtx to the hash table of loading icons
    g_hash_table_insert(view->icon_loads, g_strdup(path), icon_load_ctx);

    // Fire of async request to fetch the icon
    g_autoptr(GFile) file = g_file_new_for_path(path);
    g_file_query_info_async(file,
                            "standard::icon",
                            G_FILE_QUERY_INFO_NONE,
                            G_PRIORITY_DEFAULT,
                            icon_load_ctx->cancellable,
                            on_icon_ready,
                            icon_load_ctx);
}

static void
cancel_icon_loads(FsearchResultView *view) {
    GHashTableIter iter;
    gpointer value;
    g_hash_table_iter_init(&iter, view->icon_loads);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        ResultViewIconLoadCtx *icon_load_ctx = value;
        icon_load_ctx->view = NULL;
        g_cancellable_cancel(icon_load_ctx->cancellable);
    }
    g_hash_table_remove_all(view->icon_loads);
}

void
fsearch_result_view_draw_row(FsearchResultView *result_view,
                             cairo_t *cr,
                             GdkWindow *bin_window,
                             PangoLayout *layout,
                             GtkStyleContext *context,
                             GList *columns,
                             cairo_rectangle_int_t *rect,
                             uint32_t row,
                             gboolean row_selected,
                             gboolean row_focused,
                             gboolean row_hovered,
                             gboolean right_to_left_text) {
    if (!columns) {
        return;
    }

    const int32_t icon_size = get_icon_size_for_height(rect->height - ROW_PADDING_X);
    const int32_t scale_factor = gdk_window_get_scale_factor(bin_window);

    if (result_view->row_height != rect->height || result_view->scale_factor != scale_factor) {
        g_hash_table_remove_all(result_view->pixbuf_cache);
        result_view->row_height = rect->height;
        result_view->scale_factor = scale_factor;
    }

    gboolean pending = FALSE;
    FsearchDatabaseEntryInfo *info = NULL;
    if (try_get_entry_info(result_view, row, &info)) {
        if (!info) {
            pending = TRUE;
        }
    }
    else {
        return;
    }

    GtkStateFlags flags = gtk_style_context_get_state(context);
    if (!pending && info) {
        row_selected = fsearch_database_entry_info_get_selected(info);
    }
    if (row_selected) {
        flags |= GTK_STATE_FLAG_SELECTED;
    }
    if (row_focused) {
        flags |= GTK_STATE_FLAG_FOCUSED;
    }

    gtk_style_context_save(context);
    gtk_style_context_set_state(context, flags);

    // Render row background
    gtk_render_background(context, cr, rect->x, rect->y, rect->width, rect->height);
    if (row_hovered) {
        GdkRGBA color = {};
        gtk_style_context_get_color(context, flags, &color);
        color.alpha = 0.05;

        cairo_save(cr);
        gdk_cairo_set_source_rgba(cr, &color);
        cairo_rectangle(cr, rect->x, rect->y, rect->width, rect->height);
        cairo_fill(cr);
        cairo_restore(cr);
    }

    FsearchConfig *config = fsearch_application_get_config(FSEARCH_APPLICATION_DEFAULT);

    // Render row foreground
    int32_t x = rect->x;
    for (GList *col = columns; col != NULL; col = col->next) {
        FsearchListViewColumn *column = col->data;
        if (!column->visible) {
            continue;
        }
        cairo_save(cr);
        cairo_rectangle(cr, x, rect->y, column->effective_width, rect->height);
        cairo_clip(cr);
        int32_t dx = 0;
        int32_t dw = 0;
        pango_layout_set_attributes(layout, NULL);

        g_autofree char *text_autofree = NULL;
        const char *text = NULL;
        char text_time[100] = "";
        int text_len = -1;

        if (pending) {
            text = "Loading...";
            text_len = strlen(text);
        }
        else {
            switch (column->type) {
            case DATABASE_INDEX_PROPERTY_NAME: {
                text = fsearch_database_entry_info_get_name(info)->str;

                if (config->show_listview_icons) {
                    GString *path_full = fsearch_database_entry_info_get_path_full(info);
                    GIcon *icon = g_hash_table_lookup(result_view->icon_cache, path_full->str);
                    g_autoptr(GIcon) placeholder = NULL;
                    if (!icon) {
                        queue_icon_load(result_view, path_full->str, row);
                        placeholder = get_placeholder_icon(fsearch_database_entry_info_get_name(info)->str,
                                                           fsearch_database_entry_info_get_entry_type(info)
                                                               == DATABASE_ENTRY_TYPE_FOLDER);
                        icon = placeholder;
                    }
                    cairo_surface_t *icon_surface = icon ? get_cairo_surface_for_gicon(result_view,
                                                                                       bin_window,
                                                                                       icon,
                                                                                       icon_size,
                                                                                       scale_factor)
                                                         : NULL;
                    if (icon_surface) {
                        int32_t x_icon = x;
                        if (right_to_left_text) {
                            x_icon += column->effective_width - icon_size - ROW_PADDING_X;
                        }
                        else {
                            x_icon += ROW_PADDING_X;
                            dx += icon_size + 2 * ROW_PADDING_X;
                        }
                        dw += icon_size + 2 * ROW_PADDING_X;
                        gtk_render_icon_surface(context,
                                                cr,
                                                icon_surface,
                                                x_icon,
                                                rect->y + floor((rect->height - icon_size) / 2.0));
                        g_clear_pointer(&icon_surface, cairo_surface_destroy);
                    }
                }
                break;
            }
            case DATABASE_INDEX_PROPERTY_PATH: {
                GString *path = fsearch_database_entry_info_get_path(info);
                text = path->str;
                text_len = path->len;
                break;
            }
            case DATABASE_INDEX_PROPERTY_SIZE:
                text_autofree = fsearch_file_utils_get_size_formatted(fsearch_database_entry_info_get_size(info),
                                                                      config->show_base_2_units);
                text = text_autofree;
                break;
            case DATABASE_INDEX_PROPERTY_EXTENSION: {
                text = fsearch_database_entry_info_get_extension(info)->str;
                break;
            }
            case DATABASE_INDEX_PROPERTY_FILETYPE:
                text_autofree = fsearch_file_utils_get_file_type(
                    fsearch_database_entry_info_get_name(info)->str,
                    fsearch_database_entry_info_get_entry_type(info) == DATABASE_ENTRY_TYPE_FOLDER ? TRUE : FALSE);
                text = text_autofree;
                break;
            case DATABASE_INDEX_PROPERTY_MODIFICATION_TIME: {
                const time_t mtime = fsearch_database_entry_info_get_mtime(info);
                strftime(text_time,
                         100,
                         "%Y-%m-%d %H:%M",
                         //"%Y-%m-%d %H:%M",
                         localtime(&mtime));
                text = text_time;
                break;
            }
            default:
                text = NULL;
            }
        }

        if (config->highlight_search_terms) {
            set_pango_layout_attributes(layout, info, column->type);
        }

        if (!right_to_left_text) {
            pango_layout_set_alignment(layout, PANGO_ALIGN_LEFT);
            pango_layout_set_auto_dir(layout, FALSE);
        }

        pango_layout_set_text(layout, text ? text : _("Invalid row data"), text_len);

        pango_layout_set_width(layout, (column->effective_width - 2 * ROW_PADDING_X - dw) * PANGO_SCALE);
        pango_layout_set_alignment(layout, column->alignment);
        pango_layout_set_ellipsize(layout, column->ellipsize_mode);
        gtk_render_layout(context, cr, x + ROW_PADDING_X + dx, rect->y + ROW_PADDING_Y, layout);
        x += column->effective_width;
        cairo_restore(cr);
    }
    gtk_style_context_restore(context);
}

void
fsearch_result_view_row_cache_reset(FsearchResultView *result_view) {
    g_return_if_fail(result_view);
    g_hash_table_remove_all(result_view->item_info_cache);
    cancel_icon_loads(result_view);
}

static void
on_item_info_ready(FsearchDatabase *db, guint view_id, guint idx, FsearchDatabaseEntryInfo *info, FsearchResultView *view) {
    if (view_id != view->view_id) {
        return;
    }
    gpointer key = get_key_from_row_idx(idx);
    if (!info) {
        // The row no longer exists in the current search view (e.g. a newer or cancelled search
        // replaced it while this request was in flight). Drop any placeholder cached for it so
        // the next time it's rendered we ask again, instead of leaving it stuck blank until the
        // whole cache happens to get reset.
        if (g_hash_table_remove(view->item_info_cache, key)) {
            fsearch_list_view_redraw_row(view->list_view, idx);
            if (view->grid_view) {
                fsearch_grid_view_redraw_item(FSEARCH_GRID_VIEW(view->grid_view), idx);
            }
        }
        return;
    }
    if (!g_hash_table_lookup(view->item_info_cache, key)) {
        g_hash_table_insert(view->item_info_cache, key, fsearch_database_entry_info_ref(info));
        fsearch_list_view_redraw_row(view->list_view, idx);
        if (view->grid_view) {
            fsearch_grid_view_redraw_item(FSEARCH_GRID_VIEW(view->grid_view), idx);
        }
    }
}

static void
entry_info_free(FsearchDatabaseEntryInfo *info) {
    if (!info) {
        return;
    }
    g_clear_pointer(&info, fsearch_database_entry_info_unref);
}

static void
on_icon_theme_changed(GtkIconTheme *icon_theme, gpointer user_data) {
    FsearchResultView *result_view = user_data;
    g_hash_table_remove_all(result_view->pixbuf_cache);
    g_hash_table_remove_all(result_view->icon_cache);
    g_hash_table_remove_all(result_view->grid_icon_cache);
    if (result_view->list_view) {
        gtk_widget_queue_draw(GTK_WIDGET(result_view->list_view));
    }
    if (result_view->grid_view) {
        gtk_widget_queue_draw(result_view->grid_view);
    }
}

FsearchResultView *
fsearch_result_view_new(guint view_id) {
    FsearchResultView *result_view = calloc(1, sizeof(FsearchResultView));
    g_assert(result_view);

    result_view->view_id = view_id;
    result_view->item_info_cache = g_hash_table_new_full(g_direct_hash,
                                                         g_direct_equal,
                                                         NULL,
                                                         (GDestroyNotify)entry_info_free);
    result_view->db = fsearch_application_get_db(FSEARCH_APPLICATION_DEFAULT);

    result_view->scale_factor = 1;
    result_view->pixbuf_cache = g_hash_table_new_full(g_icon_hash, (GEqualFunc)g_icon_equal, g_object_unref, g_object_unref);
    result_view->icon_cache = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
    result_view->icon_loads = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    result_view->grid_icon_cache = g_hash_table_new_full(g_str_hash,
                                                         g_str_equal,
                                                         g_free,
                                                         (GDestroyNotify)cairo_surface_destroy);

    result_view->icon_theme_change_handler_id = g_signal_connect(gtk_icon_theme_get_default(),
                                                                 "changed",
                                                                 G_CALLBACK(on_icon_theme_changed),
                                                                 result_view);
    g_signal_connect(result_view->db, "item-info-ready", G_CALLBACK(on_item_info_ready), result_view);
    return result_view;
}

void
fsearch_result_view_free(FsearchResultView *result_view) {
    cancel_icon_loads(result_view);
    g_clear_signal_handler(&result_view->icon_theme_change_handler_id, gtk_icon_theme_get_default());
    g_clear_pointer(&result_view->item_info_cache, g_hash_table_unref);
    g_clear_pointer(&result_view->pixbuf_cache, g_hash_table_unref);
    g_clear_pointer(&result_view->icon_cache, g_hash_table_unref);
    g_clear_pointer(&result_view->icon_loads, g_hash_table_unref);
    g_clear_pointer(&result_view->grid_icon_cache, g_hash_table_unref);
    g_clear_pointer(&result_view->thumbnail_loader, fsearch_thumbnail_loader_free);
    if (result_view->grid_view) {
        g_object_remove_weak_pointer(G_OBJECT(result_view->grid_view), (gpointer *)&result_view->grid_view);
        result_view->grid_view = NULL;
    }
    g_clear_object(&result_view->db);
    g_clear_pointer(&result_view, free);
}

// region Thumbnail view

static void
on_thumbnails_ready(gpointer user_data) {
    FsearchResultView *result_view = user_data;
    if (result_view->grid_view && gtk_widget_get_mapped(result_view->grid_view)) {
        gtk_widget_queue_draw(result_view->grid_view);
    }
}

void
fsearch_result_view_set_grid_view(FsearchResultView *result_view, GtkWidget *grid_view) {
    g_return_if_fail(result_view);
    g_return_if_fail(FSEARCH_IS_GRID_VIEW(grid_view));
    result_view->grid_view = grid_view;
    g_object_add_weak_pointer(G_OBJECT(grid_view), (gpointer *)&result_view->grid_view);
    if (!result_view->thumbnail_loader) {
        g_autofree char *cache_dir = fsearch_thumbnail_cache_get_dir();
        g_autofree char *shared_cache_dir = fsearch_thumbnail_cache_get_shared_dir();
        result_view->thumbnail_loader = fsearch_thumbnail_loader_new(cache_dir,
                                                                     shared_cache_dir,
                                                                     on_thumbnails_ready,
                                                                     result_view);
    }
}

void
fsearch_result_view_reset_thumbnails(FsearchResultView *result_view) {
    g_return_if_fail(result_view);
    if (result_view->thumbnail_loader) {
        fsearch_thumbnail_loader_clear(result_view->thumbnail_loader);
    }
    if (result_view->grid_view) {
        gtk_widget_queue_draw(result_view->grid_view);
    }
}

static cairo_surface_t *
get_grid_icon_surface(FsearchResultView *result_view, GIcon *icon, int size, int scale) {
    g_autofree char *icon_name = g_icon_to_string(icon);
    g_autofree char *key = g_strdup_printf("%s@%d@%d", icon_name ? icon_name : "", size, scale);
    cairo_surface_t *surface = g_hash_table_lookup(result_view->grid_icon_cache, key);
    if (surface) {
        return surface;
    }
    g_autoptr(GtkIconInfo) icon_info = gtk_icon_theme_lookup_by_gicon_for_scale(gtk_icon_theme_get_default(),
                                                                               icon,
                                                                               size,
                                                                               scale,
                                                                               GTK_ICON_LOOKUP_FORCE_SIZE);
    if (!icon_info) {
        icon_info = gtk_icon_theme_lookup_icon_for_scale(gtk_icon_theme_get_default(),
                                                         "text-x-generic",
                                                         size,
                                                         scale,
                                                         GTK_ICON_LOOKUP_FORCE_SIZE);
    }
    if (!icon_info) {
        return NULL;
    }
    surface = gtk_icon_info_load_surface(icon_info, NULL, NULL);
    if (surface) {
        g_hash_table_insert(result_view->grid_icon_cache, g_steal_pointer(&key), surface);
    }
    return surface;
}

static void
get_selection_colors(GtkStyleContext *context, GdkRGBA *background, GdkRGBA *foreground) {
    if (!gtk_style_context_lookup_color(context, "theme_selected_bg_color", background)) {
        gdk_rgba_parse(background, "#3584e4");
    }
    if (!gtk_style_context_lookup_color(context, "theme_selected_fg_color", foreground)) {
        gdk_rgba_parse(foreground, "#ffffff");
    }
}

static void
add_rounded_rectangle(cairo_t *cr, double x, double y, double width, double height, double radius) {
    radius = MIN(radius, MIN(width, height) / 2);
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + width - radius, y + radius, radius, -G_PI / 2, 0);
    cairo_arc(cr, x + width - radius, y + height - radius, radius, 0, G_PI / 2);
    cairo_arc(cr, x + radius, y + height - radius, radius, G_PI / 2, G_PI);
    cairo_arc(cr, x + radius, y + radius, radius, G_PI, 3 * G_PI / 2);
    cairo_close_path(cr);
}

static bool
is_folder(FsearchDatabaseEntryInfo *info) {
    return fsearch_database_entry_info_get_entry_type(info) == DATABASE_ENTRY_TYPE_FOLDER;
}

static int
get_thumbnail_pixels(GtkWidget *widget) {
    return fsearch_grid_view_get_thumbnail_size(FSEARCH_GRID_VIEW(widget)) * gtk_widget_get_scale_factor(widget);
}

void
fsearch_result_view_draw_grid_item(FsearchResultView *result_view,
                                   cairo_t *cr,
                                   GtkWidget *widget,
                                   PangoLayout *layout,
                                   GtkStyleContext *context,
                                   const GdkRectangle *thumbnail_rect,
                                   const GdkRectangle *label_rect,
                                   uint32_t idx,
                                   gboolean hovered) {
    FsearchDatabaseEntryInfo *info = NULL;
    if (!try_get_entry_info(result_view, idx, &info) || !info) {
        // still loading
        return;
    }
    const bool selected = fsearch_database_entry_info_get_selected(info);
    const bool folder = is_folder(info);
    GString *name = fsearch_database_entry_info_get_name(info);
    GString *path_full = fsearch_database_entry_info_get_path_full(info);
    const int scale = gtk_widget_get_scale_factor(widget);

    GdkRGBA selected_bg;
    GdkRGBA selected_fg;
    get_selection_colors(context, &selected_bg, &selected_fg);
    GdkRGBA fg;
    gtk_style_context_get_color(context, gtk_style_context_get_state(context), &fg);

    // Background of the picture: tinted when selected, a hint when the pointer is over it
    if (selected || hovered) {
        GdkRGBA tint = selected ? selected_bg : fg;
        tint.alpha = selected ? 0.3 : 0.07;
        add_rounded_rectangle(cr,
                              thumbnail_rect->x - 4,
                              thumbnail_rect->y - 4,
                              thumbnail_rect->width + 8,
                              thumbnail_rect->height + 8,
                              6);
        gdk_cairo_set_source_rgba(cr, &tint);
        cairo_fill(cr);
    }

    cairo_surface_t *thumbnail = NULL;
    if (!folder && result_view->thumbnail_loader && path_full) {
        fsearch_thumbnail_loader_lookup(result_view->thumbnail_loader,
                                        path_full->str,
                                        fsearch_database_entry_info_get_mtime(info),
                                        get_thumbnail_pixels(widget),
                                        &thumbnail);
    }
    if (thumbnail) {
        const double width = (double)cairo_image_surface_get_width(thumbnail) / scale;
        const double height = (double)cairo_image_surface_get_height(thumbnail) / scale;
        const double x = round(thumbnail_rect->x + (thumbnail_rect->width - width) / 2);
        const double y = round(thumbnail_rect->y + (thumbnail_rect->height - height) / 2);
        cairo_save(cr);
        cairo_translate(cr, x, y);
        cairo_scale(cr, 1.0 / scale, 1.0 / scale);
        cairo_set_source_surface(cr, thumbnail, 0, 0);
        cairo_paint(cr);
        cairo_restore(cr);
        // a thin frame, so white pictures don't melt into the background
        GdkRGBA frame = fg;
        frame.alpha = 0.15;
        gdk_cairo_set_source_rgba(cr, &frame);
        cairo_set_line_width(cr, 1);
        cairo_rectangle(cr, x + 0.5, y + 0.5, width - 1, height - 1);
        cairo_stroke(cr);
    }
    else {
        // The icon of the file type, until the thumbnail is ready (or for files without one)
        g_autoptr(GIcon) icon = get_placeholder_icon(name->str, folder);
        const int icon_size = CLAMP((int)(thumbnail_rect->width * (folder ? 0.75 : 0.55)), 16, 256);
        cairo_surface_t *icon_surface = get_grid_icon_surface(result_view, icon, icon_size, scale);
        if (icon_surface) {
            gtk_render_icon_surface(context,
                                    cr,
                                    icon_surface,
                                    thumbnail_rect->x + (thumbnail_rect->width - icon_size) / 2,
                                    thumbnail_rect->y + (thumbnail_rect->height - icon_size) / 2);
        }
    }

    // The name, on two lines at most
    FsearchConfig *config = fsearch_application_get_config(FSEARCH_APPLICATION_DEFAULT);
    pango_layout_set_attributes(layout, NULL);
    pango_layout_set_text(layout, name->str, (int)name->len);
    if (config->highlight_search_terms) {
        set_pango_layout_attributes(layout, info, DATABASE_INDEX_PROPERTY_NAME);
    }
    // File names are broken anywhere, without the hyphens Pango would add for words
    PangoAttrList *highlights = pango_layout_get_attributes(layout);
    g_autoptr(PangoAttrList) attrs = highlights ? pango_attr_list_copy(highlights) : pango_attr_list_new();
    pango_attr_list_insert(attrs, pango_attr_insert_hyphens_new(FALSE));
    pango_layout_set_attributes(layout, attrs);
    pango_layout_set_width(layout, label_rect->width * PANGO_SCALE);
    pango_layout_set_height(layout, -2);
    pango_layout_set_wrap(layout, PANGO_WRAP_WORD_CHAR);
    pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
    pango_layout_set_alignment(layout, PANGO_ALIGN_CENTER);

    gtk_style_context_save(context);
    if (selected) {
        PangoRectangle logical;
        pango_layout_get_pixel_extents(layout, NULL, &logical);
        add_rounded_rectangle(cr,
                              label_rect->x + logical.x - 4,
                              label_rect->y + logical.y - 1,
                              logical.width + 8,
                              logical.height + 2,
                              4);
        gdk_cairo_set_source_rgba(cr, &selected_bg);
        cairo_fill(cr);
        gtk_style_context_set_state(context, gtk_style_context_get_state(context) | GTK_STATE_FLAG_SELECTED);
    }
    gtk_render_layout(context, cr, label_rect->x, label_rect->y, layout);
    gtk_style_context_restore(context);
}

void
fsearch_result_view_grid_visible_range(FsearchResultView *result_view,
                                       uint32_t first_idx,
                                       uint32_t last_idx,
                                       uint32_t num_columns) {
    g_return_if_fail(result_view);
    if (!result_view->thumbnail_loader || !result_view->grid_view) {
        return;
    }
    const uint32_t num_items = fsearch_grid_view_get_num_items(FSEARCH_GRID_VIEW(result_view->grid_view));
    if (num_items == 0) {
        return;
    }
    const int pixels = get_thumbnail_pixels(result_view->grid_view);
    // The items in view first, then two rows further down, so scrolling on finds them ready
    const uint32_t prefetch_last = MIN(num_items - 1, last_idx + 2 * num_columns);
    for (uint32_t idx = first_idx; idx <= prefetch_last; ++idx) {
        FsearchDatabaseEntryInfo *info = NULL;
        if (!try_get_entry_info(result_view, idx, &info) || !info || is_folder(info)) {
            continue;
        }
        GString *path_full = fsearch_database_entry_info_get_path_full(info);
        const int64_t mtime = fsearch_database_entry_info_get_mtime(info);
        if (path_full
            && fsearch_thumbnail_loader_lookup(result_view->thumbnail_loader, path_full->str, mtime, pixels, NULL)
                   == FSEARCH_THUMBNAIL_STATE_NOT_READY) {
            fsearch_thumbnail_loader_request(result_view->thumbnail_loader, path_full->str, mtime, pixels);
        }
    }
    fsearch_thumbnail_loader_commit(result_view->thumbnail_loader);
}

char *
fsearch_result_view_grid_query_tooltip(FsearchResultView *result_view, uint32_t idx) {
    g_return_val_if_fail(result_view, NULL);
    FsearchDatabaseEntryInfo *info = NULL;
    if (!try_get_entry_info(result_view, idx, &info) || !info) {
        return NULL;
    }
    FsearchConfig *config = fsearch_application_get_config(FSEARCH_APPLICATION_DEFAULT);
    GString *name = fsearch_database_entry_info_get_name(info);
    GString *path = fsearch_database_entry_info_get_path(info);
    const time_t mtime = fsearch_database_entry_info_get_mtime(info);
    char date[100] = "";
    strftime(date, sizeof(date), "%Y-%m-%d %H:%M", localtime(&mtime));
    if (is_folder(info)) {
        return g_strdup_printf("%s\n%s\n%s", name->str, path->str, date);
    }
    g_autofree char *size = fsearch_file_utils_get_size_formatted(fsearch_database_entry_info_get_size(info),
                                                                  config->show_base_2_units);
    return g_strdup_printf("%s\n%s\n%s · %s", name->str, path->str, size, date);
}

cairo_surface_t *
fsearch_result_view_get_thumbnail(FsearchResultView *result_view, uint32_t idx) {
    g_return_val_if_fail(result_view, NULL);
    if (!result_view->thumbnail_loader || !result_view->grid_view) {
        return NULL;
    }
    FsearchDatabaseEntryInfo *info = NULL;
    if (!try_get_entry_info(result_view, idx, &info) || !info || is_folder(info)) {
        return NULL;
    }
    GString *path_full = fsearch_database_entry_info_get_path_full(info);
    cairo_surface_t *surface = NULL;
    if (path_full) {
        fsearch_thumbnail_loader_lookup(result_view->thumbnail_loader,
                                        path_full->str,
                                        fsearch_database_entry_info_get_mtime(info),
                                        get_thumbnail_pixels(result_view->grid_view),
                                        &surface);
    }
    return surface;
}

// endregion
