#define G_LOG_DOMAIN "fsearch-thumbnail-utils"

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include "fsearch_thumbnail_utils.h"
#include "fsearch_jpeg_decoder.h"

#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <math.h>
#include <signal.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

// Images that can't be decoded at a reduced size (everything but JPEG) are skipped above this many pixels, so a
// giant PNG doesn't take gigabytes of memory just for a thumbnail
#define MAX_FULL_DECODE_PIXELS (64 * 1000 * 1000)
// Embedded previews bigger than this are ignored
#define MAX_PREVIEW_BYTES (64 * 1024 * 1024)
// JPEG files bigger than this get no thumbnail
#define MAX_JPEG_BYTES (128 * 1024 * 1024)

int
fsearch_thumbnail_size_for_pixels(int pixels) {
    if (pixels <= FSEARCH_THUMBNAIL_SIZE_NORMAL) {
        return FSEARCH_THUMBNAIL_SIZE_NORMAL;
    }
    if (pixels <= FSEARCH_THUMBNAIL_SIZE_LARGE) {
        return FSEARCH_THUMBNAIL_SIZE_LARGE;
    }
    if (pixels <= FSEARCH_THUMBNAIL_SIZE_X_LARGE) {
        return FSEARCH_THUMBNAIL_SIZE_X_LARGE;
    }
    return FSEARCH_THUMBNAIL_SIZE_XX_LARGE;
}

const char *
fsearch_thumbnail_size_get_folder_name(int size) {
    switch (size) {
    case FSEARCH_THUMBNAIL_SIZE_NORMAL:
        return "normal";
    case FSEARCH_THUMBNAIL_SIZE_LARGE:
        return "large";
    case FSEARCH_THUMBNAIL_SIZE_X_LARGE:
        return "x-large";
    case FSEARCH_THUMBNAIL_SIZE_XX_LARGE:
        return "xx-large";
    default:
        return NULL;
    }
}

char *
fsearch_thumbnail_get_file_name(const char *uri) {
    g_return_val_if_fail(uri, NULL);
    g_autofree char *md5 = g_compute_checksum_for_string(G_CHECKSUM_MD5, uri, -1);
    return g_strconcat(md5, ".png", NULL);
}

// TIFF based RAW formats (and Fujifilm's RAF, which has a header of its own)
static const char *raw_extensions[] = {
    "3fr", "arw", "cr2", "dcr", "dng", "erf", "gpr", "iiq", "k25", "kdc", "mef", "mos",
    "nef", "nrw", "orf", "pef", "raf", "raw", "rw2", "rwl", "sr2", "srf", "srw",
};

bool
fsearch_thumbnail_is_raw_extension(const char *extension) {
    if (!extension) {
        return false;
    }
    for (guint i = 0; i < G_N_ELEMENTS(raw_extensions); ++i) {
        if (g_ascii_strcasecmp(extension, raw_extensions[i]) == 0) {
            return true;
        }
    }
    return false;
}

GdkPixbuf *
fsearch_thumbnail_scale_to_fit(GdkPixbuf *pixbuf, int size, bool allow_upscale) {
    g_return_val_if_fail(GDK_IS_PIXBUF(pixbuf), NULL);
    const int width = gdk_pixbuf_get_width(pixbuf);
    const int height = gdk_pixbuf_get_height(pixbuf);
    if (size <= 0 || MAX(width, height) == size || (!allow_upscale && width <= size && height <= size)) {
        return g_object_ref(pixbuf);
    }
    const double scale = MIN((double)size / width, (double)size / height);
    const int new_width = MAX(1, (int)round(width * scale));
    const int new_height = MAX(1, (int)round(height * scale));
    return gdk_pixbuf_scale_simple(pixbuf, new_width, new_height, GDK_INTERP_BILINEAR);
}

// The same transformations gdk_pixbuf_apply_embedded_orientation() does for EXIF orientations
static GdkPixbuf *
apply_orientation(GdkPixbuf *pixbuf, int orientation) {
    g_autoptr(GdkPixbuf) temp = NULL;
    switch (orientation) {
    case 2:
        return gdk_pixbuf_flip(pixbuf, TRUE);
    case 3:
        return gdk_pixbuf_rotate_simple(pixbuf, GDK_PIXBUF_ROTATE_UPSIDEDOWN);
    case 4:
        return gdk_pixbuf_flip(pixbuf, FALSE);
    case 5:
        temp = gdk_pixbuf_rotate_simple(pixbuf, GDK_PIXBUF_ROTATE_CLOCKWISE);
        return temp ? gdk_pixbuf_flip(temp, TRUE) : NULL;
    case 6:
        return gdk_pixbuf_rotate_simple(pixbuf, GDK_PIXBUF_ROTATE_CLOCKWISE);
    case 7:
        temp = gdk_pixbuf_rotate_simple(pixbuf, GDK_PIXBUF_ROTATE_CLOCKWISE);
        return temp ? gdk_pixbuf_flip(temp, FALSE) : NULL;
    case 8:
        return gdk_pixbuf_rotate_simple(pixbuf, GDK_PIXBUF_ROTATE_COUNTERCLOCKWISE);
    default:
        return g_object_ref(pixbuf);
    }
}

