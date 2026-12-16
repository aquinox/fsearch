/*
 * Thumbnails: RAW previews, the thumbnail cache, external thumbnailers and the background loader
 */

#include <gdk-pixbuf/gdk-pixbuf.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>
#include <utime.h>

#include <src/fsearch_thumbnail_cache.h>
#include <src/fsearch_thumbnail_loader.h>
#include <src/fsearch_thumbnail_utils.h>

// region Building test files

// A JPEG of `width` x `height`, left half `left` and right half `right` (0xRRGGBB)
static GBytes *
make_jpeg(int width, int height, uint32_t left, uint32_t right) {
    g_autoptr(GdkPixbuf) pixbuf = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, width, height);
    guint8 *pixels = gdk_pixbuf_get_pixels(pixbuf);
    const int stride = gdk_pixbuf_get_rowstride(pixbuf);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const uint32_t c = x < width / 2 ? left : right;
            guint8 *p = pixels + y * stride + x * 3;
            p[0] = c >> 16;
            p[1] = (c >> 8) & 0xFF;
            p[2] = c & 0xFF;
        }
    }
    gchar *buffer = NULL;
    gsize size = 0;
    g_assert_true(gdk_pixbuf_save_to_buffer(pixbuf, &buffer, &size, "jpeg", NULL, "quality", "95", NULL));
    return g_bytes_new_take(buffer, size);
}

// A minimal stand-in for the raw image data of a DNG: a lossless JPEG header, which libjpeg can't decode
static GBytes *
make_lossless_jpeg_header(void) {
    static const guint8 data[] = {0xFF, 0xD8, 0xFF, 0xC3, 0x00, 0x0B, 0x10, 0x0F, 0xA0, 0x0B, 0xB8, 0x01, 0x01, 0x11,
                                  0x00, 0xFF, 0xD9, 0x00, 0x00, 0x00};
    return g_bytes_new_static(data, sizeof(data));
}

typedef struct {
    bool big_endian;
    GByteArray *data;
} TiffWriter;

static void
put16(TiffWriter *w, guint off, uint16_t v) {
    guint8 *p = w->data->data + off;
    if (w->big_endian) {
        p[0] = v >> 8;
        p[1] = v & 0xFF;
    }
    else {
        p[0] = v & 0xFF;
        p[1] = v >> 8;
    }
}

static void
put32(TiffWriter *w, guint off, uint32_t v) {
    guint8 *p = w->data->data + off;
    if (w->big_endian) {
        p[0] = v >> 24;
        p[1] = (v >> 16) & 0xFF;
        p[2] = (v >> 8) & 0xFF;
        p[3] = v & 0xFF;
    }
    else {
        p[0] = v & 0xFF;
        p[1] = (v >> 8) & 0xFF;
        p[2] = (v >> 16) & 0xFF;
        p[3] = v >> 24;
    }
}

static guint
append(TiffWriter *w, const void *data, guint len) {
    // keep everything word aligned like real files
    if (w->data->len % 2) {
        g_byte_array_append(w->data, (const guint8 *)"\0", 1);
    }
    const guint off = w->data->len;
    g_byte_array_append(w->data, data, len);
    return off;
}

static guint
append_bytes(TiffWriter *w, GBytes *bytes) {
    gsize len = 0;
    const void *data = g_bytes_get_data(bytes, &len);
    return append(w, data, (guint)len);
}

typedef struct {
    uint16_t tag;
    uint16_t type;
    uint32_t count;
    uint32_t value; // value (SHORT/LONG, count 1) or offset
} Entry;

// Writes an IFD; returns its offset. `next_ifd_pos` receives the position of its next-IFD pointer.
static guint
write_ifd(TiffWriter *w, const Entry *entries, guint num_entries, guint *next_ifd_pos) {
    const guint size = 2 + num_entries * 12 + 4;
    g_autofree guint8 *zeros = g_malloc0(size);
    const guint off = append(w, zeros, size);
    put16(w, off, num_entries);
    for (guint i = 0; i < num_entries; ++i) {
        const guint e = off + 2 + i * 12;
        put16(w, e, entries[i].tag);
        put16(w, e + 2, entries[i].type);
        put32(w, e + 4, entries[i].count);
        if (entries[i].type == 3 && entries[i].count == 1) {
            put16(w, e + 8, (uint16_t)entries[i].value);
        }
        else {
            put32(w, e + 8, entries[i].value);
        }
    }
    if (next_ifd_pos) {
        *next_ifd_pos = off + 2 + num_entries * 12;
    }
    return off;
}

