#define G_LOG_DOMAIN "fsearch-jpeg"

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include "fsearch_jpeg_decoder.h"
#include "fsearch_jpeg_helper_protocol.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

// How long a started helper may take to say it's ready
#define HELLO_TIMEOUT_US (5 * G_USEC_PER_SEC)

typedef struct {
    GPid pid;
    int fd;
} Helper;

static void
helper_free(gpointer data);

static GPrivate helper_key = G_PRIVATE_INIT(helper_free);
// Set once it's clear the helper can't be used in this session
static gint helper_unavailable = 0;
static gint64 decode_timeout_us = 10 * G_USEC_PER_SEC;

void
fsearch_jpeg_decoder_set_timeout(int64_t timeout_us) {
    decode_timeout_us = timeout_us;
}

bool
fsearch_jpeg_is_jpeg(const uint8_t *data, size_t length) {
    // the start-of-image marker; like other decoders, libjpeg skips junk between it and the next marker
    return length >= 2 && data[0] == 0xFF && data[1] == 0xD8;
}

// region Helper process

static void
helper_stop(Helper *helper, bool kill_it) {
    if (helper->fd >= 0) {
        close(helper->fd);
        helper->fd = -1;
    }
    if (helper->pid <= 0) {
        return;
    }
    if (kill_it) {
        kill(helper->pid, SIGKILL);
    }
    // Without its socket it ends by itself, normally right away
    int status = 0;
    for (int i = 0; i < 50; ++i) {
        const pid_t r = waitpid(helper->pid, &status, WNOHANG);
        if (r == helper->pid || (r < 0 && errno != EINTR)) {
            helper->pid = 0;
            return;
        }
        g_usleep(10 * 1000);
    }
    kill(helper->pid, SIGKILL);
    while (waitpid(helper->pid, &status, 0) < 0 && errno == EINTR) {
    }
    helper->pid = 0;
}

static void
helper_free(gpointer data) {
    Helper *helper = data;
    helper_stop(helper, false);
    g_free(helper);
}

static bool
wait_for(int fd, short events, gint64 deadline) {
    while (true) {
        const gint64 now = g_get_monotonic_time();
        if (now >= deadline) {
            return false;
        }
        struct pollfd p = {.fd = fd, .events = events};
        const int r = poll(&p, 1, (int)MIN((deadline - now + 999) / 1000, G_MAXINT));
        if (r < 0 && errno != EINTR) {
            return false;
        }
        if (r > 0) {
            // ready, or an error/hang-up the following send or recv reports
            return true;
        }
    }
}

static bool
send_all(int fd, const void *buffer, size_t length, gint64 deadline) {
    const uint8_t *p = buffer;
    while (length > 0) {
        if (!wait_for(fd, POLLOUT, deadline)) {
            return false;
        }
        // MSG_NOSIGNAL: a helper that died must not take FSearch Everything with it (SIGPIPE)
        const ssize_t n = send(fd, p, length, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            return false;
        }
        p += n;
        length -= (size_t)n;
    }
    return true;
}

static bool
recv_all(int fd, void *buffer, size_t length, gint64 deadline) {
    uint8_t *p = buffer;
    while (length > 0) {
        if (!wait_for(fd, POLLIN, deadline)) {
            return false;
        }
        const ssize_t n = recv(fd, p, length, MSG_DONTWAIT);
        if (n == 0) {
            return false;
        }
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            return false;
        }
        p += n;
        length -= (size_t)n;
    }
    return true;
}

static void
mark_unavailable(const char *reason) {
    if (g_atomic_int_compare_and_exchange(&helper_unavailable, 0, 1)) {
        g_debug("[jpeg] not using the JPEG helper: %s", reason);
    }
}

// The running helper of this thread, started if needed. Returns NULL with *unavailable set when there's no usable
// helper at all.
static Helper *
helper_get(bool *unavailable, GError **error) {
    Helper *helper = g_private_get(&helper_key);
    if (helper && helper->fd >= 0) {
        return helper;
    }
    if (g_atomic_int_get(&helper_unavailable)) {
        *unavailable = true;
        return NULL;
    }
    if (!helper) {
        helper = g_new0(Helper, 1);
        helper->fd = -1;
        g_private_set(&helper_key, helper);
    }

    const char *path = g_getenv("FSEARCH_EVERYTHING_JPEG_HELPER");
    if (!path || !*path) {
        path = FSEARCH_JPEG_HELPER_PATH;
    }
    if (!g_file_test(path, G_FILE_TEST_IS_EXECUTABLE)) {
        mark_unavailable("not installed");
        *unavailable = true;
        return NULL;
    }

    int sockets[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) != 0) {
        const int saved_errno = errno;
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(saved_errno), "%s", g_strerror(saved_errno));
        return NULL;
    }
    const gchar *argv[] = {path, NULL};
    const gint source_fds[] = {sockets[1]};
    const gint target_fds[] = {FSEARCH_JPEG_HELPER_FD};
    GPid pid = 0;
    g_autoptr(GError) spawn_error = NULL;
    const gboolean spawned = g_spawn_async_with_pipes_and_fds(NULL,
                                                              argv,
                                                              NULL,
                                                              G_SPAWN_DO_NOT_REAP_CHILD | G_SPAWN_STDIN_FROM_DEV_NULL
                                                                  | G_SPAWN_STDOUT_TO_DEV_NULL
                                                                  | G_SPAWN_STDERR_TO_DEV_NULL,
                                                              NULL,
                                                              NULL,
                                                              -1,
                                                              -1,
                                                              -1,
                                                              source_fds,
                                                              target_fds,
                                                              G_N_ELEMENTS(source_fds),
                                                              &pid,
                                                              NULL,
                                                              NULL,
                                                              NULL,
                                                              &spawn_error);
    close(sockets[1]);
    if (!spawned) {
        close(sockets[0]);
        mark_unavailable(spawn_error->message);
        *unavailable = true;
        return NULL;
    }
    helper->pid = pid;
    helper->fd = sockets[0];

    FsearchJpegResponse hello = {0};
    if (!recv_all(helper->fd, &hello, sizeof(hello), g_get_monotonic_time() + HELLO_TIMEOUT_US)
        || hello.magic != FSEARCH_JPEG_HELPER_MAGIC || hello.status != FSEARCH_JPEG_HELLO_SANDBOXED) {
        // e.g. a kernel without seccomp: then JPEGs are decoded the way they are without the helper
        helper_stop(helper, true);
        if (g_atomic_int_compare_and_exchange(&helper_unavailable, 0, 1)) {
            g_warning("[jpeg] the JPEG helper couldn't lock itself down, so it isn't used");
        }
        *unavailable = true;
        return NULL;
    }
    return helper;
}