// JPEG data decoded by the sandboxed JPEG helper, made to fit `size` and turned upright (an orientation in the data
// wins over `orientation`). Returns false when the helper can't be used here, so the caller decodes the data the usual
// way; otherwise *pixbuf is the thumbnail, or NULL with the error set.
static bool
decode_jpeg_data(const uint8_t *data, size_t length, int size, int orientation, GdkPixbuf **pixbuf, GError **error) {
    *pixbuf = NULL;
    g_autoptr(GdkPixbuf) decoded = NULL;
    int data_orientation = 0;
    switch (fsearch_jpeg_decode(data, length, size, &decoded, &data_orientation, error)) {
    case FSEARCH_JPEG_DECODE_UNAVAILABLE:
        return false;
    case FSEARCH_JPEG_DECODE_FAILED:
        return true;
    case FSEARCH_JPEG_DECODE_OK:
        break;
    }
    g_autoptr(GdkPixbuf) scaled = fsearch_thumbnail_scale_to_fit(decoded, size, false);
    *pixbuf = apply_orientation(scaled, data_orientation > 1 ? data_orientation : orientation);
    return true;
}

// A JPEG file, through the JPEG helper. Returns false when it's no JPEG or the helper can't be used, so the caller
// decodes it the usual way.
static bool
load_jpeg_file(const char *path, int size, GdkPixbuf **pixbuf, GError **error) {
    const int fd = g_open(path, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) {
        return false;
    }
    struct stat st;
    uint8_t signature[2];
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < (goffset)sizeof(signature)
        || read(fd, signature, sizeof(signature)) != (ssize_t)sizeof(signature)
        || !fsearch_jpeg_is_jpeg(signature, sizeof(signature))) {
        close(fd);
        return false;
    }
    if (st.st_size > MAX_JPEG_BYTES) {
        close(fd);
        *pixbuf = NULL;
        g_set_error(error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_INSUFFICIENT_MEMORY, "Image too big for a thumbnail");
        return true;
    }
    const size_t capacity = (size_t)st.st_size;
    g_autofree uint8_t *data = g_try_malloc(capacity);
    if (!data) {
        close(fd);
        *pixbuf = NULL;
        g_set_error(error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_INSUFFICIENT_MEMORY, "Not enough memory");
        return true;
    }
    memcpy(data, signature, sizeof(signature));
    size_t length = sizeof(signature);
    while (length < capacity) {
        const ssize_t n = read(fd, data + length, capacity - length);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            break;
        }
        length += (size_t)n;
    }
    close(fd);
    return decode_jpeg_data(data, length, size, 1, pixbuf, error);
}

static void
on_loader_size_prepared(GdkPixbufLoader *loader, int width, int height, gpointer user_data) {
    const int size = GPOINTER_TO_INT(user_data);
    if (width <= size && height <= size) {
        return;
    }
    const double scale = MIN((double)size / width, (double)size / height);
    gdk_pixbuf_loader_set_size(loader, MAX(1, (int)round(width * scale)), MAX(1, (int)round(height * scale)));
}

static GdkPixbufLoader *
new_scaling_loader(const char *type, int size, GError **error) {
    GdkPixbufLoader *loader = type ? gdk_pixbuf_loader_new_with_type(type, error) : gdk_pixbuf_loader_new();
    if (loader) {
        g_signal_connect(loader, "size-prepared", G_CALLBACK(on_loader_size_prepared), GINT_TO_POINTER(size));
    }
    return loader;
}

// Finishes a loader and takes its image. A truncated file still gives the part that could be read.
static GdkPixbuf *
finish_loader(GdkPixbufLoader *loader, bool write_ok, GError **error) {
    g_autoptr(GError) close_error = NULL;
    gdk_pixbuf_loader_close(loader, &close_error);
    GdkPixbuf *pixbuf = gdk_pixbuf_loader_get_pixbuf(loader);
    if (pixbuf && (write_ok || !close_error)) {
        return g_object_ref(pixbuf);
    }
    if (error && !*error) {
        if (close_error) {
            g_propagate_error(error, g_steal_pointer(&close_error));
        }
        else {
            g_set_error(error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_CORRUPT_IMAGE, "No image data");
        }
    }
    return NULL;
}

// region Camera RAW previews

typedef struct {
    int fd;
    bool big_endian;
    goffset size;
} TiffReader;

static bool
read_at(TiffReader *r, goffset offset, void *buffer, gsize length) {
    if (offset < 0 || offset > r->size || (goffset)length > r->size - offset) {
        return false;
    }
    gsize done = 0;
    while (done < length) {
        const ssize_t n = pread(r->fd, (char *)buffer + done, length - done, offset + (goffset)done);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }
        done += (gsize)n;
    }
    return true;
}

static uint16_t
get_u16(TiffReader *r, const uint8_t *p) {
    return r->big_endian ? (uint16_t)(p[0] << 8 | p[1]) : (uint16_t)(p[1] << 8 | p[0]);
}

static uint32_t
get_u32(TiffReader *r, const uint8_t *p) {
    if (r->big_endian) {
        return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
    }
    return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
}

typedef struct {
    uint16_t tag;
    uint16_t type;
    uint32_t count;
    uint8_t value[4];
} TiffEntry;