static TiffWriter *
tiff_writer_new(bool big_endian) {
    TiffWriter *w = g_new0(TiffWriter, 1);
    w->big_endian = big_endian;
    w->data = g_byte_array_new();
    const guint8 header[8] = {0};
    g_byte_array_append(w->data, header, 8);
    w->data->data[0] = w->data->data[1] = big_endian ? 'M' : 'I';
    put16(w, 2, 42);
    return w;
}

static char *
save_tiff(TiffWriter *w, const char *dir, const char *name) {
    char *path = g_build_filename(dir, name, NULL);
    g_assert_true(g_file_set_contents(path, (const char *)w->data->data, w->data->len, NULL));
    g_byte_array_unref(w->data);
    g_free(w);
    return path;
}

// Like a Sony ARW: preview JPEG in IFD0, thumbnail in IFD1, raw data in a SubIFD, orientation 6 (turned right)
static char *
make_arw(const char *dir) {
    TiffWriter *w = tiff_writer_new(false);
    g_autoptr(GBytes) preview = make_jpeg(400, 300, 0xFF0000, 0x0000FF);
    g_autoptr(GBytes) thumbnail = make_jpeg(160, 120, 0x00FF00, 0x00FF00);
    g_autoptr(GBytes) raw = make_lossless_jpeg_header();
    const guint preview_off = append_bytes(w, preview);
    const guint thumbnail_off = append_bytes(w, thumbnail);
    const guint raw_off = append_bytes(w, raw);

    const Entry raw_entries[] = {
        {0x00FE, 4, 1, 0},
        {0x0103, 3, 1, 7},
        {0x0106, 3, 1, 32803},
        {0x0111, 4, 1, raw_off},
        {0x0117, 4, 1, (uint32_t)g_bytes_get_size(raw)},
    };
    const guint raw_ifd = write_ifd(w, raw_entries, G_N_ELEMENTS(raw_entries), NULL);

    guint ifd0_next = 0;
    const Entry ifd0_entries[] = {
        {0x0112, 3, 1, 6},
        {0x014A, 4, 1, raw_ifd},
        {0x0201, 4, 1, preview_off},
        {0x0202, 4, 1, (uint32_t)g_bytes_get_size(preview)},
    };
    const guint ifd0 = write_ifd(w, ifd0_entries, G_N_ELEMENTS(ifd0_entries), &ifd0_next);
    const Entry ifd1_entries[] = {
        {0x0201, 4, 1, thumbnail_off},
        {0x0202, 4, 1, (uint32_t)g_bytes_get_size(thumbnail)},
    };
    const guint ifd1 = write_ifd(w, ifd1_entries, G_N_ELEMENTS(ifd1_entries), NULL);
    put32(w, ifd0_next, ifd1);
    put32(w, 4, ifd0);
    return save_tiff(w, dir, "photo.ARW");
}

