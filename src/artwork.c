#include "artwork.h"
#include "artwork_fetch.h"
#include "artwork_store.h"
#include "artwork_export.h"
#include "artwork_limits.h"
#include "model.h"

#include <stdio.h>
#include <jpeglib.h>
#include <png.h>
#include <setjmp.h>
#include <string.h>

#define MAX_SIDE 2048u
#define MAX_PIXELS (1024u * 1024u)
#define THUMB_SIDE 256u
#define CACHE_BYTES (16u * 1024u * 1024u)
#define CACHE_ENTRIES 64u

typedef struct {
    GdkTexture *texture;
    gsize bytes;
    guint64 used;
    GeezerArtworkFreshness freshness;
} CacheEntry;

typedef struct {
    gchar *uri;
    gchar *file_uri;
    GBytes *pixels;
    guint width, height;
    GdkTexture *texture;
    GeezerArtworkFreshness freshness;
} ArtworkResult;

typedef enum { ARTWORK_TEXTURE, ARTWORK_EXPORT, ARTWORK_EXPORT_CHECK, ARTWORK_EXPORT_CLEAR } ArtworkKind;

typedef struct {
    gchar *uri;
    gchar *signed_uri; /* Mix download only; never part of either cache key. */
    GAsyncReadyCallback callback;
    gpointer user_data;
    gboolean dispatched;
    ArtworkKind kind;
    guint generation;
} ArtworkRequest;

/* The main thread owns requests, scheduling and the texture cache. Workers
 * produce immutable byte buffers; finish() turns them into GTK textures.
 * Each GTask keeps this object alive until its callback has been delivered,
 * so the store and exporter cannot disappear beneath a worker. */
struct _GeezerArtwork {
    GObject parent_instance;
    GHashTable *cache;
    gsize cache_bytes;
    guint64 clock;
    GQueue pending;
    guint dispatched;
    GeezerArtworkStore *store;
    GeezerArtworkExport *exporter;
    guint export_generation;
#ifdef GEEZER_TESTING
    GeezerArtworkTestFetch test_fetch;
    gpointer test_data;
    gint64 test_now;
    gint test_decodes;
#endif
};

G_DEFINE_TYPE(GeezerArtwork, geezer_artwork, G_TYPE_OBJECT)

static void worker(GTask *task, gpointer source_object, gpointer task_data,
                   GCancellable *cancel);
static void dispatch_pending(GeezerArtwork *self);
static gboolean return_cached(GeezerArtwork *self, GTask *task);

static gint64 artwork_now(GeezerArtwork *self)
{
#ifdef GEEZER_TESTING
    if (self->test_now >= 0) return self->test_now;
#else
    (void)self;
#endif
    return g_get_real_time() / G_USEC_PER_SEC;
}

static gboolean reusable(const GeezerArtworkFreshness *freshness, gint64 now)
{
    return freshness->reusable && freshness->stored_at >= 0 &&
           freshness->fresh_until > freshness->stored_at &&
           now >= freshness->stored_at && now < freshness->fresh_until;
}

static void remove_cached(GeezerArtwork *self, const gchar *uri)
{
    CacheEntry *entry = g_hash_table_lookup(self->cache, uri);
    if (entry) {
        self->cache_bytes -= entry->bytes;
        g_hash_table_remove(self->cache, uri);
    }
}

static CacheEntry *lookup_cached(GeezerArtwork *self, const gchar *uri)
{
    CacheEntry *entry = g_hash_table_lookup(self->cache, uri);
    if (entry && !reusable(&entry->freshness, artwork_now(self))) {
        remove_cached(self, uri);
        return NULL;
    }
    return entry;
}

static void request_free(gpointer data)
{
    ArtworkRequest *request = data;
    g_free(request->uri);
    g_free(request->signed_uri);
    g_free(request);
}

static void request_completed(GObject *source, GAsyncResult *result, gpointer data)
{
    (void)data;
    GeezerArtwork *self = GEEZER_ARTWORK(source);
    ArtworkRequest *request = g_task_get_task_data(G_TASK(result));
    /* A completed decode still occupies its slot while it waits for the
     * originating main context. Delivering the caller first lets finish()
     * release its pixels before another request is admitted. */
    if (request->callback) request->callback(source, result, request->user_data);
    if (request->dispatched) {
        --self->dispatched;
        dispatch_pending(self);
    }
}