static guint
tiff_type_size(uint16_t type) {
    switch (type) {
    case 1: // BYTE
    case 2: // ASCII
    case 6: // SBYTE
    case 7: // UNDEFINED
        return 1;
    case 3: // SHORT
    case 8: // SSHORT
        return 2;
    case 4: // LONG
    case 9: // SLONG
    case 11: // FLOAT
    case 13: // IFD
        return 4;
    case 5: // RATIONAL
    case 10: // SRATIONAL
    case 12: // DOUBLE
        return 8;
    default:
        return 0;
    }
}

// Value number `index` of an entry holding whole numbers (BYTE, SHORT, LONG or IFD)
static bool
entry_get_uint(TiffReader *r, const TiffEntry *e, uint32_t index, uint32_t *value) {
    if (e->type != 1 && e->type != 3 && e->type != 4 && e->type != 13) {
        return false;
    }
    const guint size = tiff_type_size(e->type);
    if (index >= e->count) {
        return false;
    }
    uint8_t buffer[4];
    const uint8_t *p = NULL;
    if ((uint64_t)size * e->count <= 4) {
        p = e->value + index * size;
    }
    else {
        const goffset offset = (goffset)get_u32(r, e->value) + (goffset)index * size;
        if (!read_at(r, offset, buffer, size)) {
            return false;
        }
        p = buffer;
    }
    switch (size) {
    case 1:
        *value = p[0];
        return true;
    case 2:
        *value = get_u16(r, p);
        return true;
    case 4:
        *value = get_u32(r, p);
        return true;
    default:
        return false;
    }
}

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t bits_per_sample;
    uint32_t compression;
    uint32_t photometric;
    uint32_t samples_per_pixel;
    uint32_t planar_config;
    uint32_t orientation;
    uint32_t jpeg_offset;
    uint32_t jpeg_length;
    uint32_t jpg_from_raw_offset;
    uint32_t jpg_from_raw_length;
    TiffEntry strip_offsets;
    TiffEntry strip_byte_counts;
    TiffEntry sub_ifds;
    bool has_strips;
    bool has_strip_byte_counts;
    bool has_sub_ifds;
    uint32_t next_ifd;
} TiffIfd;

#define TIFF_MAX_ENTRIES 1024

static bool
parse_ifd(TiffReader *r, goffset offset, TiffIfd *ifd) {
    memset(ifd, 0, sizeof(*ifd));
    ifd->planar_config = 1;
    ifd->samples_per_pixel = 1;
    ifd->orientation = 1;

    uint8_t count_buffer[2];
    if (!read_at(r, offset, count_buffer, 2)) {
        return false;
    }
    const uint16_t num_entries = get_u16(r, count_buffer);
    if (num_entries == 0 || num_entries > TIFF_MAX_ENTRIES) {
        return false;
    }
    const gsize entries_size = (gsize)num_entries * 12 + 4;
    g_autofree uint8_t *entries = g_malloc(entries_size);
    if (!read_at(r, offset + 2, entries, entries_size)) {
        return false;
    }
    for (uint16_t i = 0; i < num_entries; ++i) {
        const uint8_t *p = entries + i * 12;
        TiffEntry e = {.tag = get_u16(r, p), .type = get_u16(r, p + 2), .count = get_u32(r, p + 4)};
        memcpy(e.value, p + 8, 4);
        uint32_t v = 0;
        switch (e.tag) {
        case 0x0100:
            entry_get_uint(r, &e, 0, &ifd->width);
            break;
        case 0x0101:
            entry_get_uint(r, &e, 0, &ifd->height);
            break;
        case 0x0102:
            entry_get_uint(r, &e, 0, &ifd->bits_per_sample);
            break;
        case 0x0103:
            entry_get_uint(r, &e, 0, &ifd->compression);
            break;
        case 0x0106:
            entry_get_uint(r, &e, 0, &ifd->photometric);
            break;
        case 0x0111:
            ifd->strip_offsets = e;
            ifd->has_strips = true;
            break;
        case 0x0112:
            if (entry_get_uint(r, &e, 0, &v) && v >= 1 && v <= 8) {
                ifd->orientation = v;
            }
            break;
        case 0x0115:
            entry_get_uint(r, &e, 0, &ifd->samples_per_pixel);
            break;
        case 0x0117:
            ifd->strip_byte_counts = e;
            ifd->has_strip_byte_counts = true;
            break;
        case 0x011C:
            entry_get_uint(r, &e, 0, &ifd->planar_config);
            break;
        case 0x014A:
            ifd->sub_ifds = e;
            ifd->has_sub_ifds = true;
            break;
        case 0x0201:
            entry_get_uint(r, &e, 0, &ifd->jpeg_offset);
            break;
        case 0x0202:
            entry_get_uint(r, &e, 0, &ifd->jpeg_length);
            break;
        case 0x002E:
            // Panasonic RW2: the preview JPEG is the value of this tag
            if (e.type == 7 && e.count > 4) {
                ifd->jpg_from_raw_offset = get_u32(r, e.value);
                ifd->jpg_from_raw_length = e.count;
            }
            break;
        default:
            break;
        }
    }
    ifd->next_ifd = get_u32(r, entries + num_entries * 12);
    return true;
}

typedef enum {
    PREVIEW_JPEG,
    PREVIEW_RGB,
} PreviewKind;

typedef struct {
    PreviewKind kind;
    goffset offset;
    uint64_t length;
    int width;
    int height;
} PreviewCandidate;

