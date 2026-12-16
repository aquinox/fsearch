#define G_LOG_DOMAIN "fsearch-grid-view"

#include "fsearch_grid_view.h"

#include <math.h>
#include <stdbool.h>

// Space around the whole grid
#define GRID_MARGIN 8
// Space around each thumbnail
#define ITEM_PADDING 8
#define LABEL_GAP 4
#define LABEL_LINES 2
#define UNSET_IDX (-1)
// While selecting with a rubber band, the view scrolls when the pointer gets this close to an edge
#define AUTOSCROLL_EDGE 24

struct _FsearchGridView {
    GtkWidget parent_instance;

    GtkAdjustment *hadjustment;
    GtkAdjustment *vadjustment;
    guint hscroll_policy : 1;
    guint vscroll_policy : 1;

    uint32_t num_items;
    int thumbnail_size;

    // Layout, updated when the size changes
    int num_columns;
    int cell_width;
    int cell_height;
    int line_height;

    int cursor_idx;
    int scroll_pending_idx; // to scroll into view once the view has its size
    int anchor_idx; // where a range selected with Shift starts
    int hovered_idx;
    bool highlight_cursor; // moved with the keyboard: show where the cursor is

    // A press on an item that might become a drag and drop
    bool drag_pending;
    int drag_pending_idx;
    double drag_start_x;
    double drag_start_y;
    // A press on a selected item: if it doesn't become a drag, only this item stays selected
    int pending_select_idx;

    // Rubber band selection, in canvas coordinates (scrolling included)
    bool rubberband_active;
    bool rubberband_modify;
    double rubberband_start_x;
    double rubberband_start_y;
    double rubberband_end_x;
    double rubberband_end_y;
    double pointer_y; // in view coordinates
    int rubberband_rows[2];
    int rubberband_cols[2];
    guint autoscroll_id;
    double autoscroll_delta;

    double zoom_scroll;

    GtkGesture *press_gesture;
    GtkGesture *drag_gesture;
    GtkEventController *motion_controller;

    GtkTargetList *drag_targets;
    GdkDragAction drag_actions;
    gboolean single_click_activate;

    FsearchGridViewDrawItemFunc draw_item_func;
    gpointer draw_item_data;
    FsearchGridViewVisibleRangeFunc visible_range_func;
    gpointer visible_range_data;
    FsearchGridViewQueryTooltipFunc tooltip_func;
    gpointer tooltip_data;

    FsearchListViewIsSelectedFunc is_selected_func;
    FsearchListViewSelectFunc select_func;
    FsearchListViewSelectToggleFunc select_toggle_func;
    FsearchListViewSelectRangeFunc select_range_func;
    FsearchListViewUnselectAllFunc unselect_func;
    gpointer selection_data;
};

enum {
    PROP_0,
    PROP_HADJUSTMENT,
    PROP_VADJUSTMENT,
    PROP_HSCROLL_POLICY,
    PROP_VSCROLL_POLICY,
};

enum {
    SIGNAL_ITEM_ACTIVATED,
    SIGNAL_ITEM_POPUP,
    SIGNAL_ZOOM,
    NUM_SIGNALS,
};

static guint signals[NUM_SIGNALS];

static void
fsearch_grid_view_scrollable_init(GtkScrollableInterface *iface) {
}

G_DEFINE_TYPE_WITH_CODE(FsearchGridView,
                        fsearch_grid_view,
                        GTK_TYPE_WIDGET,
                        G_IMPLEMENT_INTERFACE(GTK_TYPE_SCROLLABLE, fsearch_grid_view_scrollable_init))

// region Geometry

static int
get_scroll_y(FsearchGridView *view) {
    return view->vadjustment ? (int)gtk_adjustment_get_value(view->vadjustment) : 0;
}

static int
get_num_rows(FsearchGridView *view) {
    return ((int)view->num_items + view->num_columns - 1) / view->num_columns;
}

static int
get_canvas_height(FsearchGridView *view) {
    return get_num_rows(view) * view->cell_height + 2 * GRID_MARGIN;
}

static int
get_visible_rows(FsearchGridView *view) {
    return MAX(1, gtk_widget_get_allocated_height(GTK_WIDGET(view)) / MAX(1, view->cell_height));
}

static void
get_cell_rect(FsearchGridView *view, int idx, GdkRectangle *rect) {
    const int row = idx / view->num_columns;
    const int col = idx % view->num_columns;
    rect->x = GRID_MARGIN + col * view->cell_width;
    rect->y = GRID_MARGIN + row * view->cell_height - get_scroll_y(view);
    rect->width = view->cell_width;
    rect->height = view->cell_height;
}

static void
get_item_rects(FsearchGridView *view, int idx, GdkRectangle *thumbnail, GdkRectangle *label) {
    GdkRectangle cell;
    get_cell_rect(view, idx, &cell);
    const int size = view->thumbnail_size;
    thumbnail->x = cell.x + (cell.width - size) / 2;
    thumbnail->y = cell.y + ITEM_PADDING;
    thumbnail->width = size;
    thumbnail->height = size;
    label->x = thumbnail->x - ITEM_PADDING + 2;
    label->y = thumbnail->y + size + LABEL_GAP;
    label->width = size + 2 * ITEM_PADDING - 4;
    label->height = LABEL_LINES * view->line_height;
}

// The area a click selects the item in (picture and name)
static void
get_item_hit_rect(FsearchGridView *view, int idx, GdkRectangle *rect) {
    GdkRectangle thumbnail;
    GdkRectangle label;
    get_item_rects(view, idx, &thumbnail, &label);
    rect->x = thumbnail.x - ITEM_PADDING / 2;
    rect->y = thumbnail.y - ITEM_PADDING / 2;
    rect->width = thumbnail.width + ITEM_PADDING;
    rect->height = label.y + label.height - rect->y + ITEM_PADDING / 2;
}

static int
get_idx_at(FsearchGridView *view, double x, double y) {
    if (view->num_items == 0) {
        return UNSET_IDX;
    }
    const double canvas_x = x - GRID_MARGIN;
    const double canvas_y = y + get_scroll_y(view) - GRID_MARGIN;
    if (canvas_x < 0 || canvas_y < 0) {
        return UNSET_IDX;
    }
    const int col = (int)(canvas_x / view->cell_width);
    const int row = (int)(canvas_y / view->cell_height);
    if (col >= view->num_columns) {
        return UNSET_IDX;
    }
    const int64_t idx = (int64_t)row * view->num_columns + col;
    if (idx >= view->num_items) {
        return UNSET_IDX;
    }
    GdkRectangle hit;
    get_item_hit_rect(view, (int)idx, &hit);
    if (x < hit.x || x >= hit.x + hit.width || y < hit.y || y >= hit.y + hit.height) {
        return UNSET_IDX;
    }
    return (int)idx;
}

