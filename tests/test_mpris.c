#define _GNU_SOURCE
#include "mpris.h"
#include "identity.h"
#include <math.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define ROOT_INTERFACE "org.mpris.MediaPlayer2"
#define PLAYER_INTERFACE "org.mpris.MediaPlayer2.Player"
#define PROPERTIES "org.freedesktop.DBus.Properties"

typedef struct {
    GIOStream *stream;
    const char *guid;
    GDBusConnection *connection;
    GError *error;
} Server;

typedef struct {
    GDBusConnection *server, *client;
    GeezerMpris *mpris;
    GeezerMprisState state;
    char loop[16], last_command[32], track_path[64];
    guint command_count, open_count, seek_count, volume_count, loop_count;
    gint64 sought;
    gboolean past_end;
    char *opened;
    guint properties_count, seeked_count;
    GVariant *last_changes;
    gint64 seeked_position;
} Fixture;

static gpointer server_connect(gpointer data)
{
    Server *server = data;
    server->connection = g_dbus_connection_new_sync(server->stream, server->guid,
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_SERVER |
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_ALLOW_ANONYMOUS,
        NULL, NULL, &server->error);
    return NULL;
}

static GIOStream *stream_for_fd(int fd)
{
    GError *error = NULL;
    GSocket *socket = g_socket_new_from_fd(fd, &error);
    g_assert_no_error(error);
    g_assert_nonnull(socket);
    GIOStream *stream = G_IO_STREAM(g_socket_connection_factory_create_connection(socket));
    g_object_unref(socket);
    return stream;
}

static void snapshot(gpointer data, GeezerMprisState *state)
{
    *state = ((Fixture *)data)->state;
}

static void command(gpointer data, const char *method)
{
    Fixture *fixture = data;
    fixture->command_count++;
    g_strlcpy(fixture->last_command, method, sizeof fixture->last_command);
}

static void seek(gpointer data, gint64 position, gboolean past_end)
{
    Fixture *fixture = data;
    fixture->seek_count++;
    fixture->sought = position;
    fixture->past_end = past_end;
    if (!past_end) fixture->state.position_us = position;
}

static gboolean open_uri(gpointer data, const char *uri, GError **error)
{
    Fixture *fixture = data;
    fixture->open_count++;
    if (!g_str_has_prefix(uri, "https://www.deezer.com/track/")) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "Unsupported media");
        return FALSE;
    }
    g_free(fixture->opened);
    fixture->opened = g_strdup(uri);
    return TRUE;
}

static void volume(gpointer data, double value)
{
    Fixture *fixture = data;
    fixture->volume_count++;
    fixture->state.volume = value;
}

static void loop(gpointer data, const char *value)
{
    Fixture *fixture = data;
    fixture->loop_count++;
    g_strlcpy(fixture->loop, value, sizeof fixture->loop);
    fixture->state.loop = fixture->loop;
}

static void shuffle(gpointer data, gboolean value)
{
    Fixture *fixture = data;
    fixture->state.shuffle = value;
}