static void dispatch_pending(GeezerArtwork *self)
{
    while (self->dispatched < 2 && !g_queue_is_empty(&self->pending)) {
        GTask *task = g_queue_pop_head(&self->pending);
        if (g_task_return_error_if_cancelled(task)) {
            g_object_unref(task);
            continue;
        }
        ArtworkRequest *request = g_task_get_task_data(task);
        if (request->kind != ARTWORK_TEXTURE &&
            request->generation != self->export_generation) {
            g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                   "Artwork export was superseded");
            g_object_unref(task);
            continue;
        }
        /* An earlier request may have populated this cover while it waited.
         * Reuse that texture without admitting another fetch or decode. */
        if (return_cached(self, task)) {
            g_object_unref(task);
            continue;
        }
        request->dispatched = TRUE;
        ++self->dispatched;
        g_task_run_in_thread(task, worker);
        g_object_unref(task);
    }
}

static void cache_entry_free(gpointer data)
{
    CacheEntry *entry = data;
    g_object_unref(entry->texture);
    g_free(entry);
}

static void result_free(gpointer data)
{
    ArtworkResult *result = data;
    if (!result) return;
    g_free(result->uri);
    g_free(result->file_uri);
    g_clear_pointer(&result->pixels, g_bytes_unref);
    g_clear_object(&result->texture);
    g_free(result);
}

static gboolean return_cached(GeezerArtwork *self, GTask *task)
{
    ArtworkRequest *request = g_task_get_task_data(task);
    /* A texture neither contains the encoded image nor proves that its disk
     * record still exists. Exports must obtain and validate their own bytes. */
    if (request->kind != ARTWORK_TEXTURE) return FALSE;
    CacheEntry *entry = lookup_cached(self, request->uri);
    if (!entry) return FALSE;
    entry->used = ++self->clock;
    ArtworkResult *result = g_new0(ArtworkResult, 1);
    result->uri = g_strdup(request->uri);
    result->texture = g_object_ref(entry->texture);
    result->freshness = entry->freshness;
    if (!g_log_writer_default_would_drop(G_LOG_LEVEL_DEBUG, "geezer-artwork"))
        g_log("geezer-artwork", G_LOG_LEVEL_DEBUG,
              "source=ram network_bytes=0 decode_us=0");
    g_task_return_pointer(task, result, result_free);
    return TRUE;
}

static void geezer_artwork_finalize(GObject *object)
{
    GeezerArtwork *self = GEEZER_ARTWORK(object);
    /* Every pending/dispatched task retains this object. None remain at
     * finalization; GTask owns worker lifetime, so no thread wait is needed. */
    g_hash_table_unref(self->cache);
    geezer_artwork_store_free(self->store);
    geezer_artwork_export_free(self->exporter);
    G_OBJECT_CLASS(geezer_artwork_parent_class)->finalize(object);
}

static void geezer_artwork_class_init(GeezerArtworkClass *klass)
{
    G_OBJECT_CLASS(klass)->finalize = geezer_artwork_finalize;
}

static void geezer_artwork_init(GeezerArtwork *self)
{
    self->cache = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, cache_entry_free);
    g_queue_init(&self->pending);
#ifdef GEEZER_TESTING
    /* Tests must opt into an isolated directory, never the user's cache. */
    self->store = geezer_artwork_store_new(NULL);
    self->exporter = geezer_artwork_export_new(NULL);
    self->test_now = -1;
#else
    const gchar *base = g_get_user_cache_dir();
    gchar *fallback = NULL;
    if (!g_path_is_absolute(base))
        base = fallback = g_build_filename(g_get_home_dir(), ".cache", NULL);
    gchar *directory = g_build_filename(base, "geezer", "artwork", NULL);
    self->store = geezer_artwork_store_new(directory);
    g_free(directory);
    directory = g_build_filename(base, "geezer", "mpris", NULL);
    self->exporter = geezer_artwork_export_new(directory);
    g_free(directory);
    g_free(fallback);
#endif
}

GeezerArtwork *geezer_artwork_new(void)
{
    return g_object_new(GEEZER_TYPE_ARTWORK, NULL);
}

