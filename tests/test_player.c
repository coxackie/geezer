#include "player.h"
#include "equaliser_response.h"
#include "test_helpers.h"

#include <glib/gstdio.h>
#include <gst/gst.h>
#include <gst/base/gstbasesrc.h>
#include <gst/base/gstbasetransform.h>
#include <curl/curl.h>
#include <math.h>
#include <string.h>
#include "audio_fixture.h"

typedef struct {
    GThread *owner;
    guint errors, ended, seeks;
    gchar *last_error;
} Events;

static void changed(GeezerPlayer *player, Events *events)
{
    (void)player;
    g_assert_true(g_thread_self() == events->owner);
}

static void failed(GeezerPlayer *player, const gchar *message, Events *events)
{
    (void)player;
    g_assert_true(g_thread_self() == events->owner);
    events->errors++;
    g_free(events->last_error); events->last_error = g_strdup(message);
}

static void ended(GeezerPlayer *player, Events *events)
{
    (void)player;
    g_assert_true(g_thread_self() == events->owner);
    events->ended++;
}

static void seeked(GeezerPlayer *player, gint64 position, Events *events)
{
    (void)player;
    g_assert_true(g_thread_self() == events->owner);
    g_assert_cmpint(position, >=, 0);
    events->seeks++;
}


static void put16(guint8 *p, guint16 value)
{
    p[0] = value & 255; p[1] = value >> 8;
}

static void put32(guint8 *p, guint32 value)
{
    for (guint i = 0; i < 4; ++i) p[i] = (value >> (8 * i)) & 255;
}

static gchar *make_wav_rate(const gchar *directory, const gchar *name, guint seconds,
                           guint rate)
{
    const guint bytes = seconds * rate * 2;
    guint8 *wave = g_malloc0(44 + bytes);
    memcpy(wave, "RIFF", 4); put32(wave + 4, bytes + 36);
    memcpy(wave + 8, "WAVEfmt ", 8); put32(wave + 16, 16);
    put16(wave + 20, 1); put16(wave + 22, 1);
    put32(wave + 24, rate); put32(wave + 28, rate * 2);
    put16(wave + 32, 2); put16(wave + 34, 16);
    memcpy(wave + 36, "data", 4); put32(wave + 40, bytes);
    gchar *path = g_build_filename(directory, name, NULL);
    GError *error = NULL;
    g_assert_true(g_file_set_contents(path, (gchar *)wave, 44 + bytes, &error));
    g_assert_no_error(error);
    g_free(wave);
    return path;
}

static gchar *make_wav(const gchar *directory, const gchar *name, guint seconds)
{ return make_wav_rate(directory, name, seconds, 16000); }

static GeezerPlayer *new_player(Events *events)
{
    GError *error = NULL;
    GeezerPlayer *player = geezer_player_new(TRUE, &error);
    g_assert_no_error(error); g_assert_nonnull(player);
    events->owner = g_thread_self();
    g_signal_connect(player, "changed", G_CALLBACK(changed), events);
    g_signal_connect(player, "error", G_CALLBACK(failed), events);
    g_signal_connect(player, "end-of-stream", G_CALLBACK(ended), events);
    g_signal_connect(player, "seeked", G_CALLBACK(seeked), events);
    return player;
}

static GstElement *player_pipeline_ref(GeezerPlayer *player)
{
    GstObject *object = GST_OBJECT(geezer_player_test_audio_sink_ref(player));
    GstObject *parent;
    while ((parent = gst_object_get_parent(object))) {
        gst_object_unref(object);
        object = parent;
    }
    g_assert_true(GST_IS_PIPELINE(object));
    return GST_ELEMENT(object);
}

static void wait_ready(GeezerPlayer *player, Events *events)
{
    for (guint i = 0; i < 500 && (geezer_player_get_loading(player) ||
         geezer_player_get_duration(player) <= 0); ++i) {
        pump(10);
        if (events->errors) g_error("Player error: %s", events->last_error);
    }
    g_assert_false(geezer_player_get_loading(player));
    g_assert_cmpint(geezer_player_get_duration(player), >, 0);
    g_assert_cmpuint(events->errors, ==, 0);
}

static void test_transport(void)
{
    GError *error = NULL;
    gchar *directory = g_dir_make_tmp("geezer-player-XXXXXX", &error);
    g_assert_no_error(error);
    gchar *path = make_wav(directory, "transport.wav", 4);
    gchar *uri = g_filename_to_uri(path, NULL, &error);
    g_assert_no_error(error);
    Events events = {0};
    GeezerPlayer *player = new_player(&events);
    g_assert_cmpint(geezer_player_get_state(player), ==, GEEZER_PLAYER_STOPPED);
    g_assert_true(geezer_player_load_at(player, uri, NULL, NULL, 0, 0, FALSE, &error));
    g_assert_no_error(error);
    wait_ready(player, &events);
    g_assert_true(geezer_player_get_seekable(player));
    g_assert_cmpint(geezer_player_get_duration(player), ==, 4 * G_USEC_PER_SEC);
    pump(350);
    g_assert_cmpint(geezer_player_get_position(player), >, 0);
    geezer_player_pause(player);
    pump(300);
    gint64 paused = geezer_player_get_position(player);
    pump(300);
    g_assert_cmpint(geezer_player_get_state(player), ==, GEEZER_PLAYER_PAUSED);
    g_assert_cmpint(llabs(geezer_player_get_position(player) - paused), <, 50000);
    geezer_player_seek(player, 2 * G_USEC_PER_SEC);
    for (guint i = 0; i < 300 && !events.seeks; ++i) pump(10);
    g_assert_cmpuint(events.seeks, ==, 1);
    g_assert_cmpint(llabs(geezer_player_get_position(player) - 2 * G_USEC_PER_SEC), <, 100000);
    geezer_player_set_volume(player, 0.4);
    g_assert_cmpfloat(geezer_player_get_volume(player), ==, 0.4);
    geezer_player_play(player);
    pump(350);
    g_assert_cmpint(geezer_player_get_position(player), >, 2 * G_USEC_PER_SEC);
    geezer_player_stop(player);
    pump(100);
    g_assert_cmpint(geezer_player_get_state(player), ==, GEEZER_PLAYER_STOPPED);
    g_assert_cmpint(geezer_player_get_position(player), ==, 0);
    g_assert_cmpuint(events.ended, ==, 0);
    g_assert_cmpuint(events.errors, ==, 0);
    /* Stop followed by Play restarts the selected source from its beginning. */
    geezer_player_play(player);
    pump(350);
    g_assert_cmpint(geezer_player_get_position(player), >, 0);
    g_assert_cmpint(geezer_player_get_position(player), <, G_USEC_PER_SEC);
    geezer_player_stop(player);
    g_object_unref(player);
    pump(20);
    g_free(events.last_error); g_free(uri);
    g_unlink(path); g_rmdir(directory); g_free(path); g_free(directory);
}

static void test_replace_pause_eos(void)
{
    GError *error = NULL;
    gchar *directory = g_dir_make_tmp("geezer-replace-XXXXXX", &error);
    g_assert_no_error(error);
    gchar *path = make_wav(directory, "short.wav", 1);
    gchar *uri = g_filename_to_uri(path, NULL, &error);
    g_assert_no_error(error);
    Events events = {0};
    GeezerPlayer *player = new_player(&events);
    for (guint i = 0; i < 20; ++i) {
        g_assert_true(geezer_player_load_at(player, "file:///nonexistent/geezer-audio.wav", NULL, NULL, 0, 0, FALSE, &error));
        g_assert_true(geezer_player_load_at(player, uri, NULL, NULL, 0, 0, FALSE, &error));
    }
    geezer_player_pause(player);
    wait_ready(player, &events);
    pump(250);
    g_assert_cmpint(geezer_player_get_state(player), ==, GEEZER_PLAYER_PAUSED);
    g_assert_cmpint(geezer_player_get_position(player), <, 50000);
    g_assert_cmpuint(events.errors, ==, 0);
    geezer_player_play(player);
    for (guint i = 0; i < 300 && !events.ended; ++i) pump(10);
    g_assert_cmpuint(events.ended, ==, 1);
    g_assert_cmpint(geezer_player_get_state(player), ==, GEEZER_PLAYER_STOPPED);
    g_assert_cmpuint(events.errors, ==, 0);
    g_object_unref(player); pump(20);
    g_free(events.last_error); g_free(uri);
    g_unlink(path); g_rmdir(directory); g_free(path); g_free(directory);
}

static void test_invalid_and_dispose(void)
{
    Events events = {0};
    GeezerPlayer *player = new_player(&events);
    GError *error = NULL;
    g_assert_false(geezer_player_load_at(player, "http://example.com/a", NULL, NULL, 0, 0, FALSE, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
    g_clear_error(&error);
    g_assert_false(geezer_player_load_at(player, "https://example.com/a", "1", NULL, 0, 0, FALSE, &error));
    g_clear_error(&error);
    geezer_player_set_volume(player, -1);
    g_assert_cmpfloat(geezer_player_get_volume(player), ==, 1.0);
    /* Disposing with queued commands and owner-context notifications must not
     * leave a running worker or access the object after it has been freed. */
    g_assert_true(geezer_player_load_at(player, "file:///nonexistent/audio.wav", NULL, NULL, 0, 0, FALSE, &error));
    g_object_unref(player);
    pump(100);
    g_assert_cmpuint(events.errors, ==, 0);
    g_free(events.last_error);
}

static void test_dispose_paused_pipeline(void)
{
    GError *error = NULL;
    gchar *directory = g_dir_make_tmp("geezer-dispose-XXXXXX", &error);
    g_assert_no_error(error);
    gchar *path = make_wav(directory, "paused.wav", 4);
    gchar *uri = g_filename_to_uri(path, NULL, &error);
    g_assert_no_error(error);
    Events events = {0};
    GeezerPlayer *player = new_player(&events);
    g_assert_true(geezer_player_load_at(player, uri, NULL, NULL, 0, 0, FALSE, &error));
    g_assert_no_error(error);
    geezer_player_pause(player);
    wait_ready(player, &events);

    /* Pause is queued: observe the native state, not just the requested one. */
    GstElement *pipeline = player_pipeline_ref(player);
    GstState state, pending;
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    do {
        gst_element_get_state(pipeline, &state, &pending, 0);
        if (state == GST_STATE_PAUSED && pending == GST_STATE_VOID_PENDING) break;
        pump(10);
    } while (g_get_monotonic_time() < deadline);
    g_assert_cmpint(state, ==, GST_STATE_PAUSED);
    g_assert_cmpint(pending, ==, GST_STATE_VOID_PENDING);

    GWeakRef weak_pipeline;
    g_weak_ref_init(&weak_pipeline, pipeline);
    gst_object_unref(pipeline);
    g_object_unref(player);
    g_assert_null(g_weak_ref_get(&weak_pipeline));
    g_weak_ref_clear(&weak_pipeline);

    g_free(events.last_error); g_free(uri);
    g_unlink(path); g_rmdir(directory); g_free(path); g_free(directory);
}

static void test_stop_during_load(void)
{
    Events events = {0};
    GeezerPlayer *player = new_player(&events);
    GError *error = NULL;
    g_assert_true(geezer_player_load_at(player, "file:///nonexistent/geezer-cancelled.wav",
                                        NULL, NULL, 0, 0, FALSE, &error));
    geezer_player_stop(player);
    pump(200);
    g_assert_cmpint(geezer_player_get_state(player), ==, GEEZER_PLAYER_STOPPED);
    g_assert_false(geezer_player_get_loading(player));
    g_assert_cmpuint(events.errors, ==, 0);
    g_assert_cmpuint(events.ended, ==, 0);
    g_object_unref(player); pump(10);
    g_free(events.last_error);
}

static void test_encrypted_source(gconstpointer data)
{
    GError *error = NULL;
    gchar *directory = g_dir_make_tmp("geezer-encrypted-XXXXXX", &error);
    g_assert_no_error(error);
    gchar *path = make_wav(directory, "stream.wav", 16);
    gchar *wave = NULL;
    gsize length;
    g_assert_true(g_file_get_contents(path, &wave, &length, &error));
    g_assert_no_error(error);
    audio_encrypt((guint8 *)wave, length);
    int sockets[2];
    g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets), ==, 0);
    AudioPeer peer = {.socket = sockets[1], .data = (guint8 *)wave, .length = length};
    atomic_init(&peer.stop, FALSE); atomic_init(&peer.requests, 0);
    GThread *server = g_thread_new("audio-http-fixture", audio_peer_run, &peer);
    Events events = {0};
    GeezerPlayer *player = new_player(&events);
    geezer_player_test_connect_fd(player, sockets[0]);
    gchar *media = g_strdup("https://media.invalid/private-reference");
    gchar *track = g_strdup("123456"), *key = g_strdup("0123456789abcdef");
    gint64 start = GPOINTER_TO_INT(data) * G_USEC_PER_SEC;
    g_assert_true(geezer_player_load_at(player, media, track, key, start, 0, FALSE, &error));
    /* Resolution can release its result as soon as load returns, before the
     * engine has constructed a source. The command/ticket owns every input. */
    g_free(media); g_free(track); g_free(key);
    g_assert_no_error(error);
    wait_ready(player, &events);
    g_assert_cmpint(geezer_player_get_duration(player), ==, 16 * G_USEC_PER_SEC);
    g_assert_cmpint(geezer_player_get_position(player), >=, start);
    g_assert_cmpuint(events.seeks, ==, 0);
    g_assert_true(geezer_player_get_seekable(player));
    geezer_player_pause(player);
    pump(100);
    geezer_player_seek(player, 14 * G_USEC_PER_SEC);
    for (guint i = 0; i < 400 && !events.seeks; ++i) pump(10);
    g_assert_cmpuint(events.errors, ==, 0);
    g_assert_cmpuint(events.seeks, ==, 1);
    g_assert_cmpint(llabs(geezer_player_get_position(player) - 14 * G_USEC_PER_SEC), <, 100000);
    g_assert_cmpuint(atomic_load(&peer.requests), >=, 2);
    geezer_player_play(player);
    pump(350);
    g_assert_cmpint(geezer_player_get_position(player), >, 14 * G_USEC_PER_SEC);
    g_assert_cmpuint(events.errors, ==, 0);
    g_object_unref(player); pump(20);
    atomic_store(&peer.stop, TRUE);
    shutdown(sockets[0], SHUT_RDWR); shutdown(sockets[1], SHUT_RDWR);
    g_thread_join(server);
    close(sockets[0]); close(sockets[1]);
    g_free(events.last_error); g_free(wave);
    g_unlink(path); g_rmdir(directory); g_free(path); g_free(directory);
}

static void test_fixture_load_identity(void)
{
    GError *error = NULL;
    gchar *directory = g_dir_make_tmp("geezer-peer-identity-XXXXXX", &error);
    g_assert_no_error(error);
    gchar *path = make_wav(directory, "identity.wav", 1);
    gchar *wave = NULL;
    gsize length;
    g_assert_true(g_file_get_contents(path, &wave, &length, &error));
    g_assert_no_error(error);
    audio_encrypt((guint8 *)wave, length);
    int sockets[2][2];
    AudioPeer peers[2] = {0};
    GThread *servers[2];
    for (guint i = 0; i < 2; ++i) {
        g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets[i]), ==, 0);
        peers[i].socket = sockets[i][1];
        peers[i].data = (guint8 *)wave;
        peers[i].length = length;
        atomic_init(&peers[i].stop, FALSE);
        atomic_init(&peers[i].requests, 0);
        servers[i] = g_thread_new("peer-identity", audio_peer_run, &peers[i]);
    }
    Events events = {0};
    GeezerPlayer *player = new_player(&events);
    geezer_player_test_connect_fd(player, sockets[0][0]);
    g_assert_true(geezer_player_load_at(player, "https://media.invalid/current",
                                        "123456", "0123456789abcdef", 0, 0, FALSE, &error));
    g_assert_no_error(error);
    wait_ready(player, &events);
    for (guint i = 0; i < 500 && !events.ended && !events.errors; ++i) pump(10);
    g_assert_cmpuint(events.errors, ==, 0);
    g_assert_cmpuint(events.ended, ==, 1);
    guint original_requests = atomic_load(&peers[0].requests);
    g_assert_cmpuint(original_requests, >, 0);

    /* The service may prepare a next peer before the engine is finished
     * recreating a source for the current media. Replaying after EOS forces
     * that source-setup without issuing a new load. It must retain peer 0. */
    geezer_player_test_connect_fd(player, sockets[1][0]);
    geezer_player_play(player);
    for (guint i = 0; i < 500 && events.ended < 2 && !events.errors; ++i) pump(10);
    g_assert_cmpuint(events.errors, ==, 0);
    g_assert_cmpuint(events.ended, ==, 2);
    g_assert_cmpuint(atomic_load(&peers[1].requests), ==, 0);
    g_assert_cmpuint(atomic_load(&peers[0].requests), >, original_requests);

    /* A new load then uses the pending peer, so the snapshot is neither
     * permanently stale nor allowed to follow later mutable assignment. */
    g_assert_true(geezer_player_load_at(player, "https://media.invalid/next",
                                        "123456", "0123456789abcdef", 0, 0, FALSE, &error));
    g_assert_no_error(error);
    geezer_player_pause(player);
    wait_ready(player, &events);
    g_assert_cmpuint(atomic_load(&peers[1].requests), >, 0);
    g_object_unref(player); pump(20);
    for (guint i = 0; i < 2; ++i) {
        atomic_store(&peers[i].stop, TRUE);
        shutdown(sockets[i][0], SHUT_RDWR); shutdown(sockets[i][1], SHUT_RDWR);
        g_thread_join(servers[i]);
        close(sockets[i][0]); close(sockets[i][1]);
    }
    g_free(events.last_error); g_free(wave);
    g_unlink(path); g_rmdir(directory); g_free(path); g_free(directory);
}

