#include "listening.h"
#include "json.h"
#include "test_helpers.h"

#include <curl/curl.h>
#include <string.h>

/* The real asynchronous reporter and service run against this in-process
 * transport. No socket, account, GStreamer clock or elapsed-audio sleep is
 * required. A gate deliberately lets an obsolete write return after cancel. */
static const gchar first_arl[] =
    "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
static const gchar second_arl[] =
    "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210";

typedef struct {
    guint account;
    cJSON *body;
} Request;

typedef struct {
    GeezerListening *listening;
    GThread *owner;
    GMutex mutex;
    GCond condition;
    GPtrArray *requests;
    guint ping[2], auth[2], writes, in_transport, max_transport;
    guint gate_call, fail_call;
    gboolean gate_entered, gate_released, fail_all, observed_replies;
    guint changes, warnings;
    gchar *last_warning, *write_reply;
} Fixture;

static const cJSON *field(const cJSON *object, const gchar *key)
{ return cJSON_GetObjectItemCaseSensitive(object, key); }

static void assert_number(const cJSON *object, const gchar *key, gint64 expected)
{
    const cJSON *value = field(object, key);
    g_assert_true(cJSON_IsNumber(value));
    g_assert_cmpfloat(value->valuedouble, ==, (gdouble)expected);
}

static void assert_string(const cJSON *object, const gchar *key, const gchar *expected)
{
    const cJSON *value = field(object, key);
    g_assert_true(cJSON_IsString(value));
    g_assert_cmpstr(value->valuestring, ==, expected);
}

static void request_free(gpointer data)
{
    Request *request = data;
    cJSON_Delete(request->body);
    g_free(request);
}


#define WAIT_UNTIL(condition) do { \
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND; \
    while (!(condition) && g_get_monotonic_time() < deadline) pump(1); \
    g_assert_true(condition); \
} while (0)

static void changed(GeezerListening *listening, Fixture *fixture)
{
    g_assert_true(listening == fixture->listening);
    g_assert_true(g_thread_self() == fixture->owner);
    ++fixture->changes;
}

static void warning(GeezerListening *listening, const gchar *message, Fixture *fixture)
{
    g_assert_true(listening == fixture->listening);
    g_assert_true(g_thread_self() == fixture->owner);
    g_assert_nonnull(message);
    g_assert_null(strstr(message, first_arl));
    g_assert_null(strstr(message, second_arl));
    g_assert_null(strstr(message, "fixture-session"));
    g_assert_null(strstr(message, "fixture-api-token"));
    g_assert_null(strstr(message, "RAW-SERVER-CANARY"));
    ++fixture->warnings;
    g_free(fixture->last_warning);
    fixture->last_warning = g_strdup(message);
}

static int transport(void *userdata, const char *url, const char *json,
    const char *cookie, unsigned char **out, size_t *length, char *error, size_t error_size)
{
    Fixture *fixture = userdata;
    g_assert_true(g_thread_self() != fixture->owner);
    g_assert_nonnull(cookie);
    guint account = strstr(cookie, second_arl) ? 1 : 0;
    g_assert_nonnull(strstr(cookie, account ? second_arl : first_arl));
    g_assert_true(g_str_has_prefix(url, "https://www.deezer.com/ajax/gw-light.php?method="));
    gchar *reply = NULL;
    gboolean fail = FALSE;
    g_mutex_lock(&fixture->mutex);
    ++fixture->in_transport;
    fixture->max_transport = MAX(fixture->max_transport, fixture->in_transport);
    if (strstr(url, "method=deezer.ping&")) {
        ++fixture->ping[account];
        reply = g_strdup_printf("{\"error\":[],\"results\":{\"SESSION\":\"fixture-session-%u\"}}", account);
    } else if (strstr(url, "method=deezer.getUserData&")) {
        ++fixture->auth[account];
        reply = g_strdup_printf("{\"error\":[],\"results\":{\"checkForm\":\"fixture-api-token-%u\","
            "\"USER\":{\"USER_ID\":\"%u\",\"LOVEDTRACKS_ID\":\"900\","
            "\"OPTIONS\":{\"license_token\":\"fixture-license\"}}}}", account, account + 1);
    } else if (strstr(url, "method=log.listen&")) {
        ++fixture->writes;
        g_autofree gchar *expected_session = g_strdup_printf("sid=fixture-session-%u;", account);
        g_autofree gchar *expected_token = g_strdup_printf("api_token=fixture-api-token-%u", account);
        g_assert_nonnull(strstr(cookie, expected_session));
        g_assert_nonnull(strstr(url, expected_token));
        g_assert_nonnull(json);
        g_assert_null(strstr(json, first_arl));
        g_assert_null(strstr(json, second_arl));
        g_assert_null(strstr(json, "fixture-api-token"));
        g_assert_null(strstr(json, "fixture-license"));
        Request *request = g_new0(Request, 1);
        request->account = account;
        request->body = geezer_json_parse(json);
        g_assert_true(cJSON_IsObject(request->body));
        g_ptr_array_add(fixture->requests, request);
        if (fixture->gate_call == fixture->writes) {
            fixture->gate_entered = TRUE;
            g_cond_broadcast(&fixture->condition);
            gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
            while (!fixture->gate_released &&
                   g_cond_wait_until(&fixture->condition, &fixture->mutex, deadline)) {}
            g_assert_true(fixture->gate_released);
        }
        fail = fixture->fail_all || fixture->fail_call == fixture->writes;
        if (fixture->observed_replies) {
            /* Match the observed reply to the actual submitted event body,
             * not its ordinal position in this asynchronous fixture. */
            if (field(request->body, "next_media")) {
                g_assert_null(field(request->body, "params"));
                reply = g_strdup("{\"error\":[],\"results\":false}");
            } else {
                g_assert_true(cJSON_IsObject(field(request->body, "params")));
                reply = g_strdup("{\"error\":[],\"results\":\"opaque-result-CANARY-do-not-log\"}");
            }
        } else reply = g_strdup(fixture->write_reply ? fixture->write_reply :
                                "{\"error\":[],\"results\":{}}");
    } else g_error("Unexpected method in offline listening fixture");
    --fixture->in_transport;
    g_mutex_unlock(&fixture->mutex);
    if (fail) {
        g_free(reply);
        g_snprintf(error, error_size, "Synthetic uncertain transport failure");
        return -1;
    }
    *out = (unsigned char *)reply;
    *length = strlen(reply);
    return 0;
}

