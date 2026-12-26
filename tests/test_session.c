#define _POSIX_C_SOURCE 200809L
#include "session.h"
#include "test_helpers.h"

#include <fcntl.h>
#include <glib/gstdio.h>
#include <locale.h>
#include <math.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

G_DEFINE_AUTOPTR_CLEANUP_FUNC(GeezerSession, geezer_session_free)

typedef struct { gchar *home, *state, *dir, *path, *window; } Fixture;

static const gchar cover_id[] = "0123456789aBcDeF0123456789AbCdEf";


static void setup(Fixture *f, gconstpointer unused)
{
    (void)unused;
    f->home = g_dir_make_tmp("geezer-session-XXXXXX", NULL);
    g_assert_nonnull(f->home);
    f->state = g_build_filename(f->home, "xdg", NULL);
    f->dir = g_build_filename(f->state, "geezer", NULL);
    f->path = g_build_filename(f->dir, "12.json", NULL);
    f->window = g_build_filename(f->dir, "window", NULL);
    g_setenv("HOME", f->home, TRUE);
    g_setenv("XDG_STATE_HOME", f->state, TRUE);
}

static void teardown(Fixture *f, gconstpointer unused)
{
    (void)unused;
    remove_tree(f->home);
    g_free(f->window); g_free(f->path); g_free(f->dir); g_free(f->state); g_free(f->home);
}

static void save_ok(const GeezerSession *s)
{
    GError *error = NULL;
    gboolean ok = geezer_session_save(s, &error);
    g_assert_no_error(error);
    g_assert_true(ok);
}

static GeezerSession *load_ok(const gchar *id)
{
    GError *error = NULL;
    GeezerSession *s = geezer_session_load(id, FALSE, &error);
    g_assert_no_error(error);
    g_assert_nonnull(s);
    g_assert_cmpstr(s->account_id, ==, id);
    return s;
}

static void reject_save(const GeezerSession *s)
{
    g_autoptr(GError) error = NULL;
    g_assert_false(geezer_session_save(s, &error));
    g_assert_nonnull(error);
    g_assert_null(strstr(error->message, "CANARY"));
}

static void reject_load(const gchar *id)
{
    g_autoptr(GError) error = NULL;
    g_assert_null(geezer_session_load(id, FALSE, &error));
    g_assert_nonnull(error);
    g_assert_null(strstr(error->message, "CANARY"));
}

static gboolean remove_profile(const gchar *id, GError **error)
{
    g_assert_null(geezer_session_load(id, FALSE, error));
    g_assert_no_error(*error);
    return TRUE;
}

static void reject_remove(const gchar *id)
{
    g_autoptr(GError) error = NULL;
    g_assert_false(geezer_session_remove(id, remove_profile, NULL, &error));
    g_assert_nonnull(error);
    g_assert_null(strstr(error->message, "CANARY"));
}

static void save_window(const GeezerSessionLayout *layout)
{
    GError *error = NULL;
    g_assert_true(geezer_window_save(layout, &error));
    g_assert_no_error(error);
}

static void assert_window(GeezerSessionLayout expected)
{
    GeezerSessionLayout got = {1, 2, TRUE, 0.5, TRUE};
    GError *error = NULL;
    g_assert_true(geezer_window_load(&got, &error));
    g_assert_no_error(error);
    g_assert_cmpfloat(got.navigation_width, ==, expected.navigation_width);
    g_assert_cmpfloat(got.queue_width, ==, expected.queue_width);
    g_assert_cmpint(got.queue_open, ==, expected.queue_open);
    g_assert_cmpfloat(got.volume, ==, expected.volume);
    g_assert_cmpint(got.background_notice_sent, ==, expected.background_notice_sent);
}

static void reject_window_load(void)
{
    GeezerSessionLayout layout = {1, 2, TRUE, 0.5, TRUE};
    g_autoptr(GError) error = NULL;
    g_assert_false(geezer_window_load(&layout, &error));
    g_assert_nonnull(error);
    g_assert_null(strstr(error->message, "CANARY"));
    g_assert_cmpfloat(layout.navigation_width, ==, 0);
    g_assert_cmpfloat(layout.queue_width, ==, 0);
    g_assert_false(layout.queue_open);
    g_assert_false(layout.background_notice_sent);
    g_assert_cmpfloat(layout.volume, ==, 1);
    g_assert_false(geezer_window_load(&layout, NULL));
}

static void reject_window_save(const GeezerSessionLayout *layout)
{
    g_autoptr(GError) error = NULL;
    g_assert_false(geezer_window_save(layout, &error));
    g_assert_nonnull(error);
}

static GeezerSessionItem *add_item(GeezerSession *s, guint64 serial, const gchar *id)
{
    GeezerSessionItem *item = g_new0(GeezerSessionItem, 1);
    item->serial = serial;
    item->id = g_strdup(id);

    g_ptr_array_add(s->items, item);
    return item;
}

static void locations(Fixture *f, gconstpointer unused)
{
    (void)unused;
    g_autoptr(GError) error = NULL;
    GeezerSessionLayout defaults = { .volume = 1 }, layout = {240.25, 320.625, TRUE, 0, FALSE};
    g_unsetenv("HOME"); /* A valid XDG base is sufficient on its own. */
    g_assert_null(geezer_session_load("12", FALSE, &error));
    g_assert_no_error(error);
    g_autoptr(GeezerSession) s = geezer_session_load("12", TRUE, &error);
    g_assert_no_error(error);
    g_assert_true(geezer_session_valid(s));
    g_assert_cmpstr(s->account_id, ==, "12");
    g_assert_cmpuint(s->items->len, ==, 0);
    g_assert_true(geezer_session_remove("12", remove_profile, NULL, &error));
    g_assert_no_error(error);
    assert_window(defaults);
    g_assert_false(g_file_test(f->state, G_FILE_TEST_EXISTS));
    save_ok(s);
    g_assert_true(g_file_test(f->path, G_FILE_TEST_IS_REGULAR));
    g_setenv("XDG_STATE_HOME", "relative", TRUE);
    g_setenv("HOME", f->home, TRUE);
    g_assert_null(geezer_session_load("12", FALSE, &error));
    g_assert_no_error(error);

    save_window(&layout);
    save_ok(s);
    g_autofree gchar *fallback = g_build_filename(f->home, ".local/state/geezer/12.json", NULL);
    g_autofree gchar *window = g_build_filename(f->home, ".local/state/geezer/window", NULL);
    g_assert_true(g_file_test(fallback, G_FILE_TEST_IS_REGULAR));
    g_assert_true(g_file_test(window, G_FILE_TEST_IS_REGULAR));
    g_unsetenv("XDG_STATE_HOME");
    g_autoptr(GeezerSession) loaded = load_ok("12");
    g_assert_cmpuint(loaded->items->len, ==, 0);
    assert_window(layout);
    g_setenv("HOME", "relative", TRUE);
    reject_load("12"); reject_save(s); reject_remove("12");
    reject_window_load(); reject_window_save(&layout);
    g_setenv("XDG_STATE_HOME", f->state, TRUE);
    g_autoptr(GeezerSession) empty = load_ok("12");
    g_assert_cmpuint(empty->items->len, ==, 0);
    g_assert_cmpuint(empty->cursor, ==, G_MAXUINT);
    g_assert_false(empty->resumable);
    assert_window(defaults);
}