static void test_source_pull_ranges(void)
{
    const gsize window = GEEZER_STRIPE_GROUP * 64u;
    const gsize length = window * 3u + 137u;
    guint8 *plain = g_malloc(length), *encrypted = g_malloc(length);
    for (gsize i = 0; i < length; ++i) plain[i] = (guint8)(i * 17u + i / 193u);
    memcpy(encrypted, plain, length);
    audio_encrypt(encrypted, length);
    int sockets[2];
    g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets), ==, 0);
    AudioPeer peer = {.socket = sockets[1], .data = encrypted, .length = length};
    atomic_init(&peer.stop, FALSE); atomic_init(&peer.requests, 0);
    GThread *server = g_thread_new("audio-pull-fixture", audio_peer_run, &peer);
    GstElement *source = geezer_player_test_source_new(sockets[0]);
    g_assert_cmpint(gst_element_set_state(source, GST_STATE_READY), !=, GST_STATE_CHANGE_FAILURE);
    GstQuery *schedule = gst_query_new_scheduling();
    g_assert_true(gst_element_query(source, schedule));
    GstSchedulingFlags flags;
    gst_query_parse_scheduling(schedule, &flags, NULL, NULL, NULL);
    g_assert_true((flags & GST_SCHEDULING_FLAG_BANDWIDTH_LIMITED) != 0);
    g_assert_true((flags & GST_SCHEDULING_FLAG_SEEKABLE) != 0);
    g_assert_true(gst_query_has_scheduling_mode(schedule, GST_PAD_MODE_PULL));
    g_assert_true(gst_query_has_scheduling_mode(schedule, GST_PAD_MODE_PUSH));
    gst_query_unref(schedule);
    GstPad *pad = gst_element_get_static_pad(source, "src");
    g_assert_true(gst_pad_activate_mode(pad, GST_PAD_MODE_PULL, TRUE));
    const struct { guint64 offset; guint requested; } reads[] = {
        {window - 29u, 64u * 1024u},
        {17u, 512u * 1024u},
        {window * 2u - 7u, 8192u},
        {length - 97u, 1024u}
    };
    for (guint i = 0; i < G_N_ELEMENTS(reads); ++i) {
        GstBuffer *buffer = NULL;
        g_assert_cmpint(gst_pad_get_range(pad, reads[i].offset, reads[i].requested,
                                         &buffer), ==, GST_FLOW_OK);
        gsize expected = MIN((guint64)reads[i].requested, length - reads[i].offset);
        g_test_message("Pull request %u: requested %u bytes, received %zu bytes",
                       i + 1, reads[i].requested, gst_buffer_get_size(buffer));
        g_assert_cmpuint(gst_buffer_get_size(buffer), ==, expected);
        GstMapInfo map;
        g_assert_true(gst_buffer_map(buffer, &map, GST_MAP_READ));
        g_assert_cmpmem(map.data, map.size, plain + reads[i].offset, expected);
        gst_buffer_unmap(buffer, &map);
        g_assert_cmpuint(GST_BUFFER_OFFSET(buffer), ==, reads[i].offset);
        g_assert_cmpuint(GST_BUFFER_OFFSET_END(buffer), ==, reads[i].offset + expected);
        gst_buffer_unref(buffer);
    }
    GstBuffer *buffer = NULL;
    g_assert_cmpint(gst_pad_get_range(pad, length, 1, &buffer), ==, GST_FLOW_EOS);
    g_assert_null(buffer);
    /* An empty request is not evidence of EOS. Exercise the subclass contract
     * directly because the base class may satisfy it without calling create. */
    GstBaseSrcClass *klass = GST_BASE_SRC_GET_CLASS(source);
    g_assert_cmpint(klass->create(GST_BASE_SRC(source), 0, 0, &buffer), ==, GST_FLOW_OK);
    g_assert_cmpuint(gst_buffer_get_size(buffer), ==, 0);
    gst_buffer_unref(buffer);
    buffer = NULL;
    g_assert_cmpint(klass->create(GST_BASE_SRC(source), G_MAXUINT64, 1, &buffer), ==, GST_FLOW_ERROR);
    g_assert_null(buffer);
    g_assert_cmpint(klass->create(GST_BASE_SRC(source), G_MAXINT64 - 2u, 3, &buffer), ==, GST_FLOW_ERROR);
    g_assert_null(buffer);
    g_assert_cmpint(klass->create(GST_BASE_SRC(source), 0, 16u * 1024u * 1024u + 1u,
                                 &buffer), ==, GST_FLOW_ERROR);
    g_assert_null(buffer);
    g_assert_true(gst_pad_activate_mode(pad, GST_PAD_MODE_PULL, FALSE));
    gst_element_set_state(source, GST_STATE_NULL);
    gst_object_unref(pad); gst_object_unref(source);
    atomic_store(&peer.stop, TRUE);
    shutdown(sockets[0], SHUT_RDWR); shutdown(sockets[1], SHUT_RDWR);
    g_thread_join(server);
    close(sockets[0]); close(sockets[1]);
    g_free(plain); g_free(encrypted);
}

typedef struct {
    GstPad *pad;
    guint64 offset;
    GstBuffer *buffer;
    GstFlowReturn result;
} PullRead;

static gpointer pull_range_thread(gpointer data)
{
    PullRead *read = data;
    read->result = gst_pad_get_range(read->pad, read->offset, 65536, &read->buffer);
    return NULL;
}

static void test_source_partial_failure(void)
{
    const gsize window = GEEZER_STRIPE_GROUP * 64u;
    const gsize length = window * 2u;
    guint8 *encrypted = g_malloc0(length);
    audio_encrypt(encrypted, length);
    for (guint stall = 0; stall < 2; ++stall) {
        int sockets[2];
        g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets), ==, 0);
        AudioPeer peer = {.socket = sockets[1], .data = encrypted, .length = length,
                          .fail_at = stall ? 0 : window, .stall_at = stall ? window : 0};
        atomic_init(&peer.stop, FALSE); atomic_init(&peer.requests, 0);
        GThread *server = g_thread_new("audio-failure-fixture", audio_peer_run, &peer);
        GstElement *source = geezer_player_test_source_new(sockets[0]);
        g_assert_cmpint(gst_element_set_state(source, GST_STATE_READY), !=, GST_STATE_CHANGE_FAILURE);
        GstPad *pad = gst_element_get_static_pad(source, "src");
        g_assert_true(gst_pad_activate_mode(pad, GST_PAD_MODE_PULL, TRUE));
        PullRead read = {.pad = pad, .offset = window - 29u};
        GThread *reader = g_thread_new("audio-partial-read", pull_range_thread, &read);
        if (stall) {
            gint64 deadline = g_get_monotonic_time() + 2 * G_USEC_PER_SEC;
            while (atomic_load(&peer.requests) < 2 && g_get_monotonic_time() < deadline)
                g_usleep(1000);
            g_assert_cmpuint(atomic_load(&peer.requests), ==, 2);
            g_assert_true(GST_BASE_SRC_GET_CLASS(source)->unlock(GST_BASE_SRC(source)));
        }
        gint64 cancelled_at = g_get_monotonic_time();
        g_thread_join(reader);
        if (stall) g_assert_cmpint(g_get_monotonic_time() - cancelled_at, <, 750000);
        g_assert_cmpint(read.result, ==, stall ? GST_FLOW_FLUSHING : GST_FLOW_ERROR);
        g_assert_null(read.buffer);
        g_assert_true(gst_pad_activate_mode(pad, GST_PAD_MODE_PULL, FALSE));
        gst_element_set_state(source, GST_STATE_NULL);
        gst_object_unref(pad); gst_object_unref(source);
        atomic_store(&peer.stop, TRUE);
        shutdown(sockets[0], SHUT_RDWR); shutdown(sockets[1], SHUT_RDWR);
        g_thread_join(server);
        close(sockets[0]); close(sockets[1]);
    }
    g_free(encrypted);
}

typedef struct {
    GMutex lock;
    guint64 bytes;
    GstClockTime first, end;
    GChecksum *hash;
} DecodedAudio;

static void assert_stream_buffer_bound(GeezerPlayer *player);

static void decoded_handoff(GstElement *sink, GstBuffer *buffer, GstPad *pad,
                             DecodedAudio *decoded)
{
    (void)sink; (void)pad;
    g_mutex_lock(&decoded->lock);
    if (!decoded->bytes) decoded->first = GST_BUFFER_PTS(buffer);
    decoded->bytes += gst_buffer_get_size(buffer);
    if (decoded->hash) {
        GstMapInfo map;
        g_assert_true(gst_buffer_map(buffer, &map, GST_MAP_READ));
        g_checksum_update(decoded->hash, map.data, map.size);
        gst_buffer_unmap(buffer, &map);
    }
    if (GST_BUFFER_PTS_IS_VALID(buffer) && GST_BUFFER_DURATION_IS_VALID(buffer))
        decoded->end = MAX(decoded->end, GST_BUFFER_PTS(buffer) + GST_BUFFER_DURATION(buffer));
    g_mutex_unlock(&decoded->lock);
}

static void decode_unclocked(const gchar *uri, int fd, DecodedAudio *decoded)
{
    Events events = {0};
    GeezerPlayer *player = new_player(&events);
    GstElement *sink = geezer_player_test_audio_sink_ref(player);
    g_assert_nonnull(sink);
    g_mutex_init(&decoded->lock);
    g_object_set(sink, "sync", FALSE, "signal-handoffs", TRUE, NULL);
    g_signal_connect(sink, "handoff", G_CALLBACK(decoded_handoff), decoded);
    if (fd >= 0) geezer_player_test_connect_fd(player, fd);
    GError *error = NULL;
    g_assert_true(geezer_player_load_at(player, uri, fd >= 0 ? "123456" : NULL,
                                        fd >= 0 ? "0123456789abcdef" : NULL, 0, 0, FALSE, &error));
    g_assert_no_error(error);
    for (guint i = 0; i < 1000 && !events.ended && !events.errors; ++i) pump(10);
    if (events.errors) g_error("Player error: %s", events.last_error);
    g_assert_cmpuint(events.ended, ==, 1);
    if (fd >= 0) assert_stream_buffer_bound(player);
    g_object_unref(player); pump(20);
    gst_object_unref(sink);
    g_mutex_clear(&decoded->lock);
    g_free(events.last_error);
}

static gchar *make_mp3(const gchar *directory)
{
    GError *error = NULL;
    gchar *path = g_build_filename(directory, "windows.mp3", NULL);
    /* All encoding and fixture generation is C/GStreamer. The encoder belongs
     * to the same gst-plugins-good dependency already required for playback. */
    GstElement *pipeline = gst_parse_launch(
        "audiotestsrc num-buffers=1200 samplesperbuffer=1152 wave=sine ! "
        "audio/x-raw,format=S16LE,rate=44100,channels=2 ! "
        "lamemp3enc target=bitrate bitrate=128 cbr=true ! filesink name=output", &error);
    g_assert_no_error(error); g_assert_nonnull(pipeline);
    GstElement *output = gst_bin_get_by_name(GST_BIN(pipeline), "output");
    g_object_set(output, "location", path, NULL);
    gst_object_unref(output);
    GstBus *bus = gst_element_get_bus(pipeline);
    g_assert_cmpint(gst_element_set_state(pipeline, GST_STATE_PLAYING), !=, GST_STATE_CHANGE_FAILURE);
    GstMessage *message = gst_bus_timed_pop_filtered(bus, 10 * GST_SECOND,
                                                    GST_MESSAGE_EOS | GST_MESSAGE_ERROR);
    g_assert_nonnull(message);
    if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ERROR) {
        gst_message_parse_error(message, &error, NULL);
        g_error("MP3 fixture encoding failed: %s", error->message);
    }
    gst_message_unref(message);
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(bus); gst_object_unref(pipeline);
    gchar *mp3 = NULL;
    gsize length;
    g_assert_true(g_file_get_contents(path, &mp3, &length, &error));
    g_assert_no_error(error);
    /* A valid ID3 padding tag makes parser offsets differ from HTTP-window
     * offsets. With 128-kbit MP3, the first boundary is near 20 seconds. */
    const gsize padding = 65536, prefix = padding + 10;
    guint8 *tagged = g_malloc0(prefix + length);
    memcpy(tagged, "ID3", 3); tagged[3] = 4;
    for (guint i = 0; i < 4; ++i)
        tagged[6 + i] = (padding >> (7 * (3 - i))) & 127;
    memcpy(tagged + prefix, mp3, length);
    g_assert_true(g_file_set_contents(path, (gchar *)tagged, prefix + length, &error));
    g_assert_no_error(error);
    g_free(tagged); g_free(mp3);
    return path;
}

static void test_encrypted_mp3_boundaries(void)
{
    GError *error = NULL;
    gchar *directory = g_dir_make_tmp("geezer-mp3-XXXXXX", &error);
    g_assert_no_error(error);
    gchar *path = make_mp3(directory);
    gchar *uri = g_filename_to_uri(path, NULL, &error);
    g_assert_no_error(error);
    DecodedAudio local = {0}, remote = {0};
    decode_unclocked(uri, -1, &local);
    g_assert_cmpuint(local.end, >=, 30 * GST_SECOND);
    gchar *mp3 = NULL;
    gsize length;
    g_assert_true(g_file_get_contents(path, &mp3, &length, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(length, >, GEEZER_STRIPE_GROUP * 64u);
    audio_encrypt((guint8 *)mp3, length);
    int sockets[2];
    g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets), ==, 0);
    AudioPeer peer = {.socket = sockets[1], .data = (guint8 *)mp3, .length = length};
    atomic_init(&peer.stop, FALSE); atomic_init(&peer.requests, 0);
    GThread *server = g_thread_new("audio-mp3-fixture", audio_peer_run, &peer);
    decode_unclocked("https://media.invalid/private-reference", sockets[0], &remote);
    g_test_message("Decoded MP3: local %.3f seconds/%" G_GUINT64_FORMAT
                   " bytes; encrypted %.3f seconds/%" G_GUINT64_FORMAT " bytes",
                   (double)local.end / GST_SECOND, local.bytes,
                   (double)remote.end / GST_SECOND, remote.bytes);
    g_assert_cmpuint(remote.bytes, ==, local.bytes);
    g_assert_cmpuint(remote.end, ==, local.end);
    atomic_store(&peer.stop, TRUE);
    shutdown(sockets[0], SHUT_RDWR); shutdown(sockets[1], SHUT_RDWR);
    g_thread_join(server);
    close(sockets[0]); close(sockets[1]);
    g_free(mp3); g_free(uri);
    g_unlink(path); g_rmdir(directory); g_free(path); g_free(directory);
}

/* Build a valid Info/LAME frame around C-generated audio, without keeping any
 * recording in the test suite. The canonical local decode is the independent
 * reference for the mixed-case encrypted-source decode. */
static void mp3_fixture_crc(guint8 *data)
{
    guint16 crc = 0;
    for (guint i = 0; i < 190; ++i) {
        crc ^= data[i];
        for (guint bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1u) ? 0xa001u : 0);
    }
    GST_WRITE_UINT16_BE(data + 190, crc);
}

static void test_encrypted_mp3_info_padding(void)
{
    GError *error = NULL;
    gchar *directory = g_dir_make_tmp("geezer-mp3-info-XXXXXX", &error);
    g_assert_no_error(error);
    gchar *path = make_mp3(directory), *original = NULL;
    gsize original_length = 0;
    g_assert_true(g_file_get_contents(path, &original, &original_length, &error));
    g_assert_no_error(error);
    const gsize prefix = 65536u + 10u, info_size = 417u;
    g_assert_cmpuint(original_length, >, prefix + info_size);
    const guint8 *raw = (guint8 *)original + prefix;
    const gsize raw_length = original_length - prefix;
    guint frames = 0;
    for (gsize offset = 0; offset < raw_length; ++frames) {
        g_assert_cmpuint(raw_length - offset, >=, 4);
        g_assert_cmphex(raw[offset], ==, 0xff);
        g_assert_cmphex(raw[offset + 1], ==, 0xfb);
        g_assert_cmphex(raw[offset + 2] & 0xfc, ==, 0x90);
        g_assert_cmpuint(raw[offset + 3] >> 6, !=, 3);
        gsize frame = info_size + ((raw[offset + 2] >> 1) & 1u);
        g_assert_cmpuint(frame, <=, raw_length - offset);
        offset += frame;
    }
    const guint source_frames = 1200u * 1152u, delay = 576u;
    g_assert_cmpuint(frames * 1152u, >=, source_frames + delay + 529u);
    guint padding = frames * 1152u - source_frames - delay;
    g_assert_cmpuint(padding, <=, 4095);
    gsize length = info_size + raw_length;
    guint8 *mp3 = g_malloc0(length);
    memcpy(mp3, raw, 4); mp3[2] &= ~2u;
    memcpy(mp3 + info_size, raw, raw_length);
    memcpy(mp3 + 36, "Info", 4);
    GST_WRITE_UINT32_BE(mp3 + 40, 15);
    GST_WRITE_UINT32_BE(mp3 + 44, frames);
    GST_WRITE_UINT32_BE(mp3 + 48, length);
    for (guint i = 0; i < 100; ++i) mp3[52 + i] = i * 256u / 100u;
    memcpy(mp3 + 156, "LAME3.100", 9);
    mp3[177] = delay >> 4;
    mp3[178] = (delay << 4) | (padding >> 8);
    mp3[179] = padding;
    GST_WRITE_UINT32_BE(mp3 + 184, length);
    mp3_fixture_crc(mp3);
    g_assert_true(g_file_set_contents(path, (gchar *)mp3, length, &error));
    g_assert_no_error(error);
    gchar *uri = g_filename_to_uri(path, NULL, &error);
    g_assert_no_error(error);
    DecodedAudio local = {.hash=g_checksum_new(G_CHECKSUM_SHA256)};
    DecodedAudio remote = {.hash=g_checksum_new(G_CHECKSUM_SHA256)};
    decode_unclocked(uri, -1, &local);
    g_assert_cmpuint(local.bytes, >, 0);
    memcpy(mp3 + 157, "ame", 3);
    mp3_fixture_crc(mp3);
    audio_encrypt(mp3, length);
    int sockets[2];
    g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets), ==, 0);
    AudioPeer peer = {.socket=sockets[1], .data=mp3, .length=length};
    atomic_init(&peer.stop, FALSE); atomic_init(&peer.requests, 0);
    GThread *server = g_thread_new("mp3-info-fixture", audio_peer_run, &peer);
    decode_unclocked("https://media.invalid/info-padding", sockets[0], &remote);
    g_assert_cmpuint(remote.bytes, ==, local.bytes);
    g_assert_cmpuint(remote.end, ==, local.end);
    g_assert_cmpstr(g_checksum_get_string(remote.hash), ==, g_checksum_get_string(local.hash));
    g_test_message("Canonical and encrypted mixed-case MP3: %" G_GUINT64_FORMAT
                   " decoded bytes, identical PCM SHA-256 %s", remote.bytes,
                   g_checksum_get_string(remote.hash));
    atomic_store(&peer.stop, TRUE);
    shutdown(sockets[0], SHUT_RDWR); shutdown(sockets[1], SHUT_RDWR);
    g_thread_join(server);
    close(sockets[0]); close(sockets[1]);
    g_checksum_free(local.hash); g_checksum_free(remote.hash);
    g_free(mp3); g_free(original); g_free(uri);
    g_unlink(path); g_rmdir(directory); g_free(path); g_free(directory);
}