static Fixture *fixture_new_with_history(const gchar *arl, gboolean disabled)
{
    Fixture *fixture = g_new0(Fixture, 1);
    fixture->owner = g_thread_self();
    g_mutex_init(&fixture->mutex);
    g_cond_init(&fixture->condition);
    fixture->requests = g_ptr_array_new_with_free_func(request_free);
    GeezerConfig config;
    geezer_config_init(&config);
    g_free(config.arl);
    config.arl = g_strdup(arl ? arl : "");
    config.disable_listening_history = disabled;
    fixture->listening = geezer_listening_new();
    geezer_listening_set_account(fixture->listening, &config, !arl ? NULL : !strcmp(arl, first_arl) ? "1" : "2");
    geezer_config_clear(&config);
    g_assert_nonnull(fixture->listening);
    geezer_listening_test_set_transport(fixture->listening, transport, fixture);
    g_signal_connect(fixture->listening, "changed", G_CALLBACK(changed), fixture);
    g_signal_connect(fixture->listening, "warning", G_CALLBACK(warning), fixture);
    return fixture;
}

static Fixture *fixture_new(const gchar *arl)
{ return fixture_new_with_history(arl, FALSE); }

static gboolean gate_entered(Fixture *fixture)
{
    g_mutex_lock(&fixture->mutex);
    gboolean entered = fixture->gate_entered;
    g_mutex_unlock(&fixture->mutex);
    return entered;
}

static void release_gate(Fixture *fixture)
{
    g_mutex_lock(&fixture->mutex);
    fixture->gate_released = TRUE;
    g_cond_broadcast(&fixture->condition);
    g_mutex_unlock(&fixture->mutex);
}

static void drain(Fixture *fixture)
{ WAIT_UNTIL(geezer_listening_pending(fixture->listening) == 0); }

static void fixture_free(Fixture *fixture)
{
    geezer_listening_shutdown(fixture->listening);
    release_gate(fixture);
    drain(fixture);
    g_mutex_lock(&fixture->mutex);
    g_assert_cmpuint(fixture->in_transport, ==, 0);
    g_assert_cmpuint(fixture->max_transport, <=, 1);
    g_mutex_unlock(&fixture->mutex);
    g_object_unref(fixture->listening);
    g_ptr_array_unref(fixture->requests);
    g_free(fixture->last_warning);
    g_free(fixture->write_reply);
    g_cond_clear(&fixture->condition);
    g_mutex_clear(&fixture->mutex);
    g_free(fixture);
}

static void begin(Fixture *fixture, const gchar *id, const gchar *format, guint64 generation)
{
    GeezerTrack track = {.id = (gchar *)id, .media_format = (gchar *)format};
    geezer_listening_begin(fixture->listening, &track, generation, FALSE, FALSE);
}

static GeezerListeningSnapshot snapshot(guint64 generation, gint64 listened_us)
{
    return (GeezerListeningSnapshot){.generation = generation,
        .started_at_us = 1700000000123456, .listened_us = listened_us,
        .started = TRUE};
}

