#define _POSIX_C_SOURCE 200809L
#include "config.h"
#include "test_helpers.h"

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <math.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const gchar token[] =
    "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
static const gchar other_token[] = "abcdef0123456789abcdef0123456789";
static const GeezerProfile listener = { .id="42", .name="Renée [a];=\\b", .art_uri="https://example.invalid/avatar.jpg" };
static const GeezerProfile other = { .id="12345678901234567890123456789012", .name="Other" };
static gchar *test_home;


static void reset_home(void)
{
    if (test_home) { remove_tree(test_home); g_free(test_home); }
    GError *error = NULL;
    test_home = g_dir_make_tmp("geezer-config-XXXXXX", &error);
    g_assert_no_error(error);
    g_assert_nonnull(test_home);
    g_setenv("HOME", test_home, TRUE);
    g_unsetenv("XDG_CONFIG_HOME");
    g_unsetenv("GEEZER_ARL");
}

static gchar *write_file(const gchar *filename, const gchar *contents)
{
    GError *error = NULL;
    gchar *path = g_build_filename(test_home, ".config", "geezer", filename, NULL);
    gchar *directory = g_path_get_dirname(path);
    g_assert_cmpint(g_mkdir_with_parents(directory, 0700), ==, 0);
    g_assert_true(g_file_set_contents(path, contents, -1, &error));
    g_assert_no_error(error);
    g_free(directory);
    return path;
}

static gchar *write_config(const gchar *contents)
{
    return write_file("global", contents);
}

static gchar *read_file(const gchar *path)
{
    gchar *data = NULL;
    g_assert_true(g_file_get_contents(path, &data, NULL, NULL));
    return data;
}

static void assert_private(const gchar *path)
{
    struct stat info;
    g_assert_cmpint(lstat(path, &info), ==, 0);
    g_assert_true(S_ISREG(info.st_mode));
    g_assert_cmpuint(info.st_mode & 0777, ==, 0600);
}

static const GeezerProfile *find_profile(GPtrArray *profiles, const gchar *id)
{
    for (guint i = 0; i < profiles->len; ++i) {
        const GeezerProfile *p = g_ptr_array_index(profiles, i);
        if (g_str_equal(p->id, id)) return p;
    }
    g_assert_not_reached();
}

static void test_defaults(void)
{
    reset_home();
    GError *error = NULL;
    GeezerConfig config;
    geezer_config_init(&config);

    g_setenv("GEEZER_ARL", token, TRUE);
    g_assert_cmpstr(config.active_id, ==, "");
    g_strlcpy(config.active_id, listener.id, sizeof config.active_id);
    g_assert_cmpint(config.color_style, ==, GEEZER_COLOR_SYSTEM);
    config.color_style = GEEZER_COLOR_DARK;
    g_assert_cmpuint(config.accent_color, ==, 0);
    config.accent_color = 1;
    g_assert_false(config.quit_on_close);
    config.quit_on_close = TRUE;
    g_assert_false(config.disable_listening_history);
    config.disable_listening_history = TRUE;
    g_assert_false(config.show_lyrics);
    config.show_lyrics = TRUE;
    g_assert_false(config.queue_continuation);
    config.queue_continuation = TRUE;
    g_assert_false(config.normalise_volume);
    config.normalise_volume = TRUE;
    g_assert_true(geezer_config_load(&config, &error));
    g_assert_no_error(error);
    g_assert_false(config.normalise_volume);
    g_assert_cmpstr(config.arl, ==, "");
    g_assert_cmpstr(config.quality, ==, "MP3_128");
    g_assert_cmpint(config.color_style, ==, GEEZER_COLOR_SYSTEM);
    g_assert_cmpuint(config.accent_color, ==, 0);
    g_assert_false(config.quit_on_close);
    g_assert_false(config.disable_listening_history);
    g_assert_false(config.show_lyrics);
    g_assert_false(config.queue_continuation);
    g_assert_cmpstr(config.active_id, ==, "");
    g_autofree gchar *expected = g_build_filename(test_home, ".config", "geezer", "global", NULL);
    g_autofree gchar *actual = geezer_config_path(&error);
    g_autofree gchar *profile = geezer_profile_path(listener.id, &error);
    g_autofree gchar *wanted = g_build_filename(test_home, ".config", "geezer", listener.id, NULL);
    g_autoptr(GPtrArray) profiles = geezer_profiles_load(&error);
    g_assert_no_error(error);
    g_assert_cmpuint(profiles->len, ==, 0);
    g_assert_cmpstr(actual, ==, expected);
    g_assert_cmpstr(profile, ==, wanted);
    g_assert_false(geezer_profile_load(listener.id, &config, &error));
    g_assert_error(error, G_FILE_ERROR, G_FILE_ERROR_NOENT);
    g_clear_error(&error);
    g_assert_true(geezer_profile_remove(listener.id, &error));
    g_assert_no_error(error);
    g_assert_false(g_file_test(actual, G_FILE_TEST_EXISTS));
    geezer_config_clear(&config);
}

static void test_config_home(void)
{
    reset_home();
    const gchar *data = "[account]\nactive-id=42\n";
    g_autofree gchar *fallback = write_config(data);
    g_autofree gchar *original = write_file(listener.id, "[account]\nname=Original\n");
    g_setenv("XDG_CONFIG_HOME", "", TRUE);
    g_autofree gchar *empty = geezer_config_path(NULL);
    g_assert_cmpstr(empty, ==, fallback);
    g_setenv("XDG_CONFIG_HOME", "relative", TRUE);
    g_autofree gchar *relative = geezer_config_path(NULL);
    g_assert_cmpstr(relative, ==, fallback);

    g_autofree gchar *base = g_build_filename(test_home, "other config", NULL);
    g_setenv("XDG_CONFIG_HOME", base, TRUE);
    g_autofree gchar *global = g_build_filename(base, "geezer", "global", NULL);
    g_autofree gchar *profile = g_build_filename(base, "geezer", listener.id, NULL);
    g_autoptr(GError) error = NULL;
    GeezerConfig config;
    geezer_config_init(&config);
    g_assert_true(geezer_config_load(&config, &error));
    g_assert_cmpstr(config.active_id, ==, "");
    g_autoptr(GPtrArray) profiles = geezer_profiles_load(&error);
    g_assert_no_error(error);
    g_assert_cmpuint(profiles->len, ==, 0);
    g_assert_false(g_file_test(base, G_FILE_TEST_EXISTS));

    g_free(config.arl); config.arl = g_strdup(token);
    g_assert_true(geezer_profile_save(&listener, &config, FALSE, &error));
    g_unsetenv("HOME");
    g_assert_true(geezer_config_select(listener.id, &error));
    assert_private(global);
    assert_private(profile);
    g_assert_true(geezer_config_load(&config, &error));
    g_assert_cmpstr(config.active_id, ==, listener.id);
    g_assert_true(geezer_profile_load(listener.id, &config, &error));
    g_assert_cmpstr(config.arl, ==, token);
    g_setenv("HOME", test_home, TRUE);
    g_assert_true(geezer_profile_remove(listener.id, &error));
    g_assert_no_error(error);
    g_assert_false(g_file_test(profile, G_FILE_TEST_EXISTS));

    /* A selected base that is a regular file is an I/O error, not a reason to switch accounts. */
    g_setenv("XDG_CONFIG_HOME", global, TRUE);
    g_assert_false(geezer_config_load(&config, &error));
    g_assert_error(error, G_FILE_ERROR, G_FILE_ERROR_NOTDIR);
    g_clear_error(&error);
    g_assert_false(geezer_config_save(&config, &error));
    g_assert_error(error, G_FILE_ERROR, G_FILE_ERROR_NOTDIR);
    g_clear_error(&error);
    g_assert_false(geezer_profile_remove(listener.id, &error));
    g_assert_error(error, G_FILE_ERROR, G_FILE_ERROR_NOTDIR);
    g_autofree gchar *untouched = read_file(fallback);
    g_autofree gchar *account = read_file(original);
    g_assert_cmpstr(untouched, ==, data);
    g_assert_cmpstr(account, ==, "[account]\nname=Original\n");
    geezer_config_clear(&config);
}