// The size of a JPEG that libjpeg can decode (baseline or progressive). Lossless JPEGs, as used for the raw data
// itself in DNG and CR2 files, don't count.
static bool
jpeg_get_size(TiffReader *r, goffset offset, uint64_t length, int *width, int *height) {
    uint8_t buffer[9];
    if (length < 4 || !read_at(r, offset, buffer, 2) || buffer[0] != 0xFF || buffer[1] != 0xD8) {
        return false;
    }
    const goffset end = offset + (goffset)length;
    goffset pos = offset + 2;
    for (int segments = 0; segments < 512 && pos + 4 <= end; ++segments) {
        if (!read_at(r, pos, buffer, 4) || buffer[0] != 0xFF) {
            return false;
        }
        const uint8_t marker = buffer[1];
        if (marker == 0xFF) {
            pos += 1;
            continue;
        }
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD8)) {
            pos += 2;
            continue;
        }
        if (marker == 0xD9 || marker == 0xDA) {
            // end of image or image data before any frame header
            return false;
        }
        const uint16_t segment_length = (uint16_t)(buffer[2] << 8 | buffer[3]);
        if (segment_length < 2) {
            return false;
        }
        if (marker == 0xC0 || marker == 0xC1 || marker == 0xC2) {
            if (!read_at(r, pos + 4, buffer, 5)) {
                return false;
            }
            *height = buffer[1] << 8 | buffer[2];
            *width = buffer[3] << 8 | buffer[4];
            return *width > 0 && *height > 0;
        }
        if (marker >= 0xC3 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC) {
            // lossless, hierarchical or arithmetic coded
            return false;
        }
        pos += 2 + segment_length;
    }
    return false;
}

static void
add_jpeg_candidate(TiffReader *r, GArray *candidates, goffset offset, uint64_t length) {
    if (offset <= 0 || length == 0 || length > MAX_PREVIEW_BYTES || offset >= r->size) {
        return;
    }
    length = MIN(length, (uint64_t)(r->size - offset));
    PreviewCandidate c = {.kind = PREVIEW_JPEG, .offset = offset, .length = length};
    if (!jpeg_get_size(r, offset, length, &c.width, &c.height)) {
        return;
    }
    for (guint i = 0; i < candidates->len; ++i) {
        if (g_array_index(candidates, PreviewCandidate, i).offset == offset) {
            return;
        }
    }
    g_array_append_val(candidates, c);
}

// The strips of an image, if they're stored back to back
static bool
get_contiguous_strips(TiffReader *r, TiffIfd *ifd, goffset *offset, uint64_t *length) {
    if (!ifd->has_strips || !ifd->has_strip_byte_counts || ifd->strip_offsets.count == 0
        || ifd->strip_offsets.count != ifd->strip_byte_counts.count || ifd->strip_offsets.count > 256) {
        return false;
    }
    uint64_t total = 0;
    goffset expected_offset = 0;
    for (uint32_t i = 0; i < ifd->strip_offsets.count; ++i) {
        uint32_t strip_offset = 0;
        uint32_t strip_count = 0;
        if (!entry_get_uint(r, &ifd->strip_offsets, i, &strip_offset)
            || !entry_get_uint(r, &ifd->strip_byte_counts, i, &strip_count)) {
            return false;
        }
        if (i == 0) {
            *offset = strip_offset;
        }
        else if (strip_offset != expected_offset) {
            return false;
        }
        expected_offset = (goffset)strip_offset + strip_count;
        total += strip_count;
    }
    *length = total;
    return total > 0;
}

static void
collect_candidates(TiffReader *r, TiffIfd *ifd, GArray *candidates) {
    if (ifd->jpeg_offset > 0 && ifd->jpeg_length > 0) {
        add_jpeg_candidate(r, candidates, ifd->jpeg_offset, ifd->jpeg_length);
    }
    if (ifd->jpg_from_raw_offset > 0) {
        add_jpeg_candidate(r, candidates, ifd->jpg_from_raw_offset, ifd->jpg_from_raw_length);
    }
    // Color filter array (32803) and linear raw (34892) data is the raw image itself, not a preview
    const bool raw_data = ifd->photometric == 32803 || ifd->photometric == 34892;
    goffset offset = 0;
    uint64_t length = 0;
    if ((ifd->compression == 6 || ifd->compression == 7) && !raw_data
        && get_contiguous_strips(r, ifd, &offset, &length)) {
        add_jpeg_candidate(r, candidates, offset, length);
    }
    if (ifd->compression == 1 && ifd->photometric == 2 && ifd->samples_per_pixel == 3 && ifd->bits_per_sample == 8
        && ifd->planar_config == 1 && ifd->width > 0 && ifd->height > 0
        && (uint64_t)ifd->width * ifd->height <= 16 * 1024 * 1024
        && get_contiguous_strips(r, ifd, &offset, &length)
        && length >= (uint64_t)ifd->width * ifd->height * 3) {
        PreviewCandidate c = {.kind = PREVIEW_RGB,
                              .offset = offset,
                              .length = (uint64_t)ifd->width * ifd->height * 3,
                              .width = (int)ifd->width,
                              .height = (int)ifd->height};
        g_array_append_val(candidates, c);
    }
}