static void setup(Fixture *fixture, gconstpointer user_data)
{
    (void)user_data;
    int pair[2];
    g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair), ==, 0);
    char *guid = g_dbus_generate_guid();
    Server server = {.stream = stream_for_fd(pair[0]), .guid = guid};
    GIOStream *client_stream = stream_for_fd(pair[1]);
    GThread *thread = g_thread_new("mpris-peer", server_connect, &server);
    GError *error = NULL;
    fixture->client = g_dbus_connection_new_sync(client_stream, NULL,
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT, NULL, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(fixture->client);
    g_thread_join(thread);
    g_assert_no_error(server.error);
    g_assert_nonnull(server.connection);
    fixture->server = server.connection;
    g_object_unref(client_stream);
    g_object_unref(server.stream);
    g_free(guid);
    g_dbus_connection_set_exit_on_close(fixture->server, FALSE);
    g_dbus_connection_set_exit_on_close(fixture->client, FALSE);
    g_strlcpy(fixture->loop, "None", sizeof fixture->loop);
    g_strlcpy(fixture->track_path, GEEZER_APP_PATH "/track/s7_t1", sizeof fixture->track_path);
    fixture->state = (GeezerMprisState) {
        .status = "Playing", .loop = fixture->loop,
        .can_next = TRUE, .can_previous = TRUE, .can_play = TRUE,
        .can_pause = TRUE, .can_seek = TRUE,
        .position_us = 12000000, .length_us = 180000000, .volume = 0.5,
        .track_path = fixture->track_path, .track_id = "1",
        .title = "Test track", .artist = "Café artist", .album = "Test album",
        .art_uri = "https://cdn-images.dzcdn.net/images/cover/test/128x128.jpg"
    };
    static const GeezerMprisOps ops = {
        .snapshot = snapshot, .command = command, .seek = seek, .open_uri = open_uri,
        .set_volume = volume, .set_loop = loop, .set_shuffle = shuffle
    };
    fixture->mpris = geezer_mpris_new(fixture->server, &ops, fixture, FALSE, &error);
    g_assert_no_error(error);
    g_assert_nonnull(fixture->mpris);
}

static void teardown(Fixture *fixture, gconstpointer user_data)
{
    (void)user_data;
    geezer_mpris_free(fixture->mpris);
    g_dbus_connection_close_sync(fixture->client, NULL, NULL);
    g_dbus_connection_close_sync(fixture->server, NULL, NULL);
    g_object_unref(fixture->client);
    g_object_unref(fixture->server);
    g_clear_pointer(&fixture->last_changes, g_variant_unref);
    g_free(fixture->opened);
    while (g_main_context_iteration(NULL, FALSE)) {}
}

typedef struct {
    GMainLoop *loop;
    GVariant *result;
    GError *error;
} Reply;

static void replied(GObject *source, GAsyncResult *result, gpointer data)
{
    Reply *reply = data;
    reply->result = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &reply->error);
    g_main_loop_quit(reply->loop);
}

static GVariant *call(Fixture *fixture, const char *interface, const char *method,
                      GVariant *parameters, gboolean expect_success)
{
    Reply reply = {.loop = g_main_loop_new(NULL, FALSE)};
    g_dbus_connection_call(fixture->client, NULL, GEEZER_MPRIS_PATH, interface, method,
        parameters, NULL, G_DBUS_CALL_FLAGS_NONE, 3000, NULL, replied, &reply);
    g_main_loop_run(reply.loop);
    g_main_loop_unref(reply.loop);
    if (expect_success) {
        g_assert_no_error(reply.error);
        g_assert_nonnull(reply.result);
    } else {
        g_assert_nonnull(reply.error);
        g_assert_true(g_dbus_error_is_remote_error(reply.error));
        g_assert_null(reply.result);
        g_clear_error(&reply.error);
    }
    return reply.result;
}

static void invoke(Fixture *fixture, const char *interface, const char *method,
                    GVariant *parameters, gboolean success)
{
    GVariant *reply = call(fixture, interface, method, parameters, success);
    if (reply) g_variant_unref(reply);
}

static GVariant *get(Fixture *fixture, const char *interface, const char *name)
{
    GVariant *reply = call(fixture, PROPERTIES, "Get", g_variant_new("(ss)", interface, name), TRUE);
    GVariant *value;
    g_variant_get(reply, "(v)", &value);
    g_variant_unref(reply);
    return value;
}

static void set(Fixture *fixture, const char *interface, const char *name,
                GVariant *value, gboolean success)
{
    invoke(fixture, PROPERTIES, "Set", g_variant_new("(ssv)", interface, name, value), success);
}