static void test_roundtrip_permissions(void)
{
    reset_home();
    GError *error = NULL;
    GeezerConfig config;
    geezer_config_init(&config);
    g_free(config.arl); config.arl = g_strdup(token);
    g_free(config.quality); config.quality = g_strdup("FLAC");
    config.color_style = GEEZER_COLOR_DARK;
    config.quit_on_close = TRUE;
    g_strlcpy(config.active_id, listener.id, sizeof config.active_id);
    mode_t old = umask(0);
    g_assert_true(geezer_config_save(&config, &error));
    g_assert_false(geezer_profile_save(&listener, &config, TRUE, &error));
    g_assert_error(error, G_FILE_ERROR, G_FILE_ERROR_NOENT);
    g_clear_error(&error);
    g_assert_true(geezer_profile_save(&listener, &config, FALSE, &error));
    umask(old);
    g_assert_no_error(error);
    g_autofree gchar *global = geezer_config_path(&error);
    g_autofree gchar *path = geezer_profile_path(listener.id, &error);
    assert_private(global);
    assert_private(path);
    g_autofree gchar *device = read_file(global);
    g_assert_null(strstr(device, token));
    g_assert_null(strstr(device, "arl="));
    g_assert_null(strstr(device, "quality="));
    g_assert_null(strstr(device, "[privacy]"));
    g_autofree gchar *account = read_file(path);
    g_assert_null(strstr(account, "active-id"));
    g_assert_null(strstr(account, "[appearance]"));
    g_assert_null(strstr(account, "[window]"));
    g_assert_null(strstr(account, "[equaliser]"));
    g_assert_null(strstr(account, "normalise-volume"));
    g_assert_null(strstr(account, "queue-continuation"));
    g_assert_true(geezer_config_load(&config, &error));
    g_assert_cmpstr(config.active_id, ==, listener.id);
    g_assert_cmpstr(config.arl, ==, "");
    g_assert_cmpstr(config.quality, ==, "MP3_128");
    g_assert_null(strstr(device, "show-lyrics"));
    g_assert_nonnull(strstr(account, "show-lyrics=false"));
    g_assert_true(geezer_config_save_preference(listener.id, GEEZER_PREF_SHOW_LYRICS, TRUE, NULL, &error));
    g_assert_true(geezer_config_save_preference(listener.id, GEEZER_PREF_SEND_LISTENING_HISTORY, FALSE, NULL, &error));
    g_assert_true(geezer_profile_load(config.active_id, &config, &error));
    g_assert_no_error(error);
    g_assert_true(config.disable_listening_history);
    g_assert_cmpstr(config.arl, ==, token);
    g_assert_cmpstr(config.quality, ==, "FLAC");
    g_assert_true(geezer_config_save_preference(listener.id, GEEZER_PREF_QUALITY, GEEZER_QUALITY_320, NULL, &error));
    g_assert_false(geezer_config_save_preference(listener.id, GEEZER_PREF_QUALITY, GEEZER_QUALITY_COUNT, NULL, &error));
    g_assert_error(error, G_KEY_FILE_ERROR, G_KEY_FILE_ERROR_INVALID_VALUE);
    g_clear_error(&error);
    g_assert_true(geezer_profile_load(listener.id, &config, &error));
    g_assert_cmpstr(config.quality, ==, "MP3_320");
    g_assert_true(config.disable_listening_history);
    g_assert_true(config.show_lyrics);
    g_assert_true(config.quit_on_close);
    g_assert_cmpstr(config.arl, ==, token);
    g_assert_cmpint(config.color_style, ==, GEEZER_COLOR_DARK);
    g_autoptr(GPtrArray) profiles = geezer_profiles_load(&error);
    g_assert_no_error(error);
    g_assert_cmpuint(profiles->len, ==, 1);
    const GeezerProfile *saved = find_profile(profiles, listener.id);
    g_assert_cmpstr(saved->name, ==, listener.name);
    g_assert_cmpstr(saved->art_uri, ==, listener.art_uri);
    g_autofree gchar *unchanged = read_file(global);
    g_assert_cmpstr(unchanged, ==, device);
    assert_private(path);
    g_free(config.arl); config.arl = g_strdup("invalid-CANARY");
    g_assert_false(geezer_profile_save(&listener, &config, TRUE, &error));
    g_assert_error(error, G_KEY_FILE_ERROR, G_KEY_FILE_ERROR_INVALID_VALUE);
    g_assert_null(strstr(error->message, "CANARY"));
    g_clear_error(&error);
    g_free(config.arl); config.arl = g_strdup(other_token);
    g_free(config.quality); config.quality = g_strdup("UNKNOWN");
    g_assert_false(geezer_profile_save(&listener, &config, TRUE, &error));
    g_assert_error(error, G_KEY_FILE_ERROR, G_KEY_FILE_ERROR_INVALID_VALUE);
    g_clear_error(&error);
    g_assert_true(geezer_profile_load(listener.id, &config, &error));
    g_assert_cmpstr(config.arl, ==, token);
    g_free(config.arl); config.arl = g_strdup(other_token);
    g_assert_false(geezer_profile_save(&listener, &config, FALSE, &error));
    g_assert_error(error, G_FILE_ERROR, G_FILE_ERROR_EXIST);
    g_clear_error(&error);
    g_assert_true(geezer_profile_save(&listener, &config, TRUE, &error));
    g_assert_true(geezer_profile_load(listener.id, &config, &error));
    g_assert_no_error(error);
    g_assert_cmpstr(config.arl, ==, other_token);
    g_assert_true(config.disable_listening_history);
    g_assert_true(config.show_lyrics);
    g_assert_cmpstr(config.quality, ==, "MP3_320");
    geezer_config_clear(&config);
}

static void test_profile_isolation(void)
{
    reset_home();
    GError *error = NULL;
    GeezerConfig config;
    geezer_config_init(&config);
    g_free(config.arl); config.arl = g_strdup(token);
    config.disable_listening_history = TRUE;
    config.show_lyrics = TRUE;
    config.accent_color = 4;
    config.normalise_volume = TRUE;
    g_assert_true(geezer_profile_save(&listener, &config, FALSE, &error));
    g_assert_true(geezer_config_save(&config, &error));
    g_assert_true(geezer_config_select(listener.id, &error));
    g_assert_true(geezer_config_load(&config, &error));
    g_free(config.arl); config.arl = g_strdup(other_token);
    g_assert_true(geezer_profile_save(&other, &config, FALSE, &error));
    g_autofree gchar *a = geezer_profile_path(listener.id, &error);
    g_autofree gchar *b = geezer_profile_path(other.id, &error);
    g_autofree gchar *before = read_file(a);
    g_assert_true(geezer_config_save_preference(other.id, GEEZER_PREF_QUALITY, GEEZER_QUALITY_FLAC, NULL, &error));
    g_autofree gchar *updated = read_file(b);
    g_assert_true(geezer_config_save_preference("../invalid", GEEZER_PREF_QUEUE_CONTINUATION, TRUE, NULL, &error));
    g_assert_true(geezer_config_load(&config, &error));
    g_assert_cmpstr(config.active_id, ==, listener.id);
    g_assert_true(geezer_profile_load(listener.id, &config, &error));
    g_assert_cmpstr(config.arl, ==, token);
    g_assert_cmpstr(config.quality, ==, "MP3_128");
    g_assert_true(config.disable_listening_history);
    g_assert_true(config.show_lyrics);
    g_assert_true(geezer_profile_load(other.id, &config, &error));
    g_assert_false(config.show_lyrics);
    g_assert_no_error(error);
    g_assert_cmpstr(config.active_id, ==, listener.id);
    g_assert_cmpstr(config.arl, ==, other_token);
    g_assert_cmpstr(config.quality, ==, "FLAC");
    g_assert_false(config.disable_listening_history);
    g_assert_true(config.normalise_volume);
    g_assert_true(config.queue_continuation);
    g_assert_cmpuint(config.accent_color, ==, 4);
    g_assert_true(geezer_config_select(other.id, &error));
    g_assert_true(geezer_config_load(&config, &error));
    g_assert_cmpstr(config.active_id, ==, other.id);
    g_assert_true(geezer_config_select(NULL, &error));
    g_assert_true(geezer_config_load(&config, &error));
    g_assert_cmpstr(config.active_id, ==, "");
    g_assert_true(config.normalise_volume);
    g_assert_true(config.queue_continuation);
    g_assert_cmpuint(config.accent_color, ==, 4);
    g_autofree gchar *after_a = read_file(a);
    g_autofree gchar *after_b = read_file(b);
    g_assert_cmpstr(after_a, ==, before);
    g_assert_cmpstr(after_b, ==, updated);
    g_autoptr(GPtrArray) profiles = geezer_profiles_load(&error);
    g_assert_no_error(error);
    g_assert_cmpuint(profiles->len, ==, 2);
    g_assert_cmpstr(find_profile(profiles, other.id)->name, ==, other.name);
    g_assert_null(find_profile(profiles, other.id)->art_uri);

    g_assert_true(geezer_profile_remove(listener.id, &error));
    g_assert_true(geezer_profile_remove(listener.id, &error));
    g_assert_false(geezer_config_save_preference(listener.id, GEEZER_PREF_QUALITY, GEEZER_QUALITY_320, NULL, &error));
    g_assert_error(error, G_FILE_ERROR, G_FILE_ERROR_NOENT);
    g_clear_error(&error);
    g_assert_false(geezer_config_save_preference(listener.id, GEEZER_PREF_SEND_LISTENING_HISTORY, TRUE, NULL, &error));
    g_assert_error(error, G_FILE_ERROR, G_FILE_ERROR_NOENT);
    g_clear_error(&error);
    g_assert_false(geezer_config_save_preference(listener.id, GEEZER_PREF_SHOW_LYRICS, TRUE, NULL, &error));
    g_assert_error(error, G_FILE_ERROR, G_FILE_ERROR_NOENT);
    g_clear_error(&error);
    g_assert_false(g_file_test(a, G_FILE_TEST_EXISTS));
    g_assert_true(geezer_profile_load(other.id, &config, &error));
    g_assert_no_error(error);
    g_assert_cmpstr(config.arl, ==, other_token);
    geezer_config_clear(&config);
}