static void
update_line_height(FsearchGridView *view) {
    g_autoptr(PangoLayout) layout = gtk_widget_create_pango_layout(GTK_WIDGET(view), "Ag");
    int height = 0;
    pango_layout_get_pixel_size(layout, NULL, &height);
    view->line_height = MAX(height, 8);
}

static void
configure_adjustments(FsearchGridView *view) {
    const int width = gtk_widget_get_allocated_width(GTK_WIDGET(view));
    const int height = gtk_widget_get_allocated_height(GTK_WIDGET(view));
    if (view->vadjustment) {
        const double upper = MAX(get_canvas_height(view), height);
        const double value = CLAMP(gtk_adjustment_get_value(view->vadjustment), 0, upper - height);
        gtk_adjustment_configure(view->vadjustment,
                                 value,
                                 0,
                                 upper,
                                 MAX(1, view->cell_height / 3),
                                 MAX(1, height * 0.9),
                                 height);
    }
    if (view->hadjustment) {
        gtk_adjustment_configure(view->hadjustment, 0, 0, width, width * 0.1, width * 0.9, width);
    }
}

static void
update_layout(FsearchGridView *view) {
    const int width = gtk_widget_get_allocated_width(GTK_WIDGET(view));
    const int item_width = view->thumbnail_size + 2 * ITEM_PADDING;
    const int available = MAX(item_width, width - 2 * GRID_MARGIN);
    view->num_columns = MAX(1, available / item_width);
    view->cell_width = available / view->num_columns;
    view->cell_height = ITEM_PADDING + view->thumbnail_size + LABEL_GAP + LABEL_LINES * view->line_height
                      + ITEM_PADDING;
    configure_adjustments(view);
}

static void
scroll_idx_into_view(FsearchGridView *view, int idx) {
    if (idx < 0 || idx >= (int)view->num_items || !view->vadjustment) {
        return;
    }
    const int height = gtk_widget_get_allocated_height(GTK_WIDGET(view));
    if (height <= 1) {
        // not shown yet (e.g. right after switching from the list): wait for the real size
        view->scroll_pending_idx = idx;
        return;
    }
    const int row = idx / view->num_columns;
    const int top = GRID_MARGIN + row * view->cell_height;
    const int bottom = top + view->cell_height;
    const double value = gtk_adjustment_get_value(view->vadjustment);
    if (top < value + GRID_MARGIN) {
        gtk_adjustment_set_value(view->vadjustment, MAX(0, top - GRID_MARGIN));
    }
    else if (bottom > value + height - GRID_MARGIN) {
        gtk_adjustment_set_value(view->vadjustment, bottom - height + GRID_MARGIN);
    }
}

// endregion

// region Selection

static bool
has_selection_handlers(FsearchGridView *view) {
    return view->is_selected_func && view->select_func && view->select_toggle_func && view->select_range_func
        && view->unselect_func;
}

static bool
is_selected(FsearchGridView *view, int idx) {
    return idx >= 0 && has_selection_handlers(view) && view->is_selected_func(idx, view->selection_data);
}

static void
selection_clear(FsearchGridView *view) {
    if (has_selection_handlers(view)) {
        view->unselect_func(view->selection_data);
    }
}

static void
selection_select(FsearchGridView *view, int idx) {
    if (has_selection_handlers(view)) {
        view->select_func(idx, view->selection_data);
    }
}

static void
selection_toggle(FsearchGridView *view, int idx) {
    if (has_selection_handlers(view)) {
        view->select_toggle_func(idx, view->selection_data);
    }
}

static void
selection_range(FsearchGridView *view, int start, int end) {
    if (!has_selection_handlers(view) || view->num_items == 0) {
        return;
    }
    const int last = (int)view->num_items - 1;
    start = CLAMP(start, 0, last);
    end = CLAMP(end, 0, last);
    view->select_range_func(MIN(start, end), MAX(start, end), view->selection_data);
}

static void
get_selection_modifiers(FsearchGridView *view, GdkModifierType state, gboolean *modify, gboolean *extend) {
    GdkModifierType mask = gtk_widget_get_modifier_mask(GTK_WIDGET(view), GDK_MODIFIER_INTENT_MODIFY_SELECTION);
    *modify = (state & mask) == mask;
    mask = gtk_widget_get_modifier_mask(GTK_WIDGET(view), GDK_MODIFIER_INTENT_EXTEND_SELECTION);
    *extend = (state & mask) == mask;
}

static void
get_current_selection_modifiers(FsearchGridView *view, gboolean *modify, gboolean *extend) {
    GdkModifierType state = 0;
    *modify = FALSE;
    *extend = FALSE;
    if (gtk_get_current_event_state(&state)) {
        get_selection_modifiers(view, state, modify, extend);
    }
}

static bool
item_drag_possible(FsearchGridView *view) {
    return view->drag_targets && !view->single_click_activate;
}

// endregion

// region Rubber band

static void
rubberband_get_canvas_rect(FsearchGridView *view, double *x1, double *y1, double *x2, double *y2) {
    *x1 = MIN(view->rubberband_start_x, view->rubberband_end_x);
    *x2 = MAX(view->rubberband_start_x, view->rubberband_end_x);
    *y1 = MIN(view->rubberband_start_y, view->rubberband_end_y);
    *y2 = MAX(view->rubberband_start_y, view->rubberband_end_y);
}