static void test_metadata(Fixture *fixture, gconstpointer data)
{
    (void)data;
    GVariant *value = get(fixture, ROOT_INTERFACE, "Identity");
    g_assert_cmpstr(g_variant_get_string(value, NULL), ==, "Geezer");
    g_variant_unref(value);
    value = get(fixture, ROOT_INTERFACE, "DesktopEntry");
    g_assert_cmpstr(g_variant_get_string(value, NULL), ==, "io.github.coxackie.Geezer");
    g_variant_unref(value);
    value = get(fixture, ROOT_INTERFACE, "CanRaise");
    g_assert_true(g_variant_get_boolean(value));
    g_variant_unref(value);
    value = get(fixture, ROOT_INTERFACE, "SupportedUriSchemes");
    g_autoptr(GVariant) expected = g_variant_new_strv((const char *[]){"https"}, 1);
    g_assert_cmpvariant(value, expected);
    g_variant_unref(value);
    value = get(fixture, ROOT_INTERFACE, "SupportedMimeTypes");
    g_assert_cmpuint(g_variant_n_children(value), ==, 0);
    g_variant_unref(value);
    value = get(fixture, PLAYER_INTERFACE, "Position");
    g_assert_cmpint(g_variant_get_int64(value), ==, 12000000);
    g_variant_unref(value);
    value = get(fixture, PLAYER_INTERFACE, "Metadata");
    const char *uri, *track, *title;
    gint64 length;
    g_assert_true(g_variant_lookup(value, "mpris:trackid", "&o", &track));
    g_assert_true(g_variant_lookup(value, "mpris:length", "x", &length));
    g_assert_true(g_variant_lookup(value, "xesam:url", "&s", &uri));
    g_assert_true(g_variant_lookup(value, "xesam:title", "&s", &title));
    g_assert_cmpstr(track, ==, fixture->state.track_path);
    g_assert_cmpstr(uri, ==, "https://www.deezer.com/track/1");
    g_assert_cmpstr(title, ==, "Test track");
    g_assert_cmpint(length, ==, 180000000);
    g_assert_cmpuint(g_variant_n_children(value), ==, 7);
    g_assert_null(g_variant_lookup_value(value, "arl", NULL));
    g_assert_null(g_variant_lookup_value(value, "media_uri", NULL));
    g_variant_unref(value);
    fixture->state.title = "Track \xff";
    fixture->state.artist = "Artist \xfe";
    value = get(fixture, PLAYER_INTERFACE, "Metadata");
    g_assert_true(g_variant_lookup(value, "xesam:title", "&s", &title));
    g_assert_cmpstr(title, ==, "Track \xef\xbf\xbd");
    gchar **artists;
    g_assert_true(g_variant_lookup(value, "xesam:artist", "^as", &artists));
    g_assert_cmpstr(artists[0], ==, "Artist \xef\xbf\xbd");
    g_assert_null(artists[1]);
    g_strfreev(artists);
    g_variant_unref(value);
    fixture->state.track_path = NULL;
    value = get(fixture, PLAYER_INTERFACE, "Metadata");
    g_assert_cmpuint(g_variant_n_children(value), ==, 0);
    g_variant_unref(value);
}

static void test_catalogue_id(Fixture *fixture, gconstpointer data)
{
    (void)data;
    const char *invalid[] = {NULL, "", "0", "000", "+1", "-1", " 1", "1\n", "１２", "1/2", "1?x",
                             "https://example.org/1", "123456789012345678901234567890123"};
    for (guint i = 0; i < G_N_ELEMENTS(invalid); ++i) {
        fixture->state.track_id = invalid[i];
        g_autoptr(GVariant) metadata = get(fixture, PLAYER_INTERFACE, "Metadata");
        const char *path;
        g_assert_true(g_variant_lookup(metadata, "mpris:trackid", "&o", &path));
        g_assert_cmpstr(path, ==, fixture->track_path);
        g_assert_null(g_variant_lookup_value(metadata, "xesam:url", NULL));
    }
    fixture->state.track_id = "00123456789012345678901234567890";
    g_autoptr(GVariant) metadata = get(fixture, PLAYER_INTERFACE, "Metadata");
    const char *url;
    g_assert_true(g_variant_lookup(metadata, "xesam:url", "&s", &url));
    g_assert_cmpstr(url, ==, "https://www.deezer.com/track/00123456789012345678901234567890");
}

