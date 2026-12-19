#define _POSIX_C_SOURCE 200809L
#include "artwork_store.h"
#include "test_helpers.h"

#include <fcntl.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#define NOW G_GINT64_CONSTANT(1700000000)
#define DAY (24 * 60 * 60)

static const gchar uri[] =
    "https://e-cdn-images.dzcdn.net/images/cover/0123456789abcdef0123456789abcdef/256x256-000000-80-0-0.jpg";

typedef struct {
    gchar *base, *directory;
    GeezerArtworkStore *store;
    GBytes *bytes;
} Fixture;


static Fixture fixture_new(void)
{
    Fixture fixture = {0};
    GError *error = NULL;
    fixture.base = g_dir_make_tmp("geezer-artwork-store-XXXXXX", &error);
    g_assert_no_error(error);
    fixture.directory = g_build_filename(fixture.base, "geezer", "artwork", NULL);
    fixture.store = geezer_artwork_store_new(fixture.directory);
    fixture.bytes = g_bytes_new_static("synthetic-validated-image", 25);
    return fixture;
}

static void fixture_clear(Fixture *fixture)
{
    geezer_artwork_store_free(fixture->store);
    g_bytes_unref(fixture->bytes);
    remove_tree(fixture->base);
    g_free(fixture->directory);
    g_free(fixture->base);
}

static gchar *path_for(Fixture *fixture, const gchar *key)
{
    gchar *name = geezer_artwork_store_test_name(key);
    gchar *path = g_build_filename(fixture->directory, name, NULL);
    g_free(name);
    return path;
}

static void save(Fixture *fixture, const gchar *key, gint64 now)
{
    g_assert_true(geezer_artwork_store_write(fixture->store, key, fixture->bytes,
        now, now + 90 * DAY, now, NULL));
}

static void assert_hit(Fixture *fixture, const gchar *key, gint64 now)
{
    gint64 stored = 0, fresh = 0;
    GBytes *bytes = geezer_artwork_store_read(fixture->store, key, now, &stored, &fresh, NULL);
    g_assert_nonnull(bytes);
    g_assert_true(g_bytes_equal(bytes, fixture->bytes));
    g_assert_cmpint(stored, <=, now);
    g_assert_cmpint(fresh, >, now);
    g_bytes_unref(bytes);
}

static guint count_files(Fixture *fixture, const gchar *suffix, guint64 *bytes)
{
    GDir *directory = g_dir_open(fixture->directory, 0, NULL);
    g_assert_nonnull(directory);
    guint count = 0;
    if (bytes) *bytes = 0;
    const gchar *name;
    while ((name = g_dir_read_name(directory))) {
        if (!g_str_has_suffix(name, suffix)) continue;
        gchar *path = g_build_filename(fixture->directory, name, NULL);
        struct stat st;
        g_assert_cmpint(lstat(path, &st), ==, 0);
        if (S_ISREG(st.st_mode)) {
            ++count;
            if (bytes) *bytes += st.st_size;
        }
        g_free(path);
    }
    g_dir_close(directory);
    return count;
}

static void set_mtime(const gchar *path, gint64 when)
{
    struct timespec times[2] = {{.tv_nsec = UTIME_OMIT}, {.tv_sec = when}};
    g_assert_cmpint(utimensat(AT_FDCWD, path, times, AT_SYMLINK_NOFOLLOW), ==, 0);
}

static void test_round_trip_restart(void)
{
    Fixture fixture = fixture_new();
    g_assert_false(g_file_test(fixture.directory, G_FILE_TEST_EXISTS));
    save(&fixture, uri, NOW);
    gchar *path = path_for(&fixture, uri);
    struct stat st;
    g_assert_cmpint(stat(path, &st), ==, 0);
    g_assert_cmpuint(st.st_mode & 0777, ==, 0600);
    g_assert_cmpuint(st.st_size, ==, 96 + g_bytes_get_size(fixture.bytes));
    g_assert_cmpint(stat(fixture.directory, &st), ==, 0);
    g_assert_cmpuint(st.st_mode & 0777, ==, 0700);
    assert_hit(&fixture, uri, NOW + 1);
    geezer_artwork_store_free(fixture.store);
    fixture.store = geezer_artwork_store_new(fixture.directory);
    assert_hit(&fixture, uri, NOW + 2);
    g_free(path);
    fixture_clear(&fixture);
}