static gboolean known_host(const gchar *host)
{
    static const gchar *hosts[] = {
        "e-cdn-images.dzcdn.net", "e-cdns-images.dzcdn.net",
        "cdn-images.dzcdn.net", "cdns-images.dzcdn.net"
    };
    for (guint i = 0; host && i < G_N_ELEMENTS(hosts); ++i)
        if (!g_ascii_strcasecmp(host, hosts[i])) return TRUE;
    return FALSE;
}

static gchar *normalize_uri(const gchar *input, ArtworkRequest *request)
{
    if (!input || strlen(input) > 4096) return NULL;
    if (geezer_template_image_valid(input)) {
        if (request && request->kind != ARTWORK_TEXTURE) return NULL;
        if (request) request->signed_uri = g_strdup(input);
        return g_strndup(input, strchr(input, '?') - input);
    }
    GUri *uri = g_uri_parse(input, G_URI_FLAGS_NONE, NULL);
    if (!uri) return NULL;
    gchar *result = NULL;
    const gchar *scheme = g_uri_get_scheme(uri), *path = g_uri_get_path(uri);
    gint port = g_uri_get_port(uri);
    if (!scheme || g_ascii_strcasecmp(scheme, "https") ||
        !known_host(g_uri_get_host(uri)) || g_uri_get_userinfo(uri) ||
        (port != -1 && port != 443) || !path || !g_str_has_prefix(path, "/images/"))
        goto done;
    gchar **parts = g_strsplit(path + strlen("/images/"), "/", 4);
    if (!parts[0] || !parts[1] || !parts[2] || parts[3]) goto free_parts;
    if (strcmp(parts[0], "cover") && strcmp(parts[0], "artist") &&
        strcmp(parts[0], "playlist") && strcmp(parts[0], "radio") &&
        strcmp(parts[0], "misc") && strcmp(parts[0], "user")) goto free_parts;
    if (!geezer_image_id_valid(parts[1])) {
        if (request && request->kind != ARTWORK_TEXTURE) goto free_parts;
        if (!geezer_playlist_mosaic_valid(parts[0], parts[1])) goto free_parts;
    }
    guint size = !strcmp(parts[0], "user") ? 64 : 256;
    result = g_strdup_printf("https://e-cdn-images.dzcdn.net/images/%s/%s/%ux%u-000000-80-0-0.jpg",
                             parts[0], parts[1], size, size);
free_parts:
    g_strfreev(parts);
done:
    g_uri_unref(uri);
    return result;
}

gboolean geezer_artwork_same_image(const gchar *first, const gchar *second)
{
    if (!g_strcmp0(first, second)) return TRUE;
    gchar *a = normalize_uri(first, NULL), *b = normalize_uri(second, NULL);
    gboolean same = a && b && !strcmp(a, b);
    g_free(a); g_free(b);
    return same;
}

static guint32 be32(const guint8 *bytes)
{
    return ((guint32)bytes[0] << 24) | ((guint32)bytes[1] << 16) |
           ((guint32)bytes[2] << 8) | bytes[3];
}

static gboolean dimensions(const guint8 *data, gsize size, guint *width, guint *height)
{
    static const guint8 png[] = {137, 80, 78, 71, 13, 10, 26, 10};
    if (size >= 24 && !memcmp(data, png, sizeof png) &&
        be32(data + 8) == 13 && !memcmp(data + 12, "IHDR", 4)) {
        *width = be32(data + 16); *height = be32(data + 20);
        return TRUE;
    }
    if (size < 4 || data[0] != 0xff || data[1] != 0xd8) return FALSE;
    for (gsize offset = 2; offset + 3 < size; ) {
        if (data[offset++] != 0xff) return FALSE;
        while (offset < size && data[offset] == 0xff) ++offset;
        if (offset >= size) return FALSE;
        guint marker = data[offset++];
        if (marker == 0xd9 || marker == 0xda) return FALSE;
        if (marker == 0x01 || (marker >= 0xd0 && marker <= 0xd7)) continue;
        if (offset + 2 > size) return FALSE;
        gsize length = ((gsize)data[offset] << 8) | data[offset + 1];
        if (length < 2 || length > size - offset) return FALSE;
        if (marker >= 0xc0 && marker <= 0xcf && marker != 0xc4 && marker != 0xc8 && marker != 0xcc) {
            if (length < 8) return FALSE;
            *height = ((guint)data[offset + 3] << 8) | data[offset + 4];
            *width = ((guint)data[offset + 5] << 8) | data[offset + 6];
            return TRUE;
        }
        offset += length;
    }
    return FALSE;
}