static void test_boundaries(Fixture *fixture, gconstpointer data)
{
    (void)data;
    fixture->state.can_previous = FALSE;
    fixture->state.can_next = FALSE;
    invoke(fixture, PLAYER_INTERFACE, "Previous", NULL, TRUE);
    invoke(fixture, PLAYER_INTERFACE, "Next", NULL, TRUE);
    g_assert_cmpuint(fixture->command_count, ==, 0);
    GVariant *value = get(fixture, PLAYER_INTERFACE, "CanGoPrevious");
    g_assert_false(g_variant_get_boolean(value));
    g_variant_unref(value);
    fixture->state.can_next = TRUE;
    invoke(fixture, PLAYER_INTERFACE, "Next", NULL, TRUE);
    g_assert_cmpuint(fixture->command_count, ==, 1);
    g_assert_cmpstr(fixture->last_command, ==, "Next");
    fixture->state.can_play = FALSE;
    fixture->state.can_pause = FALSE;
    fixture->state.can_seek = FALSE;
    fixture->state.track_path = NULL;
    invoke(fixture, PLAYER_INTERFACE, "Play", NULL, TRUE);
    invoke(fixture, PLAYER_INTERFACE, "Pause", NULL, TRUE);
    invoke(fixture, PLAYER_INTERFACE, "Seek", g_variant_new("(x)", (gint64)1), TRUE);
    g_assert_cmpuint(fixture->command_count, ==, 1);
    g_assert_cmpuint(fixture->seek_count, ==, 0);
}

static void test_seeking(Fixture *fixture, gconstpointer data)
{
    (void)data;
    invoke(fixture, PLAYER_INTERFACE, "Seek", g_variant_new("(x)", (gint64)5000000), TRUE);
    g_assert_cmpint(fixture->sought, ==, 17000000);
    invoke(fixture, PLAYER_INTERFACE, "Seek", g_variant_new("(x)", G_MININT64), TRUE);
    g_assert_cmpint(fixture->sought, ==, 0);
    invoke(fixture, PLAYER_INTERFACE, "SetPosition",
        g_variant_new("(ox)", GEEZER_APP_PATH "/track/stale", (gint64)2000000), TRUE);
    g_assert_cmpuint(fixture->seek_count, ==, 2);
    invoke(fixture, PLAYER_INTERFACE, "SetPosition",
        g_variant_new("(ox)", fixture->state.track_path, (gint64)2500123), TRUE);
    g_assert_cmpint(fixture->sought, ==, 2500123);
    invoke(fixture, PLAYER_INTERFACE, "SetPosition",
        g_variant_new("(ox)", fixture->state.track_path, (gint64)-1), TRUE);
    invoke(fixture, PLAYER_INTERFACE, "SetPosition",
        g_variant_new("(ox)", fixture->state.track_path, fixture->state.length_us), TRUE);
    g_assert_cmpuint(fixture->seek_count, ==, 3);
    g_assert_false(fixture->past_end);
    /* Unlike a standalone Next, this is still bound to the sampled track. */
    invoke(fixture, PLAYER_INTERFACE, "Seek", g_variant_new("(x)", G_MAXINT64), TRUE);
    g_assert_cmpuint(fixture->command_count, ==, 0);
    g_assert_cmpuint(fixture->seek_count, ==, 4);
    g_assert_true(fixture->past_end);
    g_assert_cmpint(fixture->sought, ==, G_MAXINT64);
    fixture->state.can_next = FALSE;
    invoke(fixture, PLAYER_INTERFACE, "Seek", g_variant_new("(x)", G_MAXINT64), TRUE);
    g_assert_cmpuint(fixture->seek_count, ==, 4);
    g_assert_cmpuint(fixture->command_count, ==, 0);
}