static void test_bad_ids(void)
{
    reset_home();
    GeezerConfig config;
    geezer_config_init(&config);
    g_free(config.arl); config.arl = g_strdup(token);
    g_assert_true(geezer_config_select(listener.id, NULL));
    g_autofree gchar *global = geezer_config_path(NULL);
    g_autofree gchar *before = read_file(global);
    const gchar *bad[] = { NULL, "", "0", "01", "-1", "+1", " 1", "1 ", "1\n", "١", "1a", "1.0",
                           "123456789012345678901234567890123", ".", "..", "../global", "/42", "global" };
    for (guint i = 0; i < G_N_ELEMENTS(bad); ++i) {
        GError *error = NULL;
        g_assert_null(geezer_profile_path(bad[i], &error));
        g_assert_error(error, G_FILE_ERROR, G_FILE_ERROR_INVAL);
        g_clear_error(&error);
        g_assert_false(geezer_profile_load(bad[i], &config, NULL));
        g_assert_false(geezer_profile_save(&(GeezerProfile){ .id = (gchar *)bad[i] }, &config, FALSE, NULL));
        g_assert_false(geezer_profile_remove(bad[i], NULL));
        g_assert_false(geezer_config_save_preference(bad[i], GEEZER_PREF_QUALITY, GEEZER_QUALITY_320, NULL, NULL));
        if (bad[i]) g_assert_false(geezer_config_select(bad[i], NULL));
    }
    memset(config.active_id, '1', sizeof config.active_id);
    g_assert_false(geezer_config_save(&config, NULL));
    g_autofree gchar *after = read_file(global);
    g_assert_cmpstr(after, ==, before);
    g_free(write_config("[account]\nactive-id=123456789012345678901234567890123\n"));
    g_assert_true(geezer_config_load(&config, NULL));
    g_assert_cmpstr(config.active_id, ==, "");
    geezer_config_clear(&config);
}

static void test_profile_discovery(void)
{
    reset_home();
    GError *error = NULL;
    const gchar *ignored[] = { "0", "01", "-1", "1x", "123456789012345678901234567890123", ".config.tmp" };
    for (guint i = 0; i < G_N_ELEMENTS(ignored); ++i) g_free(write_file(ignored[i], "ignored"));
    g_free(write_config("malformed global"));
    g_free(write_file("1", "arl=private-CANARY\n"));
    g_free(write_file("2", "[account]\nname=Known\narl=expired\n"));
    g_autofree gchar *bad = g_strdup_printf("[account]\nname=Bad\\q\nart-uri=file:///private\narl=%s\n", token);
    g_free(write_file("3", bad));
    g_autofree gchar *leak = g_strdup_printf("[account]\nname=%s\nart-uri=https://example.invalid/%s\narl=%s\n",
                                            token, token, token);
    g_free(write_file("4", leak));
    g_autofree gchar *path = geezer_profile_path("5", &error);
    g_autofree gchar *target = geezer_profile_path("3", &error);
    g_assert_cmpint(symlink(target, path), ==, 0);
    g_autofree gchar *fifo = geezer_profile_path("6", &error);
    g_assert_cmpint(mkfifo(fifo, 0600), ==, 0);
    g_autofree gchar *subdir = geezer_profile_path("7", &error);
    g_assert_cmpint(g_mkdir(subdir, 0700), ==, 0);
    g_autoptr(GPtrArray) profiles = geezer_profiles_load(&error);
    g_assert_no_error(error);
    g_assert_cmpuint(profiles->len, ==, 4);
    const gchar *fallback[] = { "1", "3", "4" };
    for (guint i = 0; i < G_N_ELEMENTS(fallback); ++i) {
        const GeezerProfile *entry = find_profile(profiles, fallback[i]);
        g_assert_cmpstr(entry->name, ==, entry->id);
        g_assert_null(entry->art_uri);
    }
    g_assert_cmpstr(find_profile(profiles, "2")->name, ==, "Known");
    GeezerConfig config;
    geezer_config_init(&config);
    g_assert_true(geezer_profile_load("3", &config, &error));
    g_assert_cmpstr(config.arl, ==, token);
    g_assert_true(geezer_config_save_preference("3", GEEZER_PREF_QUALITY, GEEZER_QUALITY_FLAC, NULL, &error));
    g_assert_true(geezer_profile_remove("1", &error));
    g_assert_true(geezer_profile_remove("2", &error));
    g_assert_no_error(error);
    const gchar *unsafe[] = { "5", "6", "7" };
    for (guint i = 0; i < G_N_ELEMENTS(unsafe); ++i) {
        g_assert_false(geezer_profile_load(unsafe[i], &config, NULL));
        g_assert_false(geezer_profile_save(&(GeezerProfile){ .id = (gchar *)unsafe[i] }, &config, FALSE, NULL));
        g_assert_false(geezer_profile_remove(unsafe[i], &error));
        g_assert_error(error, G_FILE_ERROR, G_FILE_ERROR_INVAL);
        g_clear_error(&error);
    }
    g_assert_true(g_file_test(path, G_FILE_TEST_IS_SYMLINK));
    g_assert_true(geezer_profile_load("3", &config, &error));
    g_assert_cmpstr(config.quality, ==, "FLAC");
    g_assert_no_error(error);
    geezer_config_clear(&config);
}

static void test_color_style_fallbacks(void)
{
    reset_home();
    const gchar *appearance[] = {
        "", "[appearance]\ncolor-style=sepia\n", "[appearance]\ncolor-style=bad\\q\n"
    };
    GeezerConfig config;
    geezer_config_init(&config);
    for (guint i = 0; i < G_N_ELEMENTS(appearance); ++i) {
        g_autofree gchar *data = g_strdup_printf("[account]\nactive-id=42\n%s", appearance[i]);
        g_free(write_config(data));
        config.color_style = GEEZER_COLOR_LIGHT;
        GError *error = NULL;
        g_assert_true(geezer_config_load(&config, &error));
        g_assert_no_error(error);
        g_assert_cmpint(config.color_style, ==, GEEZER_COLOR_SYSTEM);
        g_assert_cmpstr(config.active_id, ==, listener.id);
    }
    geezer_config_clear(&config);
}

