/*
 * FSearch Everything's JPEG helper.
 *
 * Decodes JPEG data for thumbnails in a separate process that locks itself down first: after start-up it can only
 * read and write the socket it was given and manage its own memory. It can't open files, start programs or use the
 * network, so a JPEG made to exploit a bug in the decoder can't get at the user's files.
 *
 * It decodes at 1/8, 2/8, ... 8/8 of the full size, the smallest that still fills the requested size, which is what
 * makes thumbnails of big photos fast. See fsearch_jpeg_helper_protocol.h for what goes over the socket.
 */

#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include <jpeglib.h>
#include <jerror.h>
#include <seccomp.h>

#include "fsearch_jpeg_helper_protocol.h"

// Address space the helper may use; enough for the biggest progressive JPEG it accepts
#define ADDRESS_SPACE_LIMIT (1024ull * 1024 * 1024)
// A progressive JPEG needs memory for all of its coefficients (3 bytes per pixel), so a file of a few kilobytes that
// claims a giant size could make the helper take gigabytes; those are rejected above this size
#define MAX_PROGRESSIVE_PIXELS (120ull * 1000 * 1000)
// Progressive JPEGs with more scans than this are rejected (a known way to make decoders spin)
#define MAX_SCANS 500

static const int helper_fd = FSEARCH_JPEG_HELPER_FD;

// A 16x16 JPEG, decoded once before the helper locks itself down, so everything libjpeg sets up on first use (e.g. its
// CPU feature detection) happens while that's still allowed
static const uint8_t warm_up_jpeg[] = {
    0xff, 0xd8, 0xff, 0xe0, 0x00, 0x10, 0x4a, 0x46, 0x49, 0x46, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0xff, 0xdb, 0x00, 0x43, 0x00, 0x10, 0x0b, 0x0c, 0x0e, 0x0c, 0x0a, 0x10, 0x0e, 0x0d, 0x0e, 0x12,
    0x11, 0x10, 0x13, 0x18, 0x28, 0x1a, 0x18, 0x16, 0x16, 0x18, 0x31, 0x23, 0x25, 0x1d, 0x28, 0x3a, 0x33, 0x3d,
    0x3c, 0x39, 0x33, 0x38, 0x37, 0x40, 0x48, 0x5c, 0x4e, 0x40, 0x44, 0x57, 0x45, 0x37, 0x38, 0x50, 0x6d, 0x51,
    0x57, 0x5f, 0x62, 0x67, 0x68, 0x67, 0x3e, 0x4d, 0x71, 0x79, 0x70, 0x64, 0x78, 0x5c, 0x65, 0x67, 0x63, 0xff,
    0xdb, 0x00, 0x43, 0x01, 0x11, 0x12, 0x12, 0x18, 0x15, 0x18, 0x2f, 0x1a, 0x1a, 0x2f, 0x63, 0x42, 0x38, 0x42,
    0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63,
    0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63,
    0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0xff, 0xc0, 0x00, 0x11,
    0x08, 0x00, 0x10, 0x00, 0x10, 0x03, 0x01, 0x22, 0x00, 0x02, 0x11, 0x01, 0x03, 0x11, 0x01, 0xff, 0xc4, 0x00,
    0x15, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x04, 0xff, 0xc4, 0x00, 0x14, 0x10, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0xc4, 0x00, 0x14, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0xff, 0xc4, 0x00, 0x14, 0x11, 0x01, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0xda, 0x00, 0x0c,
    0x03, 0x01, 0x00, 0x02, 0x11, 0x03, 0x11, 0x00, 0x3f, 0x00, 0x88, 0x01, 0x49, 0x7f, 0xff, 0xd9
};

// region I/O

static bool
read_all(void *buffer, size_t length) {
    uint8_t *p = buffer;
    while (length > 0) {
        const ssize_t n = read(helper_fd, p, length);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return false;
        }
        p += n;
        length -= (size_t)n;
    }
    return true;
}

static bool
write_all(const void *buffer, size_t length) {
    const uint8_t *p = buffer;
    while (length > 0) {
        const ssize_t n = write(helper_fd, p, length);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return false;
        }
        p += n;
        length -= (size_t)n;
    }
    return true;
}

// endregion

// region EXIF orientation