static void test_seek_unknown_length(Fixture *fixture, gconstpointer data)
{
    (void)data;
    for (gint64 length = -1; length <= 0; ++length) {
        fixture->state.length_us = length;
        fixture->state.position_us = 1000000;
        invoke(fixture, PLAYER_INTERFACE, "Seek", g_variant_new("(x)", (gint64)500000), TRUE);
        g_assert_cmpuint(fixture->command_count, ==, 0);
        g_assert_false(fixture->past_end);
        g_assert_cmpint(fixture->sought, ==, 1500000);
        invoke(fixture, PLAYER_INTERFACE, "SetPosition",
            g_variant_new("(ox)", GEEZER_APP_PATH "/track/stale", (gint64)2000000), TRUE);
        g_assert_cmpint(fixture->sought, ==, 1500000);
        invoke(fixture, PLAYER_INTERFACE, "SetPosition",
            g_variant_new("(ox)", fixture->state.track_path, (gint64)3000000), TRUE);
        g_assert_cmpint(fixture->sought, ==, 3000000);
        g_autoptr(GVariant) metadata = get(fixture, PLAYER_INTERFACE, "Metadata");
        g_assert_null(g_variant_lookup_value(metadata, "mpris:length", NULL));
    }
}

static void test_properties(Fixture *fixture, gconstpointer data)
{
    (void)data;
    set(fixture, PLAYER_INTERFACE, "Volume", g_variant_new_double(2.0), TRUE);
    g_assert_cmpfloat(fixture->state.volume, ==, 1.0);
    set(fixture, PLAYER_INTERFACE, "Volume", g_variant_new_double(-1.0), TRUE);
    g_assert_cmpfloat(fixture->state.volume, ==, 0.0);
    set(fixture, PLAYER_INTERFACE, "Volume", g_variant_new_double(NAN), FALSE);
    g_assert_cmpuint(fixture->volume_count, ==, 2);
    set(fixture, PLAYER_INTERFACE, "Shuffle", g_variant_new_boolean(TRUE), TRUE);
    g_assert_true(fixture->state.shuffle);
    set(fixture, PLAYER_INTERFACE, "LoopStatus", g_variant_new_string("Playlist"), TRUE);
    g_assert_cmpstr(fixture->state.loop, ==, "Playlist");
    set(fixture, PLAYER_INTERFACE, "LoopStatus", g_variant_new_string("invalid"), FALSE);
    g_assert_cmpuint(fixture->loop_count, ==, 1);
    set(fixture, PLAYER_INTERFACE, "Rate", g_variant_new_double(1.0), TRUE);
    set(fixture, PLAYER_INTERFACE, "Rate", g_variant_new_double(2.0), FALSE);
    set(fixture, ROOT_INTERFACE, "Fullscreen", g_variant_new_boolean(TRUE), FALSE);
    set(fixture, PLAYER_INTERFACE, "Position", g_variant_new_int64(0), FALSE);
    set(fixture, PLAYER_INTERFACE, "Unknown", g_variant_new_boolean(TRUE), FALSE);
    invoke(fixture, PLAYER_INTERFACE, "Unknown", NULL, FALSE);
}

static void test_commands(Fixture *fixture, gconstpointer data)
{
    (void)data;
    const char *methods[] = {"Play", "Pause", "PlayPause", "Stop"};
    for (guint i = 0; i < G_N_ELEMENTS(methods); i++) {
        invoke(fixture, PLAYER_INTERFACE, methods[i], NULL, TRUE);
        g_assert_cmpstr(fixture->last_command, ==, methods[i]);
    }
    fixture->state.status = "Stopped";
    invoke(fixture, PLAYER_INTERFACE, "Stop", NULL, TRUE);
    g_assert_cmpuint(fixture->command_count, ==, G_N_ELEMENTS(methods));
    invoke(fixture, ROOT_INTERFACE, "Raise", NULL, TRUE);
    g_assert_cmpstr(fixture->last_command, ==, "Raise");
    invoke(fixture, ROOT_INTERFACE, "Quit", NULL, TRUE);
    g_assert_cmpstr(fixture->last_command, ==, "Quit");
    g_assert_cmpuint(fixture->command_count, ==, 6);
}