static Request *request_at(Fixture *fixture, guint index)
{
    g_assert_cmpuint(index, <, fixture->requests->len);
    return g_ptr_array_index(fixture->requests, index);
}

static void assert_start(Request *request, const gchar *id, guint account)
{
    g_assert_cmpuint(request->account, ==, account);
    g_assert_null(field(request->body, "params"));
    const cJSON *media = field(field(request->body, "next_media"), "media");
    assert_string(media, "id", id);
    assert_string(media, "type", "song");
}

static const cJSON *assert_report(Request *request, const gchar *id,
    const gchar *format, gint64 seconds, gboolean skipped, guint account)
{
    g_assert_cmpuint(request->account, ==, account);
    g_assert_null(field(request->body, "next_media"));
    const cJSON *params = field(request->body, "params");
    g_assert_true(cJSON_IsObject(params));
    assert_number(params, "lt", seconds);
    assert_number(params, "timestamp", 1700000000);
    assert_number(params, "ts_listen", 1700000000);
    const cJSON *media = field(params, "media");
    assert_string(media, "id", id);
    assert_string(media, "format", format);
    assert_string(media, "type", "song");
    const cJSON *uuid = field(params, "stream_id");
    g_assert_true(cJSON_IsString(uuid));
    g_assert_true(g_uuid_string_is_valid(uuid->valuestring));
    const cJSON *next = field(field(params, "stat"), "next");
    if (skipped) g_assert_true(cJSON_IsTrue(next));
    else g_assert_null(next);
    return params;
}

static void test_observed_payload_and_session(void)
{
    Fixture *fixture = fixture_new(first_arl);
    GeezerTrack track = {.id = g_strdup("700"), .media_format = g_strdup("FLAC")};
    geezer_listening_begin(fixture->listening, &track, 11, TRUE, TRUE);
    g_free(track.id); g_free(track.media_format);
    GeezerListeningSnapshot state = snapshot(11, 0);
    geezer_listening_update(fixture->listening, &state);
    g_assert_cmpuint(geezer_listening_pending(fixture->listening), ==, 0);
    state.listened_us = 250000;
    geezer_listening_update(fixture->listening, &state);
    drain(fixture);
    g_assert_cmpuint(fixture->writes, ==, 1);
    assert_start(request_at(fixture, 0), "700", 0);
    state.listened_us = 1900000;
    state.pauses = 1;
    geezer_listening_update(fixture->listening, &state);
    geezer_listening_update(fixture->listening, &state);
    state.listened_us = 2999999;
    state.pauses = 2;
    state.seeks = 3;
    geezer_listening_finish(fixture->listening, &state, TRUE);
    geezer_listening_finish(fixture->listening, &state, TRUE);
    drain(fixture);
    g_assert_cmpuint(fixture->writes, ==, 2);
    const cJSON *params = assert_report(request_at(fixture, 1), "700", "FLAC", 2, TRUE, 0);
    assert_number(params, "type", 1);
    g_assert_true(cJSON_IsTrue(field(params, "is_shuffle")));
    assert_number(field(params, "stat"), "pause", 2);
    assert_number(field(params, "stat"), "seek", 3);
    g_assert_cmpuint(fixture->ping[0], ==, 1);
    g_assert_cmpuint(fixture->auth[0], ==, 1);
    g_assert_cmpuint(fixture->warnings, ==, 0);
    g_assert_cmpuint(fixture->changes, >, 0);
    fixture_free(fixture);
}

static void test_ineligible_and_stale(void)
{
    Fixture *fixture = fixture_new(first_arl);
    GeezerListeningSnapshot state = snapshot(8, 3000000);
    begin(fixture, NULL, NULL, 8);
    geezer_listening_update(fixture->listening, &state);
    geezer_listening_finish(fixture->listening, &state, FALSE);
    begin(fixture, "700", "MP3_128", 9);
    geezer_listening_update(fixture->listening, &state); /* Obsolete generation. */
    state.generation = 9;
    state.started = FALSE;
    geezer_listening_update(fixture->listening, &state);
    state.started = TRUE;
    state.listened_us = 0;
    geezer_listening_finish(fixture->listening, &state, TRUE);
    drain(fixture);
    g_assert_cmpuint(fixture->writes, ==, 0);
    g_assert_cmpuint(fixture->ping[0], ==, 0);
    fixture_free(fixture);

    fixture = fixture_new(NULL);
    begin(fixture, "700", "MP3_128", 1);
    state = snapshot(1, 3000000);
    geezer_listening_update(fixture->listening, &state);
    geezer_listening_finish(fixture->listening, &state, FALSE);
    drain(fixture);
    g_assert_cmpuint(fixture->writes, ==, 0);
    g_assert_cmpuint(fixture->warnings, ==, 0);
    fixture_free(fixture);
}