// endregion

FsearchJpegDecodeResult
fsearch_jpeg_decode(const uint8_t *data, size_t length, int size, GdkPixbuf **pixbuf, int *orientation, GError **error) {
    g_return_val_if_fail(pixbuf, FSEARCH_JPEG_DECODE_FAILED);
    *pixbuf = NULL;
    if (orientation) {
        *orientation = 0;
    }
    if (!data || length == 0) {
        g_set_error(error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_CORRUPT_IMAGE, "No image data");
        return FSEARCH_JPEG_DECODE_FAILED;
    }
    if (length > FSEARCH_JPEG_HELPER_MAX_INPUT) {
        g_set_error(error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_INSUFFICIENT_MEMORY, "Image too big for a thumbnail");
        return FSEARCH_JPEG_DECODE_FAILED;
    }

    bool unavailable = false;
    Helper *helper = helper_get(&unavailable, error);
    if (!helper) {
        return unavailable ? FSEARCH_JPEG_DECODE_UNAVAILABLE : FSEARCH_JPEG_DECODE_FAILED;
    }

    const gint64 deadline = g_get_monotonic_time() + decode_timeout_us;
    const FsearchJpegRequest request = {
        .magic = FSEARCH_JPEG_HELPER_MAGIC,
        .data_length = (uint32_t)length,
        .size = (uint32_t)MAX(size, 0),
    };
    FsearchJpegResponse response = {0};
    if (!send_all(helper->fd, &request, sizeof(request), deadline) || !send_all(helper->fd, data, length, deadline)
        || !recv_all(helper->fd, &response, sizeof(response), deadline)) {
        // Crashed or got stuck, possibly on purpose: a new helper takes over the next JPEG
        const bool timed_out = g_get_monotonic_time() >= deadline;
        helper_stop(helper, true);
        g_set_error(error,
                    G_IO_ERROR,
                    timed_out ? G_IO_ERROR_TIMED_OUT : G_IO_ERROR_BROKEN_PIPE,
                    timed_out ? "Decoding the JPEG took too long" : "The JPEG helper stopped while decoding the file");
        return FSEARCH_JPEG_DECODE_FAILED;
    }
    if (response.magic != FSEARCH_JPEG_HELPER_MAGIC) {
        helper_stop(helper, true);
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Unexpected answer from the JPEG helper");
        return FSEARCH_JPEG_DECODE_FAILED;
    }
    switch (response.status) {
    case FSEARCH_JPEG_OK:
        break;
    case FSEARCH_JPEG_ERROR_TOO_BIG:
    case FSEARCH_JPEG_ERROR_NO_MEMORY:
        g_set_error(error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_INSUFFICIENT_MEMORY, "Image too big for a thumbnail");
        return FSEARCH_JPEG_DECODE_FAILED;
    default:
        g_set_error(error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_CORRUPT_IMAGE, "Damaged or unsupported JPEG");
        return FSEARCH_JPEG_DECODE_FAILED;
    }
    // The helper isn't trusted any more than the file it decoded: check what it says before using it
    if (response.width == 0 || response.height == 0 || response.width > G_MAXINT / 3 || response.height > G_MAXINT
        || (uint64_t)response.width * response.height > FSEARCH_JPEG_HELPER_MAX_OUTPUT_PIXELS) {
        helper_stop(helper, true);
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Unexpected answer from the JPEG helper");
        return FSEARCH_JPEG_DECODE_FAILED;
    }
    const size_t pixels_length = (size_t)response.width * response.height * 3;
    uint8_t *pixels = g_try_malloc(pixels_length);
    if (!pixels || !recv_all(helper->fd, pixels, pixels_length, deadline)) {
        g_free(pixels);
        helper_stop(helper, true);
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Failed to receive the decoded JPEG");
        return FSEARCH_JPEG_DECODE_FAILED;
    }
    g_autoptr(GBytes) bytes = g_bytes_new_take(pixels, pixels_length);
    *pixbuf = gdk_pixbuf_new_from_bytes(bytes,
                                        GDK_COLORSPACE_RGB,
                                        FALSE,
                                        8,
                                        (int)response.width,
                                        (int)response.height,
                                        (int)response.width * 3);
    if (orientation) {
        *orientation = response.orientation <= 8 ? (int)response.orientation : 0;
    }
    return FSEARCH_JPEG_DECODE_OK;
}
