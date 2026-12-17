test_array = executable('test_array', 'test_array.c', dependencies : libfsearch_core_dep)
test_query = executable('test_query', 'test_query.c', dependencies : libfsearch_core_dep)
test_size_utils = executable('test_size_utils', 'test_size_utils.c', dependencies : libfsearch_core_dep)
test_string_utils = executable('test_string_utils', 'test_string_utils.c', dependencies : libfsearch_core_dep)
test_time_utils = executable('test_time_utils', 'test_time_utils.c', dependencies : libfsearch_core_dep)
test_database_entry = executable('test_database_entry', 'test_database_entry.c', dependencies : libfsearch_core_dep)
test_database_include = executable('test_database_include', 'test_database_include.c', dependencies : libfsearch_core_dep)
test_database_exclude = executable('test_database_exclude', 'test_database_exclude.c', dependencies : libfsearch_core_dep)
test_database_chunked_array = executable('test_database_chunked_array', 'test_database_chunked_array.c', dependencies : libfsearch_core_dep)
test_database_index_store = executable('test_database_index_store', 'test_database_index_store.c', dependencies : libfsearch_core_dep)
test_database = executable('test_database', 'test_database.c', dependencies : libfsearch_core_dep)
test_database_file = executable('test_database_file', 'test_database_file.c', dependencies : libfsearch_core_dep)
test_database_scan = executable('test_database_scan', 'test_database_scan.c', dependencies : libfsearch_core_dep)
test_database_search_view = executable('test_database_search_view', 'test_database_search_view.c', dependencies : libfsearch_core_dep)
test_drives = executable('test_drives', 'test_drives.c', dependencies : libfsearch_core_dep)
test_query_everything = executable('test_query_everything', 'test_query_everything.c', dependencies : libfsearch_core_dep)
test_search_history = executable('test_search_history', 'test_search_history.c', dependencies : libfsearch_core_dep)
test_thumbnails = executable('test_thumbnails', 'test_thumbnails.c', dependencies : libfsearch_thumbnail_dep)
test_jpeg_helper = executable('test_jpeg_helper', 'test_jpeg_helper.c', dependencies : [libfsearch_thumbnail_dep, dependency('libjpeg')])
test_migration = executable('test_migration', 'test_migration.c', dependencies : libfsearch_core_dep)