static void
walk_sub_ifds(TiffReader *r, TiffIfd *ifd, GArray *candidates, int depth) {
    if (!ifd->has_sub_ifds || depth > 2) {
        return;
    }
    const uint32_t num_sub_ifds = MIN(ifd->sub_ifds.count, 16);
    for (uint32_t i = 0; i < num_sub_ifds; ++i) {
        uint32_t sub_offset = 0;
        TiffIfd sub_ifd;
        if (entry_get_uint(r, &ifd->sub_ifds, i, &sub_offset) && sub_offset > 0
            && parse_ifd(r, sub_offset, &sub_ifd)) {
            collect_candidates(r, &sub_ifd, candidates);
            walk_sub_ifds(r, &sub_ifd, candidates, depth + 1);
        }
    }
}

// Finds the previews in a TIFF based RAW file; returns the orientation of the photo
static int
collect_tiff_previews(TiffReader *r, const uint8_t *header, GArray *candidates) {
    if (header[0] == 'I' && header[1] == 'I') {
        r->big_endian = false;
    }
    else if (header[0] == 'M' && header[1] == 'M') {
        r->big_endian = true;
    }
    else {
        return 0;
    }
    // 42 for TIFF, 0x55 for Panasonic, "RO"/"RS" for Olympus
    const uint16_t magic = get_u16(r, header + 2);
    if (magic != 42 && magic != 0x55 && magic != 0x4F52 && magic != 0x5352) {
        return 0;
    }

    int orientation = 1;
    uint32_t offset = get_u32(r, header + 4);
    for (int i = 0; i < 8 && offset > 0; ++i) {
        TiffIfd ifd;
        if (!parse_ifd(r, offset, &ifd)) {
            break;
        }
        if (i == 0) {
            orientation = (int)ifd.orientation;
        }
        collect_candidates(r, &ifd, candidates);
        walk_sub_ifds(r, &ifd, candidates, 1);
        if (ifd.next_ifd == offset) {
            break;
        }
        offset = ifd.next_ifd;
    }
    return orientation;
}

static void
collect_raf_preview(TiffReader *r, GArray *candidates) {
    uint8_t header[92];
    if (!read_at(r, 0, header, sizeof(header)) || memcmp(header, "FUJIFILMCCD-RAW ", 16) != 0) {
        return;
    }
    r->big_endian = true;
    add_jpeg_candidate(r, candidates, get_u32(r, header + 84), get_u32(r, header + 88));
}

// The smallest preview that still fills `size`, or the biggest one if none does
static PreviewCandidate *
pick_candidate(GArray *candidates, int size) {
    PreviewCandidate *best = NULL;
    for (guint i = 0; i < candidates->len; ++i) {
        PreviewCandidate *c = &g_array_index(candidates, PreviewCandidate, i);
        if (!best) {
            best = c;
            continue;
        }
        const int c_dim = MAX(c->width, c->height);
        const int best_dim = MAX(best->width, best->height);
        if (best_dim >= size) {
            if (c_dim >= size && c_dim < best_dim) {
                best = c;
            }
        }
        else if (c_dim > best_dim) {
            best = c;
        }
    }
    return best;
}

static GdkPixbuf *
decode_candidate(TiffReader *r, PreviewCandidate *c, int size, int orientation, GError **error) {
    g_autofree uint8_t *data = g_try_malloc(c->length);
    if (!data || !read_at(r, c->offset, data, c->length)) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Failed to read the preview");
        return NULL;
    }

    g_autoptr(GdkPixbuf) pixbuf = NULL;
    if (c->kind == PREVIEW_JPEG) {
        GdkPixbuf *thumbnail = NULL;
        if (decode_jpeg_data(data, c->length, size, orientation, &thumbnail, error)) {
            return thumbnail;
        }
        g_autoptr(GdkPixbufLoader) loader = new_scaling_loader("jpeg", size, error);
        if (!loader) {
            return NULL;
        }
        const bool write_ok = gdk_pixbuf_loader_write(loader, data, c->length, NULL);
        pixbuf = finish_loader(loader, write_ok, error);
        if (!pixbuf) {
            return NULL;
        }
        // An orientation in the preview itself (Fujifilm) wins over the one of the RAW file
        const char *preview_orientation = gdk_pixbuf_get_option(pixbuf, "orientation");
        if (preview_orientation && strcmp(preview_orientation, "1") != 0) {
            return gdk_pixbuf_apply_embedded_orientation(pixbuf);
        }
    }
    else {
        g_autoptr(GBytes) bytes = g_bytes_new_take(g_steal_pointer(&data), c->length);
        g_autoptr(GdkPixbuf) full = gdk_pixbuf_new_from_bytes(bytes,
                                                              GDK_COLORSPACE_RGB,
                                                              FALSE,
                                                              8,
                                                              c->width,
                                                              c->height,
                                                              c->width * 3);
        pixbuf = fsearch_thumbnail_scale_to_fit(full, size, false);
    }
    return pixbuf ? apply_orientation(pixbuf, orientation) : NULL;
}