static void test_subsecond_and_repeat(void)
{
    Fixture *fixture = fixture_new(first_arl);
    begin(fixture, "700", "MP3_128", 1);
    GeezerListeningSnapshot state = snapshot(1, 999999);
    geezer_listening_finish(fixture->listening, &state, TRUE);
    drain(fixture);
    g_assert_cmpuint(fixture->writes, ==, 1);
    assert_start(request_at(fixture, 0), "700", 0);

    for (guint64 generation = 2; generation < 4; ++generation) {
        begin(fixture, "700", "MP3_128", generation);
        state = snapshot(generation, 1000000);
        geezer_listening_finish(fixture->listening, &state, FALSE);
    }
    drain(fixture);
    g_assert_cmpuint(fixture->writes, ==, 5);
    assert_start(request_at(fixture, 1), "700", 0);
    const cJSON *first = assert_report(request_at(fixture, 2), "700", "MP3_128", 1, FALSE, 0);
    assert_start(request_at(fixture, 3), "700", 0);
    const cJSON *second = assert_report(request_at(fixture, 4), "700", "MP3_128", 1, FALSE, 0);
    g_assert_cmpstr(field(first, "stream_id")->valuestring, !=, field(second, "stream_id")->valuestring);
    fixture_free(fixture);
}

static void test_stale_finish_keeps_current(void)
{
    Fixture *fixture = fixture_new(first_arl);
    begin(fixture, "700", "MP3_128", 2);
    GeezerListeningSnapshot state = snapshot(2, 2000000);
    geezer_listening_update(fixture->listening, &state);
    drain(fixture);
    GeezerListeningSnapshot stale = snapshot(1, 90000000);
    geezer_listening_finish(fixture->listening, &stale, TRUE);
    drain(fixture);
    g_assert_cmpuint(fixture->writes, ==, 1);
    state.listened_us = 3000000;
    geezer_listening_finish(fixture->listening, &state, FALSE);
    drain(fixture);
    g_assert_cmpuint(fixture->writes, ==, 2);
    assert_report(request_at(fixture, 1), "700", "MP3_128", 3, FALSE, 0);
    fixture_free(fixture);
}

typedef struct {
    GeezerListeningSnapshot snapshot;
    gboolean entered;
} ReentrantFinish;

static void finish_twice_on_change(GeezerListening *listening, ReentrantFinish *reentrant)
{
    if (reentrant->entered) return;
    reentrant->entered = TRUE;
    geezer_listening_finish(listening, &reentrant->snapshot, TRUE);
    geezer_listening_finish(listening, &reentrant->snapshot, TRUE);
}

static void test_reentrant_finish_once(void)
{
    for (guint already_announced = 0; already_announced < 2; ++already_announced) {
        Fixture *fixture = fixture_new(first_arl);
        begin(fixture, "700", "MP3_128", 1);
        ReentrantFinish reentrant = {.snapshot = snapshot(1, 3000000)};
        if (already_announced) {
            geezer_listening_update(fixture->listening, &reentrant.snapshot);
            drain(fixture);
        }
        gulong handler = g_signal_connect(fixture->listening, "changed",
            G_CALLBACK(finish_twice_on_change), &reentrant);
        geezer_listening_finish(fixture->listening, &reentrant.snapshot, FALSE);
        g_signal_handler_disconnect(fixture->listening, handler);
        g_assert_true(reentrant.entered);
        drain(fixture);
        g_assert_cmpuint(fixture->writes, ==, 2);
        assert_start(request_at(fixture, 0), "700", 0);
        /* During initial announcement the inner stop finishes the active
         * occurrence first; during an existing completion it is already clear. */
        assert_report(request_at(fixture, 1), "700", "MP3_128", 3,
            !already_announced, 0);
        fixture_free(fixture);
    }
}

static void test_fifo_and_nonblocking(void)
{
    Fixture *fixture = fixture_new(first_arl);
    fixture->gate_call = 1;
    begin(fixture, "700", "MP3_128", 1);
    GeezerListeningSnapshot state = snapshot(1, 250000);
    geezer_listening_update(fixture->listening, &state);
    WAIT_UNTIL(gate_entered(fixture));
    state.listened_us = 2000000;
    geezer_listening_finish(fixture->listening, &state, TRUE);
    begin(fixture, "701", "MP3_320", 2);
    state = snapshot(2, 1250000);
    geezer_listening_finish(fixture->listening, &state, FALSE);
    g_assert_cmpuint(geezer_listening_pending(fixture->listening), ==, 4);
    g_assert_true(gate_entered(fixture)); /* Owner API returned while transport waits. */
    release_gate(fixture);
    drain(fixture);
    g_assert_cmpuint(fixture->writes, ==, 4);
    assert_start(request_at(fixture, 0), "700", 0);
    assert_report(request_at(fixture, 1), "700", "MP3_128", 2, TRUE, 0);
    assert_start(request_at(fixture, 2), "701", 0);
    assert_report(request_at(fixture, 3), "701", "MP3_320", 1, FALSE, 0);
    g_assert_cmpuint(fixture->max_transport, ==, 1);
    fixture_free(fixture);
}

