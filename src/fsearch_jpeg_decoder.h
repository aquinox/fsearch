#pragma once

// Decodes JPEG data in FSearch Everything's JPEG helper (fsearch_jpeg_helper.c): a separate process that can't open
// files, start programs or use the network, so a JPEG made to exploit a bug in the decoder can't get at the user's
// files. The helper decodes at the smallest of 1/8, 2/8, ... 8/8 of the full size that still fills `size`, which makes
// thumbnails of big photos fast.
//
// Each thread gets a helper of its own, started on first use and kept running until the thread ends. A helper that
// crashes or takes too long is stopped and replaced on the next call.

#include <gdk-pixbuf/gdk-pixbuf.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    FSEARCH_JPEG_DECODE_OK,
    // the data couldn't be decoded, or the helper stopped while decoding it
    FSEARCH_JPEG_DECODE_FAILED,
    // there's no usable helper (not installed, or the system doesn't support its sandbox); the caller decides how to
    // decode the data instead
    FSEARCH_JPEG_DECODE_UNAVAILABLE,
} FsearchJpegDecodeResult;

// Whether `data` starts like a JPEG file
bool
fsearch_jpeg_is_jpeg(const uint8_t *data, size_t length);

// On success *pixbuf is the decoded image (at least `size` on its longest side, unless the image is smaller) and
// *orientation the EXIF orientation of the file (1-8), or 0 when it has none
FsearchJpegDecodeResult
fsearch_jpeg_decode(const uint8_t *data, size_t length, int size, GdkPixbuf **pixbuf, int *orientation, GError **error);

// How long one decode may take before the helper gets stopped (for tests)
void
fsearch_jpeg_decoder_set_timeout(int64_t timeout_us);