static void test_save_color_style(void)
{
    reset_home();
    GError *error = NULL;
    GeezerConfig config;
    geezer_config_init(&config);
    g_autofree gchar *path = write_config("[account]\nactive-id=42\n[window]\nquit-on-close=true\n");
    const struct { GeezerColorStyle style; const gchar *name; } cases[] = {
        { GEEZER_COLOR_LIGHT, "light" }, { GEEZER_COLOR_DARK, "dark" }, { GEEZER_COLOR_SYSTEM, "system" }
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        g_assert_true(geezer_config_save_preference(NULL, GEEZER_PREF_STYLE, cases[i].style, NULL, &error));
        g_assert_no_error(error);
        g_assert_true(geezer_config_load(&config, &error));
        g_assert_no_error(error);
        g_assert_cmpint(config.color_style, ==, cases[i].style);
        g_assert_true(config.quit_on_close);
        g_assert_cmpstr(config.active_id, ==, listener.id);
        g_autoptr(GKeyFile) key = g_key_file_new();
        g_assert_true(g_key_file_load_from_file(key, path, G_KEY_FILE_NONE, &error));
        g_assert_no_error(error);
        g_autofree gchar *style = g_key_file_get_value(key, "appearance", "color-style", NULL);
        g_assert_cmpstr(style, ==, cases[i].name);
    }
    config.color_style = (GeezerColorStyle)99;
    g_assert_false(geezer_config_save(&config, &error));
    g_assert_error(error, G_KEY_FILE_ERROR, G_KEY_FILE_ERROR_INVALID_VALUE);
    g_clear_error(&error);
    geezer_config_clear(&config);
}

static void test_accent_color_fallbacks(void)
{
    reset_home();
    const gchar *entries[] = { "", "accent-color=", "accent-color=Blue", "accent-color=bad\\q" };
    GeezerConfig config;
    geezer_config_init(&config);
    for (guint i = 0; i < G_N_ELEMENTS(entries); ++i) {
        g_autofree gchar *data = g_strdup_printf("[appearance]\ncolor-style=dark\n%s\n", entries[i]);
        g_free(write_config(data));
        config.accent_color = 1;
        g_assert_true(geezer_config_load(&config, NULL));
        g_assert_cmpuint(config.accent_color, ==, 0);
        g_assert_cmpint(config.color_style, ==, GEEZER_COLOR_DARK);
    }
    geezer_config_clear(&config);
}

static void test_save_accent_color(void)
{
    reset_home();
    GError *error = NULL;
    GeezerConfig config;
    geezer_config_init(&config);
    g_autofree gchar *path = write_config("[account]\nactive-id=42\n[appearance]\ncolor-style=light\n");
    const gchar *names[] = { "system", "blue", "teal", "green", "yellow", "orange", "red", "pink", "purple", "slate" };
    for (guint i = 0; i < G_N_ELEMENTS(names); ++i) {
        g_assert_cmpstr(geezer_accent_names[i], ==, names[i]);
        g_assert_true(geezer_config_save_preference(NULL, GEEZER_PREF_ACCENT, i, NULL, &error));
        g_autoptr(GKeyFile) key = g_key_file_new();
        g_assert_true(g_key_file_load_from_file(key, path, G_KEY_FILE_NONE, &error));
        g_autofree gchar *accent = g_key_file_get_value(key, "appearance", "accent-color", NULL);
        g_assert_cmpstr(accent, ==, names[i]);
        g_assert_true(geezer_config_load(&config, &error));
        g_assert_no_error(error);
        g_assert_cmpuint(config.accent_color, ==, i);
        g_assert_cmpint(config.color_style, ==, GEEZER_COLOR_LIGHT);
        g_assert_cmpstr(config.active_id, ==, listener.id);
    }
    g_assert_null(geezer_accent_names[G_N_ELEMENTS(names)]);
    g_assert_true(geezer_config_save_preference(NULL, GEEZER_PREF_STYLE, GEEZER_COLOR_DARK, NULL, &error));
    g_assert_false(geezer_config_save_preference(NULL, GEEZER_PREF_ACCENT, G_N_ELEMENTS(names), NULL, &error));
    g_assert_error(error, G_KEY_FILE_ERROR, G_KEY_FILE_ERROR_INVALID_VALUE);
    g_clear_error(&error);
    config.accent_color = G_MAXUINT;
    g_assert_false(geezer_config_save(&config, &error));
    g_assert_error(error, G_KEY_FILE_ERROR, G_KEY_FILE_ERROR_INVALID_VALUE);
    g_clear_error(&error);
    g_assert_true(geezer_config_load(&config, &error));
    g_assert_cmpuint(config.accent_color, ==, G_N_ELEMENTS(names) - 1);
    g_assert_cmpint(config.color_style, ==, GEEZER_COLOR_DARK);
    geezer_config_clear(&config);
}

static void test_quit_on_close(void)
{
    reset_home();
    GeezerConfig config;
    geezer_config_init(&config);
    GError *error = NULL;
    const gchar *window[] = { "", "[window]\nquit-on-close=1\n", "[window]\nquit-on-close=bad\\q\n" };
    for (guint i = 0; i < G_N_ELEMENTS(window); ++i) {
        g_autofree gchar *data = g_strdup_printf("[account]\nactive-id=42\n[appearance]\ncolor-style=dark\n%s",
                                                 window[i]);
        g_free(write_config(data));
        config.quit_on_close = TRUE;
        g_assert_true(geezer_config_load(&config, &error));
        g_assert_no_error(error);
        g_assert_false(config.quit_on_close);
    }
    g_autofree gchar *path = geezer_config_path(&error);
    const gboolean choices[] = { TRUE, FALSE };
    for (guint i = 0; i < G_N_ELEMENTS(choices); ++i) {
        g_assert_true(geezer_config_save_preference(NULL, GEEZER_PREF_QUIT_ON_CLOSE, choices[i], NULL, &error));
        g_assert_no_error(error);
        g_assert_true(geezer_config_load(&config, &error));
        g_assert_no_error(error);
        g_assert_cmpint(config.quit_on_close, ==, choices[i]);
        g_assert_cmpstr(config.active_id, ==, listener.id);
        g_assert_cmpint(config.color_style, ==, GEEZER_COLOR_DARK);
        g_autoptr(GKeyFile) key = g_key_file_new();
        g_assert_true(g_key_file_load_from_file(key, path, G_KEY_FILE_NONE, &error));
        g_assert_no_error(error);
        g_autofree gchar *quit = g_key_file_get_value(key, "window", "quit-on-close", NULL);
        g_assert_cmpstr(quit, ==, choices[i] ? "true" : "false");

    }
    g_assert_false(geezer_config_save_preference(NULL, GEEZER_PREF_QUIT_ON_CLOSE, 2, NULL, &error));
    g_assert_error(error, G_KEY_FILE_ERROR, G_KEY_FILE_ERROR_INVALID_VALUE);
    g_clear_error(&error);
    g_assert_false(geezer_config_save_preference(NULL, GEEZER_PREF_COUNT, TRUE, NULL, &error));
    g_assert_error(error, G_KEY_FILE_ERROR, G_KEY_FILE_ERROR_INVALID_VALUE);
    g_clear_error(&error);
    geezer_config_clear(&config);
}

static void test_send_listening_history(void)
{
    reset_home();
    GeezerConfig config;
    geezer_config_init(&config);
    GError *error = NULL;
    const gchar *entries[] = { "", "send-listening-history=", "send-listening-history=1",
                               "send-listening-history=bad\\q" };
    for (guint i = 0; i < G_N_ELEMENTS(entries); ++i) {
        g_autofree gchar *data = g_strdup_printf("[account]\narl=%s\n[privacy]\n%s\n", token, entries[i]);
        g_free(write_file(listener.id, data));
        g_assert_true(geezer_profile_load(listener.id, &config, &error));
        g_assert_no_error(error);
        g_assert_cmpint(config.disable_listening_history, ==, *entries[i] != '\0');
    }
    g_autofree gchar *path = geezer_profile_path(listener.id, &error);
    const gboolean choices[] = { FALSE, TRUE };
    for (guint i = 0; i < G_N_ELEMENTS(choices); ++i) {
        g_assert_true(geezer_config_save_preference(listener.id, GEEZER_PREF_SEND_LISTENING_HISTORY, choices[i], NULL, &error));
        g_assert_true(geezer_profile_load(listener.id, &config, &error));
        g_assert_no_error(error);
        g_assert_cmpint(config.disable_listening_history, ==, !choices[i]);
        g_autoptr(GKeyFile) key = g_key_file_new();
        g_assert_true(g_key_file_load_from_file(key, path, G_KEY_FILE_NONE, &error));
        g_assert_no_error(error);
        g_autofree gchar *send = g_key_file_get_value(key, "privacy", "send-listening-history", NULL);
        g_assert_cmpstr(send, ==, choices[i] ? "true" : "false");
    }
    g_assert_false(geezer_config_save_preference(listener.id, GEEZER_PREF_SEND_LISTENING_HISTORY, 2, NULL, &error));
    g_assert_error(error, G_KEY_FILE_ERROR, G_KEY_FILE_ERROR_INVALID_VALUE);
    g_clear_error(&error);
    geezer_config_clear(&config);
}