typedef struct { guint8 *pixels; guint width, height, channels; } Decoded;
typedef struct {
    struct jpeg_error_mgr standard;
    jmp_buf jump;
} JpegError;
typedef struct {
    struct jpeg_decompress_struct decoder;
    JpegError error;
    guint8 *pixels;
} JpegDecoder;

static void jpeg_error(j_common_ptr decoder)
{
    JpegError *error = (JpegError *)decoder->err;
    longjmp(error->jump, 1);
}

static void jpeg_quiet(j_common_ptr decoder) { (void)decoder; }

static gboolean decode_jpeg(const guint8 *bytes, gsize size, Decoded *output)
{
    /* Keep mutable cleanup state on the heap across libjpeg's longjmp. */
    JpegDecoder *state = g_new0(JpegDecoder, 1);
    state->decoder.err = jpeg_std_error(&state->error.standard);
    state->error.standard.error_exit = jpeg_error;
    state->error.standard.output_message = jpeg_quiet;
    if (setjmp(state->error.jump)) {
        jpeg_destroy_decompress(&state->decoder);
        g_free(state->pixels); g_free(state);
        return FALSE;
    }
    jpeg_create_decompress(&state->decoder);
    jpeg_mem_src(&state->decoder, bytes, size);
    jpeg_read_header(&state->decoder, TRUE);
    if (!state->decoder.image_width || !state->decoder.image_height ||
        state->decoder.image_width > MAX_SIDE || state->decoder.image_height > MAX_SIDE ||
        (guint64)state->decoder.image_width * state->decoder.image_height > MAX_PIXELS) {
        jpeg_destroy_decompress(&state->decoder); g_free(state);
        return FALSE;
    }
    state->decoder.out_color_space = JCS_RGB;
    state->decoder.scale_num = 1;
    state->decoder.scale_denom = 1;
    while (state->decoder.scale_denom < 8 &&
           MAX(state->decoder.image_width, state->decoder.image_height) /
                (state->decoder.scale_denom * 2) >= THUMB_SIDE)
        state->decoder.scale_denom *= 2;
    jpeg_start_decompress(&state->decoder);
    guint width = state->decoder.output_width, height = state->decoder.output_height;
    if (state->decoder.output_components != 3 || !width || !height ||
        (guint64)width * height > MAX_PIXELS) {
        jpeg_destroy_decompress(&state->decoder); g_free(state);
        return FALSE;
    }
    state->pixels = g_malloc((gsize)width * height * 3);
    while (state->decoder.output_scanline < height) {
        JSAMPROW row = state->pixels + (gsize)state->decoder.output_scanline * width * 3;
        if (jpeg_read_scanlines(&state->decoder, &row, 1) != 1) {
            jpeg_destroy_decompress(&state->decoder);
            g_free(state->pixels); g_free(state);
            return FALSE;
        }
    }
    jpeg_finish_decompress(&state->decoder);
    jpeg_destroy_decompress(&state->decoder);
    *output = (Decoded){state->pixels, width, height, 3};
    g_free(state);
    return TRUE;
}

static gboolean decode_png(const guint8 *bytes, gsize size, Decoded *output)
{
    png_image image = {0};
    image.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&image, bytes, size)) {
        png_image_free(&image);
        return FALSE;
    }
    if (!image.width || !image.height || image.width > MAX_SIDE || image.height > MAX_SIDE ||
        (guint64)image.width * image.height > MAX_PIXELS) {
        png_image_free(&image);
        return FALSE;
    }
    image.format = PNG_FORMAT_RGBA;
    guint8 *pixels = g_malloc(PNG_IMAGE_SIZE(image));
    if (!png_image_finish_read(&image, NULL, pixels, 0, NULL)) {
        png_image_free(&image); g_free(pixels);
        return FALSE;
    }
    *output = (Decoded){pixels, image.width, image.height, 4};
    png_image_free(&image);
    return TRUE;
}