static void
update_rubberband_selection(FsearchGridView *view) {
    double x1, y1, x2, y2;
    rubberband_get_canvas_rect(view, &x1, &y1, &x2, &y2);

    // The rows and columns whose items (picture and name) the rectangle touches
    const int num_rows = get_num_rows(view);
    int row_first = (int)floor((y1 - GRID_MARGIN) / view->cell_height);
    int row_last = (int)floor((y2 - GRID_MARGIN) / view->cell_height);
    const double item_top = ITEM_PADDING / 2.0;
    const double item_bottom = view->cell_height - ITEM_PADDING / 2.0;
    if (y1 - GRID_MARGIN - row_first * view->cell_height > item_bottom) {
        row_first++;
    }
    if (y2 - GRID_MARGIN - row_last * view->cell_height < item_top) {
        row_last--;
    }
    row_first = MAX(row_first, 0);
    row_last = MIN(row_last, num_rows - 1);

    int col_first = (int)floor((x1 - GRID_MARGIN) / view->cell_width);
    int col_last = (int)floor((x2 - GRID_MARGIN) / view->cell_width);
    const double item_left = (view->cell_width - view->thumbnail_size - ITEM_PADDING) / 2.0;
    const double item_right = item_left + view->thumbnail_size + ITEM_PADDING;
    if (x1 - GRID_MARGIN - col_first * view->cell_width > item_right) {
        col_first++;
    }
    if (x2 - GRID_MARGIN - col_last * view->cell_width < item_left) {
        col_last--;
    }
    col_first = MAX(col_first, 0);
    col_last = MIN(col_last, view->num_columns - 1);

    if (row_first == view->rubberband_rows[0] && row_last == view->rubberband_rows[1]
        && col_first == view->rubberband_cols[0] && col_last == view->rubberband_cols[1]) {
        return;
    }
    view->rubberband_rows[0] = row_first;
    view->rubberband_rows[1] = row_last;
    view->rubberband_cols[0] = col_first;
    view->rubberband_cols[1] = col_last;

    if (!view->rubberband_modify) {
        selection_clear(view);
    }
    for (int row = row_first; row <= row_last && col_first <= col_last; ++row) {
        const int start = row * view->num_columns + col_first;
        const int end = MIN(row * view->num_columns + col_last, (int)view->num_items - 1);
        if (start <= end) {
            selection_range(view, start, end);
        }
    }
}

static void
stop_autoscroll(FsearchGridView *view) {
    g_clear_handle_id(&view->autoscroll_id, g_source_remove);
    view->autoscroll_delta = 0;
}

static gboolean
on_autoscroll(gpointer user_data) {
    FsearchGridView *view = user_data;
    if (!view->rubberband_active || view->autoscroll_delta == 0) {
        view->autoscroll_id = 0;
        return G_SOURCE_REMOVE;
    }
    const double old_value = gtk_adjustment_get_value(view->vadjustment);
    gtk_adjustment_set_value(view->vadjustment, old_value + view->autoscroll_delta);
    view->rubberband_end_y = view->pointer_y + gtk_adjustment_get_value(view->vadjustment);
    update_rubberband_selection(view);
    gtk_widget_queue_draw(GTK_WIDGET(view));
    return G_SOURCE_CONTINUE;
}

static void
update_autoscroll(FsearchGridView *view) {
    const int height = gtk_widget_get_allocated_height(GTK_WIDGET(view));
    if (view->pointer_y < AUTOSCROLL_EDGE) {
        view->autoscroll_delta = -MIN(40, (AUTOSCROLL_EDGE - view->pointer_y) / 2 + 2);
    }
    else if (view->pointer_y > height - AUTOSCROLL_EDGE) {
        view->autoscroll_delta = MIN(40, (view->pointer_y - height + AUTOSCROLL_EDGE) / 2 + 2);
    }
    else {
        view->autoscroll_delta = 0;
    }
    if (view->autoscroll_delta != 0 && !view->autoscroll_id) {
        view->autoscroll_id = g_timeout_add(30, on_autoscroll, view);
    }
}

static void
start_rubberband(FsearchGridView *view, GtkGesture *gesture, double x, double y) {
    view->rubberband_active = true;
    view->highlight_cursor = false;
    view->rubberband_start_x = view->rubberband_end_x = x;
    view->rubberband_start_y = view->rubberband_end_y = y + get_scroll_y(view);
    view->pointer_y = y;
    view->rubberband_rows[0] = view->rubberband_rows[1] = G_MININT;
    view->rubberband_cols[0] = view->rubberband_cols[1] = G_MININT;
    gboolean extend = FALSE;
    gboolean modify = FALSE;
    get_current_selection_modifiers(view, &modify, &extend);
    view->rubberband_modify = modify || extend;
    gtk_gesture_set_state(gesture, GTK_EVENT_SEQUENCE_CLAIMED);
}

// endregion

// region Input

static void
on_press(GtkGestureMultiPress *gesture, int n_press, double x, double y, FsearchGridView *view) {
    const guint button = gtk_gesture_single_get_current_button(GTK_GESTURE_SINGLE(gesture));
    if (button > 3) {
        gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_DENIED);
        return;
    }
    if (gtk_widget_get_can_focus(GTK_WIDGET(view)) && !gtk_widget_has_focus(GTK_WIDGET(view))) {
        gtk_widget_grab_focus(GTK_WIDGET(view));
    }
    if (view->rubberband_active) {
        return;
    }
    gboolean modify = FALSE;
    gboolean extend = FALSE;
    get_current_selection_modifiers(view, &modify, &extend);

    const int idx = get_idx_at(view, x, y);
    view->highlight_cursor = false;
    if (idx == UNSET_IDX) {
        // a click next to the items deselects, like in the list
        if (!modify && !extend && button != GDK_BUTTON_MIDDLE) {
            selection_clear(view);
            gtk_widget_queue_draw(GTK_WIDGET(view));
        }
        return;
    }

    if (button == GDK_BUTTON_PRIMARY) {
        if (n_press == 1) {
            if (extend) {
                if (view->anchor_idx == UNSET_IDX) {
                    view->anchor_idx = view->cursor_idx != UNSET_IDX ? view->cursor_idx : idx;
                }
                selection_clear(view);
                selection_range(view, view->anchor_idx, idx);
            }
            else if (modify) {
                view->anchor_idx = idx;
                selection_toggle(view, idx);
            }
            else {
                view->anchor_idx = idx;
                if (item_drag_possible(view) && is_selected(view, idx)) {
                    // keep the selection for now, it might get dragged
                    view->pending_select_idx = idx;
                }
                else {
                    selection_clear(view);
                    selection_select(view, idx);
                }
                if (view->single_click_activate) {
                    g_signal_emit(view, signals[SIGNAL_ITEM_ACTIVATED], 0, idx);
                }
            }
            view->cursor_idx = idx;
            scroll_idx_into_view(view, idx);
        }
        else if (n_press == 2 && !view->single_click_activate) {
            view->pending_select_idx = UNSET_IDX;
            g_signal_emit(view, signals[SIGNAL_ITEM_ACTIVATED], 0, idx);
        }
    }
    else if (button == GDK_BUTTON_SECONDARY && n_press == 1) {
        view->cursor_idx = idx;
        if (!is_selected(view, idx)) {
            selection_clear(view);
            selection_select(view, idx);
        }
        gboolean handled = FALSE;
        g_signal_emit(view, signals[SIGNAL_ITEM_POPUP], 0, &handled);
    }
    gtk_widget_queue_draw(GTK_WIDGET(view));
}