static void test_disabled_and_invalid_directory(void)
{
    Fixture fixture = fixture_new();
    GeezerArtworkStore *disabled = geezer_artwork_store_new(NULL);
    g_assert_false(geezer_artwork_store_write(disabled, uri, fixture.bytes, NOW, NOW + DAY, NOW, NULL));
    g_assert_null(geezer_artwork_store_read(disabled, uri, NOW, NULL, NULL, NULL));
    geezer_artwork_store_free(disabled);
    disabled = geezer_artwork_store_new("relative/path");
    g_assert_null(geezer_artwork_store_read(disabled, uri, NOW, NULL, NULL, NULL));
    geezer_artwork_store_free(disabled);
    gchar *file = g_build_filename(fixture.base, "regular-file", NULL);
    g_assert_true(g_file_set_contents(file, "unchanged", -1, NULL));
    disabled = geezer_artwork_store_new(file);
    g_assert_false(geezer_artwork_store_write(disabled, uri, fixture.bytes, NOW, NOW + DAY, NOW, NULL));
    g_assert_null(geezer_artwork_store_read(disabled, uri, NOW, NULL, NULL, NULL));
    geezer_artwork_store_free(disabled);
    gchar *contents = NULL;
    g_assert_true(g_file_get_contents(file, &contents, NULL, NULL));
    g_assert_cmpstr(contents, ==, "unchanged");
    g_free(contents); g_free(file);
    g_assert_false(g_file_test(fixture.directory, G_FILE_TEST_EXISTS));
    fixture_clear(&fixture);
}

static void test_keys_and_payload_identity(void)
{
    Fixture fixture = fixture_new();
    save(&fixture, uri, NOW);
    save(&fixture, "another-normalized-public-uri", NOW);
    gchar *first = path_for(&fixture, uri);
    gchar *second = path_for(&fixture, "another-normalized-public-uri");
    g_assert_cmpstr(first, !=, second);
    gchar *record = NULL;
    gsize length = 0;
    g_assert_true(g_file_get_contents(first, &record, &length, NULL));
    /* Copying a complete valid record under another image key is rejected. */
    g_assert_true(g_file_set_contents(second, record, length, NULL));
    g_assert_null(geezer_artwork_store_read(fixture.store, "another-normalized-public-uri", NOW,
        NULL, NULL, NULL));
    assert_hit(&fixture, uri, NOW);
    g_free(record); g_free(first); g_free(second);
    fixture_clear(&fixture);
}

static void test_corruption_and_length_bounds(void)
{
    Fixture fixture = fixture_new();
    gchar *path = path_for(&fixture, uri);
    for (guint kind = 0; kind < 7; ++kind) {
        save(&fixture, uri, NOW);
        gchar *record = NULL;
        gsize length = 0;
        g_assert_true(g_file_get_contents(path, &record, &length, NULL));
        switch (kind) {
        case 0: record[0] ^= 1; break;             /* Magic. */
        case 1: record[11] = 2; break;             /* Format version. */
        case 2: record[length - 1] ^= 1; break;    /* Payload checksum. */
        case 3: record[31] ^= 1; break;            /* Metadata checksum. */
        case 4: length = 10; break;                /* Truncated header. */
        case 5:
            record = g_realloc(record, ++length);
            record[length - 1] = 1;               /* Trailing data. */
            break;
        default: break;
        }
        g_assert_true(g_file_set_contents(path, record, length, NULL));
        if (kind == 6) {
            int fd = open(path, O_WRONLY);
            g_assert_cmpint(fd, >=, 0);
            g_assert_cmpint(ftruncate(fd, 1024 * 1024 + 97), ==, 0);
            close(fd);
        }
        g_assert_null(geezer_artwork_store_read(fixture.store, uri, NOW, NULL, NULL, NULL));
        g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
        g_free(record);
    }
    g_free(path);
    fixture_clear(&fixture);
}

