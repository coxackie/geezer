#define _POSIX_C_SOURCE 200809L
#include "artwork_export.h"
#include "test_helpers.h"

#include <glib/gstdio.h>
#include <stdio.h>
#include <jpeglib.h>
#include <png.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    gchar *root, *directory;
    GeezerArtworkExport *export;
} Fixture;

static GBytes *image(gboolean jpeg, guint value)
{
    guint8 pixels[12];
    for (guint i = 0; i < sizeof pixels; ++i) pixels[i] = (guint8)(value + i * 17);
    if (jpeg) {
        struct jpeg_compress_struct encoder = {0};
        struct jpeg_error_mgr error;
        encoder.err = jpeg_std_error(&error);
        jpeg_create_compress(&encoder);
        unsigned char *bytes = NULL;
        unsigned long length = 0;
        jpeg_mem_dest(&encoder, &bytes, &length);
        encoder.image_width = encoder.image_height = 2;
        encoder.input_components = 3;
        encoder.in_color_space = JCS_RGB;
        jpeg_set_defaults(&encoder);
        jpeg_start_compress(&encoder, TRUE);
        while (encoder.next_scanline < 2) {
            JSAMPROW row = pixels + encoder.next_scanline * 6;
            g_assert_cmpuint(jpeg_write_scanlines(&encoder, &row, 1), ==, 1);
        }
        jpeg_finish_compress(&encoder);
        jpeg_destroy_compress(&encoder);
        return g_bytes_new_take(bytes, length);
    }
    png_image png = {.version = PNG_IMAGE_VERSION, .width = 2, .height = 2,
                     .format = PNG_FORMAT_RGB};
    png_alloc_size_t length = 0;
    g_assert_true(png_image_write_to_memory(&png, NULL, &length, FALSE, pixels, 0, NULL));
    guint8 *bytes = g_malloc(length);
    g_assert_true(png_image_write_to_memory(&png, bytes, &length, FALSE, pixels, 0, NULL));
    return g_bytes_new_take(bytes, length);
}


static Fixture fixture_new(void)
{
    GError *error = NULL;
    Fixture fixture = {0};
    fixture.root = g_dir_make_tmp("geezer-artwork-export-XXXXXX", &error);
    g_assert_no_error(error);
    fixture.directory = g_build_filename(fixture.root, "geezer", "mpris", NULL);
    fixture.export = geezer_artwork_export_new(fixture.directory);
    g_assert_false(g_file_test(fixture.directory, G_FILE_TEST_EXISTS));
    return fixture;
}

static void fixture_clear(Fixture *fixture)
{
    geezer_artwork_export_free(fixture->export);
    remove_tree(fixture->root);
    g_free(fixture->directory);
    g_free(fixture->root);
}