static void account_ids(Fixture *f, gconstpointer unused)
{
    (void)unused;
    g_autoptr(GeezerSession) s = geezer_session_new();
    const gchar *bad[] = {NULL, "", "0", "000", "012", "-12", "+12", "12 ", " 12", "12\n", "１２",
        "12.json", "../12", "/12", "12/3", "CANARY", "123456789012345678901234567890123"};
    for (guint i = 0; i < G_N_ELEMENTS(bad); ++i) {
        s->account_id = g_strdup(bad[i]);
        g_assert_false(geezer_session_valid(s));
        reject_save(s);
        reject_load(bad[i]);
        reject_remove(bad[i]);
        g_clear_pointer(&s->account_id, g_free);
    }
    g_assert_false(g_file_test(f->state, G_FILE_TEST_EXISTS));
    s->account_id = g_strdup("1");
    save_ok(s);
    g_autoptr(GeezerSession) empty = load_ok("1");
    g_assert_cmpuint(empty->items->len, ==, 0);
}

static void isolation(Fixture *f, gconstpointer unused)
{
    (void)unused;
    g_autoptr(GError) error = NULL;
    g_autoptr(GeezerSession) a = geezer_session_new(), b = geezer_session_new();
    a->account_id = g_strdup("12");
    b->account_id = g_strdup("12345678901234567890123456789012");
    add_item(a, 5, "20");
    a->cursor = 0; a->resumable = TRUE; a->position_us = 17000; a->flow = TRUE;
    GeezerSessionLayout layout = {240, 300, TRUE, 0.75, TRUE};
    save_window(&layout);
    save_ok(a);
    g_assert_null(geezer_session_load(b->account_id, FALSE, &error));
    g_assert_no_error(error);
    save_ok(b);
    g_autofree gchar *other = g_build_filename(f->dir, "12345678901234567890123456789012.json", NULL);
    g_autofree gchar *empty = NULL;
    g_assert_true(g_file_get_contents(other, &empty, NULL, NULL));
    g_assert_null(strstr(empty, "\"volume\""));
    g_assert_null(strstr(empty, "\"queue_open\""));
    g_assert_null(strstr(empty, "\"background_notice_sent\""));
    g_assert_null(strstr(empty, "\"navigation_width\""));
    g_assert_null(strstr(empty, "\"queue_width\""));
    add_item(b, 5, "30");
    b->shuffle = TRUE; b->repeat = 2;
    save_ok(b);
    assert_window(layout);
    layout.volume = 0.25;
    save_window(&layout);
    g_autofree gchar *window = NULL;
    g_assert_true(g_file_get_contents(f->window, &window, NULL, NULL));
    g_assert_null(strstr(window, "\"account_id\""));
    g_assert_null(strstr(window, "\"items\""));
    g_autoptr(GeezerSession) first = load_ok(a->account_id);
    g_assert_cmpuint(first->items->len, ==, 1);
    g_assert_cmpstr(((GeezerSessionItem *)first->items->pdata[0])->id, ==, "20");
    g_assert_true(first->flow); g_assert_false(first->shuffle);
    g_assert_cmpint(first->position_us, ==, 17000);

    /* A misplaced file must not restore even an empty queue under another ID. */
    g_assert_true(g_file_set_contents(f->path, empty, -1, NULL));
    reject_load(a->account_id);
    g_assert_true(geezer_session_remove(a->account_id, remove_profile, NULL, &error));
    g_assert_no_error(error);
    g_assert_false(g_file_test(f->path, G_FILE_TEST_EXISTS));
    g_assert_true(geezer_session_remove(a->account_id, remove_profile, NULL, &error));
    g_assert_no_error(error);
    g_assert_null(geezer_session_load(a->account_id, FALSE, &error));
    g_assert_no_error(error);
    g_autoptr(GeezerSession) second = load_ok(b->account_id);
    g_assert_cmpuint(second->items->len, ==, 1);
    g_assert_cmpstr(((GeezerSessionItem *)second->items->pdata[0])->id, ==, "30");
    g_assert_false(second->flow); g_assert_true(second->shuffle);
    g_assert_cmpuint(second->repeat, ==, 2);
    g_assert_true(geezer_session_remove(b->account_id, remove_profile, NULL, &error));
    g_assert_no_error(error);
    g_assert_false(g_file_test(other, G_FILE_TEST_EXISTS));
    assert_window(layout);
}

static gboolean fail_profile_removal(const gchar *id, GError **error)
{
    g_assert_cmpstr(id, ==, "12");
    g_assert_null(geezer_session_load(id, FALSE, error));
    g_assert_no_error(*error);
    g_set_error_literal(error, G_FILE_ERROR, G_FILE_ERROR_ACCES, "Synthetic profile failure");
    return FALSE;
}

static void removal_rollback(Fixture *f, gconstpointer unused)
{
    (void)unused;
    const gchar bytes[] = "malformed\0queue";
    g_assert_cmpint(g_mkdir_with_parents(f->dir, 0700), ==, 0);
    g_assert_true(g_file_set_contents(f->path, bytes, sizeof bytes, NULL));
    g_autoptr(GError) error = NULL;
    g_assert_null(geezer_session_load("12", TRUE, &error));
    g_assert_nonnull(error);
    g_clear_error(&error);
    GeezerSessionRollback rollback = GEEZER_SESSION_ROLLBACK_FAILED;
    g_assert_false(geezer_session_remove("12", fail_profile_removal, &rollback, &error));
    g_assert_cmpint(rollback, ==, GEEZER_SESSION_UNCHANGED);
    g_assert_error(error, G_FILE_ERROR, G_FILE_ERROR_ACCES);
    g_clear_error(&error);
    g_autofree gchar *restored = NULL;
    gsize length;
    g_assert_true(g_file_get_contents(f->path, &restored, &length, NULL));
    g_assert_cmpmem(restored, length, bytes, sizeof bytes);
    g_assert_true(geezer_session_remove("12", remove_profile, NULL, &error));
    g_assert_no_error(error);
    g_autoptr(GDir) dir = g_dir_open(f->dir, 0, NULL);
    g_assert_nonnull(dir);
    g_assert_null(g_dir_read_name(dir));
}