// Like a DNG (big endian here): an uncompressed 256x171 thumbnail in IFD0, the raw data and a 1024x683 JPEG
// preview in SubIFDs
static char *
make_dng(const char *dir) {
    TiffWriter *w = tiff_writer_new(true);
    const int tw = 256;
    const int th = 171;
    g_autofree guint8 *rgb = g_malloc(tw * th * 3);
    for (int i = 0; i < tw * th; ++i) {
        rgb[i * 3] = 0x10;
        rgb[i * 3 + 1] = 0xC0;
        rgb[i * 3 + 2] = 0x20;
    }
    const guint rgb_off = append(w, rgb, tw * th * 3);
    const uint16_t bps_values[3] = {GUINT16_TO_BE(8), GUINT16_TO_BE(8), GUINT16_TO_BE(8)};
    const guint bps_off = append(w, bps_values, sizeof(bps_values));
    g_autoptr(GBytes) raw = make_lossless_jpeg_header();
    const guint raw_off = append_bytes(w, raw);
    g_autoptr(GBytes) preview = make_jpeg(1024, 683, 0xFFFF00, 0x00FFFF);
    const guint preview_off = append_bytes(w, preview);

    const Entry raw_entries[] = {
        {0x00FE, 4, 1, 0},
        {0x0100, 4, 1, 6000},
        {0x0101, 4, 1, 4000},
        {0x0103, 3, 1, 7},
        {0x0106, 3, 1, 32803},
        {0x0111, 4, 1, raw_off},
        {0x0117, 4, 1, (uint32_t)g_bytes_get_size(raw)},
    };
    const guint raw_ifd = write_ifd(w, raw_entries, G_N_ELEMENTS(raw_entries), NULL);
    const Entry preview_entries[] = {
        {0x00FE, 4, 1, 1},
        {0x0100, 4, 1, 1024},
        {0x0101, 4, 1, 683},
        {0x0103, 3, 1, 7},
        {0x0106, 3, 1, 6},
        {0x0111, 4, 1, preview_off},
        {0x0117, 4, 1, (uint32_t)g_bytes_get_size(preview)},
    };
    const guint preview_ifd = write_ifd(w, preview_entries, G_N_ELEMENTS(preview_entries), NULL);
    const uint32_t sub_ifds[2] = {GUINT32_TO_BE(raw_ifd), GUINT32_TO_BE(preview_ifd)};
    const guint sub_ifds_off = append(w, sub_ifds, sizeof(sub_ifds));

    const Entry ifd0_entries[] = {
        {0x00FE, 4, 1, 1},
        {0x0100, 4, 1, tw},
        {0x0101, 4, 1, th},
        {0x0102, 3, 3, bps_off},
        {0x0103, 3, 1, 1},
        {0x0106, 3, 1, 2},
        {0x0111, 4, 1, rgb_off},
        {0x0115, 3, 1, 3},
        {0x0117, 4, 1, tw * th * 3},
        {0x014A, 4, 2, sub_ifds_off},
    };
    const guint ifd0 = write_ifd(w, ifd0_entries, G_N_ELEMENTS(ifd0_entries), NULL);
    put32(w, 4, ifd0);
    return save_tiff(w, dir, "drone.dng");
}

static char *
make_raf(const char *dir) {
    g_autoptr(GBytes) preview = make_jpeg(640, 480, 0xFF00FF, 0xFF00FF);
    g_autoptr(GByteArray) data = g_byte_array_new();
    guint8 header[160] = {0};
    memcpy(header, "FUJIFILMCCD-RAW 0201FF383501", 28);
    const uint32_t off = sizeof(header);
    const uint32_t len = (uint32_t)g_bytes_get_size(preview);
    const uint32_t be_off = GUINT32_TO_BE(off);
    const uint32_t be_len = GUINT32_TO_BE(len);
    memcpy(header + 84, &be_off, 4);
    memcpy(header + 88, &be_len, 4);
    g_byte_array_append(data, header, sizeof(header));
    g_byte_array_append(data, g_bytes_get_data(preview, NULL), len);
    char *path = g_build_filename(dir, "fuji.RAF", NULL);
    g_assert_true(g_file_set_contents(path, (const char *)data->data, data->len, NULL));
    return path;
}

static void
assert_color(GdkPixbuf *pixbuf, int x, int y, uint32_t expected) {
    const guint8 *p = gdk_pixbuf_read_pixels(pixbuf) + y * gdk_pixbuf_get_rowstride(pixbuf)
                    + x * gdk_pixbuf_get_n_channels(pixbuf);
    const int er = expected >> 16;
    const int eg = (expected >> 8) & 0xFF;
    const int eb = expected & 0xFF;
    if (ABS(p[0] - er) > 40 || ABS(p[1] - eg) > 40 || ABS(p[2] - eb) > 40) {
        g_error("pixel %d,%d is %02x%02x%02x, expected %06x", x, y, p[0], p[1], p[2], expected);
    }
}

// endregion

static void
test_names(void) {
    g_assert_cmpint(fsearch_thumbnail_size_for_pixels(96), ==, 128);
    g_assert_cmpint(fsearch_thumbnail_size_for_pixels(160), ==, 256);
    g_assert_cmpint(fsearch_thumbnail_size_for_pixels(384), ==, 512);
    g_assert_cmpint(fsearch_thumbnail_size_for_pixels(900), ==, 1024);
    g_assert_cmpstr(fsearch_thumbnail_size_get_folder_name(256), ==, "large");
    // the example of the freedesktop.org thumbnail specification
    g_autofree char *name = fsearch_thumbnail_get_file_name("file:///home/jens/photos/me.png");
    g_assert_cmpstr(name, ==, "c6ee772d9e49320e97ec29a7eb5b1697.png");
    g_assert_true(fsearch_thumbnail_is_raw_extension("ARW"));
    g_assert_true(fsearch_thumbnail_is_raw_extension("dng"));
    g_assert_false(fsearch_thumbnail_is_raw_extension("jpg"));
    g_assert_false(fsearch_thumbnail_is_raw_extension(NULL));

    g_autofree char *insv = fsearch_thumbnail_guess_mime_type("VID_20250101_120000_00_001.insv");
    g_assert_cmpstr(insv, ==, "video/mp4");
    g_autofree char *jpg = fsearch_thumbnail_guess_mime_type("IMG_0001.JPG");
    g_assert_cmpstr(jpg, ==, "image/jpeg");
}