static GeezerListeningSnapshot listening(GeezerPlayer *player)
{
    GeezerListeningSnapshot snapshot;
    geezer_player_listening_snapshot(player, &snapshot);
    return snapshot;
}

static void test_load_at(void)
{
    GError *error = NULL;
    gchar *directory = g_dir_make_tmp("geezer-load-at-XXXXXX", &error);
    g_assert_no_error(error);
    gchar *path = make_wav(directory, "offset.wav", 4);
    gchar *uri = g_filename_to_uri(path, NULL, &error);
    g_assert_no_error(error);
    Events events = {0};
    GeezerPlayer *player = new_player(&events);
    GstElement *sink = geezer_player_test_audio_sink_ref(player);
    DecodedAudio audio = {0};
    g_mutex_init(&audio.lock);
    /* handoff is rendered output; preroll-handoff is deliberately not counted. */
    g_object_set(sink, "signal-handoffs", TRUE, NULL);
    g_signal_connect(sink, "handoff", G_CALLBACK(decoded_handoff), &audio);
    g_assert_true(geezer_player_load_at(player, uri, NULL, NULL, 3 * G_USEC_PER_SEC, 0, FALSE, &error));
    g_assert_no_error(error);
    for (guint i = 0; i < 500 && !events.ended && !events.errors; ++i) pump(10);
    g_assert_cmpuint(events.errors, ==, 0);
    g_assert_cmpuint(events.ended, ==, 1);
    g_mutex_lock(&audio.lock);
    g_assert_cmpuint(audio.first, ==, 3 * GST_SECOND);
    g_assert_cmpuint(audio.bytes, ==, 16000 * 2);
    g_mutex_unlock(&audio.lock);
    GeezerListeningSnapshot snapshot = listening(player);
    g_assert_true(snapshot.completed);
    g_assert_cmpint(snapshot.listened_us, >, 0);
    g_assert_cmpint(snapshot.listened_us, <=, G_USEC_PER_SEC);
    g_assert_cmpuint(snapshot.seeks, ==, 0);
    g_assert_cmpuint(events.seeks, ==, 0);

    /* A speculative load at zero must never render, even before the first
     * main-loop iteration can send a separate pause command. */
    g_assert_true(geezer_player_load_at(player, uri, NULL, NULL, 0, 0, TRUE, &error));
    g_assert_cmpint(geezer_player_get_state(player), ==, GEEZER_PLAYER_PAUSED);
    wait_ready(player, &events);
    g_assert_false(listening(player).started);
    g_mutex_lock(&audio.lock);
    g_assert_cmpuint(audio.bytes, ==, 16000 * 2);
    g_mutex_unlock(&audio.lock);
    geezer_player_unload(player);
    g_assert_false(geezer_player_resume(player));
    snapshot = listening(player);

    /* A pause requested during load survives preroll and a clamped seek. */
    g_assert_true(geezer_player_load_at(player, uri, NULL, NULL, G_MAXINT64, 0, FALSE, &error));
    geezer_player_pause(player);
    wait_ready(player, &events);
    g_assert_cmpint(geezer_player_get_state(player), ==, GEEZER_PLAYER_PAUSED);
    gint64 position = geezer_player_get_position(player);
    g_assert_cmpint(position, >=, 4 * G_USEC_PER_SEC - 1000);
    g_assert_cmpint(position, <=, 4 * G_USEC_PER_SEC);
    GeezerListeningSnapshot paused = listening(player);
    g_assert_cmpuint(paused.generation, ==, snapshot.generation + 1);
    g_assert_false(paused.started);
    g_assert_cmpint(paused.listened_us, ==, 0);
    g_assert_cmpuint(paused.seeks, ==, 0);
    g_assert_cmpuint(events.seeks, ==, 0);
    g_assert_cmpuint(events.ended, ==, 1);
    g_object_unref(player); gst_object_unref(sink);
    g_assert_cmpuint(audio.bytes, ==, 16000 * 2);
    g_mutex_clear(&audio.lock);
    g_free(events.last_error); g_free(uri);
    g_unlink(path); g_rmdir(directory); g_free(path); g_free(directory);
}

static void wait_listening(GeezerPlayer *player)
{
    for (guint i = 0; i < 200 && !listening(player).started; ++i) pump(10);
    g_assert_true(listening(player).started);
}

typedef struct {
    GMutex mutex;
    GCond condition;
    gboolean entered, release;
} BufferingGate;

static void before_buffering(gpointer data)
{
    BufferingGate *gate = data;
    g_mutex_lock(&gate->mutex);
    gate->entered = TRUE;
    g_cond_signal(&gate->condition);
    while (!gate->release) g_cond_wait(&gate->condition, &gate->mutex);
    g_mutex_unlock(&gate->mutex);
}

static void hold_preroll(GstElement *sink, GstBuffer *buffer, GstPad *pad, gpointer gate)
{
    (void)sink; (void)buffer; (void)pad;
    before_buffering(gate);
}

static void test_load_at_cancel(gconstpointer data)
{
    gboolean replace = GPOINTER_TO_INT(data);
    gchar *directory = g_dir_make_tmp("geezer-cancel-offset-XXXXXX", NULL);
    gchar *path = make_wav(directory, "original.wav", 4);
    gchar *uri = g_filename_to_uri(path, NULL, NULL);
    Events events = {0};
    GeezerPlayer *player = new_player(&events);
    GstElement *sink = geezer_player_test_audio_sink_ref(player);
    BufferingGate gate = {0};
    g_mutex_init(&gate.mutex); g_cond_init(&gate.condition);
    g_object_set(sink, "signal-handoffs", TRUE, NULL);
    g_signal_connect(sink, "preroll-handoff", G_CALLBACK(hold_preroll), &gate);
    g_assert_true(geezer_player_load_at(player, uri, NULL, NULL, 3 * G_USEC_PER_SEC, 0, FALSE, NULL));
    g_mutex_lock(&gate.mutex);
    gint64 until = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while (!gate.entered && g_cond_wait_until(&gate.condition, &gate.mutex, until)) {}
    g_assert_true(gate.entered);
    g_mutex_unlock(&gate.mutex);
    GstElement *pipeline = player_pipeline_ref(player);
    guint64 generation = listening(player).generation;
    if (replace) {
        g_assert_true(geezer_player_load_at(player, uri, NULL, NULL, 0, 0, FALSE, NULL));
        geezer_player_pause(player);
    } else geezer_player_stop(player);
    g_mutex_lock(&gate.mutex);
    gate.release = TRUE;
    g_cond_signal(&gate.condition);
    g_mutex_unlock(&gate.mutex);
    if (replace) {
        wait_ready(player, &events);
        g_assert_cmpint(geezer_player_get_state(player), ==, GEEZER_PLAYER_PAUSED);
    } else {
        GstState state;
        until = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
        do {
            gst_element_get_state(pipeline, &state, NULL, 0);
            if (state == GST_STATE_NULL) break;
            pump(5);
        } while (g_get_monotonic_time() < until);
        g_assert_cmpint(state, ==, GST_STATE_NULL);
        g_assert_cmpint(geezer_player_get_state(player), ==, GEEZER_PLAYER_STOPPED);
    }
    gst_object_unref(pipeline);
    g_assert_cmpuint(listening(player).generation, ==, generation + replace);
    g_assert_cmpint(geezer_player_get_position(player), ==, 0);
    g_assert_false(listening(player).started);
    g_object_unref(player); gst_object_unref(sink);
    g_assert_cmpuint(events.errors, ==, 0);
    g_assert_cmpuint(events.seeks, ==, 0);
    g_assert_cmpuint(events.ended, ==, 0);
    g_cond_clear(&gate.condition); g_mutex_clear(&gate.mutex);
    g_free(events.last_error); g_free(uri);
    g_unlink(path); g_rmdir(directory); g_free(path); g_free(directory);
}

static void test_nonseekable_offset(gconstpointer data)
{
    gboolean user_seek = GPOINTER_TO_INT(data);
    /* filesrc can read a pipe but cannot rewind it. Keep the entire fixture
     * smaller than PIPE_BUF so no writer thread or external server is needed. */
    gchar *directory = g_dir_make_tmp("geezer-offset-pipe-XXXXXX", NULL);
    gchar *path = make_wav_rate(directory, "pipe.wav", 1, 1000);
    gchar *wav = NULL;
    gsize size;
    g_assert_true(g_file_get_contents(path, &wav, &size, NULL));
    int fds[2];
    g_assert_cmpint(pipe(fds), ==, 0);
    g_assert_cmpint(write(fds[1], wav, size), ==, (gssize)size);
    close(fds[1]);
    gchar *uri = g_strdup_printf("file:///proc/self/fd/%d", fds[0]);
    Events events = {0};
    GeezerPlayer *player = new_player(&events);
    if (user_seek) {
        g_assert_true(geezer_player_load_at(player, uri, NULL, NULL, 0, 0, FALSE, NULL));
        geezer_player_pause(player);
        for (guint i = 0; i < 500 && geezer_player_get_loading(player); ++i) pump(10);
        g_assert_false(geezer_player_get_loading(player));
        geezer_player_seek(player, G_USEC_PER_SEC / 2);
        g_assert_true(geezer_player_get_seek_pending(player));
    } else g_assert_true(geezer_player_load_at(player, uri, NULL, NULL, G_USEC_PER_SEC / 2, 0, FALSE, NULL));
    for (guint i = 0; i < 500 && !events.errors && !events.ended; ++i) pump(10);
    g_assert_cmpuint(events.errors, ==, 1);
    g_assert_cmpstr(events.last_error, ==, user_seek ? "This stream cannot seek to that position." :
                                                      "This stream cannot start at the requested position.");
    g_assert_cmpint(geezer_player_get_state(player), ==, user_seek ? GEEZER_PLAYER_PAUSED : GEEZER_PLAYER_STOPPED);
    g_assert_false(geezer_player_get_seek_pending(player));
    g_assert_cmpint(geezer_player_get_resume_position(player), ==, 0);
    g_assert_false(geezer_player_get_loading(player));
    g_assert_false(listening(player).started);
    g_assert_cmpuint(listening(player).seeks, ==, 0);
    g_assert_cmpuint(events.seeks, ==, 0);
    g_assert_cmpuint(events.ended, ==, 0);
    g_object_unref(player);
    close(fds[0]); g_free(wav); g_free(events.last_error); g_free(uri);
    g_unlink(path); g_rmdir(directory); g_free(path); g_free(directory);
}

static void test_stale_buffering_after_load(void)
{
    GError *error = NULL;
    gchar *directory = g_dir_make_tmp("geezer-stale-buffering-XXXXXX", &error);
    g_assert_no_error(error);
    gchar *path = make_wav(directory, "replacement.wav", 8);
    gchar *uri = g_filename_to_uri(path, NULL, &error);
    g_assert_no_error(error);
    Events events = {0};
    GeezerPlayer *player = new_player(&events);
    g_assert_true(geezer_player_load_at(player, uri, NULL, NULL, 0, 0, FALSE, &error));
    g_assert_no_error(error);
    wait_ready(player, &events);
    wait_listening(player);
    guint64 old_generation = listening(player).generation;

    BufferingGate gate = {0};
    g_mutex_init(&gate.mutex); g_cond_init(&gate.condition);
    geezer_player_test_before_buffering(player, before_buffering, &gate);
    GstElement *pipeline = player_pipeline_ref(player);
    GstBus *bus = gst_element_get_bus(pipeline);
    g_assert_true(gst_bus_post(bus, gst_message_new_buffering(GST_OBJECT(pipeline), 0)));
    gst_object_unref(bus); gst_object_unref(pipeline);
    g_mutex_lock(&gate.mutex);
    gint64 until = g_get_monotonic_time() + 2 * G_TIME_SPAN_SECOND;
    while (!gate.entered && g_cond_wait_until(&gate.condition, &gate.mutex, until)) {}
    g_assert_true(gate.entered);
    g_mutex_unlock(&gate.mutex);

    /* The old message already passed its outer generation check. Accepting
     * a load here reproduces the check/write race; posting after load would
     * merely exercise bus flushing. A local file emits no buffering=true/
     * false pair to accidentally repair stale listening state. */
    g_assert_true(geezer_player_load_at(player, uri, NULL, NULL, 0, 0, FALSE, &error));
    g_assert_no_error(error);
    GeezerListeningSnapshot replacement = listening(player);
    g_assert_cmpuint(replacement.generation, >, old_generation);
    g_assert_false(replacement.started);
    g_mutex_lock(&gate.mutex);
    gate.release = TRUE;
    g_cond_signal(&gate.condition);
    g_mutex_unlock(&gate.mutex);
    wait_ready(player, &events);
    wait_listening(player);
    for (guint i = 0; i < 100 && !listening(player).listened_us; ++i) pump(10);
    replacement = listening(player);
    g_assert_cmpint(replacement.listened_us, >, 0);
    g_assert_cmpuint(events.ended, ==, 0);
    g_assert_cmpuint(events.errors, ==, 0);
    geezer_player_stop(player);
    g_object_unref(player); pump(20);
    g_cond_clear(&gate.condition); g_mutex_clear(&gate.mutex);
    g_free(events.last_error); g_free(uri);
    g_unlink(path); g_rmdir(directory); g_free(path); g_free(directory);
}

static void wait_for_preroll_gate(BufferingGate *gate)
{
    g_mutex_lock(&gate->mutex);
    gint64 until = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while (!gate->entered && g_cond_wait_until(&gate->condition, &gate->mutex, until)) {}
    g_assert_true(gate->entered);
    g_mutex_unlock(&gate->mutex);
}

static void release_preroll_gate(BufferingGate *gate)
{
    g_mutex_lock(&gate->mutex);
    gate->release = TRUE;
    g_cond_signal(&gate->condition);
    g_mutex_unlock(&gate->mutex);
}

static void test_resume_position(void)
{
    gchar *directory = g_dir_make_tmp("geezer-resume-position-XXXXXX", NULL);
    gchar *path = make_wav(directory, "row.wav", 8);
    gchar *uri = g_filename_to_uri(path, NULL, NULL);
    Events events = {0};
    GeezerPlayer *player = new_player(&events);
    g_assert_true(geezer_player_load_at(player, uri, NULL, NULL, 0, 0, FALSE, NULL));
    geezer_player_pause(player);
    wait_ready(player, &events);

    /* A is already dispatched but cannot complete preroll. Admit later seeks
     * without giving their commands or old notifications an owner-context turn. */
    BufferingGate gate = {0};
    g_mutex_init(&gate.mutex); g_cond_init(&gate.condition);
    GstElement *sink = geezer_player_test_audio_sink_ref(player);
    g_object_set(sink, "signal-handoffs", TRUE, NULL);
    g_signal_connect(sink, "preroll-handoff", G_CALLBACK(hold_preroll), &gate);
    geezer_player_seek(player, G_USEC_PER_SEC);
    wait_for_preroll_gate(&gate);
    geezer_player_seek(player, 20 * G_USEC_PER_SEC);
    g_assert_cmpint(geezer_player_get_resume_position(player), ==, 8 * G_USEC_PER_SEC - 1);
    geezer_player_seek(player, 0);
    g_assert_cmpint(geezer_player_get_resume_position(player), ==, 0);
    geezer_player_seek(player, 3 * G_USEC_PER_SEC);
    geezer_player_seek(player, -1); /* Rejected, not a new intent. */
    while (g_main_context_iteration(NULL, FALSE)) {}
    g_assert_cmpint(geezer_player_get_resume_position(player), ==, 3 * G_USEC_PER_SEC);
    g_assert_cmpint(geezer_player_get_position(player), !=, 3 * G_USEC_PER_SEC);
    g_assert_cmpint(listening(player).listened_us, ==, 0);
    release_preroll_gate(&gate);
    for (guint i = 0; i < 1000 && geezer_player_get_position(player) != 3 * G_USEC_PER_SEC; ++i) {
        g_assert_cmpint(geezer_player_get_resume_position(player), ==, 3 * G_USEC_PER_SEC);
        pump(5);
    }
    g_assert_cmpint(geezer_player_get_position(player), ==, 3 * G_USEC_PER_SEC);
    geezer_player_play(player);
    for (guint i = 0; i < 500 && geezer_player_get_resume_position(player) <= 3250000; ++i) pump(10);
    g_assert_cmpint(geezer_player_get_resume_position(player), >, 3250000);

    /* A different row may have the very same URI. The pending target still
     * expires synchronously with the old occurrence, before its seek finishes. */
    g_mutex_lock(&gate.mutex);
    gate.entered = gate.release = FALSE;
    g_mutex_unlock(&gate.mutex);
    geezer_player_seek(player, 5 * G_USEC_PER_SEC);
    wait_for_preroll_gate(&gate);
    g_assert_true(geezer_player_load_at(player, uri, NULL, NULL, 0, 0, FALSE, NULL));
    g_assert_cmpint(geezer_player_get_resume_position(player), ==, 0);
    geezer_player_pause(player);
    release_preroll_gate(&gate);
    wait_ready(player, &events);
    g_assert_cmpint(geezer_player_get_resume_position(player), ==, 0);
    geezer_player_seek(player, 4 * G_USEC_PER_SEC);
    geezer_player_stop(player);
    g_assert_cmpint(geezer_player_get_resume_position(player), ==, 0);
    g_object_unref(player); gst_object_unref(sink);
    g_cond_clear(&gate.condition); g_mutex_clear(&gate.mutex);
    g_free(events.last_error); g_free(uri);
    g_unlink(path); g_rmdir(directory); g_free(path); g_free(directory);
}

