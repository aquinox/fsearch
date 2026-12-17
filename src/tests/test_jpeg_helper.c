/*
 * The JPEG helper: decoding at a reduced size, orientation, colour spaces, damaged and hostile files, and its sandbox
 */

#include <gdk-pixbuf/gdk-pixbuf.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <jpeglib.h>

#include <src/fsearch_jpeg_decoder.h>
#include <src/fsearch_jpeg_helper_protocol.h>
#include <src/fsearch_thumbnail_utils.h>

// region Test files

#define RED 0xFF0000
#define BLUE 0x0000FF

typedef enum {
    KIND_RGB,
    KIND_GREY,
    // inverted, with an Adobe marker, the way Photoshop writes CMYK
    KIND_CMYK,
} Kind;

typedef struct {
    int width;
    int height;
    Kind kind;
    bool progressive;
    int orientation; // > 0 adds an Exif segment
    bool big_endian_exif;
} JpegSpec;

static GByteArray *
make_exif(int orientation, bool big_endian) {
    GByteArray *exif = g_byte_array_new();
    g_byte_array_append(exif, (const guint8 *)"Exif\0\0", 6);
    const guint8 le[] = {'I', 'I', 42, 0, 8, 0, 0, 0, 1, 0, 0x12, 0x01, 3, 0, 1, 0, 0, 0, (guint8)orientation, 0, 0, 0, 0, 0, 0, 0};
    const guint8 be[] = {'M', 'M', 0, 42, 0, 0, 0, 8, 0, 1, 0x01, 0x12, 0, 3, 0, 0, 0, 1, 0, (guint8)orientation, 0, 0, 0, 0, 0, 0};
    g_byte_array_append(exif, big_endian ? be : le, sizeof(le));
    return exif;
}

// Left half red, right half blue (grey: dark and light)
static GBytes *
make_jpeg(const JpegSpec *spec) {
    struct jpeg_compress_struct cinfo;
    struct jpeg_error_mgr jerr;
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_compress(&cinfo);
    unsigned char *buffer = NULL;
    unsigned long size = 0;
    jpeg_mem_dest(&cinfo, &buffer, &size);
    const int components = spec->kind == KIND_GREY ? 1 : spec->kind == KIND_RGB ? 3 : 4;
    cinfo.image_width = spec->width;
    cinfo.image_height = spec->height;
    cinfo.input_components = components;
    cinfo.in_color_space = spec->kind == KIND_GREY ? JCS_GRAYSCALE : spec->kind == KIND_RGB ? JCS_RGB : JCS_CMYK;
    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, 95, TRUE);
    if (spec->progressive) {
        jpeg_simple_progression(&cinfo);
    }
    jpeg_start_compress(&cinfo, TRUE);
    if (spec->orientation > 0) {
        g_autoptr(GByteArray) exif = make_exif(spec->orientation, spec->big_endian_exif);
        jpeg_write_marker(&cinfo, JPEG_APP0 + 1, exif->data, exif->len);
    }
    g_autofree guint8 *row = g_malloc((gsize)spec->width * components);
    while (cinfo.next_scanline < cinfo.image_height) {
        for (int x = 0; x < spec->width; ++x) {
            const bool left = x < spec->width / 2;
            guint8 *p = row + (gsize)x * components;
            switch (spec->kind) {
            case KIND_RGB:
                p[0] = left ? 255 : 0;
                p[1] = 0;
                p[2] = left ? 0 : 255;
                break;
            case KIND_GREY:
                p[0] = left ? 0x40 : 0xC0;
                break;
            case KIND_CMYK:
                // red is M + Y, blue is C + M; stored inverted
                p[0] = left ? 255 : 0;
                p[1] = 0;
                p[2] = left ? 0 : 255;
                p[3] = 255;
                break;
            }
        }
        JSAMPROW rows[] = {row};
        jpeg_write_scanlines(&cinfo, rows, 1);
    }
    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);
    GBytes *bytes = g_bytes_new(buffer, size);
    free(buffer);
    return bytes;
}