static void test_open_uri(Fixture *fixture, gconstpointer data)
{
    (void)data;
    const char *unsupported[] = {"file:///tmp/song.mp3", "/track/42", "http://www.deezer.com/track/42"};
    for (guint i = 0; i < G_N_ELEMENTS(unsupported); i++)
        invoke(fixture, PLAYER_INTERFACE, "OpenUri", g_variant_new("(s)", unsupported[i]), FALSE);
    g_assert_cmpuint(fixture->open_count, ==, 0);

    /* HTTPS is advertised, but the controller decides which links are playable. */
    invoke(fixture, PLAYER_INTERFACE, "OpenUri", g_variant_new("(s)", "https://example.org/track/42"), FALSE);
    g_assert_cmpuint(fixture->open_count, ==, 1);
    g_assert_null(fixture->opened);
    const char *track = "https://www.deezer.com/track/42";
    invoke(fixture, PLAYER_INTERFACE, "OpenUri", g_variant_new("(s)", track), TRUE);
    g_assert_cmpstr(fixture->opened, ==, track);
}

static void properties_signal(GDBusConnection *connection, const char *sender,
                              const char *path, const char *interface,
                              const char *signal, GVariant *parameters, gpointer data)
{
    (void)connection; (void)sender; (void)path; (void)interface; (void)signal;
    Fixture *fixture = data;
    const char *changed_interface;
    GVariant *changed, *invalidated;
    g_variant_get(parameters, "(&s@a{sv}@as)", &changed_interface, &changed, &invalidated);
    g_assert_cmpstr(changed_interface, ==, PLAYER_INTERFACE);
    g_assert_cmpuint(g_variant_n_children(invalidated), ==, 0);
    g_variant_unref(invalidated);
    g_clear_pointer(&fixture->last_changes, g_variant_unref);
    fixture->last_changes = changed;
    fixture->properties_count++;
}

static void seeked_signal(GDBusConnection *connection, const char *sender,
                         const char *path, const char *interface,
                         const char *signal, GVariant *parameters, gpointer data)
{
    (void)connection; (void)sender; (void)path; (void)interface; (void)signal;
    Fixture *fixture = data;
    g_variant_get(parameters, "(x)", &fixture->seeked_position);
    fixture->seeked_count++;
}

static void barrier(Fixture *fixture)
{
    GVariant *value = get(fixture, PLAYER_INTERFACE, "Position");
    g_assert_cmpint(g_variant_get_int64(value), ==, fixture->state.position_us);
    g_variant_unref(value);
    while (g_main_context_iteration(NULL, FALSE)) {}
}

