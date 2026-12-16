#pragma once

#include <glib.h>
#include <stdbool.h>
#include <stdint.h>

// The most recent searches, newest first, without duplicates
typedef struct FsearchSearchHistory FsearchSearchHistory;

FsearchSearchHistory *
fsearch_search_history_new(guint max_items);

void
fsearch_search_history_free(FsearchSearchHistory *history);

// 0 turns the history off (and forgets everything)
void
fsearch_search_history_set_max_items(FsearchSearchHistory *history, guint max_items);

guint
fsearch_search_history_get_max_items(FsearchSearchHistory *history);

// Puts `query` on top. An older copy of it moves up instead of being added twice. Empty queries are ignored.
// With `extends_previous`, a query that continues the one put on top less than a minute ago replaces it (typing
// "*.jpg", pausing, then typing " date:2025" leaves only "*.jpg date:2025"). Returns whether the history changed.
bool
fsearch_search_history_add(FsearchSearchHistory *history, const char *query, bool extends_previous);

// The same, at a given time (monotonic, in microseconds)
bool
fsearch_search_history_add_at(FsearchSearchHistory *history, const char *query, bool extends_previous, int64_t time_us);

// Newest first. Owned by the history, valid until it changes.
GPtrArray *
fsearch_search_history_get_items(FsearchSearchHistory *history);

void
fsearch_search_history_clear(FsearchSearchHistory *history);

bool
fsearch_search_history_load(FsearchSearchHistory *history, const char *path);

bool
fsearch_search_history_save(FsearchSearchHistory *history, const char *path);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(FsearchSearchHistory, fsearch_search_history_free)
