#pragma once

#include "fsearch_database.h"
#include "fsearch_list_view.h"
#include "fsearch_thumbnail_loader.h"

typedef struct {
    FsearchDatabase *db;
    FsearchListView *list_view;

    GHashTable *item_info_cache;
    GHashTable *pixbuf_cache;

    GHashTable *icon_cache;
    GHashTable *icon_loads;

    // remember the row height and scale factor from the last draw call
    // when it changes we need to reset the icon cache
    int32_t row_height;
    int32_t scale_factor;
    gulong icon_theme_change_handler_id;

    guint view_id;
    FsearchDatabaseIndexProperty sort_order;
    FsearchSortDirection sort_direction;

    // The thumbnail view of the results
    GtkWidget *grid_view;
    FsearchThumbnailLoader *thumbnail_loader;
    GHashTable *grid_icon_cache; // icon, size and scale → cairo_surface_t
} FsearchResultView;

FsearchResultView *
fsearch_result_view_new(guint view_id);

void
fsearch_result_view_free(FsearchResultView *result_view);

void
fsearch_result_view_row_cache_reset(FsearchResultView *result_view);

FsearchDatabaseEntryInfo *
fsearch_result_view_get_entry_info(FsearchResultView *view, uint32_t row);

char *
fsearch_result_view_query_tooltip(FsearchResultView *view,
                                  uint32_t row,
                                  FsearchListViewColumn *col,
                                  PangoLayout *layout,
                                  uint32_t row_height);

void
fsearch_result_view_draw_row(FsearchResultView *view,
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
                             gboolean right_to_left_text);

// Shows the results as thumbnails in `grid_view` (an FsearchGridView) too
void
fsearch_result_view_set_grid_view(FsearchResultView *result_view, GtkWidget *grid_view);

void
fsearch_result_view_draw_grid_item(FsearchResultView *result_view,
                                   cairo_t *cr,
                                   GtkWidget *widget,
                                   PangoLayout *layout,
                                   GtkStyleContext *context,
                                   const GdkRectangle *thumbnail_rect,
                                   const GdkRectangle *label_rect,
                                   uint32_t idx,
                                   gboolean hovered);

// Asks for the thumbnails of the items in view (and a few rows below them)
void
fsearch_result_view_grid_visible_range(FsearchResultView *result_view,
                                       uint32_t first_idx,
                                       uint32_t last_idx,
                                       uint32_t num_columns);

char *
fsearch_result_view_grid_query_tooltip(FsearchResultView *result_view, uint32_t idx);

// The thumbnail of a result as it's drawn right now, or NULL
cairo_surface_t *
fsearch_result_view_get_thumbnail(FsearchResultView *result_view, uint32_t idx);

// Forgets the thumbnails in memory, e.g. after the thumbnail cache was cleared
void
fsearch_result_view_reset_thumbnails(FsearchResultView *result_view);