static GBytes *thumbnail(Decoded *image, guint *width, guint *height)
{
    guint longest = MAX(image->width, image->height);
    *width = longest <= THUMB_SIDE ? image->width :
             MAX(1u, (image->width * THUMB_SIDE + longest / 2) / longest);
    *height = longest <= THUMB_SIDE ? image->height :
              MAX(1u, (image->height * THUMB_SIDE + longest / 2) / longest);
    if (*width == image->width && *height == image->height && image->channels == 4) {
        GBytes *result = g_bytes_new_take(image->pixels, (gsize)*width * *height * 4);
        image->pixels = NULL;
        return result;
    }
    guint8 *pixels = g_malloc((gsize)*width * *height * 4);
    if (*width == image->width && *height == image->height) {
        /* JPEG decoding yields RGB. At native thumbnail size every sample is
         * already final; adding opaque alpha needs no interpolation. */
        for (gsize i = 0; i < (gsize)*width * *height; ++i) {
            memcpy(pixels + i * 4, image->pixels + i * 3, 3);
            pixels[i * 4 + 3] = 255;
        }
        return g_bytes_new_take(pixels, (gsize)*width * *height * 4);
    }
    for (guint y = 0; y < *height; ++y) {
        double fy = MAX(0., ((y + .5) * image->height / *height) - .5);
        guint y0 = (guint)fy, y1 = MIN(y0 + 1, image->height - 1);
        double wy = fy - y0;
        for (guint x = 0; x < *width; ++x) {
            double fx = MAX(0., ((x + .5) * image->width / *width) - .5);
            guint x0 = (guint)fx, x1 = MIN(x0 + 1, image->width - 1);
            double wx = fx - x0;
            for (guint c = 0; c < 4; ++c) {
                guint8 *out = pixels + ((gsize)y * *width + x) * 4 + c;
                if (c >= image->channels) { *out = 255; continue; }
                double a = image->pixels[((gsize)y0 * image->width + x0) * image->channels + c];
                double b = image->pixels[((gsize)y0 * image->width + x1) * image->channels + c];
                double d = image->pixels[((gsize)y1 * image->width + x0) * image->channels + c];
                double e = image->pixels[((gsize)y1 * image->width + x1) * image->channels + c];
                *out = (guint8)((a + (b - a) * wx) * (1. - wy) +
                                (d + (e - d) * wx) * wy + .5);
            }
        }
    }
    return g_bytes_new_take(pixels, (gsize)*width * *height * 4);
}

static ArtworkResult *decode_bytes(GeezerArtwork *self, const ArtworkRequest *request,
                                   GBytes *bytes, GError **error)
{
#ifdef GEEZER_TESTING
    g_atomic_int_inc(&self->test_decodes);
#else
    (void)self;
#endif
    gsize size;
    const guint8 *raw = g_bytes_get_data(bytes, &size);
    guint width = 0, height = 0;
    if (size > GEEZER_ARTWORK_MAX_ENCODED_BYTES || !dimensions(raw, size, &width, &height) ||
        !width || !height || width > MAX_SIDE || height > MAX_SIDE ||
        (guint64)width * height > MAX_PIXELS) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                            "Artwork must be a bounded JPEG or PNG image");
        return NULL;
    }
    Decoded decoded = {0};
    gboolean decoded_ok = raw[0] == 137 ? decode_png(raw, size, &decoded) :
                                        decode_jpeg(raw, size, &decoded);
    if (!decoded_ok) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                            "Artwork JPEG or PNG data is invalid");
        return NULL;
    }
    ArtworkResult *result = g_new0(ArtworkResult, 1);
    /* MPRIS needs a full decode for validation, but exports the original bytes. */
    if (request->kind == ARTWORK_TEXTURE) {
        result->uri = g_strdup(request->uri);
        result->pixels = thumbnail(&decoded, &result->width, &result->height);
    }
    g_free(decoded.pixels);
    return result;
}