static uint32_t
get_u16(const uint8_t *p, bool big_endian) {
    return big_endian ? (uint32_t)(p[0] << 8 | p[1]) : (uint32_t)(p[1] << 8 | p[0]);
}

static uint32_t
get_u32(const uint8_t *p, bool big_endian) {
    return big_endian ? (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]
                      : (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
}

// The orientation tag of the first IFD in an APP1 Exif segment, 0 if there is none
static uint32_t
exif_orientation(const uint8_t *data, size_t length) {
    if (length < 14 || memcmp(data, "Exif\0\0", 6) != 0) {
        return 0;
    }
    const uint8_t *tiff = data + 6;
    const size_t tiff_length = length - 6;
    bool big_endian;
    if (memcmp(tiff, "II*\0", 4) == 0) {
        big_endian = false;
    }
    else if (memcmp(tiff, "MM\0*", 4) == 0) {
        big_endian = true;
    }
    else {
        return 0;
    }
    const uint32_t ifd = get_u32(tiff + 4, big_endian);
    if (ifd < 8 || ifd > tiff_length - 2) {
        return 0;
    }
    const uint32_t count = get_u16(tiff + ifd, big_endian);
    for (uint32_t i = 0; i < count; ++i) {
        const size_t entry = (size_t)ifd + 2 + (size_t)i * 12;
        if (entry + 12 > tiff_length) {
            break;
        }
        const uint8_t *e = tiff + entry;
        // SHORT, one value, stored at the start of the value field
        if (get_u16(e, big_endian) == 0x0112 && get_u16(e + 2, big_endian) == 3 && get_u32(e + 4, big_endian) == 1) {
            const uint32_t value = get_u16(e + 8, big_endian);
            return value >= 1 && value <= 8 ? value : 0;
        }
    }
    return 0;
}

// endregion

// region Decoding

typedef struct {
    struct jpeg_error_mgr pub;
    jmp_buf jump;
    uint32_t status;
} ErrorManager;

static void
on_error_exit(j_common_ptr cinfo) {
    ErrorManager *err = (ErrorManager *)cinfo->err;
    longjmp(err->jump, 1);
}

static void
on_output_message(j_common_ptr cinfo) {
    // stays silent: the helper has nowhere to write messages to
    (void)cinfo;
}

static void
on_progress(j_common_ptr cinfo) {
    if (cinfo->is_decompressor && ((j_decompress_ptr)cinfo)->input_scan_number > MAX_SCANS) {
        ErrorManager *err = (ErrorManager *)cinfo->err;
        err->status = FSEARCH_JPEG_ERROR_TOO_BIG;
        longjmp(err->jump, 1);
    }
}

// Adobe's CMYK (as Photoshop writes it) is stored inverted
static void
cmyk_to_rgb(const uint8_t *cmyk, uint8_t *rgb, uint32_t width, bool inverted) {
    for (uint32_t x = 0; x < width; ++x, cmyk += 4, rgb += 3) {
        uint32_t c = cmyk[0], m = cmyk[1], y = cmyk[2], k = cmyk[3];
        if (!inverted) {
            c = 255 - c;
            m = 255 - m;
            y = 255 - y;
            k = 255 - k;
        }
        rgb[0] = (uint8_t)(k * c / 255);
        rgb[1] = (uint8_t)(k * m / 255);
        rgb[2] = (uint8_t)(k * y / 255);
    }
}

// Reads the next row into `out`
static void
read_row(j_decompress_ptr cinfo, uint8_t *out, uint8_t *cmyk_row, bool cmyk) {
    uint8_t *row = out + (size_t)cinfo->output_width * 3 * cinfo->output_scanline;
    JSAMPROW target = cmyk ? cmyk_row : row;
    if (jpeg_read_scanlines(cinfo, &target, 1) != 1) {
        ERREXIT(cinfo, JERR_INPUT_EOF);
    }
    if (cmyk) {
        cmyk_to_rgb(cmyk_row, row, cinfo->output_width, cinfo->saw_Adobe_marker);
    }
}

// Decodes `data` into *pixels (response->width * response->height RGB pixels). A JPEG that breaks off partway (a
// damaged file or an unfinished download) still gives what could be read, the way image viewers show it: the rows
// before the damage, with the rest grey. With `scan_by_scan` a progressive JPEG gets drawn after every scan, so damage
// in a later scan still leaves the picture of the earlier ones (that's slower, so it's only done when the normal way
// failed). Sets *progressive when the file is a progressive JPEG.
static bool
decode_jpeg(const uint8_t *data,
            size_t length,
            uint32_t size,
            bool scan_by_scan,
            FsearchJpegResponse *response,
            uint8_t **pixels,
            bool *progressive) {
    struct jpeg_decompress_struct cinfo;
    ErrorManager err;
    // changed after setjmp, so they must be volatile to be valid after a longjmp
    uint8_t *volatile out = NULL;
    uint8_t *volatile cmyk_row = NULL;
    volatile uint32_t rows_done = 0;
    volatile uint32_t scans_drawn = 0;

    memset(&cinfo, 0, sizeof(cinfo));
    cinfo.err = jpeg_std_error(&err.pub);
    err.pub.error_exit = on_error_exit;
    err.pub.output_message = on_output_message;
    err.status = FSEARCH_JPEG_ERROR_CORRUPT;
    struct jpeg_progress_mgr progress = {.progress_monitor = on_progress};

    if (setjmp(err.jump)) {
        if (err.status == FSEARCH_JPEG_ERROR_CORRUPT && err.pub.msg_code == JERR_OUT_OF_MEMORY) {
            err.status = FSEARCH_JPEG_ERROR_NO_MEMORY;
        }
        const bool keep = out && err.status == FSEARCH_JPEG_ERROR_CORRUPT && (rows_done > 0 || scans_drawn > 0);
        if (keep) {
            const size_t stride = (size_t)response->width * 3;
            if (scans_drawn == 0) {
                memset(out + stride * rows_done, 0x80, stride * (response->height - rows_done));
            }
            response->status = FSEARCH_JPEG_OK;
            *pixels = out;
        }
        else {
            free(out);
            response->status = err.status;
        }
        jpeg_destroy_decompress(&cinfo);
        free(cmyk_row);
        return keep;
    }

    jpeg_create_decompress(&cinfo);
    cinfo.progress = &progress;
    jpeg_save_markers(&cinfo, JPEG_APP0 + 1, 0xFFFF);
    jpeg_mem_src(&cinfo, data, (unsigned long)length);
    jpeg_read_header(&cinfo, TRUE);
    *progressive = cinfo.progressive_mode;

    response->image_width = cinfo.image_width;
    response->image_height = cinfo.image_height;
    for (jpeg_saved_marker_ptr m = cinfo.marker_list; m; m = m->next) {
        if (m->marker == JPEG_APP0 + 1) {
            const uint32_t orientation = exif_orientation(m->data, m->data_length);
            if (orientation) {
                response->orientation = orientation;
                break;
            }
        }
    }

    const uint64_t image_pixels = (uint64_t)cinfo.image_width * cinfo.image_height;
    if (image_pixels > FSEARCH_JPEG_HELPER_MAX_IMAGE_PIXELS
        || (cinfo.progressive_mode && image_pixels > MAX_PROGRESSIVE_PIXELS)) {
        err.status = FSEARCH_JPEG_ERROR_TOO_BIG;
        longjmp(err.jump, 1);
    }

    const bool cmyk = cinfo.jpeg_color_space == JCS_CMYK || cinfo.jpeg_color_space == JCS_YCCK;
    cinfo.out_color_space = cmyk ? JCS_CMYK : JCS_RGB;

    // the smallest scale that still fills `size`
    cinfo.scale_num = 8;
    cinfo.scale_denom = 8;
    if (size > 0) {
        for (unsigned int num = 1; num <= 8; ++num) {
            cinfo.scale_num = num;
            jpeg_calc_output_dimensions(&cinfo);
            if (cinfo.output_width >= size || cinfo.output_height >= size) {
                break;
            }
        }
    }
    jpeg_calc_output_dimensions(&cinfo);
    if ((uint64_t)cinfo.output_width * cinfo.output_height > FSEARCH_JPEG_HELPER_MAX_OUTPUT_PIXELS) {
        err.status = FSEARCH_JPEG_ERROR_TOO_BIG;
        longjmp(err.jump, 1);
    }

    response->width = cinfo.output_width;
    response->height = cinfo.output_height;
    const size_t stride = (size_t)cinfo.output_width * 3;
    out = malloc(stride * cinfo.output_height);
    if (cmyk) {
        cmyk_row = malloc((size_t)cinfo.output_width * 4);
    }
    if (!out || (cmyk && !cmyk_row)) {
        err.status = FSEARCH_JPEG_ERROR_NO_MEMORY;
        longjmp(err.jump, 1);
    }

    cinfo.buffered_image = scan_by_scan && cinfo.progressive_mode;
    jpeg_start_decompress(&cinfo);
    if (cinfo.buffered_image) {
        while (!jpeg_input_complete(&cinfo)) {
            int status;
            do {
                status = jpeg_consume_input(&cinfo);
            } while (status != JPEG_SUSPENDED && status != JPEG_REACHED_EOI && status != JPEG_SCAN_COMPLETED);
            jpeg_start_output(&cinfo, cinfo.input_scan_number);
            while (cinfo.output_scanline < cinfo.output_height) {
                read_row(&cinfo, out, cmyk_row, cmyk);
            }
            jpeg_finish_output(&cinfo);
            scans_drawn = scans_drawn + 1;
            if (status == JPEG_SUSPENDED) {
                break;
            }
        }
    }
    else {
        while (cinfo.output_scanline < cinfo.output_height) {
            read_row(&cinfo, out, cmyk_row, cmyk);
            rows_done = cinfo.output_scanline;
        }
    }
    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    free(cmyk_row);

    response->status = FSEARCH_JPEG_OK;
    *pixels = out;
    return true;
}

static void
decode(const uint8_t *data, size_t length, uint32_t size, FsearchJpegResponse *response, uint8_t **pixels) {
    bool progressive = false;
    if (decode_jpeg(data, length, size, false, response, pixels, &progressive)) {
        return;
    }
    if (progressive && response->status == FSEARCH_JPEG_ERROR_CORRUPT) {
        // damaged in a later scan: draw it scan by scan and keep the picture of the scans that are fine
        const FsearchJpegResponse empty = {.magic = response->magic};
        *response = empty;
        decode_jpeg(data, length, size, true, response, pixels, &progressive);
    }
}

// endregion

// region Sandbox

static bool
lock_down(void) {
    // no core dumps of whatever a malicious file left in memory
    const struct rlimit no_core = {0, 0};
    setrlimit(RLIMIT_CORE, &no_core);
    const struct rlimit address_space = {ADDRESS_SPACE_LIMIT, ADDRESS_SPACE_LIMIT};
    setrlimit(RLIMIT_AS, &address_space);

    // Anything not listed kills the process. That includes open, socket, connect, execve, fork, ptrace and kill.
    scmp_filter_ctx ctx = seccomp_init(SCMP_ACT_KILL_PROCESS);
    if (!ctx) {
        return false;
    }
    bool ok = true;
    // only the socket to FSearch Everything
    ok = ok && seccomp_rule_add(ctx, SCMP_ACT_ALLOW, SCMP_SYS(read), 1, SCMP_A0(SCMP_CMP_EQ, helper_fd)) == 0;
    ok = ok && seccomp_rule_add(ctx, SCMP_ACT_ALLOW, SCMP_SYS(write), 1, SCMP_A0(SCMP_CMP_EQ, helper_fd)) == 0;
    // memory, but nothing executable
    ok = ok
      && seccomp_rule_add(ctx, SCMP_ACT_ALLOW, SCMP_SYS(mmap), 1, SCMP_A2(SCMP_CMP_MASKED_EQ, PROT_EXEC, 0)) == 0;
    ok = ok
      && seccomp_rule_add(ctx, SCMP_ACT_ALLOW, SCMP_SYS(mprotect), 1, SCMP_A2(SCMP_CMP_MASKED_EQ, PROT_EXEC, 0)) == 0;
    const int other[] = {
        SCMP_SYS(brk),
        SCMP_SYS(munmap),
        SCMP_SYS(mremap),
        SCMP_SYS(madvise),
        SCMP_SYS(futex),
        SCMP_SYS(getrandom),
        SCMP_SYS(rt_sigreturn),
        SCMP_SYS(restart_syscall),
        SCMP_SYS(exit),
        SCMP_SYS(exit_group),
    };
    for (size_t i = 0; ok && i < sizeof(other) / sizeof(other[0]); ++i) {
        ok = seccomp_rule_add(ctx, SCMP_ACT_ALLOW, other[i], 0) == 0;
    }
    // loading the filter also sets no_new_privs, so the helper can never gain privileges
    ok = ok && seccomp_load(ctx) == 0;
    seccomp_release(ctx);
    return ok;
}

// Test hooks (used by test_jpeg_helper): they only make the helper misbehave in ways it has to survive
static void
self_test_after_lock_down(const char *mode) {
    if (!mode) {
        return;
    }
    if (strcmp(mode, "open") == 0) {
        // must kill the helper; reaching the exit means the filter doesn't work
        const int fd = open("/etc/hostname", O_RDONLY | O_CLOEXEC);
        (void)fd;
        _exit(42);
    }
    if (strcmp(mode, "socket") == 0) {
        const int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        (void)fd;
        _exit(42);
    }
    if (strcmp(mode, "exec") == 0) {
        char *const argv[] = {"/bin/true", NULL};
        execv(argv[0], argv);
        _exit(42);
    }
}

// endregion

int
main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    if (fcntl(helper_fd, F_GETFD) < 0) {
        fprintf(stderr, "This program is started by FSearch Everything; it isn't meant to be run on its own.\n");
        return 2;
    }
    const char *self_test = getenv("FSEARCH_JPEG_HELPER_SELFTEST");

    // Hand big buffers (file data, a progressive JPEG's coefficients) back to the system once a photo is done, so an
    // idle helper stays small. With the default settings glibc keeps them around after the first big photo.
    mallopt(M_MMAP_THRESHOLD, 256 * 1024);
    mallopt(M_TRIM_THRESHOLD, 1024 * 1024);

    FsearchJpegResponse warm_up = {0};
    uint8_t *warm_up_pixels = NULL;
    decode(warm_up_jpeg, sizeof(warm_up_jpeg), 0, &warm_up, &warm_up_pixels);
    free(warm_up_pixels);

    if (!lock_down()) {
        // FSearch Everything then decodes JPEGs the way it does without the helper
        return 3;
    }
    const FsearchJpegResponse hello = {.magic = FSEARCH_JPEG_HELPER_MAGIC, .status = FSEARCH_JPEG_HELLO_SANDBOXED};
    if (!write_all(&hello, sizeof(hello))) {
        return 1;
    }
    self_test_after_lock_down(self_test);
    const bool hang = self_test && strcmp(self_test, "hang") == 0;
    const bool die = self_test && strcmp(self_test, "die") == 0;

    while (true) {
        FsearchJpegRequest request;
        if (!read_all(&request, sizeof(request))) {
            return 0; // FSearch Everything closed the socket
        }
        if (request.magic != FSEARCH_JPEG_HELPER_MAGIC || request.data_length == 0
            || request.data_length > FSEARCH_JPEG_HELPER_MAX_INPUT) {
            const FsearchJpegResponse response = {.magic = FSEARCH_JPEG_HELPER_MAGIC,
                                                  .status = FSEARCH_JPEG_ERROR_REQUEST};
            write_all(&response, sizeof(response));
            return 1;
        }
        uint8_t *data = malloc(request.data_length);
        if (!data) {
            return 1;
        }
        if (!read_all(data, request.data_length)) {
            return 0;
        }
        if (hang) {
            // waits for input that never comes (the read is allowed, so the filter doesn't end it)
            uint8_t byte;
            while (read(helper_fd, &byte, 1) > 0) {
            }
            return 0;
        }
        if (die) {
            // what a crash in the decoder looks like
            *(volatile int *)NULL = 0;
        }

        FsearchJpegResponse response = {.magic = FSEARCH_JPEG_HELPER_MAGIC};
        uint8_t *pixels = NULL;
        decode(data, request.data_length, request.size, &response, &pixels);
        free(data);
        bool ok = write_all(&response, sizeof(response));
        if (ok && pixels) {
            ok = write_all(pixels, (size_t)response.width * response.height * 3);
        }
        free(pixels);
        malloc_trim(0);
        if (!ok) {
            return 0;
        }
    }
}
