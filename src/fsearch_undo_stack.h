#pragma once

#include <glib.h>
#include <stdbool.h>
#include <stdint.h>

// Undo and redo for a single line of text, like the search field. Typing is grouped into words, so undo doesn't
// take back one letter at a time.
typedef struct FsearchUndoStack FsearchUndoStack;

typedef enum {
    FSEARCH_UNDO_CHANGE_INSERT_CHAR, // one character typed
    FSEARCH_UNDO_CHANGE_DELETE_CHAR, // one character removed
    FSEARCH_UNDO_CHANGE_REPLACE_WITH_CHAR, // one character typed over selected text
    FSEARCH_UNDO_CHANGE_OTHER, // anything else: paste, clear, a search picked from the history...
} FsearchUndoChangeKind;

// What kind of change turned `old_text` into `new_text`
FsearchUndoChangeKind
fsearch_undo_classify_change(const char *old_text, const char *new_text);

FsearchUndoStack *
fsearch_undo_stack_new(guint max_steps);

void
fsearch_undo_stack_free(FsearchUndoStack *stack);

// Forgets all steps; `text` is the current state
void
fsearch_undo_stack_reset(FsearchUndoStack *stack, const char *text);

// Call after every change, with the text after the change and the time of it (in microseconds)
void
fsearch_undo_stack_record(FsearchUndoStack *stack, const char *text, int64_t time_us);

// The text to go back (or forward) to, newly allocated, or NULL if there's nothing to undo (redo)
char *
fsearch_undo_stack_undo(FsearchUndoStack *stack);

char *
fsearch_undo_stack_redo(FsearchUndoStack *stack);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(FsearchUndoStack, fsearch_undo_stack_free)