static void
test_raw_previews(void) {
    g_autofree char *dir = g_dir_make_tmp("fsearch_raw_XXXXXX", NULL);

    // ARW: for a small thumbnail the 160x120 one is enough; it's turned, like the photo
    g_autofree char *arw = make_arw(dir);
    g_autoptr(GError) error = NULL;
    g_autoptr(GdkPixbuf) small = fsearch_thumbnail_load_raw_preview(arw, 128, &error);
    g_assert_no_error(error);
    g_assert_cmpint(gdk_pixbuf_get_width(small), ==, 96);
    g_assert_cmpint(gdk_pixbuf_get_height(small), ==, 128);
    assert_color(small, 48, 64, 0x00FF00);
    // for a bigger one the 400x300 preview, scaled down to 256 and turned right: the left half ends up on top
    g_autoptr(GdkPixbuf) big = fsearch_thumbnail_load_raw_preview(arw, 256, &error);
    g_assert_no_error(error);
    g_assert_cmpint(gdk_pixbuf_get_width(big), ==, 192);
    g_assert_cmpint(gdk_pixbuf_get_height(big), ==, 256);
    assert_color(big, 96, 20, 0xFF0000);
    assert_color(big, 96, 236, 0x0000FF);

    // DNG: the uncompressed thumbnail for small sizes, the JPEG preview for big ones, never the raw data
    g_autofree char *dng = make_dng(dir);
    g_autoptr(GdkPixbuf) dng_small = fsearch_thumbnail_load_raw_preview(dng, 128, &error);
    g_assert_no_error(error);
    g_assert_cmpint(gdk_pixbuf_get_width(dng_small), ==, 128);
    g_assert_cmpint(gdk_pixbuf_get_height(dng_small), ==, 86);
    assert_color(dng_small, 64, 40, 0x10C020);
    g_autoptr(GdkPixbuf) dng_big = fsearch_thumbnail_load_raw_preview(dng, 512, &error);
    g_assert_no_error(error);
    g_assert_cmpint(gdk_pixbuf_get_width(dng_big), ==, 512);
    g_assert_cmpint(gdk_pixbuf_get_height(dng_big), ==, 342);
    assert_color(dng_big, 100, 170, 0xFFFF00);
    assert_color(dng_big, 400, 170, 0x00FFFF);

    // RAF
    g_autofree char *raf = make_raf(dir);
    g_autoptr(GdkPixbuf) fuji = fsearch_thumbnail_load_raw_preview(raf, 256, &error);
    g_assert_no_error(error);
    g_assert_cmpint(gdk_pixbuf_get_width(fuji), ==, 256);
    g_assert_cmpint(gdk_pixbuf_get_height(fuji), ==, 192);

    // garbage, truncated and empty files fail without crashing
    g_autofree char *garbage = g_build_filename(dir, "garbage.nef", NULL);
    g_assert_true(g_file_set_contents(garbage, "II*\0\x08\0\0\0\xff\xff", 10, NULL));
    g_autoptr(GError) garbage_error = NULL;
    g_assert_null(fsearch_thumbnail_load_raw_preview(garbage, 128, &garbage_error));
    g_assert_nonnull(garbage_error);
    g_autofree char *arw_data = NULL;
    gsize arw_len = 0;
    g_assert_true(g_file_get_contents(arw, &arw_data, &arw_len, NULL));
    for (gsize cut = 0; cut < arw_len; cut += 97) {
        g_autofree char *truncated = g_build_filename(dir, "cut.arw", NULL);
        g_assert_true(g_file_set_contents(truncated, arw_data, (gssize)cut, NULL));
        g_autoptr(GdkPixbuf) pixbuf = fsearch_thumbnail_load_raw_preview(truncated, 128, NULL);
        (void)pixbuf;
        g_unlink(truncated);
    }
    g_autoptr(GError) missing_error = NULL;
    g_assert_null(fsearch_thumbnail_load_raw_preview("/nonexistent/file.dng", 128, &missing_error));
    g_assert_error(missing_error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);

    g_unlink(arw);
    g_unlink(dng);
    g_unlink(raf);
    g_unlink(garbage);
    g_rmdir(dir);
}

