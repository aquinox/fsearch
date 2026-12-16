#pragma once

#include <gdk-pixbuf/gdk-pixbuf.h>
#include <gio/gio.h>
#include <stdbool.h>
#include <stdint.h>

// Thumbnail sizes of the freedesktop.org thumbnail specification
#define FSEARCH_THUMBNAIL_SIZE_NORMAL 128
#define FSEARCH_THUMBNAIL_SIZE_LARGE 256
#define FSEARCH_THUMBNAIL_SIZE_X_LARGE 512
#define FSEARCH_THUMBNAIL_SIZE_XX_LARGE 1024

// The smallest thumbnail size of the spec that's at least `pixels` big
int
fsearch_thumbnail_size_for_pixels(int pixels);

// Folder name of a thumbnail size in a thumbnail cache ("normal", "large", ...)
const char *
fsearch_thumbnail_size_get_folder_name(int size);

// Thumbnail file name for a file URI: the MD5 of the URI plus ".png"
char *
fsearch_thumbnail_get_file_name(const char *uri);

// Whether the extension (without dot, any case) is one of a camera RAW format we can read a preview from
bool
fsearch_thumbnail_is_raw_extension(const char *extension);

// The preview image cameras store inside their RAW files (ARW, DNG, CR2, NEF, RAF, ...), scaled down to fit in
// `size` x `size` pixels and turned the way the photo was taken. Previews are never scaled up.
GdkPixbuf *
fsearch_thumbnail_load_raw_preview(const char *path, int size, GError **error);

// An image file, scaled down to fit in `size` x `size` pixels and turned according to its EXIF orientation.
// JPEGs get decoded at a reduced size directly, which is a lot faster than decoding them completely.
GdkPixbuf *
fsearch_thumbnail_load_image(const char *path, int size, GError **error);

// Loads a thumbnail file of a thumbnail cache. Returns NULL if it's missing, unreadable or belongs to a different
// version of the file (URI or modification time don't match).
GdkPixbuf *
fsearch_thumbnail_file_load(const char *thumbnail_path, const char *uri, int64_t mtime);

// Saves a thumbnail file the way the freedesktop.org specification describes it
bool
fsearch_thumbnail_file_save(GdkPixbuf *pixbuf,
                            const char *thumbnail_path,
                            const char *uri,
                            int64_t mtime,
                            GError **error);

// Scales `pixbuf` to fit in `size` x `size`. Only scales up when `allow_upscale` is set.
GdkPixbuf *
fsearch_thumbnail_scale_to_fit(GdkPixbuf *pixbuf, int size, bool allow_upscale);

// External thumbnailers (*.thumbnailer files in .../share/thumbnailers), like ffmpegthumbnailer for videos
typedef struct FsearchThumbnailers FsearchThumbnailers;

// Reads the thumbnailers installed in the system and user data folders. `extra_data_dir` is searched first
// (may be NULL, used by tests).
FsearchThumbnailers *
fsearch_thumbnailers_new(const char *extra_data_dir);

void
fsearch_thumbnailers_free(FsearchThumbnailers *thumbnailers);

bool
fsearch_thumbnailers_can_thumbnail(FsearchThumbnailers *thumbnailers, const char *mime_type);

// Runs the thumbnailer for `mime_type` on `path`. Gives up after `timeout_ms`.
GdkPixbuf *
fsearch_thumbnailers_run(FsearchThumbnailers *thumbnailers,
                         const char *mime_type,
                         const char *path,
                         int size,
                         int timeout_ms,
                         GError **error);

// The MIME type for a file name, with a few additions for camera files GIO doesn't know (360 and proxy videos).
char *
fsearch_thumbnail_guess_mime_type(const char *file_name);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(FsearchThumbnailers, fsearch_thumbnailers_free)