static void test_failure_no_retry_and_refresh_session(void)
{
    Fixture *fixture = fixture_new(first_arl);
    fixture->fail_call = 1;
    begin(fixture, "700", "MP3_128", 1);
    GeezerListeningSnapshot state = snapshot(1, 250000);
    g_test_expect_message(NULL, G_LOG_LEVEL_MESSAGE,
        "Geezer listening history: start-announcement: Synthetic uncertain transport failure");
    geezer_listening_update(fixture->listening, &state);
    drain(fixture);
    g_test_assert_expected_messages();
    g_assert_cmpuint(fixture->writes, ==, 1);
    g_assert_cmpuint(fixture->warnings, ==, 1);
    g_assert_cmpstr(fixture->last_warning, ==,
        "Listening-history update could not be confirmed. Playback can continue.");
    geezer_listening_update(fixture->listening, &state);
    drain(fixture);
    g_assert_cmpuint(fixture->writes, ==, 1);
    state.listened_us = 3000000;
    geezer_listening_finish(fixture->listening, &state, TRUE);
    drain(fixture);
    g_assert_cmpuint(fixture->writes, ==, 2);
    g_assert_cmpuint(fixture->ping[0], ==, 2); /* Next distinct event gets fresh auth. */
    g_assert_cmpuint(fixture->auth[0], ==, 2);
    assert_start(request_at(fixture, 0), "700", 0);
    assert_report(request_at(fixture, 1), "700", "MP3_128", 3, TRUE, 0);
    fixture_free(fixture);
}

static void test_warning_coalescing(void)
{
    Fixture *fixture = fixture_new(first_arl);
    fixture->fail_all = TRUE;
    for (guint64 generation = 1; generation <= 3; ++generation) {
        begin(fixture, "700", "MP3_128", generation);
        GeezerListeningSnapshot state = snapshot(generation, 2000000);
        g_test_expect_message(NULL, G_LOG_LEVEL_MESSAGE,
            "Geezer listening history: start-announcement: Synthetic uncertain transport failure");
        g_test_expect_message(NULL, G_LOG_LEVEL_MESSAGE,
            "Geezer listening history: final-duration-report: Synthetic uncertain transport failure");
        geezer_listening_finish(fixture->listening, &state, TRUE);
        drain(fixture);
        g_test_assert_expected_messages();
    }
    g_assert_cmpuint(fixture->writes, ==, 6);
    g_assert_cmpuint(fixture->warnings, ==, 1);
    g_assert_cmpuint(fixture->auth[0], ==, 6);
    fixture_free(fixture);
}

static void test_observed_acknowledgements_keep_session(void)
{
    Fixture *fixture = fixture_new(first_arl);
    fixture->observed_replies = TRUE;
    begin(fixture, "700", "MP3_128", 1);
    GeezerListeningSnapshot state = snapshot(1, 250000);
    geezer_listening_update(fixture->listening, &state);
    drain(fixture);
    g_assert_cmpuint(fixture->writes, ==, 1);
    g_assert_cmpuint(fixture->warnings, ==, 0);
    assert_start(request_at(fixture, 0), "700", 0);

    geezer_listening_update(fixture->listening, &state);
    drain(fixture);
    g_assert_cmpuint(fixture->writes, ==, 1);
    state.listened_us = 2000000;
    geezer_listening_finish(fixture->listening, &state, FALSE);
    drain(fixture);
    g_assert_cmpuint(fixture->writes, ==, 2);
    g_assert_cmpuint(fixture->warnings, ==, 0);
    assert_report(request_at(fixture, 1), "700", "MP3_128", 2, FALSE, 0);

    /* The observed false/string replies complete their events. Neither
     * repeated callbacks nor the next event may retry or reauthenticate. */
    geezer_listening_finish(fixture->listening, &state, FALSE);
    geezer_listening_update(fixture->listening, &state);
    drain(fixture);
    g_assert_cmpuint(fixture->writes, ==, 2);

    begin(fixture, "701", "MP3_128", 2);
    state = snapshot(2, 250000);
    geezer_listening_update(fixture->listening, &state);
    drain(fixture);
    g_assert_cmpuint(fixture->writes, ==, 3);
    assert_start(request_at(fixture, 2), "701", 0);
    g_assert_cmpuint(fixture->ping[0], ==, 1);
    g_assert_cmpuint(fixture->auth[0], ==, 1);
    g_assert_cmpuint(fixture->warnings, ==, 0);
    fixture_free(fixture);
}

