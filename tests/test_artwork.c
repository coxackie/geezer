#include "artwork.h"
#include "artwork_store.h"
#include "test_helpers.h"

#include <curl/curl.h>
#include <glib/gstdio.h>
#include <stdio.h>
#include <jpeglib.h>
#include <png.h>
#include <string.h>

static const gchar image_uri[] =
    "https://e-cdns-images.dzcdn.net/images/cover/0123456789abcdef0123456789abcdef/1024x1024.jpg";

typedef struct {
    GBytes *bytes;
    gint calls;
    gint active;
    gint peak;
    gboolean slow;
    gboolean explicit_freshness;
    GeezerArtworkFreshness freshness;
    const gchar *expected_uri;
} Fixture;

static GBytes *fetch(const gchar *uri, GCancellable *cancel, gpointer data,
                     GeezerArtworkFreshness *freshness, GError **error)
{
    Fixture *fixture = data;
    g_atomic_int_inc(&fixture->calls);
    gint active = g_atomic_int_add(&fixture->active, 1) + 1;
    gint previous;
    do { previous = g_atomic_int_get(&fixture->peak); }
    while (active > previous && !g_atomic_int_compare_and_exchange(&fixture->peak, previous, active));
    if (fixture->expected_uri) {
        g_assert_cmpstr(uri, ==, fixture->expected_uri);
    } else {
        g_assert_true(g_str_has_prefix(uri, "https://e-cdn-images.dzcdn.net/images/"));
        g_assert_nonnull(strstr(uri, strstr(uri, "/images/user/") ?
            "/64x64-000000-80-0-0.jpg" : "/256x256-000000-80-0-0.jpg"));
        g_assert_null(strchr(uri, '?'));
    }
    if (fixture->slow) {
        for (guint i = 0; i < 15; ++i) {
            if (cancel && g_cancellable_is_cancelled(cancel)) break;
            g_usleep(10000);
        }
    }
    g_atomic_int_add(&fixture->active, -1);
    if (cancel && g_cancellable_set_error_if_cancelled(cancel, error)) return NULL;
    gint64 now = g_get_real_time() / G_USEC_PER_SEC;
    *freshness = fixture->explicit_freshness ? fixture->freshness :
                 (GeezerArtworkFreshness){TRUE, now, now + 3600};
    return g_bytes_ref(fixture->bytes);
}

static GBytes *encode_image(const gchar *format, gint width, gint height, guint8 *pixels)
{
    GBytes *result;
    if (!strcmp(format, "png")) {
        png_image image = {0};
        image.version = PNG_IMAGE_VERSION;
        image.width = width; image.height = height; image.format = PNG_FORMAT_RGB;
        png_alloc_size_t length = 0;
        g_assert_true(png_image_write_to_memory(&image, NULL, &length, FALSE, pixels, 0, NULL));
        guint8 *data = g_malloc(length);
        g_assert_true(png_image_write_to_memory(&image, data, &length, FALSE, pixels, 0, NULL));
        result = g_bytes_new_take(data, length);
    } else {
        struct jpeg_compress_struct encoder = {0};
        struct jpeg_error_mgr error;
        encoder.err = jpeg_std_error(&error);
        jpeg_create_compress(&encoder);
        unsigned char *data = NULL;
        unsigned long length = 0;
        jpeg_mem_dest(&encoder, &data, &length);
        encoder.image_width = width; encoder.image_height = height;
        encoder.input_components = 3; encoder.in_color_space = JCS_RGB;
        jpeg_set_defaults(&encoder);
        jpeg_start_compress(&encoder, TRUE);
        while (encoder.next_scanline < encoder.image_height) {
            JSAMPROW row = pixels + (gsize)encoder.next_scanline * width * 3;
            g_assert_cmpuint(jpeg_write_scanlines(&encoder, &row, 1), ==, 1);
        }
        jpeg_finish_compress(&encoder);
        jpeg_destroy_compress(&encoder);
        result = g_bytes_new_take(data, length);
    }
    return result;
}

static GBytes *image_bytes(const gchar *format, gint width, gint height)
{
    guint8 *pixels = g_malloc((gsize)width * height * 3);
    for (gsize i = 0; i < (gsize)width * height; ++i) {
        pixels[i * 3] = 0x33;
        pixels[i * 3 + 1] = 0x66;
        pixels[i * 3 + 2] = 0x99;
    }
    GBytes *result = encode_image(format, width, height, pixels);
    g_free(pixels);
    return result;
}

typedef struct {
    GMainLoop *loop;
    GdkTexture *texture;
    GError *error;
} Wait;

static gboolean timeout(gpointer data)
{
    (void)data;
    g_error("Artwork fixture callback timed out");
    return G_SOURCE_REMOVE;
}

static void ready(GObject *source, GAsyncResult *result, gpointer data)
{
    Wait *wait = data;
    wait->texture = geezer_artwork_load_finish(GEEZER_ARTWORK(source), result, &wait->error);
    g_main_loop_quit(wait->loop);
}

static GdkTexture *load_wait(GeezerArtwork *artwork, const gchar *uri,
                             GCancellable *cancel, GError **error)
{
    Wait wait = {.loop = g_main_loop_new(NULL, FALSE)};
    guint timer = g_timeout_add_seconds(5, timeout, NULL);
    geezer_artwork_load_async(artwork, uri, cancel, ready, &wait);
    g_main_loop_run(wait.loop);
    g_source_remove(timer);
    g_main_loop_unref(wait.loop);
    if (wait.error) g_propagate_error(error, wait.error);
    return wait.texture;
}