static void
on_drag_begin(GtkGestureDrag *gesture, double x, double y, FsearchGridView *view) {
    if (view->single_click_activate) {
        return;
    }
    const int idx = get_idx_at(view, x, y);
    if (idx != UNSET_IDX) {
        if (item_drag_possible(view)) {
            view->drag_pending = true;
            view->drag_pending_idx = idx;
            view->drag_start_x = x;
            view->drag_start_y = y;
            gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
        }
        return;
    }
    start_rubberband(view, GTK_GESTURE(gesture), x, y);
}

static void
on_drag_update(GtkGestureDrag *gesture, double offset_x, double offset_y, FsearchGridView *view) {
    if (view->drag_pending) {
        if (!gtk_drag_check_threshold(GTK_WIDGET(view),
                                      (int)view->drag_start_x,
                                      (int)view->drag_start_y,
                                      (int)(view->drag_start_x + offset_x),
                                      (int)(view->drag_start_y + offset_y))) {
            return;
        }
        view->drag_pending = false;
        if (!is_selected(view, view->drag_pending_idx)) {
            return;
        }
        // drag the whole selection, so don't reduce it to the pressed item
        view->pending_select_idx = UNSET_IDX;
        GdkEventSequence *sequence = gtk_gesture_single_get_current_sequence(GTK_GESTURE_SINGLE(gesture));
        const GdkEvent *event = gtk_gesture_get_last_event(GTK_GESTURE(gesture), sequence);
        gtk_drag_begin_with_coordinates(GTK_WIDGET(view),
                                        view->drag_targets,
                                        view->drag_actions,
                                        GDK_BUTTON_PRIMARY,
                                        (GdkEvent *)event,
                                        (int)view->drag_start_x,
                                        (int)view->drag_start_y);
        gtk_event_controller_reset(GTK_EVENT_CONTROLLER(gesture));
        return;
    }
    if (!view->rubberband_active) {
        return;
    }
    double start_x = 0;
    double start_y = 0;
    gtk_gesture_drag_get_start_point(gesture, &start_x, &start_y);
    view->pointer_y = start_y + offset_y;
    view->rubberband_end_x = start_x + offset_x;
    view->rubberband_end_y = view->pointer_y + get_scroll_y(view);
    update_rubberband_selection(view);
    update_autoscroll(view);
    gtk_widget_queue_draw(GTK_WIDGET(view));
}

static void
on_drag_end(GtkGestureDrag *gesture, double offset_x, double offset_y, FsearchGridView *view) {
    view->drag_pending = false;
    if (view->pending_select_idx != UNSET_IDX) {
        // a click (no drag) on a selected item selects only that item, like any click
        const int idx = view->pending_select_idx;
        view->pending_select_idx = UNSET_IDX;
        if (idx < (int)view->num_items) {
            selection_clear(view);
            selection_select(view, idx);
        }
    }
    if (view->rubberband_active) {
        view->rubberband_active = false;
        stop_autoscroll(view);
    }
    gtk_widget_queue_draw(GTK_WIDGET(view));
}

static void
redraw_idx(FsearchGridView *view, int idx) {
    if (idx >= 0) {
        fsearch_grid_view_redraw_item(view, (uint32_t)idx);
    }
}

static void
set_hovered_idx(FsearchGridView *view, int idx) {
    if (idx == view->hovered_idx) {
        return;
    }
    redraw_idx(view, view->hovered_idx);
    view->hovered_idx = idx;
    redraw_idx(view, idx);
}

static void
on_motion(GtkEventControllerMotion *controller, double x, double y, FsearchGridView *view) {
    set_hovered_idx(view, get_idx_at(view, x, y));
}

static void
on_leave(GtkEventControllerMotion *controller, FsearchGridView *view) {
    set_hovered_idx(view, UNSET_IDX);
}

static gboolean
fsearch_grid_view_key_press_event(GtkWidget *widget, GdkEventKey *event) {
    FsearchGridView *view = FSEARCH_GRID_VIEW(widget);
    if (view->rubberband_active) {
        return GDK_EVENT_STOP;
    }
    gboolean modify = FALSE;
    gboolean extend = FALSE;
    get_selection_modifiers(view, event->state, &modify, &extend);

    const int last = (int)view->num_items - 1;
    const int cursor = view->cursor_idx;
    int target = UNSET_IDX;
    switch (event->keyval) {
    case GDK_KEY_Left:
    case GDK_KEY_KP_Left:
        target = cursor == UNSET_IDX ? 0 : cursor - 1;
        break;
    case GDK_KEY_Right:
    case GDK_KEY_KP_Right:
        target = cursor == UNSET_IDX ? 0 : cursor + 1;
        break;
    case GDK_KEY_Up:
    case GDK_KEY_KP_Up:
        target = cursor == UNSET_IDX ? 0 : cursor - view->num_columns;
        if (target < 0) {
            target = cursor;
        }
        break;
    case GDK_KEY_Down:
    case GDK_KEY_KP_Down:
        target = cursor == UNSET_IDX ? 0 : cursor + view->num_columns;
        if (target > last) {
            // to the last item, if it's in the next row
            target = last / view->num_columns > cursor / view->num_columns ? last : cursor;
        }
        break;
    case GDK_KEY_Page_Up:
    case GDK_KEY_KP_Page_Up:
        target = cursor == UNSET_IDX ? 0 : cursor - view->num_columns * get_visible_rows(view);
        if (target < 0) {
            target = cursor % view->num_columns;
        }
        break;
    case GDK_KEY_Page_Down:
    case GDK_KEY_KP_Page_Down:
        target = cursor == UNSET_IDX ? 0 : cursor + view->num_columns * get_visible_rows(view);
        if (target > last) {
            target = last;
        }
        break;
    case GDK_KEY_Home:
    case GDK_KEY_KP_Home:
        target = 0;
        break;
    case GDK_KEY_End:
    case GDK_KEY_KP_End:
        target = last;
        break;
    case GDK_KEY_space:
        if (modify && cursor != UNSET_IDX) {
            selection_toggle(view, cursor);
            gtk_widget_queue_draw(widget);
            return GDK_EVENT_STOP;
        }
        return GTK_WIDGET_CLASS(fsearch_grid_view_parent_class)->key_press_event(widget, event);
    case GDK_KEY_Menu:
        g_signal_emit(view, signals[SIGNAL_ITEM_POPUP], 0, &(gboolean){FALSE});
        return GDK_EVENT_STOP;
    case GDK_KEY_F10:
        if (extend) {
            g_signal_emit(view, signals[SIGNAL_ITEM_POPUP], 0, &(gboolean){FALSE});
            return GDK_EVENT_STOP;
        }
        return GTK_WIDGET_CLASS(fsearch_grid_view_parent_class)->key_press_event(widget, event);
    default:
        return GTK_WIDGET_CLASS(fsearch_grid_view_parent_class)->key_press_event(widget, event);
    }

    if (last < 0) {
        return GDK_EVENT_STOP;
    }
    target = CLAMP(target, 0, last);
    if (extend) {
        if (view->anchor_idx == UNSET_IDX) {
            view->anchor_idx = cursor != UNSET_IDX ? cursor : target;
        }
        selection_clear(view);
        selection_range(view, view->anchor_idx, target);
    }
    else if (!modify) {
        view->anchor_idx = target;
        selection_clear(view);
        selection_select(view, target);
    }
    view->cursor_idx = target;
    view->highlight_cursor = true;
    scroll_idx_into_view(view, target);
    gtk_widget_queue_draw(widget);
    return GDK_EVENT_STOP;
}

