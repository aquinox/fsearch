/*
 * Everything's search syntax (and Dutch words) in FSearch queries: *.jpg date:2025, date:mrt2025, jpg|png,
 * size:gigantic, startwith:IMG, zip:, ...
 */

#include "fsearch_database_entry.h"
#include <glib.h>
#include <locale.h>
#include <stdlib.h>
#include <time.h>

#include <src/fsearch_query.h>
#include <src/fsearch_size_utils.h>
#include <src/fsearch_time_utils.h>

typedef struct {
    const char *query;
    const char *name;
    bool is_dir;
    off_t size;
    time_t mtime;
    bool result;
} EverythingTest;

static time_t
local_time(int year, int month, int day, int hour) {
    struct tm tm = {0};
    tm.tm_year = year - 1900;
    tm.tm_mon = month - 1;
    tm.tm_mday = day;
    tm.tm_hour = hour;
    tm.tm_isdst = -1;
    return mktime(&tm);
}

static void
check(const EverythingTest *t) {
    FsearchFilterManager *manager = fsearch_filter_manager_new_with_defaults();
    FsearchQuery *q = fsearch_query_new(t->query, NULL, manager, 0, "everything_test");

    const FsearchDatabaseIndexPropertyFlags flags =
        DATABASE_INDEX_PROPERTY_FLAG_SIZE | DATABASE_INDEX_PROPERTY_FLAG_MODIFICATION_TIME;
    FsearchDatabaseEntry *entry = db_entry_new_with_attributes(flags,
                                                               t->name,
                                                               NULL,
                                                               t->is_dir ? DATABASE_ENTRY_TYPE_FOLDER
                                                                         : DATABASE_ENTRY_TYPE_FILE,
                                                               DATABASE_INDEX_PROPERTY_SIZE,
                                                               t->size,
                                                               DATABASE_INDEX_PROPERTY_MODIFICATION_TIME,
                                                               t->mtime,
                                                               DATABASE_INDEX_PROPERTY_NONE);
    FsearchQueryMatchData *match_data = fsearch_query_match_data_new(NULL, NULL);
    fsearch_query_match_data_set_entry(match_data, entry);
    const bool found = fsearch_query_match(q, match_data);
    if (found != t->result) {
        g_printerr("[%s] should%s match %s\n", t->query, t->result ? "" : " NOT", t->name);
    }
    g_assert_true(found == t->result);

    g_clear_pointer(&match_data, fsearch_query_match_data_free);
    g_clear_pointer(&q, fsearch_query_unref);
    g_clear_pointer(&manager, fsearch_filter_manager_unref);
    db_entry_free(entry);
}

static void
test_everything_syntax(void) {
    const time_t june_2025 = local_time(2025, 6, 1, 12);
    const time_t june_2024 = local_time(2024, 6, 1, 12);
    const time_t march_15_2025 = local_time(2025, 3, 15, 12);
    const time_t april_2025 = local_time(2025, 4, 10, 12);
    const time_t now = time(NULL);
    const time_t three_days_ago = now - 3 * 24 * 60 * 60;
    const time_t yesterday = now - 24 * 60 * 60;

    struct tm tm_now = *localtime(&now);
    const time_t last_year = local_time(tm_now.tm_year + 1900 - 1, 7, 1, 12);

    const EverythingTest tests[] = {
        // the classic: pictures of a year, in any order, any case
        {"*.jpg date:2025", "IMG_0001.jpg", false, 1000, june_2025, true},
        {"date:2025 *.jpg", "IMG_0001.jpg", false, 1000, june_2025, true},
        {"DATE:2025 *.JPG", "IMG_0001.jpg", false, 1000, june_2025, true},
        {"*.jpg date:2025", "IMG_0001.jpg", false, 1000, june_2024, false},
        {"*.jpg date:2025", "IMG_0001.png", false, 1000, june_2025, false},
        {"dm:2025", "a", false, 0, june_2025, true},
        {"datum:2025", "a", false, 0, june_2025, true},
        {"date:2024..2025", "a", false, 0, june_2024, true},
        {"date:>2024", "a", false, 0, june_2025, true},
        {"date:>2024", "a", false, 0, june_2024, false},
        {"date:<=2024", "a", false, 0, june_2024, true},
        {"date:<=2024", "a", false, 0, june_2025, false},
        {"date:<2025", "a", false, 0, june_2024, true},
        {"date:>=2025", "a", false, 0, june_2025, true},
        // months of a year
        {"date:mrt2025", "a", false, 0, march_15_2025, true},
        {"date:mrt2025", "a", false, 0, april_2025, false},
        {"date:march2025", "a", false, 0, march_15_2025, true},
        {"date:maart2025", "a", false, 0, march_15_2025, true},
        {"date:2025mrt", "a", false, 0, march_15_2025, true},
        {"date:3-2025", "a", false, 0, march_15_2025, true},
        {"date:03/2025", "a", false, 0, april_2025, false},
        // relative dates, English and Dutch
        {"date:today", "a", false, 0, now, true},
        {"date:Today", "a", false, 0, now, true},
        {"date:vandaag", "a", false, 0, now, true},
        {"date:vandaag", "a", false, 0, three_days_ago, false},
        {"date:gisteren", "a", false, 0, yesterday, true},
        {"date:afgelopen2weken", "a", false, 0, three_days_ago, true},
        {"date:past2weeks", "a", false, 0, three_days_ago, true},
        {"date:ditjaar", "a", false, 0, now, true},
        {"date:vorigjaar", "a", false, 0, last_year, true},
        {"date:lastyear", "a", false, 0, last_year, true},
        {"date:vorigjaar", "a", false, 0, now, false},
        // folders only
        {"folder:", "Footage", true, 0, now, true},
        {"folder:", "clip.mp4", false, 0, now, false},
        {"map:foot", "Footage", true, 0, now, true},
        {"map:foot", "Footage.txt", false, 0, now, false},
        {"FOLDER:foot", "Footage", true, 0, now, true},
        // | means OR
        {"jpg|png", "a.png", false, 0, now, true},
        {"jpg|png", "a.gif", false, 0, now, false},
        {"*.jpg | *.png", "a.png", false, 0, now, true},
        // startwith / endwith
        {"startwith:IMG", "IMG_0001.jpg", false, 0, now, true},
        {"startwith:IMG", "xIMG.jpg", false, 0, now, false},
        {"endwith:.jpg", "a.jpg", false, 0, now, true},
        {"endwith:.jpg", "a.jpg.bak", false, 0, now, false},
        {"wfn:abc.txt", "abc.txt", false, 0, now, true},
        {"wfn:abc.txt", "abc.txt.bak", false, 0, now, false},
        // sizes
        {"size:gigantic", "a.mov", false, 200 * 1024 * 1024, now, true},
        {"size:gigantic", "a.mov", false, 100 * 1024 * 1024, now, false},
        {"size:empty", "a.txt", false, 0, now, true},
        {"size:>1,5gb", "a.mov", false, 2000000000, now, true},
        {"size:>1.5gb", "a.mov", false, 1000000000, now, false},
        {"size:1.5gb", "a.mov", false, 1550000000, now, true},
        {"size:1.5gb", "a.mov", false, 1650000000, now, false},
        // Everything's filters
        {"zip:", "a.zip", false, 0, now, true},
        {"zip:", "a.jpg", false, 0, now, false},
        {"pic:", "a.jpg", false, 0, now, true},
        {"foto:", "a.jpg", false, 0, now, true},
        {"fotos: date:2025", "a.jpg", false, 0, june_2025, true},
        // unknown fields still match nothing
        {"foo:bar", "bar", false, 0, now, false},
    };
    for (guint i = 0; i < G_N_ELEMENTS(tests); ++i) {
        check(&tests[i]);
    }
}