static void
test_images(void) {
    g_autofree char *dir = g_dir_make_tmp("fsearch_img_XXXXXX", NULL);
    g_autoptr(GBytes) jpeg = make_jpeg(3000, 2000, 0xFF0000, 0x0000FF);
    g_autofree char *jpeg_path = g_build_filename(dir, "big.jpg", NULL);
    g_assert_true(g_file_set_contents(jpeg_path, g_bytes_get_data(jpeg, NULL), (gssize)g_bytes_get_size(jpeg), NULL));
    g_autoptr(GError) error = NULL;
    g_autoptr(GdkPixbuf) thumb = fsearch_thumbnail_load_image(jpeg_path, 256, &error);
    g_assert_no_error(error);
    g_assert_cmpint(gdk_pixbuf_get_width(thumb), ==, 256);
    g_assert_cmpint(gdk_pixbuf_get_height(thumb), ==, 171);

    // small images aren't scaled up
    g_autoptr(GdkPixbuf) icon = gdk_pixbuf_new(GDK_COLORSPACE_RGB, TRUE, 8, 32, 16);
    gdk_pixbuf_fill(icon, 0x336699FF);
    g_autofree char *png_path = g_build_filename(dir, "icon.png", NULL);
    g_assert_true(gdk_pixbuf_save(icon, png_path, "png", NULL, NULL));
    g_autoptr(GdkPixbuf) icon_thumb = fsearch_thumbnail_load_image(png_path, 256, &error);
    g_assert_no_error(error);
    g_assert_cmpint(gdk_pixbuf_get_width(icon_thumb), ==, 32);

    g_autofree char *text_path = g_build_filename(dir, "not_an_image.png", NULL);
    g_assert_true(g_file_set_contents(text_path, "hello", -1, NULL));
    g_autoptr(GError) text_error = NULL;
    g_assert_null(fsearch_thumbnail_load_image(text_path, 256, &text_error));
    g_assert_nonnull(text_error);

    g_unlink(jpeg_path);
    g_unlink(png_path);
    g_unlink(text_path);
    g_rmdir(dir);
}

static void
test_cache_files(void) {
    g_autofree char *dir = g_dir_make_tmp("fsearch_cache_XXXXXX", NULL);
    const char *uri = "file:///photos/a%20b.jpg";
    g_autofree char *path = fsearch_thumbnail_cache_get_path(dir, 256, uri);
    g_autofree char *expected_name = fsearch_thumbnail_get_file_name(uri);
    g_autofree char *expected = g_build_filename(dir, "large", expected_name, NULL);
    g_assert_cmpstr(path, ==, expected);

    g_autoptr(GdkPixbuf) pixbuf = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, 20, 10);
    gdk_pixbuf_fill(pixbuf, 0xFF0000FF);
    g_autoptr(GError) error = NULL;
    g_assert_true(fsearch_thumbnail_file_save(pixbuf, path, uri, 1700000000, &error));
    g_assert_no_error(error);
    GStatBuf st;
    g_assert_cmpint(g_stat(path, &st), ==, 0);
    g_assert_cmpint(st.st_mode & 0777, ==, 0600);

    g_autoptr(GdkPixbuf) loaded = fsearch_thumbnail_file_load(path, uri, 1700000000);
    g_assert_nonnull(loaded);
    g_assert_cmpint(gdk_pixbuf_get_width(loaded), ==, 20);
    // a changed file or another file: no match
    g_assert_null(fsearch_thumbnail_file_load(path, uri, 1700000001));
    g_assert_null(fsearch_thumbnail_file_load(path, "file:///photos/other.jpg", 1700000000));

    // usage, unused thumbnails and clearing
    g_autofree char *fail_path = fsearch_thumbnail_cache_get_fail_path(dir, uri);
    g_assert_true(fsearch_thumbnail_file_save(pixbuf, fail_path, uri, 1, NULL));
    g_autofree char *old_path = fsearch_thumbnail_cache_get_path(dir, 128, "file:///old.jpg");
    g_assert_true(fsearch_thumbnail_file_save(pixbuf, old_path, "file:///old.jpg", 1, NULL));
    const int64_t now = g_get_real_time() / G_USEC_PER_SEC;
    struct utimbuf times = {.actime = now - 40 * 24 * 3600, .modtime = now - 40 * 24 * 3600};
    g_assert_cmpint(utime(old_path, &times), ==, 0);
    // something else in the cache folder is left alone
    g_autofree char *other = g_build_filename(dir, "keep.txt", NULL);
    g_assert_true(g_file_set_contents(other, "x", -1, NULL));

    guint num_files = 0;
    g_assert_cmpuint(fsearch_thumbnail_cache_get_disk_usage(dir, &num_files), >, 0);
    g_assert_cmpuint(num_files, ==, 3);
    g_assert_cmpuint(fsearch_thumbnail_cache_remove_unused(dir, 30 * 24 * 3600, now), ==, 1);
    g_assert_false(g_file_test(old_path, G_FILE_TEST_EXISTS));
    g_assert_true(g_file_test(path, G_FILE_TEST_EXISTS));

    // using a thumbnail keeps it
    g_assert_cmpint(utime(path, &times), ==, 0);
    fsearch_thumbnail_cache_mark_used(path);
    g_assert_cmpuint(fsearch_thumbnail_cache_remove_unused(dir, 30 * 24 * 3600, now), ==, 0);

    g_assert_cmpuint(fsearch_thumbnail_cache_clear(dir), ==, 2);
    g_assert_cmpuint(fsearch_thumbnail_cache_get_disk_usage(dir, &num_files), ==, 0);
    g_assert_true(g_file_test(other, G_FILE_TEST_EXISTS));

    g_unlink(other);
    const char *folders[] = {"normal", "large", "fail"};
    for (guint i = 0; i < G_N_ELEMENTS(folders); ++i) {
        g_autofree char *folder = g_build_filename(dir, folders[i], NULL);
        g_rmdir(folder);
    }
    g_assert_cmpint(g_rmdir(dir), ==, 0);
}