static void
assert_color(GdkPixbuf *pixbuf, int x, int y, uint32_t expected) {
    g_assert_cmpint(x, <, gdk_pixbuf_get_width(pixbuf));
    g_assert_cmpint(y, <, gdk_pixbuf_get_height(pixbuf));
    const guint8 *p = gdk_pixbuf_read_pixels(pixbuf) + y * gdk_pixbuf_get_rowstride(pixbuf)
                    + x * gdk_pixbuf_get_n_channels(pixbuf);
    const int er = expected >> 16;
    const int eg = (expected >> 8) & 0xFF;
    const int eb = expected & 0xFF;
    if (ABS(p[0] - er) > 40 || ABS(p[1] - eg) > 40 || ABS(p[2] - eb) > 40) {
        g_error("pixel %d,%d is %02x%02x%02x, expected %06x", x, y, p[0], p[1], p[2], expected);
    }
}

static GdkPixbuf *
decode_ok(GBytes *jpeg, int size, int *orientation) {
    g_autoptr(GError) error = NULL;
    GdkPixbuf *pixbuf = NULL;
    const FsearchJpegDecodeResult result = fsearch_jpeg_decode(g_bytes_get_data(jpeg, NULL),
                                                               g_bytes_get_size(jpeg),
                                                               size,
                                                               &pixbuf,
                                                               orientation,
                                                               &error);
    g_assert_no_error(error);
    g_assert_cmpint(result, ==, FSEARCH_JPEG_DECODE_OK);
    g_assert_nonnull(pixbuf);
    return pixbuf;
}

// A copy of a JPEG with other dimensions in its frame header
static guint8 *
patch_size(const guint8 *data, gsize length, int width, int height) {
    guint8 *copy = g_memdup2(data, length);
    for (gsize i = 2; i + 9 < length; ++i) {
        if (copy[i] == 0xFF && (copy[i + 1] == 0xC0 || copy[i + 1] == 0xC2)) {
            copy[i + 5] = (guint8)(height >> 8);
            copy[i + 6] = (guint8)(height & 0xFF);
            copy[i + 7] = (guint8)(width >> 8);
            copy[i + 8] = (guint8)(width & 0xFF);
            return copy;
        }
    }
    g_error("no frame header found");
    return copy;
}

static FsearchJpegDecodeResult
decode_bytes(const guint8 *data, gsize length, int size, GError **error) {
    g_autoptr(GdkPixbuf) pixbuf = NULL;
    const FsearchJpegDecodeResult result = fsearch_jpeg_decode(data, length, size, &pixbuf, NULL, error);
    g_assert_true((result == FSEARCH_JPEG_DECODE_OK) == (pixbuf != NULL));
    return result;
}

// endregion

static void
test_reduced_size(void) {
    // the smallest of 1/8 ... 8/8 that still fills the requested size
    const JpegSpec big = {.width = 3000, .height = 2000, .kind = KIND_RGB};
    g_autoptr(GBytes) jpeg = make_jpeg(&big);
    int orientation = -1;
    g_autoptr(GdkPixbuf) eighth = decode_ok(jpeg, 256, &orientation);
    g_assert_cmpint(gdk_pixbuf_get_width(eighth), ==, 375);
    g_assert_cmpint(gdk_pixbuf_get_height(eighth), ==, 250);
    g_assert_cmpint(orientation, ==, 0);
    assert_color(eighth, 90, 125, RED);
    assert_color(eighth, 280, 125, BLUE);

    const JpegSpec small = {.width = 1000, .height = 500, .kind = KIND_RGB};
    g_autoptr(GBytes) small_jpeg = make_jpeg(&small);
    g_autoptr(GdkPixbuf) three_eighths = decode_ok(small_jpeg, 256, NULL);
    g_assert_cmpint(gdk_pixbuf_get_width(three_eighths), ==, 375);
    g_assert_cmpint(gdk_pixbuf_get_height(three_eighths), ==, 188);
    g_autoptr(GdkPixbuf) full = decode_ok(small_jpeg, 0, NULL);
    g_assert_cmpint(gdk_pixbuf_get_width(full), ==, 1000);
    g_autoptr(GdkPixbuf) not_bigger = decode_ok(small_jpeg, 5000, NULL);
    g_assert_cmpint(gdk_pixbuf_get_width(not_bigger), ==, 1000);

    const JpegSpec progressive = {.width = 1600, .height = 1200, .kind = KIND_RGB, .progressive = true};
    g_autoptr(GBytes) progressive_jpeg = make_jpeg(&progressive);
    g_autoptr(GdkPixbuf) p = decode_ok(progressive_jpeg, 200, NULL);
    g_assert_cmpint(gdk_pixbuf_get_width(p), ==, 200);
    g_assert_cmpint(gdk_pixbuf_get_height(p), ==, 150);
    assert_color(p, 40, 75, RED);
    assert_color(p, 160, 75, BLUE);
}