static void test_show_lyrics(void)
{
    reset_home();
    GeezerConfig config = {0};
    g_autoptr(GError) error = NULL;
    const gchar *entries[] = { "", "show-lyrics=", "show-lyrics=1", "show-lyrics=bad\\q", "show-lyrics=TRUE" };
    for (guint i = 0; i < G_N_ELEMENTS(entries); ++i) {
        g_autofree gchar *data = g_strdup_printf("[account]\narl=%s\n[privacy]\n%s\n", token, entries[i]);
        g_free(write_file(listener.id, data));
        config.show_lyrics = TRUE;
        g_assert_true(geezer_profile_load(listener.id, &config, &error));
        g_assert_false(config.show_lyrics);
    }
    for (gint show = TRUE; show >= FALSE; --show) {
        g_assert_true(geezer_config_save_preference(listener.id, GEEZER_PREF_SHOW_LYRICS, show, NULL, &error));
        g_assert_true(geezer_profile_load(listener.id, &config, &error));
        g_assert_no_error(error);
        g_assert_cmpint(config.show_lyrics, ==, show);
        g_assert_false(config.disable_listening_history);
    }
    g_assert_false(geezer_config_save_preference(listener.id, GEEZER_PREF_SHOW_LYRICS, 2, NULL, &error));
    g_assert_error(error, G_KEY_FILE_ERROR, G_KEY_FILE_ERROR_INVALID_VALUE);
    geezer_config_clear(&config);
}

static void test_queue_continuation(void)
{
    reset_home();
    GeezerConfig config;
    geezer_config_init(&config);
    GError *error = NULL;
    const gchar *entries[] = { "", "queue-continuation=1", "queue-continuation=bad\\q" };
    for (guint i = 0; i < G_N_ELEMENTS(entries); ++i) {
        g_autofree gchar *data = g_strdup_printf("[account]\nactive-id=42\n[playback]\n%s\n"
            "[window]\nquit-on-close=true\n[appearance]\ncolor-style=dark\n", entries[i]);
        g_free(write_config(data));
        config.queue_continuation = TRUE;
        g_assert_true(geezer_config_load(&config, &error));
        g_assert_no_error(error);
        g_assert_false(config.queue_continuation);
    }
    g_assert_true(geezer_config_save_preference(NULL, GEEZER_PREF_QUEUE_CONTINUATION, TRUE, NULL, &error));
    g_assert_true(geezer_config_load(&config, &error));
    g_assert_no_error(error);
    g_assert_true(config.queue_continuation);
    g_assert_cmpstr(config.active_id, ==, listener.id);
    g_assert_cmpint(config.color_style, ==, GEEZER_COLOR_DARK);
    g_assert_true(config.quit_on_close);

    g_assert_false(geezer_config_save_preference(NULL, GEEZER_PREF_QUEUE_CONTINUATION, 2, NULL, &error));
    g_assert_error(error, G_KEY_FILE_ERROR, G_KEY_FILE_ERROR_INVALID_VALUE);
    g_clear_error(&error);
    g_assert_true(geezer_config_load(&config, &error));
    g_assert_true(config.queue_continuation);
    g_assert_true(geezer_config_save_preference(NULL, GEEZER_PREF_QUEUE_CONTINUATION, FALSE, NULL, &error));
    g_assert_true(geezer_config_load(&config, &error));
    g_assert_no_error(error);
    g_assert_false(config.queue_continuation);
    geezer_config_clear(&config);
}

static void test_normalise_volume(void)
{
    reset_home();
    g_autofree gchar *path = write_config("[playback]\nnormalise-volume=1\n"
                                         "[equaliser]\npreamp-db=-4.5\n");
    GeezerConfig config;
    geezer_config_init(&config);
    GError *error = NULL;
    g_assert_true(geezer_config_load(&config, &error));
    g_assert_false(config.normalise_volume); /* Only an explicit true opts in. */
    g_assert_true(geezer_config_save_preference(NULL, GEEZER_PREF_NORMALISE_VOLUME, TRUE, NULL, &error));
    g_assert_true(geezer_config_save_preference(NULL, GEEZER_PREF_QUEUE_CONTINUATION, TRUE, NULL, &error));
    g_autoptr(GKeyFile) file = g_key_file_new();
    g_assert_true(g_key_file_load_from_file(file, path, G_KEY_FILE_NONE, &error));
    g_assert_true(g_key_file_get_boolean(file, "playback", "normalise-volume", &error));
    g_assert_no_error(error);
    g_assert_false(geezer_config_save_preference(NULL, GEEZER_PREF_NORMALISE_VOLUME, 2, NULL, &error));
    g_assert_error(error, G_KEY_FILE_ERROR, G_KEY_FILE_ERROR_INVALID_VALUE);
    g_clear_error(&error);
    g_assert_true(geezer_config_load(&config, &error));
    g_assert_true(config.normalise_volume);
    g_assert_true(geezer_config_save_preference(NULL, GEEZER_PREF_NORMALISE_VOLUME, FALSE, NULL, &error));
    g_assert_true(geezer_config_load(&config, &error));
    g_assert_no_error(error);
    g_assert_false(config.normalise_volume);
    g_assert_true(config.queue_continuation);
    g_assert_cmpfloat(config.equaliser.custom_preamp_db, ==, -4.5);
    geezer_config_clear(&config);
}

static void assert_equaliser(const GeezerEqualiser *actual, const GeezerEqualiser *expected)
{
    g_assert_cmpint(actual->enabled, ==, expected->enabled);
    g_assert_cmpint(actual->preset, ==, expected->preset);
    g_assert_cmpfloat(actual->custom_preamp_db, ==, expected->custom_preamp_db);
    for (guint i = 0; i < GEEZER_EQ_BANDS; ++i)
        g_assert_cmpfloat(actual->custom[i], ==, expected->custom[i]);
}

static void assert_named(const GeezerNamedPreset *actual, const GeezerNamedPreset *expected)
{
    g_assert_nonnull(actual);
    g_assert_cmpstr(actual->name, ==, expected->name);
    g_assert_cmpfloat(actual->preamp_db, ==, expected->preamp_db);
    for (guint i = 0; i < GEEZER_EQ_BANDS; ++i)
        g_assert_cmpfloat(actual->bands[i], ==, expected->bands[i]);
}

static void test_equaliser_roundtrip(void)
{
    reset_home();
    g_autofree gchar *path = write_config("[account]\nactive-id=42\n[playback]\nqueue-continuation=true\n"
                                         "[appearance]\ncolor-style=dark\n[window]\nquit-on-close=true\n");
    GeezerConfig config;
    geezer_config_init(&config);
    GError *error = NULL;
    g_assert_true(geezer_config_load(&config, &error));
    assert_equaliser(&config.equaliser, &(GeezerEqualiser){0});

    GeezerEqualiser eq = { .custom = {0.6, -0.9, -3, -2.6, -0.6, 0.8, 0.7, -1.7, 6.5, 0.3} };
    const struct { gboolean enabled; GeezerEqPreset preset; const gchar *name; gdouble preamp_db; } cases[] = {
        { TRUE, GEEZER_EQ_FLAT, "flat", -12 }, { TRUE, GEEZER_EQ_WARM, "warm", 0 },
        { FALSE, GEEZER_EQ_WARM, "warm", -4.5 }, { TRUE, GEEZER_EQ_BRIGHT, "bright", -3 },
        { TRUE, GEEZER_EQ_VOCAL, "vocal-clarity", -1 }, { TRUE, GEEZER_EQ_DEEP_WARM, "deep-warm", -2 },
        { TRUE, GEEZER_EQ_CUSTOM, "custom", -6.25 }
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        eq.enabled = cases[i].enabled;
        eq.preset = cases[i].preset;
        eq.custom_preamp_db = cases[i].preamp_db;
        g_assert_true(geezer_config_save_preference(NULL, GEEZER_PREF_EQUALISER, 0, &eq, &error));
        g_assert_true(geezer_config_load(&config, &error));
        assert_equaliser(&config.equaliser, &eq);
        g_autoptr(GKeyFile) key = g_key_file_new();
        g_assert_true(g_key_file_load_from_file(key, path, G_KEY_FILE_NONE, &error));
        g_autofree gchar *preset = g_key_file_get_value(key, "equaliser", "preset", NULL);
        g_assert_cmpstr(preset, ==, cases[i].name);
        g_autofree gchar *curve = g_key_file_get_value(key, "equaliser", "custom", &error);
        g_assert_cmpstr(curve, ==, "0.6;-0.9;-3;-2.6;-0.6;0.8;0.7;-1.7;6.5;0.3;");
        g_assert_cmpfloat(g_key_file_get_double(key, "equaliser", "preamp-db", &error), ==, eq.custom_preamp_db);
        g_assert_cmpfloat(geezer_equaliser_preamp(&config.equaliser), ==, eq.preset == GEEZER_EQ_CUSTOM ? -6.25 : 0);
        g_assert_no_error(error);

    }
    g_assert_cmpstr(config.active_id, ==, listener.id);
    g_assert_cmpint(config.color_style, ==, GEEZER_COLOR_DARK);
    g_assert_true(config.queue_continuation);
    g_assert_true(config.quit_on_close);
    g_assert_true(geezer_config_select(other.id, &error));
    g_assert_true(geezer_config_load(&config, &error));
    g_assert_no_error(error);
    g_assert_cmpstr(config.active_id, ==, other.id);
    assert_equaliser(&config.equaliser, &eq);
    geezer_config_clear(&config);
}