static void worker(GTask *task, gpointer source_object, gpointer task_data,
                   GCancellable *cancel)
{
    GeezerArtwork *self = source_object;
    ArtworkRequest *request = task_data;
    const gchar *uri = request->uri;
    if (g_task_return_error_if_cancelled(task)) return;
    if (request->kind == ARTWORK_EXPORT_CLEAR) {
        geezer_artwork_export_clear(self->exporter, request->generation, cancel);
        g_task_return_boolean(task, TRUE);
        return;
    }
    if (request->kind == ARTWORK_EXPORT_CHECK) {
        ArtworkResult *result = g_new0(ArtworkResult, 1);
        result->file_uri = geezer_artwork_export_current(self->exporter, request->generation, cancel);
        g_task_return_pointer(task, result, result_free);
        return;
    }
    gint64 started = g_get_monotonic_time(), decode_us = 0;
    GeezerArtworkFreshness freshness = {0};
    GBytes *bytes = geezer_artwork_store_read(self->store, uri, artwork_now(self),
        &freshness.stored_at, &freshness.fresh_until, cancel);
    ArtworkResult *result = NULL;
    GError *error = NULL;
    gboolean disk_hit = FALSE, stored = FALSE;
    gsize network_bytes = 0;
    if (g_task_return_error_if_cancelled(task)) {
        g_clear_pointer(&bytes, g_bytes_unref);
        return;
    }
    if (bytes) {
        freshness.reusable = TRUE;
        gint64 decode_started = g_get_monotonic_time();
        result = decode_bytes(self, request, bytes, &error);
        decode_us += g_get_monotonic_time() - decode_started;
        if (result) {
            disk_hit = TRUE;
        } else {
            /* A structurally intact record can still contain invalid pixels.
             * Remove it, then try the network once. Cancellation is never a
             * reason to turn a disk lookup into an additional HTTP request. */
            geezer_artwork_store_remove(self->store, uri, cancel);
            g_clear_pointer(&bytes, g_bytes_unref);
            g_clear_error(&error);
        }
    }
    if (g_task_return_error_if_cancelled(task)) {
        g_clear_pointer(&bytes, g_bytes_unref);
        result_free(result);
        return;
    }
    if (!result) {
        freshness = (GeezerArtworkFreshness){0};
        const gchar *url = request->signed_uri ? request->signed_uri : uri;
#ifdef GEEZER_TESTING
        if (self->test_fetch)
            bytes = self->test_fetch(url, cancel, self->test_data, &freshness, &error);
        else
#endif
            bytes = geezer_artwork_fetch(url, cancel, &freshness, &error);
        if (!bytes) {
            if (!error)
                g_set_error_literal(&error, G_IO_ERROR, G_IO_ERROR_FAILED, "Artwork unavailable");
            if (request->kind == ARTWORK_EXPORT)
                geezer_artwork_export_clear(self->exporter, request->generation, cancel);
            g_task_return_error(task, error);
            return;
        }
        if (g_task_return_error_if_cancelled(task)) {
            g_bytes_unref(bytes);
            return;
        }
        network_bytes = g_bytes_get_size(bytes);
        gint64 decode_started = g_get_monotonic_time();
        result = decode_bytes(self, request, bytes, &error);
        decode_us += g_get_monotonic_time() - decode_started;
        if (!result) {
            g_bytes_unref(bytes);
            if (request->kind == ARTWORK_EXPORT)
                geezer_artwork_export_clear(self->exporter, request->generation, cancel);
            g_task_return_error(task, error);
            return;
        }
        if (!cancel || !g_cancellable_is_cancelled(cancel)) {
            if (reusable(&freshness, artwork_now(self)))
                stored = geezer_artwork_store_write(self->store, uri, bytes,
                    freshness.stored_at, freshness.fresh_until, artwork_now(self), cancel);
            else
                geezer_artwork_store_remove(self->store, uri, cancel);
        }
    }
    if (request->kind == ARTWORK_EXPORT) {
        if (reusable(&freshness, artwork_now(self)))
            result->file_uri = geezer_artwork_export_write(self->exporter,
                request->generation, bytes, cancel, &error);
        else
            g_set_error_literal(&error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                                "Artwork policy does not allow a local export");
        if (!result->file_uri) {
            geezer_artwork_export_clear(self->exporter, request->generation, cancel);
            g_bytes_unref(bytes);
            result_free(result);
            if (!error)
                g_set_error_literal(&error, G_IO_ERROR, G_IO_ERROR_FAILED,
                                    "Artwork export unavailable");
            g_task_return_error(task, error);
            return;
        }
    }
    g_bytes_unref(bytes);
    if (g_task_return_error_if_cancelled(task)) {
        result_free(result);
        return;
    }
    result->freshness = freshness;
    /* Opt-in, bounded-shape diagnostics contain no URL, title or account data.
     * decode_us includes validation/conversion; load_us is admitted worker
     * time, not the later GTK frame presentation time. */
    if (!g_log_writer_default_would_drop(G_LOG_LEVEL_DEBUG, "geezer-artwork"))
        g_log("geezer-artwork", G_LOG_LEVEL_DEBUG,
              "source=%s network_bytes=%" G_GSIZE_FORMAT " decode_us=%" G_GINT64_FORMAT
              " load_us=%" G_GINT64_FORMAT " reusable=%s stored=%s",
              disk_hit ? "disk" : "network", network_bytes, decode_us,
              g_get_monotonic_time() - started,
              reusable(&freshness, artwork_now(self)) ? "yes" : "no",
              stored ? "yes" : "no");
    g_task_return_pointer(task, result, result_free);
}