static void test_listening_transport(void)
{
    GError *error = NULL;
    gchar *directory = g_dir_make_tmp("geezer-listening-XXXXXX", &error);
    g_assert_no_error(error);
    gchar *path = make_wav(directory, "listen.wav", 8);
    gchar *uri = g_filename_to_uri(path, NULL, &error);
    g_assert_no_error(error);
    Events events = {0};
    GeezerPlayer *player = new_player(&events);
    gint64 before_load = g_get_real_time();
    g_assert_true(geezer_player_load_at(player, uri, NULL, NULL, 0, 0, FALSE, &error));
    g_assert_no_error(error);
    wait_ready(player, &events);
    wait_listening(player);
    /* Regular application messages must not starve the 250 ms accounting
     * sample by continually resetting its bus timeout. */
    for (guint i = 0; i < 45; ++i) {
        geezer_player_set_volume(player, i % 2 ? 0.8 : 0.9);
        pump(10);
    }
    GeezerListeningSnapshot first = listening(player);
    g_assert_cmpuint(first.generation, >, 0);
    g_assert_cmpint(first.started_at_us, >=, before_load - 50000);
    g_assert_cmpint(first.started_at_us, <=, g_get_real_time());
    g_assert_cmpint(first.listened_us, >=, 200000);
    g_assert_cmpint(first.listened_us, <, 1000000);

    geezer_player_pause(player);
    GeezerListeningSnapshot paused = listening(player);
    pump(600);
    GeezerListeningSnapshot still_paused = listening(player);
    g_assert_cmpint(still_paused.listened_us, ==, paused.listened_us);
    g_assert_cmpuint(still_paused.pauses, ==, 1);
    geezer_player_pause(player);
    g_assert_cmpuint(listening(player).pauses, ==, 1);
    geezer_player_play(player);
    pump(450);
    GeezerListeningSnapshot resumed = listening(player);
    g_assert_cmpuint(resumed.generation, ==, first.generation);
    g_assert_cmpint(resumed.started_at_us, ==, first.started_at_us);
    g_assert_cmpint(resumed.listened_us, >, paused.listened_us + 150000);
    g_assert_cmpint(resumed.listened_us, <, paused.listened_us + 550000);

    geezer_player_seek(player, 6 * G_USEC_PER_SEC);
    for (guint i = 0; i < 200 && events.seeks < 1; ++i) pump(10);
    g_assert_cmpuint(events.seeks, ==, 1);
    pump(400);
    GeezerListeningSnapshot forward = listening(player);
    g_assert_cmpint(geezer_player_get_position(player), >, 6 * G_USEC_PER_SEC);
    g_assert_cmpint(forward.listened_us, <, resumed.listened_us + 650000);
    g_assert_cmpint(forward.listened_us, >, resumed.listened_us);
    g_assert_cmpuint(forward.seeks, ==, 1);

    geezer_player_seek(player, G_USEC_PER_SEC);
    for (guint i = 0; i < 200 && events.seeks < 2; ++i) pump(10);
    g_assert_cmpuint(events.seeks, ==, 2);
    pump(400);
    GeezerListeningSnapshot backward = listening(player);
    g_assert_cmpint(backward.listened_us, >, forward.listened_us);
    g_assert_cmpint(backward.listened_us, <, forward.listened_us + 650000);
    g_assert_cmpuint(backward.seeks, ==, 2);
    g_assert_cmpuint(backward.generation, ==, first.generation);

    geezer_player_stop(player);
    GeezerListeningSnapshot stopped = listening(player);
    pump(350);
    g_assert_cmpint(listening(player).listened_us, ==, stopped.listened_us);
    g_assert_cmpuint(listening(player).generation, ==, first.generation);
    geezer_player_play(player);
    GeezerListeningSnapshot restarting = listening(player);
    g_assert_cmpuint(restarting.generation, >, first.generation);
    g_assert_false(restarting.started);
    g_assert_cmpint(restarting.listened_us, ==, 0);
    g_assert_cmpuint(restarting.pauses, ==, 0);
    g_assert_cmpuint(restarting.seeks, ==, 0);
    wait_listening(player);
    pump(300);
    g_assert_cmpint(listening(player).listened_us, >, 0);
    g_assert_cmpint(listening(player).listened_us, <, stopped.listened_us);
    g_assert_cmpuint(events.errors, ==, 0);
    g_object_unref(player); pump(20);
    g_free(events.last_error); g_free(uri);
    g_unlink(path); g_rmdir(directory); g_free(path); g_free(directory);
}

static void test_listening_load_eos(void)
{
    GError *error = NULL;
    gchar *directory = g_dir_make_tmp("geezer-listen-eos-XXXXXX", &error);
    g_assert_no_error(error);
    gchar *path = make_wav(directory, "one.wav", 1);
    gchar *uri = g_filename_to_uri(path, NULL, &error);
    g_assert_no_error(error);
    Events events = {0};
    GeezerPlayer *player = new_player(&events);
    g_assert_true(geezer_player_load_at(player, uri, NULL, NULL, 0, 0, FALSE, &error));
    g_assert_no_error(error);
    geezer_player_pause(player);
    wait_ready(player, &events);
    pump(300);
    GeezerListeningSnapshot preroll = listening(player);
    g_assert_false(preroll.started);
    g_assert_false(preroll.completed);
    g_assert_cmpint(preroll.listened_us, ==, 0);
    g_assert_cmpuint(preroll.pauses, ==, 0);
    geezer_player_play(player);
    for (guint i = 0; i < 300 && !events.ended; ++i) pump(10);
    g_assert_cmpuint(events.ended, ==, 1);
    GeezerListeningSnapshot ended = listening(player);
    g_assert_true(ended.started);
    g_assert_true(ended.completed);
    g_assert_cmpint(ended.listened_us, >, 750000);
    g_assert_cmpint(ended.listened_us, <=, G_USEC_PER_SEC + 10000);
    pump(300);
    g_assert_cmpint(listening(player).listened_us, ==, ended.listened_us);
    g_assert_false(geezer_player_resume(player));
    geezer_player_pause(player);
    g_assert_cmpint(geezer_player_get_state(player), ==, GEEZER_PLAYER_STOPPED);
    g_assert_cmpuint(listening(player).generation, ==, ended.generation);
    g_assert_true(listening(player).completed);
    geezer_player_play(player);
    g_assert_cmpuint(listening(player).generation, >, ended.generation);
    g_assert_false(listening(player).completed);
    for (guint i = 0; i < 300 && events.ended < 2; ++i) pump(10);
    g_assert_cmpuint(events.ended, ==, 2);
    g_assert_cmpint(listening(player).listened_us, >, 750000);
    g_assert_cmpint(listening(player).listened_us, <=, G_USEC_PER_SEC + 10000);

    g_assert_true(geezer_player_load_at(player, "file:///nonexistent/listening-missing.wav",
                                        NULL, NULL, 0, 0, FALSE, &error));
    g_assert_no_error(error);
    for (guint i = 0; i < 300 && !events.errors; ++i) pump(10);
    g_assert_cmpuint(events.errors, ==, 1);
    GeezerListeningSnapshot failed = listening(player);
    g_assert_cmpuint(failed.generation, >, ended.generation);
    g_assert_false(failed.started);
    g_assert_false(failed.completed);
    g_assert_cmpint(failed.listened_us, ==, 0);
    g_object_unref(player); pump(20);
    g_free(events.last_error); g_free(uri);
    g_unlink(path); g_rmdir(directory); g_free(path); g_free(directory);
}

typedef struct {
    AudioPeer peer;
    atomic_bool enabled, stalled, resume;
    guint delay_ms;
} ListeningPeer;

/* Typefinding can read arbitrary middle/tail offsets before playback. Enable
 * the stalled response only after the first real playback observation. */
static gpointer listening_stall_peer_run(gpointer data)
{
    ListeningPeer *fixture = data;
    AudioPeer *peer = &fixture->peer;
    while (!atomic_load(&peer->stop)) {
        gchar request[8192] = {0};
        gsize used = 0;
        while (!strstr(request, "\r\n\r\n") && used < sizeof request - 1) {
            ssize_t n = recv(peer->socket, request + used, sizeof request - 1 - used, 0);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return NULL;
            used += (gsize)n;
        }
        gchar *range = strstr(request, "Range: bytes=");
        guint64 start, end;
        g_assert_nonnull(range);
        g_assert_cmpint(sscanf(range, "Range: bytes=%" SCNu64 "-%" SCNu64, &start, &end), ==, 2);
        atomic_fetch_add(&peer->requests, 1);
        if (atomic_exchange(&fixture->enabled, FALSE)) {
            atomic_store(&fixture->stalled, TRUE);
            gint64 until = g_get_monotonic_time() +
                fixture->delay_ms * G_TIME_SPAN_MILLISECOND;
            while (!atomic_load(&peer->stop) &&
                   !atomic_load(&fixture->resume) &&
                   (!fixture->delay_ms || g_get_monotonic_time() < until))
                g_usleep(1000);
            if (atomic_load(&peer->stop)) return NULL;
        }
        end = MIN(end, peer->length - 1);
        g_assert_cmpuint(start, <, peer->length);
        gchar header[512];
        g_snprintf(header, sizeof header, "HTTP/1.1 206 Partial Content\r\n"
            "Content-Range: bytes %" G_GUINT64_FORMAT "-%" G_GUINT64_FORMAT "/%zu\r\n"
            "Content-Length: %" G_GUINT64_FORMAT "\r\nConnection: keep-alive\r\n\r\n",
            start, end, peer->length, end - start + 1);
        if (!audio_send_all(peer->socket, header, strlen(header)) ||
            !audio_send_all(peer->socket, peer->data + start, (gsize)(end - start + 1))) break;
    }
    return NULL;
}

typedef struct {
    GMutex mutex;
    gint64 last_at, last_duration, worst_lateness;
    GstClockTime end;
    guint64 bytes;
    gboolean discontinuity;
} ClockedAudio;

static void assert_stream_buffer_bound(GeezerPlayer *player)
{
    GstElement *pipeline = player_pipeline_ref(player);
    GstIterator *iterator = gst_bin_iterate_recurse(GST_BIN(pipeline));
    GValue value = G_VALUE_INIT;
    guint buffering_queues = 0;
    gboolean done = FALSE;
    while (!done) {
        switch (gst_iterator_next(iterator, &value)) {
        case GST_ITERATOR_OK: {
            GstElement *element = g_value_get_object(&value);
            GstElementFactory *factory = gst_element_get_factory(element);
            const gchar *name = factory ?
                gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory)) : "";
            if (!strcmp(name, "multiqueue") || !strcmp(name, "queue2")) {
                gboolean buffering = FALSE;
                g_object_get(element, "use-buffering", &buffering, NULL);
                if (buffering) {
                    guint limit = 0;
                    g_object_get(element, "max-size-bytes", &limit, NULL);
                    g_assert_cmpuint(limit, >, 0);
                    g_assert_cmpuint(limit, <=, 2u * 1024u * 1024u);
                    ++buffering_queues;
                }
            }
            g_value_reset(&value);
            break;
        }
        case GST_ITERATOR_RESYNC:
            buffering_queues = 0;
            gst_iterator_resync(iterator);
            break;
        case GST_ITERATOR_DONE: done = TRUE; break;
        case GST_ITERATOR_ERROR: g_assert_not_reached();
        }
    }
    if (G_VALUE_TYPE(&value)) g_value_unset(&value);
    gst_iterator_free(iterator);
    gst_object_unref(pipeline);
    g_assert_cmpuint(buffering_queues, >, 0);
    g_test_message("Native buffering: %u queue(s), each capped at no more than 2 MiB",
                   buffering_queues);
}

static void clocked_handoff(GstElement *sink, GstBuffer *buffer, GstPad *pad,
                            ClockedAudio *audio)
{
    (void)sink; (void)pad;
    gint64 now = g_get_monotonic_time();
    g_mutex_lock(&audio->mutex);
    if (audio->last_at)
        audio->worst_lateness = MAX(audio->worst_lateness,
                                   now - audio->last_at - audio->last_duration);
    if (!GST_BUFFER_PTS_IS_VALID(buffer) || !GST_BUFFER_DURATION_IS_VALID(buffer) ||
        GST_BUFFER_PTS(buffer) != audio->end)
        audio->discontinuity = TRUE;
    audio->last_at = now;
    audio->last_duration = GST_BUFFER_DURATION(buffer) / GST_USECOND;
    audio->end = GST_BUFFER_PTS(buffer) + GST_BUFFER_DURATION(buffer);
    audio->bytes += gst_buffer_get_size(buffer);
    g_mutex_unlock(&audio->mutex);
}

static void test_delayed_range_continuity(void)
{
    GError *error = NULL;
    gchar *directory = g_dir_make_tmp("geezer-continuity-XXXXXX", &error);
    g_assert_no_error(error);
    const guint rate = 192000, seconds = 8;
    gchar *path = make_wav_rate(directory, "continuity.wav", seconds, rate);
    gchar *wave = NULL;
    gsize length;
    g_assert_true(g_file_get_contents(path, &wave, &length, &error));
    g_assert_no_error(error);
    audio_encrypt((guint8 *)wave, length);
    int sockets[2];
    g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets), ==, 0);
    ListeningPeer fixture = {.peer={.socket=sockets[1], .data=(guint8 *)wave,
                                    .length=length}, .delay_ms=3000};
    atomic_init(&fixture.peer.stop, FALSE); atomic_init(&fixture.peer.requests, 0);
    atomic_init(&fixture.enabled, FALSE); atomic_init(&fixture.stalled, FALSE);
    atomic_init(&fixture.resume, FALSE);
    GThread *server = g_thread_new("continuity-peer", listening_stall_peer_run, &fixture);
    Events events = {0};
    GeezerPlayer *player = new_player(&events);
    GstElement *sink = geezer_player_test_audio_sink_ref(player);
    ClockedAudio audio = {0};
    g_mutex_init(&audio.mutex);
    g_object_set(sink, "signal-handoffs", TRUE, NULL);
    g_signal_connect(sink, "handoff", G_CALLBACK(clocked_handoff), &audio);
    geezer_player_test_connect_fd(player, sockets[0]);
    g_assert_true(geezer_player_load_at(player, "https://media.invalid/continuity",
                                        "123456", "0123456789abcdef", 0, 0, FALSE, &error));
    g_assert_no_error(error);
    wait_listening(player);
    assert_stream_buffer_bound(player);
    atomic_store(&fixture.enabled, TRUE);
    for (guint i = 0; i < 1200 && !events.ended && !events.errors; ++i) pump(10);
    g_assert_true(atomic_load(&fixture.stalled));
    g_assert_cmpuint(events.errors, ==, 0);
    g_assert_cmpuint(events.ended, ==, 1);
    g_object_unref(player); pump(20);
    gst_object_unref(sink);
    g_test_message("Delayed range: %.3f seconds, %" G_GUINT64_FORMAT
                   " decoded bytes; worst output lateness %.1f ms",
                   (double)audio.end / GST_SECOND, audio.bytes,
                   audio.worst_lateness / 1000.0);
    g_assert_false(audio.discontinuity);
    g_assert_cmpuint(audio.end, ==, seconds * GST_SECOND);
    g_assert_cmpuint(audio.bytes, ==, seconds * rate * 2u);
    /* Allow ordinary scheduler jitter, but not the injected three-second
     * interruption. This observes a clocked sink, not extrapolated position. */
    g_assert_cmpint(audio.worst_lateness, <, 250000);
    g_mutex_clear(&audio.mutex);
    atomic_store(&fixture.peer.stop, TRUE);
    shutdown(sockets[0], SHUT_RDWR); shutdown(sockets[1], SHUT_RDWR);
    g_thread_join(server);
    close(sockets[0]); close(sockets[1]);
    g_free(events.last_error); g_free(wave);
    g_unlink(path); g_rmdir(directory); g_free(path); g_free(directory);
}

static void amplitude_handoff(GstElement *sink, GstBuffer *buffer, GstPad *pad,
                              atomic_int *amplitude)
{
    (void)sink;
    GstCaps *caps = gst_pad_get_current_caps(pad);
    g_assert_nonnull(caps);
    g_assert_cmpstr(gst_structure_get_string(gst_caps_get_structure(caps, 0), "format"),
                    ==, "S16LE");
    gst_caps_unref(caps);
    GstMapInfo map;
    g_assert_true(gst_buffer_map(buffer, &map, GST_MAP_READ));
    gint peak = 0;
    for (gsize i = 0; i + 1 < map.size; i += 2) {
        gint16 sample;
        memcpy(&sample, map.data + i, sizeof sample);
        peak = MAX(peak, ABS(GINT16_FROM_LE(sample)));
    }
    gst_buffer_unmap(buffer, &map);
    atomic_store(amplitude, peak);
}

static void test_software_volume(void)
{
    GError *error = NULL;
    gchar *directory = g_dir_make_tmp("geezer-volume-XXXXXX", &error);
    g_assert_no_error(error);
    gchar *path = make_wav(directory, "volume.wav", 8);
    gchar *wave = NULL;
    gsize length;
    g_assert_true(g_file_get_contents(path, &wave, &length, &error));
    g_assert_no_error(error);
    for (gsize i = 44; i < length; i += 2) put16((guint8 *)wave + i, 16000);
    g_assert_true(g_file_set_contents(path, wave, length, &error));
    g_assert_no_error(error);
    g_free(wave);
    gchar *uri = g_filename_to_uri(path, NULL, &error);
    g_assert_no_error(error);
    Events events = {0};
    GeezerPlayer *player = new_player(&events);
    GstElement *sink = geezer_player_test_audio_sink_ref(player);
    atomic_int amplitude;
    atomic_init(&amplitude, -1);
    g_object_set(sink, "signal-handoffs", TRUE, NULL);
    g_signal_connect(sink, "handoff", G_CALLBACK(amplitude_handoff), &amplitude);
    geezer_player_set_volume(player, 0.5);
    g_assert_true(geezer_player_load_at(player, uri, NULL, NULL, 0, 0, FALSE, &error));
    g_assert_no_error(error);
    for (guint i = 0; i < 300 && atomic_load(&amplitude) != 8000; ++i) pump(10);
    g_assert_cmpint(atomic_load(&amplitude), ==, 8000);
    geezer_player_set_volume(player, 0.25);
    for (guint i = 0; i < 300 && atomic_load(&amplitude) != 4000; ++i) pump(10);
    g_assert_cmpint(atomic_load(&amplitude), ==, 4000);
    geezer_player_set_volume(player, 0.0);
    for (guint i = 0; i < 300 && atomic_load(&amplitude) != 0; ++i) pump(10);
    g_assert_cmpint(atomic_load(&amplitude), ==, 0);
    g_assert_cmpuint(events.errors, ==, 0);
    g_object_unref(player); pump(20);
    gst_object_unref(sink);
    g_free(events.last_error); g_free(uri);
    g_unlink(path); g_rmdir(directory); g_free(path); g_free(directory);
}