static void test_equaliser_fallbacks(void)
{
    reset_home();
    GeezerConfig config;
    geezer_config_init(&config);
    GError *error = NULL;
    const gchar *bad_curves[] = { "1;2", "1;2;3;4;5;6;7;8;9;0;1", "1;2;3;4;5;6;7;8;9;bad",
                                  "1;2;3;4;5;6;7;8;9;nan", "1;2;3;4;5;6;7;8;9;-9.1" };
    for (guint i = 0; i < G_N_ELEMENTS(bad_curves); ++i) {
        g_autofree gchar *data = g_strdup_printf("[playback]\nnormalise-volume=true\n[equaliser]\n"
            "enabled=true\npreset=warm\npreamp-db=-3.5\ncustom=%s\n", bad_curves[i]);
        g_free(write_config(data));
        g_assert_true(geezer_config_load(&config, &error));
        assert_equaliser(&config.equaliser, &(GeezerEqualiser){ .enabled = TRUE, .preset = GEEZER_EQ_WARM, .custom_preamp_db = -3.5 });
        g_assert_true(config.normalise_volume);
    }
    const gchar *bad_preamp[] = { "", "preamp-db=-1oops", "preamp-db=nan", "preamp-db=-inf",
                                  "preamp-db=-12.01", "preamp-db=0.01" };
    for (guint i = 0; i < G_N_ELEMENTS(bad_preamp); ++i) {
        g_autofree gchar *data = g_strdup_printf("[equaliser]\nenabled=true\npreset=custom\n"
            "custom=1.5;0;0;0;0;0;0;0;0;-2;\n%s\n", bad_preamp[i]);
        g_free(write_config(data));
        g_assert_true(geezer_config_load(&config, &error));
        assert_equaliser(&config.equaliser, &(GeezerEqualiser){ .enabled = TRUE, .preset = GEEZER_EQ_CUSTOM,
                                                                .custom = {1.5, [9] = -2} });
    }
    g_free(write_config("[equaliser]\nenabled=maybe\npreset=unknown\ncustom=1.5;0;0;0;0;0;0;0;0;-2;\n"));
    g_assert_true(geezer_config_save_preference(NULL, GEEZER_PREF_STYLE, GEEZER_COLOR_DARK, NULL, &error));
    g_assert_true(geezer_config_load(&config, &error));
    g_assert_no_error(error);
    assert_equaliser(&config.equaliser, &(GeezerEqualiser){ .custom = {1.5, [9] = -2} });
    g_assert_cmpint(config.color_style, ==, GEEZER_COLOR_DARK);
    geezer_config_clear(&config);
}

static void test_equaliser_invalid_save(void)
{
    reset_home();
    const gchar *old = "[playback]\nqueue-continuation=true\n";
    g_autofree gchar *path = write_config(old);
    const GeezerEqualiser invalid[] = {
        { .preset = GEEZER_EQ_COUNT }, { .enabled = 2 }, { .custom = { NAN } },
        { .custom = { INFINITY } }, { .custom = { -9.01 } }, { .custom = { [9] = 9.01 } },
        { .custom_preamp_db = NAN }, { .custom_preamp_db = INFINITY }, { .custom_preamp_db = -INFINITY },
        { .custom_preamp_db = -12.01 }, { .custom_preamp_db = 0.01 }
    };
    GError *error = NULL;
    for (guint i = 0; i < G_N_ELEMENTS(invalid); ++i) {
        g_assert_false(geezer_config_save_preference(NULL, GEEZER_PREF_EQUALISER, 0, &invalid[i], &error));
        g_assert_error(error, G_KEY_FILE_ERROR, G_KEY_FILE_ERROR_INVALID_VALUE);
        g_clear_error(&error);
    }
    g_assert_false(geezer_config_save_preference(NULL, GEEZER_PREF_EQUALISER, 0, NULL, &error));
    g_assert_error(error, G_KEY_FILE_ERROR, G_KEY_FILE_ERROR_INVALID_VALUE);
    g_clear_error(&error);
    g_autofree gchar *after = NULL;
    g_assert_true(g_file_get_contents(path, &after, NULL, &error));
    g_assert_cmpstr(after, ==, old);
}

static void test_named_roundtrip(void)
{
    reset_home();
    const GeezerNamedPreset entries[] = {
        { .name = "deep-warm", .bands = {-4, 0.6, -0.9}, .preamp_db = -4.7 },
        { .name = "Straße [A];=#\\B", .bands = {9, -1.5, 2, [9] = -9}, .preamp_db = -6.25 }
    };
    GeezerEqualiser eq = { .enabled = TRUE, .preset = GEEZER_EQ_COUNT + 1, .custom = {3, [9] = -2},
                           .custom_preamp_db = -2.7, .named = g_array_new(FALSE, FALSE, sizeof entries[0]) };
    g_array_append_vals(eq.named, entries, G_N_ELEMENTS(entries));
    GError *error = NULL;
    g_assert_true(geezer_config_save_preference(NULL, GEEZER_PREF_EQUALISER, 0, &eq, &error));
    g_assert_true(geezer_config_select(listener.id, &error));
    g_assert_true(geezer_config_save_preference(NULL, GEEZER_PREF_NORMALISE_VOLUME, TRUE, NULL, &error));
    GeezerConfig config;
    geezer_config_init(&config);
    g_assert_true(geezer_config_load(&config, &error));
    g_assert_no_error(error);
    g_assert_true(config.normalise_volume);
    assert_equaliser(&config.equaliser, &eq);
    g_assert_cmpuint(geezer_equaliser_count(&config.equaliser), ==, GEEZER_EQ_COUNT + 2);
    for (guint i = 0; i < G_N_ELEMENTS(entries); ++i)
        assert_named(geezer_equaliser_named(&config.equaliser, GEEZER_EQ_COUNT + i), &entries[i]);
    g_assert_null(geezer_equaliser_named(&eq, GEEZER_EQ_CUSTOM));
    g_assert_null(geezer_equaliser_named(&eq, GEEZER_EQ_COUNT + 2));

    geezer_equaliser_assign(&eq, &config.equaliser);
    geezer_equaliser_assign(&eq, &eq);
    g_assert_true(eq.named == config.equaliser.named);
    g_free(config.arl); config.arl = g_strdup(token);
    g_assert_true(geezer_profile_save(&other, &config, FALSE, &error));
    g_assert_true(geezer_profile_load(other.id, &config, &error));
    g_assert_true(eq.named == config.equaliser.named);
    g_assert_cmpstr(config.active_id, ==, listener.id);
    g_autofree gchar *path = geezer_config_path(&error);
    g_autoptr(GKeyFile) key = g_key_file_new();
    g_assert_true(g_key_file_load_from_file(key, path, G_KEY_FILE_NONE, &error));
    g_autofree gchar *saved = g_key_file_get_string(key, "equaliser", "preset-name", &error);
    g_assert_cmpstr(saved, ==, entries[1].name);
    g_autofree gchar *bands = g_key_file_get_value(key, "equaliser-preset-1", "bands", &error);
    g_autofree gchar *preamp = g_key_file_get_value(key, "equaliser-preset-1", "preamp-db", &error);
    g_assert_cmpstr(bands, ==, "-4;0.6;-0.9;0;0;0;0;0;0;0;");
    g_assert_cmpstr(preamp, ==, "-4.7");
    /* The selection survives a hole in the slots and a spelling change. */
    g_assert_true(g_key_file_remove_group(key, "equaliser-preset-1", &error));
    g_key_file_set_string(key, "equaliser", "preset-name", "STRASSE [A];=#\\B");
    g_key_file_set_double(key, "equaliser", "preamp-db", -2);
    g_assert_true(g_key_file_save_to_file(key, path, &error));
    g_assert_true(geezer_config_load(&config, &error));
    g_assert_cmpuint(config.equaliser.preset, ==, GEEZER_EQ_COUNT);
    g_assert_cmpfloat(geezer_equaliser_preamp(&config.equaliser), ==, entries[1].preamp_db);
    g_assert_cmpfloat(config.equaliser.custom_preamp_db, ==, -2);
    assert_named(geezer_equaliser_named(&config.equaliser, config.equaliser.preset), &entries[1]);
    assert_named(geezer_equaliser_named(&eq, eq.preset), &entries[1]); /* Owned across reload. */

    g_key_file_set_string(key, "equaliser", "preset-name", "removed");
    g_assert_true(g_key_file_save_to_file(key, path, &error));
    g_assert_true(geezer_config_load(&config, &error));
    g_assert_cmpuint(config.equaliser.preset, ==, GEEZER_EQ_FLAT);
    g_key_file_set_string(key, "equaliser", "preset", "custom");
    g_key_file_set_string(key, "equaliser", "preset-name", entries[1].name);
    g_assert_true(g_key_file_save_to_file(key, path, &error));
    g_assert_true(geezer_config_load(&config, &error));
    g_assert_no_error(error);
    assert_equaliser(&config.equaliser, &(GeezerEqualiser){ .enabled = TRUE, .preset = GEEZER_EQ_CUSTOM,
                                                            .custom = {3, [9] = -2}, .custom_preamp_db = -2 });
    geezer_equaliser_assign(&eq, &(GeezerEqualiser){0});
    g_assert_null(eq.named);
    geezer_config_clear(&config);
}