static void
test_colour_spaces(void) {
    const JpegSpec grey_spec = {.width = 320, .height = 160, .kind = KIND_GREY};
    g_autoptr(GBytes) grey = make_jpeg(&grey_spec);
    g_autoptr(GdkPixbuf) grey_pixbuf = decode_ok(grey, 0, NULL);
    assert_color(grey_pixbuf, 60, 80, 0x404040);
    assert_color(grey_pixbuf, 260, 80, 0xC0C0C0);

    const JpegSpec cmyk_spec = {.width = 320, .height = 160, .kind = KIND_CMYK};
    g_autoptr(GBytes) cmyk = make_jpeg(&cmyk_spec);
    g_autoptr(GdkPixbuf) cmyk_pixbuf = decode_ok(cmyk, 0, NULL);
    g_assert_cmpint(gdk_pixbuf_get_n_channels(cmyk_pixbuf), ==, 3);
    assert_color(cmyk_pixbuf, 60, 80, RED);
    assert_color(cmyk_pixbuf, 260, 80, BLUE);
}

static void
test_orientation(void) {
    for (int big_endian = 0; big_endian <= 1; ++big_endian) {
        for (int o = 1; o <= 8; ++o) {
            const JpegSpec spec = {.width = 64, .height = 32, .kind = KIND_RGB, .orientation = o, .big_endian_exif = big_endian};
            g_autoptr(GBytes) jpeg = make_jpeg(&spec);
            int orientation = 0;
            g_autoptr(GdkPixbuf) pixbuf = decode_ok(jpeg, 0, &orientation);
            g_assert_cmpint(orientation, ==, o);
        }
    }

    // a photo taken with the camera turned right: the thumbnail is upright, the left half (red) on top
    g_autofree char *dir = g_dir_make_tmp("fsearch_jpeg_XXXXXX", NULL);
    const JpegSpec turned = {.width = 400, .height = 300, .kind = KIND_RGB, .orientation = 6};
    g_autoptr(GBytes) jpeg = make_jpeg(&turned);
    g_autofree char *path = g_build_filename(dir, "turned.jpg", NULL);
    g_assert_true(g_file_set_contents(path, g_bytes_get_data(jpeg, NULL), (gssize)g_bytes_get_size(jpeg), NULL));
    g_autoptr(GError) error = NULL;
    g_autoptr(GdkPixbuf) thumbnail = fsearch_thumbnail_load_image(path, 256, &error);
    g_assert_no_error(error);
    g_assert_cmpint(gdk_pixbuf_get_width(thumbnail), ==, 192);
    g_assert_cmpint(gdk_pixbuf_get_height(thumbnail), ==, 256);
    assert_color(thumbnail, 96, 30, RED);
    assert_color(thumbnail, 96, 226, BLUE);
    g_unlink(path);
    g_rmdir(dir);
}