static void test_diagnostic_response_redaction(void)
{
    const struct {
        const gchar *reply, *reason;
    } cases[] = {
        {"{\"error\":{\"message\":\"%s\"},\"results\":{}}",
         "Deezer rejected the log.listen request"},
        {"Not JSON: %s", "server returned invalid JSON"},
        {"{\"error\":[],\"results\":{\"RAW-KEY-CANARY\":\"%s\",\"untrusted-number\":987654321012345}}",
         "Deezer did not confirm the listening report; the account outcome is uncertain "
         "(response=object-nonempty; error=array-empty; results=object-nonempty)"}
    };
    g_autofree gchar *untrusted = g_strdup_printf(
        "RAW-SERVER-CANARY arl=%s sid=fixture-session-0 api_token=fixture-api-token-0 "
        "https://audio.invalid/signed?secret=fixture-license track=700 private-title", first_arl);
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        Fixture *fixture = fixture_new(first_arl);
        fixture->write_reply = g_strdup_printf(cases[i].reply, untrusted);
        begin(fixture, "700", "MP3_128", 1);
        GeezerListeningSnapshot state = snapshot(1, 2000000);
        g_autofree gchar *start = g_strdup_printf(
            "Geezer listening history: start-announcement: %s", cases[i].reason);
        g_autofree gchar *finish = g_strdup_printf(
            "Geezer listening history: final-duration-report: %s", cases[i].reason);
        /* Exact matches prove neither event's diagnostic forwards the raw
         * body, returned keys/numbers, track details, signed URL or credentials.
         * An unrecognized acknowledgement exposes only its fixed shape labels. */
        g_test_expect_message(NULL, G_LOG_LEVEL_MESSAGE, start);
        g_test_expect_message(NULL, G_LOG_LEVEL_MESSAGE, finish);
        geezer_listening_finish(fixture->listening, &state, TRUE);
        drain(fixture);
        g_test_assert_expected_messages();
        g_assert_cmpuint(fixture->writes, ==, 2);
        g_assert_cmpuint(fixture->warnings, ==, 1);
        g_assert_cmpstr(fixture->last_warning, ==,
            "Listening-history update could not be confirmed. Playback can continue.");
        fixture_free(fixture);
    }
}

static void test_queue_bound(void)
{
    Fixture *fixture = fixture_new(first_arl);
    fixture->gate_call = 1;
    begin(fixture, "700", "MP3_128", 1);
    GeezerListeningSnapshot state = snapshot(1, 250000);
    geezer_listening_update(fixture->listening, &state);
    WAIT_UNTIL(gate_entered(fixture));
    state.listened_us = 2000000;
    geezer_listening_finish(fixture->listening, &state, TRUE);
    for (guint64 generation = 2; generation <= GEEZER_LISTENING_MAX_PENDING + 8; ++generation) {
        begin(fixture, "700", "MP3_128", generation);
        state = snapshot(generation, 2000000);
        geezer_listening_finish(fixture->listening, &state, TRUE);
        g_assert_cmpuint(geezer_listening_pending(fixture->listening), <=, GEEZER_LISTENING_MAX_PENDING);
    }
    g_assert_cmpuint(geezer_listening_pending(fixture->listening), ==, GEEZER_LISTENING_MAX_PENDING);
    g_assert_cmpuint(fixture->warnings, ==, 1);
    release_gate(fixture);
    drain(fixture);
    g_assert_cmpuint(fixture->writes, ==, GEEZER_LISTENING_MAX_PENDING);
    g_assert_cmpuint(fixture->warnings, ==, 1);
    fixture_free(fixture);
}

static void change_account(Fixture *fixture, const gchar *arl, const gchar *quality, gboolean disabled)
{
    GeezerConfig config;
    geezer_config_init(&config);
    g_free(config.arl); config.arl = g_strdup(arl);
    g_free(config.quality); config.quality = g_strdup(quality);
    config.disable_listening_history = disabled;
    geezer_listening_set_account(fixture->listening, &config, !strcmp(arl, first_arl) ? "1" : "2");
    geezer_config_clear(&config);
}