test('test_database',
     test_database,
     env : [
         'G_TEST_SRCDIR=@0@'.format(meson.current_source_dir()),
         'G_TEST_BUILDDIR=@0@'.format(meson.current_build_dir()),
     ],
     timeout : 60,
)
test('test_database_file',
     test_database_file,
     env : [
         'G_TEST_SRCDIR=@0@'.format(meson.current_source_dir()),
         'G_TEST_BUILDDIR=@0@'.format(meson.current_build_dir()),
     ],
)
test('test_database_chunked_array',
     test_database_chunked_array,
     env : [
         'G_TEST_SRCDIR=@0@'.format(meson.current_source_dir()),
         'G_TEST_BUILDDIR=@0@'.format(meson.current_build_dir()),
     ],
)
test('test_database_index_store',
     test_database_index_store,
     env : [
         'G_TEST_SRCDIR=@0@'.format(meson.current_source_dir()),
         'G_TEST_BUILDDIR=@0@'.format(meson.current_build_dir()),
     ],
)
test('test_database_include',
     test_database_include,
     env : [
         'G_TEST_SRCDIR=@0@'.format(meson.current_source_dir()),
         'G_TEST_BUILDDIR=@0@'.format(meson.current_build_dir()),
     ],
)
test('test_database_exclude',
     test_database_exclude,
     env : [
         'G_TEST_SRCDIR=@0@'.format(meson.current_source_dir()),
         'G_TEST_BUILDDIR=@0@'.format(meson.current_build_dir()),
     ],
)
test('test_database_entry',
     test_database_entry,
     env : [
         'G_TEST_SRCDIR=@0@'.format(meson.current_source_dir()),
         'G_TEST_BUILDDIR=@0@'.format(meson.current_build_dir()),
     ],
)
test('test_array',
     test_array,
     env: [
       'G_TEST_SRCDIR=@0@'.format(meson.current_source_dir()),
       'G_TEST_BUILDDIR=@0@'.format(meson.current_build_dir()),
     ],
)
test('test_query',
     test_query,
     env: [
       'G_TEST_SRCDIR=@0@'.format(meson.current_source_dir()),
       'G_TEST_BUILDDIR=@0@'.format(meson.current_build_dir()),
     ],
)
test('test_size_utils',
     test_size_utils,
     env: [
       'G_TEST_SRCDIR=@0@'.format(meson.current_source_dir()),
       'G_TEST_BUILDDIR=@0@'.format(meson.current_build_dir()),
     ],
)
test('test_string_utils',
     test_string_utils,
     env: [
       'G_TEST_SRCDIR=@0@'.format(meson.current_source_dir()),
       'G_TEST_BUILDDIR=@0@'.format(meson.current_build_dir()),
     ],
)
test('test_time_utils',
     test_time_utils,
     env: [
       'G_TEST_SRCDIR=@0@'.format(meson.current_source_dir()),
       'G_TEST_BUILDDIR=@0@'.format(meson.current_build_dir()),
     ],
)
test('test_database_search_view',
     test_database_search_view,
     env : [
         'G_TEST_SRCDIR=@0@'.format(meson.current_source_dir()),
         'G_TEST_BUILDDIR=@0@'.format(meson.current_build_dir()),
     ],
     timeout : 120,
)
test('test_database_scan',
     test_database_scan,
     env : [
         'G_TEST_SRCDIR=@0@'.format(meson.current_source_dir()),
         'G_TEST_BUILDDIR=@0@'.format(meson.current_build_dir()),
     ],
     timeout : 180,
)
test('test_drives',
     test_drives,
     env : [
         'G_TEST_SRCDIR=@0@'.format(meson.current_source_dir()),
         'G_TEST_BUILDDIR=@0@'.format(meson.current_build_dir()),
     ],
)
test('test_query_everything',
     test_query_everything,
     env : [
         'G_TEST_SRCDIR=@0@'.format(meson.current_source_dir()),
         'G_TEST_BUILDDIR=@0@'.format(meson.current_build_dir()),
     ],
)
test('test_search_history',
     test_search_history,
     env : [
         'G_TEST_SRCDIR=@0@'.format(meson.current_source_dir()),
         'G_TEST_BUILDDIR=@0@'.format(meson.current_build_dir()),
     ],
)
test('test_thumbnails',
     test_thumbnails,
     env : [
         'G_TEST_SRCDIR=@0@'.format(meson.current_source_dir()),
         'G_TEST_BUILDDIR=@0@'.format(meson.current_build_dir()),
         'FSEARCH_EVERYTHING_JPEG_HELPER=@0@'.format(jpeg_helper.full_path()),
     ],
     depends : jpeg_helper,
     timeout : 120,
)
# the same without the JPEG helper, as on a system that can't run it
test('test_thumbnails_without_helper',
     test_thumbnails,
     env : [
         'G_TEST_SRCDIR=@0@'.format(meson.current_source_dir()),
         'G_TEST_BUILDDIR=@0@'.format(meson.current_build_dir()),
         'FSEARCH_EVERYTHING_JPEG_HELPER=/nonexistent/fsearch-everything-jpeg-helper',
     ],
     timeout : 120,
)
test('test_jpeg_helper',
     test_jpeg_helper,
     env : [
         'G_TEST_SRCDIR=@0@'.format(meson.current_source_dir()),
         'G_TEST_BUILDDIR=@0@'.format(meson.current_build_dir()),
         'FSEARCH_EVERYTHING_JPEG_HELPER=@0@'.format(jpeg_helper.full_path()),
     ],
     depends : jpeg_helper,
     timeout : 120,
)
test('test_migration',
     test_migration,
     env : [
         'G_TEST_SRCDIR=@0@'.format(meson.current_source_dir()),
         'G_TEST_BUILDDIR=@0@'.format(meson.current_build_dir()),
     ],
)