static void roundtrip(Fixture *f, gconstpointer unused)
{
    (void)unused;
    g_autoptr(GeezerSession) s = geezer_session_new();
    s->account_id = g_strdup("12"); s->shuffle = TRUE; s->flow = TRUE; s->repeat = 2;
    s->position_us = G_MAXINT64 - 1; s->cursor = 1;
    s->resumable = TRUE;
    add_item(s, G_MAXUINT64 - 1, "42");
    GeezerSessionItem *track = add_item(s, G_MAXUINT64, "42");
    track->title = g_strdup("Deux \"échos\" \\ 踊"); track->artist = g_strdup("Duo"); track->album = g_strdup("");
    track->source_path = g_strdup("/search/track?q=Deux%20%C3%A9chos");
    track->artist_path = g_strdup("/artist/12"); track->album_path = g_strdup("/album/34");
    track->source_title = g_strdup("Search results"); track->duration_us = G_MAXINT64;
    track->cover_id = g_strdup(cover_id);
    track->source_position = G_MAXUINT; track->source_occurrence = 1;
    GeezerSessionLayout layout = {0, 312.5, TRUE, 0.20000000000000004, TRUE};

    mode_t mask = umask(0);
    save_ok(s);
    save_window(&layout);
    umask(mask);
    struct stat st;
    g_assert_cmpint(stat(f->path, &st), ==, 0); g_assert_cmpuint(st.st_mode & 0777, ==, 0600);
    g_assert_cmpint(stat(f->window, &st), ==, 0); g_assert_cmpuint(st.st_mode & 0777, ==, 0600);
    g_assert_cmpint(stat(f->dir, &st), ==, 0); g_assert_cmpuint(st.st_mode & 0777, ==, 0700);
    g_autoptr(GeezerSession) copy = load_ok(s->account_id);
    g_assert_cmpuint(copy->repeat, ==, 2);
    g_assert_true(copy->flow); g_assert_true(copy->shuffle); g_assert_true(copy->resumable);
    g_assert_cmpint(copy->position_us, ==, s->position_us); g_assert_cmpuint(copy->cursor, ==, 1);
    g_assert_cmpuint(copy->items->len, ==, 2);
    GeezerSessionItem *first = copy->items->pdata[0], *second = copy->items->pdata[1];
    g_assert_cmpstr(first->id, ==, "42"); g_assert_cmpuint(first->serial, ==, G_MAXUINT64 - 1);
    g_assert_null(first->album);
    g_assert_null(first->cover_id); g_assert_cmpstr(second->cover_id, ==, cover_id);
    g_assert_cmpuint(second->serial, ==, G_MAXUINT64); g_assert_cmpstr(second->id, ==, first->id);
    g_assert_cmpstr(second->title, ==, track->title); g_assert_cmpstr(second->artist, ==, track->artist);
    g_assert_cmpstr(second->album, ==, ""); g_assert_cmpstr(second->source_path, ==, track->source_path);
    g_assert_cmpstr(second->source_title, ==, track->source_title);
    g_assert_cmpstr(second->artist_path, ==, track->artist_path); g_assert_cmpstr(second->album_path, ==, track->album_path);
    g_assert_cmpint(second->duration_us, ==, G_MAXINT64); g_assert_cmpuint(second->source_position, ==, G_MAXUINT);
    g_assert_cmpuint(second->source_occurrence, ==, 1);
    assert_window(layout);
}

static void flow_path(Fixture *f, gconstpointer unused)
{
    (void)unused;
    g_autoptr(GeezerSession) s = geezer_session_new();
    s->account_id = g_strdup("12");
    s->flow = TRUE;
    s->flow_path = g_strdup("/flow/genre_3");
    s->cursor = 0;
    add_item(s, 1, "10")->source_path = g_strdup("/album/12");
    add_item(s, 2, "20")->source_path = g_strdup("/flow/mood-A");
    add_item(s, 3, "30")->source_path = g_strdup("/flow/bad/path");
    add_item(s, 4, "40")->source_path = g_strdup("/smart/daily-2");
    add_item(s, 5, "50")->source_path = g_strdup("/smart/a?b");
    add_item(s, 6, "60")->source_path = g_strdup("/mix/123");
    add_item(s, 7, "70")->source_path = g_strdup("/mix/123?extra");
    save_ok(s);
    g_autoptr(GeezerSession) copy = load_ok("12");
    g_assert_true(copy->flow);
    g_assert_cmpstr(copy->flow_path, ==, "/flow/genre_3");
    g_assert_cmpstr(((GeezerSessionItem *)copy->items->pdata[1])->source_path, ==, "/flow/mood-A");
    g_assert_null(((GeezerSessionItem *)copy->items->pdata[2])->source_path);
    g_assert_cmpstr(((GeezerSessionItem *)copy->items->pdata[3])->source_path, ==, "/smart/daily-2");
    g_assert_null(((GeezerSessionItem *)copy->items->pdata[4])->source_path);
    g_assert_cmpstr(((GeezerSessionItem *)copy->items->pdata[5])->source_path, ==, "/mix/123");
    g_assert_null(((GeezerSessionItem *)copy->items->pdata[6])->source_path);

    s->flow = FALSE;
    reject_save(s);
    s->flow = TRUE;
    g_clear_pointer(&s->flow_path, g_free);
    save_ok(s);
    g_autofree gchar *saved = NULL;
    g_assert_true(g_file_get_contents(f->path, &saved, NULL, NULL));
    g_assert_null(strstr(saved, "\"flow_path\""));
    g_autoptr(GeezerSession) ordinary = load_ok("12");
    g_assert_true(ordinary->flow);
    g_assert_null(ordinary->flow_path);

    g_autofree gchar *id = g_strnfill(129, 'a');
    s->flow_path = g_strconcat("/flow/", id, NULL);
    reject_save(s);
    g_autoptr(GString) json = g_string_new(saved);
    g_autofree gchar *member = g_strdup_printf("\"flow\":true,\"flow_path\":\"%s\"", s->flow_path);
    g_assert_cmpuint(g_string_replace(json, "\"flow\":true", member, 1), ==, 1);
    g_assert_true(g_file_set_contents(f->path, json->str, json->len, NULL));
    reject_load("12");

    s->flow_path[strlen(s->flow_path) - 1] = '\0';
    save_ok(s);
    g_autoptr(GeezerSession) longest = load_ok("12");
    g_assert_cmpstr(longest->flow_path, ==, s->flow_path);
}