static void test_listening_starved_stream(void)
{
    GError *error = NULL;
    gchar *directory = g_dir_make_tmp("geezer-listen-stall-XXXXXX", &error);
    g_assert_no_error(error);
    /* The high sample rate crosses cache windows quickly without needing a
     * long real-time wait for the deliberately starved HTTP response. */
    gchar *path = make_wav_rate(directory, "stall.wav", 16, 192000);
    gchar *wave = NULL;
    gsize length;
    g_assert_true(g_file_get_contents(path, &wave, &length, &error));
    g_assert_no_error(error);
    audio_encrypt((guint8 *)wave, length);
    int sockets[2];
    g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets), ==, 0);
    ListeningPeer fixture = {.peer={.socket=sockets[1], .data=(guint8 *)wave, .length=length}};
    AudioPeer *peer = &fixture.peer;
    atomic_init(&peer->stop, FALSE); atomic_init(&peer->requests, 0);
    atomic_init(&fixture.enabled, FALSE); atomic_init(&fixture.stalled, FALSE);
    atomic_init(&fixture.resume, FALSE);
    GThread *server = g_thread_new("listen-stall-peer", listening_stall_peer_run, &fixture);
    Events events = {0};
    GeezerPlayer *player = new_player(&events);
    geezer_player_test_connect_fd(player, sockets[0]);
    g_assert_true(geezer_player_load_at(player, "https://media.invalid/listen-stall",
                                        "123456", "0123456789abcdef", 0, 0, FALSE, &error));
    g_assert_no_error(error);
    wait_listening(player);
    atomic_store(&fixture.enabled, TRUE);
    for (guint i = 0; i < 300 && !atomic_load(&fixture.stalled); ++i) pump(10);
    g_assert_true(atomic_load(&fixture.stalled));
    GeezerListeningSnapshot starved = listening(player), later = starved;
    gboolean stopped_growing = FALSE;
    /* Allow the bounded native network reserve and existing decoder/sink
     * queues to drain before checking that silence cannot accrue a listen. */
    for (guint i = 0; i < 16; ++i) {
        starved = later;
        pump(650);
        later = listening(player);
        if (later.listened_us == starved.listened_us) { stopped_growing = TRUE; break; }
    }
    g_assert_true(stopped_growing);
    gint64 position_before = geezer_player_get_position(player);
    pump(650);
    later = listening(player);
    g_test_message("Starved stream: position %" G_GINT64_FORMAT " -> %" G_GINT64_FORMAT
                   " us; listened %" G_GINT64_FORMAT " -> %" G_GINT64_FORMAT " us",
                   position_before, geezer_player_get_position(player),
                   starved.listened_us, later.listened_us);
    g_assert_cmpint(starved.listened_us, >, 300000);
    g_assert_cmpint(later.listened_us - starved.listened_us, <, 15000);
    g_assert_cmpuint(events.errors, ==, 0);
    g_assert_cmpuint(events.ended, ==, 0);
    /* A long shortage enters rebuffering. User Pause during that shortage
     * must survive completion, and neither pause nor the seek below may be
     * counted as listening. */
    geezer_player_pause(player);
    GeezerListeningSnapshot paused = listening(player);
    atomic_store(&fixture.resume, TRUE);
    pump(500);
    g_assert_cmpint(geezer_player_get_state(player), ==, GEEZER_PLAYER_PAUSED);
    g_assert_cmpint(listening(player).listened_us, ==, paused.listened_us);
    geezer_player_seek(player, 2 * G_USEC_PER_SEC);
    for (guint i = 0; i < 500 && !events.seeks; ++i) pump(10);
    g_assert_cmpuint(events.seeks, ==, 1);
    g_assert_cmpint(listening(player).listened_us, ==, paused.listened_us);
    g_assert_cmpint(geezer_player_get_state(player), ==, GEEZER_PLAYER_PAUSED);
    geezer_player_play(player);
    for (guint i = 0; i < 500 && listening(player).listened_us <= paused.listened_us; ++i)
        pump(10);
    g_assert_cmpint(listening(player).listened_us, >, paused.listened_us);
    g_assert_cmpuint(events.errors, ==, 0);
    g_assert_cmpuint(events.ended, ==, 0);
    /* Stall another request and verify that Stop/disposal cancels it instead
     * of waiting for the range transfer's network timeout. */
    atomic_store(&fixture.resume, FALSE);
    atomic_store(&fixture.stalled, FALSE);
    atomic_store(&fixture.enabled, TRUE);
    for (guint i = 0; i < 600 && !atomic_load(&fixture.stalled); ++i) pump(10);
    g_assert_true(atomic_load(&fixture.stalled));
    gint64 stopped_at = g_get_monotonic_time();
    geezer_player_stop(player);
    g_object_unref(player); pump(20);
    g_assert_cmpint(g_get_monotonic_time() - stopped_at, <, 750000);
    atomic_store(&peer->stop, TRUE);
    shutdown(sockets[0], SHUT_RDWR); shutdown(sockets[1], SHUT_RDWR);
    g_thread_join(server);
    close(sockets[0]); close(sockets[1]);
    g_free(events.last_error); g_free(wave);
    g_unlink(path); g_rmdir(directory); g_free(path); g_free(directory);
}

typedef struct {
    GMainContext *context;
    guint64 generation;
    guint changes;
    gint64 last_position;
    gboolean reenter;
    GString *events;
} NotificationLog;

static void notification_changed(GeezerPlayer *player, NotificationLog *log)
{
    g_assert_true(g_main_context_is_owner(log->context));
    ++log->changes;
    log->last_position = geezer_player_get_position(player);
    if (log->reenter) {
        log->reenter = FALSE;
        for (guint i = 1; i <= 2; ++i) {
            geezer_player_test_notification_state(player, log->generation, log->last_position + i);
            geezer_player_test_notify(player, log->generation, "changed", NULL, 0);
        }
        gboolean pending = FALSE;
        geezer_player_test_changed_sources(player, &pending);
        g_assert_true(pending);
    }
}

static void notification_eos(GeezerPlayer *player, NotificationLog *log)
{
    (void)player;
    g_assert_true(g_main_context_is_owner(log->context));
    g_string_append(log->events, "eos;");
}

static void notification_error(GeezerPlayer *player, const gchar *message, NotificationLog *log)
{
    (void)player;
    g_assert_true(g_main_context_is_owner(log->context));
    g_string_append_printf(log->events, "error:%s;", message);
}

static void notification_seeked(GeezerPlayer *player, gint64 position, NotificationLog *log)
{
    (void)player;
    g_assert_true(g_main_context_is_owner(log->context));
    g_string_append_printf(log->events, "seek:%" G_GINT64_FORMAT ";", position);
}

static GeezerPlayer *notification_player(NotificationLog *log)
{
    log->context = g_main_context_new();
    log->events = g_string_new(NULL);
    g_main_context_push_thread_default(log->context);
    /* The notification channel can be exercised independently of pipeline
     * timing. This is the actual player type and dispatcher, with no engine. */
    GeezerPlayer *player = g_object_new(GEEZER_TYPE_PLAYER, NULL);
    g_main_context_pop_thread_default(log->context);
    g_signal_connect(player, "changed", G_CALLBACK(notification_changed), log);
    g_signal_connect(player, "end-of-stream", G_CALLBACK(notification_eos), log);
    g_signal_connect(player, "error", G_CALLBACK(notification_error), log);
    g_signal_connect(player, "seeked", G_CALLBACK(notification_seeked), log);
    return player;
}

static void notification_log_clear(NotificationLog *log)
{
    while (g_main_context_iteration(log->context, FALSE)) {}
    g_main_context_unref(log->context);
    g_string_free(log->events, TRUE);
}

static gpointer notification_burst(gpointer data)
{
    GeezerPlayer *player = data;
    for (guint i = 1; i <= 10000; ++i) {
        geezer_player_test_notification_state(player, 1, i);
        geezer_player_test_notify(player, 1, "changed", NULL, 0);
    }
    return NULL;
}

static void test_notifications_coalesced_private(void)
{
    NotificationLog log = {.generation = 2, .reenter = TRUE};
    GeezerPlayer *player = notification_player(&log);
    GThread *producer = g_thread_new("notification-burst", notification_burst, player);
    /* Do not dispatch the private owner context until the complete burst has
     * arrived. Source creation, not only emitted signals, must stay bounded. */
    g_thread_join(producer);
    gboolean pending = FALSE;
    g_assert_cmpuint(geezer_player_test_changed_sources(player, &pending), ==, 1);
    g_assert_true(pending);
    g_assert_cmpuint(log.changes, ==, 0);
    while (g_main_context_iteration(NULL, FALSE)) {}
    g_assert_cmpuint(log.changes, ==, 0);

    /* The first source belongs to the previous load. A new sample updates its
     * generation; a later obsolete producer must not overwrite that update. */
    geezer_player_test_notification_state(player, 2, 20000);
    geezer_player_test_notify(player, 2, "changed", NULL, 0);
    geezer_player_test_notify(player, 1, "changed", NULL, 0);
    g_assert_cmpuint(geezer_player_test_changed_sources(player, NULL), ==, 1);
    while (g_main_context_iteration(log.context, FALSE)) {}
    g_assert_cmpuint(log.changes, ==, 2); /* One burst delivery + one reentrant successor. */
    g_assert_cmpint(log.last_position, ==, 20002);
    g_assert_cmpuint(geezer_player_test_changed_sources(player, &pending), ==, 2);
    g_assert_false(pending);

    geezer_player_test_notification_state(player, 3, 30000);
    geezer_player_test_notify(player, 3, "changed", NULL, 0);
    geezer_player_test_notification_state(player, 4, 40000);
    while (g_main_context_iteration(log.context, FALSE)) {}
    g_assert_cmpuint(log.changes, ==, 2); /* No current-generation sample was queued. */
    geezer_player_test_notify(player, 4, "changed", NULL, 0);
    while (g_main_context_iteration(log.context, FALSE)) {}
    g_assert_cmpuint(log.changes, ==, 3);
    g_assert_cmpint(log.last_position, ==, 40000);
    g_assert_cmpuint(geezer_player_test_changed_sources(player, &pending), ==, 4);
    g_assert_false(pending);
    g_assert_cmpuint(log.events->len, ==, 0);
    g_object_unref(player);
    notification_log_clear(&log);
}

static void test_notifications_distinct_events(void)
{
    NotificationLog log = {0};
    GeezerPlayer *player = notification_player(&log);
    geezer_player_test_notification_state(player, 7, 777);
    for (guint i = 0; i < 100; ++i)
        geezer_player_test_notify(player, 7, "changed", NULL, 0);
    const gchar *messages[] = {"first", "second"};
    for (guint i = 0; i < G_N_ELEMENTS(messages); ++i) {
        geezer_player_test_notify(player, 7, "end-of-stream", NULL, 0);
        geezer_player_test_notify(player, 7, "error", messages[i], 0);
        geezer_player_test_notify(player, 7, "seeked", NULL, (i + 1) * 111);
        geezer_player_test_notify(player, 7, "changed", NULL, 0);
    }
    /* Distinct events retain the existing generation rejection at delivery. */
    geezer_player_test_notify(player, 6, "end-of-stream", NULL, 0);
    geezer_player_test_notify(player, 6, "error", "obsolete", 0);
    geezer_player_test_notify(player, 6, "seeked", NULL, 999);
    g_assert_cmpuint(geezer_player_test_changed_sources(player, NULL), ==, 1);
    while (g_main_context_iteration(log.context, FALSE)) {}
    g_assert_cmpuint(log.changes, ==, 1);
    g_assert_cmpint(log.last_position, ==, 777);
    g_assert_cmpstr(log.events->str, ==,
        "eos;error:first;seek:111;eos;error:second;seek:222;");
    g_object_unref(player);
    notification_log_clear(&log);
}

static void notification_player_gone(gpointer data, GObject *object)
{
    (void)object;
    *(gboolean *)data = TRUE;
}

static void test_notifications_disposal(void)
{
    NotificationLog log = {0};
    GeezerPlayer *player = notification_player(&log);
    GThread *producer = g_thread_new("notification-dispose", notification_burst, player);
    g_thread_join(producer);
    geezer_player_test_notify(player, 1, "end-of-stream", NULL, 0);
    geezer_player_test_notify(player, 1, "error", "undelivered", 0);
    geezer_player_test_notify(player, 1, "seeked", NULL, 123);
    gboolean pending = FALSE, gone = FALSE;
    g_assert_cmpuint(geezer_player_test_changed_sources(player, &pending), ==, 1);
    g_assert_true(pending);
    g_object_weak_ref(G_OBJECT(player), notification_player_gone, &gone);
    g_object_run_dispose(G_OBJECT(player));
    g_assert_cmpuint(geezer_player_test_changed_sources(player, &pending), ==, 1);
    g_assert_false(pending);
    geezer_player_test_notify(player, 1, "changed", NULL, 0);
    g_assert_cmpuint(geezer_player_test_changed_sources(player, &pending), ==, 1);
    g_assert_false(pending);
    g_object_unref(player);
    g_assert_true(gone); /* Queued sources must not retain the player. */
    while (g_main_context_iteration(log.context, FALSE)) {}
    g_assert_cmpuint(log.changes, ==, 0);
    g_assert_cmpuint(log.events->len, ==, 0);
    notification_log_clear(&log);
}

/* Gapless observes the clocked final sink, independently of player identity
 * signals. Distinct PCM patterns detect stale/duplicate/omitted media; segment
 * running times detect joins and discontinuities inside every track. */
typedef struct {
    GMutex mutex;
    GstSegment segment;
    gboolean have_segment, discontinuity;
    guint64 frames, end, mismatches;
    guint seconds[2], values[2], tracks;
    gboolean reject_middle;
    gint64 last_at, last_duration, worst_lateness;
} NativeAudio;

typedef struct {
    guint count;
    guint64 token;
    GeezerListeningSnapshot previous;
} NativeTransitions;

static gchar *make_native_wav(const gchar *directory, const gchar *name,
                              guint seconds, guint16 value)
{
    gchar *path = make_wav_rate(directory, name, seconds, 48000);
    gchar *data = NULL;
    gsize size = 0;
    g_assert_true(g_file_get_contents(path, &data, &size, NULL));
    guint frames = seconds * 48000;
    for (guint i = 0; i < frames; ++i)
        put16((guint8 *)data + 44 + 2 * i, i < 480 || i >= frames - 480 ? 0 : value);
    g_assert_true(g_file_set_contents(path, data, size, NULL));
    g_free(data);
    return path;
}

static GstPadProbeReturn native_segment(GstPad *pad, GstPadProbeInfo *info, gpointer data)
{
    (void)pad;
    NativeAudio *audio = data;
    GstEvent *event = GST_PAD_PROBE_INFO_EVENT(info);
    if (GST_EVENT_TYPE(event) == GST_EVENT_SEGMENT) {
        const GstSegment *segment;
        gst_event_parse_segment(event, &segment);
        g_mutex_lock(&audio->mutex);
        audio->segment = *segment;
        audio->have_segment = segment->format == GST_FORMAT_TIME;
        g_mutex_unlock(&audio->mutex);
    }
    return GST_PAD_PROBE_OK;
}

static void native_handoff(GstElement *sink, GstBuffer *buffer, GstPad *pad,
                            NativeAudio *audio)
{
    (void)sink; (void)pad;
    GstMapInfo map;
    g_assert_true(gst_buffer_map(buffer, &map, GST_MAP_READ));
    g_assert_cmpuint(map.size % 2, ==, 0);
    gint64 now = g_get_monotonic_time();
    g_mutex_lock(&audio->mutex);
    GstClockTime running = audio->have_segment && GST_BUFFER_PTS_IS_VALID(buffer) ?
        gst_segment_to_running_time(&audio->segment, GST_FORMAT_TIME, GST_BUFFER_PTS(buffer)) : GST_CLOCK_TIME_NONE;
    if (!GST_CLOCK_TIME_IS_VALID(running) ||
        (audio->frames && llabs((gint64)running - (gint64)audio->end) > 1))
        audio->discontinuity = TRUE;
    audio->end = running + gst_util_uint64_scale(map.size / 2, GST_SECOND, 48000);
    if (audio->last_at)
        audio->worst_lateness = MAX(audio->worst_lateness, now - audio->last_at - audio->last_duration);
    audio->last_at = now;
    audio->last_duration = gst_util_uint64_scale(map.size / 2, G_USEC_PER_SEC, 48000);
    for (gsize i = 0; i < map.size; i += 2) {
        guint16 value = map.data[i] | ((guint16)map.data[i + 1] << 8);
        if (audio->reject_middle) {
            if (value != 0 && value != 1000 && value != 3000) ++audio->mismatches;
        } else {
            guint64 within = audio->frames;
            guint track = 0;
            while (track < audio->tracks && within >= audio->seconds[track] * 48000u)
                within -= audio->seconds[track++] * 48000u;
            guint16 expected = track < audio->tracks && within >= 480 &&
                within < audio->seconds[track] * 48000u - 480 ?
                (audio->values[track] ? audio->values[track] : (track + 1) * 1000) : 0;
            if (track >= audio->tracks || value != expected) ++audio->mismatches;
        }
        ++audio->frames;
    }
    g_mutex_unlock(&audio->mutex);
    gst_buffer_unmap(buffer, &map);
}

static void native_transition(GeezerPlayer *player, const GeezerPlayerTransition *transition,
                               NativeTransitions *events)
{
    (void)player;
    g_assert_cmpuint(events->count, ==, 0);
    ++events->count;
    events->token = transition->token;
    events->previous = transition->previous;
    g_assert_true(transition->previous.completed);
    g_assert_cmpuint(transition->current.generation, ==, transition->previous.generation + 1);
}

static GstElement *observe_native_audio(GeezerPlayer *player, NativeAudio *audio)
{
    g_mutex_init(&audio->mutex);
    GstElement *sink = geezer_player_test_audio_sink_ref(player);
    g_object_set(sink, "signal-handoffs", TRUE, NULL);
    g_signal_connect(sink, "handoff", G_CALLBACK(native_handoff), audio);
    GstPad *pad = gst_element_get_static_pad(sink, "sink");
    gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, native_segment, audio, NULL);
    gst_object_unref(pad);
    return sink;
}