static void test_account_isolation(void)
{
    Fixture *fixture = fixture_new(first_arl);
    fixture->gate_call = 1;
    fixture->fail_call = 1;
    begin(fixture, "700", "MP3_128", 1);
    GeezerListeningSnapshot state = snapshot(1, 250000);
    geezer_listening_update(fixture->listening, &state);
    WAIT_UNTIL(gate_entered(fixture));
    state.listened_us = 2000000;
    geezer_listening_finish(fixture->listening, &state, TRUE);
    begin(fixture, "701", "MP3_128", 2);
    state = snapshot(2, 3000000);
    geezer_listening_finish(fixture->listening, &state, TRUE);
    change_account(fixture, second_arl, "FLAC", FALSE);
    begin(fixture, "800", "FLAC", 3);
    state = snapshot(3, 4000000);
    geezer_listening_finish(fixture->listening, &state, FALSE);
    release_gate(fixture);
    drain(fixture);
    g_assert_cmpuint(fixture->writes, ==, 3); /* Old active + only two new-account events. */
    assert_start(request_at(fixture, 0), "700", 0);
    assert_start(request_at(fixture, 1), "800", 1);
    assert_report(request_at(fixture, 2), "800", "FLAC", 4, FALSE, 1);
    g_assert_cmpuint(fixture->warnings, ==, 0); /* Obsolete failure is not new-account UI. */
    g_assert_cmpuint(fixture->ping[0], ==, 1);
    g_assert_cmpuint(fixture->ping[1], ==, 1);
    fixture_free(fixture);
}

static void test_listener_mismatch(void)
{
    Fixture *fixture = fixture_new(first_arl);
    begin(fixture, "700", "MP3_128", 1);
    GeezerListeningSnapshot state = snapshot(1, 2000000);
    geezer_listening_finish(fixture->listening, &state, FALSE);
    drain(fixture);
    g_assert_cmpuint(fixture->writes, ==, 2);
    g_assert_cmpuint(fixture->auth[0], ==, 1);

    /* Same credential, new selected listener. Neither the old cached session
     * nor a fresh response for listener 1 may send listener 2's events. */
    GeezerConfig other = {.active_id = "2", .arl = g_strdup(first_arl), .quality = g_strdup("MP3_128")};
    geezer_listening_set_account(fixture->listening, &other, other.active_id);
    geezer_config_clear(&other);
    begin(fixture, "701", "MP3_128", 2);
    state = snapshot(2, 2000000);
    geezer_listening_finish(fixture->listening, &state, FALSE);
    drain(fixture);
    g_assert_cmpuint(fixture->writes, ==, 2);
    g_assert_cmpuint(fixture->auth[0], ==, 3); /* One attempt per distinct event. */
    g_assert_cmpuint(fixture->warnings, ==, 1);
    fixture_free(fixture);
}

static void test_same_account_quality_keeps_work(void)
{
    Fixture *fixture = fixture_new(first_arl);
    fixture->gate_call = 1;
    begin(fixture, "700", "MP3_128", 1);
    GeezerListeningSnapshot state = snapshot(1, 250000);
    geezer_listening_update(fixture->listening, &state);
    WAIT_UNTIL(gate_entered(fixture));
    state.listened_us = 2000000;
    geezer_listening_finish(fixture->listening, &state, FALSE);
    change_account(fixture, first_arl, "FLAC", FALSE);
    begin(fixture, "701", "MP3_320", 2);
    state = snapshot(2, 3000000);
    geezer_listening_finish(fixture->listening, &state, FALSE);
    release_gate(fixture);
    drain(fixture);
    g_assert_cmpuint(fixture->writes, ==, 4);
    assert_start(request_at(fixture, 0), "700", 0);
    assert_report(request_at(fixture, 1), "700", "MP3_128", 2, FALSE, 0);
    assert_start(request_at(fixture, 2), "701", 0);
    assert_report(request_at(fixture, 3), "701", "MP3_320", 3, FALSE, 0);
    g_assert_cmpuint(fixture->warnings, ==, 0);
    fixture_free(fixture);
}

static void test_disabled_startup(void)
{
    Fixture *fixture = fixture_new_with_history(first_arl, TRUE);
    GeezerListeningSnapshot state = snapshot(1, 2000000);
    begin(fixture, "700", "FLAC", 1);
    geezer_listening_finish(fixture->listening, &state, FALSE);
    g_assert_cmpuint(geezer_listening_pending(fixture->listening), ==, 0);

    change_account(fixture, second_arl, "FLAC", TRUE);
    begin(fixture, "701", "FLAC", 2);
    state = snapshot(2, 3000000);
    geezer_listening_update(fixture->listening, &state);
    change_account(fixture, second_arl, "FLAC", FALSE);
    geezer_listening_finish(fixture->listening, &state, FALSE);
    drain(fixture);
    g_assert_cmpuint(fixture->ping[0], ==, 0);
    g_assert_cmpuint(fixture->ping[1], ==, 0);
    g_assert_cmpuint(fixture->writes, ==, 0);
    fixture_free(fixture);
}