static void resumable(Fixture *f, gconstpointer unused)
{
    (void)f; (void)unused;
    g_autoptr(GeezerSession) s = geezer_session_new();
    s->account_id = g_strdup("12");
    add_item(s, 17, "10");
    s->cursor = 0;
    /* Same queue, selection and zero offset. Only the transport state differs. */
    for (guint active = 0; active <= 1; ++active) {
        s->resumable = active;
        save_ok(s);
        g_autoptr(GeezerSession) copy = load_ok(s->account_id);
        g_assert_cmpint(copy->resumable, ==, s->resumable);
        g_assert_cmpint(copy->position_us, ==, 0);
        g_assert_cmpuint(copy->cursor, ==, 0);
        g_assert_cmpuint(((GeezerSessionItem *)copy->items->pdata[0])->serial, ==, 17);
    }
    s->resumable = FALSE;
    s->position_us = 1;
    reject_save(s);
    s->position_us = 0;
    s->cursor = G_MAXUINT;
    s->resumable = TRUE;
    reject_save(s);
}

static void metadata(Fixture *f, gconstpointer unused)
{
    (void)unused;
    g_autoptr(GeezerSession) s = geezer_session_new();
    s->account_id = g_strdup("12");
    GeezerSessionItem *item = add_item(s, 1, "10");
    item->title = g_strdup("https://example.invalid/song");
    item->artist = g_strdup("AC:DC");
    item->album = g_strdup("0123456789abcdef0123456789abcdef");
    item->source_title = g_strdup("Bearer of gifts\n[side B], \"encore\"");
    item->source_path = g_strdup("https://example.invalid/CANARY");
    item->album_path = g_strdup("/album/1?unexpected=CANARY");
    item->artist_path = g_strdup("/artist/123");
    item->cover_id = g_strdup("https://example.invalid/CANARY.jpg");
    save_ok(s);
    g_autoptr(GeezerSession) loaded = load_ok(s->account_id);
    GeezerSessionItem *copy = loaded->items->pdata[0];
    g_assert_cmpstr(copy->title, ==, item->title); g_assert_cmpstr(copy->artist, ==, item->artist);
    g_assert_cmpstr(copy->album, ==, item->album); g_assert_cmpstr(copy->source_title, ==, item->source_title);
    g_assert_cmpstr(copy->id, ==, item->id); g_assert_cmpstr(copy->artist_path, ==, item->artist_path);
    g_assert_null(copy->source_path); g_assert_null(copy->album_path); g_assert_null(copy->cover_id);
    g_autofree gchar *data = NULL;
    g_assert_true(g_file_get_contents(f->path, &data, NULL, NULL));
    g_assert_null(strstr(data, "CANARY"));
    g_assert_null(strstr(data, "\"cover_id\""));

    /* Missing optional metadata must not hide a playable occurrence. */
    g_free(item->source_path); item->source_path = g_strdup("/search/track?q=https%3A%2F%2Fexample.invalid");
    g_free(item->artist); item->artist = g_strdup("\xff");
    g_free(item->title); item->title = g_strnfill(GEEZER_SESSION_MAX_TEXT + 1, 'x');
    save_ok(s);
    g_autoptr(GeezerSession) sparse = load_ok(s->account_id);
    copy = sparse->items->pdata[0];
    g_assert_null(copy->artist); g_assert_null(copy->title);
    g_assert_cmpstr(copy->source_path, ==, item->source_path);
    g_assert_cmpstr(copy->id, ==, item->id);
}

static void source_trailing_slash(Fixture *f, gconstpointer unused)
{
    (void)unused;
    g_autoptr(GeezerSession) s = geezer_session_new();
    s->account_id = g_strdup("12");
    const gchar *paths[] = {"/album/123/", "/album/123//", "/search/track?q=AC/"};
    for (guint i = 0; i < G_N_ELEMENTS(paths); ++i)
        add_item(s, i + 1, "42")->source_path = g_strdup(paths[i]);
    g_assert_true(geezer_session_valid(s));
    save_ok(s);
    g_assert_cmpstr(((GeezerSessionItem *)s->items->pdata[0])->source_path, ==, paths[0]);

    /* Assert canonical output, then put the pasted spelling directly on disk
     * to exercise the reader independently of the writer. */
    g_autofree gchar *contents = NULL;
    g_assert_true(g_file_get_contents(f->path, &contents, NULL, NULL));
    g_autoptr(GString) json = g_string_new(contents);
    g_assert_cmpuint(g_string_replace(json, "\"/album/123\"", "\"/album/123/\"", 1), ==, 1);
    g_assert_true(g_file_set_contents(f->path, json->str, json->len, NULL));
    g_autoptr(GeezerSession) restored = load_ok(s->account_id);
    g_assert_cmpuint(restored->items->len, ==, G_N_ELEMENTS(paths));
    const GeezerSessionItem *album = restored->items->pdata[0];
    g_assert_cmpstr(album->source_path, ==, "/album/123");
    g_assert_cmpstr(album->id, ==, "42"); g_assert_cmpuint(album->serial, ==, 1);
    g_assert_null(((GeezerSessionItem *)restored->items->pdata[1])->source_path);
    g_assert_cmpstr(((GeezerSessionItem *)restored->items->pdata[2])->source_path, ==, paths[2]);
}

static void atomic_empty(Fixture *f, gconstpointer unused)
{
    (void)unused;
    g_autoptr(GeezerSession) s = geezer_session_new();
    s->account_id = g_strdup("12");
    add_item(s, 1, "10");
    save_ok(s);
    g_autofree gchar *original = NULL;
    gsize size;
    g_assert_true(g_file_get_contents(f->path, &original, &size, NULL));
    int fd = open(f->path, O_RDONLY);
    g_assert_cmpint(fd, >=, 0);
    g_ptr_array_set_size(s->items, 0); s->shuffle = TRUE;
    save_ok(s);
    /* An already-open reader still sees the entire OLD document. */
    g_autofree gchar *old = g_malloc(size + 1);
    g_assert_cmpint(read(fd, old, size + 1), ==, (ssize_t)size);
    g_assert_cmpmem(old, size, original, size);
    close(fd);
    g_autoptr(GeezerSession) empty = load_ok(s->account_id);
    g_assert_cmpuint(empty->items->len, ==, 0); g_assert_true(empty->shuffle);
    g_autoptr(GDir) dir = g_dir_open(f->dir, 0, NULL);
    g_assert_cmpstr(g_dir_read_name(dir), ==, "12.json"); g_assert_null(g_dir_read_name(dir));
}