static gchar *write_image(Fixture *fixture, GBytes *bytes)
{
    guint generation = geezer_artwork_export_begin(fixture->export);
    GError *error = NULL;
    gchar *uri = geezer_artwork_export_write(fixture->export, generation, bytes, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(uri);
    g_assert_true(g_str_has_prefix(uri, "file:///"));
    return uri;
}

static void assert_payload(const gchar *uri, GBytes *expected)
{
    gchar *path = g_filename_from_uri(uri, NULL, NULL);
    g_assert_nonnull(path);
    gchar *data = NULL;
    gsize length = 0;
    g_assert_true(g_file_get_contents(path, &data, &length, NULL));
    gsize expected_length;
    const guint8 *expected_data = g_bytes_get_data(expected, &expected_length);
    g_assert_cmpmem(data, length, expected_data, expected_length);
    struct stat st;
    g_assert_cmpint(lstat(path, &st), ==, 0);
    g_assert_true(S_ISREG(st.st_mode));
    g_assert_cmpuint(st.st_mode & 0777, ==, 0600);
    g_assert_cmpuint(st.st_nlink, ==, 1);
    g_free(data);
    g_free(path);
}

static guint managed_count(Fixture *fixture)
{
    if (!g_file_test(fixture->directory, G_FILE_TEST_EXISTS)) return 0;
    GDir *directory = g_dir_open(fixture->directory, 0, NULL);
    g_assert_nonnull(directory);
    guint count = 0;
    const gchar *name;
    while ((name = g_dir_read_name(directory))) {
        g_assert_false(g_str_has_prefix(name, ".tmp-"));
        if (g_str_has_suffix(name, ".jpg") || g_str_has_suffix(name, ".png")) ++count;
    }
    g_dir_close(directory);
    return count;
}

static void test_payload_identity_and_bounds(void)
{
    Fixture fixture = fixture_new();
    GBytes *bytes = image(FALSE, 1);
    gchar *first = write_image(&fixture, bytes);
    g_assert_true(g_str_has_suffix(first, ".png"));
    assert_payload(first, bytes);
    gchar *path = g_filename_from_uri(first, NULL, NULL);
    struct stat before, after;
    g_assert_cmpint(stat(path, &before), ==, 0);
    gchar *same = write_image(&fixture, bytes);
    g_assert_cmpstr(same, ==, first);
    g_assert_cmpint(stat(path, &after), ==, 0);
    g_assert_cmpuint(before.st_ino, ==, after.st_ino);
    g_assert_cmpuint(managed_count(&fixture), ==, 1);
    g_assert_cmpint(stat(fixture.directory, &after), ==, 0);
    g_assert_cmpuint(after.st_mode & 0777, ==, 0700);
    g_free(same);
    /* An existing hash-shaped filename does not prove intact image bytes. */
    g_assert_true(g_file_set_contents(path, "damaged", -1, NULL));
    same = write_image(&fixture, bytes);
    g_assert_cmpstr(same, ==, first);
    assert_payload(same, bytes);
    g_assert_cmpuint(managed_count(&fixture), ==, 1);
    g_free(same);
    g_bytes_unref(bytes);

    gchar *previous = first;
    for (guint i = 2; i < 35; ++i) {
        bytes = image(i % 2, i);
        gchar *uri = write_image(&fixture, bytes);
        g_assert_cmpstr(uri, !=, previous);
        g_assert_true(g_str_has_suffix(uri, i % 2 ? ".jpg" : ".png"));
        assert_payload(uri, bytes);
        gchar *old = g_filename_from_uri(previous, NULL, NULL);
        g_assert_true(g_file_test(old, G_FILE_TEST_IS_REGULAR));
        g_assert_cmpuint(managed_count(&fixture), ==, 2);
        g_free(old);
        g_free(previous);
        previous = uri;
        g_bytes_unref(bytes);
    }
    /* free is deliberately not an I/O lifecycle operation. A new owner
     * removes orphaned exports on its first write, with the same identity. */
    geezer_artwork_export_free(fixture.export);
    g_assert_cmpuint(managed_count(&fixture), ==, 2);
    fixture.export = geezer_artwork_export_new(fixture.directory);
    bytes = image(FALSE, 34);
    same = write_image(&fixture, bytes);
    g_assert_cmpstr(same, ==, previous);
    g_assert_cmpuint(managed_count(&fixture), ==, 1);
    g_bytes_unref(bytes);
    g_free(previous);
    g_free(same);
    g_free(path);
    fixture_clear(&fixture);
}

static void test_invalid_cancelled_and_stale(void)
{
    Fixture fixture = fixture_new();
    GBytes *bytes = image(FALSE, 1);
    guint old = geezer_artwork_export_begin(fixture.export);
    guint current = geezer_artwork_export_begin(fixture.export);
    GError *error = NULL;
    g_assert_null(geezer_artwork_export_write(fixture.export, old, bytes, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_clear_error(&error);
    GCancellable *cancel = g_cancellable_new();
    g_cancellable_cancel(cancel);
    g_assert_null(geezer_artwork_export_write(fixture.export, current, bytes, cancel, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_clear_error(&error);
    g_assert_false(g_file_test(fixture.directory, G_FILE_TEST_EXISTS));
    GBytes *invalid = g_bytes_new_static("not an image", 12);
    g_assert_null(geezer_artwork_export_write(fixture.export, current, invalid, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
    g_clear_error(&error);
    g_bytes_unref(invalid);
    guint8 *oversized = g_malloc0(1024 * 1024 + 1);
    memcpy(oversized, "\211PNG\r\n\032\n", 8);
    invalid = g_bytes_new_take(oversized, 1024 * 1024 + 1);
    g_assert_null(geezer_artwork_export_write(fixture.export, current, invalid, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
    g_clear_error(&error);
    g_bytes_unref(invalid);
    gchar *uri = write_image(&fixture, bytes);
    geezer_artwork_export_clear(fixture.export, old, NULL);
    assert_payload(uri, bytes);
    current = geezer_artwork_export_begin(fixture.export);
    geezer_artwork_export_clear(fixture.export, current, cancel);
    assert_payload(uri, bytes);
    geezer_artwork_export_clear(fixture.export, current, NULL);
    g_assert_cmpuint(managed_count(&fixture), ==, 0);
    g_object_unref(cancel);
    g_bytes_unref(bytes);
    g_free(uri);
    fixture_clear(&fixture);
}

typedef struct {
    GMutex mutex;
    GCond condition;
    gboolean stage, entered, released;
    GeezerArtworkExport *export;
    guint generation;
    GBytes *bytes;
    gchar *result;
    GError *error;
} Race;

static void publication_gate(gboolean published, gpointer data)
{
    Race *race = data;
    if (published != race->stage) return;
    g_mutex_lock(&race->mutex);
    race->entered = TRUE;
    g_cond_signal(&race->condition);
    while (!race->released) g_cond_wait(&race->condition, &race->mutex);
    g_mutex_unlock(&race->mutex);
}

static gpointer racing_write(gpointer data)
{
    Race *race = data;
    race->result = geezer_artwork_export_write(race->export, race->generation,
        race->bytes, NULL, &race->error);
    return NULL;
}

static void test_superseded_publication(void)
{
    for (guint stage = 0; stage < 2; ++stage) {
        Fixture fixture = fixture_new();
        GBytes *original = image(FALSE, 1);
        gchar *original_uri = write_image(&fixture, original);
        Race race = {.stage = stage, .export = fixture.export,
            .generation = geezer_artwork_export_begin(fixture.export), .bytes = image(FALSE, 2)};
        g_mutex_init(&race.mutex);
        g_cond_init(&race.condition);
        geezer_artwork_export_test_hook(fixture.export, publication_gate, &race);
        GThread *worker = g_thread_new("export-race", racing_write, &race);
        g_mutex_lock(&race.mutex);
        gint64 deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
        while (!race.entered)
            g_assert_true(g_cond_wait_until(&race.condition, &race.mutex, deadline));
        /* The worker owns the filesystem mutex at both stages. begin must
         * return without waiting for that worker or the main loop. */
        guint newer = geezer_artwork_export_begin(fixture.export);
        race.released = TRUE;
        g_cond_signal(&race.condition);
        g_mutex_unlock(&race.mutex);
        g_thread_join(worker);
        g_assert_null(race.result);
        g_assert_error(race.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
        g_clear_error(&race.error);
        geezer_artwork_export_test_hook(fixture.export, NULL, NULL);
        g_assert_cmpuint(managed_count(&fixture), ==, 1);
        assert_payload(original_uri, original);
        gchar *next = geezer_artwork_export_write(fixture.export, newer, race.bytes, NULL, &race.error);
        g_assert_no_error(race.error);
        g_assert_nonnull(next);
        geezer_artwork_export_clear(fixture.export, race.generation, NULL);
        assert_payload(next, race.bytes);
        g_free(next);
        g_free(original_uri);
        g_bytes_unref(original);
        g_bytes_unref(race.bytes);
        g_cond_clear(&race.condition);
        g_mutex_clear(&race.mutex);
        fixture_clear(&fixture);
    }
}

static void test_storage_failures_and_security(void)
{
    Fixture fixture = fixture_new();
    GBytes *bytes = image(FALSE, 1);
    const gchar *disabled_paths[] = {NULL, "relative/path", "/"};
    for (guint i = 0; i < G_N_ELEMENTS(disabled_paths); ++i) {
        GeezerArtworkExport *disabled = geezer_artwork_export_new(disabled_paths[i]);
        GError *error = NULL;
        g_assert_null(geezer_artwork_export_write(disabled,
            geezer_artwork_export_begin(disabled), bytes, NULL, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        g_clear_error(&error);
        geezer_artwork_export_free(disabled);
    }
    gchar *sentinel = g_build_filename(fixture.root, "sentinel", NULL);
    g_assert_true(g_file_set_contents(sentinel, "unchanged", -1, NULL));
    GeezerArtworkExport *blocked = geezer_artwork_export_new(sentinel);
    GError *error = NULL;
    g_assert_null(geezer_artwork_export_write(blocked,
        geezer_artwork_export_begin(blocked), bytes, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_clear_error(&error);
    geezer_artwork_export_free(blocked);

    gchar *uri = write_image(&fixture, bytes);
    gchar *path = g_filename_from_uri(uri, NULL, NULL);
    g_assert_cmpint(unlink(path), ==, 0);
    for (guint kind = 0; kind < 3; ++kind) {
        if (kind == 0) g_assert_cmpint(symlink(sentinel, path), ==, 0);
        else if (kind == 1) g_assert_cmpint(link(sentinel, path), ==, 0);
        else g_assert_cmpint(mkfifo(path, 0600), ==, 0);
        guint generation = geezer_artwork_export_begin(fixture.export);
        g_assert_null(geezer_artwork_export_write(fixture.export, generation, bytes, NULL, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        g_clear_error(&error);
        geezer_artwork_export_clear(fixture.export, generation, NULL);
        struct stat st;
        g_assert_cmpint(lstat(path, &st), ==, 0);
        g_assert_cmpint(unlink(path), ==, 0);
    }
    gchar *linked = g_build_filename(fixture.root, "linked", NULL);
    g_assert_cmpint(symlink(fixture.directory, linked), ==, 0);
    blocked = geezer_artwork_export_new(linked);
    g_assert_null(geezer_artwork_export_write(blocked,
        geezer_artwork_export_begin(blocked), bytes, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_clear_error(&error);
    geezer_artwork_export_free(blocked);
    gchar *contents = NULL;
    g_assert_true(g_file_get_contents(sentinel, &contents, NULL, NULL));
    g_assert_cmpstr(contents, ==, "unchanged");
    g_free(contents);
    g_free(linked);
    g_free(path);
    g_free(uri);
    g_free(sentinel);
    g_bytes_unref(bytes);
    fixture_clear(&fixture);
}

static void obstruct_publish(gboolean published, gpointer data)
{
    if (!published) g_assert_cmpint(mkdir(data, 0700), ==, 0);
}

static void test_failed_publication_and_cleanup(void)
{
    Fixture fixture = fixture_new();
    GBytes *bytes = image(FALSE, 1);
    gchar *current = write_image(&fixture, bytes);
    GBytes *next = image(FALSE, 2);
    gchar *digest = g_compute_checksum_for_bytes(G_CHECKSUM_SHA256, next);
    gchar *name = g_strconcat(digest, ".png", NULL);
    gchar *obstruction = g_build_filename(fixture.directory, name, NULL);
    geezer_artwork_export_test_hook(fixture.export, obstruct_publish, obstruction);
    GError *error = NULL;
    guint generation = geezer_artwork_export_begin(fixture.export);
    g_assert_null(geezer_artwork_export_write(fixture.export, generation, next, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_clear_error(&error);
    geezer_artwork_export_test_hook(fixture.export, NULL, NULL);
    assert_payload(current, bytes);
    g_assert_cmpint(rmdir(obstruction), ==, 0);
    g_assert_cmpuint(managed_count(&fixture), ==, 1);
    gchar *orphan = g_build_filename(fixture.directory, name, NULL);
    gchar *temporary = g_build_filename(fixture.directory,
        ".tmp-01234567-89ab-cdef-0123-456789abcdef", NULL);
    gchar *unmanaged = g_build_filename(fixture.directory, "leave-this.txt", NULL);
    g_assert_true(g_file_set_contents(orphan, "orphan", -1, NULL));
    g_assert_true(g_file_set_contents(temporary, "temporary", -1, NULL));
    g_assert_true(g_file_set_contents(unmanaged, "leave this", -1, NULL));
    geezer_artwork_export_clear(fixture.export, generation, NULL);
    g_assert_cmpuint(managed_count(&fixture), ==, 0);
    g_assert_true(g_file_test(unmanaged, G_FILE_TEST_IS_REGULAR));
    g_free(orphan);
    g_free(temporary);
    g_free(unmanaged);
    g_free(obstruction);
    g_free(name);
    g_free(digest);
    g_free(current);
    g_bytes_unref(bytes);
    g_bytes_unref(next);
    fixture_clear(&fixture);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/artwork-export/payload-identity-bounds", test_payload_identity_and_bounds);
    g_test_add_func("/artwork-export/invalid-cancelled-stale", test_invalid_cancelled_and_stale);
    g_test_add_func("/artwork-export/superseded-publication", test_superseded_publication);
    g_test_add_func("/artwork-export/storage-failures-security", test_storage_failures_and_security);
    g_test_add_func("/artwork-export/failed-publication-cleanup", test_failed_publication_and_cleanup);
    return g_test_run();
}