static void test_signals(Fixture *fixture, gconstpointer data)
{
    (void)data;
    guint changes_id = g_dbus_connection_signal_subscribe(fixture->client, NULL,
        PROPERTIES, "PropertiesChanged", GEEZER_MPRIS_PATH, NULL,
        G_DBUS_SIGNAL_FLAGS_NONE, properties_signal, fixture, NULL);
    guint seeked_id = g_dbus_connection_signal_subscribe(fixture->client, NULL,
        PLAYER_INTERFACE, "Seeked", GEEZER_MPRIS_PATH, NULL,
        G_DBUS_SIGNAL_FLAGS_NONE, seeked_signal, fixture, NULL);
    geezer_mpris_changed(fixture->mpris);
    barrier(fixture);
    g_assert_cmpuint(fixture->properties_count, ==, 0);
    fixture->state.volume = 0.75;
    geezer_mpris_changed(fixture->mpris);
    barrier(fixture);
    g_assert_cmpuint(fixture->properties_count, ==, 1);
    g_assert_cmpuint(g_variant_n_children(fixture->last_changes), ==, 1);
    double value;
    g_assert_true(g_variant_lookup(fixture->last_changes, "Volume", "d", &value));
    g_assert_cmpfloat(value, ==, 0.75);
    for (guint i = 0; i < 100; ++i) {
        fixture->state.position_us += 100000;
        geezer_mpris_changed(fixture->mpris);
    }
    barrier(fixture);
    g_assert_cmpuint(fixture->properties_count, ==, 1);
    g_assert_cmpuint(fixture->seeked_count, ==, 0);
    geezer_mpris_seeked(fixture->mpris, 20123456);
    barrier(fixture);
    g_assert_cmpuint(fixture->properties_count, ==, 1);
    g_assert_cmpuint(fixture->seeked_count, ==, 1);
    g_assert_cmpint(fixture->seeked_position, ==, 20123456);
    char *title = g_strdup("A different title");
    fixture->state.title = title;
    geezer_mpris_changed(fixture->mpris);
    g_free(title);
    fixture->state.title = "A different title";
    geezer_mpris_changed(fixture->mpris);
    barrier(fixture);
    g_assert_cmpuint(fixture->properties_count, ==, 2);
    g_assert_cmpuint(g_variant_n_children(fixture->last_changes), ==, 1);
    GVariant *metadata = g_variant_lookup_value(fixture->last_changes, "Metadata", G_VARIANT_TYPE_VARDICT);
    g_assert_nonnull(metadata);
    g_variant_unref(metadata);

    fixture->state.status = "Paused";
    set(fixture, PLAYER_INTERFACE, "LoopStatus", g_variant_new_string("Track"), TRUE);
    fixture->state.can_next = FALSE;
    fixture->state.shuffle = TRUE;
    geezer_mpris_changed(fixture->mpris);
    geezer_mpris_changed(fixture->mpris);
    barrier(fixture);
    g_assert_cmpuint(fixture->properties_count, ==, 3);
    g_assert_cmpuint(g_variant_n_children(fixture->last_changes), ==, 4);
    const char *text;
    gboolean flag;
    g_assert_true(g_variant_lookup(fixture->last_changes, "PlaybackStatus", "&s", &text));
    g_assert_cmpstr(text, ==, "Paused");
    g_assert_true(g_variant_lookup(fixture->last_changes, "LoopStatus", "&s", &text));
    g_assert_cmpstr(text, ==, "Track");
    g_assert_true(g_variant_lookup(fixture->last_changes, "CanGoNext", "b", &flag));
    g_assert_false(flag);
    g_assert_true(g_variant_lookup(fixture->last_changes, "Shuffle", "b", &flag));
    g_assert_true(flag);
    g_dbus_connection_signal_unsubscribe(fixture->client, changes_id);
    g_dbus_connection_signal_unsubscribe(fixture->client, seeked_id);
}

static GVariant *changed_metadata(Fixture *fixture, guint count)
{
    geezer_mpris_changed(fixture->mpris);
    barrier(fixture);
    g_assert_cmpuint(fixture->properties_count, ==, count);
    g_assert_cmpuint(g_variant_n_children(fixture->last_changes), ==, 1);
    GVariant *metadata = g_variant_lookup_value(fixture->last_changes, "Metadata", G_VARIANT_TYPE_VARDICT);
    g_assert_nonnull(metadata);
    return metadata;
}

static void test_occurrences(Fixture *fixture, gconstpointer data)
{
    (void)data;
    guint changes_id = g_dbus_connection_signal_subscribe(fixture->client, NULL,
        PROPERTIES, "PropertiesChanged", GEEZER_MPRIS_PATH, NULL,
        G_DBUS_SIGNAL_FLAGS_NONE, properties_signal, fixture, NULL);
    /* Like the application, reuse one path buffer for two plays of the same song. */
    g_strlcpy(fixture->track_path, GEEZER_APP_PATH "/track/s7_t2", sizeof fixture->track_path);
    GVariant *metadata = changed_metadata(fixture, 1);
    const char *path, *url;
    g_assert_true(g_variant_lookup(metadata, "mpris:trackid", "&o", &path));
    g_assert_cmpstr(path, ==, "/io/github/coxackie/Geezer/track/s7_t2");
    g_assert_true(g_variant_lookup(metadata, "xesam:url", "&s", &url));
    g_assert_cmpstr(url, ==, "https://www.deezer.com/track/1");
    g_variant_unref(metadata);
    invoke(fixture, PLAYER_INTERFACE, "SetPosition",
           g_variant_new("(ox)", GEEZER_APP_PATH "/track/s7_t1", (gint64)1), TRUE);
    g_assert_cmpuint(fixture->seek_count, ==, 0);

    fixture->state.length_us = -1;
    metadata = changed_metadata(fixture, 2);
    g_assert_null(g_variant_lookup_value(metadata, "mpris:length", NULL));
    g_variant_unref(metadata);
    fixture->state.length_us = 123456789;
    metadata = changed_metadata(fixture, 3);
    gint64 length;
    g_assert_true(g_variant_lookup(metadata, "mpris:length", "x", &length));
    g_assert_cmpint(length, ==, fixture->state.length_us);
    g_variant_unref(metadata);

    fixture->state.track_id = "bad";
    metadata = changed_metadata(fixture, 4);
    g_assert_null(g_variant_lookup_value(metadata, "xesam:url", NULL));
    g_variant_unref(metadata);
    fixture->state.track_id = NULL;
    geezer_mpris_changed(fixture->mpris);
    barrier(fixture);
    g_assert_cmpuint(fixture->properties_count, ==, 4);
    g_dbus_connection_signal_unsubscribe(fixture->client, changes_id);
}