GdkPixbuf *
fsearch_thumbnail_load_raw_preview(const char *path, int size, GError **error) {
    g_return_val_if_fail(path, NULL);

    const int fd = g_open(path, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) {
        const int saved_errno = errno;
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(saved_errno), "%s", g_strerror(saved_errno));
        return NULL;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Failed to read the file");
        return NULL;
    }
    TiffReader r = {.fd = fd, .size = st.st_size};
    g_autoptr(GArray) candidates = g_array_new(FALSE, TRUE, sizeof(PreviewCandidate));

    int orientation = 1;
    uint8_t header[8];
    if (read_at(&r, 0, header, sizeof(header))) {
        if (memcmp(header, "FUJIFILM", 8) == 0) {
            collect_raf_preview(&r, candidates);
        }
        else {
            orientation = collect_tiff_previews(&r, header, candidates);
        }
    }

    GdkPixbuf *pixbuf = NULL;
    PreviewCandidate *best = pick_candidate(candidates, size);
    if (best) {
        pixbuf = decode_candidate(&r, best, size, orientation, error);
    }
    else {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "No preview found");
    }
    close(fd);
    return pixbuf;
}

// endregion

GdkPixbuf *
fsearch_thumbnail_load_image(const char *path, int size, GError **error) {
    g_return_val_if_fail(path, NULL);

    // Photos are mostly JPEGs: those go to the sandboxed helper, which also reads them at a reduced size
    GdkPixbuf *jpeg = NULL;
    if (load_jpeg_file(path, size, &jpeg, error)) {
        return jpeg;
    }

    int width = 0;
    int height = 0;
    GdkPixbufFormat *format = gdk_pixbuf_get_file_info(path, &width, &height);
    if (!format) {
        g_set_error(error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_UNKNOWN_TYPE, "Unknown image format");
        return NULL;
    }
    g_autofree char *format_name = gdk_pixbuf_format_get_name(format);
    const bool is_jpeg = g_strcmp0(format_name, "jpeg") == 0;
    if (!is_jpeg && (int64_t)width * height > MAX_FULL_DECODE_PIXELS) {
        g_set_error(error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_INSUFFICIENT_MEMORY, "Image too big for a thumbnail");
        return NULL;
    }

    const int fd = g_open(path, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) {
        const int saved_errno = errno;
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(saved_errno), "%s", g_strerror(saved_errno));
        return NULL;
    }
    g_autoptr(GdkPixbufLoader) loader = new_scaling_loader(format_name, size, error);
    if (!loader) {
        close(fd);
        return NULL;
    }
    bool write_ok = true;
    g_autofree uint8_t *buffer = g_malloc(256 * 1024);
    while (true) {
        const ssize_t n = read(fd, buffer, 256 * 1024);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            write_ok = n == 0;
            break;
        }
        if (!gdk_pixbuf_loader_write(loader, buffer, (gsize)n, NULL)) {
            write_ok = false;
            break;
        }
    }
    close(fd);

    g_autoptr(GdkPixbuf) pixbuf = finish_loader(loader, write_ok, error);
    if (!pixbuf) {
        return NULL;
    }
    // e.g. photos taken with the camera turned sideways
    return gdk_pixbuf_apply_embedded_orientation(pixbuf);
}

GdkPixbuf *
fsearch_thumbnail_file_load(const char *thumbnail_path, const char *uri, int64_t mtime) {
    g_return_val_if_fail(thumbnail_path, NULL);
    g_return_val_if_fail(uri, NULL);
    g_autoptr(GdkPixbuf) pixbuf = gdk_pixbuf_new_from_file(thumbnail_path, NULL);
    if (!pixbuf) {
        return NULL;
    }
    const char *thumb_uri = gdk_pixbuf_get_option(pixbuf, "tEXt::Thumb::URI");
    const char *thumb_mtime = gdk_pixbuf_get_option(pixbuf, "tEXt::Thumb::MTime");
    if (!thumb_uri || strcmp(thumb_uri, uri) != 0 || !thumb_mtime) {
        return NULL;
    }
    if (g_ascii_strtoll(thumb_mtime, NULL, 10) != mtime) {
        return NULL;
    }
    return g_steal_pointer(&pixbuf);
}

bool
fsearch_thumbnail_file_save(GdkPixbuf *pixbuf, const char *thumbnail_path, const char *uri, int64_t mtime, GError **error) {
    g_return_val_if_fail(GDK_IS_PIXBUF(pixbuf), false);
    g_return_val_if_fail(thumbnail_path, false);
    g_return_val_if_fail(uri, false);

    g_autofree char *dir = g_path_get_dirname(thumbnail_path);
    if (g_mkdir_with_parents(dir, 0700) != 0) {
        const int saved_errno = errno;
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(saved_errno), "%s", g_strerror(saved_errno));
        return false;
    }
    g_autofree char *mtime_text = g_strdup_printf("%" G_GINT64_FORMAT, mtime);
    // Written next to the final file and renamed, so other programs never see a half written thumbnail
    g_autofree char *temp_path = g_strdup_printf("%s.%x.tmp", thumbnail_path, g_random_int());
    if (!gdk_pixbuf_save(pixbuf,
                         temp_path,
                         "png",
                         error,
                         "tEXt::Thumb::URI",
                         uri,
                         "tEXt::Thumb::MTime",
                         mtime_text,
                         "tEXt::Software",
                         PACKAGE_NAME,
                         NULL)) {
        g_unlink(temp_path);
        return false;
    }
    g_chmod(temp_path, 0600);
    if (g_rename(temp_path, thumbnail_path) != 0) {
        const int saved_errno = errno;
        g_unlink(temp_path);
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(saved_errno), "%s", g_strerror(saved_errno));
        return false;
    }
    return true;
}