static gboolean
fsearch_grid_view_scroll_event(GtkWidget *widget, GdkEventScroll *event) {
    FsearchGridView *view = FSEARCH_GRID_VIEW(widget);
    if (!(event->state & GDK_CONTROL_MASK)) {
        // the scrolled window scrolls
        return GDK_EVENT_PROPAGATE;
    }
    int steps = 0;
    switch (event->direction) {
    case GDK_SCROLL_UP:
        steps = 1;
        break;
    case GDK_SCROLL_DOWN:
        steps = -1;
        break;
    case GDK_SCROLL_SMOOTH:
        view->zoom_scroll -= event->delta_y;
        if (view->zoom_scroll >= 1) {
            steps = 1;
            view->zoom_scroll = 0;
        }
        else if (view->zoom_scroll <= -1) {
            steps = -1;
            view->zoom_scroll = 0;
        }
        break;
    default:
        break;
    }
    if (steps != 0) {
        g_signal_emit(view, signals[SIGNAL_ZOOM], 0, steps);
    }
    return GDK_EVENT_STOP;
}

static gboolean
fsearch_grid_view_query_tooltip(GtkWidget *widget, int x, int y, gboolean keyboard_mode, GtkTooltip *tooltip) {
    FsearchGridView *view = FSEARCH_GRID_VIEW(widget);
    if (!view->tooltip_func) {
        return FALSE;
    }
    const int idx = keyboard_mode ? view->cursor_idx : get_idx_at(view, x, y);
    if (idx == UNSET_IDX || idx >= (int)view->num_items) {
        return FALSE;
    }
    g_autofree char *text = view->tooltip_func((uint32_t)idx, view->tooltip_data);
    if (!text) {
        return FALSE;
    }
    gtk_tooltip_set_text(tooltip, text);
    GdkRectangle hit;
    get_item_hit_rect(view, idx, &hit);
    gtk_tooltip_set_tip_area(tooltip, &hit);
    return TRUE;
}

static gboolean
fsearch_grid_view_focus_in_event(GtkWidget *widget, GdkEventFocus *event) {
    redraw_idx(FSEARCH_GRID_VIEW(widget), FSEARCH_GRID_VIEW(widget)->cursor_idx);
    return GDK_EVENT_PROPAGATE;
}

static gboolean
fsearch_grid_view_focus_out_event(GtkWidget *widget, GdkEventFocus *event) {
    redraw_idx(FSEARCH_GRID_VIEW(widget), FSEARCH_GRID_VIEW(widget)->cursor_idx);
    return GDK_EVENT_PROPAGATE;
}

// endregion

// region Drawing and size

static gboolean
fsearch_grid_view_draw(GtkWidget *widget, cairo_t *cr) {
    FsearchGridView *view = FSEARCH_GRID_VIEW(widget);
    GtkStyleContext *context = gtk_widget_get_style_context(widget);
    const int width = gtk_widget_get_allocated_width(widget);
    const int height = gtk_widget_get_allocated_height(widget);
    gtk_render_background(context, cr, 0, 0, width, height);

    if (view->num_items == 0 || !view->draw_item_func) {
        return GDK_EVENT_PROPAGATE;
    }

    const int scroll_y = get_scroll_y(view);
    const int first_row = MAX(0, (scroll_y - GRID_MARGIN) / view->cell_height);
    const int last_row = MAX(0, (scroll_y + height - GRID_MARGIN) / view->cell_height);
    const int first_idx = MIN(first_row * view->num_columns, (int)view->num_items - 1);
    const int last_idx = MIN((last_row + 1) * view->num_columns - 1, (int)view->num_items - 1);

    GdkRectangle clip;
    const bool has_clip = gdk_cairo_get_clip_rectangle(cr, &clip);
    g_autoptr(PangoLayout) layout = gtk_widget_create_pango_layout(widget, NULL);
    const bool show_cursor = gtk_widget_has_focus(widget) && view->highlight_cursor;

    for (int idx = first_idx; idx <= last_idx; ++idx) {
        GdkRectangle cell;
        get_cell_rect(view, idx, &cell);
        if (has_clip && !gdk_rectangle_intersect(&cell, &clip, NULL)) {
            continue;
        }
        GdkRectangle thumbnail;
        GdkRectangle label;
        get_item_rects(view, idx, &thumbnail, &label);
        cairo_save(cr);
        view->draw_item_func(cr,
                             widget,
                             layout,
                             context,
                             &thumbnail,
                             &label,
                             (uint32_t)idx,
                             idx == view->hovered_idx,
                             view->draw_item_data);
        cairo_restore(cr);
        if (show_cursor && idx == view->cursor_idx) {
            GdkRectangle hit;
            get_item_hit_rect(view, idx, &hit);
            gtk_render_focus(context, cr, hit.x, hit.y, hit.width, hit.height);
        }
    }

    if (view->rubberband_active) {
        double x1, y1, x2, y2;
        rubberband_get_canvas_rect(view, &x1, &y1, &x2, &y2);
        gtk_style_context_save(context);
        gtk_style_context_add_class(context, GTK_STYLE_CLASS_RUBBERBAND);
        gtk_render_background(context, cr, x1, y1 - scroll_y, x2 - x1, y2 - y1);
        gtk_render_frame(context, cr, x1, y1 - scroll_y, x2 - x1, y2 - y1);
        gtk_style_context_restore(context);
    }

    if (view->visible_range_func) {
        view->visible_range_func((uint32_t)first_idx,
                                 (uint32_t)last_idx,
                                 (uint32_t)view->num_columns,
                                 view->visible_range_data);
    }
    return GDK_EVENT_PROPAGATE;
}