static void test_artwork_publication(Fixture *fixture, gconstpointer data)
{
    (void)data;
    guint changes_id = g_dbus_connection_signal_subscribe(fixture->client, NULL,
        PROPERTIES, "PropertiesChanged", GEEZER_MPRIS_PATH, NULL,
        G_DBUS_SIGNAL_FLAGS_NONE, properties_signal, fixture, NULL);
    const gchar *local_uri = "file:///tmp/geezer-media-cover-0123456789abcdef.png";
    fixture->state.art_uri = local_uri;
    GVariant *metadata = changed_metadata(fixture, 1);
    const gchar *uri = NULL, *track = NULL;
    g_assert_true(g_variant_lookup(metadata, "mpris:artUrl", "&s", &uri));
    g_assert_cmpstr(uri, ==, local_uri);
    g_assert_true(g_variant_lookup(metadata, "mpris:trackid", "&o", &track));
    g_assert_cmpstr(track, ==, fixture->state.track_path);
    g_assert_true(g_variant_lookup(metadata, "xesam:url", "&s", &uri));
    g_assert_cmpstr(uri, ==, "https://www.deezer.com/track/1");
    g_variant_unref(metadata);

    /* Progress and repeated publication of the same prepared cover must not
     * make the Shell reload unchanged metadata. */
    fixture->state.position_us += G_USEC_PER_SEC;
    geezer_mpris_changed(fixture->mpris);
    barrier(fixture);
    g_assert_cmpuint(fixture->properties_count, ==, 1);
    GVariant *value = get(fixture, PLAYER_INTERFACE, "Metadata");
    g_assert_true(g_variant_lookup(value, "mpris:artUrl", "&s", &uri));
    g_assert_cmpstr(uri, ==, local_uri);
    g_variant_unref(value);

    fixture->state.art_uri = NULL;
    metadata = changed_metadata(fixture, 2);
    g_assert_null(g_variant_lookup_value(metadata, "mpris:artUrl", NULL));
    g_variant_unref(metadata);
    g_dbus_connection_signal_unsubscribe(fixture->client, changes_id);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add("/mpris/metadata", Fixture, NULL, setup, test_metadata, teardown);
    g_test_add("/mpris/catalogue-id", Fixture, NULL, setup, test_catalogue_id, teardown);
    g_test_add("/mpris/occurrences", Fixture, NULL, setup, test_occurrences, teardown);
    g_test_add("/mpris/artwork-publication", Fixture, NULL, setup, test_artwork_publication, teardown);
    g_test_add("/mpris/boundaries", Fixture, NULL, setup, test_boundaries, teardown);
    g_test_add("/mpris/seeking", Fixture, NULL, setup, test_seeking, teardown);
    g_test_add("/mpris/seek-unknown-length", Fixture, NULL, setup, test_seek_unknown_length, teardown);
    g_test_add("/mpris/properties", Fixture, NULL, setup, test_properties, teardown);
    g_test_add("/mpris/commands", Fixture, NULL, setup, test_commands, teardown);
    g_test_add("/mpris/open-uri", Fixture, NULL, setup, test_open_uri, teardown);
    g_test_add("/mpris/signals", Fixture, NULL, setup, test_signals, teardown);
    return g_test_run();
}