static void
test_damaged_files(void) {
    const JpegSpec spec = {.width = 640, .height = 480, .kind = KIND_RGB, .progressive = true};
    g_autoptr(GBytes) jpeg = make_jpeg(&spec);
    gsize length = 0;
    const guint8 *data = g_bytes_get_data(jpeg, &length);

    // cut off anywhere: whatever could be read, or an error, but never a crash
    for (gsize cut = 0; cut < length; cut += 53) {
        g_autoptr(GError) error = NULL;
        const FsearchJpegDecodeResult result = decode_bytes(data, cut, 256, &error);
        g_assert_true(result == FSEARCH_JPEG_DECODE_OK || error != NULL);
    }

    // random data behind a JPEG signature, and random bytes changed in a valid file
    GRand *rand = g_rand_new_with_seed(4711);
    g_autofree guint8 *noise = g_malloc(20000);
    for (int round = 0; round < 40; ++round) {
        for (gsize i = 0; i < 20000; ++i) {
            noise[i] = (guint8)g_rand_int_range(rand, 0, 256);
        }
        noise[0] = 0xFF;
        noise[1] = 0xD8;
        noise[2] = 0xFF;
        g_autoptr(GError) noise_error = NULL;
        decode_bytes(noise, 20000, 256, &noise_error);

        g_autofree guint8 *broken = g_memdup2(data, length);
        for (int i = 0; i < 20; ++i) {
            broken[g_rand_int_range(rand, 2, (gint32)length)] = (guint8)g_rand_int_range(rand, 0, 256);
        }
        g_autoptr(GError) broken_error = NULL;
        decode_bytes(broken, length, 256, &broken_error);
    }
    g_rand_free(rand);

    // a header that claims 60000 x 60000 pixels is turned down before anything gets allocated
    g_autofree guint8 *huge = patch_size(data, length, 60000, 60000);
    g_autoptr(GError) huge_error = NULL;
    g_assert_cmpint(decode_bytes(huge, length, 256, &huge_error), ==, FSEARCH_JPEG_DECODE_FAILED);
    g_assert_error(huge_error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_INSUFFICIENT_MEMORY);

    // so is a progressive one of 144 megapixels: it would need memory for all of its coefficients
    g_autofree guint8 *big_progressive = patch_size(data, length, 12000, 12000);
    g_autoptr(GError) big_progressive_error = NULL;
    g_assert_cmpint(decode_bytes(big_progressive, length, 256, &big_progressive_error), ==, FSEARCH_JPEG_DECODE_FAILED);
    g_assert_error(big_progressive_error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_INSUFFICIENT_MEMORY);
    // while a baseline JPEG of that size is read row by row, so it's fine (here mostly grey, the data is missing)
    const JpegSpec baseline_spec = {.width = 640, .height = 480, .kind = KIND_RGB};
    g_autoptr(GBytes) baseline = make_jpeg(&baseline_spec);
    gsize baseline_length = 0;
    const guint8 *baseline_data = g_bytes_get_data(baseline, &baseline_length);
    g_autofree guint8 *big_baseline = patch_size(baseline_data, baseline_length, 12000, 12000);
    g_autoptr(GError) big_baseline_error = NULL;
    g_assert_cmpint(decode_bytes(big_baseline, baseline_length, 256, &big_baseline_error), ==, FSEARCH_JPEG_DECODE_OK);

    g_autoptr(GError) empty_error = NULL;
    g_assert_cmpint(decode_bytes(data, 0, 256, &empty_error), ==, FSEARCH_JPEG_DECODE_FAILED);

    // and the helper (or the one that replaced it) still works
    g_autoptr(GdkPixbuf) after = decode_ok(jpeg, 256, NULL);
    g_assert_cmpint(gdk_pixbuf_get_width(after), ==, 320);
}

// region Misbehaving helpers

static const char *
helper_path(void) {
    const char *path = g_getenv("FSEARCH_EVERYTHING_JPEG_HELPER");
    g_assert_nonnull(path);
    return path;
}

// Starts the helper with a self test and returns how it ended
static int
run_self_test(const char *mode) {
    int sockets[2];
    g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets), ==, 0);
    const gchar *argv[] = {helper_path(), NULL};
    g_auto(GStrv) envp = g_environ_setenv(g_get_environ(), "FSEARCH_JPEG_HELPER_SELFTEST", mode, TRUE);
    const gint source_fds[] = {sockets[1]};
    const gint target_fds[] = {FSEARCH_JPEG_HELPER_FD};
    GPid pid = 0;
    g_autoptr(GError) error = NULL;
    g_assert_true(g_spawn_async_with_pipes_and_fds(NULL,
                                                   argv,
                                                   (const gchar *const *)envp,
                                                   G_SPAWN_DO_NOT_REAP_CHILD,
                                                   NULL,
                                                   NULL,
                                                   -1,
                                                   -1,
                                                   -1,
                                                   source_fds,
                                                   target_fds,
                                                   1,
                                                   &pid,
                                                   NULL,
                                                   NULL,
                                                   NULL,
                                                   &error));
    g_assert_no_error(error);
    close(sockets[1]);

    // it locks itself down before it says hello
    FsearchJpegResponse hello = {0};
    struct pollfd p = {.fd = sockets[0], .events = POLLIN};
    g_assert_cmpint(poll(&p, 1, 5000), ==, 1);
    g_assert_cmpint(recv(sockets[0], &hello, sizeof(hello), MSG_WAITALL), ==, sizeof(hello));
    g_assert_cmpuint(hello.magic, ==, FSEARCH_JPEG_HELPER_MAGIC);
    g_assert_cmpuint(hello.status, ==, FSEARCH_JPEG_HELLO_SANDBOXED);

    int status = 0;
    for (int i = 0; i < 500; ++i) {
        if (waitpid(pid, &status, WNOHANG) == pid) {
            close(sockets[0]);
            return status;
        }
        g_usleep(10 * 1000);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    close(sockets[0]);
    g_error("the helper didn't end (self test %s)", mode);
    return status;
}