static void
fsearch_grid_view_realize(GtkWidget *widget) {
    GtkAllocation allocation;
    gtk_widget_get_allocation(widget, &allocation);
    gtk_widget_set_realized(widget, TRUE);

    GdkWindowAttr attributes = {};
    attributes.window_type = GDK_WINDOW_CHILD;
    attributes.x = allocation.x;
    attributes.y = allocation.y;
    attributes.width = allocation.width;
    attributes.height = allocation.height;
    attributes.wclass = GDK_INPUT_OUTPUT;
    attributes.visual = gtk_widget_get_visual(widget);
    attributes.event_mask = gtk_widget_get_events(widget) | GDK_EXPOSURE_MASK | GDK_BUTTON_PRESS_MASK
                          | GDK_BUTTON_RELEASE_MASK | GDK_POINTER_MOTION_MASK | GDK_SCROLL_MASK
                          | GDK_SMOOTH_SCROLL_MASK | GDK_KEY_PRESS_MASK | GDK_KEY_RELEASE_MASK
                          | GDK_ENTER_NOTIFY_MASK | GDK_LEAVE_NOTIFY_MASK | GDK_FOCUS_CHANGE_MASK;
    GdkWindow *window = gdk_window_new(gtk_widget_get_parent_window(widget),
                                       &attributes,
                                       GDK_WA_X | GDK_WA_Y | GDK_WA_VISUAL);
    gtk_widget_set_window(widget, window);
    gtk_widget_register_window(widget, window);
}

static void
fsearch_grid_view_unrealize(GtkWidget *widget) {
    FsearchGridView *view = FSEARCH_GRID_VIEW(widget);
    stop_autoscroll(view);
    view->rubberband_active = false;
    GTK_WIDGET_CLASS(fsearch_grid_view_parent_class)->unrealize(widget);
}

static void
fsearch_grid_view_size_allocate(GtkWidget *widget, GtkAllocation *allocation) {
    gtk_widget_set_allocation(widget, allocation);
    if (gtk_widget_get_realized(widget)) {
        gdk_window_move_resize(gtk_widget_get_window(widget),
                               allocation->x,
                               allocation->y,
                               allocation->width,
                               allocation->height);
    }
    FsearchGridView *view = FSEARCH_GRID_VIEW(widget);
    update_layout(view);
    if (view->scroll_pending_idx != UNSET_IDX && allocation->height > 1) {
        const int idx = view->scroll_pending_idx;
        view->scroll_pending_idx = UNSET_IDX;
        scroll_idx_into_view(view, idx);
    }
}

static void
fsearch_grid_view_get_preferred_width(GtkWidget *widget, int *minimum, int *natural) {
    FsearchGridView *view = FSEARCH_GRID_VIEW(widget);
    *minimum = *natural = view->thumbnail_size + 2 * ITEM_PADDING + 2 * GRID_MARGIN;
}

static void
fsearch_grid_view_get_preferred_height(GtkWidget *widget, int *minimum, int *natural) {
    *minimum = *natural = 1;
}

static void
fsearch_grid_view_style_updated(GtkWidget *widget) {
    GTK_WIDGET_CLASS(fsearch_grid_view_parent_class)->style_updated(widget);
    FsearchGridView *view = FSEARCH_GRID_VIEW(widget);
    update_line_height(view);
    update_layout(view);
    gtk_widget_queue_draw(widget);
}

// endregion

// region Scrollable

static void
on_adjustment_value_changed(GtkAdjustment *adjustment, FsearchGridView *view) {
    // what's under the pointer changed
    view->hovered_idx = UNSET_IDX;
    gtk_widget_queue_draw(GTK_WIDGET(view));
}

static void
set_adjustment(FsearchGridView *view, GtkAdjustment **slot, GtkAdjustment *adjustment) {
    if (*slot == adjustment && adjustment) {
        return;
    }
    if (*slot) {
        g_signal_handlers_disconnect_by_func(*slot, on_adjustment_value_changed, view);
        g_clear_object(slot);
    }
    if (!adjustment) {
        adjustment = gtk_adjustment_new(0, 0, 0, 0, 0, 0);
    }
    *slot = g_object_ref_sink(adjustment);
    g_signal_connect(adjustment, "value-changed", G_CALLBACK(on_adjustment_value_changed), view);
    configure_adjustments(view);
}

static void
fsearch_grid_view_set_property(GObject *object, guint prop_id, const GValue *value, GParamSpec *pspec) {
    FsearchGridView *view = FSEARCH_GRID_VIEW(object);
    switch (prop_id) {
    case PROP_HADJUSTMENT:
        set_adjustment(view, &view->hadjustment, g_value_get_object(value));
        break;
    case PROP_VADJUSTMENT:
        set_adjustment(view, &view->vadjustment, g_value_get_object(value));
        break;
    case PROP_HSCROLL_POLICY:
        view->hscroll_policy = g_value_get_enum(value);
        gtk_widget_queue_resize(GTK_WIDGET(view));
        break;
    case PROP_VSCROLL_POLICY:
        view->vscroll_policy = g_value_get_enum(value);
        gtk_widget_queue_resize(GTK_WIDGET(view));
        break;
    default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
        break;
    }
}

