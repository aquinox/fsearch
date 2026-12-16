#pragma once

#include "fsearch_database_index_properties.h"

#include <stdbool.h>

// Where folders end up relative to files in the result list.
// WARNING: The values are stored in the config file, don't change their order.
typedef enum {
    // Folders before files when sorting ascending, after files when sorting descending.
    // This is the classic behavior (Everything behaves the same by default).
    FSEARCH_FOLDER_SORT_MODE_FIRST_WHEN_ASCENDING = 0,
    // Folders always before files, in both sort directions.
    FSEARCH_FOLDER_SORT_MODE_ALWAYS_FIRST = 1,
    // Folders and files are sorted together as one list.
    FSEARCH_FOLDER_SORT_MODE_MIXED = 2,
    // Folders and files are sorted together when sorting by size or date modified,
    // otherwise like FSEARCH_FOLDER_SORT_MODE_FIRST_WHEN_ASCENDING.
    FSEARCH_FOLDER_SORT_MODE_MIXED_FOR_SIZE_AND_DATE = 3,
    NUM_FSEARCH_FOLDER_SORT_MODES,
} FsearchFolderSortMode;

#define FSEARCH_FOLDER_SORT_MODE_DEFAULT FSEARCH_FOLDER_SORT_MODE_MIXED_FOR_SIZE_AND_DATE

static inline FsearchFolderSortMode
fsearch_folder_sort_mode_sanitize(int mode) {
    if (mode < 0 || mode >= NUM_FSEARCH_FOLDER_SORT_MODES) {
        return FSEARCH_FOLDER_SORT_MODE_DEFAULT;
    }
    return (FsearchFolderSortMode)mode;
}

// Whether files and folders can be merged into one list when the primary sort property is `property`.
// Folders have no extension or file type of their own, so for those sorts they always stay grouped.
static inline bool
fsearch_folder_sort_mode_mixes(FsearchFolderSortMode mode, FsearchDatabaseIndexProperty property) {
    switch (mode) {
    case FSEARCH_FOLDER_SORT_MODE_MIXED:
        return property == DATABASE_INDEX_PROPERTY_NAME || property == DATABASE_INDEX_PROPERTY_PATH
            || property == DATABASE_INDEX_PROPERTY_PATH_FULL || property == DATABASE_INDEX_PROPERTY_SIZE
            || property == DATABASE_INDEX_PROPERTY_MODIFICATION_TIME;
    case FSEARCH_FOLDER_SORT_MODE_MIXED_FOR_SIZE_AND_DATE:
        return property == DATABASE_INDEX_PROPERTY_SIZE || property == DATABASE_INDEX_PROPERTY_MODIFICATION_TIME;
    default:
        return false;
    }
}