static void
test_thumbnailers(void) {
    g_autofree char *dir = g_dir_make_tmp("fsearch_thumbnailers_XXXXXX", NULL);
    g_autofree char *thumbnailers_dir = g_build_filename(dir, "thumbnailers", NULL);
    g_assert_cmpint(g_mkdir(thumbnailers_dir, 0700), ==, 0);

    g_autoptr(GdkPixbuf) source = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, 640, 360);
    gdk_pixbuf_fill(source, 0x00FF00FF);
    g_autofree char *source_path = g_build_filename(dir, "frame.png", NULL);
    g_assert_true(gdk_pixbuf_save(source, source_path, "png", NULL, NULL));

    g_autofree char *good = g_strdup_printf("[Thumbnailer Entry]\n"
                                            "Exec=/bin/sh -c 'test -f \"$1\" && test \"$2\" = 256 && cp %s \"$0\"' %%o %%i %%s\n"
                                            "MimeType=application/x-fsearch-test;\n",
                                            source_path);
    g_autofree char *good_path = g_build_filename(thumbnailers_dir, "good.thumbnailer", NULL);
    g_assert_true(g_file_set_contents(good_path, good, -1, NULL));
    g_autofree char *slow_path = g_build_filename(thumbnailers_dir, "slow.thumbnailer", NULL);
    g_assert_true(g_file_set_contents(slow_path,
                                      "[Thumbnailer Entry]\nExec=/bin/sleep 10\nMimeType=application/x-fsearch-slow;\n",
                                      -1,
                                      NULL));
    g_autofree char *missing_path = g_build_filename(thumbnailers_dir, "missing.thumbnailer", NULL);
    g_assert_true(g_file_set_contents(missing_path,
                                      "[Thumbnailer Entry]\nTryExec=/nonexistent/thumbnailer\nExec=x %o\n"
                                      "MimeType=application/x-fsearch-missing;\n",
                                      -1,
                                      NULL));

    g_autoptr(FsearchThumbnailers) thumbnailers = fsearch_thumbnailers_new(dir);
    g_assert_true(fsearch_thumbnailers_can_thumbnail(thumbnailers, "application/x-fsearch-test"));
    g_assert_false(fsearch_thumbnailers_can_thumbnail(thumbnailers, "application/x-fsearch-missing"));
    g_assert_false(fsearch_thumbnailers_can_thumbnail(thumbnailers, "application/x-fsearch-unknown"));

    g_autoptr(GError) error = NULL;
    g_autoptr(GdkPixbuf) result = fsearch_thumbnailers_run(thumbnailers,
                                                           "application/x-fsearch-test",
                                                           source_path,
                                                           256,
                                                           5000,
                                                           &error);
    g_assert_no_error(error);
    g_assert_cmpint(gdk_pixbuf_get_width(result), ==, 256);
    g_assert_cmpint(gdk_pixbuf_get_height(result), ==, 144);

    const int64_t start = g_get_monotonic_time();
    g_autoptr(GError) slow_error = NULL;
    g_assert_null(
        fsearch_thumbnailers_run(thumbnailers, "application/x-fsearch-slow", source_path, 256, 300, &slow_error));
    g_assert_error(slow_error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT);
    g_assert_cmpint(g_get_monotonic_time() - start, <, 3 * G_USEC_PER_SEC);

    g_unlink(good_path);
    g_unlink(slow_path);
    g_unlink(missing_path);
    g_unlink(source_path);
    g_rmdir(thumbnailers_dir);
    g_rmdir(dir);
}