static void test_expiry_and_clock_rollback(void)
{
    Fixture fixture = fixture_new();
    g_assert_true(geezer_artwork_store_write(fixture.store, uri, fixture.bytes,
        NOW, NOW + 10000, NOW, NULL));
    gint64 stored = 0, fresh = 0;
    GBytes *bytes = geezer_artwork_store_read(fixture.store, uri, NOW + 3601,
        &stored, &fresh, NULL);
    g_assert_nonnull(bytes);
    g_assert_cmpint(stored, ==, NOW);
    g_assert_cmpint(fresh, ==, NOW + 10000);
    g_bytes_unref(bytes);
    assert_hit(&fixture, uri, NOW + 9999);
    g_assert_null(geezer_artwork_store_read(fixture.store, uri, NOW + 10000, NULL, NULL, NULL));
    save(&fixture, uri, NOW);
    g_assert_null(geezer_artwork_store_read(fixture.store, uri, NOW - 1, NULL, NULL, NULL));
    g_assert_false(geezer_artwork_store_write(fixture.store, uri, fixture.bytes,
        NOW, NOW, NOW, NULL));
    fixture_clear(&fixture);
}

static void test_touch_and_unused_retention(void)
{
    Fixture fixture = fixture_new();
    save(&fixture, uri, NOW);
    gchar *path = path_for(&fixture, uri);
    assert_hit(&fixture, uri, NOW + 1000);
    struct stat st;
    g_assert_cmpint(stat(path, &st), ==, 0);
    g_assert_cmpint(st.st_mtime, ==, NOW);
    assert_hit(&fixture, uri, NOW + 3601);
    g_assert_cmpint(stat(path, &st), ==, 0);
    g_assert_cmpint(st.st_mtime, ==, NOW + 3601);
    g_assert_null(geezer_artwork_store_read(fixture.store, uri, NOW + 3601 + 30 * DAY,
        NULL, NULL, NULL));
    g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
    g_free(path);
    fixture_clear(&fixture);
}

static void test_entry_quota(void)
{
    Fixture fixture = fixture_new();
    geezer_artwork_store_test_limits(fixture.store, 4096, 4, 2048, 2);
    for (guint i = 0; i < 5; ++i) {
        gchar *key = g_strdup_printf("image-%u", i);
        save(&fixture, key, NOW + i);
        g_free(key);
    }
    g_assert_cmpuint(count_files(&fixture, ".art", NULL), ==, 3);
    g_assert_null(geezer_artwork_store_read(fixture.store, "image-0", NOW + 5, NULL, NULL, NULL));
    g_assert_null(geezer_artwork_store_read(fixture.store, "image-1", NOW + 5, NULL, NULL, NULL));
    assert_hit(&fixture, "image-2", NOW + 5);
    assert_hit(&fixture, "image-4", NOW + 5);
    fixture_clear(&fixture);
}

static void test_byte_quota_and_unfit_record(void)
{
    Fixture fixture = fixture_new();
    g_bytes_unref(fixture.bytes);
    fixture.bytes = g_bytes_new_take(g_malloc0(300), 300);
    geezer_artwork_store_test_limits(fixture.store, 1000, 100, 600, 90);
    save(&fixture, "one", NOW);
    save(&fixture, "two", NOW + 1);
    save(&fixture, "three", NOW + 2);
    guint64 bytes;
    g_assert_cmpuint(count_files(&fixture, ".art", &bytes), ==, 2);
    g_assert_cmpuint(bytes, <=, 1000);
    g_assert_null(geezer_artwork_store_read(fixture.store, "one", NOW + 2, NULL, NULL, NULL));
    GBytes *large = g_bytes_new_take(g_malloc0(1001), 1001);
    g_assert_false(geezer_artwork_store_write(fixture.store, "too-big", large, NOW,
        NOW + DAY, NOW, NULL));
    g_assert_cmpuint(count_files(&fixture, ".art", NULL), ==, 2);
    g_bytes_unref(large);
    fixture_clear(&fixture);
}

typedef struct { Fixture *fixture; guint start; } Writer;

static gpointer write_many(gpointer data)
{
    Writer *writer = data;
    for (guint i = 0; i < 20; ++i) {
        gchar *key = g_strdup_printf("concurrent-%u", writer->start + i);
        save(writer->fixture, key, NOW);
        g_free(key);
    }
    return NULL;
}