static void atomic_window(Fixture *f, gconstpointer unused)
{
    (void)unused;
    GeezerSessionLayout layout = {250, 320, FALSE, 0.75, FALSE};
    save_window(&layout);
    g_assert_false(g_file_test(f->path, G_FILE_TEST_EXISTS));
    int fd = open(f->window, O_RDONLY);
    g_assert_cmpint(fd, >=, 0);
    layout.queue_open = TRUE;
    layout.volume = 0;
    layout.background_notice_sent = TRUE;
    /* A restrictive umask must not make the replacement unreadable. */
    mode_t mask = umask(0777);
    save_window(&layout);
    umask(mask);
    struct stat old, current;
    g_assert_cmpint(fstat(fd, &old), ==, 0);
    g_assert_cmpint(stat(f->window, &current), ==, 0);
    g_assert_cmpuint(current.st_mode & 0777, ==, 0600);
    g_assert_cmpuint(current.st_ino, !=, old.st_ino);
    g_assert_cmpint(close(fd), ==, 0);
    assert_window(layout);
    g_autoptr(GDir) dir = g_dir_open(f->dir, 0, NULL);
    g_assert_cmpstr(g_dir_read_name(dir), ==, "window"); g_assert_null(g_dir_read_name(dir));
}

static void invalid_save(Fixture *f, gconstpointer unused)
{
    (void)unused;
    g_autoptr(GeezerSession) s = geezer_session_new();
    s->account_id = g_strdup("12");
    save_ok(s);
    g_autofree gchar *before = NULL, *after = NULL;
    g_assert_true(g_file_get_contents(f->path, &before, NULL, NULL));
    g_clear_pointer(&s->account_id, g_free);
    reject_save(s); /* An empty queue still needs an owner. */
    s->flow = TRUE; reject_save(s); s->flow = FALSE;
    GeezerSessionItem *a = add_item(s, 7, "12");
    reject_save(s); /* Missing account for remote item. */
    s->account_id = g_strdup("arl=CANARY"); reject_save(s);
    g_free(s->account_id); s->account_id = g_strdup("12");
    g_clear_pointer(&a->id, g_free); reject_save(s);
    const gchar *bad_ids[] = {"0", "", "-12", "31?token=CANARY", "file:///local", "https://example.invalid/CANARY"};
    for (guint i = 0; i < G_N_ELEMENTS(bad_ids); ++i) {
        a->id = g_strdup(bad_ids[i]); reject_save(s); g_clear_pointer(&a->id, g_free);
    }
    a->id = g_strdup("31");
    a->serial = 0; reject_save(s); a->serial = 7;
    GeezerSessionItem *b = add_item(s, 7, "31"); reject_save(s); b->serial = 8;

    s->flow = TRUE;
    const gchar *bad_paths[] = {"", "/flow/", "/album/12", "/smart/daily-2", "/flow/mood/1", "/flow/é", "/flow/a\"CANARY"};
    for (guint i = 0; i < G_N_ELEMENTS(bad_paths); ++i) {
        s->flow_path = g_strdup(bad_paths[i]);
        reject_save(s);
        g_clear_pointer(&s->flow_path, g_free);
    }
    s->flow = FALSE;
    s->repeat = 3; reject_save(s); s->repeat = 0;
    s->cursor = 2; reject_save(s); s->cursor = 0;
    s->position_us = -1; reject_save(s); s->position_us = 0;


    g_assert_true(g_file_get_contents(f->path, &after, NULL, NULL));
    g_assert_cmpstr(after, ==, before);
}

/* An independent v1 document: extra nested data may be read, never copied to
 * a subsequent save. Corrupt a single field at a time in this valid control. */
static const gchar fixture_json[] =
    "{\"version\":1,\"items\":[{\"serial\":\"42\",\"id\":\"10\",\"duration_us\":\"50\","
    "\"source_position\":0,\"source_occurrence\":0,\"title\":\"title\",\"source_path\":\"/artist/12/top\","
    "\"future_item\":{\"x\":[true,null]},\"media_uri\":\"https://example.invalid/CANARY\","
    "\"album_path\":\"//unrecognized/CANARY\"},{\"serial\":\"43\",\"id\":\"10\",\"duration_us\":\"50\","
    "\"source_position\":8,\"source_occurrence\":1,\"source_path\":\"https://example.invalid/CANARY\"}],"
    "\"account_id\":\"12\",\"cursor\":0,\"position_us\":\"17\",\"resumable\":true,\"shuffle\":false,\"flow\":false,\"repeat\":0,\"future\":{\"x\":1}}";

static void optional_layout(Fixture *f, gconstpointer unused)
{
    (void)unused;
    static const struct { const gchar *json; GeezerSessionLayout expected; } cases[] = {
        {"{\"version\":1,\"volume\":1}", {0, 0, FALSE, 1, FALSE}},
        {"{\"version\":1,\"volume\":1,\"background_notice_sent\":1}", {0, 0, FALSE, 1, FALSE}},
        {"{\"version\":1,\"volume\":1,\"background_notice_sent\":true}", {0, 0, FALSE, 1, TRUE}},
        {"{\"version\":1,\"volume\":0,\"queue_open\":true}", {0, 0, TRUE, 0, FALSE}},
        {"{\"version\":1,\"volume\":0.5,\"navigation_width\":-1,\"queue_width\":310.5,\"queue_open\":1}", {0, 310.5, FALSE, 0.5, FALSE}},
        {"{\"version\":1,\"volume\":1,\"navigation_width\":230.25,\"queue_width\":1e100}", {230.25, 0, FALSE, 1, FALSE}},
        {"{\"version\":1,\"volume\":1,\"navigation_width\":1e999,\"queue_width\":\"320\",\"queue_open\":true}", {0, 0, TRUE, 1, FALSE}}
    };
    g_assert_cmpint(g_mkdir_with_parents(f->dir, 0700), ==, 0);
    g_assert_true(g_file_set_contents(f->path, fixture_json, -1, NULL));
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        g_assert_true(g_file_set_contents(f->window, cases[i].json, -1, NULL));
        assert_window(cases[i].expected);
        g_autoptr(GeezerSession) s = load_ok("12");
        g_assert_cmpuint(s->items->len, ==, 2);
        g_assert_cmpuint(s->cursor, ==, 0);
        g_assert_cmpuint(((GeezerSessionItem *)s->items->pdata[s->cursor])->serial, ==, 42);
        g_assert_cmpint(s->position_us, ==, 17);
    }
}