static void test_named_invalid_entries(void)
{
    reset_home();
    const gchar *rows[][3] = {
        {"Straße", "1;2;3;4;5;6;7;8;9;0;", "-1.5"}, {"STRASSE", "0;0;0;0;0;0;0;0;0;0;", "-7"},
        {"WARM", NULL, "0"}, {"Bad\\q", NULL, "0"}, {"Bad curve", "1;2;3;", "0"},
        {"Out of range", "10;0;0;0;0;0;0;0;0;0;", "0"}, {"Bad preamp", NULL, "oops"},
        {"No preamp", NULL, NULL}, {"Good", NULL, "-12"}
    };
    g_autoptr(GString) file = g_string_new("[equaliser]\npreset=named\npreset-name=GOOD\n");
    for (guint i = 0; i < G_N_ELEMENTS(rows); ++i) {
        g_string_append_printf(file, "[equaliser-preset-%u]\nname=%s\nbands=%s\n", i + 1,
                               rows[i][0], rows[i][1] ? rows[i][1] : "0;0;0;0;0;0;0;0;0;0;");
        if (rows[i][2]) g_string_append_printf(file, "preamp-db=%s\n", rows[i][2]);
    }
    g_string_append_printf(file, "[equaliser-preset-%u]\nname=Overflow\nbands=0;0;0;0;0;0;0;0;0;0;\npreamp-db=0\n",
                           GEEZER_EQ_MAX_NAMED + 1);
    g_free(write_config(file->str));
    GeezerConfig config;
    geezer_config_init(&config);
    GError *error = NULL;
    g_assert_true(geezer_config_load(&config, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(geezer_equaliser_count(&config.equaliser), ==, GEEZER_EQ_COUNT + 2);
    g_assert_cmpuint(config.equaliser.preset, ==, GEEZER_EQ_COUNT + 1);
    g_assert_cmpfloat(geezer_equaliser_preamp(&config.equaliser), ==, -12);
    g_assert_cmpint(geezer_equaliser_find_name(&config.equaliser, "STRASSE"), ==, GEEZER_EQ_COUNT);
    g_assert_cmpfloat(geezer_equaliser_named(&config.equaliser, GEEZER_EQ_COUNT)->preamp_db, ==, -1.5);
    geezer_config_clear(&config);
}

static void test_named_limits(void)
{
    reset_home();
    g_autofree gchar *prefix = g_strnfill(GEEZER_EQ_NAME_BYTES - 2, 'x');
    g_autofree gchar *limit = g_strconcat(prefix, "é", NULL);
    g_autofree gchar *over = g_strconcat(limit, "x", NULL);
    const gchar *invalid[] = { NULL, "", " X", "X\u00a0", "\u00a0", "a\tb", "a\nb", "a\xc2\x85" "b", "\xff", over,
                               "FLAT", "Warm", "BRIGHT", "vOcAl ClArItY", "DEEP WARM", "Cuſtom" };
    for (guint i = 0; i < G_N_ELEMENTS(invalid); ++i) g_assert_false(geezer_equaliser_name_valid(invalid[i]));
    g_assert_true(geezer_equaliser_name_valid(limit));
    GeezerConfig config;
    geezer_config_init(&config);
    GError *error = NULL;
    GeezerEqualiser *eq = &config.equaliser;
    eq->named = g_array_new(FALSE, FALSE, sizeof(GeezerNamedPreset));
    for (guint i = 0; i < GEEZER_EQ_MAX_NAMED; ++i) {
        GeezerNamedPreset p = {0};
        if (i == 0) g_strlcpy(p.name, limit, sizeof p.name);
        else g_snprintf(p.name, sizeof p.name, "Preset %u", i);
        g_array_append_val(eq->named, p);
    }
    eq->preset = GEEZER_EQ_COUNT + GEEZER_EQ_MAX_NAMED - 1;
    g_assert_true(geezer_config_save(&config, &error));
    const GeezerNamedPreset extra = { .name = "One too many" };
    g_array_append_val(eq->named, extra);
    g_assert_false(geezer_config_save(&config, &error));
    g_assert_error(error, G_KEY_FILE_ERROR, G_KEY_FILE_ERROR_INVALID_VALUE);
    g_clear_error(&error);

    GeezerNamedPreset bad[] = { { .name = "pRESET 1" }, { .name = "Warm" }, { .name = "Too long" },
                                { .name = "Bad bands", .bands = {NAN} }, { .name = "Bad preamp", .preamp_db = -13 } };
    memset(bad[2].name, 'X', sizeof bad[2].name); /* No terminator in the fixed-size field. */
    g_array_set_size(eq->named, GEEZER_EQ_MAX_NAMED);
    for (guint i = 0; i < G_N_ELEMENTS(bad); ++i) {
        g_array_index(eq->named, GeezerNamedPreset, GEEZER_EQ_MAX_NAMED - 1) = bad[i];
        g_assert_false(geezer_config_save_preference(NULL, GEEZER_PREF_EQUALISER, 0, eq, &error));
        g_assert_error(error, G_KEY_FILE_ERROR, G_KEY_FILE_ERROR_INVALID_VALUE);
        g_clear_error(&error);
    }
    g_assert_true(geezer_config_load(&config, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(geezer_equaliser_count(eq), ==, GEEZER_EQ_COUNT + GEEZER_EQ_MAX_NAMED);
    g_assert_cmpuint(eq->preset, ==, geezer_equaliser_count(eq) - 1);
    g_assert_cmpint(geezer_equaliser_find_name(eq, limit), ==, GEEZER_EQ_COUNT);
    g_assert_cmpint(geezer_equaliser_find_name(eq, "One too many"), ==, -1);
    geezer_config_clear(&config);
}

static void test_invalid_is_transactional(void)
{
    reset_home();
    GError *error = NULL;
    GeezerConfig config;
    geezer_config_init(&config);
    g_free(config.arl); config.arl = g_strdup(token);
    config.disable_listening_history = TRUE;
    config.normalise_volume = TRUE;
    g_strlcpy(config.active_id, other.id, sizeof config.active_id);
    const gchar *invalid_account = "[account]\narl=private-token-CANARY\n";
    gchar *path = write_file(listener.id, invalid_account);
    g_assert_false(geezer_profile_load(listener.id, &config, &error));
    g_assert_error(error, G_KEY_FILE_ERROR, G_KEY_FILE_ERROR_INVALID_VALUE);
    g_assert_null(strstr(error->message, "CANARY"));
    g_clear_error(&error);
    g_assert_false(geezer_config_save_preference(listener.id, GEEZER_PREF_QUALITY, GEEZER_QUALITY_FLAC, NULL, &error));
    g_assert_error(error, G_KEY_FILE_ERROR, G_KEY_FILE_ERROR_INVALID_VALUE);
    g_assert_null(strstr(error->message, "CANARY"));
    g_clear_error(&error);
    g_assert_true(geezer_config_save_preference(listener.id, GEEZER_PREF_STYLE, GEEZER_COLOR_DARK, NULL, &error));
    g_autofree gchar *after = read_file(path);
    g_assert_cmpstr(after, ==, invalid_account);
    g_assert_true(g_file_set_contents(path, "arl=private-token-CANARY\n", -1, &error));
    g_assert_false(geezer_profile_load(listener.id, &config, &error));
    g_assert_error(error, G_KEY_FILE_ERROR, G_KEY_FILE_ERROR_PARSE);
    g_assert_null(strstr(error->message, "CANARY"));
    g_clear_error(&error);
    g_autofree gchar *bad = g_strdup_printf("[account]\narl=%s\n[playback]\nquality=UNKNOWN\n", other_token);
    g_assert_true(g_file_set_contents(path, bad, -1, &error));
    g_assert_false(geezer_profile_load(listener.id, &config, &error));
    g_assert_error(error, G_KEY_FILE_ERROR, G_KEY_FILE_ERROR_INVALID_VALUE);
    g_clear_error(&error);
    g_assert_cmpstr(config.quality, ==, "MP3_128");
    g_assert_cmpstr(config.arl, ==, token);
    g_assert_true(config.disable_listening_history);
    g_assert_true(config.normalise_volume);
    g_assert_cmpstr(config.active_id, ==, other.id);
    gchar *huge = g_malloc0(65538);
    memset(huge, 'a', 65537);
    g_assert_true(g_file_set_contents(path, huge, 65537, &error));
    g_assert_false(geezer_profile_load(listener.id, &config, &error));
    g_assert_error(error, G_FILE_ERROR, G_FILE_ERROR_INVAL);
    g_clear_error(&error);
    g_free(huge);
    g_free(path);
    g_autofree gchar *global = write_config("private-CANARY\n");
    g_assert_false(geezer_config_load(&config, &error));
    g_assert_error(error, G_KEY_FILE_ERROR, G_KEY_FILE_ERROR_PARSE);
    g_assert_null(strstr(error->message, "CANARY"));
    g_clear_error(&error);
    g_assert_cmpstr(config.active_id, ==, other.id);
    g_assert_false(geezer_config_select(NULL, &error));
    g_assert_error(error, G_KEY_FILE_ERROR, G_KEY_FILE_ERROR_PARSE);
    g_clear_error(&error);
    g_assert_false(geezer_config_save_preference(NULL, GEEZER_PREF_QUIT_ON_CLOSE, TRUE, NULL, &error));
    g_assert_error(error, G_KEY_FILE_ERROR, G_KEY_FILE_ERROR_PARSE);
    g_clear_error(&error);
    g_autofree gchar *untouched = read_file(global);
    g_assert_cmpstr(untouched, ==, "private-CANARY\n");
    geezer_config_clear(&config);
}


static void test_symlinks_and_invalid_home(void)
{
    reset_home();
    GError *error = NULL;
    GeezerConfig config;
    geezer_config_init(&config);
    gchar *path = write_config("[account]\nactive-id=\n");
    gchar *target = g_build_filename(test_home, "target", NULL);
    g_assert_true(g_file_set_contents(target, "untouched", -1, &error));
    g_assert_no_error(error);
    g_assert_cmpint(g_unlink(path), ==, 0);
    g_assert_cmpint(symlink(target, path), ==, 0);
    g_assert_false(geezer_config_load(&config, &error));
    g_clear_error(&error);
    g_assert_false(geezer_config_save(&config, &error));
    g_assert_error(error, G_FILE_ERROR, G_FILE_ERROR_INVAL);
    g_clear_error(&error);
    gchar *contents = NULL;
    g_assert_true(g_file_get_contents(target, &contents, NULL, &error));
    g_assert_cmpstr(contents, ==, "untouched");
    g_free(contents);
    g_assert_cmpint(g_unlink(path), ==, 0);
    g_assert_cmpint(mkfifo(path, 0600), ==, 0);
    g_assert_false(geezer_config_load(&config, &error));
    g_assert_error(error, G_FILE_ERROR, G_FILE_ERROR_INVAL);
    g_clear_error(&error);
    g_assert_false(geezer_config_save(&config, &error));
    g_assert_error(error, G_FILE_ERROR, G_FILE_ERROR_INVAL);
    g_clear_error(&error);
    g_unsetenv("HOME");
    g_assert_null(geezer_config_path(&error));
    g_assert_error(error, G_FILE_ERROR, G_FILE_ERROR_INVAL);
    g_clear_error(&error);
    g_setenv("HOME", "relative", TRUE);
    g_assert_null(geezer_config_path(&error));
    g_clear_error(&error);
    g_free(target); g_free(path);
    geezer_config_clear(&config);
}

static void test_token_validation(void)
{
    g_assert_false(geezer_config_valid_arl(NULL));
    g_assert_false(geezer_config_valid_arl(""));
    g_assert_false(geezer_config_valid_arl("small"));
    g_assert_false(geezer_config_valid_arl("0123456789abcdef0123456789abcdef;other=1"));
    g_assert_true(geezer_config_valid_arl(token));
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    gchar *original_home = g_strdup(g_getenv("HOME"));
    gchar *original_xdg = g_strdup(g_getenv("XDG_CONFIG_HOME"));
    gchar *original_arl = g_strdup(g_getenv("GEEZER_ARL"));
    g_test_add_func("/config/defaults", test_defaults);
    g_test_add_func("/config/xdg-config-home", test_config_home);
    g_test_add_func("/config/roundtrip-and-permissions", test_roundtrip_permissions);
    g_test_add_func("/config/profile-isolation", test_profile_isolation);
    g_test_add_func("/config/bad-ids", test_bad_ids);
    g_test_add_func("/config/profile-discovery", test_profile_discovery);
    g_test_add_func("/config/color-style-fallbacks", test_color_style_fallbacks);
    g_test_add_func("/config/save-color-style", test_save_color_style);
    g_test_add_func("/config/accent-color-fallbacks", test_accent_color_fallbacks);
    g_test_add_func("/config/save-accent-color", test_save_accent_color);
    g_test_add_func("/config/quit-on-close", test_quit_on_close);
    g_test_add_func("/config/send-listening-history", test_send_listening_history);
    g_test_add_func("/config/show-lyrics", test_show_lyrics);
    g_test_add_func("/config/queue-continuation", test_queue_continuation);
    g_test_add_func("/config/normalise-volume", test_normalise_volume);
    g_test_add_func("/config/equaliser-roundtrip", test_equaliser_roundtrip);
    g_test_add_func("/config/equaliser-fallbacks", test_equaliser_fallbacks);
    g_test_add_func("/config/equaliser-invalid-save", test_equaliser_invalid_save);
    g_test_add_func("/config/named-roundtrip", test_named_roundtrip);
    g_test_add_func("/config/named-invalid-entries", test_named_invalid_entries);
    g_test_add_func("/config/named-limits", test_named_limits);
    g_test_add_func("/config/invalid-transactional", test_invalid_is_transactional);

    g_test_add_func("/config/symlink-and-home", test_symlinks_and_invalid_home);
    g_test_add_func("/config/token-validation", test_token_validation);
    int result = g_test_run();
    if (test_home) { remove_tree(test_home); g_free(test_home); }
    if (original_home) g_setenv("HOME", original_home, TRUE); else g_unsetenv("HOME");
    if (original_xdg) g_setenv("XDG_CONFIG_HOME", original_xdg, TRUE); else g_unsetenv("XDG_CONFIG_HOME");
    if (original_arl) g_setenv("GEEZER_ARL", original_arl, TRUE); else g_unsetenv("GEEZER_ARL");
    g_free(original_home); g_free(original_xdg); g_free(original_arl);
    return result;
}