static void native_gapless_pair(gboolean repeat, gboolean normalise)
{
    Events events = {0};
    GeezerPlayer *player = new_player(&events);
    if (normalise && !geezer_player_has_preamp(player)) {
        g_test_skip("Optional GStreamer preamp unavailable");
        g_object_unref(player); return;
    }
    GError *error = NULL;
    gchar *directory = g_dir_make_tmp("geezer-native-chain-XXXXXX", &error);
    g_assert_no_error(error);
    gchar *paths[2], *uris[2];
    const guint files = repeat ? 1 : 2;
    for (guint i = 0; i < files; ++i) {
        gchar *name = g_strdup_printf("part-%u.wav", i);
        paths[i] = make_native_wav(directory, name, 1, (i + 1) * 1000);
        uris[i] = g_filename_to_uri(paths[i], NULL, NULL); g_free(name);
    }
    NativeAudio audio = {.seconds={1,1}, .tracks=2};
    if (repeat) { audio.values[0] = audio.values[1] = 1000; }
    if (normalise) {
        geezer_player_set_normalise_volume(player, TRUE);
        audio.values[0] = 500; audio.values[1] = 250; /* Same recording, two occurrence gains. */
    }
    NativeTransitions transitions = {0};
    GstElement *sink = observe_native_audio(player, &audio);
    g_signal_connect(player, "transition", G_CALLBACK(native_transition), &transitions);
    g_assert_true(geezer_player_load_at(player, uris[0], NULL, NULL, 0, normalise ? 20 * log10(0.5) : 0, FALSE, &error));
    g_assert_true(geezer_player_prepare_next(player, 11, repeat ? uris[0] : uris[1], NULL, NULL,
                                             normalise ? 20 * log10(0.25) : 0, &error));
    g_assert_no_error(error);
    pump(30);
    GeezerListeningSnapshot initial;
    geezer_player_listening_snapshot(player, &initial);
    /* One ready successor joins without restarting the pipeline. The
     * controller's encrypted three-track fixture covers repeated handoffs. */
    for (guint i = 0; i < 600 && !events.ended && !events.errors; ++i) pump(10);
    g_test_message("Native observed transitions=%u EOS=%u frames=%" G_GUINT64_FORMAT " duration=%" G_GINT64_FORMAT, transitions.count, events.ended, audio.frames, geezer_player_get_duration(player));
    g_assert_cmpuint(events.errors, ==, 0);
    g_assert_cmpuint(events.ended, ==, 1);
    g_assert_cmpuint(transitions.count, ==, 1);
    g_assert_cmpuint(transitions.token, ==, 11);
    g_assert_cmpuint(transitions.previous.generation, ==, initial.generation);
    g_test_message("Native outgoing listen: %" G_GINT64_FORMAT " us", transitions.previous.listened_us);
    g_assert_cmpint(transitions.previous.listened_us, >, 750000);
    g_assert_cmpint(transitions.previous.listened_us, <=, G_USEC_PER_SEC);
    geezer_player_stop(player);
    g_object_unref(player); gst_object_unref(sink); pump(20);
    g_assert_cmpuint(audio.frames, ==, 96000);
    g_assert_cmpuint(audio.mismatches, ==, 0);
    g_assert_false(audio.discontinuity);
    g_assert_cmpint(audio.worst_lateness, <, 100000);
    g_test_message("Native pair: exact %" G_GUINT64_FORMAT " frames; worst delivery residual %.3f ms",
                   audio.frames, audio.worst_lateness / 1000.0);
    g_mutex_clear(&audio.mutex);
    g_free(events.last_error);
    for (guint i = 0; i < files; ++i) { g_unlink(paths[i]); g_free(paths[i]); g_free(uris[i]); }
    g_rmdir(directory); g_free(directory);
}

static void test_native_gapless_pair(void) { native_gapless_pair(FALSE, FALSE); }
static void test_native_repeat_occurrence(void) { native_gapless_pair(TRUE, FALSE); }
static void test_normalise_boundary(void) { native_gapless_pair(TRUE, TRUE); }

typedef struct {
    GeezerPlayer *player;
    gint64 displayed, resume;
    gint checked;
} RecoveryPosition;

static void check_recovery_position(GstElement *sink, GstBuffer *buffer, GstPad *pad,
                                    RecoveryPosition *sample)
{
    (void)sink; (void)pad;
    /* The positioned preroll follows the rebuilt source's zero preroll, but
     * precedes seek completion. Neither the display nor a concurrent Quit
     * should see the timeline jump back to the rebuilt source's start. */
    if (geezer_player_get_loading(sample->player) && GST_BUFFER_PTS_IS_VALID(buffer) &&
        GST_BUFFER_PTS(buffer) > 0) {
        g_assert_cmpint(geezer_player_get_position(sample->player), >=, sample->displayed);
        g_assert_cmpint(geezer_player_get_resume_position(sample->player), >=, sample->resume);
        g_atomic_int_set(&sample->checked, TRUE);
    }
}

static void test_native_replacement_and_seek(void)
{
    GError *error = NULL;
    gchar *directory = g_dir_make_tmp("geezer-native-replace-XXXXXX", &error);
    g_assert_no_error(error);
    gchar *paths[3], *uris[3];
    for (guint i = 0; i < 3; ++i) {
        gchar *name = g_strdup_printf("part-%u.wav", i);
        paths[i] = make_native_wav(directory, name, i ? 1 : 3, (i + 1) * 1000);
        uris[i] = g_filename_to_uri(paths[i], NULL, NULL); g_free(name);
    }
    Events events = {0}; NativeTransitions transitions = {0};
    GeezerPlayer *player = new_player(&events);
    NativeAudio audio = {.reject_middle=TRUE};
    GstElement *sink = observe_native_audio(player, &audio);
    g_signal_connect(player, "transition", G_CALLBACK(native_transition), &transitions);
    g_assert_true(geezer_player_load_at(player, uris[0], NULL, NULL, 0, 0, FALSE, &error));
    wait_ready(player, &events);
    GeezerListeningSnapshot initial;
    geezer_player_listening_snapshot(player, &initial);
    g_assert_true(geezer_player_prepare_next(player, 11, uris[1], NULL, NULL, 0, &error));
    for (guint i = 0; i < 250 && !geezer_player_test_next_submitted(player); ++i) pump(10);
    g_assert_true(geezer_player_test_next_submitted(player));
    g_assert_cmpuint(transitions.count, ==, 0);
    for (guint i = 0; i < 150 && geezer_player_get_position(player) < 250000; ++i) pump(10);
    RecoveryPosition sample = {
        .player = player, .displayed = geezer_player_get_position(player),
        .resume = geezer_player_get_resume_position(player)
    };
    g_assert_cmpint(sample.displayed, >=, 250000);
    g_assert_cmpint(sample.resume, >=, 250000);
    gulong handler = g_signal_connect(sink, "preroll-handoff", G_CALLBACK(check_recovery_position), &sample);
    g_assert_true(geezer_player_prepare_next(player, 33, uris[2], NULL, NULL, 0, &error));
    pump(150);
    for (guint i = 0; i < 300 && !g_atomic_int_get(&sample.checked); ++i) pump(10);
    g_assert_true(g_atomic_int_get(&sample.checked));
    g_signal_handler_disconnect(sink, handler);
    GeezerListeningSnapshot restored;
    geezer_player_listening_snapshot(player, &restored);
    g_assert_cmpuint(restored.generation, ==, initial.generation);
    g_assert_cmpuint(restored.seeks, ==, 0);
    /* Seeking while the native input is ahead must seek A, never B or C. */
    for (guint i = 0; i < 200 && !geezer_player_test_next_submitted(player); ++i) pump(10);
    g_assert_true(geezer_player_test_next_submitted(player));
    geezer_player_seek(player, G_USEC_PER_SEC);
    for (guint i = 0; i < 300 && !events.seeks && !events.errors; ++i) pump(10);
    g_assert_cmpuint(events.seeks, ==, 1);
    geezer_player_listening_snapshot(player, &restored);
    g_assert_cmpuint(restored.generation, ==, initial.generation);
    g_assert_cmpuint(restored.seeks, ==, 1);
    g_assert_cmpint(geezer_player_get_position(player), >=, G_USEC_PER_SEC);
    g_assert_true(geezer_player_prepare_next(player, 44, uris[2], NULL, NULL, 0, &error));
    for (guint i = 0; i < 600 && !events.ended && !events.errors; ++i) pump(10);
    g_assert_cmpuint(events.errors, ==, 0);
    g_assert_cmpuint(events.ended, ==, 1);
    g_assert_cmpuint(transitions.count, ==, 1);
    g_assert_cmpuint(transitions.token, ==, 44);
    g_object_unref(player); gst_object_unref(sink); pump(20);
    g_assert_cmpuint(audio.mismatches, ==, 0);
    g_mutex_clear(&audio.mutex); g_free(events.last_error);
    for (guint i = 0; i < 3; ++i) { g_unlink(paths[i]); g_free(paths[i]); g_free(uris[i]); }
    g_rmdir(directory); g_free(directory);
}

typedef enum { PENDING_IDENTITY, DELAYED_SEEK, STALE_SEEK } PendingAction;

static void test_native_pending_identity(gconstpointer data)
{
    PendingAction action = GPOINTER_TO_INT(data);
    gboolean seek = action == DELAYED_SEEK;
    GError *error = NULL;
    gchar *directory = g_dir_make_tmp("geezer-native-identity-XXXXXX", &error);
    g_assert_no_error(error);
    guint duration = seek ? 3 : 1;
    gchar *a = make_native_wav(directory, "first.wav", duration, 1000);
    gchar *b = make_native_wav(directory, "second.wav", 2, 2000);
    gchar *au = g_filename_to_uri(a, NULL, NULL), *bu = g_filename_to_uri(b, NULL, NULL);
    Events events = {0}; NativeTransitions transitions = {0};
    GeezerPlayer *player = new_player(&events);
    g_signal_connect(player, "transition", G_CALLBACK(native_transition), &transitions);
    g_assert_true(geezer_player_load_at(player, au, NULL, NULL, 0, 0, FALSE, &error));
    if (seek) {
        wait_ready(player, &events);
        geezer_player_seek(player, G_USEC_PER_SEC);
    }
    g_assert_true(geezer_player_prepare_next(player, 77, bu, NULL, NULL, 0, &error));
    g_assert_no_error(error);
    if (!seek) pump(100);
    GeezerListeningSnapshot first;
    geezer_player_listening_snapshot(player, &first);
    /* Deliberately block the owner while audio crosses the boundary. Every
     * public snapshot remains A until one explicit atomic owner adoption. */
    GeezerListeningSnapshot pending;
    gint64 deadline = g_get_monotonic_time() + 3 * G_USEC_PER_SEC;
    do {
        g_usleep(10 * G_TIME_SPAN_MILLISECOND);
        geezer_player_listening_snapshot(player, &pending);
    } while (!pending.completed && g_get_monotonic_time() < deadline);
    g_assert_cmpuint(pending.seeks, ==, seek ? 1 : 0);
    g_assert_cmpuint(transitions.count, ==, 0);
    g_assert_cmpuint(pending.generation, ==, first.generation);
    g_assert_true(pending.completed);
    g_assert_cmpint(geezer_player_get_duration(player), ==, duration * G_USEC_PER_SEC);
    if (action == STALE_SEEK) {
        geezer_player_seek(player, 1500000); /* Withdrawing A's successor adopts B. */
        g_assert_cmpint(geezer_player_get_resume_position(player), <, G_USEC_PER_SEC);
    } else geezer_player_sync_transition(player);
    g_assert_cmpuint(transitions.count, ==, 1);
    g_assert_cmpuint(transitions.token, ==, 77);
    geezer_player_listening_snapshot(player, &pending);
    g_assert_cmpuint(pending.generation, ==, first.generation + 1);
    wait_ready(player, &events);
    g_assert_cmpint(geezer_player_get_duration(player), ==, 2 * G_USEC_PER_SEC);
    while (g_main_context_iteration(NULL, FALSE)) {}
    g_assert_cmpuint(events.seeks, ==, 0); /* A's seek must never be announced on B. */
    geezer_player_stop(player); pump(30);
    g_assert_cmpuint(events.errors, ==, 0);
    g_object_unref(player); pump(10); g_free(events.last_error);
    g_unlink(a); g_unlink(b); g_rmdir(directory);
    g_free(a); g_free(b); g_free(au); g_free(bu); g_free(directory);
}

static void native_next_failed(GeezerPlayer *player, guint64 token, guint64 *failed_token)
{
    (void)player;
    *failed_token = token;
}

static void native_successor_failure(gboolean malformed)
{
    GError *error = NULL;
    gchar *directory = g_dir_make_tmp("geezer-native-failure-XXXXXX", &error);
    g_assert_no_error(error);
    gchar *a = make_native_wav(directory, "current.wav", 2, 1000);
    gchar *au = g_filename_to_uri(a, NULL, NULL);
    gchar *missing = g_build_filename(directory, malformed ? "malformed.wav" : "missing.wav", NULL);
    if (malformed) g_assert_true(g_file_set_contents(missing, "This is not an audio stream.", -1, NULL));
    gchar *bu = g_filename_to_uri(missing, NULL, NULL);
    Events events = {0}; NativeTransitions transitions = {0}; guint64 failed_token = 0;
    GeezerPlayer *player = new_player(&events);
    g_signal_connect(player, "transition", G_CALLBACK(native_transition), &transitions);
    g_signal_connect(player, "next-failed", G_CALLBACK(native_next_failed), &failed_token);
    g_assert_true(geezer_player_load_at(player, au, NULL, NULL, 0, 0, FALSE, &error));
    g_assert_true(geezer_player_prepare_next(player, 88, bu, NULL, NULL, 0, &error));
    g_assert_no_error(error);
    GeezerListeningSnapshot initial;
    geezer_player_listening_snapshot(player, &initial);
    for (guint i = 0; i < 500 && !events.ended && !events.errors; ++i) pump(10);
    g_test_message("Speculative failure: token=%" G_GUINT64_FORMAT ", current errors=%u, EOS=%u",
                   failed_token, events.errors, events.ended);
    g_assert_cmpuint(failed_token, ==, 88);
    g_assert_cmpuint(events.errors, ==, 0);
    g_assert_cmpuint(events.ended, ==, 1);
    g_assert_cmpuint(transitions.count, ==, 0);
    GeezerListeningSnapshot final;
    geezer_player_listening_snapshot(player, &final);
    g_assert_cmpuint(final.generation, ==, initial.generation);
    g_assert_cmpuint(final.seeks, ==, 0);
    g_assert_true(final.completed);
    g_object_unref(player); pump(10); g_free(events.last_error);
    g_unlink(a); if (malformed) g_unlink(missing); g_rmdir(directory);
    g_free(a); g_free(au); g_free(bu); g_free(missing); g_free(directory);
}

static void test_native_successor_failure(void) { native_successor_failure(FALSE); }
static void test_native_successor_format_failure(void) { native_successor_failure(TRUE); }

static void test_native_preparation_coalesced(void)
{
    GError *error = NULL;
    gchar *directory = g_dir_make_tmp("geezer-native-coalesce-XXXXXX", &error);
    g_assert_no_error(error);
    gchar *old = make_native_wav(directory, "old.wav", 8, 1000);
    gchar *a = make_native_wav(directory, "current.wav", 1, 1000);
    gchar *b = make_native_wav(directory, "next.wav", 1, 2000);
    gchar *ou = g_filename_to_uri(old, NULL, NULL);
    gchar *au = g_filename_to_uri(a, NULL, NULL), *bu = g_filename_to_uri(b, NULL, NULL);
    Events events = {0}; NativeTransitions transitions = {0};
    GeezerPlayer *player = new_player(&events);
    g_signal_connect(player, "transition", G_CALLBACK(native_transition), &transitions);
    g_assert_true(geezer_player_load_at(player, ou, NULL, NULL, 0, 0, FALSE, &error));
    wait_ready(player, &events);
    BufferingGate gate = {0};
    g_mutex_init(&gate.mutex); g_cond_init(&gate.condition);
    geezer_player_test_before_buffering(player, before_buffering, &gate);
    GstElement *pipeline = player_pipeline_ref(player);
    GstBus *bus = gst_element_get_bus(pipeline);
    g_assert_true(gst_bus_post(bus, gst_message_new_buffering(GST_OBJECT(pipeline), 100)));
    gst_object_unref(bus); gst_object_unref(pipeline);
    g_mutex_lock(&gate.mutex);
    gint64 until = g_get_monotonic_time() + 2 * G_TIME_SPAN_SECOND;
    while (!gate.entered && g_cond_wait_until(&gate.condition, &gate.mutex, until)) {}
    g_assert_true(gate.entered);
    g_mutex_unlock(&gate.mutex);
    for (guint i = 1; i <= 1000; ++i) {
        g_assert_true(geezer_player_prepare_next(player, i, bu, NULL, NULL, 0, &error));
        g_assert_no_error(error);
    }
    /* Count the actual command queue while its consumer is gated. */
    g_assert_cmpint(geezer_player_test_queued_commands(player), ==, 1);
    g_assert_true(geezer_player_load_at(player, au, NULL, NULL, 0, 0, FALSE, &error));
    g_assert_true(geezer_player_prepare_next(player, 1001, bu, NULL, NULL, 0, &error));
    g_assert_no_error(error);
    g_assert_cmpint(geezer_player_test_queued_commands(player), ==, 2); /* one ARM, one Load */
    g_mutex_lock(&gate.mutex); gate.release = TRUE; g_cond_signal(&gate.condition); g_mutex_unlock(&gate.mutex);
    for (guint i = 0; i < 500 && !events.ended && !events.errors; ++i) pump(10);
    g_assert_cmpuint(events.errors, ==, 0);
    g_assert_cmpuint(events.ended, ==, 1);
    g_assert_cmpuint(transitions.count, ==, 1);
    g_assert_cmpuint(transitions.token, ==, 1001);
    g_object_unref(player); pump(10); g_free(events.last_error);
    g_cond_clear(&gate.condition); g_mutex_clear(&gate.mutex);
    g_unlink(old); g_unlink(a); g_unlink(b); g_rmdir(directory);
    g_free(old); g_free(a); g_free(b); g_free(ou); g_free(au); g_free(bu); g_free(directory);
}