typedef struct {
    GMainLoop *loop;
    guint num_ready;
} ReadyData;

static void
on_ready(gpointer user_data) {
    ReadyData *data = user_data;
    data->num_ready++;
    g_main_loop_quit(data->loop);
}

static gboolean
on_timeout(gpointer user_data) {
    g_error("timed out waiting for thumbnails");
    return G_SOURCE_REMOVE;
}

static void
wait_for_thumbnails(ReadyData *data) {
    const guint timeout_id = g_timeout_add_seconds(20, on_timeout, NULL);
    g_main_loop_run(data->loop);
    g_source_remove(timeout_id);
}

static void
test_loader(void) {
    g_autofree char *dir = g_dir_make_tmp("fsearch_loader_XXXXXX", NULL);
    g_autofree char *cache_dir = g_build_filename(dir, "cache", NULL);
    g_autoptr(GBytes) jpeg = make_jpeg(1200, 800, 0xFF0000, 0x0000FF);
    g_autofree char *photo = g_build_filename(dir, "photo one.jpg", NULL);
    g_assert_true(g_file_set_contents(photo, g_bytes_get_data(jpeg, NULL), (gssize)g_bytes_get_size(jpeg), NULL));
    g_autofree char *arw = make_arw(dir);
    g_autofree char *text = g_build_filename(dir, "notes.txt", NULL);
    g_assert_true(g_file_set_contents(text, "hi", -1, NULL));
    GStatBuf st;
    g_assert_cmpint(g_stat(photo, &st), ==, 0);
    const int64_t mtime = st.st_mtime;

    ReadyData data = {.loop = g_main_loop_new(NULL, FALSE)};
    FsearchThumbnailLoader *loader = fsearch_thumbnail_loader_new(cache_dir, NULL, on_ready, &data);

    cairo_surface_t *surface = NULL;
    g_assert_cmpint(fsearch_thumbnail_loader_lookup(loader, photo, mtime, 200, &surface),
                    ==,
                    FSEARCH_THUMBNAIL_STATE_NOT_READY);
    // files without thumbnails are known right away
    fsearch_thumbnail_loader_request(loader, text, mtime, 200);
    g_assert_cmpint(fsearch_thumbnail_loader_lookup(loader, text, mtime, 200, &surface),
                    ==,
                    FSEARCH_THUMBNAIL_STATE_NONE);

    fsearch_thumbnail_loader_request(loader, photo, mtime, 200);
    fsearch_thumbnail_loader_request(loader, arw, mtime, 200);
    fsearch_thumbnail_loader_commit(loader);
    while (fsearch_thumbnail_loader_lookup(loader, photo, mtime, 200, NULL) == FSEARCH_THUMBNAIL_STATE_NOT_READY
           || fsearch_thumbnail_loader_lookup(loader, arw, mtime, 200, NULL) == FSEARCH_THUMBNAIL_STATE_NOT_READY) {
        wait_for_thumbnails(&data);
    }
    g_assert_cmpint(fsearch_thumbnail_loader_lookup(loader, photo, mtime, 200, &surface),
                    ==,
                    FSEARCH_THUMBNAIL_STATE_READY);
    g_assert_cmpint(cairo_image_surface_get_width(surface), ==, 200);
    // via the 256x171 thumbnail on disk
    g_assert_cmpint(cairo_image_surface_get_height(surface), ==, 134);
    // RAW previews get scaled up to the size asked for; this one is turned
    g_assert_cmpint(fsearch_thumbnail_loader_lookup(loader, arw, mtime, 200, &surface),
                    ==,
                    FSEARCH_THUMBNAIL_STATE_READY);
    g_assert_cmpint(cairo_image_surface_get_width(surface), ==, 150);
    g_assert_cmpint(cairo_image_surface_get_height(surface), ==, 200);

    // stored on disk at the next size of the spec
    g_autofree char *uri = g_filename_to_uri(photo, NULL, NULL);
    g_autofree char *cached = fsearch_thumbnail_cache_get_path(cache_dir, 256, uri);
    g_autoptr(GdkPixbuf) cached_pixbuf = fsearch_thumbnail_file_load(cached, uri, mtime);
    g_assert_nonnull(cached_pixbuf);
    g_assert_cmpint(gdk_pixbuf_get_width(cached_pixbuf), ==, 256);

    // a new loader (e.g. after a restart) takes it from the disk, even with the photo gone
    fsearch_thumbnail_loader_free(loader);
    g_unlink(photo);
    loader = fsearch_thumbnail_loader_new(cache_dir, NULL, on_ready, &data);
    fsearch_thumbnail_loader_request(loader, photo, mtime, 100);
    fsearch_thumbnail_loader_commit(loader);
    wait_for_thumbnails(&data);
    g_assert_cmpint(fsearch_thumbnail_loader_lookup(loader, photo, mtime, 100, &surface),
                    ==,
                    FSEARCH_THUMBNAIL_STATE_READY);
    g_assert_cmpint(cairo_image_surface_get_width(surface), ==, 100);
    // a different modification time means the file changed: not ready
    g_assert_cmpint(fsearch_thumbnail_loader_lookup(loader, photo, mtime + 5, 100, &surface),
                    ==,
                    FSEARCH_THUMBNAIL_STATE_NOT_READY);

    // a broken picture: no thumbnail, and that's remembered on disk
    g_autofree char *broken = g_build_filename(dir, "broken.jpg", NULL);
    g_assert_true(g_file_set_contents(broken, "not a jpeg", -1, NULL));
    fsearch_thumbnail_loader_request(loader, broken, 42, 100);
    fsearch_thumbnail_loader_commit(loader);
    while (fsearch_thumbnail_loader_lookup(loader, broken, 42, 100, NULL) == FSEARCH_THUMBNAIL_STATE_NOT_READY) {
        wait_for_thumbnails(&data);
    }
    g_assert_cmpint(fsearch_thumbnail_loader_lookup(loader, broken, 42, 100, NULL), ==, FSEARCH_THUMBNAIL_STATE_NONE);
    g_autofree char *broken_uri = g_filename_to_uri(broken, NULL, NULL);
    g_autofree char *fail_path = fsearch_thumbnail_cache_get_fail_path(cache_dir, broken_uri);
    g_assert_true(g_file_test(fail_path, G_FILE_TEST_EXISTS));

    // requests that are replaced before they start are dropped; freeing with work queued is fine
    for (int i = 0; i < 50; ++i) {
        g_autofree char *name = g_strdup_printf("%s/missing_%d.jpg", dir, i);
        fsearch_thumbnail_loader_request(loader, name, 1, 64);
    }
    fsearch_thumbnail_loader_commit(loader);
    fsearch_thumbnail_loader_commit(loader);
    fsearch_thumbnail_loader_clear(loader);
    fsearch_thumbnail_loader_free(loader);
    // let finished background work run into the freed loader
    for (int i = 0; i < 20; ++i) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(10 * 1000);
    }
    g_main_loop_unref(data.loop);

    fsearch_thumbnail_cache_clear(cache_dir);
    const char *folders[] = {"normal", "large", "fail"};
    for (guint i = 0; i < G_N_ELEMENTS(folders); ++i) {
        g_autofree char *folder = g_build_filename(cache_dir, folders[i], NULL);
        g_rmdir(folder);
    }
    g_rmdir(cache_dir);
    g_unlink(arw);
    g_unlink(text);
    g_unlink(broken);
    g_assert_cmpint(g_rmdir(dir), ==, 0);
}

int
main(int argc, char *argv[]) {
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/FSearch/thumbnails/names", test_names);
    g_test_add_func("/FSearch/thumbnails/raw_previews", test_raw_previews);
    g_test_add_func("/FSearch/thumbnails/images", test_images);
    g_test_add_func("/FSearch/thumbnails/cache_files", test_cache_files);
    g_test_add_func("/FSearch/thumbnails/thumbnailers", test_thumbnailers);
    g_test_add_func("/FSearch/thumbnails/loader", test_loader);
    return g_test_run();
}