static void test_concurrent_writers(void)
{
    Fixture fixture = fixture_new();
    geezer_artwork_store_test_limits(fixture.store, 2048, 8, 1024, 4);
    Writer first = {&fixture, 0}, second = {&fixture, 100};
    GThread *a = g_thread_new("cache-first", write_many, &first);
    GThread *b = g_thread_new("cache-second", write_many, &second);
    g_thread_join(a); g_thread_join(b);
    guint64 bytes;
    g_assert_cmpuint(count_files(&fixture, ".art", &bytes), <=, 8);
    g_assert_cmpuint(bytes, <=, 2048);
    fixture_clear(&fixture);
}

static void test_two_store_owners(void)
{
    Fixture fixture = fixture_new();
    geezer_artwork_store_test_limits(fixture.store, 4096, 4, 2048, 2);
    GeezerArtworkStore *second = geezer_artwork_store_new(fixture.directory);
    geezer_artwork_store_test_limits(second, 4096, 4, 2048, 2);
    for (guint i = 0; i < 10; ++i) {
        gchar *key = g_strdup_printf("owner-%u", i);
        g_assert_true(geezer_artwork_store_write(i % 2 ? second : fixture.store,
            key, fixture.bytes, NOW, NOW + DAY, NOW, NULL));
        g_assert_cmpuint(count_files(&fixture, ".art", NULL), <=, 4);
        g_free(key);
    }
    geezer_artwork_store_free(second);
    fixture_clear(&fixture);
}

static void test_symlinks_and_special_files(void)
{
    Fixture fixture = fixture_new();
    save(&fixture, uri, NOW);
    gchar *path = path_for(&fixture, uri);
    g_assert_cmpint(unlink(path), ==, 0);
    gchar *outside = g_build_filename(fixture.base, "sentinel", NULL);
    g_assert_true(g_file_set_contents(outside, "do not modify", -1, NULL));
    g_assert_cmpint(symlink(outside, path), ==, 0);
    g_assert_null(geezer_artwork_store_read(fixture.store, uri, NOW, NULL, NULL, NULL));
    g_assert_false(geezer_artwork_store_write(fixture.store, uri, fixture.bytes, NOW,
        NOW + DAY, NOW, NULL));
    geezer_artwork_store_remove(fixture.store, uri, NULL);
    g_assert_true(g_file_test(path, G_FILE_TEST_IS_SYMLINK));
    g_assert_cmpint(unlink(path), ==, 0);
    g_assert_cmpint(mkfifo(path, 0600), ==, 0);
    g_assert_null(geezer_artwork_store_read(fixture.store, uri, NOW, NULL, NULL, NULL));
    g_assert_false(geezer_artwork_store_write(fixture.store, uri, fixture.bytes, NOW,
        NOW + DAY, NOW, NULL));
    gchar *link = g_build_filename(fixture.base, "linked-directory", NULL);
    g_assert_cmpint(symlink(fixture.directory, link), ==, 0);
    GeezerArtworkStore *linked = geezer_artwork_store_new(link);
    g_assert_false(geezer_artwork_store_write(linked, "other", fixture.bytes, NOW,
        NOW + DAY, NOW, NULL));
    geezer_artwork_store_free(linked);
    gchar *contents = NULL;
    g_assert_true(g_file_get_contents(outside, &contents, NULL, NULL));
    g_assert_cmpstr(contents, ==, "do not modify");
    g_free(contents); g_free(link); g_free(outside); g_free(path);
    fixture_clear(&fixture);
}

static void test_cancelled_operations(void)
{
    Fixture fixture = fixture_new();
    GCancellable *cancel = g_cancellable_new();
    g_cancellable_cancel(cancel);
    g_assert_null(geezer_artwork_store_read(fixture.store, uri, NOW, NULL, NULL, cancel));
    g_assert_false(geezer_artwork_store_write(fixture.store, uri, fixture.bytes, NOW,
        NOW + DAY, NOW, cancel));
    g_assert_false(g_file_test(fixture.directory, G_FILE_TEST_EXISTS));
    save(&fixture, uri, NOW);
    geezer_artwork_store_remove(fixture.store, uri, cancel);
    g_assert_null(geezer_artwork_store_read(fixture.store, uri, NOW, NULL, NULL, cancel));
    assert_hit(&fixture, uri, NOW);
    g_object_unref(cancel);
    fixture_clear(&fixture);
}