// region External thumbnailers

typedef struct {
    char *exec;
} Thumbnailer;

struct FsearchThumbnailers {
    GPtrArray *thumbnailers;
    GHashTable *by_mime_type; // MIME type → Thumbnailer (borrowed)

    GMutex mutex;
    GHashTable *resolved; // MIME type → Thumbnailer or NULL, including subtypes (e.g. image/x-sony-arw)
};

static void
thumbnailer_free(Thumbnailer *thumbnailer) {
    g_clear_pointer(&thumbnailer->exec, g_free);
    g_free(thumbnailer);
}

static int
compare_names(gconstpointer a, gconstpointer b) {
    return g_strcmp0(*(const char *const *)a, *(const char *const *)b);
}

static void
load_thumbnailers_from_dir(FsearchThumbnailers *self, const char *data_dir) {
    g_autofree char *dir_path = g_build_filename(data_dir, "thumbnailers", NULL);
    g_autoptr(GDir) dir = g_dir_open(dir_path, 0, NULL);
    if (!dir) {
        return;
    }
    // Sorted, so the choice between two thumbnailers for the same type doesn't depend on the file system
    g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
    const char *name = NULL;
    while ((name = g_dir_read_name(dir))) {
        if (g_str_has_suffix(name, ".thumbnailer")) {
            g_ptr_array_add(names, g_strdup(name));
        }
    }
    g_ptr_array_sort(names, compare_names);

    for (guint i = 0; i < names->len; ++i) {
        g_autofree char *path = g_build_filename(dir_path, g_ptr_array_index(names, i), NULL);
        g_autoptr(GKeyFile) key_file = g_key_file_new();
        if (!g_key_file_load_from_file(key_file, path, G_KEY_FILE_NONE, NULL)) {
            continue;
        }
        const char *group = "Thumbnailer Entry";
        g_autofree char *try_exec = g_key_file_get_string(key_file, group, "TryExec", NULL);
        if (try_exec) {
            g_autofree char *program = g_find_program_in_path(try_exec);
            if (!program) {
                continue;
            }
        }
        g_autofree char *exec = g_key_file_get_string(key_file, group, "Exec", NULL);
        gsize num_mime_types = 0;
        g_auto(GStrv) mime_types = g_key_file_get_string_list(key_file, group, "MimeType", &num_mime_types, NULL);
        if (!exec || !mime_types) {
            continue;
        }
        Thumbnailer *thumbnailer = g_new0(Thumbnailer, 1);
        thumbnailer->exec = g_steal_pointer(&exec);
        g_ptr_array_add(self->thumbnailers, thumbnailer);
        for (gsize j = 0; j < num_mime_types; ++j) {
            if (mime_types[j][0] != '\0' && !g_hash_table_contains(self->by_mime_type, mime_types[j])) {
                g_hash_table_insert(self->by_mime_type, g_strdup(mime_types[j]), thumbnailer);
            }
        }
    }
}

FsearchThumbnailers *
fsearch_thumbnailers_new(const char *extra_data_dir) {
    FsearchThumbnailers *self = g_new0(FsearchThumbnailers, 1);
    self->thumbnailers = g_ptr_array_new_with_free_func((GDestroyNotify)thumbnailer_free);
    self->by_mime_type = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    self->resolved = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    g_mutex_init(&self->mutex);

    if (extra_data_dir) {
        load_thumbnailers_from_dir(self, extra_data_dir);
    }
    load_thumbnailers_from_dir(self, g_get_user_data_dir());
    const char *const *system_dirs = g_get_system_data_dirs();
    for (guint i = 0; system_dirs && system_dirs[i]; ++i) {
        load_thumbnailers_from_dir(self, system_dirs[i]);
    }
    return self;
}

void
fsearch_thumbnailers_free(FsearchThumbnailers *self) {
    if (!self) {
        return;
    }
    g_clear_pointer(&self->resolved, g_hash_table_unref);
    g_clear_pointer(&self->by_mime_type, g_hash_table_unref);
    g_clear_pointer(&self->thumbnailers, g_ptr_array_unref);
    g_mutex_clear(&self->mutex);
    g_free(self);
}

static Thumbnailer *
find_thumbnailer(FsearchThumbnailers *self, const char *mime_type) {
    g_mutex_lock(&self->mutex);
    Thumbnailer *thumbnailer = NULL;
    if (!g_hash_table_lookup_extended(self->resolved, mime_type, NULL, (gpointer *)&thumbnailer)) {
        thumbnailer = g_hash_table_lookup(self->by_mime_type, mime_type);
        if (!thumbnailer) {
            // A thumbnailer for a parent type, e.g. image/x-dcraw for image/x-sony-arw
            GHashTableIter iter;
            gpointer key = NULL;
            gpointer value = NULL;
            g_hash_table_iter_init(&iter, self->by_mime_type);
            while (g_hash_table_iter_next(&iter, &key, &value)) {
                if (g_content_type_is_a(mime_type, key)) {
                    thumbnailer = value;
                    break;
                }
            }
        }
        g_hash_table_insert(self->resolved, g_strdup(mime_type), thumbnailer);
    }
    g_mutex_unlock(&self->mutex);
    return thumbnailer;
}