static void test_native_stopped_replay(void)
{
    GError *error = NULL;
    gchar *directory = g_dir_make_tmp("geezer-native-replay-XXXXXX", &error);
    g_assert_no_error(error);
    gchar *a = make_native_wav(directory, "current.wav", 2, 1000);
    gchar *b = make_native_wav(directory, "future.wav", 1, 2000);
    gchar *au = g_filename_to_uri(a, NULL, NULL), *bu = g_filename_to_uri(b, NULL, NULL);
    Events events = {0}; NativeTransitions transitions = {0};
    NativeAudio audio = {.reject_middle=TRUE};
    GeezerPlayer *player = new_player(&events);
    GstElement *sink = observe_native_audio(player, &audio);
    g_signal_connect(player, "transition", G_CALLBACK(native_transition), &transitions);
    g_assert_true(geezer_player_load_at(player, au, NULL, NULL, 0, 0, FALSE, &error));
    g_assert_true(geezer_player_prepare_next(player, 99, bu, NULL, NULL, 0, &error));
    g_assert_no_error(error);
    GeezerListeningSnapshot initial;
    geezer_player_listening_snapshot(player, &initial);
    for (guint i = 0; i < 250 && !geezer_player_test_next_submitted(player); ++i) pump(10);
    g_assert_true(geezer_player_test_next_submitted(player));
    g_assert_cmpuint(transitions.count, ==, 0);
    geezer_player_stop(player);
    geezer_player_play(player);
    GeezerListeningSnapshot replay;
    geezer_player_listening_snapshot(player, &replay);
    g_assert_cmpuint(replay.generation, ==, initial.generation + 1);
    for (guint i = 0; i < 500 && !events.ended && !events.errors; ++i) pump(10);
    g_assert_cmpuint(events.errors, ==, 0);
    g_assert_cmpuint(events.ended, ==, 1);
    g_assert_cmpuint(transitions.count, ==, 0);
    geezer_player_listening_snapshot(player, &replay);
    g_assert_true(replay.completed);
    g_assert_cmpint(replay.listened_us, >, G_USEC_PER_SEC);
    g_object_unref(player); gst_object_unref(sink); pump(10);
    g_assert_cmpuint(audio.mismatches, ==, 0); /* The native pending URI was never played. */
    g_mutex_clear(&audio.mutex); g_free(events.last_error);
    g_unlink(a); g_unlink(b); g_rmdir(directory);
    g_free(a); g_free(b); g_free(au); g_free(bu); g_free(directory);
}

/* Independent tones on the two channels distinguish a high-frequency cut
 * from a volume change. Use full-precision samples for the float WAVs: an
 * unintended conversion through S16 should fail even at unity gain. */
enum { EQ_RATE = 48000 };
typedef struct { const gchar *name; guint width; } EqFormat;
static const EqFormat eq_formats[] = {{"S16LE", 2}, {"F32LE", 4}, {"F64LE", 8}};
static const EqFormat eq_s24_sink = {"S24LE", 3};

static gchar *make_eq_wav(const gchar *directory, const EqFormat *format, guint frames)
{
    guint stride = 2 * format->width, bytes = frames * stride;
    guint8 *wave = g_malloc(44 + bytes);
    memcpy(wave, "RIFF", 4); put32(wave + 4, bytes + 36);
    memcpy(wave + 8, "WAVEfmt ", 8); put32(wave + 16, 16);
    put16(wave + 20, format->width == 2 ? 1 : 3); put16(wave + 22, 2);
    put32(wave + 24, EQ_RATE); put32(wave + 28, EQ_RATE * stride);
    put16(wave + 32, stride); put16(wave + 34, format->width * 8);
    memcpy(wave + 36, "data", 4); put32(wave + 40, bytes);
    for (guint i = 0; i < frames; ++i) {
        for (guint ch = 0; ch < 2; ++ch) {
            guint period = ch ? 8 : 640; /* 6 kHz and 75 Hz at 48 kHz */
            gdouble value = 0.5 * sin(2 * G_PI * (i % period) / period);
            guint8 *dst = wave + 44 + i * stride + ch * format->width;
            /* A conventional 44-byte WAV header need not align a double. */
            _Alignas(guint64) guint8 wire[8];
            if (format->width == 2) put16(wire, (gint16)lround(value * 32767));
            else if (format->width == 4) GST_WRITE_FLOAT_LE(wire, (gfloat)value);
            else GST_WRITE_DOUBLE_LE(wire, value);
            memcpy(dst, wire, format->width);
        }
    }
    gchar *path = g_build_filename(directory, "tones.wav", NULL);
    g_assert_true(g_file_set_contents(path, (gchar *)wave, 44 + bytes, NULL));
    g_free(wave);
    return path;
}

typedef struct {
    const EqFormat *format;
    GByteArray *pcm;       /* Written only by handoff; read after shutdown. */
    gint rendered_frames;  /* Atomic progress for owner-context live toggles. */
} EqCapture;

static void eq_handoff(GstElement *sink, GstBuffer *buffer, GstPad *pad, EqCapture *capture)
{
    (void)sink;
    GstCaps *caps = gst_pad_get_current_caps(pad);
    g_assert_nonnull(caps);
    const GstStructure *s = gst_caps_get_structure(caps, 0);
    gint rate, channels;
    g_assert_cmpstr(gst_structure_get_string(s, "format"), ==, capture->format->name);
    g_assert_true(gst_structure_get_int(s, "rate", &rate) && rate == EQ_RATE);
    g_assert_true(gst_structure_get_int(s, "channels", &channels) && channels == 2);
    gst_caps_unref(caps);

    guint stride = capture->format->width * 2;
    GstEvent *event = gst_pad_get_sticky_event(pad, GST_EVENT_SEGMENT, 0);
    g_assert_nonnull(event);
    const GstSegment *segment;
    gst_event_parse_segment(event, &segment);
    GstClockTime running = gst_segment_to_running_time(segment, GST_FORMAT_TIME, GST_BUFFER_PTS(buffer));
    GstClockTime expected = gst_util_uint64_scale(capture->pcm->len / stride, GST_SECOND, EQ_RATE);
    g_assert_true(GST_CLOCK_TIME_IS_VALID(running));
    g_assert_cmpint(llabs((gint64)running - (gint64)expected), <=, 1);
    gst_event_unref(event);
    GstMapInfo map;
    g_assert_true(gst_buffer_map(buffer, &map, GST_MAP_READ));
    g_assert_cmpuint(map.size % stride, ==, 0);
    g_byte_array_append(capture->pcm, map.data, map.size);
    gst_buffer_unmap(buffer, &map);
    g_atomic_int_set(&capture->rendered_frames, capture->pcm->len / stride);
}

/* Model a device that only accepts packed S24. No test-side converter: both
 * the reference and the production graph must negotiate with the sink. */
static GstPadProbeReturn eq_device_caps(GstPad *pad, GstPadProbeInfo *info, gpointer data)
{
    (void)pad;
    GstQuery *query = GST_PAD_PROBE_INFO_QUERY(info);
    GstCaps *device = data, *filter = NULL;
    if (GST_QUERY_TYPE(query) == GST_QUERY_CAPS) {
        gst_query_parse_caps(query, &filter);
        GstCaps *result = filter ? gst_caps_intersect(filter, device) : gst_caps_ref(device);
        gst_query_set_caps_result(query, result);
        gst_caps_unref(result);
    } else if (GST_QUERY_TYPE(query) == GST_QUERY_ACCEPT_CAPS) {
        gst_query_parse_accept_caps(query, &filter);
        gst_query_set_accept_caps_result(query, gst_caps_is_subset(filter, device));
    } else return GST_PAD_PROBE_OK;
    return GST_PAD_PROBE_HANDLED;
}

static void eq_observe(GstElement *sink, EqCapture *capture, gboolean clocked)
{
    if (capture->format == &eq_s24_sink) {
        GstPad *pad = gst_element_get_static_pad(sink, "sink");
        gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_QUERY_DOWNSTREAM, eq_device_caps,
            gst_caps_from_string("audio/x-raw,format=S24LE,layout=interleaved,rate=48000,channels=2"),
            (GDestroyNotify)gst_caps_unref);
        gst_object_unref(pad);
    }
    g_object_set(sink, "sync", clocked, "signal-handoffs", TRUE, NULL);
    g_signal_connect(sink, "handoff", G_CALLBACK(eq_handoff), capture);
}

static void eq_reference(const gchar *uri, gdouble volume, EqCapture *capture)
{
    GstElement *pipeline = gst_element_factory_make("playbin3", NULL);
    GstElement *sink = gst_element_factory_make("fakesink", NULL);
    gst_object_ref_sink(sink);
    eq_observe(sink, capture, FALSE);
    g_object_set(pipeline, "uri", uri, "audio-sink", sink, "volume", volume, NULL);
    gst_object_unref(sink);
    GstBus *bus = gst_element_get_bus(pipeline);
    g_assert_cmpint(gst_element_set_state(pipeline, GST_STATE_PLAYING), !=, GST_STATE_CHANGE_FAILURE);
    GstMessage *message = gst_bus_timed_pop_filtered(bus, 5 * GST_SECOND, GST_MESSAGE_EOS | GST_MESSAGE_ERROR);
    g_assert_nonnull(message);
    if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ERROR) {
        GError *error = NULL;
        gst_message_parse_error(message, &error, NULL);
        g_error("Filterless reference: %s", error->message);
    }
    gst_message_unref(message);
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(bus); gst_object_unref(pipeline);
}

static gboolean eq_available(GeezerPlayer *player)
{
    g_autoptr(GstElementFactory) eq = gst_element_factory_find("equalizer-10bands");
    g_autoptr(GstElementFactory) preamp = gst_element_factory_find("audioamplify");
    g_assert_cmpint(geezer_player_has_equaliser(player), ==, (eq && preamp));
    if (!eq || !preamp) {
        g_test_skip("Optional GStreamer equaliser plugins are not installed");
        return FALSE;
    }
    return TRUE;
}

static gdouble eq_rms(const guint8 *pcm, guint frames, guint channel, guint width)
{
    gdouble energy = 0;
    for (guint i = 0; i < frames; ++i) {
        const guint8 *p = pcm + (2 * i + channel) * width;
        gint32 sample = width == 2 ? (gint16)GST_READ_UINT16_LE(p) :
            (gint32)(GST_READ_UINT24_LE(p) ^ 0x800000) - 0x800000;
        energy += (gdouble)sample * sample;
    }
    return sqrt(energy / frames);
}

static void eq_check_deep_warm(const guint8 *warm, const guint8 *ref, guint frames, guint width, gdouble preamp_db)
{
    gdouble low = eq_rms(warm, frames, 0, width) / eq_rms(ref, frames, 0, width);
    gdouble high = eq_rms(warm, frames, 1, width) / eq_rms(ref, frames, 1, width);
    g_test_message("Deep Warm (%+.1f dB preamp) RMS vs filterless at 75 Hz: %.3f; 6 kHz: %.3f", preamp_db, low, high);
    low /= pow(10.0, preamp_db / 20.0);
    high /= pow(10.0, preamp_db / 20.0);
    g_assert_cmpfloat(low, >, 0.97); g_assert_cmpfloat(low, <, 1.03);
    /* Substantial, not a mute or the previous mild (~-3 dB) curve. */
    g_assert_cmpfloat(high, >, 0.25); g_assert_cmpfloat(high, <, 0.50);
}

/* One F64 impulse through the real plugin, without a source, clock or device.
 * Its Fourier transform is independent of the preview's coefficient model. */
static void check_eq_response(int rate)
{
    const double gains[GEEZER_EQ_BANDS] = {6.8, -4, 2, 3.5, 0, -2.8, -6, 4, 7.1, -8.5};
    g_autoptr(GstElement) pipeline = gst_pipeline_new(NULL);
    GstElement *eq = gst_element_factory_make("equalizer-10bands", NULL);
    GstElement *sink = gst_element_factory_make("fakesink", NULL);
    gst_bin_add_many(GST_BIN(pipeline), eq, sink, NULL);
    g_assert_true(gst_element_link(eq, sink));
    g_object_set(sink, "sync", FALSE, "async", FALSE, NULL);
    for (guint i = 0; i < GEEZER_EQ_BANDS; ++i) {
        g_autofree char *name = g_strdup_printf("band%u", i);
        g_object_set(eq, name, gains[i], NULL);
    }
    g_assert_cmpint(gst_element_set_state(pipeline, GST_STATE_PLAYING), !=, GST_STATE_CHANGE_FAILURE);
    g_autoptr(GstPad) pad = gst_element_get_static_pad(eq, "sink");
    g_autoptr(GstCaps) caps = gst_caps_new_simple("audio/x-raw", "layout", G_TYPE_STRING, "interleaved",
        "format", G_TYPE_STRING, G_BYTE_ORDER == G_LITTLE_ENDIAN ? "F64LE" : "F64BE",
        "channels", G_TYPE_INT, 1, "rate", G_TYPE_INT, rate, NULL);
    GstSegment segment;
    gst_segment_init(&segment, GST_FORMAT_TIME);
    g_assert_true(gst_pad_send_event(pad, gst_event_new_stream_start("impulse")));
    g_assert_true(gst_pad_send_event(pad, gst_event_new_caps(caps)));
    g_assert_true(gst_pad_send_event(pad, gst_event_new_segment(&segment)));
    const guint frames = 16384, bytes = frames * sizeof(double);
    g_autofree double *samples = g_new0(double, frames);
    samples[0] = 1;
    GstBuffer *buffer = gst_buffer_new_allocate(NULL, bytes, NULL);
    gst_buffer_fill(buffer, 0, samples, bytes);
    GST_BUFFER_PTS(buffer) = 0;
    g_assert_cmpint(gst_pad_chain(pad, buffer), ==, GST_FLOW_OK);
    g_autoptr(GstSample) sample = NULL;
    g_object_get(sink, "last-sample", &sample, NULL);
    g_assert_nonnull(sample);
    g_assert_cmpuint(gst_buffer_extract(gst_sample_get_buffer(sample), 0, samples, bytes), ==, bytes);
    gst_element_set_state(pipeline, GST_STATE_NULL);

    GeezerEqResponse response = geezer_equaliser_response(gains, rate);
    double worst = 0;
    for (int i = 0; i <= 60; ++i) {
        double hz = 20 * pow(1000, i / 60.0), re = 0, im = 0;
        for (guint j = 0; j < frames; ++j) {
            double phase = 2 * G_PI * hz * j / rate;
            re += samples[j] * cos(phase);
            im -= samples[j] * sin(phase);
        }
        double measured = 20 * log10(hypot(re, im)), predicted = geezer_equaliser_db(&response, hz);
        g_assert_true(isfinite(measured) && isfinite(predicted));
        worst = MAX(worst, fabs(measured - predicted));
    }
    g_test_message("%d Hz: maximum preview error %.9g dB", rate, worst);
    g_assert_cmpfloat(worst, <, 0.001);
}

static void test_equaliser_response(void)
{
    g_autoptr(GstElementFactory) eq = gst_element_factory_find("equalizer-10bands");
    if (!eq) { g_test_skip("GStreamer equaliser not installed"); return; }
    check_eq_response(44100);
    check_eq_response(48000);
    GeezerEqResponse low = geezer_equaliser_response((double[GEEZER_EQ_BANDS]){[8] = 5, [9] = -9}, 16000);
    for (int hz = 20; hz <= 8000; hz += 20) g_assert_true(isfinite(geezer_equaliser_db(&low, hz)));
}

static void test_equaliser_presets(void)
{
    Events events = {0};
    g_autoptr(GeezerPlayer) player = new_player(&events);
    GeezerEqualiser eq = geezer_player_get_equaliser(player);
    g_assert_false(eq.enabled);
    g_assert_cmpint(eq.preset, ==, GEEZER_EQ_FLAT);
    const gdouble *flat = geezer_equaliser_bands(&eq);
    static const gdouble deep[] = {0, 0, 0, 0, -3, -4.5, -6, -9, -9, -9};
    eq.preset = GEEZER_EQ_DEEP_WARM;
    const gdouble *warm = geezer_equaliser_bands(&eq);
    for (guint i = 0; i < GEEZER_EQ_BANDS; ++i) {
        g_assert_cmpfloat(flat[i], ==, 0);
        g_assert_cmpfloat(warm[i], ==, deep[i]);
        g_assert_cmpfloat(eq.custom[i], ==, 0);
    }
    for (eq.preset = GEEZER_EQ_WARM; eq.preset <= GEEZER_EQ_VOCAL; ++eq.preset) {
        const gdouble *gain = geezer_equaliser_bands(&eq);
        for (guint i = 0; i < GEEZER_EQ_BANDS; ++i) {
            g_assert_cmpfloat(gain[i], >=, -3);
            g_assert_cmpfloat(gain[i], <=, 0);
        }
        if (eq.preset == GEEZER_EQ_WARM) g_assert_cmpfloat(gain[1], >, gain[8]);
        else if (eq.preset == GEEZER_EQ_BRIGHT) g_assert_cmpfloat(gain[1], <, gain[8]);
        else {
            g_assert_cmpfloat(gain[6], >, gain[1]);
            g_assert_cmpfloat(gain[6], >, gain[8]);
        }
    }
    if (!eq_available(player)) return;
    eq = (GeezerEqualiser){.preset = GEEZER_EQ_CUSTOM, .custom = {12, -15, NAN, INFINITY, -INFINITY, 2.5}};
    geezer_player_set_equaliser(player, &eq);
    memset(&eq, 0, sizeof eq);
    eq = geezer_player_get_equaliser(player);
    g_assert_false(eq.enabled);
    g_assert_cmpint(eq.preset, ==, GEEZER_EQ_CUSTOM);
    const gdouble expected[GEEZER_EQ_BANDS] = {9, -9, 0, 0, 0, 2.5};
    for (guint i = 0; i < GEEZER_EQ_BANDS; ++i)
        g_assert_cmpfloat(geezer_equaliser_bands(&eq)[i], ==, expected[i]);
}

/* Hold the engine with Deep Warm already applied. Selecting Custom with the
 * same gains is inaudible; a burst of slider edits needs just one delivery. */
static void eq_drag_custom(GeezerPlayer *player, BufferingGate *gate)
{
    g_mutex_init(&gate->mutex); g_cond_init(&gate->condition);
    geezer_player_test_before_buffering(player, before_buffering, gate);
    GstElement *pipeline = player_pipeline_ref(player);
    g_assert_true(gst_element_post_message(pipeline, gst_message_new_buffering(GST_OBJECT(pipeline), 100)));
    gst_object_unref(pipeline);
    wait_for_preroll_gate(gate);
    GeezerEqualiser eq = geezer_player_get_equaliser(player);
    memcpy(eq.custom, geezer_equaliser_bands(&eq), sizeof eq.custom);
    eq.preset = GEEZER_EQ_CUSTOM;
    geezer_player_set_equaliser(player, &eq);
    g_assert_cmpint(geezer_player_test_queued_commands(player), ==, 0);
    eq.custom_preamp_db = -4.7;
    geezer_player_set_equaliser(player, &eq);
    g_assert_cmpint(geezer_player_test_queued_commands(player), ==, 0); /* Applied on the buffer path. */
    for (guint i = 0; i < 1000; ++i) {
        eq.custom[i % GEEZER_EQ_BANDS] = (gint)(i % 37) * 0.5 - 9;
        geezer_player_set_equaliser(player, &eq);
    }
    eq = (GeezerEqualiser){.enabled = TRUE, .preset = GEEZER_EQ_CUSTOM, .custom = {-6, -6, -6, -6}};
    geezer_player_set_equaliser(player, &eq);
    memset(eq.custom, 0, sizeof eq.custom); /* The pending gains must be detached. */
    g_assert_cmpint(geezer_player_test_queued_commands(player), ==, 1);
    release_preroll_gate(gate);
}