static void test_decode_scale_cache(void)
{
    Fixture fixture = {.bytes = image_bytes("png", 512, 256)};
    GeezerArtwork *artwork = geezer_artwork_new();
    geezer_artwork_test_set_fetch(artwork, fetch, &fixture);
    GError *error = NULL;
    GdkTexture *first = load_wait(artwork, image_uri, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(first);
    g_assert_cmpint(gdk_texture_get_width(first), ==, 256);
    g_assert_cmpint(gdk_texture_get_height(first), ==, 128);
    GdkTexture *second = load_wait(artwork, image_uri, NULL, &error);
    g_assert_no_error(error);
    g_assert_true(first == second);
    g_assert_cmpint(fixture.calls, ==, 1);
    g_assert_cmpuint(geezer_artwork_test_cache_count(artwork), ==, 1);
    g_assert_cmpuint(geezer_artwork_test_cache_bytes(artwork), ==, 256 * 128 * 4);
    g_object_unref(second); g_object_unref(first);
    g_object_unref(artwork); g_bytes_unref(fixture.bytes);

    fixture = (Fixture){.bytes = image_bytes("jpeg", 60, 40)};
    artwork = geezer_artwork_new();
    geezer_artwork_test_set_fetch(artwork, fetch, &fixture);
    first = load_wait(artwork, image_uri, NULL, &error);
    g_assert_no_error(error);
    g_assert_cmpint(gdk_texture_get_width(first), ==, 60);
    g_assert_cmpint(gdk_texture_get_height(first), ==, 40);
    g_object_unref(first); g_object_unref(artwork); g_bytes_unref(fixture.bytes);
}

static void test_native_jpeg_pixels(void)
{
    const guint sizes[][2] = {{1, 1}, {60, 40}, {64, 64}, {255, 127}, {256, 256}};
    for (guint n = 0; n < G_N_ELEMENTS(sizes); ++n) {
        guint width = sizes[n][0], height = sizes[n][1];
        guint8 *pixels = g_malloc((gsize)width * height * 3);
        for (gsize i = 0; i < (gsize)width * height; ++i) {
            pixels[i * 3] = (i * 17 + 31) % 256;
            pixels[i * 3 + 1] = (i * 29 + 71) % 256;
            pixels[i * 3 + 2] = (i * 41 + 113) % 256;
        }
        Fixture fixture = {.bytes = encode_image("jpeg", width, height, pixels)};
        g_free(pixels);
        GeezerArtwork *artwork = geezer_artwork_new();
        geezer_artwork_test_set_fetch(artwork, fetch, &fixture);
        GError *error = NULL;
        GdkTexture *texture = load_wait(artwork, image_uri, NULL, &error);
        g_assert_no_error(error);
        g_assert_nonnull(texture);
        g_assert_cmpuint(gdk_texture_get_width(texture), ==, width);
        g_assert_cmpuint(gdk_texture_get_height(texture), ==, height);
        GdkTextureDownloader *downloader = gdk_texture_downloader_new(texture);
        gdk_texture_downloader_set_format(downloader, GDK_MEMORY_R8G8B8A8);
        gsize stride;
        GBytes *rgba = gdk_texture_downloader_download_bytes(downloader, &stride);
        const guint8 *actual = g_bytes_get_data(rgba, NULL);
        /* Compare every channel with the independent JPEG RGB output, rather
         * than with the lossy encoder input or a copy of our conversion loop. */
        struct jpeg_decompress_struct decoder = {0};
        struct jpeg_error_mgr errors;
        decoder.err = jpeg_std_error(&errors);
        jpeg_create_decompress(&decoder);
        gsize size;
        const guint8 *encoded = g_bytes_get_data(fixture.bytes, &size);
        jpeg_mem_src(&decoder, encoded, size);
        g_assert_cmpint(jpeg_read_header(&decoder, TRUE), ==, JPEG_HEADER_OK);
        decoder.out_color_space = JCS_RGB;
        jpeg_start_decompress(&decoder);
        guint8 *row = g_malloc(width * 3);
        while (decoder.output_scanline < height) {
            guint y = decoder.output_scanline;
            g_assert_cmpuint(jpeg_read_scanlines(&decoder, &row, 1), ==, 1);
            for (guint x = 0; x < width; ++x) {
                g_assert_cmpmem(actual + y * stride + x * 4, 3, row + x * 3, 3);
                g_assert_cmpuint(actual[y * stride + x * 4 + 3], ==, 255);
            }
        }
        jpeg_finish_decompress(&decoder);
        jpeg_destroy_decompress(&decoder);
        g_free(row);
        g_bytes_unref(rgba);
        gdk_texture_downloader_free(downloader);
        g_object_unref(texture);
        g_object_unref(artwork);
        g_bytes_unref(fixture.bytes);
    }
}

static void test_url_policy(void)
{
    g_assert_true(geezer_artwork_same_image(image_uri,
        "https://cdn-images.dzcdn.net/images/cover/0123456789abcdef0123456789abcdef/256.jpg"));
    g_assert_false(geezer_artwork_same_image(image_uri,
        "https://cdn-images.dzcdn.net/images/artist/0123456789abcdef0123456789abcdef/256.jpg"));
    g_assert_false(geezer_artwork_same_image(image_uri, "file:///local/image.png"));
    g_assert_false(geezer_artwork_same_image(image_uri, NULL));
    const gchar *invalid[] = {
        "http://e-cdn-images.dzcdn.net/images/cover/0123456789abcdef0123456789abcdef/128.jpg",
        "https://example.test/images/cover/0123456789abcdef0123456789abcdef/128.jpg",
        "https://token@e-cdn-images.dzcdn.net/images/cover/0123456789abcdef0123456789abcdef/128.jpg",
        "https://e-cdn-images.dzcdn.net:8443/images/cover/0123456789abcdef0123456789abcdef/128.jpg",
        "file:///local/image.png",
        "https://e-cdn-images.dzcdn.net/images/cover/not-a-hash/128.jpg",
        "https://e-cdn-images.dzcdn.net/images/user/not-a-hash/64.jpg",
        "http://cdn-images.dzcdn.net/images/template/daily/340/image.jpg?hdnea=test",
        "https://e-cdn-images.dzcdn.net/images/template/daily/340/image.jpg?hdnea=test",
        "https://cdn-images.dzcdn.net/images/template/../340/image.jpg?hdnea=test",
        "https://cdn-images.dzcdn.net/images/template/daily/340/../image.jpg?hdnea=test",
        "https://cdn-images.dzcdn.net/images/template/daily/500/image.jpg?hdnea=test",
        "https://cdn-images.dzcdn.net/images/template/daily/340/image.jpg",
        "https://cdn-images.dzcdn.net/images/template/daily/340/image.jpg?hdnea=",
        "https://cdn-images.dzcdn.net/images/template/daily/340/image.jpg?hdnea=bad token",
        "https://cdn-images.dzcdn.net/images/template/daily/340/image.jpg?hdnea=test&extra=1",
        "https://cdn-images.dzcdn.net/images/template/daily/340/image.jpg?hdnea=test#fragment"
    };
    Fixture fixture = {.bytes = image_bytes("png", 1, 1)};
    GeezerArtwork *artwork = geezer_artwork_new();
    geezer_artwork_test_set_fetch(artwork, fetch, &fixture);
    for (guint i = 0; i < G_N_ELEMENTS(invalid); ++i) {
        GError *error = NULL;
        g_assert_null(load_wait(artwork, invalid[i], NULL, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
        g_clear_error(&error);
    }
    g_assert_cmpint(fixture.calls, ==, 0);
    GError *error = NULL;
    gchar *query_uri = g_strconcat(image_uri, "?ignored=synthetic-private-value", NULL);
    GdkTexture *texture = load_wait(artwork, query_uri, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(texture);
    g_object_unref(texture); g_free(query_uri);
    const gchar *avatar = "https://e-cdns-images.dzcdn.net/images/user/0123456789abcdef0123456789abcdef/1024.jpg";
    texture = load_wait(artwork, avatar, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(texture);
    g_object_unref(texture);
    texture = load_wait(artwork, "https://e-cdn-images.dzcdn.net/images/user/0123456789abcdef0123456789abcdef/64.jpg", NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(texture);
    g_assert_cmpint(fixture.calls, ==, 2); /* Cover and avatar have separate cache keys; avatar sizes share one. */
    g_object_unref(texture);
    g_object_unref(artwork); g_bytes_unref(fixture.bytes);
}

static void test_limits_and_malformed(void)
{
    GBytes *valid = image_bytes("png", 1, 1);
    gsize size;
    const guint8 *data = g_bytes_get_data(valid, &size);
    guint8 *oversized = g_memdup2(data, size);
    /* Width 4096: rejected from the header before image decoder allocation. */
    oversized[16] = 0; oversized[17] = 0; oversized[18] = 16; oversized[19] = 0;
    Fixture fixture = {.bytes = g_bytes_new_take(oversized, size)};
    GeezerArtwork *artwork = geezer_artwork_new();
    geezer_artwork_test_set_fetch(artwork, fetch, &fixture);
    GError *error = NULL;
    g_assert_null(load_wait(artwork, image_uri, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
    g_clear_error(&error);
    g_bytes_unref(fixture.bytes);
    fixture.bytes = g_bytes_new_static("not an image", 12);
    g_assert_null(load_wait(artwork, image_uri, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
    g_clear_error(&error);
    g_bytes_unref(fixture.bytes);
    fixture.bytes = g_bytes_new_take(g_malloc0(1024 * 1024 + 1), 1024 * 1024 + 1);
    g_assert_null(load_wait(artwork, image_uri, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
    g_clear_error(&error);
    g_assert_cmpuint(geezer_artwork_test_cache_count(artwork), ==, 0);
    g_object_unref(artwork); g_bytes_unref(fixture.bytes); g_bytes_unref(valid);
}

static void texture_finalized(gpointer data, GObject *object)
{
    (void)object;
    ++*(guint *)data;
}

static void test_cache_eviction(void)
{
    Fixture fixture = {.bytes = image_bytes("png", 256, 256)};
    GeezerArtwork *artwork = geezer_artwork_new();
    geezer_artwork_test_set_fetch(artwork, fetch, &fixture);
    guint created = 0, destroyed = 0;
    for (guint i = 0; i < 70; ++i) {
        gchar *uri = g_strdup_printf("https://e-cdn-images.dzcdn.net/images/cover/%032x/128.jpg", i);
        GError *error = NULL;
        GdkTexture *texture = load_wait(artwork, uri, NULL, &error);
        g_assert_no_error(error);
        g_assert_nonnull(texture);
        ++created;
        g_object_weak_ref(G_OBJECT(texture), texture_finalized, &destroyed);
        g_object_unref(texture); g_free(uri);
        g_assert_cmpuint(created - destroyed, ==, MIN(created, 64u));
    }
    g_assert_cmpuint(geezer_artwork_test_cache_count(artwork), ==, 64);
    g_assert_cmpuint(geezer_artwork_test_cache_bytes(artwork), <=, 16 * 1024 * 1024);
    guint before = (guint)fixture.calls;
    GError *error = NULL;
    GdkTexture *texture = load_wait(artwork,
        "https://e-cdn-images.dzcdn.net/images/cover/00000000000000000000000000000000/128.jpg", NULL, &error);
    g_assert_no_error(error);
    g_assert_cmpuint((guint)fixture.calls, ==, before + 1);
    ++created;
    g_object_weak_ref(G_OBJECT(texture), texture_finalized, &destroyed);
    g_object_unref(texture);
    g_assert_cmpuint(created - destroyed, ==, 64);
    g_object_unref(artwork);
    g_assert_cmpuint(destroyed, ==, created);
    g_bytes_unref(fixture.bytes);
}

typedef struct {
    GMainLoop *loop;
    GPtrArray *textures;
    guint remaining, cancelled;
} SharedBatch;

static void shared_ready(GObject *source, GAsyncResult *result, gpointer data)
{
    SharedBatch *batch = data;
    GError *error = NULL;
    GdkTexture *texture = geezer_artwork_load_finish(GEEZER_ARTWORK(source), result, &error);
    if (error) {
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
        g_assert_null(texture);
        ++batch->cancelled;
        g_clear_error(&error);
    } else {
        g_assert_nonnull(texture);
        g_ptr_array_add(batch->textures, texture);
    }
    if (!--batch->remaining) g_main_loop_quit(batch->loop);
}

static void test_shared_miss_completions(void)
{
    Fixture fixture = {.bytes = image_bytes("png", 256, 256)};
    GeezerArtwork *artwork = geezer_artwork_new();
    geezer_artwork_test_set_fetch(artwork, fetch, &fixture);
    SharedBatch batch = {.loop = g_main_loop_new(NULL, FALSE),
        .textures = g_ptr_array_new_with_free_func(g_object_unref), .remaining = 100};
    GCancellable *cancel = g_cancellable_new();
    /* No callback runs until all requests have missed the still-empty cache.
     * Cancelling some callers must not cancel or poison the others. */
    for (guint i = 0; i < 100; ++i)
        geezer_artwork_load_async(artwork, image_uri, i % 4 == 0 ? cancel : NULL,
                                 shared_ready, &batch);
    g_assert_cmpuint(geezer_artwork_test_cache_count(artwork), ==, 0);
    g_cancellable_cancel(cancel);
    guint timer = g_timeout_add_seconds(5, timeout, NULL);
    g_main_loop_run(batch.loop);
    g_source_remove(timer);
    g_assert_cmpuint(batch.cancelled, ==, 25);
    g_assert_cmpuint(batch.textures->len, ==, 75);
    GdkTexture *first = g_ptr_array_index(batch.textures, 0);
    for (guint i = 1; i < batch.textures->len; ++i)
        g_assert_true(g_ptr_array_index(batch.textures, i) == first);
    g_assert_cmpuint(geezer_artwork_test_cache_count(artwork), ==, 1);
    g_assert_cmpuint(geezer_artwork_test_cache_bytes(artwork), ==, 256 * 256 * 4);
    g_assert_cmpint(fixture.active, ==, 0);
    g_assert_cmpint(fixture.peak, <=, 2);
    guint destroyed = 0;
    g_object_weak_ref(G_OBJECT(first), texture_finalized, &destroyed);
    g_ptr_array_unref(batch.textures);
    g_assert_cmpuint(destroyed, ==, 0); /* The cache remains the sole owner. */
    g_object_unref(artwork);
    g_assert_cmpuint(destroyed, ==, 1);
    g_object_unref(cancel);
    g_main_loop_unref(batch.loop);
    g_bytes_unref(fixture.bytes);
}

static void test_cached_result_after_eviction(void)
{
    Fixture fixture = {.bytes = image_bytes("png", 256, 256)};
    GeezerArtwork *artwork = geezer_artwork_new();
    geezer_artwork_test_set_fetch(artwork, fetch, &fixture);
    GError *error = NULL;
    GdkTexture *first = load_wait(artwork, image_uri, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(first);
    GdkTexture *weak_first = first;
    g_object_add_weak_pointer(G_OBJECT(first), (gpointer *)&weak_first);
    g_object_unref(first);

    /* Hold a cache-hit result on another context, then evict its URI before
     * finish() runs. The result's own texture reference remains valid. */
    GMainContext *context = g_main_context_new();
    Wait wait = {.loop = g_main_loop_new(context, FALSE)};
    g_main_context_push_thread_default(context);
    geezer_artwork_load_async(artwork, image_uri, NULL, ready, &wait);
    g_main_context_pop_thread_default(context);
    for (guint i = 0; i < 64; ++i) {
        gchar *uri = g_strdup_printf("https://e-cdn-images.dzcdn.net/images/cover/%032x/128.jpg", i);
        GdkTexture *texture = load_wait(artwork, uri, NULL, &error);
        g_assert_no_error(error);
        g_assert_nonnull(texture);
        g_object_unref(texture);
        g_free(uri);
    }
    g_assert_nonnull(weak_first);
    g_assert_cmpuint(geezer_artwork_test_cache_count(artwork), ==, 64);
    g_assert_cmpint(fixture.calls, ==, 65);
    GSource *timer = g_timeout_source_new_seconds(5);
    g_source_set_callback(timer, timeout, NULL, NULL);
    g_source_attach(timer, context);
    g_main_loop_run(wait.loop);
    g_source_destroy(timer);
    g_source_unref(timer);
    g_assert_no_error(wait.error);
    g_assert_true(wait.texture == weak_first);
    g_assert_cmpint(fixture.calls, ==, 65);
    g_object_unref(wait.texture);
    g_main_loop_unref(wait.loop);
    g_main_context_unref(context);
    g_object_unref(artwork);
    g_assert_null(weak_first);
    g_bytes_unref(fixture.bytes);
}


typedef struct {
    Fixture fixture;
    GMutex mutex;
    GCond condition;
    guint entered;
    gboolean released, fail;
} AdmissionFetch;

static GBytes *admission_fetch(const gchar *uri, GCancellable *cancel,
                               gpointer data, GeezerArtworkFreshness *freshness,
                               GError **error)
{
    AdmissionFetch *gate = data;
    g_mutex_lock(&gate->mutex);
    ++gate->entered;
    g_cond_broadcast(&gate->condition);
    while (!gate->released) g_cond_wait(&gate->condition, &gate->mutex);
    g_mutex_unlock(&gate->mutex);
    GBytes *bytes = fetch(uri, cancel, &gate->fixture, freshness, error);
    if (bytes && gate->fail) {
        g_bytes_unref(bytes);
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Synthetic artwork failure");
        return NULL;
    }
    return bytes;
}

static void admission_init(AdmissionFetch *gate, gboolean released)
{
    memset(gate, 0, sizeof *gate);
    gate->fixture.bytes = image_bytes("png", 16, 16);
    gate->released = released;
    g_mutex_init(&gate->mutex);
    g_cond_init(&gate->condition);
}

static void admission_clear(AdmissionFetch *gate)
{
    g_assert_cmpint(g_atomic_int_get(&gate->fixture.active), ==, 0);
    g_bytes_unref(gate->fixture.bytes);
    g_mutex_clear(&gate->mutex);
    g_cond_clear(&gate->condition);
}

static void admission_wait_entered(AdmissionFetch *gate, guint count)
{
    gint64 deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
    g_mutex_lock(&gate->mutex);
    while (gate->entered < count)
        g_assert_true(g_cond_wait_until(&gate->condition, &gate->mutex, deadline));
    g_mutex_unlock(&gate->mutex);
}

static void admission_release(AdmissionFetch *gate)
{
    g_mutex_lock(&gate->mutex);
    gate->released = TRUE;
    g_cond_broadcast(&gate->condition);
    g_mutex_unlock(&gate->mutex);
}

typedef struct {
    GMainLoop *loop;
    GMainContext *context;
    guint remaining, succeeded, cancelled, failed;
    gboolean reenter, release_source;
} AdmissionBatch;

static void admission_ready(GObject *source, GAsyncResult *result, gpointer data)
{
    AdmissionBatch *batch = data;
    g_assert_true(g_async_result_get_user_data(result) == data);
    g_assert_true(g_main_context_is_owner(batch->context ? batch->context : g_main_context_default()));
    GError *error = NULL;
    GdkTexture *texture = geezer_artwork_load_finish(GEEZER_ARTWORK(source), result, &error);
    if (error) {
        g_assert_null(texture);
        if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) ++batch->cancelled;
        else {
            g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
            ++batch->failed;
        }
        g_clear_error(&error);
    } else {
        g_assert_nonnull(texture);
        ++batch->succeeded;
        g_object_unref(texture);
    }
    if (batch->reenter) {
        batch->reenter = FALSE;
        ++batch->remaining;
        geezer_artwork_load_async(GEEZER_ARTWORK(source),
            "https://e-cdn-images.dzcdn.net/images/cover/ffffffffffffffffffffffffffffffff/128.jpg",
            NULL, admission_ready, batch);
    }
    if (batch->release_source) {
        batch->release_source = FALSE;
        /* GTask source ownership must keep pending requests valid after
         * the caller drops its last ordinary reference from a callback. */
        g_object_unref(source);
    }
    if (!--batch->remaining) g_main_loop_quit(batch->loop);
}

static void admission_run(AdmissionBatch *batch)
{
    GSource *timer = g_timeout_source_new_seconds(5);
    g_source_set_callback(timer, timeout, NULL, NULL);
    g_source_attach(timer, batch->context);
    g_main_loop_run(batch->loop);
    g_source_destroy(timer);
    g_source_unref(timer);
}

static void admission_request(GeezerArtwork *artwork, guint id, GCancellable *cancel,
                               GAsyncReadyCallback callback, gpointer data)
{
    gchar *uri = g_strdup_printf("https://e-cdn-images.dzcdn.net/images/cover/%032x/128.jpg", id);
    geezer_artwork_load_async(artwork, uri, cancel, callback, data);
    g_free(uri);
}

static void test_bounded_dispatch(void)
{
    AdmissionFetch gate;
    admission_init(&gate, FALSE);
    GeezerArtwork *artwork = geezer_artwork_new();
    geezer_artwork_test_set_fetch(artwork, admission_fetch, &gate);
    AdmissionBatch batch = {.loop = g_main_loop_new(NULL, FALSE), .remaining = 385};
    for (guint i = 0; i < batch.remaining; ++i)
        admission_request(artwork, i, NULL, admission_ready, &batch);
    admission_wait_entered(&gate, 2);
    admission_release(&gate);
    /* The two tiny decodes may finish, but no callback context runs here.
     * The old pool-only limit starts a third fetch as soon as a worker is
     * free. The delivery-bound scheduler must keep that request pending. */
    gint64 deadline = g_get_monotonic_time() + 250 * G_TIME_SPAN_MILLISECOND;
    g_mutex_lock(&gate.mutex);
    while (gate.entered == 2 &&
           g_cond_wait_until(&gate.condition, &gate.mutex, deadline)) {}
    g_assert_cmpuint(gate.entered, ==, 2);
    g_mutex_unlock(&gate.mutex);
    g_assert_cmpuint(batch.succeeded, ==, 0);
    admission_run(&batch);
    g_assert_cmpuint(batch.succeeded, ==, 385);
    g_assert_cmpuint(batch.failed + batch.cancelled, ==, 0);
    g_assert_cmpint(g_atomic_int_get(&gate.fixture.calls), ==, 385);
    g_assert_cmpint(g_atomic_int_get(&gate.fixture.peak), <=, 2);
    g_object_unref(artwork);
    g_main_loop_unref(batch.loop);
    admission_clear(&gate);
}

static void test_queued_cancellation(void)
{
    AdmissionFetch gate;
    admission_init(&gate, FALSE);
    GeezerArtwork *artwork = geezer_artwork_new();
    geezer_artwork_test_set_fetch(artwork, admission_fetch, &gate);
    GCancellable *cancel = g_cancellable_new();
    AdmissionBatch batch = {.loop = g_main_loop_new(NULL, FALSE), .remaining = 40};
    for (guint i = 0; i < batch.remaining; ++i)
        admission_request(artwork, i, i < 2 ? NULL : cancel, admission_ready, &batch);
    admission_wait_entered(&gate, 2);
    g_cancellable_cancel(cancel);
    admission_release(&gate);
    admission_run(&batch);
    g_assert_cmpuint(batch.succeeded, ==, 2);
    g_assert_cmpuint(batch.cancelled, ==, 38);
    g_assert_cmpuint(batch.failed, ==, 0);
    g_assert_cmpint(g_atomic_int_get(&gate.fixture.calls), ==, 2);
    g_object_unref(cancel);
    g_object_unref(artwork);
    g_main_loop_unref(batch.loop);
    admission_clear(&gate);
}

static void test_queued_shared_cover(void)
{
    AdmissionFetch gate;
    admission_init(&gate, FALSE);
    GeezerArtwork *artwork = geezer_artwork_new();
    geezer_artwork_test_set_fetch(artwork, admission_fetch, &gate);
    SharedBatch batch = {.loop = g_main_loop_new(NULL, FALSE),
        .textures = g_ptr_array_new_with_free_func(g_object_unref), .remaining = 20};
    GCancellable *cancel = g_cancellable_new();
    /* Admit two misses before delivering either result. Every queued request
     * refers to the same cover, so later dispatch can reuse the first result.
     * Cancelled callers must still fail even once that cover is cached. */
    for (guint i = 0; i < 20; ++i)
        geezer_artwork_load_async(artwork, image_uri, i % 4 == 2 ? cancel : NULL,
                                 shared_ready, &batch);
    admission_wait_entered(&gate, 2);
    g_assert_cmpuint(geezer_artwork_test_cache_count(artwork), ==, 0);
    g_cancellable_cancel(cancel);
    admission_release(&gate);
    guint timer = g_timeout_add_seconds(5, timeout, NULL);
    g_main_loop_run(batch.loop);
    g_source_remove(timer);

    g_assert_cmpuint(batch.cancelled, ==, 5);
    g_assert_cmpuint(batch.textures->len, ==, 15);
    g_test_message("20 same-cover requests: %d image fetches, %u deliveries, %u cancellations",
                   g_atomic_int_get(&gate.fixture.calls), batch.textures->len, batch.cancelled);
    g_assert_cmpint(g_atomic_int_get(&gate.fixture.calls), ==, 2);
    GdkTexture *first = g_ptr_array_index(batch.textures, 0);
    for (guint i = 1; i < batch.textures->len; ++i)
        g_assert_true(g_ptr_array_index(batch.textures, i) == first);
    g_assert_cmpuint(geezer_artwork_test_cache_count(artwork), ==, 1);
    guint destroyed = 0;
    g_object_weak_ref(G_OBJECT(first), texture_finalized, &destroyed);
    g_ptr_array_unref(batch.textures);
    g_assert_cmpuint(destroyed, ==, 0);
    g_object_unref(artwork);
    g_assert_cmpuint(destroyed, ==, 1);
    g_object_unref(cancel);
    g_main_loop_unref(batch.loop);
    admission_clear(&gate);
}

static void wait_artwork_gone(GWeakRef *weak)
{
    gint64 deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
    GObject *object;
    while ((object = g_weak_ref_get(weak))) {
        g_object_unref(object);
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        while (g_main_context_pending(NULL)) g_main_context_iteration(NULL, FALSE);
        g_usleep(1000);
    }
}

static void test_callbackless_lifetime(void)
{
    /* Success and error with no user callback must still return dispatch
     * slots and eventually release the object retained by every task. */
    for (guint failure = 0; failure < 2; ++failure) {
        AdmissionFetch gate;
        admission_init(&gate, TRUE);
        gate.fail = failure;
        GeezerArtwork *artwork = geezer_artwork_new();
        GWeakRef weak;
        g_weak_ref_init(&weak, artwork);
        geezer_artwork_test_set_fetch(artwork, admission_fetch, &gate);
        for (guint i = 0; i < 24; ++i)
            admission_request(artwork, i, NULL, NULL, NULL);
        g_object_unref(artwork);
        wait_artwork_gone(&weak);
        g_weak_ref_clear(&weak);
        g_assert_cmpint(g_atomic_int_get(&gate.fixture.calls), ==, 24);
        admission_clear(&gate);
    }
}

static void test_private_context_dispatch(void)
{
    AdmissionFetch gate;
    admission_init(&gate, FALSE);
    GeezerArtwork *artwork = geezer_artwork_new();
    GWeakRef weak;
    g_weak_ref_init(&weak, artwork);
    geezer_artwork_test_set_fetch(artwork, admission_fetch, &gate);
    GMainContext *context = g_main_context_new();
    AdmissionBatch private = {.loop = g_main_loop_new(context, FALSE), .context = context,
        .remaining = 2, .reenter = TRUE, .release_source = TRUE};
    AdmissionBatch ordinary = {.loop = g_main_loop_new(NULL, FALSE), .remaining = 2};
    g_main_context_push_thread_default(context);
    admission_request(artwork, 1000, NULL, admission_ready, &private);
    admission_request(artwork, 1001, NULL, admission_ready, &private);
    g_main_context_pop_thread_default(context);
    admission_request(artwork, 1002, NULL, admission_ready, &ordinary);
    admission_request(artwork, 1003, NULL, admission_ready, &ordinary);
    admission_wait_entered(&gate, 2);
    admission_release(&gate);
    /* Reentrant work keeps the callback's thread-default context. Pump both
     * captured contexts fairly without a nested loop inside any callback. */
    gint64 deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
    while (private.remaining || ordinary.remaining) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_main_context_push_thread_default(context);
        while (g_main_context_pending(context)) g_main_context_iteration(context, FALSE);
        g_main_context_pop_thread_default(context);
        while (g_main_context_pending(NULL)) g_main_context_iteration(NULL, FALSE);
        g_usleep(1000);
    }
    g_assert_cmpuint(private.succeeded, ==, 3);
    g_assert_cmpuint(ordinary.succeeded, ==, 2);
    g_assert_cmpuint(private.failed + ordinary.failed + private.cancelled + ordinary.cancelled, ==, 0);
    wait_artwork_gone(&weak);
    g_weak_ref_clear(&weak);
    g_assert_cmpint(g_atomic_int_get(&gate.fixture.calls), ==, 5);
    g_main_loop_unref(private.loop);
    g_main_loop_unref(ordinary.loop);
    g_main_context_unref(context);
    admission_clear(&gate);
}

typedef struct { GMainLoop *loop; guint remaining; guint cancelled; } Batch;
static void batch_ready(GObject *source, GAsyncResult *result, gpointer data)
{
    Batch *batch = data;
    GError *error = NULL;
    GdkTexture *texture = geezer_artwork_load_finish(GEEZER_ARTWORK(source), result, &error);
    if (error) { g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED); ++batch->cancelled; }
    else g_assert_nonnull(texture);
    g_clear_object(&texture); g_clear_error(&error);
    if (!--batch->remaining) g_main_loop_quit(batch->loop);
}

static void test_concurrency_and_cancellation(void)
{
    Fixture fixture = {.bytes = image_bytes("png", 1, 1), .slow = TRUE};
    GeezerArtwork *artwork = geezer_artwork_new();
    geezer_artwork_test_set_fetch(artwork, fetch, &fixture);
    Batch batch = {.loop = g_main_loop_new(NULL, FALSE), .remaining = 8};
    GCancellable *cancel = g_cancellable_new();
    for (guint i = 0; i < 8; ++i) {
        gchar *uri = g_strdup_printf("https://e-cdn-images.dzcdn.net/images/cover/%032x/128.jpg", i);
        geezer_artwork_load_async(artwork, uri, i >= 4 ? cancel : NULL, batch_ready, &batch);
        g_free(uri);
    }
    g_cancellable_cancel(cancel);
    guint timer = g_timeout_add_seconds(5, timeout, NULL);
    g_main_loop_run(batch.loop);
    g_source_remove(timer);
    g_assert_cmpuint(batch.cancelled, ==, 4);
    g_assert_cmpint(fixture.peak, <=, 2);
    g_assert_cmpint(fixture.peak, >, 0);
    g_assert_cmpint(fixture.calls, ==, 4);
    g_assert_cmpint(fixture.active, ==, 0);
    g_object_unref(cancel); g_main_loop_unref(batch.loop);
    g_object_unref(artwork); g_bytes_unref(fixture.bytes);
}

static const gint64 cache_now = 2000000000;
static const gchar normalized_uri[] =
    "https://e-cdn-images.dzcdn.net/images/cover/0123456789abcdef0123456789abcdef/256x256-000000-80-0-0.jpg";


static gchar *cache_fixture_directory(gchar **root)
{
    GError *error = NULL;
    *root = g_dir_make_tmp("geezer-artwork-XXXXXX", &error);
    g_assert_no_error(error);
    g_assert_nonnull(*root);
    return g_build_filename(*root, "cache", NULL);
}

static Fixture cache_fixture(void)
{
    return (Fixture){.bytes = image_bytes("png", 256, 256),
        .explicit_freshness = TRUE,
        .freshness = {TRUE, cache_now, cache_now + 3600}};
}

static GeezerArtwork *cached_artwork(const gchar *directory, Fixture *fixture)
{
    GeezerArtwork *artwork = geezer_artwork_new();
    geezer_artwork_test_set_fetch(artwork, fetch, fixture);
    geezer_artwork_test_set_directory(artwork, directory);
    geezer_artwork_test_set_time(artwork, cache_now);
    return artwork;
}

static GdkTexture *load_image(GeezerArtwork *artwork, const gchar *uri)
{
    GError *error = NULL;
    GdkTexture *texture = load_wait(artwork, uri, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(texture);
    return texture;
}

static void test_disk_restart_and_alias(void)
{
    gchar *root;
    gchar *directory = cache_fixture_directory(&root);
    Fixture fixture = cache_fixture();
    GeezerArtwork *artwork = cached_artwork(directory, &fixture);
    /* Neither constructor nor configuration performs filesystem work. */
    g_assert_false(g_file_test(directory, G_FILE_TEST_EXISTS));
    GdkTexture *first = load_image(artwork, image_uri);
    GdkTexture *second = load_image(artwork, normalized_uri);
    g_assert_true(first == second);
    g_assert_cmpint(fixture.calls, ==, 1);
    g_assert_cmpuint(geezer_artwork_test_decode_count(artwork), ==, 1);
    g_object_unref(first); g_object_unref(second); g_object_unref(artwork);

    artwork = cached_artwork(directory, &fixture);
    first = load_image(artwork, normalized_uri);
    g_assert_cmpint(fixture.calls, ==, 1);
    g_assert_cmpuint(geezer_artwork_test_decode_count(artwork), ==, 1);
    second = load_image(artwork, image_uri);
    g_assert_true(first == second);
    g_assert_cmpuint(geezer_artwork_test_decode_count(artwork), ==, 1);
    g_object_unref(first); g_object_unref(second); g_object_unref(artwork);
    g_bytes_unref(fixture.bytes);
    remove_tree(root); g_free(directory); g_free(root);
}

static void test_disk_eviction_route(void)
{
    gchar *root;
    gchar *directory = cache_fixture_directory(&root);
    Fixture fixture = cache_fixture();
    GeezerArtwork *artwork = cached_artwork(directory, &fixture);
    const guint covers = 72;
    for (guint pass = 0; pass < 2; ++pass) {
        guint before = (guint)fixture.calls;
        for (guint i = 0; i < covers; ++i) {
            gchar *uri = g_strdup_printf(
                "https://e-cdn-images.dzcdn.net/images/cover/%032x/128.jpg", i);
            GdkTexture *texture = load_image(artwork, uri);
            g_object_unref(texture); g_free(uri);
        }
        g_assert_cmpuint((guint)fixture.calls - before, ==, pass ? 0 : covers);
        g_assert_cmpuint(geezer_artwork_test_cache_count(artwork), ==, 64);
        g_assert_cmpuint(geezer_artwork_test_cache_bytes(artwork), <=, 16 * 1024 * 1024);
    }
    g_assert_cmpuint(geezer_artwork_test_decode_count(artwork), ==, covers * 2);
    g_test_message("72-cover route: cold=72 fetches/72 decodes; repeat after LRU eviction=0 fetches/72 decodes");
    g_object_unref(artwork);
    artwork = cached_artwork(directory, &fixture);
    for (guint i = 0; i < covers; ++i) {
        gchar *uri = g_strdup_printf(
            "https://e-cdn-images.dzcdn.net/images/cover/%032x/128.jpg", i);
        GdkTexture *texture = load_image(artwork, uri);
        g_object_unref(texture); g_free(uri);
    }
    g_assert_cmpint(fixture.calls, ==, (gint)covers);
    g_assert_cmpuint(geezer_artwork_test_decode_count(artwork), ==, covers);
    g_test_message("New artwork owner, same 72 covers: 0 additional fetches/72 decodes");
    g_object_unref(artwork); g_bytes_unref(fixture.bytes);
    remove_tree(root); g_free(directory); g_free(root);
}

static void test_disk_corrupt_refetch(void)
{
    gchar *root;
    gchar *directory = cache_fixture_directory(&root);
    Fixture fixture = cache_fixture();
    GeezerArtwork *artwork = cached_artwork(directory, &fixture);
    GdkTexture *texture = load_image(artwork, image_uri);
    g_object_unref(texture); g_object_unref(artwork);
    gchar *name = geezer_artwork_store_test_name(normalized_uri);
    gchar *path = g_build_filename(directory, name, NULL);
    g_assert_true(g_file_set_contents(path, "broken record", -1, NULL));
    artwork = cached_artwork(directory, &fixture);
    texture = load_image(artwork, image_uri);
    g_assert_cmpint(fixture.calls, ==, 2);
    g_assert_cmpuint(geezer_artwork_test_decode_count(artwork), ==, 1);
    g_object_unref(texture); g_object_unref(artwork);

    /* Deliberately inject an intact store record whose image bytes are bad.
     * This exercises decoder rejection after record-level validation. */
    GeezerArtworkStore *store = geezer_artwork_store_new(directory);
    GBytes *invalid = g_bytes_new_static("not a JPEG or PNG", 17);
    g_assert_true(geezer_artwork_store_write(store, normalized_uri, invalid,
        cache_now, cache_now + 3600, cache_now, NULL));
    geezer_artwork_store_free(store); g_bytes_unref(invalid);
    artwork = cached_artwork(directory, &fixture);
    texture = load_image(artwork, image_uri);
    g_assert_cmpint(fixture.calls, ==, 3);
    g_assert_cmpuint(geezer_artwork_test_decode_count(artwork), ==, 2);
    g_object_unref(texture); g_object_unref(artwork);

    /* The repaired record is reusable; corruption does not create a loop. */
    artwork = cached_artwork(directory, &fixture);
    texture = load_image(artwork, image_uri);
    g_assert_cmpint(fixture.calls, ==, 3);
    g_object_unref(texture); g_object_unref(artwork);
    g_bytes_unref(fixture.bytes);
    g_free(name); g_free(path);
    remove_tree(root); g_free(directory); g_free(root);
}

static void test_disk_refetch_failure_once(void)
{
    gchar *root;
    gchar *directory = cache_fixture_directory(&root);
    Fixture fixture = cache_fixture();
    GeezerArtworkStore *store = geezer_artwork_store_new(directory);
    GBytes *invalid = g_bytes_new_static("invalid", 7);
    g_assert_true(geezer_artwork_store_write(store, normalized_uri, invalid,
        cache_now, cache_now + 3600, cache_now, NULL));
    geezer_artwork_store_free(store);
    g_bytes_unref(fixture.bytes);
    fixture.bytes = invalid;
    GeezerArtwork *artwork = cached_artwork(directory, &fixture);
    GError *error = NULL;
    g_assert_null(load_wait(artwork, image_uri, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
    g_clear_error(&error);
    g_assert_cmpint(fixture.calls, ==, 1);
    g_assert_cmpuint(geezer_artwork_test_decode_count(artwork), ==, 2);
    g_assert_cmpuint(geezer_artwork_test_cache_count(artwork), ==, 0);
    g_object_unref(artwork); g_bytes_unref(fixture.bytes);
    store = geezer_artwork_store_new(directory);
    g_assert_null(geezer_artwork_store_read(store, normalized_uri, cache_now, NULL, NULL, NULL));
    geezer_artwork_store_free(store);
    remove_tree(root); g_free(directory); g_free(root);
}

static void test_disk_unavailable_display(void)
{
    gchar *root;
    gchar *directory = cache_fixture_directory(&root);
    g_assert_true(g_file_set_contents(directory, "not a directory", -1, NULL));
    Fixture fixture = cache_fixture();
    GeezerArtwork *artwork = cached_artwork(directory, &fixture);
    GdkTexture *first = load_image(artwork, image_uri);
    GdkTexture *second = load_image(artwork, image_uri);
    g_assert_true(first == second);
    g_assert_cmpint(fixture.calls, ==, 1);
    g_object_unref(first); g_object_unref(second); g_object_unref(artwork);
    g_bytes_unref(fixture.bytes);
    remove_tree(root); g_free(directory); g_free(root);
}

static void test_nonreusable_both_tiers(void)
{
    gchar *root;
    gchar *directory = cache_fixture_directory(&root);
    Fixture fixture = cache_fixture();
    fixture.freshness = (GeezerArtworkFreshness){0};
    GeezerArtwork *artwork = cached_artwork(directory, &fixture);
    GdkTexture *first = load_image(artwork, image_uri);
    GdkTexture *second = load_image(artwork, image_uri);
    g_assert_true(first != second);
    g_assert_cmpint(fixture.calls, ==, 2);
    g_assert_cmpuint(geezer_artwork_test_cache_count(artwork), ==, 0);
    g_assert_cmpuint(geezer_artwork_test_decode_count(artwork), ==, 2);
    g_object_unref(first); g_object_unref(second); g_object_unref(artwork);
    artwork = cached_artwork(directory, &fixture);
    first = load_image(artwork, image_uri);
    g_assert_cmpint(fixture.calls, ==, 3);
    g_object_unref(first); g_object_unref(artwork); g_bytes_unref(fixture.bytes);
    remove_tree(root); g_free(directory); g_free(root);
}

static void test_freshness_both_tiers(void)
{
    for (guint rollback = 0; rollback < 2; ++rollback) {
        gchar *root;
        gchar *directory = cache_fixture_directory(&root);
        Fixture fixture = cache_fixture();
        fixture.freshness.fresh_until = cache_now + 10;
        GeezerArtwork *artwork = cached_artwork(directory, &fixture);
        GdkTexture *first = load_image(artwork, image_uri);
        gint64 later = rollback ? cache_now - 1 : cache_now + 10;
        geezer_artwork_test_set_time(artwork, later);
        fixture.freshness = (GeezerArtworkFreshness){TRUE, later, later + 3600};
        GdkTexture *second = load_image(artwork, image_uri);
        g_assert_true(first != second);
        g_assert_cmpint(fixture.calls, ==, 2);
        g_assert_cmpuint(geezer_artwork_test_cache_count(artwork), ==, 1);
        g_object_unref(first); g_object_unref(second); g_object_unref(artwork);

        artwork = cached_artwork(directory, &fixture);
        geezer_artwork_test_set_time(artwork, later);
        second = load_image(artwork, image_uri);
        g_assert_cmpint(fixture.calls, ==, 2);
        g_object_unref(second); g_object_unref(artwork); g_bytes_unref(fixture.bytes);
        remove_tree(root); g_free(directory); g_free(root);
    }
}

static void test_delayed_expiry_keeps_newer(void)
{
    Fixture fixture = cache_fixture();
    fixture.freshness.fresh_until = cache_now + 10;
    GeezerArtwork *artwork = cached_artwork(NULL, &fixture);
    GdkTexture *first = load_image(artwork, image_uri);
    GMainContext *context = g_main_context_new();
    Wait wait = {.loop = g_main_loop_new(context, FALSE)};
    g_main_context_push_thread_default(context);
    geezer_artwork_load_async(artwork, image_uri, NULL, ready, &wait);
    g_main_context_pop_thread_default(context);

    geezer_artwork_test_set_time(artwork, cache_now + 10);
    fixture.freshness = (GeezerArtworkFreshness){TRUE, cache_now + 10, cache_now + 3600};
    GdkTexture *newer = load_image(artwork, image_uri);
    g_assert_true(newer != first);
    g_assert_cmpint(fixture.calls, ==, 2);
    GSource *timer = g_timeout_source_new_seconds(5);
    g_source_set_callback(timer, timeout, NULL, NULL);
    g_source_attach(timer, context);
    g_main_loop_run(wait.loop);
    g_source_destroy(timer); g_source_unref(timer);
    g_assert_no_error(wait.error);
    g_assert_true(wait.texture == newer);
    GdkTexture *again = load_image(artwork, image_uri);
    g_assert_true(again == newer);
    g_assert_cmpint(fixture.calls, ==, 2);
    g_assert_cmpuint(geezer_artwork_test_cache_count(artwork), ==, 1);
    g_object_unref(first); g_object_unref(newer); g_object_unref(again);
    g_object_unref(wait.texture); g_main_loop_unref(wait.loop); g_main_context_unref(context);
    g_object_unref(artwork); g_bytes_unref(fixture.bytes);
}

static void test_cancelled_disk_lookup(void)
{
    gchar *root;
    gchar *directory = cache_fixture_directory(&root);
    Fixture fixture = cache_fixture();
    GeezerArtwork *artwork = cached_artwork(directory, &fixture);
    GdkTexture *texture = load_image(artwork, image_uri);
    g_object_unref(texture); g_object_unref(artwork);
    artwork = cached_artwork(directory, &fixture);
    GCancellable *cancel = g_cancellable_new();
    g_cancellable_cancel(cancel);
    GError *error = NULL;
    g_assert_null(load_wait(artwork, image_uri, cancel, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_clear_error(&error); g_object_unref(cancel);
    g_assert_cmpint(fixture.calls, ==, 1);
    g_assert_cmpuint(geezer_artwork_test_decode_count(artwork), ==, 0);
    texture = load_image(artwork, image_uri);
    g_assert_cmpint(fixture.calls, ==, 1);
    g_assert_cmpuint(geezer_artwork_test_decode_count(artwork), ==, 1);
    g_object_unref(texture); g_object_unref(artwork); g_bytes_unref(fixture.bytes);
    remove_tree(root); g_free(directory); g_free(root);
}

static void test_cancelled_fetch_not_stored(void)
{
    gchar *root;
    gchar *directory = cache_fixture_directory(&root);
    AdmissionFetch gate;
    admission_init(&gate, FALSE);
    gate.fixture.explicit_freshness = TRUE;
    gate.fixture.freshness = (GeezerArtworkFreshness){TRUE, cache_now, cache_now + 3600};
    GeezerArtwork *artwork = geezer_artwork_new();
    geezer_artwork_test_set_fetch(artwork, admission_fetch, &gate);
    geezer_artwork_test_set_directory(artwork, directory);
    geezer_artwork_test_set_time(artwork, cache_now);
    GCancellable *cancel = g_cancellable_new();
    AdmissionBatch batch = {.loop = g_main_loop_new(NULL, FALSE), .remaining = 1};
    geezer_artwork_load_async(artwork, image_uri, cancel, admission_ready, &batch);
    admission_wait_entered(&gate, 1);
    g_cancellable_cancel(cancel);
    admission_release(&gate);
    admission_run(&batch);
    g_assert_cmpuint(batch.cancelled, ==, 1);
    g_assert_cmpuint(geezer_artwork_test_decode_count(artwork), ==, 0);
    g_assert_cmpuint(geezer_artwork_test_cache_count(artwork), ==, 0);
    g_object_unref(artwork); g_object_unref(cancel); g_main_loop_unref(batch.loop);
    admission_clear(&gate);
    GeezerArtworkStore *store = geezer_artwork_store_new(directory);
    g_assert_null(geezer_artwork_store_read(store, normalized_uri, cache_now, NULL, NULL, NULL));
    geezer_artwork_store_free(store);
    remove_tree(root); g_free(directory); g_free(root);
}

typedef struct {
    GMainLoop *loop;
    gchar *uri;
    GError *error;
} ExportWait;

static void export_ready(GObject *source, GAsyncResult *result, gpointer data)
{
    ExportWait *wait = data;
    wait->uri = geezer_artwork_export_finish(GEEZER_ARTWORK(source), result, &wait->error);
    g_main_loop_quit(wait->loop);
}

static gchar *export_wait(GeezerArtwork *artwork, const gchar *uri, GError **error)
{
    ExportWait wait = {.loop = g_main_loop_new(NULL, FALSE)};
    guint timer = g_timeout_add_seconds(5, timeout, NULL);
    geezer_artwork_export_async(artwork, uri, NULL, export_ready, &wait);
    g_main_loop_run(wait.loop);
    g_source_remove(timer);
    g_main_loop_unref(wait.loop);
    if (wait.error) g_propagate_error(error, wait.error);
    return wait.uri;
}

static void clear_export_and_release(GeezerArtwork *artwork)
{
    GWeakRef weak;
    g_weak_ref_init(&weak, artwork);
    geezer_artwork_clear_export(artwork);
    g_object_unref(artwork);
    wait_artwork_gone(&weak);
    g_weak_ref_clear(&weak);
}

#define TILE_A "0123456789abcdef0123456789abcdef"
#define TILE_B "abcdef0123456789abcdef0123456789"
#define MOSAIC TILE_A "-" TILE_B "-" TILE_B "-" TILE_A

static void test_playlist_mosaic(void)
{
    const gchar *uri = "https://cdn-images.dzcdn.net/images/cover/" MOSAIC "/250.jpg?ignored=1";
    const gchar *expected = "https://e-cdn-images.dzcdn.net/images/cover/" MOSAIC "/256x256-000000-80-0-0.jpg";
    g_assert_true(geezer_artwork_same_image(uri, expected));
    g_assert_false(geezer_artwork_same_image(uri, image_uri)); /* First tile alone. */
    g_assert_false(geezer_artwork_same_image(uri,
        "https://cdn-images.dzcdn.net/images/cover/" TILE_A "-" TILE_B "-" TILE_A "-" TILE_B "/250.jpg"));
    const gchar *bad[] = {
        "https://cdn-images.dzcdn.net/images/artist/" MOSAIC "/128.jpg",
        "https://cdn-images.dzcdn.net/images/cover/" TILE_A "-" TILE_B "-" TILE_B "/128.jpg",
        "https://cdn-images.dzcdn.net/images/cover/" MOSAIC "-" TILE_B "/128.jpg",
        "https://cdn-images.dzcdn.net/images/cover/" TILE_A "_" TILE_B "-" TILE_B "-" TILE_A "/128.jpg",
        "https://cdn-images.dzcdn.net/images/cover/" TILE_A "-" TILE_B "-" TILE_B "-0123456789abcdef0123456789abcdeg/128.jpg"
    };
    gchar *root, *directory = cache_fixture_directory(&root);
    Fixture fixture = cache_fixture();
    fixture.expected_uri = expected;
    GeezerArtwork *artwork = cached_artwork(directory, &fixture);
    for (guint i = 0; i < G_N_ELEMENTS(bad); ++i) {
        g_autoptr(GError) error = NULL;
        g_assert_null(load_wait(artwork, bad[i], NULL, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
    }
    GdkTexture *first = load_image(artwork, uri), *second = load_image(artwork, expected);
    g_assert_true(first == second);
    g_object_unref(first); g_object_unref(second); g_object_unref(artwork);
    artwork = cached_artwork(directory, &fixture);
    g_object_unref(load_image(artwork, uri));
    g_autoptr(GError) error = NULL;
    g_assert_null(export_wait(artwork, uri, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
    clear_export_and_release(artwork);
    g_assert_cmpint(fixture.calls, ==, 1);
    g_bytes_unref(fixture.bytes);
    remove_tree(root); g_free(directory); g_free(root);
}

static void test_mix_artwork(void)
{
    const gchar *key = "https://cdn-images.dzcdn.net/images/template/daily_mix/340/imageA.jpg";
    g_autofree gchar *uri = g_strconcat(key, "?hdnea=exp=123~acl=/images/*,/other/*~hmac=test", NULL);
    g_autofree gchar *renewed = g_strconcat(key, "?hdnea=renewed", NULL);
    g_assert_true(geezer_artwork_same_image(uri, renewed));
    g_assert_false(geezer_artwork_same_image(uri,
        "https://cdn-images.dzcdn.net/images/template/daily_mix/340/imageB.jpg?hdnea=renewed"));
    gchar *root;
    gchar *directory = cache_fixture_directory(&root);
    Fixture fixture = {.bytes = image_bytes("jpeg", 340, 340), .expected_uri = uri,
        .explicit_freshness = TRUE, .freshness = {TRUE, cache_now, cache_now + 3600}};
    GeezerArtwork *artwork = cached_artwork(directory, &fixture);
    GdkTexture *first = load_image(artwork, uri);
    GdkTexture *second = load_image(artwork, renewed);
    g_assert_true(first == second);
    g_assert_cmpint(gdk_texture_get_width(first), ==, 256);
    g_assert_cmpint(gdk_texture_get_height(first), ==, 256);
    g_object_unref(first); g_object_unref(second); g_object_unref(artwork);

    GeezerArtworkStore *store = geezer_artwork_store_new(directory);
    GBytes *record = geezer_artwork_store_read(store, key, cache_now, NULL, NULL, NULL);
    g_assert_nonnull(record);
    g_assert_true(g_bytes_equal(record, fixture.bytes));
    g_bytes_unref(record);
    geezer_artwork_store_free(store);
    artwork = cached_artwork(directory, &fixture);
    g_object_unref(load_image(artwork, renewed));
    GError *error = NULL;
    g_assert_null(export_wait(artwork, renewed, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
    g_clear_error(&error);
    clear_export_and_release(artwork);
    g_assert_cmpint(fixture.calls, ==, 1);
    g_bytes_unref(fixture.bytes);
    remove_tree(root); g_free(directory); g_free(root);
}

static guint exported_images(const gchar *directory)
{
    GDir *dir = g_dir_open(directory, 0, NULL);
    if (!dir) return 0;
    guint count = 0;
    const gchar *name;
    while ((name = g_dir_read_name(dir)))
        if (g_str_has_suffix(name, ".jpg") || g_str_has_suffix(name, ".png")) ++count;
    g_dir_close(dir);
    return count;
}

static void assert_export_bytes(const gchar *uri, GBytes *expected)
{
    GError *error = NULL;
    gchar *path = g_filename_from_uri(uri, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(path);
    gchar *actual = NULL;
    gsize length, expected_length;
    g_assert_true(g_file_get_contents(path, &actual, &length, &error));
    g_assert_no_error(error);
    const guint8 *bytes = g_bytes_get_data(expected, &expected_length);
    g_assert_cmpmem(actual, length, bytes, expected_length);
    /* The payload must also be usable directly by an ordinary image reader. */
    GBytes *encoded = g_bytes_new_take(actual, length);
    GdkTexture *texture = gdk_texture_new_from_bytes(encoded, &error);
    g_assert_no_error(error);
    g_assert_nonnull(texture);
    g_object_unref(texture);
    g_bytes_unref(encoded);
    g_free(path);
}

static void test_export_disk_reuse_and_recovery(void)
{
    gchar *root;
    gchar *directory = cache_fixture_directory(&root);
    gchar *exports = g_build_filename(root, "mpris", NULL);
    Fixture fixture = cache_fixture();
    GeezerArtwork *artwork = cached_artwork(directory, &fixture);
    geezer_artwork_test_set_export_directory(artwork, exports);
    g_assert_false(g_file_test(exports, G_FILE_TEST_EXISTS));
    GdkTexture *texture = load_image(artwork, image_uri);
    GError *error = NULL;
    gchar *uri = export_wait(artwork, image_uri, &error);
    g_assert_no_error(error);
    assert_export_bytes(uri, fixture.bytes);
    g_assert_cmpint(fixture.calls, ==, 1); /* Export reused encoded .art data. */
    g_assert_cmpuint(geezer_artwork_test_cache_count(artwork), ==, 1);

    /* A RAM hit is not proof that the exported image still exists. */
    gchar *path = g_filename_from_uri(uri, NULL, NULL);
    g_assert_cmpint(g_remove(path), ==, 0);
    gchar *again = export_wait(artwork, normalized_uri, &error);
    g_assert_no_error(error);
    g_assert_cmpstr(again, ==, uri);
    assert_export_bytes(again, fixture.bytes);
    g_assert_cmpint(fixture.calls, ==, 1);
    g_assert_cmpuint(exported_images(exports), ==, 1);
    g_object_unref(texture);
    clear_export_and_release(artwork);
    g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
    g_free(path); g_free(again); g_free(uri);
    g_bytes_unref(fixture.bytes);
    remove_tree(root); g_free(exports); g_free(directory); g_free(root);
}

static void test_export_policy_and_validation(void)
{
    gchar *root;
    gchar *directory = cache_fixture_directory(&root);
    gchar *exports = g_build_filename(root, "mpris", NULL);
    Fixture fixture = cache_fixture();
    fixture.freshness = (GeezerArtworkFreshness){0};
    GeezerArtwork *artwork = cached_artwork(directory, &fixture);
    geezer_artwork_test_set_export_directory(artwork, exports);
    GError *error = NULL;
    g_assert_null(export_wait(artwork, image_uri, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
    g_clear_error(&error);
    g_assert_cmpuint(exported_images(exports), ==, 0);
    GdkTexture *texture = load_image(artwork, image_uri);
    g_assert_cmpuint(geezer_artwork_test_cache_count(artwork), ==, 0);
    g_object_unref(texture); /* Restrictive policy still permits widget display. */

    /* Both the disk record and its one network retry have a valid PNG header
     * but incomplete pixel data. Neither may be published or cached. */
    GBytes *png = fixture.bytes;
    fixture.bytes = g_bytes_new_from_bytes(png, 0, g_bytes_get_size(png) / 2);
    g_bytes_unref(png);
    fixture.freshness = (GeezerArtworkFreshness){TRUE, cache_now, cache_now + 3600};
    GeezerArtworkStore *store = geezer_artwork_store_new(directory);
    g_assert_true(geezer_artwork_store_write(store, normalized_uri, fixture.bytes,
        cache_now, cache_now + 3600, cache_now, NULL));
    g_assert_null(export_wait(artwork, image_uri, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
    g_clear_error(&error);
    g_assert_cmpint(fixture.calls, ==, 3);
    g_assert_cmpuint(geezer_artwork_test_decode_count(artwork), ==, 4);
    g_assert_null(geezer_artwork_store_read(store, normalized_uri, cache_now, NULL, NULL, NULL));
    geezer_artwork_store_free(store);
    g_assert_cmpuint(exported_images(exports), ==, 0);
    clear_export_and_release(artwork);
    g_bytes_unref(fixture.bytes);
    remove_tree(root); g_free(exports); g_free(directory); g_free(root);
}

static void test_export_storage_failure_display(void)
{
    gchar *root;
    gchar *directory = cache_fixture_directory(&root);
    gchar *exports = g_build_filename(root, "not-a-directory", NULL);
    g_assert_true(g_file_set_contents(exports, "sentinel", -1, NULL));
    Fixture fixture = cache_fixture();
    GeezerArtwork *artwork = cached_artwork(directory, &fixture);
    geezer_artwork_test_set_export_directory(artwork, exports);
    GError *error = NULL;
    g_assert_null(export_wait(artwork, image_uri, &error));
    g_assert_nonnull(error);
    g_clear_error(&error);
    GdkTexture *texture = load_image(artwork, image_uri);
    g_assert_cmpint(fixture.calls, ==, 1);
    g_object_unref(texture);
    clear_export_and_release(artwork);
    gchar *sentinel = NULL;
    g_assert_true(g_file_get_contents(exports, &sentinel, NULL, NULL));
    g_assert_cmpstr(sentinel, ==, "sentinel");
    g_free(sentinel); g_bytes_unref(fixture.bytes);
    remove_tree(root); g_free(exports); g_free(directory); g_free(root);
}

typedef struct {
    GMainLoop *loop;
    guint remaining, textures, exports, cancelled;
    gchar *uri;
} MixedArtwork;

static void mixed_texture_ready(GObject *source, GAsyncResult *result, gpointer data)
{
    MixedArtwork *batch = data;
    GError *error = NULL;
    GdkTexture *texture = geezer_artwork_load_finish(GEEZER_ARTWORK(source), result, &error);
    g_assert_no_error(error); g_assert_nonnull(texture);
    g_object_unref(texture); ++batch->textures;
    if (!--batch->remaining) g_main_loop_quit(batch->loop);
}

static void mixed_export_ready(GObject *source, GAsyncResult *result, gpointer data)
{
    MixedArtwork *batch = data;
    GError *error = NULL;
    gchar *uri = geezer_artwork_export_finish(GEEZER_ARTWORK(source), result, &error);
    if (error) {
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
        g_assert_null(uri); ++batch->cancelled;
        g_clear_error(&error);
    } else {
        g_assert_nonnull(uri); ++batch->exports;
        g_free(batch->uri); batch->uri = uri;
    }
    if (!--batch->remaining) g_main_loop_quit(batch->loop);
}

static void test_export_shared_admission_and_supersession(void)
{
    gchar *root;
    gchar *directory = cache_fixture_directory(&root);
    gchar *exports = g_build_filename(root, "mpris", NULL);
    AdmissionFetch gate;
    admission_init(&gate, FALSE);
    GeezerArtwork *artwork = geezer_artwork_new();
    geezer_artwork_test_set_fetch(artwork, admission_fetch, &gate);
    geezer_artwork_test_set_export_directory(artwork, exports);
    MixedArtwork batch = {.loop = g_main_loop_new(NULL, FALSE), .remaining = 4};
    admission_request(artwork, 1, NULL, mixed_texture_ready, &batch);
    admission_request(artwork, 2, NULL, mixed_texture_ready, &batch);
    admission_wait_entered(&gate, 2);
    geezer_artwork_export_async(artwork, image_uri, NULL, mixed_export_ready, &batch);
    geezer_artwork_export_async(artwork, normalized_uri, NULL, mixed_export_ready, &batch);
    /* Both slots are occupied by ordinary images. Even the current export
     * waits, and superseded export work must never start its network request. */
    g_mutex_lock(&gate.mutex); g_assert_cmpuint(gate.entered, ==, 2); g_mutex_unlock(&gate.mutex);
    admission_release(&gate);
    guint timer = g_timeout_add_seconds(5, timeout, NULL);
    g_main_loop_run(batch.loop); g_source_remove(timer);
    g_assert_cmpuint(batch.textures, ==, 2);
    g_assert_cmpuint(batch.exports, ==, 1);
    g_assert_cmpuint(batch.cancelled, ==, 1);
    g_assert_cmpint(gate.fixture.calls, ==, 3);
    assert_export_bytes(batch.uri, gate.fixture.bytes);
    clear_export_and_release(artwork);
    g_assert_cmpuint(exported_images(exports), ==, 0);
    g_free(batch.uri); g_main_loop_unref(batch.loop); admission_clear(&gate);
    remove_tree(root); g_free(exports); g_free(directory); g_free(root);
}

static void test_export_clear_rejects_active_results(void)
{
    gchar *root;
    gchar *directory = cache_fixture_directory(&root);
    gchar *exports = g_build_filename(root, "mpris", NULL);
    AdmissionFetch gate;
    admission_init(&gate, FALSE);
    GeezerArtwork *artwork = geezer_artwork_new();
    geezer_artwork_test_set_fetch(artwork, admission_fetch, &gate);
    geezer_artwork_test_set_export_directory(artwork, exports);
    MixedArtwork batch = {.loop = g_main_loop_new(NULL, FALSE), .remaining = 2};
    geezer_artwork_export_async(artwork, image_uri, NULL, mixed_export_ready, &batch);
    geezer_artwork_export_async(artwork, normalized_uri, NULL, mixed_export_ready, &batch);
    admission_wait_entered(&gate, 2);
    geezer_artwork_clear_export(artwork);
    admission_release(&gate);
    guint timer = g_timeout_add_seconds(5, timeout, NULL);
    g_main_loop_run(batch.loop); g_source_remove(timer);
    g_assert_cmpuint(batch.cancelled, ==, 2);
    g_assert_cmpuint(batch.exports, ==, 0);
    clear_export_and_release(artwork);
    g_assert_cmpuint(exported_images(exports), ==, 0);
    g_main_loop_unref(batch.loop); admission_clear(&gate);
    remove_tree(root); g_free(exports); g_free(directory); g_free(root);
}

static void invalidate_before_export_finish(GObject *source, GAsyncResult *result,
                                            gpointer data)
{
    ExportWait *wait = data;
    geezer_artwork_clear_export(GEEZER_ARTWORK(source));
    wait->uri = geezer_artwork_export_finish(GEEZER_ARTWORK(source), result, &wait->error);
    g_main_loop_quit(wait->loop);
}

static void test_export_completed_result_invalidated(void)
{
    gchar *root;
    gchar *directory = cache_fixture_directory(&root);
    gchar *exports = g_build_filename(root, "mpris", NULL);
    Fixture fixture = cache_fixture();
    GeezerArtwork *artwork = cached_artwork(directory, &fixture);
    geezer_artwork_test_set_export_directory(artwork, exports);
    ExportWait wait = {.loop = g_main_loop_new(NULL, FALSE)};
    geezer_artwork_export_async(artwork, image_uri, NULL,
                                invalidate_before_export_finish, &wait);
    guint timer = g_timeout_add_seconds(5, timeout, NULL);
    g_main_loop_run(wait.loop); g_source_remove(timer);
    g_assert_null(wait.uri);
    g_assert_error(wait.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_clear_error(&wait.error); g_main_loop_unref(wait.loop);
    clear_export_and_release(artwork);
    g_assert_cmpuint(exported_images(exports), ==, 0);
    g_bytes_unref(fixture.bytes);
    remove_tree(root); g_free(exports); g_free(directory); g_free(root);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_assert_cmpint(curl_global_init(CURL_GLOBAL_DEFAULT), ==, CURLE_OK);
    g_test_add_func("/artwork/decode-scale-cache", test_decode_scale_cache);
    g_test_add_func("/artwork/native-jpeg-pixels", test_native_jpeg_pixels);
    g_test_add_func("/artwork/url-policy", test_url_policy);
    g_test_add_func("/artwork/playlist-mosaic", test_playlist_mosaic);
    g_test_add_func("/artwork/mix-artwork", test_mix_artwork);
    g_test_add_func("/artwork/limits-and-malformed", test_limits_and_malformed);
    g_test_add_func("/artwork/cache-eviction", test_cache_eviction);
    g_test_add_func("/artwork/shared-miss-completions", test_shared_miss_completions);
    g_test_add_func("/artwork/cached-result-after-eviction", test_cached_result_after_eviction);
    g_test_add_func("/artwork/bounded-dispatch", test_bounded_dispatch);
    g_test_add_func("/artwork/queued-cancellation", test_queued_cancellation);
    g_test_add_func("/artwork/queued-shared-cover", test_queued_shared_cover);
    g_test_add_func("/artwork/callbackless-lifetime", test_callbackless_lifetime);
    g_test_add_func("/artwork/private-context-dispatch", test_private_context_dispatch);
    g_test_add_func("/artwork/concurrency-and-cancellation", test_concurrency_and_cancellation);
    g_test_add_func("/artwork/disk-restart-and-alias", test_disk_restart_and_alias);
    g_test_add_func("/artwork/disk-eviction-route", test_disk_eviction_route);
    g_test_add_func("/artwork/disk-corrupt-refetch", test_disk_corrupt_refetch);
    g_test_add_func("/artwork/disk-refetch-failure-once", test_disk_refetch_failure_once);
    g_test_add_func("/artwork/disk-unavailable-display", test_disk_unavailable_display);
    g_test_add_func("/artwork/nonreusable-both-tiers", test_nonreusable_both_tiers);
    g_test_add_func("/artwork/freshness-both-tiers", test_freshness_both_tiers);
    g_test_add_func("/artwork/delayed-expiry-keeps-newer", test_delayed_expiry_keeps_newer);
    g_test_add_func("/artwork/cancelled-disk-lookup", test_cancelled_disk_lookup);
    g_test_add_func("/artwork/cancelled-fetch-not-stored", test_cancelled_fetch_not_stored);
    g_test_add_func("/artwork/export-disk-reuse-and-recovery", test_export_disk_reuse_and_recovery);
    g_test_add_func("/artwork/export-policy-and-validation", test_export_policy_and_validation);
    g_test_add_func("/artwork/export-storage-failure-display", test_export_storage_failure_display);
    g_test_add_func("/artwork/export-shared-admission-and-supersession", test_export_shared_admission_and_supersession);
    g_test_add_func("/artwork/export-clear-rejects-active-results", test_export_clear_rejects_active_results);
    g_test_add_func("/artwork/export-completed-result-invalidated", test_export_completed_result_invalidated);
    int result = g_test_run();
    curl_global_cleanup();
    return result;
}