bool
fsearch_thumbnailers_can_thumbnail(FsearchThumbnailers *self, const char *mime_type) {
    g_return_val_if_fail(self, false);
    return mime_type && find_thumbnailer(self, mime_type) != NULL;
}

static char *
expand_exec_argument(const char *arg, const char *path, const char *uri, const char *output, int size) {
    GString *result = g_string_new(NULL);
    for (const char *c = arg; *c; ++c) {
        if (*c != '%' || c[1] == '\0') {
            g_string_append_c(result, *c);
            continue;
        }
        ++c;
        switch (*c) {
        case 'i':
            g_string_append(result, path);
            break;
        case 'u':
            g_string_append(result, uri);
            break;
        case 'o':
            g_string_append(result, output);
            break;
        case 's':
            g_string_append_printf(result, "%d", size);
            break;
        case '%':
            g_string_append_c(result, '%');
            break;
        default:
            // unknown field codes are dropped
            break;
        }
    }
    return g_string_free(result, FALSE);
}

static void
lower_priority(gpointer user_data) {
    // Thumbnails shouldn't slow down whatever else the computer is doing
    setpriority(PRIO_PROCESS, 0, 10);
}

GdkPixbuf *
fsearch_thumbnailers_run(FsearchThumbnailers *self,
                         const char *mime_type,
                         const char *path,
                         int size,
                         int timeout_ms,
                         GError **error) {
    g_return_val_if_fail(self, NULL);
    g_return_val_if_fail(path, NULL);

    Thumbnailer *thumbnailer = mime_type ? find_thumbnailer(self, mime_type) : NULL;
    if (!thumbnailer) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "No thumbnailer for %s", mime_type);
        return NULL;
    }
    g_autofree char *uri = g_filename_to_uri(path, NULL, error);
    if (!uri) {
        return NULL;
    }
    g_auto(GStrv) template_argv = NULL;
    if (!g_shell_parse_argv(thumbnailer->exec, NULL, &template_argv, error)) {
        return NULL;
    }
    g_autofree char *output = NULL;
    const int output_fd = g_file_open_tmp("fsearch-thumbnail-XXXXXX.png", &output, error);
    if (output_fd < 0) {
        return NULL;
    }
    close(output_fd);

    const guint argc = g_strv_length(template_argv);
    g_auto(GStrv) argv = g_new0(char *, argc + 1);
    for (guint i = 0; i < argc; ++i) {
        argv[i] = expand_exec_argument(template_argv[i], path, uri, output, size);
    }

    GPid pid = 0;
    if (!g_spawn_async(NULL,
                       argv,
                       NULL,
                       G_SPAWN_SEARCH_PATH | G_SPAWN_DO_NOT_REAP_CHILD | G_SPAWN_STDOUT_TO_DEV_NULL
                           | G_SPAWN_STDERR_TO_DEV_NULL,
                       lower_priority,
                       NULL,
                       &pid,
                       error)) {
        g_unlink(output);
        return NULL;
    }

    int status = 0;
    bool finished = false;
    const int64_t deadline = g_get_monotonic_time() + (int64_t)timeout_ms * 1000;
    while (true) {
        const pid_t res = waitpid(pid, &status, WNOHANG);
        if (res == pid) {
            finished = true;
            break;
        }
        if (res < 0 && errno != EINTR) {
            break;
        }
        if (g_get_monotonic_time() > deadline) {
            kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
            break;
        }
        g_usleep(10 * 1000);
    }
    g_spawn_close_pid(pid);

    GdkPixbuf *result = NULL;
    if (finished && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        g_autoptr(GdkPixbuf) pixbuf = gdk_pixbuf_new_from_file(output, error);
        if (pixbuf) {
            result = fsearch_thumbnail_scale_to_fit(pixbuf, size, false);
        }
    }
    else if (error && !*error) {
        g_set_error(error,
                    G_IO_ERROR,
                    finished ? G_IO_ERROR_FAILED : G_IO_ERROR_TIMED_OUT,
                    finished ? "The thumbnailer failed" : "The thumbnailer took too long");
    }
    g_unlink(output);
    return result;
}

// endregion

char *
fsearch_thumbnail_guess_mime_type(const char *file_name) {
    g_return_val_if_fail(file_name, NULL);
    // Camera files that are ordinary MP4 videos or JPEG photos under another name
    static const struct {
        const char *extension;
        const char *mime_type;
    } camera_types[] = {
        {"insv", "video/mp4"}, // Insta360 video
        {"lrv", "video/mp4"}, // GoPro and Insta360 low resolution proxy
        {"lrf", "video/mp4"}, // DJI low resolution proxy
        {"360", "video/mp4"}, // GoPro MAX
        {"insp", "image/jpeg"}, // Insta360 photo
    };
    const char *dot = strrchr(file_name, '.');
    if (dot) {
        for (guint i = 0; i < G_N_ELEMENTS(camera_types); ++i) {
            if (g_ascii_strcasecmp(dot + 1, camera_types[i].extension) == 0) {
                return g_strdup(camera_types[i].mime_type);
            }
        }
    }
    g_autofree char *content_type = g_content_type_guess(file_name, NULL, 0, NULL);
    char *mime_type = content_type ? g_content_type_get_mime_type(content_type) : NULL;
    return mime_type ? mime_type : g_strdup("application/octet-stream");
}