static void invalid_window(Fixture *f, gconstpointer unused)
{
    (void)unused;
    GeezerSessionLayout layout = {230, 320.25, TRUE, 0.625, FALSE};
    save_window(&layout);
    reject_window_save(NULL);
    const gdouble volumes[] = {NAN, INFINITY, -0.1, 1.01};
    for (guint i = 0; i < G_N_ELEMENTS(volumes); ++i) {
        GeezerSessionLayout bad = layout;
        bad.volume = volumes[i];
        reject_window_save(&bad);
        assert_window(layout);
    }
    layout.navigation_width = NAN;
    layout.queue_width = G_MAXDOUBLE;
    save_window(&layout);
    assert_window((GeezerSessionLayout){0, 0, TRUE, 0.625, FALSE});
    const gchar *bad[] = {
        "", "false", "{", "{\"volume\":1}", "{\"version\":2,\"volume\":1}", "{\"version\":1}",
        "{\"version\":1,\"volume\":\"CANARY\"}", "{\"version\":1,\"volume\":1e99}",
        "{\"version\":1,\"volume\":-1}", "{\"version\":1,\"volume\":1,\"volume\":0}",
        "{\"version\":1,\"volume\":1} trailing", "{\"version\":1,\"volume\":1,\"x\":\"\\u0000CANARY\"}"
    };
    for (guint i = 0; i < G_N_ELEMENTS(bad); ++i) {
        g_assert_true(g_file_set_contents(f->window, bad[i], -1, NULL));
        reject_window_load();
    }
    g_autoptr(GString) oversized = g_string_new("{\"version\":1,\"volume\":1}");
    while (oversized->len <= 4096) g_string_append_c(oversized, ' ');
    g_assert_true(g_file_set_contents(f->window, oversized->str, oversized->len, NULL));
    reject_window_load();
}

static void invalid_load(Fixture *f, gconstpointer unused)
{
    (void)unused;
    g_assert_cmpint(g_mkdir_with_parents(f->dir, 0700), ==, 0);
    g_assert_true(g_file_set_contents(f->path, fixture_json, -1, NULL));
    g_autoptr(GeezerSession) ok = load_ok("12");
    save_ok(ok);
    g_autofree gchar *saved = NULL;
    g_assert_true(g_file_get_contents(f->path, &saved, NULL, NULL));
    g_assert_null(strstr(saved, "future"));
    g_assert_null(strstr(saved, "CANARY"));
    g_assert_cmpuint(ok->items->len, ==, 2);
    const GeezerSessionItem *first = ok->items->pdata[0], *second = ok->items->pdata[1];
    g_assert_null(first->album_path);
    g_assert_null(first->cover_id); /* A track need not have artwork. */
    g_assert_cmpstr(first->source_path, ==, "/artist/12/top");
    g_assert_null(second->source_path);
    g_assert_cmpstr(second->id, ==, "10"); g_assert_cmpuint(second->serial, ==, 43);
    g_assert_cmpuint(second->source_position, ==, 8); g_assert_cmpuint(second->source_occurrence, ==, 1);
    /* Null or unusable artwork text is omitted just like other optional metadata. */
    const gchar *bad_covers[] = {"null",
        "\"0123456789abcdef0123456789abcde\"", "\"0123456789abcdef0123456789abcdef0\"",
        "\"0123456789abcdef0123456789abcdeg\""};
    for (guint i = 0; i < G_N_ELEMENTS(bad_covers); ++i) {
        g_autoptr(GString) json = g_string_new(fixture_json);
        g_autofree gchar *member = g_strdup_printf("\"cover_id\":%s", bad_covers[i]);
        g_assert_cmpuint(g_string_replace(json, "\"title\":\"title\"", member, 1), ==, 1);
        g_assert_true(g_file_set_contents(f->path, json->str, json->len, NULL));
        g_autoptr(GeezerSession) restored = load_ok("12");
        g_assert_cmpuint(restored->items->len, ==, 2);
        g_assert_cmpuint(restored->cursor, ==, 0);
        g_assert_cmpint(restored->position_us, ==, 17);
        const GeezerSessionItem *current = restored->items->pdata[restored->cursor];
        g_assert_cmpuint(current->serial, ==, 42); g_assert_null(current->cover_id);
    }
    const gchar *bad[][2] = {
        {"\"version\":1", "\"version\":2"}, {"\"version\":1", "\"version\":01"},
        {"\"cursor\":0", "\"cursor\":2"}, {"\"shuffle\":false", "\"shuffle\":0"},
        {"\"flow\":false", "\"flow\":false,\"flow_path\":\"/flow/genre_3\""},
        {"\"flow\":false", "\"flow\":true,\"flow_path\":null"},
        {"\"flow\":false", "\"flow\":true,\"flow_path\":42"},
        {"\"flow\":false", "\"flow\":true,\"flow_path\":\"/flow/a?token=CANARY\""},
        {"\"flow\":false", "\"flow\":true,\"flow_path\":\"/flow/a\\u0000CANARY\""},
        {"\"flow\":false", "\"flow\":true,\"flow_path\":\"/flow/a\",\"flow_\\u0070ath\":\"/flow/b\""},
        {"\"position_us\":\"17\",\"resumable\":true", "\"position_us\":\"0\""},
        {"\"resumable\":true", "\"resumable\":1"},
        {"\"resumable\":true", "\"resumable\":false"},
        {"\"cursor\":0,\"position_us\":\"17\"", "\"cursor\":null,\"position_us\":\"0\""},
        {"\"cursor\":0,\"position_us\":\"17\",\"resumable\":true", "\"cursor\":4294967295,\"position_us\":\"0\",\"resumable\":false"},
        /* Bad identity on a non-current occurrence is fatal, even with unusable provenance. */
        {"\"serial\":\"43\",\"id\":\"10\"", "\"serial\":\"43\""},
        {"\"serial\":\"43\",\"id\":\"10\"", "\"serial\":\"43\",\"id\":false"},
        {"\"repeat\":0", "\"repeat\":1.2"},
        {"\"position_us\":\"17\"", "\"position_us\":\"9223372036854775808\""},
        {"\"serial\":\"42\"", "\"serial\":\"18446744073709551616\""},
        {"\"id\":\"10\"", "\"id\":\"10\",\"id\":\"invalid\""},
        {"\"account_id\":\"12\",", ""}, {"\"account_id\":\"12\"", "\"account_id\":null"},
        {"\"account_id\":\"12\"", "\"account_id\":12"}, {"\"account_id\":\"12\"", "\"account_id\":\"012\""},
        {"\"account_id\":\"12\"", "\"account_id\":\"12\",\"account_id\":\"13\""},
        {"\"account_id\":\"12\"", "\"account_id\":\"12\\u0000CANARY\""}, {"\"10\"", "\"arl=CANARY\""},
        {"\"10\"", "\"10\\u0000CANARY\""}, {"\"10\"", "\"10\\uXXXXCANARY\""},
        {"\"10\"", "10"}, {"\"repeat\":0", "\"repeat\":1."},
        {"\"id\":\"10\"", "\"id\":\"0\""},
        {"\"serial\":\"43\"", "\"serial\":\"42\""},
        {"\"source_occurrence\":1", "\"source_occurrence\":1,\"cover_id\":{\"url\":\"CANARY\"}"},
        {"\"title\":\"title\"", "\"cover_id\":123"},

        {"\"title\":\"title\"", "\"title\":{}"},
        {"\"x\":1", "\"x\":[[[[[[[[[[[[[[[[[[1]]]]]]]]]]]]]]]]]]"}
    };
    for (guint i = 0; i < G_N_ELEMENTS(bad); ++i) {
        g_autoptr(GString) json = g_string_new(fixture_json);
        g_assert_cmpuint(g_string_replace(json, bad[i][0], bad[i][1], 1), ==, 1);
        g_assert_true(g_file_set_contents(f->path, json->str, json->len, NULL));
        g_test_message("malformed case %u", i);
        reject_load("12");
    }
    g_autoptr(GString) json = g_string_new(fixture_json);
    g_string_append(json, " trailing");
    g_assert_true(g_file_set_contents(f->path, json->str, json->len, NULL)); reject_load("12");
    json->str[sizeof fixture_json - 1] = 0;
    g_assert_true(g_file_set_contents(f->path, json->str, json->len, NULL)); reject_load("12");
    g_assert_true(g_file_set_contents(f->path, fixture_json, sizeof fixture_json / 2, NULL)); reject_load("12");
    g_assert_cmpint(truncate(f->path, GEEZER_SESSION_MAX_BYTES + 1), ==, 0); reject_load("12");
    g_assert_cmpint(truncate(f->path, 0), ==, 0); reject_load("12");
}

