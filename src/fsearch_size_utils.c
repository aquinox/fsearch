#include "fsearch_size_utils.h"

#include <glib.h>
#include <stdlib.h>

// Everything's size names (with KB = 1024 bytes, like Everything)
typedef struct {
    const char *name;
    int64_t start;
    int64_t end;
} FsearchSizeConstant;

static const FsearchSizeConstant size_constants[] = {
    {"empty", 0, 0},
    {"tiny", 1, 10 * 1024},
    {"small", 10 * 1024 + 1, 100 * 1024},
    {"medium", 100 * 1024 + 1, 1024 * 1024},
    {"large", 1024 * 1024 + 1, 16 * 1024 * 1024},
    {"huge", 16 * 1024 * 1024 + 1, 128 * 1024 * 1024},
    {"gigantic", 128 * 1024 * 1024 + 1, INT64_MAX},
    // Dutch
    {"leeg", 0, 0},
    {"klein", 10 * 1024 + 1, 100 * 1024},
    {"groot", 1024 * 1024 + 1, 16 * 1024 * 1024},
    {"enorm", 16 * 1024 * 1024 + 1, 128 * 1024 * 1024},
    {"gigantisch", 128 * 1024 * 1024 + 1, INT64_MAX},
};

bool
fsearch_size_parse(const char *str, int64_t *size_out, int64_t *size_end_out) {
    g_assert(str);

    for (uint32_t i = 0; i < G_N_ELEMENTS(size_constants); ++i) {
        if (g_ascii_strcasecmp(str, size_constants[i].name) == 0) {
            if (size_out) {
                *size_out = size_constants[i].start;
            }
            if (size_end_out) {
                *size_end_out = size_constants[i].end;
            }
            return true;
        }
    }

    // Decimals: 1.5gb, or 1,5gb the Dutch way
    const char *s = str;
    while (g_ascii_isdigit(*s)) {
        s++;
    }
    if ((*s == '.' || *s == ',') && g_ascii_isdigit(s[1]) && s != str) {
        g_autofree char *number = g_strdup(str);
        number[s - str] = '.';
        char *unit = NULL;
        const double value = g_ascii_strtod(number, &unit);
        int64_t factor = 0;
        switch (g_ascii_tolower(*unit)) {
        case 'k':
            factor = 1000;
            break;
        case 'm':
            factor = 1000 * 1000;
            break;
        case 'g':
            factor = 1000 * 1000 * 1000;
            break;
        case 't':
            factor = (int64_t)1000 * 1000 * 1000 * 1000;
            break;
        default:
            return false;
        }
        unit++;
        if (g_ascii_tolower(*unit) == 'b') {
            unit++;
        }
        if (*unit != '\0') {
            return false;
        }
        // 1.5gb: anything that shows as 1.5 GB, from 1.5 up to (not including) 1.6
        int64_t step = factor;
        for (const char *d = s + 1; g_ascii_isdigit(*d); ++d) {
            step /= 10;
        }
        if (size_out) {
            *size_out = (int64_t)(value * (double)factor + 0.5);
        }
        if (size_end_out) {
            *size_end_out = (int64_t)(value * (double)factor + 0.5) + MAX(step, 1) - 1;
        }
        return true;
    }

    char *size_suffix = NULL;
    int64_t size = strtoll(str, &size_suffix, 10);
    if (size_suffix == str) {
        return false;
    }

    int64_t plus = 0;
    if (size_suffix && *size_suffix != '\0') {
        switch (*size_suffix) {
        case 'k':
        case 'K':
            size *= 1000;
            plus = 1000 - 50 - 1;
            break;
        case 'm':
        case 'M':
            size *= 1000 * 1000;
            plus = 1000 * (1000 - 50) - 1;
            break;
        case 'g':
        case 'G':
            size *= 1000 * 1000 * 1000;
            plus = 1000 * 1000 * (1000 - 50) - 1;
            break;
        case 't':
        case 'T':
            size *= (int64_t)1000 * 1000 * 1000 * 1000;
            plus = (int64_t)1000 * 1000 * 1000 * (1000 - 50) - 1;
            break;
        default:
            goto out;
        }
        size_suffix++;

        switch (*size_suffix) {
        case 'b':
        case 'B':
            size_suffix++;
            break;
        default:
            goto out;
        }
    }
out:
    if (size_suffix && size_suffix[0] != '\0') {
        return false;
    }
    if (size_end_out) {
        *size_end_out = size + plus;
    }
    if (size_out) {
        *size_out = size;
    }
    return true;
}