static void test_toggle_with_held_write(void)
{
    Fixture *fixture = fixture_new(first_arl);
    fixture->gate_call = fixture->fail_call = 1;
    begin(fixture, "700", "FLAC", 1);
    GeezerListeningSnapshot state = snapshot(1, 2000000);
    geezer_listening_finish(fixture->listening, &state, FALSE);
    WAIT_UNTIL(gate_entered(fixture));
    begin(fixture, "701", "FLAC", 2);
    state = snapshot(2, 3000000);
    geezer_listening_update(fixture->listening, &state);
    g_assert_cmpuint(geezer_listening_pending(fixture->listening), ==, 3);

    change_account(fixture, first_arl, "FLAC", TRUE);
    geezer_listening_update(fixture->listening, &state);
    change_account(fixture, first_arl, "FLAC", FALSE);
    geezer_listening_finish(fixture->listening, &state, TRUE);
    /* Deliver any ready callbacks while the obsolete write is still held. */
    while (g_main_context_iteration(NULL, FALSE)) {}
    g_assert_cmpuint(geezer_listening_pending(fixture->listening), ==, 1);

    begin(fixture, "702", "FLAC", 3);
    state = snapshot(3, 4000000);
    geezer_listening_finish(fixture->listening, &state, FALSE);
    g_assert_cmpuint(geezer_listening_pending(fixture->listening), ==, 3);
    release_gate(fixture);
    drain(fixture);
    g_assert_cmpuint(fixture->writes, ==, 3);
    assert_start(request_at(fixture, 0), "700", 0);
    assert_start(request_at(fixture, 1), "702", 0);
    assert_report(request_at(fixture, 2), "702", "FLAC", 4, FALSE, 0);
    g_assert_cmpuint(fixture->auth[0], ==, 2);
    g_assert_cmpuint(fixture->max_transport, ==, 1);
    g_assert_cmpuint(fixture->warnings, ==, 0);
    fixture_free(fixture);
}

static void test_shutdown_drops_work(void)
{
    Fixture *fixture = fixture_new(first_arl);
    fixture->gate_call = 1;
    begin(fixture, "700", "MP3_128", 1);
    GeezerListeningSnapshot state = snapshot(1, 250000);
    geezer_listening_update(fixture->listening, &state);
    WAIT_UNTIL(gate_entered(fixture));
    state.listened_us = 2000000;
    geezer_listening_finish(fixture->listening, &state, TRUE);
    geezer_listening_shutdown(fixture->listening);
    g_assert_cmpuint(geezer_listening_pending(fixture->listening), <=, 1);
    change_account(fixture, second_arl, "FLAC", FALSE);
    begin(fixture, "800", "FLAC", 2);
    state = snapshot(2, 3000000);
    geezer_listening_update(fixture->listening, &state);
    geezer_listening_finish(fixture->listening, &state, FALSE);
    release_gate(fixture);
    drain(fixture);
    g_assert_cmpuint(fixture->writes, ==, 1);
    g_assert_cmpuint(fixture->warnings, ==, 0);
    g_assert_cmpuint(fixture->ping[1], ==, 0);
    fixture_free(fixture);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_assert_cmpint(curl_global_init(CURL_GLOBAL_DEFAULT), ==, CURLE_OK);
    g_test_add_func("/listening/observed-payload-and-session", test_observed_payload_and_session);
    g_test_add_func("/listening/ineligible-and-stale", test_ineligible_and_stale);
    g_test_add_func("/listening/subsecond-and-repeat", test_subsecond_and_repeat);
    g_test_add_func("/listening/stale-finish-keeps-current", test_stale_finish_keeps_current);
    g_test_add_func("/listening/reentrant-finish-once", test_reentrant_finish_once);
    g_test_add_func("/listening/fifo-and-nonblocking", test_fifo_and_nonblocking);
    g_test_add_func("/listening/failure-no-retry-and-session", test_failure_no_retry_and_refresh_session);
    g_test_add_func("/listening/warning-coalescing", test_warning_coalescing);
    g_test_add_func("/listening/observed-acknowledgements-keep-session", test_observed_acknowledgements_keep_session);
    g_test_add_func("/listening/diagnostic-response-redaction", test_diagnostic_response_redaction);
    g_test_add_func("/listening/queue-bound", test_queue_bound);
    g_test_add_func("/listening/account-isolation", test_account_isolation);
    g_test_add_func("/listening/listener-mismatch", test_listener_mismatch);
    g_test_add_func("/listening/same-account-quality", test_same_account_quality_keeps_work);
    g_test_add_func("/listening/disabled-startup", test_disabled_startup);
    g_test_add_func("/listening/toggle-with-held-write", test_toggle_with_held_write);
    g_test_add_func("/listening/shutdown", test_shutdown_drops_work);
    int result = g_test_run();
    curl_global_cleanup();
    return result;
}