static void
test_sandbox(void) {
    // opening a file, making a network connection or starting a program ends the helper on the spot
    const char *modes[] = {"open", "socket", "exec"};
    for (guint i = 0; i < G_N_ELEMENTS(modes); ++i) {
        const int status = run_self_test(modes[i]);
        if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGSYS) {
            g_error("self test %s: the helper wasn't stopped by its filter (status 0x%x)", modes[i], status);
        }
    }
}

typedef struct {
    GBytes *jpeg;
    FsearchJpegDecodeResult result;
    GError *error;
    gint64 duration;
    FsearchJpegDecodeResult second_result;
} ThreadRun;

static gpointer
decode_in_thread(gpointer data) {
    ThreadRun *run = data;
    g_autoptr(GdkPixbuf) pixbuf = NULL;
    const gint64 start = g_get_monotonic_time();
    run->result = fsearch_jpeg_decode(g_bytes_get_data(run->jpeg, NULL),
                                      g_bytes_get_size(run->jpeg),
                                      256,
                                      &pixbuf,
                                      NULL,
                                      &run->error);
    run->duration = g_get_monotonic_time() - start;
    // the next one gets a new helper, which doesn't misbehave
    g_unsetenv("FSEARCH_JPEG_HELPER_SELFTEST");
    g_autoptr(GdkPixbuf) second = NULL;
    run->second_result = fsearch_jpeg_decode(g_bytes_get_data(run->jpeg, NULL),
                                             g_bytes_get_size(run->jpeg),
                                             256,
                                             &second,
                                             NULL,
                                             NULL);
    return NULL;
}

static void
run_misbehaving(const char *mode, ThreadRun *run) {
    // every thread starts a helper of its own, which takes the environment as it is at that moment
    g_setenv("FSEARCH_JPEG_HELPER_SELFTEST", mode, TRUE);
    GThread *thread = g_thread_new("jpeg-test", decode_in_thread, run);
    g_thread_join(thread);
}

static void
test_stuck_and_crashing_helper(void) {
    const JpegSpec spec = {.width = 800, .height = 600, .kind = KIND_RGB};
    g_autoptr(GBytes) jpeg = make_jpeg(&spec);

    fsearch_jpeg_decoder_set_timeout(500 * 1000);
    ThreadRun stuck = {.jpeg = jpeg};
    run_misbehaving("hang", &stuck);
    g_assert_cmpint(stuck.result, ==, FSEARCH_JPEG_DECODE_FAILED);
    g_assert_error(stuck.error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT);
    g_assert_cmpint(stuck.duration, <, 3 * G_USEC_PER_SEC);
    g_assert_cmpint(stuck.second_result, ==, FSEARCH_JPEG_DECODE_OK);
    g_clear_error(&stuck.error);
    fsearch_jpeg_decoder_set_timeout(10 * G_USEC_PER_SEC);

    ThreadRun crashing = {.jpeg = jpeg};
    run_misbehaving("die", &crashing);
    g_assert_cmpint(crashing.result, ==, FSEARCH_JPEG_DECODE_FAILED);
    g_assert_error(crashing.error, G_IO_ERROR, G_IO_ERROR_BROKEN_PIPE);
    g_assert_cmpint(crashing.second_result, ==, FSEARCH_JPEG_DECODE_OK);
    g_clear_error(&crashing.error);
}

// endregion

int
main(int argc, char *argv[]) {
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/FSearch/jpeg_helper/reduced_size", test_reduced_size);
    g_test_add_func("/FSearch/jpeg_helper/colour_spaces", test_colour_spaces);
    g_test_add_func("/FSearch/jpeg_helper/orientation", test_orientation);
    g_test_add_func("/FSearch/jpeg_helper/damaged_files", test_damaged_files);
    g_test_add_func("/FSearch/jpeg_helper/sandbox", test_sandbox);
    g_test_add_func("/FSearch/jpeg_helper/stuck_and_crashing", test_stuck_and_crashing_helper);
    return g_test_run();
}