static void test_atomic_write_failure(void)
{
    Fixture fixture = fixture_new();
    save(&fixture, uri, NOW);
    GBytes *replacement = g_bytes_new_static("replacement", 11);
    geezer_artwork_store_test_fail_next_write(fixture.store);
    g_assert_false(geezer_artwork_store_write(fixture.store, uri, replacement,
        NOW + 1, NOW + DAY, NOW + 1, NULL));
    assert_hit(&fixture, uri, NOW + 1);
    GDir *directory = g_dir_open(fixture.directory, 0, NULL);
    const gchar *name;
    while ((name = g_dir_read_name(directory)))
        g_assert_false(g_str_has_prefix(name, ".tmp-"));
    g_dir_close(directory);
    g_bytes_unref(replacement);
    fixture_clear(&fixture);
}

static void test_orphans_and_unmanaged_files(void)
{
    Fixture fixture = fixture_new();
    save(&fixture, uri, NOW);
    gchar *old = g_build_filename(fixture.directory, ".tmp-01234567-89ab-cdef-0123-456789abcdef", NULL);
    gchar *recent = g_build_filename(fixture.directory, ".tmp-11111111-89ab-cdef-0123-456789abcdef", NULL);
    gchar *unmanaged = g_build_filename(fixture.directory, "leave-this.txt", NULL);
    g_assert_true(g_file_set_contents(old, "old", -1, NULL));
    g_assert_true(g_file_set_contents(recent, "recent", -1, NULL));
    g_assert_true(g_file_set_contents(unmanaged, "unmanaged", -1, NULL));
    set_mtime(old, NOW - 3601);
    set_mtime(recent, NOW);
    set_mtime(unmanaged, NOW - 40 * DAY);
    geezer_artwork_store_free(fixture.store);
    fixture.store = geezer_artwork_store_new(fixture.directory);
    assert_hit(&fixture, uri, NOW);
    g_assert_false(g_file_test(old, G_FILE_TEST_EXISTS));
    g_assert_true(g_file_test(recent, G_FILE_TEST_EXISTS));
    g_assert_true(g_file_test(unmanaged, G_FILE_TEST_EXISTS));
    g_free(old); g_free(recent); g_free(unmanaged);
    fixture_clear(&fixture);
}

static void test_lock_contention(void)
{
    Fixture fixture = fixture_new();
    save(&fixture, uri, NOW);
    gchar *path = g_build_filename(fixture.directory, ".lock", NULL);
    int fd = open(path, O_RDWR | O_CLOEXEC);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(flock(fd, LOCK_EX | LOCK_NB), ==, 0);
    g_assert_null(geezer_artwork_store_read(fixture.store, uri, NOW, NULL, NULL, NULL));
    g_assert_false(geezer_artwork_store_write(fixture.store, "contended", fixture.bytes,
        NOW, NOW + DAY, NOW, NULL));
    g_assert_cmpint(flock(fd, LOCK_UN), ==, 0);
    close(fd);
    assert_hit(&fixture, uri, NOW);
    g_free(path);
    fixture_clear(&fixture);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/artwork-store/round-trip-restart", test_round_trip_restart);
    g_test_add_func("/artwork-store/disabled-invalid-directory", test_disabled_and_invalid_directory);
    g_test_add_func("/artwork-store/key-payload-identity", test_keys_and_payload_identity);
    g_test_add_func("/artwork-store/corruption-length-bounds", test_corruption_and_length_bounds);
    g_test_add_func("/artwork-store/expiry-clock-rollback", test_expiry_and_clock_rollback);
    g_test_add_func("/artwork-store/touch-unused-retention", test_touch_and_unused_retention);
    g_test_add_func("/artwork-store/entry-quota", test_entry_quota);
    g_test_add_func("/artwork-store/byte-quota-unfit", test_byte_quota_and_unfit_record);
    g_test_add_func("/artwork-store/concurrent-writers", test_concurrent_writers);
    g_test_add_func("/artwork-store/two-store-owners", test_two_store_owners);
    g_test_add_func("/artwork-store/symlinks-special-files", test_symlinks_and_special_files);
    g_test_add_func("/artwork-store/cancellation", test_cancelled_operations);
    g_test_add_func("/artwork-store/atomic-write-failure", test_atomic_write_failure);
    g_test_add_func("/artwork-store/orphans-unmanaged", test_orphans_and_unmanaged_files);
    g_test_add_func("/artwork-store/lock-contention", test_lock_contention);
    return g_test_run();
}
