#define G_LOG_DOMAIN "fsearch-undo-stack"

#include "fsearch_undo_stack.h"

#include <string.h>

// Typing that pauses for longer than this starts a new undo step
#define FSEARCH_UNDO_GROUP_TIMEOUT_US (1500 * 1000)
// Typing over selected text arrives as two changes (the selection removed, then the character added) this close
// together
#define FSEARCH_UNDO_REPLACE_WINDOW_US (50 * 1000)

struct FsearchUndoStack {
    GPtrArray *states; // char *, oldest first
    guint current; // index of the current state
    guint max_steps;

    FsearchUndoChangeKind last_kind;
    int64_t last_time_us;
    bool last_typed_space;
    bool last_shrank;
};

static FsearchUndoChangeKind
classify_change(const char *old_text, const char *new_text, gunichar *typed_char) {
    *typed_char = 0;

    // Skip what both texts start and end with; what's left in the middle is what changed
    const char *o = old_text;
    const char *n = new_text;
    while (*o && *n && g_utf8_get_char(o) == g_utf8_get_char(n)) {
        o = g_utf8_next_char(o);
        n = g_utf8_next_char(n);
    }
    const char *o_end = old_text + strlen(old_text);
    const char *n_end = new_text + strlen(new_text);
    while (o_end > o && n_end > n) {
        const char *o_prev = g_utf8_prev_char(o_end);
        const char *n_prev = g_utf8_prev_char(n_end);
        if (g_utf8_get_char(o_prev) != g_utf8_get_char(n_prev)) {
            break;
        }
        o_end = o_prev;
        n_end = n_prev;
    }
    const glong removed = g_utf8_strlen(o, o_end - o);
    const glong added = g_utf8_strlen(n, n_end - n);

    if (added == 1) {
        *typed_char = g_utf8_get_char(n);
        return removed == 0 ? FSEARCH_UNDO_CHANGE_INSERT_CHAR : FSEARCH_UNDO_CHANGE_REPLACE_WITH_CHAR;
    }
    if (added == 0 && removed == 1) {
        return FSEARCH_UNDO_CHANGE_DELETE_CHAR;
    }
    return FSEARCH_UNDO_CHANGE_OTHER;
}

FsearchUndoChangeKind
fsearch_undo_classify_change(const char *old_text, const char *new_text) {
    g_return_val_if_fail(old_text, FSEARCH_UNDO_CHANGE_OTHER);
    g_return_val_if_fail(new_text, FSEARCH_UNDO_CHANGE_OTHER);
    gunichar typed_char = 0;
    return classify_change(old_text, new_text, &typed_char);
}

FsearchUndoStack *
fsearch_undo_stack_new(guint max_steps) {
    FsearchUndoStack *stack = g_new0(FsearchUndoStack, 1);
    stack->states = g_ptr_array_new_with_free_func(g_free);
    stack->max_steps = MAX(max_steps, 1);
    fsearch_undo_stack_reset(stack, "");
    return stack;
}

void
fsearch_undo_stack_free(FsearchUndoStack *stack) {
    if (!stack) {
        return;
    }
    g_clear_pointer(&stack->states, g_ptr_array_unref);
    g_free(stack);
}

void
fsearch_undo_stack_reset(FsearchUndoStack *stack, const char *text) {
    g_return_if_fail(stack);
    g_ptr_array_set_size(stack->states, 0);
    g_ptr_array_add(stack->states, g_strdup(text ? text : ""));
    stack->current = 0;
    stack->last_kind = FSEARCH_UNDO_CHANGE_OTHER;
    stack->last_time_us = 0;
    stack->last_typed_space = false;
    stack->last_shrank = false;
}

static const char *
current_text(FsearchUndoStack *stack) {
    return g_ptr_array_index(stack->states, stack->current);
}

void
fsearch_undo_stack_record(FsearchUndoStack *stack, const char *text, int64_t time_us) {
    g_return_if_fail(stack);
    g_return_if_fail(text);

    const char *previous = current_text(stack);
    if (strcmp(previous, text) == 0) {
        return;
    }
    const size_t previous_len = strlen(previous);
    gunichar typed_char = 0;
    const FsearchUndoChangeKind kind = classify_change(previous, text, &typed_char);
    const bool typed_space = typed_char != 0 && g_unichar_isspace(typed_char);

    // Keep typing (or deleting) in the same step, until a pause, a change of direction or the end of a word.
    // Typing over selected text starts a new step, which the rest of the word then joins.
    bool same_group = false;
    if (stack->current > 0 && kind == FSEARCH_UNDO_CHANGE_INSERT_CHAR && stack->last_shrank
        && time_us - stack->last_time_us < FSEARCH_UNDO_REPLACE_WINDOW_US) {
        // the character that replaces the selection just removed: one step
        same_group = true;
    }
    else if (stack->current > 0 && kind == stack->last_kind
        && (kind == FSEARCH_UNDO_CHANGE_INSERT_CHAR || kind == FSEARCH_UNDO_CHANGE_DELETE_CHAR)) {
        if (typed_space) {
            // a space sticks to the word before it, even after a pause
            same_group = true;
        }
        else {
            same_group = time_us - stack->last_time_us < FSEARCH_UNDO_GROUP_TIMEOUT_US && !stack->last_typed_space;
        }
    }

    // Anything that could be redone is gone after a new change
    if (stack->current + 1 < stack->states->len) {
        g_ptr_array_remove_range(stack->states, stack->current + 1, stack->states->len - stack->current - 1);
    }
    if (same_group) {
        g_free(stack->states->pdata[stack->current]);
        stack->states->pdata[stack->current] = g_strdup(text);
    }
    else {
        g_ptr_array_add(stack->states, g_strdup(text));
        stack->current = stack->states->len - 1;
        if (stack->states->len > stack->max_steps + 1) {
            g_ptr_array_remove_index(stack->states, 0);
            stack->current--;
        }
    }
    stack->last_kind = kind == FSEARCH_UNDO_CHANGE_REPLACE_WITH_CHAR ? FSEARCH_UNDO_CHANGE_INSERT_CHAR : kind;
    stack->last_time_us = time_us;
    stack->last_typed_space = typed_space;
    stack->last_shrank = strlen(text) < previous_len;
}

char *
fsearch_undo_stack_undo(FsearchUndoStack *stack) {
    g_return_val_if_fail(stack, NULL);
    if (stack->current == 0) {
        return NULL;
    }
    stack->current--;
    // The next change starts a new step
    stack->last_kind = FSEARCH_UNDO_CHANGE_OTHER;
    return g_strdup(current_text(stack));
}

char *
fsearch_undo_stack_redo(FsearchUndoStack *stack) {
    g_return_val_if_fail(stack, NULL);
    if (stack->current + 1 >= stack->states->len) {
        return NULL;
    }
    stack->current++;
    stack->last_kind = FSEARCH_UNDO_CHANGE_OTHER;
    return g_strdup(current_text(stack));
}
