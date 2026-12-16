#pragma once

#include "fsearch_list_view.h"

#include <gtk/gtk.h>
#include <stdint.h>

// The results as a grid of thumbnails. Uses the same selection handlers as FsearchListView.
//
// Signals:
//   "item-activated" (int idx): an item was double clicked (or single clicked, see set_single_click_activate)
//   "item-popup" (): the context menu was asked for
//   "zoom" (int steps): Ctrl + mouse wheel, positive for bigger thumbnails
G_BEGIN_DECLS

#define FSEARCH_TYPE_GRID_VIEW (fsearch_grid_view_get_type())
G_DECLARE_FINAL_TYPE(FsearchGridView, fsearch_grid_view, FSEARCH, GRID_VIEW, GtkWidget)

G_END_DECLS

// Draws item `idx`: its picture into `thumbnail_rect` (a square) and its name into `label_rect`
typedef void (*FsearchGridViewDrawItemFunc)(cairo_t *cr,
                                            GtkWidget *widget,
                                            PangoLayout *layout,
                                            GtkStyleContext *context,
                                            const GdkRectangle *thumbnail_rect,
                                            const GdkRectangle *label_rect,
                                            uint32_t idx,
                                            gboolean hovered,
                                            gpointer user_data);

// Called after each draw with the items in view, plus the number of columns (to look ahead a few rows)
typedef void (*FsearchGridViewVisibleRangeFunc)(uint32_t first_idx,
                                                uint32_t last_idx,
                                                uint32_t num_columns,
                                                gpointer user_data);

typedef char *(*FsearchGridViewQueryTooltipFunc)(uint32_t idx, gpointer user_data);

FsearchGridView *
fsearch_grid_view_new(GtkAdjustment *hadjustment, GtkAdjustment *vadjustment);

void
fsearch_grid_view_set_draw_item_func(FsearchGridView *view, FsearchGridViewDrawItemFunc func, gpointer user_data);

void
fsearch_grid_view_set_visible_range_func(FsearchGridView *view, FsearchGridViewVisibleRangeFunc func, gpointer user_data);

void
fsearch_grid_view_set_query_tooltip_func(FsearchGridView *view, FsearchGridViewQueryTooltipFunc func, gpointer user_data);

void
fsearch_grid_view_set_selection_handlers(FsearchGridView *view,
                                         FsearchListViewIsSelectedFunc is_selected_func,
                                         FsearchListViewSelectFunc select_func,
                                         FsearchListViewSelectToggleFunc select_toggle_func,
                                         FsearchListViewSelectRangeFunc select_range_func,
                                         FsearchListViewUnselectAllFunc unselect_func,
                                         gpointer user_data);

// Lets the selected items be dragged to other applications; text targets are added automatically, with the info
// value FSEARCH_LIST_VIEW_DRAG_TARGET_TEXT. Connect to "drag-begin" and "drag-data-get" to provide the data.
void
fsearch_grid_view_enable_item_drag(FsearchGridView *view,
                                   const GtkTargetEntry *targets,
                                   guint num_targets,
                                   GdkDragAction actions);

// `reset`: a new search, so start at the top without a cursor
void
fsearch_grid_view_set_num_items(FsearchGridView *view, uint32_t num_items, gboolean reset);

uint32_t
fsearch_grid_view_get_num_items(FsearchGridView *view);

// Width and height of the thumbnails, in pixels
void
fsearch_grid_view_set_thumbnail_size(FsearchGridView *view, int size);

int
fsearch_grid_view_get_thumbnail_size(FsearchGridView *view);

int
fsearch_grid_view_get_cursor(FsearchGridView *view);

// Moves the cursor (without changing the selection) and scrolls it into view
void
fsearch_grid_view_set_cursor(FsearchGridView *view, int idx);

void
fsearch_grid_view_set_single_click_activate(FsearchGridView *view, gboolean value);

void
fsearch_grid_view_redraw_item(FsearchGridView *view, uint32_t idx);