static void queue_limit(Fixture *f, gconstpointer unused)
{
    (void)unused;
    g_autoptr(GeezerSession) s = geezer_session_new();
    s->account_id = g_strdup("12");
    s->flow = TRUE;
    s->flow_path = g_strdup("/flow/genre_3");

    for (guint i = 1; i <= GEEZER_SESSION_MAX_ITEMS; ++i) {
        GeezerSessionItem *item = add_item(s, i, "10");
        item->title = g_strdup("[},\"\\"); item->artist = g_strdup("A"); item->album = g_strdup("B");
        item->source_path = g_strdup("/loved"); item->source_title = g_strdup("Favourites");
        item->artist_path = g_strdup("/artist/1"); item->album_path = g_strdup("/album/2");
        item->cover_id = g_strdup(cover_id);
    }
    save_ok(s);
    add_item(s, GEEZER_SESSION_MAX_ITEMS + 1, "10");
    reject_save(s);
    g_clear_pointer(&s, geezer_session_free);
    g_autoptr(GeezerSession) full = load_ok("12");
    g_assert_cmpuint(full->items->len, ==, GEEZER_SESSION_MAX_ITEMS);
    g_assert_cmpstr(full->flow_path, ==, "/flow/genre_3");
    GeezerSessionItem *last = full->items->pdata[full->items->len - 1];
    g_assert_cmpuint(last->serial, ==, GEEZER_SESSION_MAX_ITEMS);
    g_assert_cmpstr(last->title, ==, "[},\"\\");
    g_assert_cmpstr(last->album_path, ==, "/album/2");
    g_assert_cmpstr(last->cover_id, ==, cover_id);
    g_clear_pointer(&full, geezer_session_free);

    /* Exactly the maximum node count above. One extra scalar in an ignored
     * extension now exceeds it, even though the file still fits in 32 MiB. */
    int fd = open(f->path, O_WRONLY);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(lseek(fd, -1, SEEK_END), >, 0);
    const gchar extra[] = ",\"future\":0}";
    g_assert_cmpint(write(fd, extra, sizeof extra - 1), ==, sizeof extra - 1);
    g_assert_cmpint(lseek(fd, 0, SEEK_CUR), <=, GEEZER_SESSION_MAX_BYTES);
    g_assert_cmpint(close(fd), ==, 0);
    reject_load("12");

    /* Independently exceed the item count without exhausting bytes or nodes. */
    g_autoptr(GString) sparse = g_string_new("{\"version\":1,\"account_id\":\"12\",\"cursor\":null,"
        "\"position_us\":\"0\",\"resumable\":false,\"repeat\":0,\"shuffle\":false,\"flow\":false,\"items\":[");
    for (guint i = 0; i <= GEEZER_SESSION_MAX_ITEMS; ++i)
        g_string_append_printf(sparse, "%s{\"id\":\"10\",\"serial\":\"%u\",\"duration_us\":\"0\","
            "\"source_position\":0,\"source_occurrence\":0}", i ? "," : "", i + 1);
    g_string_append(sparse, "]}");
    g_assert_true(g_file_set_contents(f->path, sparse->str, sparse->len, NULL));
    reject_load("12");
}

static void byte_limit(Fixture *f, gconstpointer unused)
{
    (void)unused;
    g_autoptr(GeezerSession) s = geezer_session_new();
    s->account_id = g_strdup("12");
    for (guint i = 1; i <= 1500; ++i) add_item(s, i, "10")->title = g_strdup("");
    save_ok(s);
    struct stat st;
    g_assert_cmpint(stat(f->path, &st), ==, 0);
    gsize left = GEEZER_SESSION_MAX_BYTES - st.st_size;
    for (guint i = 0; left && i < s->items->len; ++i) {
        /* A control character takes six JSON bytes, a space one. Fill exactly
         * to the file cap without exceeding any individual field limit. */
        guint escapes = MIN(left / 6, GEEZER_SESSION_MAX_TEXT);
        guint spaces = MIN(left - 6 * escapes, GEEZER_SESSION_MAX_TEXT - escapes);
        GeezerSessionItem *item = s->items->pdata[i];
        g_free(item->title);
        item->title = g_strnfill(escapes + spaces, ' ');
        memset(item->title, 1, escapes);
        left -= 6 * escapes + spaces;
    }
    g_assert_cmpuint(left, ==, 0);
    save_ok(s);
    g_assert_cmpint(stat(f->path, &st), ==, 0);
    g_assert_cmpint(st.st_size, ==, GEEZER_SESSION_MAX_BYTES);
    GeezerSessionItem *last = s->items->pdata[s->items->len - 1];
    g_assert_cmpstr(last->title, ==, "");
    g_free(last->title); last->title = g_strdup("x");
    reject_save(s);
    g_autoptr(GeezerSession) full = load_ok(s->account_id);
    g_assert_cmpuint(full->items->len, ==, s->items->len);
    g_assert_cmpstr(((GeezerSessionItem *)full->items->pdata[0])->title, ==,
                    ((GeezerSessionItem *)s->items->pdata[0])->title);
    g_assert_cmpstr(((GeezerSessionItem *)full->items->pdata[full->items->len - 1])->title, ==, "");
}