static void eq_check_output(const EqFormat *format, GeezerEqPreset preset)
{
    Events events = {0};
    GeezerPlayer *player = new_player(&events);
    if (!eq_available(player)) { g_object_unref(player); return; }
    g_assert_cmpint(geezer_player_get_equaliser_rate(player), ==, 0);
    gchar *dir = g_dir_make_tmp("geezer-eq-XXXXXX", NULL);
    g_assert_nonnull(dir);
    /* S16 -> S24 is lossless; a 24-bit-only output must still render the
     * same samples. The three unconstrained cases keep their native inputs. */
    const EqFormat *input = format == &eq_s24_sink ? &eq_formats[0] : format;
    gchar *path = make_eq_wav(dir, input, EQ_RATE / 4);
    gchar *uri = g_filename_to_uri(path, NULL, NULL);
    EqCapture reference = {format, g_byte_array_new(), 0}, actual = {format, g_byte_array_new(), 0};
    eq_reference(uri, 1.0, &reference);
    GstElement *sink = geezer_player_test_audio_sink_ref(player);
    eq_observe(sink, &actual, preset == GEEZER_EQ_CUSTOM);
    /* Leave neutral untouched; both non-neutral runs start with Deep Warm. */
    if (preset != GEEZER_EQ_FLAT)
        geezer_player_set_equaliser(player, &(GeezerEqualiser){.enabled = TRUE, .preset = GEEZER_EQ_DEEP_WARM});
    g_assert_true(geezer_player_load_at(player, uri, NULL, NULL, 0, 0, FALSE, NULL));
    BufferingGate gate = {0};
    if (preset == GEEZER_EQ_CUSTOM) {
        geezer_player_pause(player);
        wait_ready(player, &events);
        g_assert_cmpint(geezer_player_get_equaliser_rate(player), ==, EQ_RATE);
        eq_drag_custom(player, &gate);
        geezer_player_play(player);
    }
    for (guint i = 0; i < 500 && !events.ended && !events.errors; ++i) pump(10);
    if (events.errors) g_error("Player error: %s", events.last_error);
    g_assert_cmpuint(events.ended, ==, 1);
    g_assert_cmpint(geezer_player_get_equaliser_rate(player), ==, 0);
    g_object_unref(player); gst_object_unref(sink);
    g_assert_cmpuint(reference.pcm->len, ==, EQ_RATE / 4 * 2 * format->width);
    g_assert_cmpuint(actual.pcm->len, ==, reference.pcm->len);
    guint frames = EQ_RATE / 8, offset = frames * 2 * format->width;
    const guint8 *pcm = actual.pcm->data + offset, *ref = reference.pcm->data + offset;
    if (preset == GEEZER_EQ_DEEP_WARM) {
        eq_check_deep_warm(pcm, ref, frames, format->width, 0);
    } else if (preset == GEEZER_EQ_CUSTOM) {
        g_cond_clear(&gate.condition); g_mutex_clear(&gate.mutex);
        /* Now cut only the bass: the old treble cuts must be cleared too. */
        gdouble low = eq_rms(pcm, frames, 0, format->width) / eq_rms(ref, frames, 0, format->width);
        gdouble high = eq_rms(pcm, frames, 1, format->width) / eq_rms(ref, frames, 1, format->width);
        g_test_message("Custom RMS vs filterless at 75 Hz: %.3f; 6 kHz: %.3f", low, high);
        g_assert_cmpfloat(low, >, 0.35); g_assert_cmpfloat(low, <, 0.65);
        g_assert_cmpfloat(high, >, 0.97); g_assert_cmpfloat(high, <, 1.03);
    } else g_assert_cmpmem(actual.pcm->data, actual.pcm->len, reference.pcm->data, reference.pcm->len);
    g_byte_array_unref(reference.pcm); g_byte_array_unref(actual.pcm);
    g_unlink(path); g_rmdir(dir); g_free(path); g_free(dir); g_free(uri);
}

static void test_equaliser_neutral(gconstpointer format) { eq_check_output(format, GEEZER_EQ_FLAT); }
static void test_equaliser_deep_warm_s24(void) { eq_check_output(&eq_s24_sink, GEEZER_EQ_DEEP_WARM); }
static void test_equaliser_custom(void) { eq_check_output(&eq_formats[0], GEEZER_EQ_CUSTOM); }

typedef struct { gint64 at; guint frames; } EqRender;

static void eq_stamp_render(GstElement *sink, GstBuffer *buffer, GstPad *pad, GArray *trace)
{
    (void)sink; (void)pad;
    EqRender render = {g_get_monotonic_time(), gst_buffer_get_size(buffer) / 4};
    g_array_append_val(trace, render);
}

/* The right channel is periodic every eight samples. Compare with one settled
 * cycle of the OLD setting, allowing a few S16 LSBs of rounding, so switch-off
 * measures the first change too, not just the eventual fully neutral tail. */
static void eq_report_response(const GArray *trace, const guint8 *pcm, gint64 requested,
                               const guint8 *old_cycle, const gchar *direction)
{
    guint frame = 0, stale = 0;
    for (guint b = 0; b < trace->len; ++b) {
        EqRender render = g_array_index(trace, EqRender, b);
        if (render.at >= requested) {
            for (guint j = 0; j < render.frames; ++j) {
                guint i = frame + j;
                gint old = (gint16)GST_READ_UINT16_LE(old_cycle + (i % 8) * 4 + 2);
                gint sample = (gint16)GST_READ_UINT16_LE(pcm + i * 4 + 2);
                if (ABS(sample - old) > 16) {
                    g_test_message("%s to first changed clocked buffer: %.2f ms; "
                                   "%u unchanged frames handed off after request", direction,
                                   (render.at - requested) / 1000.0, stale);
                    return;
                }
            }
            stale += render.frames;
        }
        frame += render.frames;
    }
    g_error("%s did not change rendered PCM", direction);
}

/* A timing assertion on the owner or engine thread would depend on scheduler
 * load. Instead walk REAL links upstream from the final sink: the timing
 * identity and EQ must be in its output bin, without a queue between them
 * or after them. Synchronous audio format transforms may intervene. */
static gboolean eq_on_render_path(GstElement *pipeline, GstElement *sink)
{
    GstElement *output = NULL, *node = gst_object_ref(sink);
    g_object_get(pipeline, "audio-sink", &output, NULL);
    gboolean meter = FALSE, eq = FALSE, late = FALSE;
    while (node && gst_object_has_as_ancestor(GST_OBJECT(node), GST_OBJECT(output))) {
        if (node != sink) {
            if (!GST_IS_BASE_TRANSFORM(node)) break;
            GstElementFactory *factory = gst_element_get_factory(node);
            const gchar *name = gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory));
            if (g_str_equal(name, "audioamplify")) { late = eq; break; }
            if (g_str_equal(name, "equalizer-10bands")) eq = meter;
            if (g_str_equal(name, "identity")) meter = TRUE;
        }
        GstPad *in = gst_element_get_static_pad(node, "sink");
        GstPad *peer = gst_pad_get_peer(in);
        gst_object_unref(in); gst_object_unref(node);
        node = peer ? gst_pad_get_parent_element(peer) : NULL;
        gst_clear_object(&peer);
    }
    gst_clear_object(&node); gst_object_unref(output);
    return late;
}

static void test_equaliser_native_toggle(void)
{
    Events events = {0}; NativeTransitions transitions = {0};
    GeezerPlayer *player = new_player(&events);
    if (!eq_available(player)) { g_object_unref(player); return; }
    const guint frames = 3 * EQ_RATE, stride = 4;
    gchar *dir = g_dir_make_tmp("geezer-eq-live-XXXXXX", NULL);
    g_assert_nonnull(dir);
    const EqFormat *format = &eq_formats[0];
    gchar *path = make_eq_wav(dir, format, frames);
    gchar *uri = g_filename_to_uri(path, NULL, NULL);
    EqCapture reference = {format, g_byte_array_new(), 0}, actual = {format, g_byte_array_new(), 0};
    eq_reference(uri, 0.5, &reference);
    GstElement *sink = geezer_player_test_audio_sink_ref(player);
    GArray *trace = g_array_new(FALSE, FALSE, sizeof(EqRender));
    g_signal_connect(sink, "handoff", G_CALLBACK(eq_stamp_render), trace);
    eq_observe(sink, &actual, TRUE);
    g_signal_connect(player, "transition", G_CALLBACK(native_transition), &transitions);
    geezer_player_set_volume(player, 0.5);
    GeezerEqualiser eq = {.preset = GEEZER_EQ_DEEP_WARM, .custom_preamp_db = -6.8};
    g_assert_cmpfloat(geezer_equaliser_preamp(&eq), ==, 0);
    memcpy(eq.custom, geezer_equaliser_bands(&eq), sizeof eq.custom);
    eq.preset = GEEZER_EQ_CUSTOM;
    geezer_player_set_equaliser(player, &eq); /* Edited while off: prefix stays neutral. */
    g_assert_true(geezer_player_load_at(player, uri, NULL, NULL, 0, 0, FALSE, NULL));
    /* Same media, different occurrence: both passes have one PCM reference. */
    g_assert_true(geezer_player_prepare_next(player, 91, uri, NULL, NULL, 0, NULL));
    for (guint i = 0; i < 500 && !events.errors &&
         !(geezer_player_test_next_submitted(player) && listening(player).started &&
           g_atomic_int_get(&actual.rendered_frames) >= EQ_RATE / 8); ++i) pump(10);
    g_assert_true(geezer_player_test_next_submitted(player));
    GeezerListeningSnapshot first = listening(player);
    g_assert_true(first.started); g_assert_cmpuint(transitions.count, ==, 0);
    GstElement *pipeline = player_pipeline_ref(player);
    GstClockTime base = gst_element_get_base_time(pipeline);
    gboolean late = eq_on_render_path(pipeline, sink);
    gint64 warm_at = g_get_monotonic_time();
    eq.enabled = TRUE;
    geezer_player_set_equaliser(player, &eq);
    /* Switch off only after the measured window on B has been rendered, not
     * when a decoder, queue or position estimate first announces B. */
    for (guint i = 0; i < 500 && !events.errors &&
         (!transitions.count || g_atomic_int_get(&actual.rendered_frames) < (gint)(frames + EQ_RATE)); ++i) pump(10);
    g_assert_cmpuint(transitions.count, ==, 1);
    g_assert_cmpint(g_atomic_int_get(&actual.rendered_frames), >=, (gint)(frames + EQ_RATE));
    g_assert_cmpuint(transitions.token, ==, 91);
    g_assert_cmpint(geezer_player_get_equaliser_rate(player), ==, EQ_RATE);
    g_assert_cmpuint(transitions.previous.generation, ==, first.generation);
    g_assert_cmpint(transitions.previous.started_at_us, ==, first.started_at_us);
    g_assert_cmpuint(transitions.previous.seeks, ==, 0);
    GeezerListeningSnapshot second = listening(player);
    g_assert_cmpuint(second.generation, ==, first.generation + 1);
    g_assert_true(second.started);
    g_assert_cmpfloat(geezer_player_get_volume(player), ==, 0.5);
    gint64 neutral_at = g_get_monotonic_time();
    eq.enabled = FALSE;
    geezer_player_set_equaliser(player, &eq);
    for (guint i = 0; i < 500 && !events.ended && !events.errors; ++i) pump(10);
    if (events.errors) g_error("Player error: %s", events.last_error);
    g_assert_cmpuint(events.ended, ==, 1); g_assert_cmpuint(events.seeks, ==, 0);
    g_assert_cmpuint(transitions.count, ==, 1);
    GeezerListeningSnapshot final = listening(player);
    g_assert_true(final.completed);
    g_assert_cmpuint(final.generation, ==, second.generation);
    g_assert_cmpint(final.started_at_us, ==, second.started_at_us);
    g_assert_cmpuint(final.seeks, ==, 0);
    g_assert_cmpfloat(geezer_player_get_volume(player), ==, 0.5);
    GstElement *final_pipeline = player_pipeline_ref(player);
    g_assert_true(final_pipeline == pipeline);
    g_assert_cmpuint(gst_element_get_base_time(final_pipeline), ==, base);
    gst_object_unref(final_pipeline); gst_object_unref(pipeline);
    g_object_unref(player); gst_object_unref(sink);

    g_assert_cmpuint(reference.pcm->len, ==, frames * stride);
    g_assert_cmpuint(actual.pcm->len, ==, 2 * frames * stride);
    guint prefix = EQ_RATE / 8 * stride, tail = EQ_RATE / 4 * stride;
    g_assert_cmpmem(actual.pcm->data, prefix, reference.pcm->data, prefix);
    g_assert_cmpmem(actual.pcm->data + actual.pcm->len - tail, tail,
                    reference.pcm->data + reference.pcm->len - tail, tail);
    /* On B measure both the broadband attenuation and the extra treble cut. */
    const guint8 *ref = reference.pcm->data + EQ_RATE / 4 * stride;
    const guint8 *warm = actual.pcm->data + (frames + EQ_RATE / 4) * stride;
    eq_report_response(trace, actual.pcm->data, warm_at, ref, "Neutral -> Deep Warm");
    eq_report_response(trace, actual.pcm->data, neutral_at, warm, "Deep Warm -> neutral");
    g_array_unref(trace);
    g_assert_true(late);
    eq_check_deep_warm(warm, ref, EQ_RATE / 2, format->width, eq.custom_preamp_db);
    g_byte_array_unref(reference.pcm); g_byte_array_unref(actual.pcm);
    g_unlink(path); g_rmdir(dir); g_free(path); g_free(dir); g_free(uri);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_assert_cmpint(curl_global_init(CURL_GLOBAL_DEFAULT), ==, CURLE_OK);
    g_assert_true(gst_init_check(NULL, NULL, NULL));
    g_test_add_func("/player/native-gapless-pair", test_native_gapless_pair);
    g_test_add_func("/player/normalise-boundary", test_normalise_boundary);
    g_test_add_func("/player/native-stopped-replay", test_native_stopped_replay);
    g_test_add_func("/player/native-preparation-coalesced", test_native_preparation_coalesced);
    g_test_add_func("/player/native-repeat-occurrence", test_native_repeat_occurrence);
    g_test_add_data_func("/player/native-pending-identity", GINT_TO_POINTER(PENDING_IDENTITY), test_native_pending_identity);
    g_test_add_data_func("/player/native-delayed-seek", GINT_TO_POINTER(DELAYED_SEEK), test_native_pending_identity);
    g_test_add_data_func("/player/native-stale-seek", GINT_TO_POINTER(STALE_SEEK), test_native_pending_identity);
    g_test_add_func("/player/native-successor-failure", test_native_successor_failure);
    g_test_add_func("/player/native-successor-format-failure", test_native_successor_format_failure);
    g_test_add_func("/player/native-replacement-seek", test_native_replacement_and_seek);
    g_test_add_func("/player/load-at", test_load_at);
    g_test_add_data_func("/player/load-at-stop", GINT_TO_POINTER(FALSE), test_load_at_cancel);
    g_test_add_data_func("/player/load-at-replace", GINT_TO_POINTER(TRUE), test_load_at_cancel);
    g_test_add_data_func("/player/load-at-nonseekable", NULL, test_nonseekable_offset);
    g_test_add_data_func("/player/resume-position-rejected", GINT_TO_POINTER(TRUE), test_nonseekable_offset);
    g_test_add_func("/player/transport", test_transport);
    g_test_add_func("/player/resume-position", test_resume_position);
    g_test_add_func("/player/replacement-pause-eos", test_replace_pause_eos);
    g_test_add_func("/player/invalid-dispose", test_invalid_and_dispose);
    g_test_add_func("/player/dispose-paused-pipeline", test_dispose_paused_pipeline);
    g_test_add_func("/player/stop-pending-load", test_stop_during_load);
    g_test_add_data_func("/player/encrypted-stream", NULL, test_encrypted_source);
    g_test_add_data_func("/player/load-at-encrypted", GINT_TO_POINTER(10), test_encrypted_source);
    g_test_add_func("/player/fixture-load-identity", test_fixture_load_identity);
    g_test_add_func("/player/source-pull-ranges", test_source_pull_ranges);
    g_test_add_func("/player/source-partial-failure", test_source_partial_failure);
    g_test_add_func("/player/encrypted-mp3-boundaries", test_encrypted_mp3_boundaries);
    g_test_add_func("/player/encrypted-mp3-info-padding", test_encrypted_mp3_info_padding);
    g_test_add_func("/player/listening-transport", test_listening_transport);
    g_test_add_func("/player/listening-load-eos", test_listening_load_eos);
    g_test_add_func("/player/stale-buffering-after-load", test_stale_buffering_after_load);
    g_test_add_func("/player/listening-starved-stream", test_listening_starved_stream);
    g_test_add_func("/player/delayed-range-continuity", test_delayed_range_continuity);
    g_test_add_func("/player/software-volume", test_software_volume);
    g_test_add_func("/player/notifications-coalesced-private", test_notifications_coalesced_private);
    g_test_add_func("/player/notifications-distinct-events", test_notifications_distinct_events);
    g_test_add_func("/player/notifications-disposal", test_notifications_disposal);
    for (guint i = 0; i < G_N_ELEMENTS(eq_formats); ++i) {
        gchar *path = g_strdup_printf("/player/equaliser/neutral-%s", eq_formats[i].name);
        g_test_add_data_func(path, &eq_formats[i], test_equaliser_neutral);
        g_free(path);
    }
    g_test_add_data_func("/player/equaliser/neutral-S16-to-S24-only", &eq_s24_sink, test_equaliser_neutral);
    g_test_add_func("/player/equaliser/deep-warm-S16-to-S24-only", test_equaliser_deep_warm_s24);
    g_test_add_func("/player/equaliser/response", test_equaliser_response);
    g_test_add_func("/player/equaliser/presets", test_equaliser_presets);
    g_test_add_func("/player/equaliser/custom-coalesced", test_equaliser_custom);
    g_test_add_func("/player/equaliser/native-toggle", test_equaliser_native_toggle);
    int result = g_test_run();
    curl_global_cleanup();
    return result;
}