static void request_async(GeezerArtwork *self, const gchar *uri,
                          GCancellable *cancellable, GAsyncReadyCallback callback,
                          gpointer user_data, ArtworkKind kind)
{
    g_return_if_fail(GEEZER_IS_ARTWORK(self));
    GTask *task = g_task_new(self, cancellable, request_completed, user_data);
    ArtworkRequest *request = g_new0(ArtworkRequest, 1);
    request->callback = callback;
    request->user_data = user_data;
    request->kind = kind;
    if (kind != ARTWORK_TEXTURE) {
        self->export_generation = geezer_artwork_export_begin(self->exporter);
        request->generation = self->export_generation;
    }
    g_task_set_task_data(task, request, request_free);
    gboolean needs_uri = kind == ARTWORK_EXPORT || kind == ARTWORK_TEXTURE;
    gchar *normalized = needs_uri ? normalize_uri(uri, request) : NULL;
    if (needs_uri && !normalized) {
        if (kind == ARTWORK_EXPORT) geezer_artwork_clear_export(self);
        g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                               "Artwork URL is not a recognized public Deezer image");
        g_object_unref(task);
        return;
    }
    request->uri = normalized;
    if (g_task_return_error_if_cancelled(task)) { g_object_unref(task); return; }
    if (return_cached(self, task)) {
        g_object_unref(task);
        return;
    }
    /* Queued requests contain only task metadata. Limiting the pool alone
     * would let completed decoded buffers grow without bound while GTK is
     * busy and unable to deliver their completion callbacks. */
    if (kind == ARTWORK_TEXTURE) g_queue_push_tail(&self->pending, task);
    else g_queue_push_head(&self->pending, task);
    dispatch_pending(self);
}

void geezer_artwork_load_async(GeezerArtwork *self, const gchar *uri,
                               GCancellable *cancellable,
                               GAsyncReadyCallback callback, gpointer user_data)
{
    request_async(self, uri, cancellable, callback, user_data, ARTWORK_TEXTURE);
}

void geezer_artwork_export_async(GeezerArtwork *self, const gchar *uri,
                                 GCancellable *cancellable,
                                 GAsyncReadyCallback callback, gpointer user_data)
{
    request_async(self, uri, cancellable, callback, user_data, ARTWORK_EXPORT);
}

void geezer_artwork_check_export_async(GeezerArtwork *self, GCancellable *cancel,
                                       GAsyncReadyCallback callback, gpointer data)
{
    request_async(self, NULL, cancel, callback, data, ARTWORK_EXPORT_CHECK);
}

gchar *geezer_artwork_export_finish(GeezerArtwork *self, GAsyncResult *result,
                                   GError **error)
{
    g_return_val_if_fail(g_task_is_valid(result, self), NULL);
    ArtworkResult *artwork = g_task_propagate_pointer(G_TASK(result), error);
    if (!artwork) return NULL;
    ArtworkRequest *request = g_task_get_task_data(G_TASK(result));
    if (request->generation != self->export_generation) {
        result_free(artwork);
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                            "Artwork export was superseded");
        return NULL;
    }
    gchar *uri = g_steal_pointer(&artwork->file_uri);
    result_free(artwork);
    return uri;
}

void geezer_artwork_clear_export(GeezerArtwork *self)
{
    /* Invalidation is immediate; cleanup stays within the same two admitted
     * workers. A process exit may leave bounded files for next-use cleanup. */
    request_async(self, NULL, NULL, NULL, NULL, ARTWORK_EXPORT_CLEAR);
}