static void numeric_locale(Fixture *f, gconstpointer unused)
{
    (void)f; (void)unused;
    locale_t comma = newlocale(LC_NUMERIC_MASK, "el_GR.UTF-8", (locale_t)0);
    if (!comma) { g_test_skip("Decimal-comma locale not installed"); return; }
    locale_t previous = uselocale(comma);
    g_assert_nonnull(previous);
    g_assert_cmpstr(localeconv()->decimal_point, ==, ",");
    g_autoptr(GeezerSession) s = geezer_session_new();
    s->account_id = g_strdup("12");
    add_item(s, 7, "10");
    save_ok(s);
    g_autoptr(GeezerSession) loaded = load_ok(s->account_id);
    g_assert_cmpuint(loaded->items->len, ==, 1);
    GeezerSessionLayout layout = {240.125, 340.75, TRUE, 0.123456789012345, FALSE};
    save_window(&layout);
    assert_window(layout);
    g_assert_true(uselocale(previous) == comma);
    freelocale(comma);
}

static void reject_unsafe(const GeezerSession *s)
{
    reject_load(s->account_id);
    reject_save(s);
    reject_remove(s->account_id);
    reject_window_load();
    reject_window_save(&(GeezerSessionLayout){ .volume = 1 });
}

static void special_files(Fixture *f, gconstpointer unused)
{
    (void)unused;
    g_assert_cmpint(g_mkdir_with_parents(f->dir, 0700), ==, 0);
    g_autofree gchar *target = g_build_filename(f->home, "untouched", NULL);
    g_autofree gchar *window_target = g_build_filename(f->home, "untouched-window", NULL);
    const gchar window_json[] = "{\"version\":1,\"volume\":0.25}";
    g_assert_true(g_file_set_contents(target, fixture_json, -1, NULL));
    g_assert_true(g_file_set_contents(window_target, window_json, -1, NULL));
    g_autoptr(GeezerSession) s = geezer_session_new();
    s->account_id = g_strdup("12");
    g_assert_cmpint(symlink(target, f->path), ==, 0);
    g_assert_cmpint(symlink(window_target, f->window), ==, 0);
    reject_unsafe(s);
    g_assert_cmpint(unlink(f->path), ==, 0);
    g_assert_cmpint(unlink(f->window), ==, 0);
    g_assert_cmpint(link(target, f->path), ==, 0);
    g_assert_cmpint(link(window_target, f->window), ==, 0);
    reject_unsafe(s);
    g_assert_cmpint(unlink(f->path), ==, 0);
    g_assert_cmpint(unlink(f->window), ==, 0);
    g_assert_cmpint(mkfifo(f->path, 0600), ==, 0);
    g_assert_cmpint(mkfifo(f->window, 0600), ==, 0);
    reject_unsafe(s);
    g_assert_cmpint(unlink(f->path), ==, 0);
    g_assert_cmpint(unlink(f->window), ==, 0);
    g_assert_cmpint(chmod(f->dir, 0777), ==, 0);
    reject_unsafe(s);
    g_assert_cmpint(rmdir(f->dir), ==, 0);
    g_assert_cmpint(symlink(f->home, f->dir), ==, 0);
    reject_unsafe(s);
    g_autofree gchar *data = NULL;
    g_assert_true(g_file_get_contents(target, &data, NULL, NULL)); g_assert_cmpstr(data, ==, fixture_json);
    g_clear_pointer(&data, g_free);
    g_assert_true(g_file_get_contents(window_target, &data, NULL, NULL)); g_assert_cmpstr(data, ==, window_json);
    g_autofree gchar *redirected = g_build_filename(f->home, "12.json", NULL);
    g_autofree gchar *window = g_build_filename(f->home, "window", NULL);
    g_assert_false(g_file_test(redirected, G_FILE_TEST_EXISTS));
    g_assert_false(g_file_test(window, G_FILE_TEST_EXISTS));
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add("/session/locations", Fixture, NULL, setup, locations, teardown);
    g_test_add("/session/account-ids", Fixture, NULL, setup, account_ids, teardown);
    g_test_add("/session/isolation", Fixture, NULL, setup, isolation, teardown);
    g_test_add("/session/removal-rollback", Fixture, NULL, setup, removal_rollback, teardown);
    g_test_add("/session/roundtrip", Fixture, NULL, setup, roundtrip, teardown);
    g_test_add("/session/flow-path", Fixture, NULL, setup, flow_path, teardown);
    g_test_add("/session/resumable", Fixture, NULL, setup, resumable, teardown);
    g_test_add("/session/metadata", Fixture, NULL, setup, metadata, teardown);
    g_test_add("/session/source-trailing-slash", Fixture, NULL, setup, source_trailing_slash, teardown);
    g_test_add("/session/atomic-empty", Fixture, NULL, setup, atomic_empty, teardown);
    g_test_add("/session/atomic-window", Fixture, NULL, setup, atomic_window, teardown);
    g_test_add("/session/invalid-save", Fixture, NULL, setup, invalid_save, teardown);
    g_test_add("/session/invalid-load", Fixture, NULL, setup, invalid_load, teardown);
    g_test_add("/session/optional-layout", Fixture, NULL, setup, optional_layout, teardown);
    g_test_add("/session/invalid-window", Fixture, NULL, setup, invalid_window, teardown);

    g_test_add("/session/queue-limit", Fixture, NULL, setup, queue_limit, teardown);
    g_test_add("/session/byte-limit", Fixture, NULL, setup, byte_limit, teardown);
    g_test_add("/session/numeric-locale", Fixture, NULL, setup, numeric_locale, teardown);
    g_test_add("/session/special-files", Fixture, NULL, setup, special_files, teardown);
    return g_test_run();
}
