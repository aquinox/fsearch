#pragma once

// What FSearch Everything and its JPEG helper (fsearch_jpeg_helper.c) send each other over a socket.
//
// The helper answers every request with an FsearchJpegResponse. When its status is FSEARCH_JPEG_OK, width * height * 3
// bytes of RGB pixels follow (rows without padding). Right after it starts the helper sends one response with a
// FSEARCH_JPEG_HELLO_* status, which tells whether it could lock itself down.

#include <stdint.h>

#define FSEARCH_JPEG_HELPER_MAGIC 0x4a504547u // "JPEG"
// The socket is passed to the helper as this file descriptor
#define FSEARCH_JPEG_HELPER_FD 3

// Limits, checked on both sides
#define FSEARCH_JPEG_HELPER_MAX_INPUT (128u * 1024 * 1024)
// of the image in the file; bigger ones aren't decoded at all
#define FSEARCH_JPEG_HELPER_MAX_IMAGE_PIXELS (400u * 1000 * 1000)
// of the decoded (already reduced) image that gets sent back
#define FSEARCH_JPEG_HELPER_MAX_OUTPUT_PIXELS (24u * 1000 * 1000)

typedef struct {
    uint32_t magic;
    uint32_t data_length; // bytes of JPEG data that follow
    uint32_t size;        // the longest side the caller needs, 0 for the full size
    uint32_t reserved;
} FsearchJpegRequest;

enum {
    FSEARCH_JPEG_OK = 0,
    FSEARCH_JPEG_ERROR_CORRUPT = 1,
    FSEARCH_JPEG_ERROR_TOO_BIG = 2,
    FSEARCH_JPEG_ERROR_NO_MEMORY = 3,
    FSEARCH_JPEG_ERROR_REQUEST = 4,
    FSEARCH_JPEG_HELLO_SANDBOXED = 100,
    // only builds with AddressSanitizer, which can't work under the syscall filter
    FSEARCH_JPEG_HELLO_UNSANDBOXED = 101,
};

typedef struct {
    uint32_t magic;
    uint32_t status;
    uint32_t image_width; // of the image in the file
    uint32_t image_height;
    uint32_t width; // of the pixels that follow
    uint32_t height;
    uint32_t orientation; // EXIF orientation (1-8), 0 when the file has none
    uint32_t reserved;
} FsearchJpegResponse;