static void
fsearch_grid_view_get_property(GObject *object, guint prop_id, GValue *value, GParamSpec *pspec) {
    FsearchGridView *view = FSEARCH_GRID_VIEW(object);
    switch (prop_id) {
    case PROP_HADJUSTMENT:
        g_value_set_object(value, view->hadjustment);
        break;
    case PROP_VADJUSTMENT:
        g_value_set_object(value, view->vadjustment);
        break;
    case PROP_HSCROLL_POLICY:
        g_value_set_enum(value, view->hscroll_policy);
        break;
    case PROP_VSCROLL_POLICY:
        g_value_set_enum(value, view->vscroll_policy);
        break;
    default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
        break;
    }
}

// endregion

static void
fsearch_grid_view_dispose(GObject *object) {
    FsearchGridView *view = FSEARCH_GRID_VIEW(object);
    stop_autoscroll(view);
    if (view->hadjustment) {
        g_signal_handlers_disconnect_by_func(view->hadjustment, on_adjustment_value_changed, view);
        g_clear_object(&view->hadjustment);
    }
    if (view->vadjustment) {
        g_signal_handlers_disconnect_by_func(view->vadjustment, on_adjustment_value_changed, view);
        g_clear_object(&view->vadjustment);
    }
    g_clear_object(&view->press_gesture);
    g_clear_object(&view->drag_gesture);
    g_clear_object(&view->motion_controller);
    g_clear_pointer(&view->drag_targets, gtk_target_list_unref);
    G_OBJECT_CLASS(fsearch_grid_view_parent_class)->dispose(object);
}

static void
fsearch_grid_view_class_init(FsearchGridViewClass *klass) {
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    GtkWidgetClass *widget_class = GTK_WIDGET_CLASS(klass);

    object_class->set_property = fsearch_grid_view_set_property;
    object_class->get_property = fsearch_grid_view_get_property;
    object_class->dispose = fsearch_grid_view_dispose;

    widget_class->draw = fsearch_grid_view_draw;
    widget_class->realize = fsearch_grid_view_realize;
    widget_class->unrealize = fsearch_grid_view_unrealize;
    widget_class->size_allocate = fsearch_grid_view_size_allocate;
    widget_class->get_preferred_width = fsearch_grid_view_get_preferred_width;
    widget_class->get_preferred_height = fsearch_grid_view_get_preferred_height;
    widget_class->style_updated = fsearch_grid_view_style_updated;
    widget_class->key_press_event = fsearch_grid_view_key_press_event;
    widget_class->scroll_event = fsearch_grid_view_scroll_event;
    widget_class->query_tooltip = fsearch_grid_view_query_tooltip;
    widget_class->focus_in_event = fsearch_grid_view_focus_in_event;
    widget_class->focus_out_event = fsearch_grid_view_focus_out_event;

    g_object_class_override_property(object_class, PROP_HADJUSTMENT, "hadjustment");
    g_object_class_override_property(object_class, PROP_VADJUSTMENT, "vadjustment");
    g_object_class_override_property(object_class, PROP_HSCROLL_POLICY, "hscroll-policy");
    g_object_class_override_property(object_class, PROP_VSCROLL_POLICY, "vscroll-policy");

    signals[SIGNAL_ITEM_ACTIVATED] = g_signal_new("item-activated",
                                                  G_TYPE_FROM_CLASS(klass),
                                                  G_SIGNAL_RUN_LAST,
                                                  0,
                                                  NULL,
                                                  NULL,
                                                  NULL,
                                                  G_TYPE_NONE,
                                                  1,
                                                  G_TYPE_INT);
    signals[SIGNAL_ITEM_POPUP] = g_signal_new("item-popup",
                                              G_TYPE_FROM_CLASS(klass),
                                              G_SIGNAL_RUN_LAST,
                                              0,
                                              NULL,
                                              NULL,
                                              NULL,
                                              G_TYPE_BOOLEAN,
                                              0);
    signals[SIGNAL_ZOOM] = g_signal_new("zoom",
                                        G_TYPE_FROM_CLASS(klass),
                                        G_SIGNAL_RUN_LAST,
                                        0,
                                        NULL,
                                        NULL,
                                        NULL,
                                        G_TYPE_NONE,
                                        1,
                                        G_TYPE_INT);
}

static void
fsearch_grid_view_init(FsearchGridView *view) {
    GtkWidget *widget = GTK_WIDGET(view);
    gtk_widget_set_has_window(widget, TRUE);
    gtk_widget_set_can_focus(widget, TRUE);
    gtk_style_context_add_class(gtk_widget_get_style_context(widget), GTK_STYLE_CLASS_VIEW);

    view->thumbnail_size = 160;
    view->num_columns = 1;
    view->cell_width = 1;
    view->cell_height = 1;
    view->cursor_idx = UNSET_IDX;
    view->scroll_pending_idx = UNSET_IDX;
    view->anchor_idx = UNSET_IDX;
    view->hovered_idx = UNSET_IDX;
    view->pending_select_idx = UNSET_IDX;
    view->drag_pending_idx = UNSET_IDX;
    update_line_height(view);

    view->press_gesture = gtk_gesture_multi_press_new(widget);
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(view->press_gesture), 0);
    g_signal_connect(view->press_gesture, "pressed", G_CALLBACK(on_press), view);

    view->drag_gesture = gtk_gesture_drag_new(widget);
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(view->drag_gesture), GDK_BUTTON_PRIMARY);
    g_signal_connect(view->drag_gesture, "drag-begin", G_CALLBACK(on_drag_begin), view);
    g_signal_connect(view->drag_gesture, "drag-update", G_CALLBACK(on_drag_update), view);
    g_signal_connect(view->drag_gesture, "drag-end", G_CALLBACK(on_drag_end), view);

    view->motion_controller = gtk_event_controller_motion_new(widget);
    g_signal_connect(view->motion_controller, "motion", G_CALLBACK(on_motion), view);
    g_signal_connect(view->motion_controller, "leave", G_CALLBACK(on_leave), view);
}

FsearchGridView *
fsearch_grid_view_new(GtkAdjustment *hadjustment, GtkAdjustment *vadjustment) {
    return g_object_new(FSEARCH_TYPE_GRID_VIEW, "hadjustment", hadjustment, "vadjustment", vadjustment, NULL);
}