static void
test_local_dates(void) {
    time_t start = 0;
    time_t end = 0;

    // Month first (the C locale) ...
    setlocale(LC_TIME, "C");
    g_assert_true(fsearch_date_time_parse_interval("3/15/2025", &start, &end));
    g_assert_cmpint(start, ==, local_time(2025, 3, 15, 0));
    g_assert_cmpint(end, ==, local_time(2025, 3, 16, 0));

    // ... or day first, like in the Netherlands
    if (setlocale(LC_TIME, "nl_NL.UTF-8")) {
        g_assert_true(fsearch_date_time_parse_interval("15-3-2025", &start, &end));
        g_assert_cmpint(start, ==, local_time(2025, 3, 15, 0));
        g_assert_true(fsearch_date_time_parse_interval("15.03.2025", &start, &end));
        g_assert_cmpint(start, ==, local_time(2025, 3, 15, 0));
        g_assert_false(fsearch_date_time_parse_interval("32-3-2025", &start, &end));
    }
    else {
        g_test_message("nl_NL.UTF-8 not available, skipping day-first dates");
    }
    setlocale(LC_TIME, "C");

    g_assert_true(fsearch_date_time_parse_interval("maart2025", &start, &end));
    g_assert_cmpint(start, ==, local_time(2025, 3, 1, 0));
    g_assert_cmpint(end, ==, local_time(2025, 4, 1, 0));
    g_assert_true(fsearch_date_time_parse_interval("maart", &start, &end));
    g_assert_false(fsearch_date_time_parse_interval("mrt20255", &start, &end));
}

static void
test_size_names(void) {
    int64_t start = 0;
    int64_t end = 0;
    g_assert_true(fsearch_size_parse("tiny", &start, &end));
    g_assert_cmpint(start, ==, 1);
    g_assert_cmpint(end, ==, 10 * 1024);
    g_assert_true(fsearch_size_parse("Huge", &start, &end));
    g_assert_cmpint(start, ==, 16 * 1024 * 1024 + 1);
    g_assert_true(fsearch_size_parse("2,5mb", &start, &end));
    g_assert_cmpint(start, ==, 2500000);
    g_assert_cmpint(end, ==, 2599999);
    g_assert_false(fsearch_size_parse("1.5", &start, &end));
    g_assert_false(fsearch_size_parse("1.5xb", &start, &end));
    g_assert_false(fsearch_size_parse("big", &start, &end));
}

int
main(int argc, char *argv[]) {
    setlocale(LC_ALL, "");
    setlocale(LC_TIME, "C");
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/FSearch/query/everything_syntax", test_everything_syntax);
    g_test_add_func("/FSearch/query/local_dates", test_local_dates);
    g_test_add_func("/FSearch/query/size_names", test_size_names);
    return g_test_run();
}