static void insert_cache(GeezerArtwork *self, const gchar *uri, GdkTexture *texture,
                          const GeezerArtworkFreshness *freshness)
{
    if (!reusable(freshness, artwork_now(self))) return;
    if (g_hash_table_contains(self->cache, uri)) return;
    gsize bytes = (gsize)gdk_texture_get_width(texture) * gdk_texture_get_height(texture) * 4;
    while (g_hash_table_size(self->cache) &&
           (self->cache_bytes + bytes > CACHE_BYTES || g_hash_table_size(self->cache) >= CACHE_ENTRIES)) {
        GHashTableIter iterator;
        gpointer key, value, oldest_key = NULL;
        CacheEntry *oldest = NULL;
        g_hash_table_iter_init(&iterator, self->cache);
        while (g_hash_table_iter_next(&iterator, &key, &value)) {
            CacheEntry *entry = value;
            if (!oldest || entry->used < oldest->used) { oldest = entry; oldest_key = key; }
        }
        /* The loop guard established a nonempty table, and only this main
         * context can change it while we choose the least-recently-used entry. */
        g_assert(oldest != NULL);
        self->cache_bytes -= oldest->bytes;
        g_hash_table_remove(self->cache, oldest_key);
    }
    CacheEntry *entry = g_new0(CacheEntry, 1);
    entry->texture = g_object_ref(texture);
    entry->bytes = bytes;
    entry->used = ++self->clock;
    entry->freshness = *freshness;
    g_hash_table_insert(self->cache, g_strdup(uri), entry);
    self->cache_bytes += bytes;
}

GdkTexture *geezer_artwork_load_finish(GeezerArtwork *self, GAsyncResult *result,
                                      GError **error)
{
    g_return_val_if_fail(g_task_is_valid(result, self), NULL);
    ArtworkResult *artwork = g_task_propagate_pointer(G_TASK(result), error);
    if (!artwork) return NULL;
    GdkTexture *texture;
    /* Other requests for this URI may have populated the cache while this
     * task was decoding. Share that texture instead of giving each caller
     * an independent pixel buffer outside the cache's memory bound. */
    /* An older, delayed cache-hit result must not evict a newer fresh entry.
     * Non-reusable responses remain private to their caller; they neither
     * supply nor borrow a texture from a separately eligible response. */
    CacheEntry *entry = artwork->freshness.reusable ?
                        lookup_cached(self, artwork->uri) : NULL;
    if (entry) {
        entry->used = ++self->clock;
        texture = g_object_ref(entry->texture);
    } else if (artwork->texture) {
        /* A cache-hit result still owns its texture if the entry was evicted
         * before its callback ran. Reinsert it through the normal LRU path. */
        texture = g_object_ref(artwork->texture);
    } else {
        texture = gdk_memory_texture_new(artwork->width, artwork->height,
            GDK_MEMORY_R8G8B8A8, artwork->pixels, (gsize)artwork->width * 4);
    }
    insert_cache(self, artwork->uri, texture, &artwork->freshness);
    result_free(artwork);
    return texture;
}

#ifdef GEEZER_TESTING
void geezer_artwork_test_set_fetch(GeezerArtwork *self, GeezerArtworkTestFetch fetch,
                                  gpointer user_data)
{
    g_return_if_fail(self->dispatched == 0 && g_queue_is_empty(&self->pending));
    self->test_fetch = fetch;
    self->test_data = user_data;
}

void geezer_artwork_test_set_directory(GeezerArtwork *self, const gchar *directory)
{
    g_return_if_fail(self->dispatched == 0 && g_queue_is_empty(&self->pending));
    geezer_artwork_store_free(self->store);
    self->store = geezer_artwork_store_new(directory);
}

void geezer_artwork_test_set_export_directory(GeezerArtwork *self, const gchar *directory)
{
    g_return_if_fail(self->dispatched == 0 && g_queue_is_empty(&self->pending));
    geezer_artwork_export_free(self->exporter);
    self->exporter = geezer_artwork_export_new(directory);
    self->export_generation = 0;
}

void geezer_artwork_test_set_time(GeezerArtwork *self, gint64 now)
{
    g_return_if_fail(self->dispatched == 0 && g_queue_is_empty(&self->pending));
    self->test_now = now;
}

guint geezer_artwork_test_decode_count(GeezerArtwork *self)
{
    return (guint)g_atomic_int_get(&self->test_decodes);
}

gsize geezer_artwork_test_cache_bytes(GeezerArtwork *self) { return self->cache_bytes; }
guint geezer_artwork_test_cache_count(GeezerArtwork *self) { return g_hash_table_size(self->cache); }
#endif