void
fsearch_grid_view_set_draw_item_func(FsearchGridView *view, FsearchGridViewDrawItemFunc func, gpointer user_data) {
    g_return_if_fail(FSEARCH_IS_GRID_VIEW(view));
    view->draw_item_func = func;
    view->draw_item_data = user_data;
}

void
fsearch_grid_view_set_visible_range_func(FsearchGridView *view,
                                         FsearchGridViewVisibleRangeFunc func,
                                         gpointer user_data) {
    g_return_if_fail(FSEARCH_IS_GRID_VIEW(view));
    view->visible_range_func = func;
    view->visible_range_data = user_data;
}

void
fsearch_grid_view_set_query_tooltip_func(FsearchGridView *view,
                                         FsearchGridViewQueryTooltipFunc func,
                                         gpointer user_data) {
    g_return_if_fail(FSEARCH_IS_GRID_VIEW(view));
    view->tooltip_func = func;
    view->tooltip_data = user_data;
}

void
fsearch_grid_view_set_selection_handlers(FsearchGridView *view,
                                         FsearchListViewIsSelectedFunc is_selected_func,
                                         FsearchListViewSelectFunc select_func,
                                         FsearchListViewSelectToggleFunc select_toggle_func,
                                         FsearchListViewSelectRangeFunc select_range_func,
                                         FsearchListViewUnselectAllFunc unselect_func,
                                         gpointer user_data) {
    g_return_if_fail(FSEARCH_IS_GRID_VIEW(view));
    view->is_selected_func = is_selected_func;
    view->select_func = select_func;
    view->select_toggle_func = select_toggle_func;
    view->select_range_func = select_range_func;
    view->unselect_func = unselect_func;
    view->selection_data = user_data;
}

void
fsearch_grid_view_enable_item_drag(FsearchGridView *view,
                                   const GtkTargetEntry *targets,
                                   guint num_targets,
                                   GdkDragAction actions) {
    g_return_if_fail(FSEARCH_IS_GRID_VIEW(view));
    g_clear_pointer(&view->drag_targets, gtk_target_list_unref);
    view->drag_targets = gtk_target_list_new(targets, num_targets);
    gtk_target_list_add_text_targets(view->drag_targets, FSEARCH_LIST_VIEW_DRAG_TARGET_TEXT);
    view->drag_actions = actions;
}

void
fsearch_grid_view_set_num_items(FsearchGridView *view, uint32_t num_items, gboolean reset) {
    g_return_if_fail(FSEARCH_IS_GRID_VIEW(view));
    view->num_items = num_items;
    if (reset || view->cursor_idx >= (int)num_items) {
        view->cursor_idx = UNSET_IDX;
        view->anchor_idx = UNSET_IDX;
        view->scroll_pending_idx = UNSET_IDX;
    }
    view->hovered_idx = UNSET_IDX;
    view->pending_select_idx = UNSET_IDX;
    if (reset && view->vadjustment) {
        gtk_adjustment_set_value(view->vadjustment, 0);
    }
    configure_adjustments(view);
    gtk_widget_queue_draw(GTK_WIDGET(view));
}

uint32_t
fsearch_grid_view_get_num_items(FsearchGridView *view) {
    g_return_val_if_fail(FSEARCH_IS_GRID_VIEW(view), 0);
    return view->num_items;
}

void
fsearch_grid_view_set_thumbnail_size(FsearchGridView *view, int size) {
    g_return_if_fail(FSEARCH_IS_GRID_VIEW(view));
    if (size == view->thumbnail_size) {
        return;
    }
    // Keep looking at the same items: the cursor if it's in view, otherwise the first visible one
    const int height = gtk_widget_get_allocated_height(GTK_WIDGET(view));
    const int first_visible = MIN(((get_scroll_y(view) + view->cell_height / 2) / MAX(1, view->cell_height))
                                      * view->num_columns,
                                  (int)view->num_items - 1);
    int keep_idx = first_visible;
    if (view->cursor_idx != UNSET_IDX) {
        GdkRectangle cell;
        get_cell_rect(view, view->cursor_idx, &cell);
        if (cell.y + cell.height > 0 && cell.y < height) {
            keep_idx = view->cursor_idx;
        }
    }
    view->thumbnail_size = size;
    update_layout(view);
    if (keep_idx >= 0 && view->vadjustment) {
        const int row = keep_idx / view->num_columns;
        gtk_adjustment_set_value(view->vadjustment, row * view->cell_height);
        scroll_idx_into_view(view, keep_idx);
    }
    gtk_widget_queue_resize(GTK_WIDGET(view));
    gtk_widget_queue_draw(GTK_WIDGET(view));
}

int
fsearch_grid_view_get_thumbnail_size(FsearchGridView *view) {
    g_return_val_if_fail(FSEARCH_IS_GRID_VIEW(view), 0);
    return view->thumbnail_size;
}

int
fsearch_grid_view_get_cursor(FsearchGridView *view) {
    g_return_val_if_fail(FSEARCH_IS_GRID_VIEW(view), UNSET_IDX);
    return view->cursor_idx;
}

void
fsearch_grid_view_set_cursor(FsearchGridView *view, int idx) {
    g_return_if_fail(FSEARCH_IS_GRID_VIEW(view));
    if (idx < 0 || idx >= (int)view->num_items) {
        view->cursor_idx = UNSET_IDX;
        return;
    }
    view->cursor_idx = idx;
    view->anchor_idx = idx;
    scroll_idx_into_view(view, idx);
    gtk_widget_queue_draw(GTK_WIDGET(view));
}

void
fsearch_grid_view_set_single_click_activate(FsearchGridView *view, gboolean value) {
    g_return_if_fail(FSEARCH_IS_GRID_VIEW(view));
    view->single_click_activate = value;
}

void
fsearch_grid_view_redraw_item(FsearchGridView *view, uint32_t idx) {
    g_return_if_fail(FSEARCH_IS_GRID_VIEW(view));
    if (idx >= view->num_items || !gtk_widget_get_mapped(GTK_WIDGET(view))) {
        return;
    }
    GdkRectangle cell;
    get_cell_rect(view, (int)idx, &cell);
    const int height = gtk_widget_get_allocated_height(GTK_WIDGET(view));
    if (cell.y + cell.height < 0 || cell.y > height) {
        return;
    }
    gtk_widget_queue_draw_area(GTK_WIDGET(view), cell.x, cell.y, cell.width, cell.height);
}
