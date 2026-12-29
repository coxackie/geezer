#include "controller.h"
#include "controller-private.h"
#include "catalogue.h"
#include "json.h"
#include "discography_fixture.h"
#include "test_helpers.h"

#include <curl/curl.h>
#include <stdio.h>
#include <string.h>
#include "audio_fixture.h"

/* Real controller, GTask workers and GStreamer; only remote service replies
 * are substituted. Gates deliberately deliver obsolete replies after newer
 * user actions, including after cancellation. No network access is needed. */
typedef struct {
    gchar *key;
    gboolean entered, released;
} Gate;

typedef struct {
    AudioPeer peer;
    GThread *thread;
    int sockets[2];
} AudioConnection;

typedef struct {
    guint account;
    gboolean report;
    gchar *body;
} ListenEvent;

typedef enum { PROFILE_PAGED, PROFILE_FULL, PROFILE_REPEAT, PROFILE_OVERLAP, PROFILE_FIND } ProfileReply;
typedef enum { RADIO_TRACKS, RADIO_EMPTY, RADIO_FAILURE } RadioReply;

typedef struct {
    GeezerController *controller;
    GThread *owner;
    GMutex mutex;
    GCond condition;
    Gate gates[16];
    guint gate_count, in_transport, playlist_calls[64], mix_calls;
    const gchar *expected_flow;
    gboolean discovery_page_error;
    gint smart_reads;
    GPtrArray *media_formats; /* Requested wire formats, in dispatch order. */
    guint requests, authentications[2], privacy_writes;
    const gchar *quality_options[2]; /* Optional static USER.OPTIONS members per account. */
    guint release_total, release_calls, last_release_offset, artist_detail_calls;
    guint release_order_calls[GEEZER_RELEASE_ORDER_COUNT];
    guint bio_calls, similar_calls, similar_total, similar_limit, featured_calls;
    gboolean featured_error;
    gboolean bio_error, empty_bio, fail_similar_continuation, short_similar_pages;
    guint search_calls, max_search_limit, collection_total, fail_playlist_offset, fail_release_offset;
    gint album_reads, top_reads, album_headers;
    gint track_reads, track_ids, bad_track_read;
    guint replace_nth_row, denied_rows, radio_track; /* Nonzero: repeat this candidate on every radio row. */
    RadioReply radio_reply;
    gboolean identical_mixes, remove_earlier_duplicate, header_error, partial_header, release_error;
    gboolean album_credits, inconsistent_release_page, mixed_releases;
    gboolean search_error, auth_error, media_error;
    guint verified_id_override;
    guint history_calls[2], history_total[2], history_revision[2];
    gboolean history_error[2];
    GHashTable *remote_favourites[2];
    gboolean favourite_read_error, favourite_write_error, favourite_write_applied;
    guint favourite_reads, favourite_writes, favourite_changes, favourite_refreshes;
    ProfileReply saved_profile;
    guint saved_profile_offset, saved_profile_limit, album_date_batches, album_date_ids;
    guint playlist_writes, playlist_headers, confirmed_adds, confirmed_removes, playlist_errors;
    guint menu_reads, browse_menu_reads, menu_rows, publications, menu_errors;
    guint managed[GEEZER_PLAYLIST_CREATE + 1], menu_invalidations;
    gboolean menu_error, menu_omits_total, menu_denies_favourite, menu_dates, menu_hidden;
    const gchar *song_pages[3];
    gboolean playlist_transport_error;
    const gchar *playlist_write_reply, *playlist_header_reply, *expected_playlist_reason;
    guint fail_favourite_offset;
    guint errors, changes, listing_changes, release_changes, suggestion_changes, queue_edits, account_changes;
    gchar *last_error, *last_edit;
    GPtrArray *listens;
    gboolean listen_report_error;
    guint listening_warnings;
    GPtrArray *audio_connections;
    guint8 *audio_data;
    gsize audio_length;
} Fixture;

static void fixture_audio_duration(Fixture *fixture, guint seconds);

static const gchar token[] =
    "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
static const gchar other_token[] =
    "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210";


#define WAIT_UNTIL(condition) do { \
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND; \
    while (!(condition) && g_get_monotonic_time() < deadline) pump(2); \
    g_assert_true(condition); \
} while (0)

static void on_changed(GeezerController *controller, Fixture *fixture)
{
    (void)controller;
    g_assert_true(g_thread_self() == fixture->owner);
    ++fixture->changes;
}

static void on_listing_changed(GeezerController *controller, Fixture *fixture)
{
    (void)controller;
    g_assert_true(g_thread_self() == fixture->owner);
    ++fixture->listing_changes;
}

static void count_change(GeezerController *controller, guint *count)
{
    (void)controller;
    ++*count;
}

static void on_account_changed(GeezerController *controller, Fixture *fixture)
{
    (void)controller;
    g_assert_true(g_thread_self() == fixture->owner);
    ++fixture->account_changes;
}

static void on_releases_changed(GeezerController *controller, Fixture *fixture)
{
    (void)controller;
    g_assert_true(g_thread_self() == fixture->owner);
    ++fixture->release_changes;
}

static void on_suggestions_changed(GeezerController *controller, Fixture *fixture)
{
    (void)controller;
    g_assert_true(g_thread_self() == fixture->owner);
    ++fixture->suggestion_changes;
}

static void on_favourites_changed(GeezerController *controller, Fixture *fixture)
{
    (void)controller;
    g_assert_true(g_thread_self() == fixture->owner);
    ++fixture->favourite_changes;
}

static void on_favourites_refreshed(GeezerController *controller, Fixture *fixture)
{
    (void)controller;
    g_assert_true(g_thread_self() == fixture->owner);
    ++fixture->favourite_refreshes;
}

static void on_queue_edited(GeezerController *controller, const gchar *description,
                            Fixture *fixture)
{
    (void)controller;
    g_assert_true(g_thread_self() == fixture->owner);
    g_assert_nonnull(description);
    g_assert_true(*description != '\0');
    ++fixture->queue_edits;
    g_free(fixture->last_edit);
    fixture->last_edit = g_strdup(description);
}

static void on_error(GeezerController *controller, const gchar *message, Fixture *fixture)
{
    (void)controller;
    g_assert_true(g_thread_self() == fixture->owner);
    ++fixture->errors;
    g_free(fixture->last_error);
    fixture->last_error = g_strdup(message);
}

static void on_listening_warning(GeezerController *controller, const gchar *message,
                                 Fixture *fixture)
{
    (void)controller;
    g_assert_true(g_thread_self() == fixture->owner);
    g_assert_null(strstr(message, token));
    g_assert_null(strstr(message, other_token));
    g_assert_null(strstr(message, "CANARY"));
    ++fixture->listening_warnings;
}

static void listen_event_free(gpointer data)
{
    ListenEvent *event = data;
    g_free(event->body);
    g_free(event);
}

#define FIXTURE_COVER_ID "0123456789abcdefABCDEF0123456789"
#define FIXTURE_COVER_URI "https://e-cdn-images.dzcdn.net/images/cover/" FIXTURE_COVER_ID "/1024x1024-000000-100-0-0.jpg"

static cJSON *track_json_id(guint id, const gchar *title)
{
    cJSON *track = cJSON_CreateObject();
    cJSON_AddNumberToObject(track, "SNG_ID", id);
    cJSON_AddStringToObject(track, "SNG_TITLE", title);
    cJSON_AddStringToObject(track, "ART_NAME", "Fixture artist");
    /* Two lead artists with the same display name in the continuation fixtures. */
    cJSON_AddNumberToObject(track, "ART_ID", id == 730005 ? 93 : 77);
    cJSON_AddStringToObject(track, "ALB_TITLE", "Fixture album");
    cJSON_AddNumberToObject(track, "ALB_ID", 88);
    if (id == 400001) cJSON_AddStringToObject(track, "ALB_PICTURE", FIXTURE_COVER_ID);
    cJSON_AddNumberToObject(track, "DURATION", 8);
    cJSON_AddStringToObject(track, "TRACK_TOKEN", "synthetic-track-token");
    return track;
}

static gchar *track_page(const gchar *title)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *results = cJSON_AddObjectToObject(root, "results");
    cJSON_AddNumberToObject(results, "total", 1);
    cJSON *data = cJSON_AddArrayToObject(results, "data");
    cJSON_AddItemToArray(data, track_json_id(123456, title));
    gchar *reply = geezer_json_print(root);
    cJSON_Delete(root);
    return reply;
}

static gchar *history_page(Fixture *fixture, guint account, const cJSON *body)
{
    const cJSON *nb = cJSON_GetObjectItemCaseSensitive(body, "nb");
    g_assert_true(cJSON_IsNumber(nb));
    g_assert_cmpfloat(nb->valuedouble, ==, 100);
    g_assert_cmpint(cJSON_GetArraySize(body), ==, 1); /* No invented pagination. */
    g_mutex_lock(&fixture->mutex);
    ++fixture->history_calls[account];
    guint total = fixture->history_total[account];
    guint revision = fixture->history_revision[account];
    gboolean failed = fixture->history_error[account];
    g_mutex_unlock(&fixture->mutex);
    if (failed) return g_strdup("{\"error\":[\"private-history-CANARY\"]}");
    cJSON *root = cJSON_CreateObject();
    cJSON_AddArrayToObject(root, "error");
    cJSON *results = cJSON_AddObjectToObject(root, "results");
    cJSON *data = cJSON_AddArrayToObject(results, "data");
    cJSON_AddNumberToObject(results, "total", total);
    static const guint albums[] = {91, 88, 91, 88, 42, 42, 17, 85, 73};
    for (guint i = 0; i < total; ++i) {
        guint id = 17 + account * 1000 + revision * 100 + (i == 2 ? 0 : i);
        gchar *title = g_strdup_printf("Recent %u:%u:%u", account, revision, i);
        cJSON *track = track_json_id(id, title);
        g_free(title);
        cJSON_SetNumberValue(cJSON_GetObjectItemCaseSensitive(track, "ALB_ID"),
                             account * 1000 + albums[i % G_N_ELEMENTS(albums)]);
        cJSON_AddNumberToObject(track, "TS", 1700000000 - i);
        cJSON_AddItemToArray(data, track);
    }
    gchar *reply = geezer_json_print(root);
    cJSON_Delete(root);
    return reply;
}

static void remote_favourite(Fixture *fixture, guint account, const gchar *path, gboolean saved)
{
    g_mutex_lock(&fixture->mutex);
    if (saved) g_hash_table_add(fixture->remote_favourites[account], g_strdup(path));
    else g_hash_table_remove(fixture->remote_favourites[account], path);
    g_mutex_unlock(&fixture->mutex);
}

static gint favourite_path_order(gconstpointer a, gconstpointer b)
{ return g_strcmp0(*(const gchar *const *)a, *(const gchar *const *)b); }

/* The same paginated server fixture supplies membership reads and the
 * visible account libraries, so a deletion changes their actual offsets. */
static gchar *favourite_page(Fixture *fixture, guint account, guint kind, const cJSON *body)
{
    static const gchar *prefix[] = {"/track/", "/album/", "/artist/"};
    static const gchar *id_key[] = {"SNG_ID", "ALB_ID", "ART_ID"};
    static const gchar *tabs[] = {NULL, "albums", "artists"};
    const cJSON *start = cJSON_GetObjectItemCaseSensitive(body, "start");
    const cJSON *nb = cJSON_GetObjectItemCaseSensitive(body, "nb");
    g_assert_true(cJSON_IsNumber(start));
    g_assert_true(cJSON_IsNumber(nb));
    guint offset = (guint)start->valueint, limit = (guint)nb->valueint;
    g_assert_cmpuint(limit, >, 0);
    g_mutex_lock(&fixture->mutex);
    ++fixture->favourite_reads;
    ProfileReply profile = kind ? fixture->saved_profile : PROFILE_PAGED;
    if (profile != PROFILE_PAGED) {
        fixture->saved_profile_offset = offset;
        fixture->saved_profile_limit = limit;
    }
    if (fixture->favourite_read_error ||
        (fixture->fail_favourite_offset && offset >= fixture->fail_favourite_offset)) {
        g_mutex_unlock(&fixture->mutex);
        return g_strdup("{\"error\":[\"private-CANARY\"]}");
    }
    GPtrArray *paths = g_ptr_array_new_with_free_func(g_free);
    GHashTableIter iter;
    gpointer key;
    g_hash_table_iter_init(&iter, fixture->remote_favourites[account]);
    while (g_hash_table_iter_next(&iter, &key, NULL))
        if (g_str_has_prefix(key, prefix[kind])) g_ptr_array_add(paths, g_strdup(key));
    g_mutex_unlock(&fixture->mutex);
    g_ptr_array_sort(paths, favourite_path_order);
    cJSON *document = cJSON_CreateObject();
    cJSON *section = cJSON_AddObjectToObject(document, "results");
    if (kind) section = cJSON_AddObjectToObject(cJSON_AddObjectToObject(section, "TAB"), tabs[kind]);
    cJSON_AddNumberToObject(section, "total", paths->len);
    cJSON *data = cJSON_AddArrayToObject(section, "data");
    if (profile == PROFILE_FULL) { offset = 0; limit = paths->len; } /* Ignores start/nb. */
    if (profile == PROFILE_REPEAT) offset = 0; /* Ignores start, still caps at nb. */
    for (guint i = offset; i < paths->len && i - offset < limit; ++i) {
        /* A plausible final page: the right count and a new leading row,
         * but the provider then repeats rows from the first offset. */
        guint position = profile == PROFILE_OVERLAP && offset && i > offset ? i - offset - 1 : i;
        const gchar *id = strrchr(g_ptr_array_index(paths, position), '/') + 1;
        cJSON *entry = kind ? cJSON_CreateObject() : track_json_id((guint)g_ascii_strtoull(id, NULL, 10), id);
        cJSON_DeleteItemFromObjectCaseSensitive(entry, id_key[kind]);
        cJSON_AddStringToObject(entry, id_key[kind], id);
        if (kind == 1) cJSON_AddStringToObject(entry, "ALB_TITLE", id);
        if (kind) cJSON_AddStringToObject(entry, "ART_NAME", id);
        if (profile == PROFILE_FULL) {
            /* Newest is the last raw row; the others are already newest-first. */
            guint last = paths->len - 1;
            g_autofree gchar *stamp = g_strdup_printf("2025-01-01 00:00:%02u", i == last ? last : last - 1 - i);
            cJSON_AddStringToObject(entry, "DATE_FAVORITE", stamp);
        }
        cJSON_AddItemToArray(data, entry);
    }
    gchar *reply = geezer_json_print(document);
    cJSON_Delete(document);
    g_ptr_array_unref(paths);
    return reply;
}

static gchar *saved_album_dates(Fixture *fixture, const cJSON *body)
{
    const cJSON *ids = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(body, "variables"), "ids");
    g_assert_true(cJSON_IsArray(ids));
    int count = cJSON_GetArraySize(ids);
    g_assert_cmpint(count, >, 0);
    g_assert_cmpint(count, <=, 50);
    g_mutex_lock(&fixture->mutex);
    ++fixture->album_date_batches;
    fixture->album_date_ids += (guint)count;
    g_mutex_unlock(&fixture->mutex);

    cJSON *doc = cJSON_CreateObject();
    cJSON *albums = cJSON_AddArrayToObject(cJSON_AddObjectToObject(doc, "data"), "albumsByIds");
    const cJSON *id;
    cJSON_ArrayForEach(id, ids) {
        g_assert_true(cJSON_IsString(id));
        cJSON *album = cJSON_CreateObject();
        cJSON_AddStringToObject(album, "id", id->valuestring);
        cJSON_AddStringToObject(album, "releaseDate", "1998-06-07");
        cJSON_AddItemToArray(albums, album);
    }
    gchar *reply = geezer_json_print(doc);
    cJSON_Delete(doc);
    return reply;
}

static gchar *collection_page(guint collection, const cJSON *body, guint replace_nth_row,
                             gboolean remove_earlier_duplicate, guint total, guint denied_rows)
{
    guint count = collection == 13 ? 125 : 6;
    if (total && (collection == 12 || collection == 13)) count = total;
    if (remove_earlier_duplicate && collection == 12) --count;
    const cJSON *start = cJSON_GetObjectItemCaseSensitive(body, "start");
    const cJSON *nb = cJSON_GetObjectItemCaseSensitive(body, "nb");
    guint offset = cJSON_IsNumber(start) ? (guint)start->valueint : 0;
    guint limit = cJSON_IsNumber(nb) && nb->valueint >= 0 ? (guint)nb->valueint : count;
    static const guint ids[] = {400001, 400002, 400001, 400003, 400001, 400004};
    cJSON *root = cJSON_CreateObject();
    cJSON *results = cJSON_AddObjectToObject(root, "results");
    cJSON_AddNumberToObject(results, "total", count);
    cJSON *data = cJSON_AddArrayToObject(results, "data");
    for (guint i = offset; i < count && i - offset < limit; ++i) {
        guint original = remove_earlier_duplicate && collection == 12 ? i + 1 : i;
        guint id = collection == 13 ? ((i == 4 || i == 77) ? 500001 : 600000 + i) :
            collection == 12 && total ? 100000 + original : ids[original];
        if (collection == 12 && i + 1 == replace_nth_row) id = 700000 + i;
        if (collection == 61 && i + 1 == count) id = 730005; /* Guest-led closing track on artist 77's album. */
        gchar *title = g_strdup_printf("Collection %u item %u", collection, i);
        cJSON *track = track_json_id(id, title);
        if (i < 32 && (denied_rows & (1u << i))) cJSON_AddFalseToObject(track, "readable");
        cJSON_AddItemToArray(data, track);
        g_free(title);
    }
    gchar *reply = geezer_json_print(root);
    cJSON_Delete(root);
    return reply;
}

/* Synthetic /album/15: the gateway grants the middle songs but has no rights
 * evidence for the bookends. Only the anonymous album header denies those. */
static gchar *availability_album(gboolean public_header)
{
    GString *reply = g_string_new(public_header ? "{\"id\":15,\"tracks\":{\"data\":[" :
                                                 "{\"results\":{\"total\":15,\"data\":[");
    for (guint i = 0; i < 15; ++i) {
        guint number = public_header ? (i + 1) % 15 + 1 : i + 1; /* Join by ID, not header order. */
        gboolean playable = number != 1 && number != 15;
        if (i) g_string_append_c(reply, ',');
        if (public_header)
            g_string_append_printf(reply, "{\"id\":%u,\"readable\":%s}", number, playable ? "true" : "false");
        else
            g_string_append_printf(reply, "{\"SNG_ID\":%u,\"SNG_TITLE\":\"Song %u\",\"TRACK_NUMBER\":%u,\"RIGHTS\":{%s}}",
                number, number, number, playable ? "\"STREAM_SUB_AVAILABLE\":true" : "");
    }
    return g_string_free(g_string_append(reply, "]}}"), FALSE);
}

static gchar *search_page(const cJSON *body, const gchar *query)
{
    const cJSON *output = cJSON_GetObjectItemCaseSensitive(body, "output");
    g_assert_true(cJSON_IsString(output));
    if (!strcmp(output->valuestring, "TRACK")) {
        if (!strcmp(query, "full-context"))
            return collection_page(13, body, FALSE, FALSE, 125, 0);
        if (!strcmp(query, "overlap")) {
            int start = cJSON_GetObjectItemCaseSensitive(body, "start")->valueint;
            if (!start) return g_strdup("{\"results\":{\"total\":5,\"data\":[{\"SNG_ID\":1},{\"SNG_ID\":2}]}}");
            if (start == 2) return g_strdup("{\"results\":{\"total\":5,\"data\":[{\"SNG_ID\":2}]}}");
            if (start == 3) return g_strdup("{\"results\":{\"total\":5,\"start\":3,\"data\":[{\"SNG_ID\":2}]}}");
            g_assert_cmpint(start, ==, 4);
            return g_strdup("{\"results\":{\"total\":5,\"data\":[{\"SNG_ID\":3}]}}");
        }
        gchar *title = g_strdup_printf("Search %s", query);
        gchar *reply = track_page(title);
        g_free(title);
        return reply;
    }
    cJSON *root = cJSON_CreateObject();
    cJSON *results = cJSON_AddObjectToObject(root, "results");
    cJSON_AddNumberToObject(results, "total", 1);
    cJSON *data = cJSON_AddArrayToObject(results, "data");
    cJSON *entry = cJSON_CreateObject();
    if (!strcmp(output->valuestring, "ARTIST")) {
        cJSON_AddNumberToObject(entry, "ART_ID", 77);
        cJSON_AddStringToObject(entry, "ART_NAME", query);
        if (!strcmp(query, "repeat-page")) {
            cJSON_SetNumberValue(cJSON_GetObjectItemCaseSensitive(results, "total"), 500);
            for (guint i = 1; i < 50; ++i) {
                cJSON *extra = cJSON_Duplicate(entry, TRUE);
                cJSON_SetNumberValue(cJSON_GetObjectItemCaseSensitive(extra, "ART_ID"), i);
                cJSON_AddItemToArray(data, extra);
            }
        }
    } else if (!strcmp(output->valuestring, "ALBUM")) {
        cJSON_AddNumberToObject(entry, "ALB_ID", 88);
        cJSON_AddStringToObject(entry, "ALB_TITLE", query);
        cJSON_AddNumberToObject(entry, "ART_ID", 77);
        cJSON_AddStringToObject(entry, "ART_NAME", "Fixture artist");
    } else {
        g_assert_cmpstr(output->valuestring, ==, "PLAYLIST");
        gboolean paged = !strcmp(query, "paged-cards");
        gboolean foreign = paged || !strcmp(query, "follow-cards") || !strcmp(query, "duplicate-cards");
        cJSON_AddNumberToObject(entry, "PLAYLIST_ID", foreign ? 13 : 12);
        cJSON_AddStringToObject(entry, "TITLE", query);
        if (foreign) {
            cJSON_AddNumberToObject(entry, "TYPE", 0);
            cJSON_AddNumberToObject(entry, "PARENT_USER_ID", 43);
            if (paged) {
                int start = cJSON_GetObjectItemCaseSensitive(body, "start")->valueint;
                g_assert_true(start == 0 || start == 2);
                cJSON *extra = cJSON_Duplicate(entry, TRUE);
                cJSON_SetNumberValue(cJSON_GetObjectItemCaseSensitive(extra, "PLAYLIST_ID"), start ? 15 : 14);
                cJSON_AddItemToArray(data, extra);
                cJSON_SetNumberValue(cJSON_GetObjectItemCaseSensitive(results, "total"), 4);
            } else if (!strcmp(query, "duplicate-cards")) {
                cJSON_AddItemToArray(data, cJSON_Duplicate(entry, TRUE));
                cJSON_SetNumberValue(cJSON_GetObjectItemCaseSensitive(results, "total"), 2);
            }
        }
    }
    cJSON_AddItemToArray(data, entry);
    gchar *reply = geezer_json_print(root);
    cJSON_Delete(root);
    return reply;
}

static gchar *resolved_page(const cJSON *body)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *results = cJSON_AddObjectToObject(root, "results");
    cJSON *data = cJSON_AddArrayToObject(results, "data");
    const cJSON *ids = cJSON_GetObjectItemCaseSensitive(body, "sng_ids");
    const cJSON *value;
    cJSON_ArrayForEach(value, ids) {
        guint id = cJSON_IsString(value) ? (guint)g_ascii_strtoull(value->valuestring, NULL, 10) : (guint)value->valueint;
        cJSON *track = track_json_id(id, "Resolved fixture");
        if (id == 919191) cJSON_AddFalseToObject(track, "readable");
        else if (id != 123456) {
            /* Every synthetic ID resolves to the same encrypted audio fixture.
             * This also exercises real service fallback-ID substitution. */
            cJSON *fallback = cJSON_AddObjectToObject(track, "FALLBACK");
            cJSON_AddNumberToObject(fallback, "SNG_ID", 123456);
            cJSON_AddStringToObject(fallback, "TRACK_TOKEN", "synthetic-fallback-token");
            if (id == 100000) cJSON_AddNumberToObject(fallback, "GAIN", -9); /* −6 dB on resolve. */
        }
        cJSON_AddItemToArray(data, track);
    }
    cJSON_AddNumberToObject(results, "total", cJSON_GetArraySize(data));
    gchar *reply = geezer_json_print(root);
    cJSON_Delete(root);
    return reply;
}

enum { STUDIO, EP, SINGLE, LIVE, COMPILATION, ALL_TYPES };

typedef struct {
    const gchar *artist; /* Borrowed from the request. */
    GeezerReleaseOrder order;
    guint section, offset, limit; /* Offset in this wire connection, not in the listing. */
} ReleaseQuery;

static gchar *cursor_prefix(const ReleaseQuery *query)
{
    return g_strdup_printf("page:%s:%u:%u:", query->artist, (guint)query->order, query->section);
}

static ReleaseQuery parse_release_query(const cJSON *body)
{
    const cJSON *vars = cJSON_GetObjectItemCaseSensitive(body, "variables");
    ReleaseQuery query = {.artist = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(vars, "artistId"))};
    g_assert_nonnull(query.artist);
    const gchar *order = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(vars, "order"));
    if (!g_strcmp0(order, "RELEASE_DATE")) query.order = GEEZER_RELEASE_ORDER_DATE;
    else if (!g_strcmp0(order, "ALPHA")) query.order = GEEZER_RELEASE_ORDER_ALPHA;
    else { g_assert_cmpstr(order, ==, "RANK"); query.order = GEEZER_RELEASE_ORDER_RANK; }
    const cJSON *types = cJSON_GetObjectItemCaseSensitive(vars, "types");
    const cJSON *subtype = cJSON_GetObjectItemCaseSensitive(vars, "subType");
    g_assert_true(cJSON_IsArray(types));
    if (cJSON_GetArraySize(types) == 0) query.section = ALL_TYPES;
    else {
        g_assert_cmpint(cJSON_GetArraySize(types), ==, 1);
        const gchar *type = cJSON_GetStringValue(cJSON_GetArrayItem(types, 0));
        if (!g_strcmp0(type, "EP")) query.section = EP;
        else if (!g_strcmp0(type, "SINGLES")) query.section = SINGLE;
        else {
            g_assert_cmpstr(type, ==, "ALBUM");
            const gchar *sub = cJSON_GetStringValue(subtype);
            if (!g_strcmp0(sub, "LIVE")) query.section = LIVE;
            else if (!g_strcmp0(sub, "COMPILATION")) query.section = COMPILATION;
            else { g_assert_cmpstr(sub, ==, "STUDIO"); query.section = STUDIO; }
        }
    }
    if (query.section == EP || query.section == SINGLE || query.section == ALL_TYPES)
        g_assert_true(cJSON_IsNull(subtype));
    const cJSON *first = cJSON_GetObjectItemCaseSensitive(vars, "first");
    g_assert_true(cJSON_IsNumber(first));
    g_assert_cmpint(first->valueint, >, 0);
    g_assert_cmpint(first->valueint, <=, GEEZER_ARTIST_RELEASE_PAGE_SIZE);
    query.limit = (guint)first->valueint;
    const cJSON *after = cJSON_GetObjectItemCaseSensitive(vars, "after");
    if (!cJSON_IsNull(after)) {
        g_assert_true(cJSON_IsString(after));
        g_autofree gchar *prefix = cursor_prefix(&query);
        g_assert_true(g_str_has_prefix(after->valuestring, prefix));
        guint64 offset;
        g_assert_true(g_ascii_string_to_unsigned(after->valuestring + strlen(prefix), 10, 1, G_MAXUINT, &offset, NULL));
        query.offset = (guint)offset;
    }
    return query;
}

/* In the mixed fixture the five named sections contain 123 releases. The
 * all-type connection repeats those before the two Other records: a valid
 * page can publish zero rows, even though its wire cursor advanced. */
static const guint section_start[] = {0, 100, 110, 120, 122, 123, 125};

static gchar *discography_page(const ReleaseQuery *query, guint count, gboolean mixed, gboolean inconsistent)
{
    guint base = 0, total = count;
    if (mixed) {
        g_assert_cmpuint(count, ==, 125);
        if (query->section != ALL_TYPES) {
            base = section_start[query->section];
            total = section_start[query->section + 1] - base;
        }
    } else if (query->section != STUDIO && query->section != ALL_TYPES) total = 0;
    g_assert_cmpuint(query->offset, <=, total);
    guint end = MIN(query->offset + query->limit, total);
    g_autofree gchar *prefix = cursor_prefix(query);
    gchar *cursor = end ? g_strdup_printf("%s%u", prefix, end) : NULL;
    cJSON *edges;
    cJSON *root = discography_fixture_connection(query->artist, inconsistent || end < total, cursor, &edges);
    g_free(cursor);
    for (guint i = query->offset; !inconsistent && i < end; ++i) {
        /* DATE is newest first. ALPHA follows titles (a rotation of RANK). */
        guint index = base + (query->order == GEEZER_RELEASE_ORDER_DATE ? total - i - 1 :
            query->order == GEEZER_RELEASE_ORDER_ALPHA && base == 0 ? (i + 1) % total : i);
        guint section = STUDIO;
        while (mixed && section < ALL_TYPES && index >= section_start[section + 1]) ++section;

        gchar *id = g_strdup_printf("%u", 88 + index);
        gchar *title = count == 1 ? g_strdup("Artist release") :
            g_strdup_printf("Release %05u", (index + count - 1) % count);
        cJSON *node = discography_fixture_node(edges, id, title, section == SINGLE ? "SINGLES" :
            section == EP ? "EP" : section == ALL_TYPES ? "UNKNOWN" : "ALBUM");
        cJSON *flags = cJSON_AddObjectToObject(node, "subtypes");
        cJSON_AddBoolToObject(flags, "isStudio", section == STUDIO);
        cJSON_AddBoolToObject(flags, "isLive", section == LIVE);
        cJSON_AddBoolToObject(flags, "isCompilation", section == COMPILATION);
        cJSON_AddBoolToObject(flags, "isKaraoke", FALSE);
        g_free(title);
        g_free(id);
    }
    gchar *reply = geezer_json_print(root);
    cJSON_Delete(root);
    return reply;
}

static gchar *artist_radio_page(guint batch, guint denied_rows, guint radio_track, guint limit)
{
    GString *reply = g_string_new("{\"data\":[");
    for (guint i = 0; i < MIN(4u, limit); ++i) {
        guint id = radio_track ? radio_track : 800000 + batch * 10 + i;
        g_string_append_printf(reply, "%s{\"id\":%u,\"type\":\"track\",\"title\":\"Mix fixture\",\"duration\":8,"
            "\"artist\":{\"id\":%u,\"name\":\"Fixture artist\"},\"album\":{\"id\":88,\"title\":\"Fixture album\"},"
            "\"readable\":%s}", i ? "," : "", id, id == 730005 ? 93u : 77u, denied_rows & (1u << i) ? "false" : "true");
    }
    return g_string_free(g_string_append(reply, "]}"), FALSE);
}

static gchar *mix_page(guint batch, guint denied_rows)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *results = cJSON_AddObjectToObject(root, "results");
    cJSON *data = cJSON_AddArrayToObject(results, "data");
    for (guint i = 0; i < 4; ++i) {
        cJSON *track = track_json_id(800000 + batch * 10 + i, "Mix fixture");
        if (denied_rows & (1u << i)) cJSON_AddFalseToObject(track, "readable");
        cJSON_AddItemToArray(data, track);
    }
    gchar *reply = geezer_json_print(root);
    cJSON_Delete(root);
    return reply;
}

static void audio_connection_free(gpointer data)
{
    AudioConnection *connection = data;
    atomic_store(&connection->peer.stop, TRUE);
    shutdown(connection->sockets[0], SHUT_RDWR);
    shutdown(connection->sockets[1], SHUT_RDWR);
    g_thread_join(connection->thread);
    close(connection->sockets[0]); close(connection->sockets[1]);
    g_free(connection);
}

static void prepare_audio_connection(Fixture *fixture)
{
    /* A cancelled HTTP response may still contain unread bytes. Real new
     * streams have independent connections; reusing a socketpair here would
     * feed an old response body to the next CURL handle and make replacements
     * fail nondeterministically. Keep each peer alive through fixture cleanup. */
    AudioConnection *connection = g_new0(AudioConnection, 1);
    g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM, 0, connection->sockets), ==, 0);
    connection->peer.socket = connection->sockets[1];
    connection->peer.data = fixture->audio_data;
    connection->peer.length = fixture->audio_length;
    atomic_init(&connection->peer.stop, FALSE);
    atomic_init(&connection->peer.requests, 0);
    connection->thread = g_thread_new("controller-audio", audio_peer_run, &connection->peer);
    g_mutex_lock(&fixture->mutex);
    g_ptr_array_add(fixture->audio_connections, connection);
    g_mutex_unlock(&fixture->mutex);
    geezer_player_test_connect_fd(geezer_controller_player(fixture->controller), connection->sockets[0]);
}

static guint audio_requests(Fixture *fixture)
{
    guint requests = 0;
    g_mutex_lock(&fixture->mutex);
    for (guint i = 0; i < fixture->audio_connections->len; ++i) {
        AudioConnection *connection = g_ptr_array_index(fixture->audio_connections, i);
        requests += atomic_load(&connection->peer.requests);
    }
    g_mutex_unlock(&fixture->mutex);
    return requests;
}

static void enter_transport(Fixture *fixture, const gchar *key, guint playlist, const ReleaseQuery *releases)
{
    g_mutex_lock(&fixture->mutex);
    ++fixture->in_transport;
    if (playlist < G_N_ELEMENTS(fixture->playlist_calls))
        ++fixture->playlist_calls[playlist];
    if (g_str_has_prefix(key, "mix")) ++fixture->mix_calls;
    if (g_str_equal(key, "privacy-write")) ++fixture->privacy_writes;
    if (g_str_has_prefix(key, "favourite-write:")) ++fixture->favourite_writes;
    if (g_str_has_prefix(key, "playlist-write:")) ++fixture->playlist_writes;
    if (g_str_equal(key, "playlist-header")) ++fixture->playlist_headers;
    if (g_str_equal(key, "playlist-menu")) ++fixture->menu_reads;
    if (g_str_equal(key, "playlist-browse")) ++fixture->browse_menu_reads;
    if (releases->artist) {
        ++fixture->release_calls;
        ++fixture->release_order_calls[releases->order];
        if (releases->section == STUDIO) fixture->last_release_offset = releases->offset;
    }
    for (guint i = 0; i < fixture->gate_count; ++i) {
        Gate *gate = &fixture->gates[i];
        if (!gate->entered && g_str_equal(gate->key, key)) {
            gate->entered = TRUE;
            g_cond_broadcast(&fixture->condition);
            while (!gate->released) g_cond_wait(&fixture->condition, &fixture->mutex);
            break;
        }
    }
    g_mutex_unlock(&fixture->mutex);
}

static gchar *similar_reply(Fixture *fixture, guint offset, guint limit)
{
    g_assert_cmpuint(limit, >, 0);
    g_assert_cmpuint(limit, <=, fixture->similar_limit);
    g_mutex_lock(&fixture->mutex);
    ++fixture->similar_calls;
    guint total = fixture->similar_total;
    if (fixture->short_similar_pages) limit = 1;
    gboolean fail = offset && fixture->fail_similar_continuation;
    g_mutex_unlock(&fixture->mutex);
    if (fail) return g_strdup("{\"error\":{}}");
    GString *reply = g_string_new("{\"data\":[");
    for (guint i = offset; i < MIN(offset + limit, total); ++i)
        g_string_append_printf(reply, "%s{\"id\":%u,\"name\":\"Artist %u\"}", i == offset ? "" : ",", 800 + i, i);
    g_string_append_printf(reply, "],\"total\":%u}", total);
    return g_string_free(reply, FALSE);
}

static gchar *featured_reply(Fixture *f, const cJSON *body, gchar **key)
{
    const cJSON *vars = cJSON_GetObjectItemCaseSensitive(body, "variables");
    const gchar *artist = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(vars, "artistId"));
    const gchar *order = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(vars, "order"));
    const gchar *after = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(vars, "after"));
    *key = g_strdup_printf("featured:%s:%s:%s", artist, order, after ? after : "first");
    g_mutex_lock(&f->mutex);
    ++f->featured_calls;
    gboolean fail = f->featured_error;
    g_mutex_unlock(&f->mutex);
    if (fail) return g_strdup("{\"errors\":[{}]}");

    /* 88 is already main; 100 becomes main on continuation. An entire
     * second page repeats IDs, and two real editions share the same title. */
    static const gchar *const ids[][5] = {{"801", "100", "801", "88", "802"}, {"100", "801"}, {"803"}};
    guint page = !after ? 0 : !strcmp(after, "second") ? 1 : 2;
    if (page == 2) g_assert_cmpstr(after, ==, "third");
    gboolean empty = !strcmp(artist, "88"), more = !empty && page < 2;
    cJSON *edges, *root = discography_fixture_connection(artist, more, more ? (page ? "third" : "second") : NULL, &edges);
    for (guint i = 0; !empty && i < G_N_ELEMENTS(ids[page]) && ids[page][i]; ++i)
        discography_fixture_node(edges, ids[page][i], "Shared title", "ALBUM");
    gchar *reply = geezer_json_print(root);
    cJSON_Delete(root);
    return reply;
}

static int transport(void *userdata, const char *url, const char *json,
                     const char *cookie, unsigned char **out, size_t *length,
                     char *error, size_t error_size)
{
    Fixture *fixture = userdata;
    cJSON *body = json ? geezer_json_parse(json) : NULL;
    gchar *reply = NULL, *key = NULL;
    ReleaseQuery releases = {0};
    const gchar *artist_prefix = "https://api.deezer.com/artist/";
    guint playlist = G_MAXUINT, profile_playlist_limit = 0, radio_limit = 0;
    guint account = cookie && strstr(cookie, other_token) ? 1 : 0;
    g_mutex_lock(&fixture->mutex);
    ++fixture->requests;
    if (strstr(url, "method=deezer.getUserData")) ++fixture->authentications[account];
    if (strstr(url, "method=artist.getTopTrack") ||
        (g_str_has_prefix(url, artist_prefix) && !strchr(url + strlen(artist_prefix), '/')))
        ++fixture->artist_detail_calls;
    g_mutex_unlock(&fixture->mutex);
    gint favourite_kind = -1, write_kind = -1;
    gboolean save_favourite = FALSE;
    gchar *write_path = NULL;
    if (strstr(url, "method=playlist.getSongs")) {
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(body, "playlist_id");
        g_assert_true(cJSON_IsString(id));
        playlist = (guint)g_ascii_strtoull(id->valuestring, NULL, 10);
        key = g_strdup_printf("playlist:%u", playlist);
    } else if (strstr(url, "method=playlist.addSongs&")) key = g_strdup("playlist-write:add");
    else if (strstr(url, "method=playlist.deleteSongs&")) key = g_strdup("playlist-write:remove");
    else if (strstr(url, "method=playlist.create&")) key = g_strdup("playlist-write:create");
    else if (strstr(url, "method=playlist.delete&")) key = g_strdup("playlist-write:delete");
    else if (strstr(url, "method=playlist.addFavorite&")) key = g_strdup("playlist-write:follow");
    else if (strstr(url, "method=playlist.deleteFavorite&")) key = g_strdup("playlist-write:unfollow");
    else if (strstr(url, "method=deezer.pagePlaylist&")) {
        key = g_strdup("playlist-header");
        reply = g_strdup(fixture->playlist_header_reply);
    } else if (strstr(url, "method=album.getDiscography")) {
        g_error("Discography must not fall back to the gateway");
    } else if (g_str_equal(url, "https://pipe.deezer.com/api") && json && strstr(json, "GeezerArtistReleases")) {
        g_assert_null(cookie);
        releases = parse_release_query(body);
        static const gchar *names[] = {"studio", "ep", "single", "live", "compilation", "all"};
        key = g_strdup_printf("releases:%s:%s:%u", releases.artist, names[releases.section], releases.offset);
    } else if (g_str_equal(url, "https://pipe.deezer.com/api") && json && strstr(json, "GeezerArtistFeatured")) {
        g_assert_null(cookie);
        reply = featured_reply(fixture, body, &key);
    } else if (g_str_equal(url, "https://pipe.deezer.com/api") && json && strstr(json, "GeezerArtistBio")) {
        g_assert_null(cookie);
        const cJSON *vars = cJSON_GetObjectItemCaseSensitive(body, "variables");
        const gchar *id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(vars, "id"));
        g_assert_nonnull(id);
        key = g_strdup("bio");
        g_mutex_lock(&fixture->mutex);
        guint visit = ++fixture->bio_calls;
        reply = fixture->bio_error ? g_strdup("{\"errors\":[{}]}") : fixture->empty_bio ?
            g_strdup_printf("{\"data\":{\"artist\":{\"id\":\"%s\",\"bio\":null}}}", id) :
            g_strdup_printf("{\"data\":{\"artist\":{\"id\":\"%s\",\"bio\":{\"full\":\"Biography %u\"}}}}", id, visit);
        g_mutex_unlock(&fixture->mutex);
    } else if (g_str_has_prefix(url, artist_prefix) && strstr(url, "/radio")) {
        g_assert_null(cookie);
        g_assert_null(json); /* NULL body selects GET in the service transport. */
        guint artist;
        g_assert_cmpint(sscanf(url + strlen(artist_prefix), "%u/radio?limit=%u", &artist, &radio_limit), ==, 2);
        g_assert_cmpuint(artist, >, 0);
        g_assert_cmpuint(radio_limit, >, 0);
        g_autofree gchar *expected = g_strdup_printf("%s%u/radio?limit=%u", artist_prefix, artist, radio_limit);
        g_assert_cmpstr(url, ==, expected);
        key = g_strdup_printf("mix:artist:%u", artist);
    } else if (g_str_has_prefix(url, artist_prefix) && strstr(url, "/related?")) {
        g_assert_null(cookie);
        guint offset, limit;
        g_assert_cmpint(sscanf(strstr(url, "/related?"), "/related?index=%u&limit=%u", &offset, &limit), ==, 2);
        key = g_strdup_printf("similar:%u", offset);
        reply = similar_reply(fixture, offset, limit);
    } else if (strstr(url, "method=user.getSongsHistory&")) {
        key = g_strdup_printf("history:%u", account);
        /* Capture before a gate so a late response retains its old account
         * and snapshot even if the visible provider history changes. */
        reply = history_page(fixture, account, body);
    } else if (strstr(url, "method=log.listen&")) {
        ListenEvent *event = g_new0(ListenEvent, 1);
        event->account = account;
        event->report = cJSON_GetObjectItemCaseSensitive(body, "params") != NULL;
        event->body = g_strdup(json);
        g_assert_nonnull(cookie);
        g_assert_nonnull(strstr(cookie, account ? other_token : token));
        g_assert_nonnull(strstr(cookie, "sid=synthetic-session"));
        g_assert_nonnull(strstr(url, "api_token=synthetic-api-token"));
        g_assert_null(strstr(json, token));
        g_assert_null(strstr(json, "https://"));
        key = g_strdup(event->report ? "listen-report" : "listen-start");
        g_mutex_lock(&fixture->mutex);
        g_ptr_array_add(fixture->listens, event);
        g_mutex_unlock(&fixture->mutex);
    } else if (strstr(url, "method=user.setSettings&")) {
        key = g_strdup("privacy-write");
        reply = g_strdup("{\"error\":[],\"results\":true}");
    } else if (strstr(url, "method=song.getListData&")) {
        gint count = cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(body, "sng_ids"));
        g_atomic_int_add(&fixture->track_ids, count);
        gint read = 1 + g_atomic_int_add(&fixture->track_reads, 1);
        key = g_strdup_printf("tracks:%d", read);
        if (read == g_atomic_int_get(&fixture->bad_track_read))
            reply = track_page("Unexpected recording"); /* Playable, but not the requested catalogue ID. */
    } else if (strstr(url, "method=deezer.getUserData")) key = g_strdup_printf("auth:%u", account);
    else if (strstr(url, "https://media.deezer.com/v1/get_url")) {
        g_assert_cmpstr(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(body, "license_token")), ==, "synthetic-license");
        const cJSON *media = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(body, "media"), 0);
        const cJSON *formats = cJSON_GetObjectItemCaseSensitive(media, "formats");
        g_assert_cmpint(cJSON_GetArraySize(formats), ==, 1);
        const gchar *format = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(formats, 0), "format"));
        g_assert_nonnull(format);
        g_mutex_lock(&fixture->mutex);
        g_ptr_array_add(fixture->media_formats, g_strdup(format));
        g_mutex_unlock(&fixture->mutex);
        key = g_strdup("media");
    } else if (strstr(url, "method=page.get&")) {
        key = g_strdup_printf("choices:%u", account);
        g_mutex_lock(&fixture->mutex);
        reply = fixture->discovery_page_error ? g_strdup("{\"error\":[\"Unavailable\"]}") :
            g_strdup_printf("{\"results\":{\"sections\":[{\"items\":[{\"type\":\"flow\",\"id\":\"mix-%u\",\"title\":\"Calm\"},"
                "{\"type\":\"smarttracklist\",\"data\":{\"SMARTTRACKLIST_ID\":\"daily-%u\",\"TITLE\":\"Daily mix\"}}]}]}}", account, account);
        g_mutex_unlock(&fixture->mutex);
    } else if (strstr(url, "method=deezer.pageSmartTracklist&")) {
        g_assert_cmpstr(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(body, "SMARTTRACKLIST_ID")), ==, "daily-0");
        key = g_strdup("smart");
        g_atomic_int_inc(&fixture->smart_reads);
        reply = g_strdup("{\"results\":{\"DATA\":{\"SMARTTRACKLIST_ID\":\"daily-0\",\"TITLE\":\"Daily mix\"},"
                         "\"SONGS\":{\"data\":[{\"SNG_ID\":730005,\"SNG_TITLE\":\"First\"},{\"SNG_ID\":730006,\"SNG_TITLE\":\"Second\"}]}}}");
    } else if (strstr(url, "method=song.getSearchTrackMix&")) {
        g_assert_cmpstr(json, ==, "{\"sng_id\":\"800010\",\"start_with_input_track\":true}");
        key = g_strdup("mix:track");
    } else if (strstr(url, "method=radio.getUserRadio&")) {
        const cJSON *config = cJSON_GetObjectItemCaseSensitive(body, "config_id");
        g_mutex_lock(&fixture->mutex);
        if (fixture->expected_flow) g_assert_cmpstr(cJSON_GetStringValue(config), ==, fixture->expected_flow);
        else g_assert_null(config);
        g_mutex_unlock(&fixture->mutex);
        key = g_strdup("mix");
    } else if (strstr(url, "method=radio.getSongs&")) key = g_strdup("mix:station");
    else if (strstr(url, "method=search.music")) {
        const cJSON *query = cJSON_GetObjectItemCaseSensitive(body, "query");
        g_assert_true(cJSON_IsString(query));
        key = g_strdup_printf("search:%s", query->valuestring);
    } else key = g_strdup(url);
    if (playlist == 55) favourite_kind = 0;
    else if (strstr(url, "method=deezer.pageProfile&")) {
        const cJSON *tab = cJSON_GetObjectItemCaseSensitive(body, "tab");
        g_assert_true(cJSON_IsString(tab));
        if (!strcmp(tab->valuestring, "playlists")) {
            g_mutex_lock(&fixture->mutex);
            guint id = fixture->verified_id_override ? fixture->verified_id_override : 42 + account;
            g_mutex_unlock(&fixture->mutex);
            g_autofree gchar *expected_id = g_strdup_printf("%u", id);
            g_assert_cmpstr(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(body, "user_id")), ==, expected_id);
            g_assert_cmpfloat(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(body, "start")), ==, 0);
            double nb = cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(body, "nb"));
            g_assert_true(nb == 1000 || nb == 10000);
            profile_playlist_limit = (guint)nb;
            g_free(key);
            key = g_strdup(nb == 1000 ? "playlist-menu" : "playlist-browse");
        } else if (!strcmp(tab->valuestring, "albums")) favourite_kind = 1;
        else { g_assert_cmpstr(tab->valuestring, ==, "artists"); favourite_kind = 2; }
    }
    static const gchar *write_methods[][2] = {
        {"method=favorite_song.remove", "method=favorite_song.add"},
        {"method=album.deleteFavorite", "method=album.addFavorite"},
        {"method=artist.deleteFavorite", "method=artist.addFavorite"}
    };
    for (guint kind = 0; kind < G_N_ELEMENTS(write_methods); ++kind)
        for (guint saved = 0; saved < 2; ++saved)
            if (strstr(url, write_methods[kind][saved])) {
                static const gchar *id_keys[] = {"SNG_ID", "ALB_ID", "ART_ID"};
                static const gchar *kinds[] = {"track", "album", "artist"};
                const cJSON *id = cJSON_GetObjectItemCaseSensitive(body, id_keys[kind]);
                g_assert_true(cJSON_IsString(id));
                g_assert_cmpint(cJSON_GetArraySize(body), ==, 1);
                write_kind = (gint)kind;
                save_favourite = saved != 0;
                write_path = g_strdup_printf("/%s/%s", kinds[kind], id->valuestring);
                g_free(key);
                key = g_strdup_printf("favourite-write:%s", write_path);
            }
    if (favourite_kind >= 0) {
        static const gchar *tabs[] = {"tracks", "albums", "artists"};
        const cJSON *start = cJSON_GetObjectItemCaseSensitive(body, "start");
        g_free(key);
        key = g_strdup_printf("favourites:%s:%u", tabs[favourite_kind], (guint)start->valueint);
        /* Capture before the gate to model an old response arriving after
         * another desktop client has changed the account remotely. */
        reply = favourite_page(fixture, account, (guint)favourite_kind, body);
    }
    enter_transport(fixture, key, playlist, &releases);
    g_mutex_lock(&fixture->mutex);
    guint replace_nth_row = fixture->replace_nth_row, denied_rows = fixture->denied_rows;
    gboolean remove_earlier_duplicate = fixture->remove_earlier_duplicate;
    gboolean header_error = fixture->header_error;
    gboolean partial_header = fixture->partial_header;
    gboolean album_credits = fixture->album_credits;
    gboolean count_dates = fixture->saved_profile == PROFILE_FULL || fixture->saved_profile == PROFILE_FIND;
    gboolean release_error = fixture->release_error;
    gboolean inconsistent_release_page = fixture->inconsistent_release_page;
    gboolean mixed_releases = fixture->mixed_releases;
    gboolean search_error = fixture->search_error;
    gboolean auth_error = fixture->auth_error;
    guint verified_id = fixture->verified_id_override ? fixture->verified_id_override : 42 + account;
    const gchar *options = fixture->quality_options[account];
    gboolean listen_failed = !strcmp(key, "listen-report") && fixture->listen_report_error;
    guint release_total = fixture->release_total ? fixture->release_total : 1;
    guint collection_total = fixture->collection_total, menu_rows = fixture->menu_rows;
    gboolean menu_error = fixture->menu_error, menu_omits_total = fixture->menu_omits_total;
    gboolean menu_denies_favourite = fixture->menu_denies_favourite, menu_dates = fixture->menu_dates;
    gboolean menu_hidden = fixture->menu_hidden;
    guint fail_playlist_offset = fixture->fail_playlist_offset;
    guint fail_release_offset = fixture->fail_release_offset;
    if (g_str_has_prefix(key, "search:")) {
        ++fixture->search_calls;
        const cJSON *nb = cJSON_GetObjectItemCaseSensitive(body, "nb");
        if (cJSON_IsNumber(nb)) fixture->max_search_limit = MAX(fixture->max_search_limit, (guint)nb->valueint);
    }
    guint batch = fixture->identical_mixes ? 1 : fixture->mix_calls;
    guint radio_track = fixture->radio_track;
    RadioReply radio_reply = fixture->radio_reply;
    g_mutex_unlock(&fixture->mutex);

    if (g_str_has_prefix(key, "playlist-write:")) {
        g_mutex_lock(&fixture->mutex);
        if (fixture->playlist_transport_error)
            g_snprintf(error, error_size, "Removal requires one matching song in a complete playlist of at most 1000 tracks: private-CANARY %s", token);
        else {
            reply = g_strdup(fixture->playlist_write_reply ? fixture->playlist_write_reply : "{\"error\":[],\"results\":true}");
            /* The paginated edit fixture removes the first of its sequential IDs. */
            if (collection_total && !fixture->playlist_write_reply && !strcmp(key, "playlist-write:remove"))
                fixture->remove_earlier_duplicate = TRUE;
        }
        g_mutex_unlock(&fixture->mutex);
    } else if (g_str_has_prefix(key, "listen-")) {
        reply = g_strdup(listen_failed ? "{\"error\":{\"failed\":\"private-CANARY\"}}" :
                                        "{\"error\":[],\"results\":{}}");
    } else if (write_kind >= 0) {
        g_mutex_lock(&fixture->mutex);
        gboolean failed = fixture->favourite_write_error;
        if (!failed || fixture->favourite_write_applied) {
            if (save_favourite) g_hash_table_add(fixture->remote_favourites[account], g_strdup(write_path));
            else g_hash_table_remove(fixture->remote_favourites[account], write_path);
        }
        g_mutex_unlock(&fixture->mutex);
        reply = g_strdup(failed ? "{\"error\":[],\"results\":null}" : "{\"error\":[],\"results\":true}");
    } else if (reply) { /* Snapshot captured before its gate. */ }
    else if (strstr(url, "method=deezer.ping"))
        reply = g_strdup("{\"error\":[],\"results\":{\"SESSION\":\"synthetic-session\"}}");
    else if (strstr(url, "method=deezer.getUserData"))
        reply = auth_error ? g_strdup("{\"error\":[\"private-CANARY\"]}") :
            g_strdup_printf("{\"error\":[],\"results\":{\"checkForm\":\"synthetic-api-token\","
            "\"USER\":{\"USER_ID\":\"%u\",\"BLOG_NAME\":\"Fixture Listener\","
            "\"USER_PICTURE\":\"%s\",\"LOVEDTRACKS_ID\":\"55\","
            "\"MULTI_ACCOUNT\":{\"IS_KID\":false},\"SETTING\":{\"global\":{\"social\":%u}},"
            "\"OPTIONS\":{%s\"license_token\":\"synthetic-license\"}}}}",
            verified_id, account ? "abcdef0123456789abcdef0123456789" : "0123456789abcdef0123456789abcdef",
            account, options ? options : "");
    else if (playlist != G_MAXUINT) {
        const cJSON *start = cJSON_GetObjectItemCaseSensitive(body, "start");
        guint offset = cJSON_IsNumber(start) ? (guint)start->valueint : 0;
        if (fail_playlist_offset && offset >= fail_playlist_offset)
            reply = g_strdup("{\"error\":[\"private-CANARY\"]}");
        else if (playlist == 63)
            reply = g_strdup("{\"results\":{\"data\":[],\"total\":0}}");
        else if (playlist == 12 && fixture->song_pages[0]) {
            g_assert_true(offset == 0 || offset == 2 || offset == 3 || offset == 50);
            reply = g_strdup(fixture->song_pages[offset == 50 ? 1 : offset ? offset - 1 : 0]);
            g_assert_nonnull(reply);
        }
        else if (playlist == 12 || playlist == 13)
            reply = collection_page(playlist, body, replace_nth_row, remove_earlier_duplicate, collection_total, denied_rows);
        else {
            gchar *title = g_strdup_printf("Playlist %u", playlist);
            reply = track_page(title);
            g_free(title);
        }
    } else if (profile_playlist_limit) {
        GString *rows = g_string_new("{\"results\":{\"TAB\":{\"playlists\":{\"data\":[");
        /* Oversupply the wide read by one: the cap applies before hiding either row. */
        if (menu_hidden && profile_playlist_limit == GEEZER_BROWSE_LIMIT) ++profile_playlist_limit;
        for (guint i = 0; i < MIN(menu_rows, profile_playlist_limit); ++i) {
            if (menu_hidden && (i == 0 || i == 50)) {
                g_string_append(rows, i ? ",{\"PLAYLIST_ID\":1050,\"TYPE\":4}" : "{\"PLAYLIST_ID\":55,\"TYPE\":0}");
                continue;
            }
            g_string_append_printf(rows, "%s{\"PLAYLIST_ID\":%u,\"TYPE\":0,\"PARENT_USER_ID\":%u,%s",
                i ? "," : "", i < 2 ? 12 + i : 1000 + i, 42 + i % 2, i == 1 && menu_denies_favourite ? "\"IS_FAVORITE\":false," : "");
            if (menu_dates) {
                /* Addition order is the reverse of provider order; row 2 alone has an update. */
                g_string_append_printf(rows, "\"%s\":\"2025-01-01 %02u:%02u:%02u\",",
                    i % 2 ? "DATE_FAVORITE" : "DATE_CREATE", i / 3600, i / 60 % 60, i % 60);
                if (i == 2) g_string_append(rows, "\"DATE_MOD\":\"2025-02-01 00:00:00\",");
            }
            g_string_append_printf(rows, "\"TITLE\":\"%s\"}",
                i == 0 ? "Evening selection" : i == 1 ? "Long mix" : "Fixture list");
        }
        if (menu_omits_total) g_string_append(rows, "]}}}}");
        else g_string_append_printf(rows, "],\"total\":%u}}}}", menu_rows);
        reply = g_string_free(rows, menu_error);
        if (menu_error) reply = g_strdup("{\"error\":[\"private-CANARY\"]}");
    } else if (strstr(url, "method=song.getListByAlbum")) {
        g_atomic_int_inc(&fixture->album_reads);
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(body, "ALB_ID");
        guint album = cJSON_IsString(id) ? (guint)g_ascii_strtoull(id->valuestring, NULL, 10) : (guint)id->valueint;
        reply = album == 15 ? availability_album(FALSE) : collection_page(album, body, FALSE, FALSE, collection_total, denied_rows);
        if (album_credits) {
            cJSON *document = geezer_json_parse(reply);
            cJSON *data = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(document, "results"), "data");
            cJSON *track;
            guint provider_index = 0;
            cJSON_ArrayForEach(track, data) {
                /* Three discs restart their provider numbers independently of
                 * the album's absolute position and its local page offset. */
                if (track->next) cJSON_AddTrueToObject(track, "readable");
                cJSON_AddNumberToObject(track, "TRACK_NUMBER", provider_index % 50 + 1);
                cJSON_AddNumberToObject(track, "DISK_NUMBER", provider_index / 50 + 1);
                ++provider_index;
                cJSON *artists = geezer_json_parse("[{\"ART_ID\":77,\"ART_NAME\":\"Fixture artist\","
                    "\"ROLE_ID\":0,\"ARTISTS_SONGS_ORDER\":1}]");
                if (!track->next) cJSON_AddItemToArray(artists, geezer_json_parse(
                    "{\"ART_ID\":88,\"ART_NAME\":\"Last-track guest\",\"ROLE_ID\":5,\"ARTISTS_SONGS_ORDER\":2}"));
                cJSON_AddItemToObject(track, "ARTISTS", artists);
            }
            g_free(reply); reply = geezer_json_print(document);
            cJSON_Delete(document);
        }
    } else if (strstr(url, "method=artist.getTopTrack")) {
        g_atomic_int_inc(&fixture->top_reads);
        reply = collection_page(13, body, FALSE, FALSE, collection_total, denied_rows);
    } else if (releases.artist) {
        gboolean failed_page = fail_release_offset && releases.offset >= fail_release_offset;
        reply = release_error || failed_page ? g_strdup("{\"errors\":[{\"message\":\"private-CANARY\"}]}") :
            discography_page(&releases, release_total, mixed_releases, inconsistent_release_page);
    } else if (radio_limit) {
        if (radio_reply == RADIO_FAILURE) g_snprintf(error, error_size, "private-radio-CANARY");
        else reply = artist_radio_page(batch, denied_rows, radio_track, radio_reply == RADIO_EMPTY ? 0 : radio_limit);
    } else if (g_str_has_prefix(url, artist_prefix)) {
        guint artist = (guint)g_ascii_strtoull(strrchr(url, '/') + 1, NULL, 10);
        reply = header_error ? g_strdup("{\"error\":{\"message\":\"private-CANARY\"}}") :
            g_strdup_printf("{\"id\":%u,\"name\":\"Fixture artist %u\",\"nb_fan\":42}", artist, artist);
    } else if (!strcmp(url, "https://api.deezer.com/album/15")) {
        g_assert_null(cookie);
        reply = availability_album(TRUE);
    } else if (strstr(url, "https://api.deezer.com/album/")) {
        g_atomic_int_inc(&fixture->album_headers);
        guint album = (guint)g_ascii_strtoull(strrchr(url, '/') + 1, NULL, 10);
        reply = header_error ? g_strdup("{\"error\":{\"message\":\"private-CANARY\"}}") :
            g_strdup_printf("{\"id\":%u,\"title\":\"Fixture album\",\"artist\":{\"id\":77,\"name\":\"Fixture artist\"},\"nb_tracks\":%u}", album, album == 13 ? 125 : 6);
        if ((album_credits || album == 61) && !header_error) {
            cJSON *document = geezer_json_parse(reply);
            cJSON_AddItemToObject(document, "contributors", geezer_json_parse(
                "[{\"id\":77,\"name\":\"Fixture artist\",\"role\":\"Main\"}]"));
            if (album_credits) cJSON_AddItemToObject(document, "tracks", geezer_json_parse(
                "{\"data\":[{\"id\":600124,\"readable\":false}]}"));
            cJSON_AddStringToObject(document, "record_type", "album");
            g_free(reply); reply = geezer_json_print(document);
            cJSON_Delete(document);
        }
    } else if (!strcmp(url, "https://auth.deezer.com/login/anonymous?jo=p&rto=c")) {
        g_assert_null(json);
        g_assert_null(cookie);
        reply = g_strdup("{\"jwt\":\"header.fixture.signature\"}");
    } else if (!strcmp(url, "https://pipe.deezer.com/api") && strstr(json, "albumsByIds")) {
        g_assert_null(cookie);
        reply = count_dates ? saved_album_dates(fixture, body) : g_strdup("{\"data\":{\"albumsByIds\":[]}}");
    } else if (strstr(url, "method=album.getData&")) {
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(body, "alb_id");
        g_assert_true(cJSON_IsNumber(id));
        g_assert_cmpfloat(id->valuedouble, >, 0.);
        g_assert_cmpfloat(id->valuedouble, <=, G_MAXUINT);
        g_assert_cmpfloat(id->valuedouble, ==, (gdouble)(guint)id->valuedouble);
        g_assert_cmpint(cJSON_GetArraySize(body), ==, 1);
        g_assert_nonnull(cookie);
        g_assert_nonnull(strstr(cookie, account ? other_token : token));
        /* These controller fixtures have no original date to enrich. Keep
         * the public header and return only the requested album's identity. */
        reply = g_strdup_printf("{\"error\":[],\"results\":{\"ALB_ID\":%u}}", (guint)id->valuedouble);
    } else if (strstr(url, "method=deezer.pagePlaylist")) {
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(body, "playlist_id");
        guint number = (guint)g_ascii_strtoull(id->valuestring, NULL, 10);
        gchar *name = number == 12 ? g_strdup("Evening selection") : number == 13 ? g_strdup("Long mix") : g_strdup_printf("Playlist %u", number);
        const gchar *owner = number == 12 ? "\"TYPE\":0,\"PARENT_USER_ID\":42," :
                             number == 13 ? "\"TYPE\":0,\"PARENT_USER_ID\":43," : "";
        guint count = number == 13 ? 125 : number == 12 ? 6 : 1;
        if (number == 12 && collection_total) count = collection_total - remove_earlier_duplicate;
        reply = header_error ? g_strdup("{\"error\":[\"private-CANARY\"]}") :
            g_strdup_printf("{\"results\":{\"DATA\":{\"PLAYLIST_ID\":%u,%s\"TITLE\":\"%s\",\"CREATOR_NAME\":\"Fixture curator\",\"NB_SONG\":%u}}}", number, owner, name, count);
        if (!header_error && (partial_header || number == 12)) {
            cJSON *document = geezer_json_parse(reply);
            cJSON *results = cJSON_GetObjectItemCaseSensitive(document, "results");
            if (partial_header) cJSON_DeleteItemFromObjectCaseSensitive(cJSON_GetObjectItemCaseSensitive(results, "DATA"), "TITLE");
            if (number == 12) {
                g_autofree gchar *page = collection_page(number, body, replace_nth_row, remove_earlier_duplicate, collection_total, denied_rows);
                cJSON *tracks = geezer_json_parse(page);
                cJSON_AddItemToObject(results, "SONGS", cJSON_DetachItemFromObjectCaseSensitive(tracks, "results"));
                cJSON_Delete(tracks);
            }
            g_free(reply); reply = geezer_json_print(document); cJSON_Delete(document);
        }
        g_free(name);
    } else if (!strcmp(key, "mix:track")) {
        reply = radio_reply == RADIO_FAILURE ? g_strdup("{\"error\":[\"private-CANARY\"]}") : mix_page(1, denied_rows);
    } else if (!strcmp(key, "mix") || !strcmp(key, "mix:station")) {
        reply = radio_reply == RADIO_EMPTY ? g_strdup("{\"results\":{\"data\":[]}}") : mix_page(batch, denied_rows);
    } else if (strstr(url, "method=search.music")) {
        reply = search_error ? g_strdup("{\"error\":[\"private-CANARY\"]}") :
            search_page(body, key + strlen("search:"));
    } else if (strstr(url, "method=song.getListData")) {
        g_assert_nonnull(cookie);
        g_assert_nonnull(strstr(cookie, account ? other_token : token));
        g_assert_nonnull(strstr(cookie, "sid=synthetic-session"));
        reply = resolved_page(body);
    } else if (strstr(url, "https://media.deezer.com/v1/get_url")) {
        g_mutex_lock(&fixture->mutex);
        gboolean fail_media = fixture->media_error;
        g_mutex_unlock(&fixture->mutex);
        if (fail_media) reply = g_strdup("{\"data\":[]}");
        else {
            prepare_audio_connection(fixture);
            reply = g_strdup("{\"data\":[{\"media\":[{\"sources\":[{\"url\":\"https://media.example.test/fixture\"}]}]}]}");
        }
    } else if (strstr(url, "/en/channels/explore"))
        reply = g_strdup("<html><script src=\"https://cdn.deezer.com/app-web.fixture.js\"></script></html>");
    else if (strstr(url, "app-web.fixture.js"))
        reply = g_strdup("const value=[0x65,0x63,0x61,0x38,0x36,0x34,0x32,0x30,"
                         "0x66,0x64,0x62,0x39,0x37,0x35,0x33,0x31];");
    else g_error("Unexpected fixture endpoint");
    cJSON_Delete(body);
    g_free(key);
    g_free(write_path);
    *out = (unsigned char *)reply;
    *length = reply ? strlen(reply) : 0;
    g_mutex_lock(&fixture->mutex);
    --fixture->in_transport;
    g_cond_broadcast(&fixture->condition);
    g_mutex_unlock(&fixture->mutex);
    return reply ? 0 : -1;
}

static guint gate_add(Fixture *fixture, const gchar *key)
{
    g_mutex_lock(&fixture->mutex);
    g_assert_cmpuint(fixture->gate_count, <, G_N_ELEMENTS(fixture->gates));
    guint index = fixture->gate_count++;
    fixture->gates[index].key = g_strdup(key);
    g_mutex_unlock(&fixture->mutex);
    return index;
}

static gboolean gate_entered(Fixture *fixture, guint index)
{
    g_mutex_lock(&fixture->mutex);
    gboolean entered = fixture->gates[index].entered;
    g_mutex_unlock(&fixture->mutex);
    return entered;
}

static void gate_release(Fixture *fixture, guint index)
{
    g_mutex_lock(&fixture->mutex);
    fixture->gates[index].released = TRUE;
    g_cond_broadcast(&fixture->condition);
    g_mutex_unlock(&fixture->mutex);
}

static guint playlist_calls(Fixture *fixture, guint index)
{
    g_mutex_lock(&fixture->mutex);
    guint count = fixture->playlist_calls[index];
    g_mutex_unlock(&fixture->mutex);
    return count;
}

static guint media_calls(Fixture *fixture)
{
    g_mutex_lock(&fixture->mutex);
    guint count = fixture->media_formats->len;
    g_mutex_unlock(&fixture->mutex);
    return count;
}

static void assert_media_format(Fixture *fixture, guint index, const gchar *expected)
{
    g_mutex_lock(&fixture->mutex);
    g_assert_cmpuint(index, <, fixture->media_formats->len);
    g_assert_cmpstr(g_ptr_array_index(fixture->media_formats, index), ==, expected);
    g_mutex_unlock(&fixture->mutex);
}

static guint history_calls(Fixture *fixture, guint account)
{
    g_mutex_lock(&fixture->mutex);
    guint count = fixture->history_calls[account];
    g_mutex_unlock(&fixture->mutex);
    return count;
}

static guint mix_calls(Fixture *fixture)
{
    g_mutex_lock(&fixture->mutex);
    guint count = fixture->mix_calls;
    g_mutex_unlock(&fixture->mutex);
    return count;
}

static guint read_admitted(GeezerController *controller, GeezerTestReadLane lane)
{
    guint admitted;
    geezer_controller_test_read_counts(controller, lane, &admitted, NULL, NULL);
    return admitted;
}

static guint release_calls(Fixture *fixture)
{
    g_mutex_lock(&fixture->mutex);
    guint count = fixture->release_calls;
    g_mutex_unlock(&fixture->mutex);
    return count;
}

static guint release_order_calls(Fixture *fixture, GeezerReleaseOrder order)
{
    g_mutex_lock(&fixture->mutex);
    guint count = fixture->release_order_calls[order];
    g_mutex_unlock(&fixture->mutex);
    return count;
}

static guint release_offset(Fixture *fixture)
{
    g_mutex_lock(&fixture->mutex);
    guint offset = fixture->last_release_offset;
    g_mutex_unlock(&fixture->mutex);
    return offset;
}

static guint search_calls(Fixture *fixture)
{
    g_mutex_lock(&fixture->mutex);
    guint count = fixture->search_calls;
    g_mutex_unlock(&fixture->mutex);
    return count;
}

static void browse(Fixture *fixture, const gchar *path, gboolean more)
{
    geezer_controller_browse(fixture->controller, path, more);
    WAIT_UNTIL(!geezer_controller_browsing(fixture->controller));
    g_assert_cmpuint(fixture->errors, ==, 0);
}

static void put16(guint8 *p, guint16 value)
{ p[0] = value & 255; p[1] = value >> 8; }
static void put32(guint8 *p, guint32 value)
{ for (guint i = 0; i < 4; ++i) p[i] = (value >> (8 * i)) & 255; }

static void fixture_init_config(Fixture *fixture, const gchar *arl, gboolean authenticate, gboolean normalise)
{
    memset(fixture, 0, sizeof *fixture);
    fixture->owner = g_thread_self();
    fixture->similar_limit = 25;
    fixture->menu_rows = 2;
    g_mutex_init(&fixture->mutex);
    g_cond_init(&fixture->condition);
    fixture->listens = g_ptr_array_new_with_free_func(listen_event_free);
    fixture->media_formats = g_ptr_array_new_with_free_func(g_free);
    for (guint i = 0; i < G_N_ELEMENTS(fixture->remote_favourites); ++i)
        fixture->remote_favourites[i] = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    GError *error = NULL;
    fixture->audio_connections = g_ptr_array_new_with_free_func(audio_connection_free);
    fixture_audio_duration(fixture, 8);
    GeezerConfig config = {.arl=g_strdup(arl), .quality=g_strdup("MP3_128"), .normalise_volume=normalise};
    fixture->controller = geezer_controller_new(&config, TRUE, &error);
    geezer_config_clear(&config);
    g_assert_no_error(error); g_assert_nonnull(fixture->controller);
    geezer_controller_test_set_transport(fixture->controller, transport, fixture);
    g_signal_connect(fixture->controller, "changed", G_CALLBACK(on_changed), fixture);
    g_signal_connect(fixture->controller, "listing-changed", G_CALLBACK(on_listing_changed), fixture);
    g_signal_connect(fixture->controller, "account-changed", G_CALLBACK(on_account_changed), fixture);
    g_signal_connect(fixture->controller, "releases-changed", G_CALLBACK(on_releases_changed), fixture);
    g_signal_connect(fixture->controller, "suggestions-changed", G_CALLBACK(on_suggestions_changed), fixture);
    g_signal_connect(fixture->controller, "favourites-changed", G_CALLBACK(on_favourites_changed), fixture);
    g_signal_connect(fixture->controller, "favourites-refreshed", G_CALLBACK(on_favourites_refreshed), fixture);
    g_signal_connect(fixture->controller, "queue-edited", G_CALLBACK(on_queue_edited), fixture);
    g_signal_connect(fixture->controller, "error", G_CALLBACK(on_error), fixture);
    g_signal_connect(fixture->controller, "listening-warning", G_CALLBACK(on_listening_warning), fixture);
    if (authenticate) {
        geezer_controller_authenticate(fixture->controller);
        WAIT_UNTIL(geezer_controller_authenticated(fixture->controller) &&
                   !geezer_controller_browsing(fixture->controller) &&
                   !geezer_controller_refreshing_favourites(fixture->controller));
    }
}

static void fixture_init_account(Fixture *fixture, const gchar *arl, gboolean authenticate)
{
    fixture_init_config(fixture, arl, authenticate, FALSE);
}

static void fixture_init(Fixture *fixture, gboolean authenticate)
{
    fixture_init_account(fixture, token, authenticate);
}

static void finalized(gpointer data, GObject *object)
{ (void)object; *(gboolean *)data = TRUE; }

static void fixture_clear(Fixture *fixture)
{
    gboolean destroyed = FALSE;
    geezer_controller_shutdown(fixture->controller);
    for (guint i = 0; i < fixture->gate_count; ++i) gate_release(fixture, i);
    /* Reporting tasks own the independent reporter, not the controller.
     * Wait for that lane too before freeing its fixture transport userdata. */
    WAIT_UNTIL(!geezer_controller_listening_pending(fixture->controller));
    g_object_weak_ref(G_OBJECT(fixture->controller), finalized, &destroyed);
    g_object_unref(fixture->controller);
    /* GTask source references keep fixture users alive until their completion.
     * Wait for controller destruction before releasing any callback data. */
    WAIT_UNTIL(destroyed);
    g_assert_cmpuint(fixture->in_transport, ==, 0);
    g_ptr_array_unref(fixture->audio_connections);
    for (guint i = 0; i < fixture->gate_count; ++i) g_free(fixture->gates[i].key);
    g_free(fixture->audio_data); g_free(fixture->last_error); g_free(fixture->last_edit);
    g_ptr_array_unref(fixture->listens);
    g_ptr_array_unref(fixture->media_formats);
    for (guint i = 0; i < G_N_ELEMENTS(fixture->remote_favourites); ++i)
        g_hash_table_unref(fixture->remote_favourites[i]);

    g_cond_clear(&fixture->condition); g_mutex_clear(&fixture->mutex);
}

static void ready(Fixture *fixture, GeezerPlayerState state)
{
    GeezerPlayer *player = geezer_controller_player(fixture->controller);
    WAIT_UNTIL(fixture->errors || (!geezer_controller_loading(fixture->controller) &&
               geezer_player_get_duration(player) > 0 && geezer_player_get_state(player) == state));
    if (fixture->errors) g_error("Unexpected controller error: %s", fixture->last_error);
    g_assert_cmpint(geezer_controller_state(fixture->controller), ==, state);
}

static void track_paused(Fixture *fixture)
{
    g_assert_true(geezer_controller_open_uri(fixture->controller, "/track/123456"));
    geezer_controller_pause(fixture->controller);
    ready(fixture, GEEZER_PLAYER_PAUSED);
}

static void test_single_track_boundaries(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    track_paused(&fixture);
    GeezerQueueItem *current = geezer_controller_current(controller);
    g_assert_cmpstr(current->source_track_id, ==, "123456");
    guint64 serial = current->serial, revision = geezer_controller_queue_revision(controller);
    g_assert_false(geezer_controller_can_previous(controller));
    g_assert_false(geezer_controller_can_next(controller));
    geezer_controller_previous(controller);
    geezer_controller_next(controller);
    pump(40);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PAUSED);
    geezer_controller_stop(controller);
    geezer_controller_previous(controller);
    geezer_controller_next(controller);
    pump(40);
    g_assert_false(geezer_controller_active(controller));
    g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
    geezer_controller_remove_serial(controller, serial);
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 0);
    g_assert_null(geezer_controller_current(controller));
    g_assert_null(geezer_controller_source_path(controller));
    g_assert_null(geezer_controller_source_title(controller));
    revision = geezer_controller_queue_revision(controller);
    geezer_controller_play_serial(controller, serial);
    geezer_controller_remove_serial(controller, serial);
    g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_append_order_and_transport(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    track_paused(&fixture);
    guint requests = audio_requests(&fixture);
    guint hold = gate_add(&fixture, "playlist:1");
    geezer_controller_play_path(controller, "/playlist/1", TRUE);
    WAIT_UNTIL(gate_entered(&fixture, hold));
    geezer_controller_play_path(controller, "/playlist/2", TRUE);
    pump(30);
    g_assert_cmpuint(playlist_calls(&fixture, 2), ==, 0);
    g_assert_true(geezer_controller_loading(controller));
    gate_release(&fixture, hold);
    WAIT_UNTIL(!geezer_controller_loading(controller));
    GPtrArray *queue = geezer_controller_queue(controller);
    g_assert_cmpuint(queue->len, ==, 3);
    GeezerQueueItem *first = g_ptr_array_index(queue, 1), *second = g_ptr_array_index(queue, 2);
    g_assert_cmpstr(first->track->title, ==, "Playlist 1");
    g_assert_cmpstr(second->track->title, ==, "Playlist 2");
    g_assert_cmpuint(first->serial, <, second->serial);
    geezer_controller_stop(controller);
    geezer_controller_next(controller);
    g_assert_cmpuint(geezer_controller_current_index(controller), ==, 1);
    geezer_controller_next(controller);
    g_assert_cmpuint(geezer_controller_current_index(controller), ==, 2);
    geezer_controller_previous(controller);
    g_assert_cmpuint(geezer_controller_current_index(controller), ==, 1);
    pump(40);
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_STOPPED);
    g_assert_false(geezer_controller_active(controller));
    g_assert_cmpuint(audio_requests(&fixture), ==, requests);
    geezer_controller_play(controller);
    geezer_controller_pause(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    geezer_controller_next(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    g_assert_cmpuint(geezer_controller_current_index(controller), ==, 2);
    geezer_controller_remove_serial(controller, geezer_controller_current(controller)->serial);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    g_assert_cmpuint(queue->len, ==, 2);
    g_assert_cmpuint(geezer_controller_current_index(controller), ==, 1);
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_collection_cancellation(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    track_paused(&fixture);
    guint old = gate_add(&fixture, "playlist:3"), newer = gate_add(&fixture, "playlist:4");
    geezer_controller_play_path(controller, "/playlist/3", FALSE);
    geezer_controller_pause(controller);
    WAIT_UNTIL(gate_entered(&fixture, old));
    g_assert_true(geezer_controller_loading(controller));
    geezer_controller_play_path(controller, "/playlist/4", FALSE);
    geezer_controller_pause(controller);
    WAIT_UNTIL(gate_entered(&fixture, newer));
    gate_release(&fixture, old);
    pump(60);
    g_assert_true(geezer_controller_loading(controller));
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PAUSED);
    gate_release(&fixture, newer);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    guint64 serial = geezer_controller_current(controller)->serial;
    guint stopped = gate_add(&fixture, "playlist:5");
    geezer_controller_play_path(controller, "/playlist/5", FALSE);
    WAIT_UNTIL(gate_entered(&fixture, stopped));
    geezer_controller_stop(controller);
    gate_release(&fixture, stopped);
    pump(80);
    g_assert_false(geezer_controller_loading(controller));
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_STOPPED);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    guint selected = gate_add(&fixture, "playlist:6");
    geezer_controller_play_path(controller, "/playlist/6", FALSE);
    geezer_controller_pause(controller);
    WAIT_UNTIL(gate_entered(&fixture, selected));
    geezer_controller_play_index(controller, 0);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    gate_release(&fixture, selected);
    pump(80);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_append_replacement_and_end(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    track_paused(&fixture);
    guint old = gate_add(&fixture, "playlist:8");
    geezer_controller_play_path(controller, "/playlist/8", TRUE);
    WAIT_UNTIL(gate_entered(&fixture, old));
    geezer_controller_play_path(controller, "/playlist/9", TRUE);
    geezer_controller_play_path(controller, "/playlist/10", FALSE);
    geezer_controller_pause(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    guint64 serial = geezer_controller_current(controller)->serial;
    gate_release(&fixture, old);
    pump(60);
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 1);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_cmpuint(playlist_calls(&fixture, 9), ==, 0);

    /* End-of-stream may arrive while an accepted append is still resolving.
     * Pause while waiting must apply to the eventual next track. */
    g_assert_true(geezer_controller_open_uri(controller, "https://deezer.com/track/123456/"));
    ready(&fixture, GEEZER_PLAYER_PLAYING);
    guint tail = gate_add(&fixture, "playlist:11");
    geezer_controller_play_path(controller, "/playlist/11", TRUE);
    WAIT_UNTIL(gate_entered(&fixture, tail));
    geezer_controller_seek(controller, 7950000);
    WAIT_UNTIL(geezer_player_get_state(geezer_controller_player(controller)) == GEEZER_PLAYER_STOPPED);
    g_assert_true(geezer_controller_active(controller));
    g_assert_true(geezer_controller_loading(controller));
    geezer_controller_pause(controller);
    gate_release(&fixture, tail);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    g_assert_cmpuint(geezer_controller_current_index(controller), ==, 1);
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 2);
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_resolve_cancellation(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    guint paused = gate_add(&fixture, "media");
    geezer_controller_play_path(controller, "/track/123456", FALSE);
    WAIT_UNTIL(gate_entered(&fixture, paused));
    geezer_controller_pause(controller);
    g_assert_true(geezer_controller_loading(controller));
    gate_release(&fixture, paused);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    guint stopped = gate_add(&fixture, "media");
    geezer_controller_play_index(controller, 0);
    WAIT_UNTIL(gate_entered(&fixture, stopped));
    geezer_controller_stop(controller);
    guint requests = audio_requests(&fixture);
    gate_release(&fixture, stopped);
    pump(80);
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_STOPPED);
    g_assert_false(geezer_controller_loading(controller));
    g_assert_cmpuint(audio_requests(&fixture), ==, requests);
    guint replaced = gate_add(&fixture, "media");
    geezer_controller_play(controller);
    WAIT_UNTIL(gate_entered(&fixture, replaced));
    g_assert_true(geezer_controller_open_uri(controller, "/playlist/1"));
    WAIT_UNTIL(!g_strcmp0(geezer_controller_source_path(controller), "/playlist/1"));
    guint64 serial = geezer_controller_current(controller)->serial;
    /* The replacement resolve shares the playback lane with the cancelled job. */
    gate_release(&fixture, replaced);
    ready(&fixture, GEEZER_PLAYER_PLAYING);
    g_assert_cmpstr(geezer_controller_source_path(controller), ==, "/playlist/1");
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PLAYING);
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_browse_account_isolation(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    guint old = gate_add(&fixture, "search:old");
    geezer_controller_browse(controller, "/search/track?q=old", FALSE);
    WAIT_UNTIL(gate_entered(&fixture, old));
    geezer_controller_browse(controller, "/search/track?q=new", FALSE);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    gate_release(&fixture, old);
    pump(60);
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/search/track?q=new");
    g_assert_cmpstr(geezer_controller_listing(controller)->entries[0].title, ==, "Search new");
    /* The getter is borrowed; setting the same account must first copy it. */
    geezer_controller_set_account(controller, geezer_controller_config(controller));
    WAIT_UNTIL(geezer_controller_authenticated(controller) && !geezer_controller_browsing(controller));
    guint collect = gate_add(&fixture, "playlist:7");
    geezer_controller_play_path(controller, "/playlist/7", FALSE);
    WAIT_UNTIL(gate_entered(&fixture, collect));
    GeezerConfig empty = {0};
    geezer_config_init(&empty);
    geezer_controller_set_account(controller, &empty);
    geezer_config_clear(&empty);
    gate_release(&fixture, collect);
    pump(80);
    g_assert_false(geezer_controller_authenticated(controller));
    g_assert_false(geezer_controller_loading(controller));
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 0);
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_STOPPED);
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_context_resume_and_serials(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    /* Keep exact foreground request-count assertions outside the new
     * thirty-second successor-preparation window. */
    fixture_audio_duration(&fixture, 60);
    GeezerController *controller = fixture.controller;
    GeezerPlayer *player = geezer_controller_player(controller);
    browse(&fixture, "/playlist/12", FALSE);
    geezer_controller_play_listing(controller, 2);
    geezer_controller_pause(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    GPtrArray *queue = geezer_controller_queue(controller);
    GeezerQueueItem *current = geezer_controller_current(controller);
    g_assert_cmpuint(queue->len, ==, 6);
    g_assert_cmpuint(geezer_controller_current_index(controller), ==, 2);
    g_assert_cmpstr(current->source_track_id, ==, "400001");
    g_assert_cmpstr(current->track->id, ==, "123456"); /* Playback fallback. */
    g_assert_null(current->track->media_uri); /* Player owns its copied stream URL. */
    g_assert_cmpstr(current->track->media_format, ==, "MP3_128");
    g_assert_cmpstr(current->track->title, ==, "Resolved fixture");
    g_assert_cmpstr(current->track->art_uri, ==, FIXTURE_COVER_URI);
    g_assert_cmpuint(current->source_position, ==, 2);
    g_assert_cmpuint(current->source_occurrence, ==, 1);
    guint64 serial = current->serial;
    guint64 first_serial = ((GeezerQueueItem *)g_ptr_array_index(queue, 0))->serial;
    guint64 next_serial = ((GeezerQueueItem *)g_ptr_array_index(queue, 3))->serial;
    geezer_controller_seek(controller, 2200000);
    WAIT_UNTIL(geezer_player_get_position(player) >= 2100000);
    guint calls = media_calls(&fixture), collections = playlist_calls(&fixture, 12);
    guint64 revision = geezer_controller_queue_revision(controller);
    geezer_controller_play_listing(controller, 2);
    ready(&fixture, GEEZER_PLAYER_PLAYING);
    g_assert_cmpint(geezer_player_get_position(player), >=, 2100000);
    g_assert_cmpuint(media_calls(&fixture), ==, calls);
    g_assert_cmpuint(playlist_calls(&fixture, 12), ==, collections);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);

    geezer_controller_pause(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    browse(&fixture, "/search/track?q=elsewhere", FALSE);
    g_assert_cmpstr(geezer_controller_source_path(controller), ==, "/playlist/12");
    browse(&fixture, "/playlist/12", FALSE);
    geezer_controller_play_listing(controller, 2);
    ready(&fixture, GEEZER_PLAYER_PLAYING);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_cmpuint(media_calls(&fixture), ==, calls);
    g_assert_cmpint(geezer_player_get_position(player), >=, 2100000);

    geezer_controller_pause(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    geezer_controller_play_serial(controller, serial);
    ready(&fixture, GEEZER_PLAYER_PLAYING);
    g_assert_cmpuint(media_calls(&fixture), ==, calls);
    g_assert_cmpint(geezer_player_get_position(player), >=, 2100000);
    /* Same Deezer ID, different queue occurrence: it must select that entry. */
    geezer_controller_play_serial(controller, first_serial);
    ready(&fixture, GEEZER_PLAYER_PLAYING);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, first_serial);
    g_assert_cmpuint(media_calls(&fixture), ==, calls + 1);
    geezer_controller_play_serial(controller, serial);
    geezer_controller_pause(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    /* Only the source ID, not the fallback recording, supplies this cover. */
    g_assert_cmpstr(geezer_controller_current(controller)->track->art_uri, ==, FIXTURE_COVER_URI);
    calls = media_calls(&fixture);
    geezer_controller_remove_serial(controller, first_serial);
    g_assert_cmpuint(geezer_controller_current_index(controller), ==, 1);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_cmpuint(media_calls(&fixture), ==, calls);
    revision = geezer_controller_queue_revision(controller);
    geezer_controller_play_serial(controller, first_serial);
    geezer_controller_remove_serial(controller, first_serial);
    geezer_controller_play_serial(controller, G_MAXUINT64);
    geezer_controller_remove_serial(controller, G_MAXUINT64);
    pump(30);
    g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PAUSED);
    geezer_controller_remove_serial(controller, serial);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    g_assert_cmpuint(queue->len, ==, 4);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, next_serial);
    g_assert_cmpstr(geezer_controller_current(controller)->source_track_id, ==, "400003");
    fixture_clear(&fixture);
}

static void test_song_page_continuation(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    const GeezerListing *page = geezer_controller_listing(c);
    f.song_pages[0] = "{\"results\":{\"total\":4,\"data\":[{\"SNG_ID\":1},{\"SNG_ID\":2}]}}";
    f.song_pages[1] = "{\"results\":{\"data\":[{\"SNG_ID\":2}]}}";
    f.song_pages[2] = "{\"results\":{\"data\":[{\"SNG_ID\":3}]}}";
    browse(&f, "/playlist/12", FALSE);
    browse(&f, "/playlist/12", TRUE);
    g_assert_true(page->has_more); /* A short unmarked page does not undo the first total. */
    geezer_controller_set_page_find(c, TRUE);
    WAIT_UNTIL(!geezer_controller_finding_page(c));
    g_assert_cmpuint(page->length, ==, 4);
    g_assert_false(page->has_more);
    g_assert_cmpstr(page->entries[1].path, ==, page->entries[2].path);
    g_assert_cmpstr(page->entries[3].path, ==, "/track/3");
    g_assert_cmpuint(playlist_calls(&f, 12), ==, 3);

    f.song_pages[1] = "{\"results\":{\"total\":3,\"data\":[{\"SNG_ID\":3}]}}";
    browse(&f, "/playlist/12", FALSE);
    geezer_controller_set_page_find(c, TRUE);
    WAIT_UNTIL(!geezer_controller_finding_page(c));
    g_assert_cmpuint(page->length, ==, 2);
    g_assert_false(page->has_more);
    g_assert_nonnull(strstr(page->notice, "inconsistent"));
    f.song_pages[0] = "{\"results\":{\"has_more\":true,\"data\":[{\"SNG_ID\":1},{\"SNG_ID\":2}]}}";
    f.song_pages[1] = "{\"results\":{\"data\":[]}}";
    geezer_controller_restore_ordered(c, "/playlist/12", 50, 0, GEEZER_RELEASE_ORDER_RANK);
    WAIT_UNTIL(!geezer_controller_browsing(c));
    g_assert_cmpuint(playlist_calls(&f, 12), ==, 7);
    g_assert_cmpuint(page->length, ==, 2);
    g_assert_false(page->has_more);
    g_assert_nonnull(strstr(page->notice, "inconsistent"));
    fixture_clear(&f);
}

static void test_song_page_blocks(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    const GeezerListing *page = geezer_controller_listing(c);
    g_autoptr(GString) rows = g_string_new(NULL);
    for (guint i = 1; i <= 50; ++i)
        g_string_append_printf(rows, "%s{\"SNG_ID\":%u}", i == 1 ? "" : ",", i);
    g_autofree gchar *block = g_strdup_printf("{\"results\":{\"total\":100,\"data\":[%s]}}", rows->str);
    f.song_pages[0] = f.song_pages[1] = block;
    browse(&f, "/playlist/12", FALSE);
    browse(&f, "/playlist/12", TRUE);
    g_assert_cmpuint(page->length, ==, 50);
    g_assert_false(page->has_more);
    g_assert_nonnull(strstr(page->notice, "repeated"));
    g_autofree gchar *positioned = g_strdup_printf("{\"results\":{\"start\":50,\"data\":[%s]}}", rows->str);
    f.song_pages[1] = positioned;
    geezer_controller_restore_ordered(c, "/playlist/12", 100, 0, GEEZER_RELEASE_ORDER_RANK);
    WAIT_UNTIL(!geezer_controller_browsing(c));
    g_assert_cmpuint(page->length, ==, 100);
    g_assert_false(page->has_more);
    for (guint i = 0; i < 50; ++i) g_assert_cmpstr(page->entries[i].path, ==, page->entries[i + 50].path);

    /* A complete first overdelivery needs no guessed continuation offset. */
    g_autofree gchar *all = g_strdup_printf("{\"results\":{\"total\":100,\"data\":[%s,%s]}}", rows->str, rows->str);
    f.song_pages[0] = all;
    browse(&f, "/playlist/12", FALSE);
    g_assert_true(page->local_snapshot);
    g_assert_false(page->has_more || geezer_listing_find_more(page));
    g_assert_cmpuint(page->length, ==, 100);
    g_assert_cmpuint(playlist_calls(&f, 12), ==, 5);
    fixture_clear(&f);
}

static void test_find_track_pages(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    g_mutex_lock(&f.mutex); f.collection_total = 365; g_mutex_unlock(&f.mutex);
    browse(&f, "/playlist/13", FALSE);
    const GeezerListing *listing = geezer_controller_listing(c);
    guint64 generation = geezer_controller_listing_generation(c);
    guint ordinary = gate_add(&f, "playlist:13");
    geezer_controller_browse(c, "/playlist/13", TRUE);
    WAIT_UNTIL(gate_entered(&f, ordinary));
    geezer_controller_set_page_find(c, TRUE);
    geezer_controller_set_page_find(c, FALSE);
    g_assert_true(geezer_controller_browsing(c));
    gate_release(&f, ordinary);
    WAIT_UNTIL(!geezer_controller_browsing(c));
    g_assert_cmpuint(listing->length, ==, 100);
    guint changes = f.listing_changes;
    geezer_controller_set_page_find(c, TRUE);
    geezer_controller_set_page_find(c, TRUE);
    WAIT_UNTIL(!geezer_controller_finding_page(c));
    g_assert_cmpuint(f.listing_changes, ==, changes + 5);
    g_assert_cmpuint(listing->length, ==, 350);
    g_assert_true(listing->has_more);
    g_assert_cmpstr(listing->entries[4].path, ==, listing->entries[77].path);
    guint held = gate_add(&f, "playlist:13");
    geezer_controller_set_page_find(c, TRUE);
    WAIT_UNTIL(gate_entered(&f, held));
    geezer_controller_set_page_find(c, FALSE);
    g_assert_false(geezer_controller_loading_continuation(c));
    geezer_controller_set_page_find(c, TRUE);
    WAIT_UNTIL(!geezer_controller_finding_page(c));
    gate_release(&f, held);
    WAIT_UNTIL(read_admitted(c, GEEZER_TEST_READ_PAGE) == 0);
    g_assert_cmpuint(f.listing_changes, ==, changes + 6);
    g_assert_cmpuint(listing->length, ==, 365);
    g_assert_false(listing->has_more);
    g_assert_cmpstr(listing->entries[364].path, ==, "/track/600364");
    g_assert_cmpuint(geezer_controller_listing_generation(c), ==, generation);
    g_assert_cmpuint(f.errors, ==, 0);
    fixture_clear(&f);
}

static void test_context_pagination_shuffle(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    browse(&fixture, "/playlist/13", FALSE);
    g_assert_cmpuint(geezer_controller_listing(controller)->length, ==, 50);
    browse(&fixture, "/playlist/13", TRUE);
    g_assert_cmpuint(geezer_controller_listing(controller)->length, ==, 100);
    g_assert_cmpstr(geezer_controller_listing(controller)->entries[77].path, ==, "/track/500001");
    geezer_controller_set_shuffle(controller, TRUE);
    guint hold = gate_add(&fixture, "playlist:13");
    geezer_controller_play_listing(controller, 77);
    geezer_controller_pause(controller);
    WAIT_UNTIL(gate_entered(&fixture, hold));
    /* Navigation can finish while collection is pending without changing the
     * selected identity or the eventual source of playback. */
    browse(&fixture, "/search/track?q=different", FALSE);
    gate_release(&fixture, hold);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    GPtrArray *queue = geezer_controller_queue(controller);
    GeezerQueueItem *current = geezer_controller_current(controller);
    g_assert_cmpuint(queue->len, ==, 125);
    g_assert_cmpuint(playlist_calls(&fixture, 13), ==, 4); /* 2 browse + 2 collect. */
    g_assert_cmpuint(geezer_controller_current_index(controller), ==, 77);
    g_assert_cmpstr(current->source_track_id, ==, "500001");
    g_assert_cmpuint(current->source_occurrence, ==, 1);
    g_assert_cmpuint(current->source_position, ==, 77);
    g_assert_cmpstr(geezer_controller_source_path(controller), ==, "/playlist/13");
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/search/track?q=different");
    for (guint i = 0; i <= 77; ++i)
        g_assert_cmpuint(((GeezerQueueItem *)g_ptr_array_index(queue, i))->source_position, ==, i);
    geezer_controller_set_shuffle(controller, FALSE);
    for (guint i = 0; i < queue->len; ++i)
        g_assert_cmpuint(((GeezerQueueItem *)g_ptr_array_index(queue, i))->source_position, ==, i);

    geezer_controller_set_shuffle(controller, TRUE);
    geezer_controller_play_path(controller, "/playlist/13", FALSE);
    geezer_controller_pause(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    g_assert_cmpuint(geezer_controller_current_index(controller), ==, 0);
    g_assert_cmpuint(geezer_controller_current(controller)->source_position, ==, 0);
    g_assert_cmpuint(queue->len, ==, 125);
    /* A late Find result is playable before scrolling. Playback still verifies
     * its prefix against a fresh collection, not the browse snapshot. */
    browse(&fixture, "/album/13", FALSE);
    g_assert_cmpint(g_atomic_int_get(&fixture.album_reads), ==, 1);
    geezer_controller_play_listing(controller, 77);
    geezer_controller_pause(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    g_assert_cmpuint(queue->len, ==, 125);
    g_assert_cmpuint(geezer_controller_current(controller)->source_position, ==, 77);
    g_assert_cmpuint(geezer_controller_current(controller)->source_occurrence, ==, 1);
    g_assert_cmpstr(geezer_controller_source_title(controller), ==, "Fixture album");
    g_assert_cmpint(g_atomic_int_get(&fixture.album_reads), ==, 2);
    fixture_clear(&fixture);
}

static void test_context_missing_selection(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    track_paused(&fixture);
    guint64 serial = geezer_controller_current(controller)->serial;
    browse(&fixture, "/playlist/12", FALSE);
    g_mutex_lock(&fixture.mutex);
    fixture.replace_nth_row = 5;
    g_mutex_unlock(&fixture.mutex);
    geezer_controller_play_listing(controller, 4); /* Third occurrence disappears. */
    WAIT_UNTIL(fixture.errors);
    g_assert_nonnull(strstr(fixture.last_error, "collection changed"));
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 1);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_false(geezer_controller_active(controller));
    g_assert_cmpuint(media_calls(&fixture), ==, 1);
    /* Removing the earlier duplicate leaves another nth occurrence available.
     * It is still the wrong occurrence: prefix validation must reject it. */
    g_mutex_lock(&fixture.mutex);
    fixture.replace_nth_row = 0;
    fixture.remove_earlier_duplicate = TRUE;
    g_mutex_unlock(&fixture.mutex);
    fixture.errors = 0;
    geezer_controller_play_listing(controller, 2);
    WAIT_UNTIL(fixture.errors);
    g_assert_nonnull(strstr(fixture.last_error, "collection changed"));
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 1);
    g_assert_false(geezer_controller_active(controller));
    g_assert_cmpuint(media_calls(&fixture), ==, 1);
    fixture_clear(&fixture);
}

static void test_context_cancellation(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    browse(&fixture, "/playlist/12", FALSE);
    guint old = gate_add(&fixture, "playlist:12");
    geezer_controller_play_listing(controller, 4);
    WAIT_UNTIL(gate_entered(&fixture, old));
    browse(&fixture, "/playlist/13", FALSE);
    geezer_controller_play_listing(controller, 3);
    geezer_controller_pause(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    guint64 serial = geezer_controller_current(controller)->serial;
    gate_release(&fixture, old);
    pump(60);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_cmpstr(geezer_controller_source_path(controller), ==, "/playlist/13");
    g_assert_cmpuint(geezer_controller_current(controller)->source_position, ==, 3);

    guint stopped = gate_add(&fixture, "playlist:13");
    geezer_controller_play_listing(controller, 4);
    WAIT_UNTIL(gate_entered(&fixture, stopped));
    geezer_controller_stop(controller);
    guint calls = media_calls(&fixture);
    gate_release(&fixture, stopped);
    pump(60);
    g_assert_false(geezer_controller_active(controller));
    g_assert_false(geezer_controller_loading(controller));
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_cmpuint(media_calls(&fixture), ==, calls);

    guint account = gate_add(&fixture, "playlist:13");
    geezer_controller_play_listing(controller, 5);
    WAIT_UNTIL(gate_entered(&fixture, account));
    GeezerConfig empty = {0};
    geezer_config_init(&empty);
    geezer_controller_set_account(controller, &empty);
    geezer_config_clear(&empty);
    gate_release(&fixture, account);
    pump(60);
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 0);
    g_assert_null(geezer_controller_source_path(controller));
    g_assert_null(geezer_controller_source_title(controller));
    g_assert_false(geezer_controller_authenticated(controller));
    g_assert_cmpuint(media_calls(&fixture), ==, calls);
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

/* G_MAXUINT means no exact row, and also checks that failure preserves out. */
static void assert_source(GeezerController *c, GeezerPlayerState state, guint expected)
{
    guint position = 12345;
    g_assert_cmpint(geezer_controller_source_state(c), ==, state);
    g_assert_cmpint(geezer_controller_source_position(c, &position), ==, expected != G_MAXUINT);
    g_assert_cmpuint(position, ==, expected == G_MAXUINT ? 12345 : expected);
}

static void test_source_stable(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    fixture_audio_duration(&f, 60);
    GeezerController *c = f.controller;
    assert_source(c, GEEZER_PLAYER_STOPPED, G_MAXUINT);
    /* Card play from outside the album. Only a loaded provider row can match. */
    geezer_controller_play_path(c, "/album/13", FALSE);
    geezer_controller_pause(c);
    ready(&f, GEEZER_PLAYER_PAUSED);
    geezer_controller_play_index(c, 77);
    ready(&f, GEEZER_PLAYER_PAUSED);
    browse(&f, "/album/13", FALSE);
    assert_source(c, GEEZER_PLAYER_PAUSED, 77); /* Known even before GTK exposes row 78. */

    guint collection = gate_add(&f, "playlist:12"), media = gate_add(&f, "media");
    geezer_controller_play_path(c, "/playlist/12", FALSE);
    WAIT_UNTIL(gate_entered(&f, collection));
    g_assert_true(geezer_controller_active(c));
    assert_source(c, GEEZER_PLAYER_PAUSED, 77); /* The old occurrence is committed until the new queue is playable. */
    gate_release(&f, collection);
    WAIT_UNTIL(gate_entered(&f, media));
    browse(&f, "/playlist/12", FALSE);
    assert_source(c, GEEZER_PLAYER_STOPPED, G_MAXUINT); /* Exact row, uncommitted resolve. */
    gate_release(&f, media);
    ready(&f, GEEZER_PLAYER_PLAYING);
    assert_source(c, GEEZER_PLAYER_PLAYING, 0);
    geezer_controller_pause(c);
    geezer_controller_play_index(c, 4);
    ready(&f, GEEZER_PLAYER_PAUSED);
    GeezerQueueItem *first = g_ptr_array_index(geezer_controller_queue(c), 0);
    geezer_controller_remove_serial(c, first->serial);
    g_assert_cmpuint(geezer_controller_current_index(c), ==, 3);
    g_assert_cmpstr(geezer_controller_current(c)->track->id, !=, geezer_controller_current(c)->source_track_id);
    assert_source(c, GEEZER_PLAYER_PAUSED, 4); /* Third duplicate, independent of queue edits/fallback. */
    browse(&f, "/album/12", FALSE); /* Same rows, different collection. */
    assert_source(c, GEEZER_PLAYER_PAUSED, G_MAXUINT);
    browse(&f, "/playlist/12", FALSE);
    assert_source(c, GEEZER_PLAYER_PAUSED, 4);
    g_mutex_lock(&f.mutex); f.replace_nth_row = 1; g_mutex_unlock(&f.mutex);
    browse(&f, "/playlist/12", FALSE);
    g_assert_cmpstr(geezer_controller_listing(c)->entries[4].path, ==, "/track/400001");
    assert_source(c, GEEZER_PLAYER_PAUSED, G_MAXUINT); /* Same ID and position, no longer third. */
    g_mutex_lock(&f.mutex); f.replace_nth_row = 5; g_mutex_unlock(&f.mutex);
    browse(&f, "/playlist/12", FALSE);
    assert_source(c, GEEZER_PLAYER_PAUSED, G_MAXUINT); /* Do not find the ID elsewhere. */
    g_mutex_lock(&f.mutex); f.replace_nth_row = 0; g_mutex_unlock(&f.mutex);
    browse(&f, "/playlist/12", FALSE);
    g_assert_true(geezer_controller_source_position(c, NULL));
    geezer_controller_stop(c);
    assert_source(c, GEEZER_PLAYER_STOPPED, G_MAXUINT);
    fixture_clear(&f);
}

static void test_source_trailing_slash(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    const struct { const gchar *play, *browse, *expected; } cases[] = {
        {"https://www.deezer.com/en/album/12/?from=test", "/album/12/", "/album/12"},
        {"/playlist/12/?from=test#tracks", "https://deezer.com/playlist/12/#tracks", "/playlist/12"},
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        g_assert_true(geezer_controller_open_uri(c, cases[i].play));
        geezer_controller_pause(c);
        ready(&f, GEEZER_PLAYER_PAUSED);
        browse(&f, cases[i].browse, FALSE);
        g_assert_cmpstr(geezer_controller_path(c), ==, cases[i].expected);
        g_assert_cmpstr(geezer_controller_source_path(c), ==, cases[i].expected);
        assert_source(c, GEEZER_PLAYER_PAUSED, 0);
    }
    fixture_clear(&f);

    const gchar *unchanged[] = {"/search/track?q=AC/", "/album/title/", "/playlist/12/top/",
                                "/album/12//", "https://example.org/album/12/"};
    for (guint i = 0; i < G_N_ELEMENTS(unchanged); ++i) {
        g_autofree gchar *path = geezer_controller_collection_path(unchanged[i]);
        g_assert_cmpstr(path, ==, unchanged[i]);
    }
}

static void test_source_dynamic_batch(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    fixture_audio_duration(&f, 60);
    g_mutex_lock(&f.mutex); f.identical_mixes = TRUE; g_mutex_unlock(&f.mutex);
    GeezerController *c = f.controller;
    browse(&f, "/flow", FALSE);
    geezer_controller_play_path(c, "/flow", FALSE);
    geezer_controller_pause(c);
    ready(&f, GEEZER_PLAYER_PAUSED);
    assert_source(c, GEEZER_PLAYER_PAUSED, G_MAXUINT); /* Fetched, not the displayed batch. */
    geezer_controller_play_listing(c, 0);
    geezer_controller_pause(c);
    ready(&f, GEEZER_PLAYER_PAUSED);
    assert_source(c, GEEZER_PLAYER_PAUSED, 0);
    guint64 serial = geezer_controller_current(c)->serial;
    geezer_controller_play_listing(c, 0);
    ready(&f, GEEZER_PLAYER_PLAYING);
    assert_source(c, GEEZER_PLAYER_PLAYING, 0);
    g_assert_cmpuint(geezer_controller_current(c)->serial, ==, serial);
    geezer_controller_pause(c);
    browse(&f, "/flow", FALSE);
    assert_source(c, GEEZER_PLAYER_PAUSED, G_MAXUINT); /* Identical refresh is still a new batch. */
    geezer_controller_play_listing(c, 0);
    geezer_controller_pause(c);
    ready(&f, GEEZER_PLAYER_PAUSED);
    assert_source(c, GEEZER_PLAYER_PAUSED, 0);
    geezer_controller_play_index(c, 3);
    ready(&f, GEEZER_PLAYER_PAUSED);
    assert_source(c, GEEZER_PLAYER_PAUSED, 3);
    GeezerSession *saved = geezer_controller_snapshot(c);
    g_assert_nonnull(saved);
    guint calls = mix_calls(&f);
    geezer_controller_next(c); /* End of this Flow queue fetches another batch. */
    ready(&f, GEEZER_PLAYER_PAUSED);
    g_assert_cmpuint(mix_calls(&f), ==, calls + 1);
    assert_source(c, GEEZER_PLAYER_PAUSED, G_MAXUINT);
    fixture_clear(&f);

    fixture_init(&f, TRUE);
    c = f.controller;
    browse(&f, "/flow", FALSE); /* First batch has the same fixture IDs. */
    g_assert_true(geezer_controller_restore_session(c, saved));
    g_assert_cmpstr(geezer_controller_current(c)->source_track_id, ==, "800013");
    assert_source(c, GEEZER_PLAYER_PAUSED, G_MAXUINT);
    geezer_session_free(saved);
    fixture_clear(&f);
}

static void test_flow_choices(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    guint delayed = gate_add(&f, "choices:0");
    g_assert_cmpuint(geezer_controller_ensure_home_discovery(c)->length, ==, 0);
    WAIT_UNTIL(gate_entered(&f, delayed));
    g_assert_false(geezer_controller_browsing(c));
    browse(&f, "/recents", FALSE);
    gate_release(&f, delayed);
    WAIT_UNTIL(!read_admitted(c, GEEZER_TEST_READ_PAGE));
    g_assert_cmpuint(geezer_controller_ensure_home_discovery(c)->length, ==, 0);

    browse(&f, "/", FALSE);
    delayed = gate_add(&f, "choices:0");
    geezer_controller_ensure_home_discovery(c);
    WAIT_UNTIL(gate_entered(&f, delayed));
    GeezerConfig replacement = {.arl=g_strdup(other_token), .quality=g_strdup("MP3_128")};
    geezer_controller_set_account(c, &replacement);
    geezer_config_clear(&replacement);
    WAIT_UNTIL(!g_strcmp0(geezer_controller_account_id(c), "43") && !geezer_controller_browsing(c));
    const GeezerListing *choices = geezer_controller_ensure_home_discovery(c);
    WAIT_UNTIL(choices->length == 2);
    g_assert_cmpstr(choices->entries[0].path, ==, "/flow/mix-1");
    gate_release(&f, delayed);
    WAIT_UNTIL(!read_admitted(c, GEEZER_TEST_READ_PAGE));
    g_assert_cmpstr(geezer_controller_ensure_home_discovery(c)->entries[0].path, ==, "/flow/mix-1");
    g_assert_cmpstr(choices->entries[1].path, ==, "/smart/daily-1");
    g_assert_cmpuint(read_admitted(c, GEEZER_TEST_READ_PAGE), ==, 0);
    g_assert_cmpuint(f.errors, ==, 0);
    fixture_clear(&f);
}

static void test_flow_without_choices(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    g_mutex_lock(&f.mutex); f.discovery_page_error = TRUE; g_mutex_unlock(&f.mutex);
    const GeezerListing *choices = geezer_controller_ensure_home_discovery(c);
    g_assert_cmpuint(read_admitted(c, GEEZER_TEST_READ_PAGE), ==, 1);
    WAIT_UNTIL(!read_admitted(c, GEEZER_TEST_READ_PAGE));
    g_assert_cmpuint(choices->length, ==, 0);
    geezer_controller_play_path(c, "/flow", FALSE);
    geezer_controller_pause(c);
    ready(&f, GEEZER_PLAYER_PAUSED);
    g_assert_cmpstr(geezer_controller_source_path(c), ==, "/flow");
    fixture_clear(&f);
}

static void test_home_mix(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    const GeezerListing *choices = geezer_controller_ensure_home_discovery(c);
    WAIT_UNTIL(choices->length == 2);
    const GeezerEntry *card = &choices->entries[1];
    g_assert_cmpint(g_atomic_int_get(&f.smart_reads), ==, 0);
    geezer_controller_play_path(c, card->play_path, FALSE);
    geezer_controller_pause(c);
    ready(&f, GEEZER_PLAYER_PAUSED);
    g_assert_cmpstr(geezer_controller_source_title(c), ==, "Daily mix");
    g_assert_cmpuint(geezer_controller_queue(c)->len, ==, 2);
    g_assert_cmpint(g_atomic_int_get(&f.smart_reads), ==, 1);
    browse(&f, card->path, FALSE);
    g_assert_true(geezer_controller_listing(c)->local_snapshot);
    assert_source(c, GEEZER_PLAYER_PAUSED, 0);
    geezer_controller_play_listing(c, 1);
    geezer_controller_pause(c);
    ready(&f, GEEZER_PLAYER_PAUSED);
    assert_source(c, GEEZER_PLAYER_PAUSED, 1);
    g_assert_cmpint(g_atomic_int_get(&f.smart_reads), ==, 2); /* Play the displayed snapshot. */
    g_assert_cmpstr(geezer_controller_current(c)->source_track_id, ==, "730006");
    g_assert_false(geezer_controller_can_next(c));
    GeezerSession *saved = geezer_controller_snapshot(c);
    g_assert_nonnull(saved);
    g_assert_false(saved->flow);
    g_assert_cmpstr(((GeezerSessionItem *)saved->items->pdata[1])->source_path, ==, card->path);
    geezer_session_free(saved);
    geezer_controller_play_path(c, card->play_path, TRUE);
    WAIT_UNTIL(!geezer_controller_loading(c));
    g_assert_cmpuint(geezer_controller_queue(c)->len, ==, 4);
    g_assert_cmpint(g_atomic_int_get(&f.smart_reads), ==, 3);
    g_assert_cmpuint(mix_calls(&f), ==, 0);
    g_assert_cmpuint(f.errors, ==, 0);
    fixture_clear(&f);
}

static void test_flow_refill(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    const GeezerListing *choices = geezer_controller_ensure_home_discovery(c);
    WAIT_UNTIL(choices->length == 2);
    g_mutex_lock(&f.mutex); f.expected_flow = "mix-0"; g_mutex_unlock(&f.mutex);
    geezer_controller_play_path(c, choices->entries[0].path, FALSE);
    geezer_controller_pause(c);
    ready(&f, GEEZER_PLAYER_PAUSED);
    g_assert_cmpstr(geezer_controller_source_title(c), ==, "Flow — Calm");
    guint count, repeats;
    g_autoptr(GeezerQueuePlaylist) flow = geezer_controller_queue_playlist(c, &count, &repeats, NULL);
    g_assert_nonnull(flow);
    g_assert_cmpuint(count + repeats, ==, 4);
    geezer_controller_clear_upcoming(c);
    g_assert_false(geezer_controller_can_next(c));
    geezer_controller_undo(c);
    g_assert_cmpuint(geezer_controller_queue(c)->len, ==, 4);
    geezer_controller_play_path(c, "/track/17", TRUE);
    WAIT_UNTIL(!geezer_controller_loading(c));
    g_assert_cmpuint(geezer_controller_queue(c)->len, ==, 5);
    geezer_controller_play_index(c, 4);
    ready(&f, GEEZER_PLAYER_PAUSED);
    g_assert_cmpstr(geezer_controller_current(c)->source_track_id, ==, "17");
    GeezerSession *saved = geezer_controller_snapshot(c);
    g_assert_nonnull(saved);
    g_assert_cmpstr(saved->flow_path, ==, "/flow/mix-0");
    fixture_clear(&f);

    fixture_init(&f, TRUE);
    c = f.controller;
    g_mutex_lock(&f.mutex); f.expected_flow = "mix-0"; g_mutex_unlock(&f.mutex);
    g_assert_true(geezer_controller_restore_session(c, saved));
    geezer_session_free(saved);
    g_assert_false(geezer_controller_active(c));
    g_assert_true(geezer_controller_can_next(c));
    geezer_controller_play(c);
    ready(&f, GEEZER_PLAYER_PLAYING);
    geezer_controller_next(c);
    ready(&f, GEEZER_PLAYER_PLAYING);
    g_assert_cmpuint(mix_calls(&f), ==, 1);
    g_assert_cmpstr(geezer_controller_source_path(c), ==, "/flow/mix-0");
    g_mutex_lock(&f.mutex); f.expected_flow = NULL; g_mutex_unlock(&f.mutex);
    geezer_controller_play_path(c, "/flow", FALSE);
    geezer_controller_pause(c);
    ready(&f, GEEZER_PLAYER_PAUSED);
    GeezerSession *ordinary = geezer_controller_snapshot(c);
    g_assert_nonnull(ordinary);
    g_assert_true(ordinary->flow);
    g_assert_null(ordinary->flow_path);
    geezer_session_free(ordinary);
    fixture_clear(&f);
}

static void test_source_append_and_navigation(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    browse(&fixture, "/playlists", FALSE);
    browse(&fixture, "/playlist/12", FALSE);
    geezer_controller_play_listing(controller, 1);
    geezer_controller_pause(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    g_assert_cmpstr(geezer_controller_source_title(controller), ==, "Evening selection");
    guint64 serial = geezer_controller_current(controller)->serial;
    guint hold = gate_add(&fixture, "playlist:13");
    geezer_controller_play_path(controller, "/playlist/13/", TRUE);
    WAIT_UNTIL(gate_entered(&fixture, hold));
    geezer_controller_play_path(controller, "/playlist/1", TRUE);
    browse(&fixture, "/search/track?q=unrelated", FALSE);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_cmpstr(geezer_controller_source_title(controller), ==, "Evening selection");
    g_assert_true(geezer_controller_loading(controller));
    g_assert_false(geezer_controller_current_loading(controller));
    gate_release(&fixture, hold);
    WAIT_UNTIL(!geezer_controller_loading(controller));
    GPtrArray *queue = geezer_controller_queue(controller);
    g_assert_cmpuint(queue->len, ==, 132);
    GeezerQueueItem *appended = g_ptr_array_index(queue, 6);
    GeezerQueueItem *tail = g_ptr_array_index(queue, 131);
    g_assert_cmpstr(appended->source_title, ==, "Long mix");
    g_assert_cmpstr(appended->source_path, ==, "/playlist/13");
    g_assert_cmpstr(tail->source_title, ==, "Playlist 1");
    g_assert_cmpstr(tail->source_path, ==, "/playlist/1");
    geezer_controller_play_serial(controller, appended->serial);
    geezer_controller_pause(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    g_assert_cmpstr(geezer_controller_source_title(controller), ==, "Long mix");
    browse(&fixture, "/", FALSE);
    g_assert_cmpstr(geezer_controller_source_path(controller), ==, "/playlist/13");
    g_assert_cmpstr(geezer_controller_source_title(controller), ==, "Long mix");
    geezer_controller_remove_serial(controller, ((GeezerQueueItem *)g_ptr_array_index(queue, 0))->serial);
    g_assert_cmpstr(geezer_controller_source_title(controller), ==, "Long mix");

    geezer_controller_play_path(controller, "https://www.deezer.com/en/album/12?from=test", FALSE);
    geezer_controller_pause(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    g_assert_cmpstr(geezer_controller_source_path(controller), ==, "/album/12");
    g_assert_cmpstr(geezer_controller_source_title(controller), ==, "Fixture album");
    fixture_clear(&fixture);
}

static void test_artist_radio_explicit_start(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    fixture_audio_duration(&f, 60); /* Do not prepare a successor during the resolution check. */
    GeezerController *c = f.controller;
    guint radio = gate_add(&f, "mix:artist:99");
    geezer_controller_play_path(c, "/artist/99/radio", FALSE); /* Start Artist Radio, without a prior browse. */
    WAIT_UNTIL(gate_entered(&f, radio));
    g_assert_cmpuint(media_calls(&f), ==, 0);
    gate_release(&f, radio);
    ready(&f, GEEZER_PLAYER_PLAYING);
    g_assert_cmpuint(mix_calls(&f), ==, 1);
    g_assert_cmpuint(geezer_controller_queue(c)->len, ==, 4);
    g_assert_cmpstr(geezer_controller_source_path(c), ==, "/artist/99/radio");
    const GeezerQueueItem *next = geezer_controller_queue(c)->pdata[1];
    g_assert_cmpstr(next->track->title, ==, "Mix fixture");
    g_assert_cmpstr(next->track->artist, ==, "Fixture artist");
    g_assert_cmpstr(next->track->album, ==, "Fixture album");
    g_assert_cmpint(next->track->duration_us, ==, 8 * G_TIME_SPAN_SECOND);
    g_assert_null(next->track->media_uri);
    GeezerQueueItem *current = geezer_controller_current(c);
    g_assert_cmpstr(current->source_track_id, ==, "800010");
    g_assert_cmpstr(current->track->id, ==, "123456"); /* Fallback supplied only by signed-in song.getListData. */
    g_assert_cmpuint(media_calls(&f), ==, 1);
    assert_media_format(&f, 0, "MP3_128");
    fixture_clear(&f);
}

static void test_context_dynamic_mixes(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    const gchar *paths[] = {"/flow", "/artist/99/radio", "/radio/42"};
    for (guint i = 0; i < G_N_ELEMENTS(paths); ++i) {
        browse(&fixture, paths[i], FALSE);
        const GeezerListing *listing = geezer_controller_listing(controller);
        g_assert_cmpuint(listing->length, ==, 4);
        gchar *selected_id = g_strdup(listing->entries[2].path + strlen("/track/"));
        guint calls = mix_calls(&fixture);
        geezer_controller_play_listing(controller, 2);
        geezer_controller_pause(controller);
        ready(&fixture, GEEZER_PLAYER_PAUSED);
        g_assert_cmpuint(mix_calls(&fixture), ==, calls);
        g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 4);
        g_assert_cmpuint(geezer_controller_current_index(controller), ==, 2);
        g_assert_cmpstr(geezer_controller_current(controller)->source_track_id, ==, selected_id);
        g_assert_cmpstr(geezer_controller_source_path(controller), ==, paths[i]);
        assert_source(controller, GEEZER_PLAYER_PAUSED, 2);
        g_free(selected_id);
    }
    fixture_clear(&fixture);
}


static void test_artist_context_and_headers(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    /* Keep exact foreground request-count assertions outside the new
     * thirty-second successor-preparation window. */
    fixture_audio_duration(&fixture, 60);
    GeezerController *controller = fixture.controller;
    browse(&fixture, "/artist/77", FALSE);
    const GeezerListing *listing = geezer_controller_listing(controller);
    g_assert_cmpint(listing->kind, ==, GEEZER_ENTITY_ARTIST);
    g_assert_cmpstr(listing->title, ==, "Fixture artist 77");
    g_assert_cmpstr(listing->play_path, ==, "/artist/77/top");
    g_assert_false(listing->local_snapshot);
    g_assert_cmpuint(listing->length, ==, 10);
    g_assert_cmpuint(listing->releases_length, ==, 1);
    geezer_controller_play_listing(controller, 4);
    geezer_controller_pause(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 100);
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/artist/77");
    g_assert_cmpstr(geezer_controller_source_path(controller), ==, "/artist/77/top");
    assert_source(controller, GEEZER_PLAYER_PAUSED, G_MAXUINT); /* Artist overview. */
    g_assert_cmpstr(geezer_controller_source_title(controller), ==, "Fixture artist 77 — Top tracks");
    g_assert_cmpuint(geezer_controller_current(controller)->source_position, ==, 4);
    g_assert_cmpstr(geezer_controller_current(controller)->track->artist_path, ==, "/artist/77");
    g_assert_cmpstr(geezer_controller_current(controller)->track->album_path, ==, "/album/88");
    guint64 serial = geezer_controller_current(controller)->serial;
    guint calls = media_calls(&fixture);
    geezer_controller_play_listing(controller, 4);
    ready(&fixture, GEEZER_PLAYER_PLAYING);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_cmpuint(media_calls(&fixture), ==, calls);
    geezer_controller_pause(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    gint reads = g_atomic_int_get(&fixture.top_reads);
    browse(&fixture, "https://www.deezer.com/en/artist/77/top?from=test", FALSE);
    g_assert_cmpint(listing->kind, ==, GEEZER_ENTITY_NONE);
    g_assert_null(listing->top_path);
    assert_source(controller, GEEZER_PLAYER_PAUSED, G_MAXUINT); /* Matching but out-of-scope top tracks. */
    g_assert_true(listing->local_snapshot);
    g_assert_false(listing->has_more);
    g_assert_cmpuint(listing->length, ==, 100);
    browse(&fixture, "/artist/77/top", TRUE);
    g_assert_cmpint(g_atomic_int_get(&fixture.top_reads), ==, reads + 1);
    g_assert_cmpstr(geezer_controller_listing(controller)->title, ==, "Fixture artist 77 — Top tracks");
    geezer_controller_play_listing(controller, 77);
    geezer_controller_pause(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    g_assert_cmpuint(geezer_controller_current(controller)->source_position, ==, 77);
    g_assert_cmpuint(geezer_controller_current(controller)->source_occurrence, ==, 1);
    g_assert_cmpstr(geezer_controller_source_path(controller), ==, "/artist/77/top");
    g_assert_cmpint(g_atomic_int_get(&fixture.top_reads), ==, reads + 2);

    /* A release card can play directly, retaining the title captured on the
     * artist page without a preliminary browse of that album. */
    geezer_controller_play_path(controller, "/album/88", FALSE);
    geezer_controller_pause(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    g_assert_cmpstr(geezer_controller_source_path(controller), ==, "/album/88");
    g_assert_cmpstr(geezer_controller_source_title(controller), ==, "Artist release");

    browse(&fixture, "/playlist/13", FALSE);
    gchar *header = g_strdup(geezer_controller_listing(controller)->title);
    g_assert_cmpstr(header, ==, "Long mix");
    browse(&fixture, "/playlist/13", TRUE);
    g_assert_cmpstr(geezer_controller_listing(controller)->title, ==, header);
    g_assert_cmpstr(geezer_controller_listing(controller)->play_path, ==, "/playlist/13");
    g_assert_cmpuint(geezer_controller_listing(controller)->length, ==, 100);
    g_free(header);
    fixture_clear(&fixture);
}

static void test_album_artist_continuation(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    g_mutex_lock(&fixture.mutex); fixture.album_credits = TRUE; g_mutex_unlock(&fixture.mutex);
    GeezerController *controller = fixture.controller;
    browse(&fixture, "https://www.deezer.com/en/album/13/?from=test", FALSE);
    const GeezerListing *listing = geezer_controller_listing(controller);
    g_assert_cmpuint(listing->length, ==, 125);
    g_assert_true(listing->local_snapshot);
    g_assert_false(listing->has_more);
    g_assert_cmpuint(listing->entries[0].track_number, ==, 1);
    g_assert_cmpuint(listing->entries[49].track_number, ==, 50);
    g_assert_true(listing->album_multiple_disks);
    g_assert_cmpuint(listing->entries[0].disk_number, ==, 1);
    g_assert_cmpuint(listing->entries[49].disk_number, ==, 1);
    /* The last guest and anonymous denial belong to the same snapshot. */
    g_assert_true(listing->entries[124].unavailable);
    g_assert_false(listing->entries[123].unavailable);
    g_assert_cmpint(listing->album_artist_mode, ==, GEEZER_ALBUM_ARTISTS_WITH);
    g_assert_cmpuint(listing->n_album_artists, ==, 1);
    GeezerArtistCredit *header = listing->album_artists;
    GeezerArtistCredit *first = listing->entries[0].artists;
    guint64 generation = geezer_controller_listing_generation(controller);
    /* Neither an explicit continuation nor Find should refetch this list. */
    browse(&fixture, "/album/13", TRUE);
    geezer_controller_set_page_find(controller, TRUE);
    g_assert_false(geezer_controller_loading_continuation(controller));
    g_assert_cmpuint(listing->entries[50].track_number, ==, 1); /* Disc 2, absolute position 51. */
    g_assert_cmpuint(listing->entries[99].track_number, ==, 50);
    g_assert_true(listing->album_multiple_disks);
    g_assert_cmpuint(listing->entries[0].disk_number, ==, 1);
    g_assert_cmpuint(listing->entries[50].disk_number, ==, 2);
    g_assert_cmpuint(listing->entries[99].disk_number, ==, 2);
    g_assert_true(listing->entries[0].artists == first);
    g_assert_cmpuint(geezer_controller_listing_generation(controller), ==, generation);
    g_assert_cmpuint(listing->length, ==, 125);
    g_assert_cmpuint(listing->entries[100].track_number, ==, 1); /* Disc 3, absolute position 101. */
    g_assert_cmpuint(listing->entries[124].track_number, ==, 25);
    g_assert_true(listing->album_multiple_disks);
    g_assert_cmpuint(listing->entries[50].disk_number, ==, 2);
    g_assert_cmpuint(listing->entries[100].disk_number, ==, 3);
    g_assert_cmpuint(listing->entries[124].disk_number, ==, 3);
    g_assert_false(listing->has_more);
    g_assert_cmpint(g_atomic_int_get(&fixture.album_reads), ==, 1);
    g_assert_cmpint(g_atomic_int_get(&fixture.album_headers), ==, 1);
    g_assert_true(listing->album_artists == header);
    g_assert_cmpuint(listing->entries[124].n_artists, ==, 2);
    g_assert_cmpstr(listing->entries[124].artists[1].path, ==, "/artist/88");
    g_assert_cmpstr(listing->entries[124].artists[1].name, ==, "Last-track guest");
    g_assert_cmpstr(listing->entries[124].subtitle, ==, "Fixture artist");
    g_assert_cmpstr(listing->entries[124].album, ==, "Fixture album");
    browse(&fixture, "/playlist/13", FALSE);
    g_assert_false(listing->local_snapshot);
    g_assert_null(listing->album_artists);
    g_assert_null(listing->entries[0].artists);
    g_assert_cmpuint(listing->entries[0].track_number, ==, 0);
    g_assert_cmpuint(listing->entries[0].disk_number, ==, 0);
    g_assert_false(listing->album_multiple_disks);
    g_assert_cmpuint(geezer_controller_listing_generation(controller), >, generation);
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_detail_jobs_and_fallback(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    browse(&fixture, "/playlists", FALSE);
    g_mutex_lock(&fixture.mutex); fixture.header_error = TRUE; g_mutex_unlock(&fixture.mutex);
    browse(&fixture, "/playlist/12", FALSE);
    g_assert_cmpstr(geezer_controller_listing(controller)->title, ==, "Evening selection");
    g_assert_nonnull(geezer_controller_listing(controller)->notice);
    geezer_controller_play_listing(controller, 1);
    geezer_controller_pause(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    g_assert_cmpstr(geezer_controller_source_title(controller), ==, "Evening selection");
    g_mutex_lock(&fixture.mutex);
    fixture.header_error = FALSE; fixture.partial_header = TRUE;
    g_mutex_unlock(&fixture.mutex);
    browse(&fixture, "/playlist/12", FALSE);
    g_assert_cmpstr(geezer_controller_listing(controller)->title, ==, "Evening selection");
    g_assert_nonnull(strstr(geezer_controller_listing(controller)->detail, "6 tracks"));
    g_assert_cmpstr(geezer_controller_source_title(controller), ==, "Evening selection");
    g_mutex_lock(&fixture.mutex); fixture.partial_header = FALSE; g_mutex_unlock(&fixture.mutex);

    guint old = gate_add(&fixture, "https://api.deezer.com/artist/77");
    geezer_controller_browse(controller, "/artist/77", FALSE);
    WAIT_UNTIL(gate_entered(&fixture, old));
    browse(&fixture, "/artist/78", FALSE);
    g_assert_cmpstr(geezer_controller_listing(controller)->title, ==, "Fixture artist 78");
    gate_release(&fixture, old);
    pump(70);
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/artist/78");
    g_assert_cmpstr(geezer_controller_listing(controller)->title, ==, "Fixture artist 78");
    g_assert_cmpuint(geezer_controller_listing(controller)->releases_length, ==, 1);
    g_assert_cmpstr(geezer_controller_source_title(controller), ==, "Evening selection");

    guint account = gate_add(&fixture, "https://api.deezer.com/artist/79");
    geezer_controller_browse(controller, "/artist/79", FALSE);
    WAIT_UNTIL(gate_entered(&fixture, account));
    GeezerConfig empty = {0};
    geezer_config_init(&empty);
    geezer_controller_set_account(controller, &empty);
    geezer_config_clear(&empty);
    gate_release(&fixture, account);
    pump(70);
    const GeezerListing *listing = geezer_controller_listing(controller);
    g_assert_cmpint(listing->kind, ==, GEEZER_ENTITY_NONE);
    g_assert_null(listing->title); g_assert_null(listing->play_path);
    g_assert_null(listing->entries); g_assert_null(listing->releases);
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 0);
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void assert_discography_entries(const GeezerEntry *entries, gsize count, gboolean mixed)
{
    for (gsize i = 0; i < count; ++i) {
        gchar *path = g_strdup_printf("/album/%" G_GSIZE_FORMAT, 88 + i);
        g_assert_cmpstr(entries[i].path, ==, path);
        GeezerReleaseKind kind = !mixed || i < 100 ? GEEZER_RELEASE_ALBUM : i < 110 ? GEEZER_RELEASE_EP :
            i < 120 ? GEEZER_RELEASE_SINGLE : i < 122 ? GEEZER_RELEASE_LIVE_ALBUM :
            i == 122 ? GEEZER_RELEASE_COMPILATION : GEEZER_RELEASE_UNKNOWN;
        g_assert_cmpint(entries[i].release_kind, ==, kind);
        g_free(path);
    }
}

/* At most six section transitions plus the pages of this 125-record fixture.
 * A result with unchanged row count is progress if it advanced the cursor. */
static guint finish_discography(GeezerController *controller)
{
    const GeezerListing *artist = geezer_controller_listing(controller);
    guint empty_continuations = 0;
    for (guint i = 0; artist->releases_has_more; ++i) {
        g_assert_cmpuint(i, <, 16);
        g_assert_false(artist->releases_failed);
        g_assert_nonnull(artist->release_cursor);
        g_autofree gchar *cursor = g_strdup(artist->release_cursor);
        gsize count = artist->releases_length;
        geezer_controller_load_more_releases(controller);
        WAIT_UNTIL(!geezer_controller_loading_continuation(controller));
        g_assert_false(artist->releases_failed);
        g_assert_cmpstr(artist->release_cursor, !=, cursor);
        g_assert_cmpuint(artist->releases_length, >=, count);
        g_assert_cmpuint(artist->releases_length - count, <=, GEEZER_ARTIST_RELEASE_PAGE_SIZE);
        if (artist->releases_has_more && artist->releases_length == count) ++empty_continuations;
    }
    g_assert_null(artist->release_cursor);
    return empty_continuations;
}

static void test_discography_progression(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    g_mutex_lock(&fixture.mutex);
    fixture.release_total = 125; fixture.mixed_releases = TRUE;
    g_mutex_unlock(&fixture.mutex);
    GeezerController *controller = fixture.controller;
    browse(&fixture, "/artist/77", FALSE);
    const GeezerListing *listing = geezer_controller_listing(controller);
    g_assert_cmpuint(listing->length, ==, 10);
    g_assert_cmpuint(listing->releases_length, ==, 12);
    g_assert_true(listing->releases_has_more);
    g_assert_false(listing->releases_failed);
    GeezerEntry *top = listing->entries;
    gchar *header = listing->title;
    /* The row exposed by See More still plays its exact original occurrence. */
    geezer_controller_play_listing(controller, 8);
    geezer_controller_pause(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    guint64 serial = geezer_controller_current(controller)->serial;
    guint media = media_calls(&fixture);
    guint changes = fixture.listing_changes;
    guint hold = gate_add(&fixture, "releases:77:studio:12");
    geezer_controller_load_more_releases(controller);
    g_assert_true(geezer_controller_loading_continuation(controller));
    WAIT_UNTIL(gate_entered(&fixture, hold));
    geezer_controller_load_more_releases(controller); /* In-flight duplicate is a no-op. */
    g_assert_cmpuint(release_calls(&fixture), ==, 2);
    gate_release(&fixture, hold);
    WAIT_UNTIL(!geezer_controller_loading_continuation(controller));
    g_assert_cmpuint(listing->releases_length, ==, 62);
    g_assert_cmpuint(release_offset(&fixture), ==, 12);
    g_assert_true(listing->releases_has_more);
    g_assert_false(listing->releases_failed);
    g_assert_cmpuint(fixture.release_changes, ==, 2); /* Loading and result. */
    g_assert_cmpuint(fixture.listing_changes, ==, changes);
    g_assert_true(listing->entries == top);
    g_assert_true(listing->title == header);
    g_assert_cmpuint(listing->length, ==, 10);
    g_assert_cmpstr(listing->play_path, ==, "/artist/77/top");
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_cmpuint(geezer_controller_current(controller)->source_position, ==, 8);
    g_assert_cmpstr(geezer_controller_source_title(controller), ==, "Fixture artist 77 — Top tracks");
    g_assert_cmpuint(media_calls(&fixture), ==, media);
    assert_discography_entries(listing->releases, listing->releases_length, TRUE);

    g_assert_cmpuint(finish_discography(controller), >, 0);
    g_assert_cmpuint(listing->releases_length, ==, 125);
    assert_discography_entries(listing->releases, listing->releases_length, TRUE);
    guint requests = release_calls(&fixture);
    geezer_controller_load_more_releases(controller);
    pump(20);
    g_assert_cmpuint(release_calls(&fixture), ==, requests);
    g_assert_cmpuint(fixture.listing_changes, ==, changes);

    /* An unsupported destination must leave the listing and playback source intact. */
    geezer_controller_browse(controller, "/artist/77/unknown", FALSE);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    g_assert_cmpuint(fixture.errors, ==, 1);
    geezer_controller_restore_ordered(controller, "/artist/77/unknown", 125, 0, GEEZER_RELEASE_ORDER_RANK);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    g_assert_cmpuint(fixture.errors, ==, 2);
    fixture.errors = 0;
    g_assert_cmpuint(release_calls(&fixture), ==, requests);
    g_assert_cmpuint(fixture.listing_changes, ==, changes);
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/artist/77");
    g_assert_true(listing->entries == top);
    g_assert_cmpuint(listing->releases_length, ==, 125);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    /* Progressive pages may exceed the bounded title cache. The current
     * artist's own header must still name newly queued top tracks. */
    g_mutex_lock(&fixture.mutex);
    fixture.release_total = 325; fixture.mixed_releases = FALSE;
    g_mutex_unlock(&fixture.mutex);
    browse(&fixture, "/artist/77", FALSE);
    while (listing->releases_length < 300) {
        geezer_controller_load_more_releases(controller);
        WAIT_UNTIL(!geezer_controller_loading_continuation(controller));
    }
    geezer_controller_play_listing(controller, 9);
    geezer_controller_pause(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    g_assert_cmpstr(geezer_controller_source_title(controller), ==, "Fixture artist 77 — Top tracks");
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_discography_find_pages(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    g_mutex_lock(&f.mutex); f.release_total = 400; g_mutex_unlock(&f.mutex);
    browse(&f, "/artist/77", FALSE);
    const GeezerListing *artist = geezer_controller_listing(c);
    GeezerEntry *top = artist->entries;
    guint changes = f.listing_changes;
    geezer_controller_set_page_find(c, TRUE);
    g_assert_true(geezer_controller_finding_page(c));
    geezer_controller_set_page_find(c, TRUE);
    geezer_controller_load_more_releases(c);
    WAIT_UNTIL(!geezer_controller_loading_continuation(c));
    g_assert_false(geezer_controller_finding_page(c));
    g_assert_cmpuint(artist->releases_length, ==, 262);
    g_assert_cmpuint(release_calls(&f), ==, 6); /* Landing plus five studio pages. */
    g_assert_cmpuint(f.release_changes, ==, 6); /* Start plus each checkpoint. */
    g_assert_true(artist->releases_has_more);
    geezer_controller_set_page_find(c, TRUE);
    WAIT_UNTIL(!geezer_controller_loading_continuation(c));
    g_assert_cmpuint(artist->releases_length, ==, 400);
    assert_discography_entries(artist->releases, 400, FALSE);

    /* The unrestricted connection repeats all studio records. Five whole
     * pages with no visible additions still use up one action's budget. */
    g_autofree gchar *cursor = g_strdup(artist->release_cursor);
    guint calls = release_calls(&f);
    geezer_controller_set_page_find(c, TRUE);
    WAIT_UNTIL(!geezer_controller_loading_continuation(c));
    g_assert_cmpuint(release_calls(&f), ==, calls + 5);
    g_assert_cmpuint(artist->releases_length, ==, 400);
    g_assert_true(artist->releases_has_more);
    g_assert_cmpstr(artist->release_cursor, !=, cursor);
    geezer_controller_set_page_find(c, TRUE);
    WAIT_UNTIL(!geezer_controller_loading_continuation(c));
    g_assert_false(artist->releases_has_more);
    g_assert_null(artist->release_cursor);
    geezer_controller_set_page_find(c, TRUE);
    g_assert_false(geezer_controller_finding_page(c));
    g_assert_true(artist->entries == top);
    g_assert_cmpuint(f.listing_changes, ==, changes);
    g_assert_cmpuint(f.errors, ==, 0);
    fixture_clear(&f);
}

static void test_discography_find_retry(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    g_mutex_lock(&f.mutex);
    f.release_total = 125; f.mixed_releases = TRUE; f.fail_release_offset = 62;
    g_mutex_unlock(&f.mutex);
    browse(&f, "/artist/77", FALSE);
    const GeezerListing *artist = geezer_controller_listing(c);
    guint failure = gate_add(&f, "releases:77:studio:62");
    geezer_controller_set_page_find(c, TRUE);
    WAIT_UNTIL(gate_entered(&f, failure));
    g_assert_cmpuint(artist->releases_length, ==, 62);
    g_assert_true(geezer_controller_finding_page(c));
    g_autofree gchar *checkpoint = g_strdup(artist->release_cursor);
    gate_release(&f, failure);
    WAIT_UNTIL(!geezer_controller_loading_continuation(c));
    g_assert_false(geezer_controller_finding_page(c));
    g_assert_true(artist->releases_failed);
    g_assert_true(artist->releases_has_more);
    g_assert_cmpuint(f.errors, ==, 1);
    g_assert_cmpuint(release_calls(&f), ==, 3);
    g_assert_cmpstr(artist->release_cursor, ==, checkpoint);
    g_assert_cmpuint(artist->releases_length, ==, 62);
    g_mutex_lock(&f.mutex); f.fail_release_offset = 0; g_mutex_unlock(&f.mutex);
    geezer_controller_set_page_find(c, TRUE);
    WAIT_UNTIL(!geezer_controller_loading_continuation(c));
    g_assert_cmpuint(release_offset(&f), ==, 62);
    g_assert_false(artist->releases_failed);
    g_assert_false(artist->releases_has_more);
    g_assert_cmpuint(artist->releases_length, ==, 125);
    assert_discography_entries(artist->releases, 125, TRUE);
    g_assert_cmpuint(f.errors, ==, 1);
    fixture_clear(&f);
}

static void test_discography_failure_and_cancellation(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    g_mutex_lock(&fixture.mutex);
    fixture.release_total = 125; fixture.release_error = TRUE;
    g_mutex_unlock(&fixture.mutex);
    GeezerController *controller = fixture.controller;
    browse(&fixture, "/artist/77", FALSE);
    const GeezerListing *listing = geezer_controller_listing(controller);
    g_assert_cmpuint(listing->length, ==, 10);
    g_assert_cmpuint(listing->releases_length, ==, 0);
    g_assert_true(listing->releases_has_more);
    g_assert_true(listing->releases_failed);
    g_mutex_lock(&fixture.mutex); fixture.release_error = FALSE; g_mutex_unlock(&fixture.mutex);
    geezer_controller_load_more_releases(controller);
    g_assert_false(listing->releases_failed);
    WAIT_UNTIL(!geezer_controller_loading_continuation(controller));
    g_assert_cmpuint(release_offset(&fixture), ==, 0);
    g_assert_cmpuint(listing->releases_length, ==, 50);
    g_assert_false(listing->releases_failed);
    guint changes = fixture.listing_changes;
    g_mutex_lock(&fixture.mutex); fixture.release_error = TRUE; g_mutex_unlock(&fixture.mutex);
    geezer_controller_load_more_releases(controller);
    WAIT_UNTIL(!geezer_controller_loading_continuation(controller));
    g_assert_cmpuint(fixture.errors, ==, 1);
    g_assert_null(strstr(fixture.last_error, "CANARY"));
    g_assert_cmpuint(release_offset(&fixture), ==, 50);
    g_assert_cmpuint(listing->releases_length, ==, 50);
    g_assert_true(listing->releases_has_more);
    g_assert_true(listing->releases_failed);
    g_assert_cmpuint(fixture.listing_changes, ==, changes);
    fixture.errors = 0;
    g_mutex_lock(&fixture.mutex); fixture.release_error = FALSE; g_mutex_unlock(&fixture.mutex);
    geezer_controller_load_more_releases(controller);
    WAIT_UNTIL(!geezer_controller_loading_continuation(controller));
    g_assert_cmpuint(release_offset(&fixture), ==, 50); /* Retry the same raw page. */
    g_assert_cmpuint(listing->releases_length, ==, 100);
    g_assert_false(listing->releases_failed);
    assert_discography_entries(listing->releases, listing->releases_length, FALSE);

    guint old = gate_add(&fixture, "releases:77:studio:100");
    geezer_controller_load_more_releases(controller);
    WAIT_UNTIL(gate_entered(&fixture, old));
    geezer_controller_browse(controller, "/artist/78", FALSE);
    /* A late interaction from the old artist cannot replace navigation. */
    geezer_controller_set_release_order(controller, GEEZER_RELEASE_ORDER_ALPHA);
    g_assert_false(geezer_controller_loading_continuation(controller));
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/artist/78");
    g_assert_cmpuint(listing->releases_length, ==, 12);
    guint release_changes = fixture.release_changes;
    gate_release(&fixture, old);
    WAIT_UNTIL(read_admitted(controller, GEEZER_TEST_READ_PAGE) == 0);
    g_assert_cmpint(listing->release_order, ==, GEEZER_RELEASE_ORDER_RANK);
    g_assert_cmpuint(listing->releases_length, ==, 12);
    g_assert_cmpuint(fixture.release_changes, ==, release_changes);
    g_assert_false(listing->releases_failed);

    guint account = gate_add(&fixture, "releases:78:studio:12");
    geezer_controller_load_more_releases(controller);
    WAIT_UNTIL(gate_entered(&fixture, account));
    GeezerConfig empty = {0};
    geezer_config_init(&empty);
    geezer_controller_set_account(controller, &empty);
    geezer_config_clear(&empty);
    g_assert_false(geezer_controller_loading_continuation(controller));
    gate_release(&fixture, account);
    WAIT_UNTIL(read_admitted(controller, GEEZER_TEST_READ_PAGE) == 0);
    g_assert_null(listing->entries); g_assert_null(listing->releases);
    g_assert_null(listing->release_cursor);
    g_assert_false(listing->releases_has_more);
    g_assert_false(listing->releases_failed);
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_discography_order_retry_restore(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    g_mutex_lock(&fixture.mutex);
    fixture.release_total = 125;
    fixture.fail_release_offset = 62;
    g_mutex_unlock(&fixture.mutex);

    /* Restore uses the saved order even on the landing page and walks fresh
     * cursors until a page fails. The accepted prefix remains available. */
    geezer_controller_restore_ordered(controller, "/artist/77", 10, 80, GEEZER_RELEASE_ORDER_DATE);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    const GeezerListing *artist = geezer_controller_listing(controller);
    g_assert_cmpint(artist->release_order, ==, GEEZER_RELEASE_ORDER_DATE);
    g_assert_cmpuint(release_order_calls(&fixture, GEEZER_RELEASE_ORDER_DATE), ==, 3);
    g_assert_cmpuint(artist->releases_length, ==, 62);
    g_assert_nonnull(artist->release_cursor);
    g_assert_true(artist->releases_failed);
    g_assert_nonnull(artist->notice);
    gchar *cursor = g_strdup(artist->release_cursor);
    geezer_controller_load_more_releases(controller);
    WAIT_UNTIL(!geezer_controller_loading_continuation(controller));
    g_assert_cmpuint(fixture.errors, ==, 1);
    g_assert_cmpuint(release_offset(&fixture), ==, 62);
    g_assert_cmpstr(artist->release_cursor, ==, cursor);
    g_assert_cmpuint(artist->releases_length, ==, 62);
    fixture.errors = 0;
    g_mutex_lock(&fixture.mutex); fixture.fail_release_offset = 0; g_mutex_unlock(&fixture.mutex);
    geezer_controller_load_more_releases(controller);
    WAIT_UNTIL(!geezer_controller_loading_continuation(controller));
    g_assert_cmpuint(release_order_calls(&fixture, GEEZER_RELEASE_ORDER_DATE), ==, 5);
    g_assert_cmpuint(release_offset(&fixture), ==, 62);
    g_assert_cmpuint(artist->releases_length, ==, 112);
    /* DATE is supplied newest first, including across the retried boundary. */
    g_assert_cmpstr(artist->releases[0].path, ==, "/album/212");
    g_assert_cmpstr(artist->releases[62].path, ==, "/album/150");
    g_assert_cmpstr(artist->release_cursor, !=, cursor);
    g_assert_false(artist->releases_failed);
    g_assert_null(artist->notice);
    g_free(cursor);

    /* Refresh the current artist in its active order, but do not leak that
     * order into a new destination. */
    browse(&fixture, "/artist/77", FALSE);
    g_assert_cmpuint(release_order_calls(&fixture, GEEZER_RELEASE_ORDER_DATE), ==, 6);
    g_assert_cmpuint(release_offset(&fixture), ==, 0);
    browse(&fixture, "/artist/78", FALSE);
    g_assert_cmpint(artist->release_order, ==, GEEZER_RELEASE_ORDER_RANK);
    geezer_controller_restore_ordered(controller, "/artist/77", 10, 80, GEEZER_RELEASE_ORDER_ALPHA);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    g_assert_cmpint(artist->release_order, ==, GEEZER_RELEASE_ORDER_ALPHA);
    g_assert_cmpuint(release_order_calls(&fixture, GEEZER_RELEASE_ORDER_ALPHA), ==, 3);
    g_assert_cmpuint(artist->releases_length, ==, 80);
    g_assert_cmpstr(artist->releases[0].path, ==, "/album/89");
    g_assert_cmpstr(artist->releases[79].path, ==, "/album/168");
    geezer_controller_load_more_releases(controller);
    WAIT_UNTIL(!geezer_controller_loading_continuation(controller));
    g_assert_cmpuint(release_offset(&fixture), ==, 80);
    finish_discography(controller);
    g_assert_cmpuint(artist->releases_length, ==, 125);
    g_assert_cmpstr(artist->releases[124].path, ==, "/album/88");
    geezer_controller_restore_ordered(controller, "/artist/77", 10, 12, GEEZER_RELEASE_ORDER_RANK);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    g_assert_cmpint(artist->release_order, ==, GEEZER_RELEASE_ORDER_RANK);
    g_assert_cmpuint(release_order_calls(&fixture, GEEZER_RELEASE_ORDER_RANK), ==, 2);

    /* Both history destinations name this artist. The slow restore has
     * already loaded a DATE prefix, but only the newer ALPHA may publish. */
    guint changes = fixture.listing_changes;
    guint held = gate_add(&fixture, "releases:77:studio:12");
    geezer_controller_restore_ordered(controller, "/artist/77", 10, 80, GEEZER_RELEASE_ORDER_DATE);
    WAIT_UNTIL(gate_entered(&fixture, held));
    geezer_controller_restore_ordered(controller, "/artist/77", 10, 42, GEEZER_RELEASE_ORDER_ALPHA);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    gate_release(&fixture, held);
    WAIT_UNTIL(read_admitted(controller, GEEZER_TEST_READ_PAGE) == 0);
    g_assert_cmpuint(fixture.listing_changes, ==, changes + 1);
    g_assert_cmpint(artist->release_order, ==, GEEZER_RELEASE_ORDER_ALPHA);
    g_assert_cmpuint(artist->releases_length, ==, 42);
    g_assert_cmpstr(artist->releases[41].path, ==, "/album/130");
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_discography_other_cursor(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    g_mutex_lock(&fixture.mutex);
    fixture.release_total = 125; fixture.mixed_releases = TRUE;
    g_mutex_unlock(&fixture.mutex);
    /* Stop exactly at the end of the five named sections. The unrestricted
     * connection starts from scratch, not at the artist's 123 visible rows. */
    geezer_controller_restore_ordered(controller, "/artist/77", 10, 123, GEEZER_RELEASE_ORDER_RANK);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    const GeezerListing *artist = geezer_controller_listing(controller);
    g_assert_cmpuint(artist->releases_length, ==, 123);
    g_autofree gchar *before = g_strdup(artist->release_cursor);
    g_assert_nonnull(before);
    guint listing_changes = fixture.listing_changes, changes = fixture.changes;
    geezer_controller_load_more_releases(controller);
    WAIT_UNTIL(!geezer_controller_loading_continuation(controller));
    g_assert_cmpuint(artist->releases_length, ==, 123);
    g_assert_cmpstr(artist->release_cursor, !=, before);
    g_autofree gchar *checkpoint = g_strdup(artist->release_cursor);
    g_assert_nonnull(checkpoint);
    g_mutex_lock(&fixture.mutex); fixture.release_error = TRUE; g_mutex_unlock(&fixture.mutex);
    geezer_controller_load_more_releases(controller);
    WAIT_UNTIL(!geezer_controller_loading_continuation(controller));
    g_assert_true(artist->releases_failed);
    g_assert_cmpuint(artist->releases_length, ==, 123);
    g_assert_cmpstr(artist->release_cursor, ==, checkpoint);
    g_assert_cmpuint(fixture.errors, ==, 1);
    g_mutex_lock(&fixture.mutex); fixture.release_error = FALSE; g_mutex_unlock(&fixture.mutex);
    geezer_controller_load_more_releases(controller);
    WAIT_UNTIL(!geezer_controller_loading_continuation(controller));
    g_assert_false(artist->releases_failed);
    g_assert_cmpuint(artist->releases_length, ==, 123);
    g_assert_cmpstr(artist->release_cursor, !=, checkpoint);
    finish_discography(controller);
    g_assert_cmpuint(artist->releases_length, ==, 125);
    assert_discography_entries(artist->releases, artist->releases_length, TRUE);
    g_assert_cmpuint(fixture.listing_changes, ==, listing_changes);
    g_assert_cmpuint(fixture.changes, ==, changes); /* Not a playback/queue update. */

    /* Restoring just one Other release must not make one request for each
     * of the 123 named releases repeated by the unfiltered connection. */
    guint calls = release_calls(&fixture);
    geezer_controller_restore_ordered(controller, "/artist/77", 10, 124, GEEZER_RELEASE_ORDER_RANK);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    g_assert_cmpuint(artist->releases_length, >=, 124);
    g_assert_cmpuint(artist->releases_length, <=, 125);
    assert_discography_entries(artist->releases, artist->releases_length, TRUE);
    g_assert_cmpuint(release_calls(&fixture) - calls, <=, 16);

    /* The restore worker must also follow zero-row pages, until exhaustion
     * if the newly loaded discography is shorter than the saved count. */
    geezer_controller_restore_ordered(controller, "/artist/77", 10, 175, GEEZER_RELEASE_ORDER_RANK);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    g_assert_cmpuint(artist->releases_length, ==, 125);
    assert_discography_entries(artist->releases, artist->releases_length, TRUE);
    g_assert_false(artist->releases_failed);
    g_assert_false(artist->releases_has_more);
    g_assert_null(artist->release_cursor);
    g_assert_cmpuint(fixture.errors, ==, 1);
    fixture_clear(&fixture);
}

static void test_artist_release_empty_page(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    g_mutex_lock(&fixture.mutex);
    fixture.inconsistent_release_page = TRUE;
    fixture.release_total = 125;
    g_mutex_unlock(&fixture.mutex);
    geezer_controller_restore_ordered(controller, "/artist/77", 10, 112, GEEZER_RELEASE_ORDER_RANK);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    const GeezerListing *artist = geezer_controller_listing(controller);
    g_assert_cmpuint(release_calls(&fixture), ==, 1); /* Restore must not retry a failed first page. */
    g_assert_cmpuint(artist->releases_length, ==, 0);
    g_assert_true(artist->releases_has_more);
    g_assert_true(artist->releases_failed);

    g_mutex_lock(&fixture.mutex); fixture.inconsistent_release_page = FALSE; g_mutex_unlock(&fixture.mutex);
    geezer_controller_load_more_releases(controller);
    WAIT_UNTIL(!geezer_controller_loading_continuation(controller));
    g_assert_cmpuint(release_offset(&fixture), ==, 0);
    g_assert_cmpuint(artist->releases_length, ==, 50);
    g_mutex_lock(&fixture.mutex); fixture.inconsistent_release_page = TRUE; g_mutex_unlock(&fixture.mutex);
    geezer_controller_load_more_releases(controller);
    WAIT_UNTIL(!geezer_controller_loading_continuation(controller));
    g_assert_cmpuint(fixture.errors, ==, 1);
    g_assert_cmpuint(release_calls(&fixture), ==, 3);
    g_assert_cmpuint(artist->releases_length, ==, 50);
    g_assert_true(artist->releases_has_more);
    g_assert_true(artist->releases_failed);
    g_mutex_lock(&fixture.mutex); fixture.inconsistent_release_page = FALSE; g_mutex_unlock(&fixture.mutex);
    geezer_controller_load_more_releases(controller);
    WAIT_UNTIL(!geezer_controller_loading_continuation(controller));
    g_assert_cmpuint(release_offset(&fixture), ==, 50);
    g_assert_cmpuint(artist->releases_length, ==, 100);
    g_assert_false(artist->releases_failed);
    assert_discography_entries(artist->releases, artist->releases_length, FALSE);
    fixture_clear(&fixture);
}

static void test_artist_release_limit(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    g_mutex_lock(&fixture.mutex);
    fixture.release_total = 10001; fixture.header_error = TRUE;
    g_mutex_unlock(&fixture.mutex);
    geezer_controller_restore_ordered(controller, "/artist/77", 10, 9999, GEEZER_RELEASE_ORDER_RANK);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    const GeezerListing *artist = geezer_controller_listing(controller);
    g_assert_cmpuint(artist->releases_length, ==, 9999);
    g_assert_true(artist->releases_has_more);
    g_autofree gchar *header_notice = g_strdup(artist->notice);
    g_assert_nonnull(header_notice);
    geezer_controller_load_more_releases(controller);
    WAIT_UNTIL(!geezer_controller_loading_continuation(controller));
    g_assert_cmpuint(release_offset(&fixture), ==, 9999);
    g_assert_cmpuint(artist->releases_length, ==, 10000);
    g_assert_false(artist->releases_has_more);
    g_assert_false(artist->releases_failed);
    g_assert_null(artist->release_cursor);
    g_assert_true(g_str_has_prefix(artist->notice, header_notice));
    g_assert_nonnull(strstr(artist->notice, "10,000"));
    guint calls = release_calls(&fixture);
    geezer_controller_load_more_releases(controller);
    g_assert_false(geezer_controller_loading_continuation(controller));
    g_assert_cmpuint(release_calls(&fixture), ==, calls);
    geezer_controller_set_release_order(controller, GEEZER_RELEASE_ORDER_ALPHA);
    WAIT_UNTIL(!geezer_controller_loading_continuation(controller));
    g_assert_cmpstr(artist->notice, ==, header_notice);
    g_assert_cmpuint(artist->releases_length, ==, 50);
    g_assert_true(artist->releases_has_more);

    /* 6,000 studio albums + 4,000 already-categorized rows on the broad
     * connection exhaust the service scan budget before the visible cap. */
    g_mutex_lock(&fixture.mutex); fixture.release_total = 6000; g_mutex_unlock(&fixture.mutex);
    calls = release_calls(&fixture);
    geezer_controller_restore_ordered(controller, "/artist/77", 10, G_MAXSIZE, GEEZER_RELEASE_ORDER_ALPHA);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    g_assert_cmpuint(artist->releases_length, ==, 6000);
    g_assert_false(artist->releases_has_more);
    g_assert_false(artist->releases_failed);
    g_assert_null(artist->release_cursor);
    g_assert_true(g_str_has_prefix(artist->notice, header_notice));
    g_assert_nonnull(strstr(artist->notice, "10,000"));
    /* 12 on landing, then at most 200 full-size pages and five section transitions. */
    g_assert_cmpuint(release_calls(&fixture) - calls, <=, 206);
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_related_artist_paging(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    f.similar_total = 263;
    f.similar_limit = 50;
    browse(&f, "/artist/77", FALSE);
    const GeezerListing *listing = geezer_controller_listing(c);
    browse(&f, listing->related_path, FALSE);
    g_assert_cmpstr(listing->title, ==, "Fixture artist 77 — Related artists");
    g_assert_cmpuint(listing->length, ==, 50);
    browse(&f, "/artist/77/related", TRUE);
    g_assert_cmpuint(listing->length, ==, 100);
    geezer_controller_set_page_find(c, TRUE);
    WAIT_UNTIL(!geezer_controller_finding_page(c));
    g_assert_cmpuint(listing->length, ==, 263);
    g_assert_cmpstr(listing->entries[262].play_path, ==, "/artist/1062/top");
    g_assert_false(listing->has_more);
    g_assert_null(geezer_controller_similar_artists(c));
    geezer_controller_restore_ordered(c, "/artist/77/related", 73, 0, GEEZER_RELEASE_ORDER_RANK);
    WAIT_UNTIL(!geezer_controller_browsing(c));
    g_assert_cmpuint(listing->length, ==, 73);
    g_assert_cmpstr(listing->entries[72].path, ==, "/artist/872");
    g_assert_true(listing->has_more);
    g_assert_cmpuint(f.errors, ==, 0);
    fixture_clear(&f);
}

static void test_artist_panes_lazy(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    f.release_total = 125;
    f.similar_total = 350;
    guint signals = 0;
    g_signal_connect(c, "artist-pane-changed", G_CALLBACK(count_change), &signals);
    geezer_controller_load_artist_pane(c, GEEZER_ARTIST_BIO, 0); /* Not an artist. */
    browse(&f, "https://www.deezer.com/en/artist/77/", FALSE);
    geezer_controller_load_artist_pane(c, GEEZER_ARTIST_MUSIC, 0);
    g_assert_cmpuint(f.bio_calls + f.similar_calls + signals, ==, 0);
    g_assert_null(geezer_controller_similar_artists(c));
    g_assert_null(geezer_controller_artist_bio(c));

    GeezerEntry *top = geezer_controller_listing(c)->entries;
    guint listing_changes = f.listing_changes, detail_calls = f.artist_detail_calls;
    guint releases = gate_add(&f, "releases:77:studio:12");
    guint first = gate_add(&f, "similar:0"), bio = gate_add(&f, "bio");
    geezer_controller_load_more_releases(c);
    WAIT_UNTIL(gate_entered(&f, releases));
    geezer_controller_load_artist_pane(c, GEEZER_ARTIST_SIMILAR, 0);
    WAIT_UNTIL(gate_entered(&f, first));
    geezer_controller_load_artist_pane(c, GEEZER_ARTIST_BIO, G_MAXSIZE);
    WAIT_UNTIL(gate_entered(&f, bio));
    for (guint i = 0; i < 12; ++i) {
        geezer_controller_load_artist_pane(c, GEEZER_ARTIST_MUSIC, 0);
        geezer_controller_load_artist_pane(c, GEEZER_ARTIST_SIMILAR, 60);
        geezer_controller_load_artist_pane(c, GEEZER_ARTIST_BIO, 0);
    }
    g_assert_cmpuint(signals, ==, 2);
    g_assert_true(geezer_controller_artist_pane_loading(c, GEEZER_ARTIST_SIMILAR));
    g_assert_true(geezer_controller_artist_pane_loading(c, GEEZER_ARTIST_BIO));
    gate_release(&f, first);
    WAIT_UNTIL(!geezer_controller_artist_pane_loading(c, GEEZER_ARTIST_SIMILAR));
    const GeezerListing *similar = geezer_controller_similar_artists(c);
    g_assert_nonnull(similar);
    g_assert_cmpuint(similar->length, ==, 60);
    g_assert_true(similar->has_more);
    g_assert_cmpuint(f.similar_calls, ==, 3);
    geezer_controller_load_artist_pane(c, GEEZER_ARTIST_SIMILAR, G_MAXSIZE);
    WAIT_UNTIL(!geezer_controller_artist_pane_loading(c, GEEZER_ARTIST_SIMILAR));
    similar = geezer_controller_similar_artists(c);
    g_assert_cmpuint(similar->length, ==, 250);
    g_assert_false(similar->has_more);
    for (guint i = 0; i < similar->length; ++i) {
        g_autofree gchar *path = g_strdup_printf("/artist/%u", 800 + i);
        g_assert_cmpstr(similar->entries[i].path, ==, path);
    }
    gate_release(&f, bio);
    WAIT_UNTIL(!geezer_controller_artist_pane_loading(c, GEEZER_ARTIST_BIO));
    g_assert_cmpstr(geezer_controller_artist_bio(c), ==, "Biography 1");
    guint done = signals;
    geezer_controller_load_artist_pane(c, GEEZER_ARTIST_BIO, 25);
    geezer_controller_load_artist_pane(c, GEEZER_ARTIST_SIMILAR, G_MAXSIZE);
    g_assert_cmpuint(signals, ==, done);
    g_assert_true(geezer_controller_loading_continuation(c));
    gate_release(&f, releases);
    WAIT_UNTIL(!geezer_controller_loading_continuation(c));
    g_assert_cmpuint(geezer_controller_listing(c)->releases_length, ==, 62);
    g_assert_true(geezer_controller_listing(c)->entries == top);
    g_assert_cmpuint(f.listing_changes, ==, listing_changes);
    g_assert_cmpuint(f.artist_detail_calls, ==, detail_calls);

    /* The destination itself aliases the pane that navigation invalidates. */
    geezer_controller_browse(c, similar->entries[0].path, FALSE);
    g_assert_null(geezer_controller_similar_artists(c));
    g_assert_null(geezer_controller_artist_bio(c));
    WAIT_UNTIL(!geezer_controller_browsing(c));
    g_assert_cmpstr(geezer_controller_path(c), ==, "/artist/800");
    fixture_clear(&f);
}

static void test_artist_panes_retry(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    f.similar_total = 31;
    f.fail_similar_continuation = f.bio_error = f.empty_bio = TRUE;
    browse(&f, "/artist/77", FALSE);
    geezer_controller_load_artist_pane(c, GEEZER_ARTIST_SIMILAR, 50);
    WAIT_UNTIL(geezer_controller_artist_pane_failed(c, GEEZER_ARTIST_SIMILAR));
    const GeezerListing *prefix = geezer_controller_similar_artists(c);
    g_assert_nonnull(prefix);
    g_assert_cmpuint(prefix->length, ==, 25);
    g_assert_true(prefix->has_more);
    g_assert_false(geezer_controller_artist_pane_loading(c, GEEZER_ARTIST_SIMILAR));
    geezer_controller_load_artist_pane(c, GEEZER_ARTIST_BIO, 0);
    WAIT_UNTIL(geezer_controller_artist_pane_failed(c, GEEZER_ARTIST_BIO));
    g_assert_null(geezer_controller_artist_bio(c));

    f.fail_similar_continuation = f.bio_error = FALSE;
    geezer_controller_load_artist_pane(c, GEEZER_ARTIST_BIO, 0);
    g_assert_false(geezer_controller_artist_pane_failed(c, GEEZER_ARTIST_BIO));
    WAIT_UNTIL(!geezer_controller_artist_pane_loading(c, GEEZER_ARTIST_BIO));
    g_assert_cmpstr(geezer_controller_artist_bio(c), ==, "");
    geezer_controller_load_artist_pane(c, GEEZER_ARTIST_BIO, 0);
    g_assert_false(geezer_controller_artist_pane_loading(c, GEEZER_ARTIST_BIO));
    g_assert_cmpuint(f.bio_calls, ==, 2);
    g_assert_cmpuint(f.similar_calls, ==, 2);
    g_assert_true(geezer_controller_artist_pane_failed(c, GEEZER_ARTIST_SIMILAR));
    geezer_controller_load_artist_pane(c, GEEZER_ARTIST_SIMILAR, 25);
    g_assert_false(geezer_controller_artist_pane_failed(c, GEEZER_ARTIST_SIMILAR));
    WAIT_UNTIL(!geezer_controller_artist_pane_loading(c, GEEZER_ARTIST_SIMILAR));
    prefix = geezer_controller_similar_artists(c);
    g_assert_cmpuint(prefix->length, ==, 31);
    g_assert_false(prefix->has_more);
    g_assert_cmpstr(prefix->entries[30].path, ==, "/artist/830");
    g_assert_cmpuint(f.similar_calls, ==, 3);
    browse(&f, "/artist/88", FALSE);
    f.short_similar_pages = TRUE;
    geezer_controller_load_artist_pane(c, GEEZER_ARTIST_SIMILAR, G_MAXSIZE);
    WAIT_UNTIL(!geezer_controller_artist_pane_loading(c, GEEZER_ARTIST_SIMILAR));
    prefix = geezer_controller_similar_artists(c);
    g_assert_cmpuint(prefix->length, ==, 10);
    g_assert_true(prefix->has_more);
    geezer_controller_load_artist_pane(c, GEEZER_ARTIST_SIMILAR, 10);
    g_assert_false(geezer_controller_artist_pane_loading(c, GEEZER_ARTIST_SIMILAR));
    geezer_controller_load_artist_pane(c, GEEZER_ARTIST_SIMILAR, 12);
    WAIT_UNTIL(!geezer_controller_artist_pane_loading(c, GEEZER_ARTIST_SIMILAR));
    g_assert_cmpuint(geezer_controller_similar_artists(c)->length, ==, 12);
    f.similar_total = 0;
    browse(&f, "/artist/88", FALSE);
    geezer_controller_load_artist_pane(c, GEEZER_ARTIST_SIMILAR, 25);
    WAIT_UNTIL(!geezer_controller_artist_pane_loading(c, GEEZER_ARTIST_SIMILAR));
    prefix = geezer_controller_similar_artists(c);
    g_assert_nonnull(prefix);
    g_assert_cmpuint(prefix->length, ==, 0);
    g_assert_false(prefix->has_more);
    geezer_controller_load_artist_pane(c, GEEZER_ARTIST_SIMILAR, 50);
    g_assert_false(geezer_controller_artist_pane_loading(c, GEEZER_ARTIST_SIMILAR));
    g_assert_cmpuint(f.errors, ==, 0);
    fixture_clear(&f);
}

static void test_artist_panes_stale(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    guint signals = 0;
    g_signal_connect(c, "artist-pane-changed", G_CALLBACK(count_change), &signals);
    guint first = gate_add(&f, "bio"), second = gate_add(&f, "bio"), latest = gate_add(&f, "bio");
    browse(&f, "/artist/77", FALSE);
    geezer_controller_load_artist_pane(c, GEEZER_ARTIST_BIO, 0);
    WAIT_UNTIL(gate_entered(&f, first));
    browse(&f, "/artist/77", FALSE);
    geezer_controller_load_artist_pane(c, GEEZER_ARTIST_BIO, 0);
    WAIT_UNTIL(gate_entered(&f, second));
    /* Both admitted transports ignore cancellation. Visits can replace only
     * the pending request; the other pane and ordinary page lane still work. */
    for (guint i = 0; i < 5; ++i) {
        browse(&f, i % 2 ? "/artist/88" : "/artist/77", FALSE);
        geezer_controller_load_artist_pane(c, GEEZER_ARTIST_BIO, 0);
    }
    geezer_controller_load_artist_pane(c, GEEZER_ARTIST_SIMILAR, 25);
    WAIT_UNTIL(!geezer_controller_artist_pane_loading(c, GEEZER_ARTIST_SIMILAR));
    g_assert_cmpuint(f.bio_calls, ==, 2);
    g_assert_false(gate_entered(&f, latest));
    guint busy = signals;
    gate_release(&f, first);
    /* Let the transport return, but do not dispatch delivery: the pending
     * replacement may enter only when the main context releases the slot. */
    g_mutex_lock(&f.mutex);
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while (f.in_transport != 1 && g_cond_wait_until(&f.condition, &f.mutex, deadline)) {}
    g_assert_cmpuint(f.in_transport, ==, 1);
    g_assert_false(f.gates[latest].entered);
    g_mutex_unlock(&f.mutex);
    WAIT_UNTIL(gate_entered(&f, latest));
    g_assert_cmpuint(signals, ==, busy);
    g_assert_null(geezer_controller_artist_bio(c));
    g_assert_true(geezer_controller_artist_pane_loading(c, GEEZER_ARTIST_BIO));
    g_assert_false(geezer_controller_artist_pane_failed(c, GEEZER_ARTIST_BIO));
    gate_release(&f, latest);
    WAIT_UNTIL(!geezer_controller_artist_pane_loading(c, GEEZER_ARTIST_BIO));
    g_assert_cmpstr(geezer_controller_artist_bio(c), ==, "Biography 3");
    GeezerConfig logged_out = {0};
    geezer_controller_set_account(c, &logged_out);
    g_assert_null(geezer_controller_artist_bio(c));
    g_assert_null(geezer_controller_similar_artists(c));
    gate_release(&f, second);
    guint done = signals;
    fixture_clear(&f); /* Waits for every delivery, including after shutdown. */
    g_assert_cmpuint(signals, ==, done);
}

static void test_artist_find_pages(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    f.similar_total = 350;
    browse(&f, "/artist/77", FALSE);
    GeezerArtistPane pane = GEEZER_ARTIST_SIMILAR;
    geezer_controller_set_artist_find(c, GEEZER_ARTIST_FEATURED, TRUE);
    g_assert_false(geezer_controller_artist_pane_loading(c, GEEZER_ARTIST_FEATURED));
    guint first = gate_add(&f, "similar:0");
    geezer_controller_load_artist_pane(c, pane, 0);
    WAIT_UNTIL(gate_entered(&f, first));
    geezer_controller_set_artist_find(c, pane, TRUE);
    geezer_controller_set_artist_find(c, pane, FALSE);
    g_assert_true(geezer_controller_artist_pane_loading(c, pane));
    gate_release(&f, first);
    WAIT_UNTIL(!geezer_controller_artist_pane_loading(c, pane));
    const GeezerListing *cards = geezer_controller_similar_artists(c);
    g_assert_cmpuint(cards->length, ==, 25);
    f.short_similar_pages = TRUE;
    geezer_controller_set_artist_find(c, pane, TRUE);
    geezer_controller_set_artist_find(c, pane, TRUE);
    WAIT_UNTIL(!geezer_controller_artist_pane_loading(c, pane));
    g_assert_cmpuint(cards->length, ==, 30);
    g_assert_cmpuint(f.similar_calls, ==, 6);
    f.short_similar_pages = FALSE;
    guint late = gate_add(&f, "similar:30");
    geezer_controller_set_artist_find(c, pane, TRUE);
    WAIT_UNTIL(gate_entered(&f, late));
    geezer_controller_set_artist_find(c, pane, FALSE);
    geezer_controller_load_artist_pane(c, pane, 31);
    WAIT_UNTIL(!geezer_controller_artist_pane_loading(c, pane));
    g_assert_cmpuint(cards->length, ==, 31);
    gate_release(&f, late);
    geezer_controller_set_artist_find(c, pane, TRUE);
    WAIT_UNTIL(!geezer_controller_artist_pane_loading(c, pane));
    g_assert_cmpuint(cards->length, ==, 156);
    geezer_controller_set_artist_find(c, pane, TRUE);
    WAIT_UNTIL(!geezer_controller_artist_pane_loading(c, pane));
    g_assert_cmpuint(cards->length, ==, 250);
    g_assert_false(cards->has_more);
    g_assert_nonnull(cards->notice);
    g_assert_cmpstr(cards->entries[249].path, ==, "/artist/1049");

    pane = GEEZER_ARTIST_FEATURED;
    geezer_controller_load_artist_pane(c, pane, 0);
    WAIT_UNTIL(!geezer_controller_artist_pane_loading(c, pane));
    cards = geezer_controller_featured_releases(c);
    g_autofree gchar *cursor = g_strdup(cards->release_cursor);
    late = gate_add(&f, "featured:77:RANK:second");
    geezer_controller_set_artist_find(c, pane, TRUE);
    WAIT_UNTIL(gate_entered(&f, late));
    geezer_controller_set_artist_find(c, pane, FALSE);
    g_assert_false(geezer_controller_artist_pane_loading(c, pane));
    gate_release(&f, late);
    g_mutex_lock(&f.mutex); f.featured_error = TRUE; g_mutex_unlock(&f.mutex);
    geezer_controller_set_artist_find(c, pane, TRUE);
    WAIT_UNTIL(geezer_controller_artist_pane_failed(c, pane));
    g_assert_cmpstr(cards->release_cursor, ==, cursor);
    f.featured_error = FALSE;
    geezer_controller_set_artist_find(c, pane, TRUE);
    WAIT_UNTIL(!geezer_controller_artist_pane_loading(c, pane));
    /* The middle page advances only the cursor; Find must continue past it. */
    g_assert_false(cards->has_more);
    g_assert_cmpstr(cards->entries[cards->length - 1].path, ==, "/album/803");
    g_assert_cmpuint(f.featured_calls, ==, 5);
    g_assert_cmpuint(f.errors, ==, 0);
    fixture_clear(&f);
}

static void test_featured_paging(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    GeezerArtistPane pane = GEEZER_ARTIST_FEATURED;
    f.release_total = 125;
    browse(&f, "https://www.deezer.com/en/artist/77/", FALSE);
    g_assert_null(geezer_controller_featured_releases(c));
    g_assert_cmpuint(f.featured_calls, ==, 0);
    const GeezerListing *main = geezer_controller_listing(c);
    GeezerEntry *top = main->entries;
    guint listing_changes = f.listing_changes, pane_changes = 0;
    g_signal_connect(c, "artist-pane-changed", G_CALLBACK(count_change), &pane_changes);
    guint main_gate = gate_add(&f, "releases:77:studio:12"), first = gate_add(&f, "featured:77:RANK:first");
    geezer_controller_load_more_releases(c);
    WAIT_UNTIL(gate_entered(&f, main_gate));
    geezer_controller_load_artist_pane(c, pane, 0);
    WAIT_UNTIL(gate_entered(&f, first));
    geezer_controller_load_artist_pane(c, pane, G_MAXSIZE);
    gate_release(&f, first);
    WAIT_UNTIL(!geezer_controller_artist_pane_loading(c, pane));
    const GeezerListing *cards = geezer_controller_featured_releases(c);
    g_assert_nonnull(cards);
    g_assert_cmpuint(cards->length, ==, 3);
    g_assert_cmpstr(cards->entries[0].path, ==, "/album/801");
    g_assert_cmpstr(cards->entries[1].path, ==, "/album/100");
    g_assert_cmpstr(cards->entries[2].path, ==, "/album/802");
    g_assert_true(cards->has_more);
    g_autofree gchar *checkpoint = g_strdup(cards->release_cursor);
    geezer_controller_load_artist_pane(c, pane, 0);
    geezer_controller_load_artist_pane(c, pane, 3);
    g_assert_false(geezer_controller_artist_pane_loading(c, pane));
    g_assert_cmpuint(f.featured_calls, ==, 1);

    f.featured_error = TRUE;
    geezer_controller_load_artist_pane(c, pane, 4);
    WAIT_UNTIL(geezer_controller_artist_pane_failed(c, pane));
    g_assert_cmpuint(cards->length, ==, 3);
    g_assert_cmpstr(cards->release_cursor, ==, checkpoint);
    f.featured_error = FALSE;
    guint retry = gate_add(&f, "featured:77:RANK:second");
    geezer_controller_load_artist_pane(c, pane, 0); /* Explicit Retry, not another first page. */
    WAIT_UNTIL(gate_entered(&f, retry));
    guint before_prune = pane_changes;
    gate_release(&f, main_gate);
    WAIT_UNTIL(!geezer_controller_loading_continuation(c));
    g_assert_cmpuint(pane_changes, ==, before_prune + 1);
    g_assert_cmpuint(cards->length, ==, 2);
    g_assert_cmpstr(cards->entries[1].path, ==, "/album/802");
    g_assert_cmpstr(cards->release_cursor, ==, checkpoint);
    gate_release(&f, retry);
    WAIT_UNTIL(!geezer_controller_artist_pane_loading(c, pane));
    g_assert_false(geezer_controller_artist_pane_failed(c, pane));
    g_assert_cmpuint(cards->length, ==, 2);
    g_assert_true(cards->has_more);
    g_assert_cmpstr(cards->release_cursor, !=, checkpoint);
    geezer_controller_load_artist_pane(c, pane, G_MAXSIZE);
    WAIT_UNTIL(!geezer_controller_artist_pane_loading(c, pane));
    g_assert_cmpuint(cards->length, ==, 3);
    g_assert_cmpstr(cards->entries[2].path, ==, "/album/803");
    g_assert_false(cards->has_more);
    g_assert_null(cards->release_cursor);
    geezer_controller_load_artist_pane(c, pane, G_MAXSIZE);
    g_assert_cmpuint(f.featured_calls, ==, 4);
    g_assert_cmpuint(f.listing_changes, ==, listing_changes);
    g_assert_true(main->entries == top);
    g_assert_cmpuint(main->releases_length, ==, 62);
    g_assert_false(main->releases_failed);
    g_assert_cmpuint(f.errors, ==, 0);

    browse(&f, "/artist/88", FALSE);
    g_assert_null(geezer_controller_featured_releases(c));
    f.featured_error = TRUE;
    geezer_controller_load_artist_pane(c, pane, 0);
    WAIT_UNTIL(geezer_controller_artist_pane_failed(c, pane));
    g_assert_null(geezer_controller_featured_releases(c));
    f.featured_error = FALSE;
    geezer_controller_load_artist_pane(c, pane, 0);
    WAIT_UNTIL(!geezer_controller_artist_pane_loading(c, pane));
    cards = geezer_controller_featured_releases(c);
    g_assert_nonnull(cards);
    g_assert_cmpuint(cards->length, ==, 0);
    g_assert_false(cards->has_more);
    geezer_controller_load_artist_pane(c, pane, 1);
    g_assert_false(geezer_controller_artist_pane_loading(c, pane));
    g_assert_cmpuint(f.featured_calls, ==, 6);
    fixture_clear(&f);
}

static void reopen_featured(GeezerController *c, guint *resets)
{
    if (geezer_controller_featured_releases(c) || geezer_controller_artist_pane_loading(c, GEEZER_ARTIST_FEATURED) ||
        geezer_controller_artist_pane_failed(c, GEEZER_ARTIST_FEATURED)) return;
    ++*resets;
    geezer_controller_load_artist_pane(c, GEEZER_ARTIST_FEATURED, 0);
}

static void test_featured_sort_stale(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    GeezerArtistPane pane = GEEZER_ARTIST_FEATURED;
    browse(&f, "/artist/77", FALSE);
    geezer_controller_set_release_order(c, GEEZER_RELEASE_ORDER_ALPHA);
    WAIT_UNTIL(!geezer_controller_loading_continuation(c));
    g_assert_cmpuint(f.featured_calls, ==, 0); /* Sorting a closed disclosure is free. */
    guint old = gate_add(&f, "featured:77:ALPHA:first"), date = gate_add(&f, "featured:77:RELEASE_DATE:first");
    guint latest = gate_add(&f, "featured:77:ALPHA:first");
    geezer_controller_load_artist_pane(c, pane, 0);
    WAIT_UNTIL(gate_entered(&f, old));
    guint resets = 0;
    gulong handler = g_signal_connect(c, "artist-pane-changed", G_CALLBACK(reopen_featured), &resets);
    geezer_controller_set_release_order(c, GEEZER_RELEASE_ORDER_DATE);
    WAIT_UNTIL(gate_entered(&f, date));
    geezer_controller_set_release_order(c, GEEZER_RELEASE_ORDER_ALPHA);
    g_assert_cmpuint(resets, ==, 2);
    g_assert_false(gate_entered(&f, latest));
    gate_release(&f, old);
    WAIT_UNTIL(gate_entered(&f, latest));
    g_assert_null(geezer_controller_featured_releases(c));
    g_assert_true(geezer_controller_artist_pane_loading(c, pane));
    gate_release(&f, latest);
    WAIT_UNTIL(!geezer_controller_artist_pane_loading(c, pane));
    const GeezerListing *result = geezer_controller_featured_releases(c);
    g_assert_nonnull(result);
    g_assert_cmpint(result->release_order, ==, GEEZER_RELEASE_ORDER_ALPHA);
    g_signal_handler_disconnect(c, handler);
    geezer_controller_set_release_order(c, GEEZER_RELEASE_ORDER_RANK);
    g_assert_null(geezer_controller_featured_releases(c));
    guint leaving = gate_add(&f, "featured:77:RANK:first");
    geezer_controller_load_artist_pane(c, pane, 0);
    WAIT_UNTIL(gate_entered(&f, leaving));
    browse(&f, "/artist/88", FALSE);
    g_assert_false(geezer_controller_artist_pane_loading(c, pane));
    guint signals = 0;
    g_signal_connect(c, "artist-pane-changed", G_CALLBACK(count_change), &signals);
    geezer_controller_load_artist_pane(c, pane, 0);
    gate_release(&f, leaving);
    WAIT_UNTIL(!geezer_controller_artist_pane_loading(c, pane));
    result = geezer_controller_featured_releases(c);
    g_assert_nonnull(result);
    g_assert_cmpuint(result->length, ==, 0);
    gate_release(&f, date);
    fixture_clear(&f);
    g_assert_cmpuint(signals, ==, 2); /* Only busy and delivery for artist 88. */
}

static void test_artist_panes_reset(void)
{
    for (guint quit = 0; quit < 2; ++quit) {
        Fixture f;
        fixture_init(&f, TRUE);
        GeezerController *c = f.controller;
        guint signals = 0;
        g_signal_connect(c, "artist-pane-changed", G_CALLBACK(count_change), &signals);
        browse(&f, "/artist/77", FALSE);
        guint bio = gate_add(&f, "bio"), similar = gate_add(&f, "similar:0");
        geezer_controller_load_artist_pane(c, GEEZER_ARTIST_BIO, 0);
        geezer_controller_load_artist_pane(c, GEEZER_ARTIST_SIMILAR, 25);
        guint featured = gate_add(&f, "featured:77:RANK:first");
        geezer_controller_load_artist_pane(c, GEEZER_ARTIST_FEATURED, 0);
        WAIT_UNTIL(gate_entered(&f, bio) && gate_entered(&f, similar) && gate_entered(&f, featured));
        if (quit) geezer_controller_shutdown(c);
        else geezer_controller_set_account(c, &(GeezerConfig){0});
        g_assert_false(geezer_controller_artist_pane_loading(c, GEEZER_ARTIST_BIO));
        g_assert_false(geezer_controller_artist_pane_loading(c, GEEZER_ARTIST_SIMILAR));
        g_assert_false(geezer_controller_artist_pane_loading(c, GEEZER_ARTIST_FEATURED));
        guint done = signals;
        geezer_controller_load_artist_pane(c, GEEZER_ARTIST_BIO, 0);
        fixture_clear(&f); /* Releases held transports and drains all callbacks. */
        g_assert_cmpuint(signals, ==, done);
    }
}

static void test_discography_shutdown(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    g_mutex_lock(&fixture.mutex); fixture.release_total = 125; g_mutex_unlock(&fixture.mutex);
    GeezerController *controller = fixture.controller;
    browse(&fixture, "/artist/77", FALSE);
    guint held = gate_add(&fixture, "releases:77:studio:12");
    geezer_controller_load_more_releases(controller);
    WAIT_UNTIL(gate_entered(&fixture, held));
    guint release_changes = fixture.release_changes;
    geezer_controller_shutdown(controller);
    g_assert_false(geezer_controller_loading_continuation(controller));
    gate_release(&fixture, held);
    WAIT_UNTIL(read_admitted(controller, GEEZER_TEST_READ_PAGE) == 0);
    g_assert_cmpuint(geezer_controller_listing(controller)->releases_length, ==, 12);
    g_assert_cmpuint(fixture.release_changes, ==, release_changes);
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_suggestions_isolation(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    track_paused(&fixture);
    browse(&fixture, "/playlist/12", FALSE);
    const GeezerListing *listing = geezer_controller_listing(controller);
    GeezerEntry *entries = listing->entries;
    guint changes = fixture.listing_changes;
    guint64 serial = geezer_controller_current(controller)->serial;
    guint64 revision = geezer_controller_queue_revision(controller);
    guint old = gate_add(&fixture, "search:old");
    geezer_controller_suggest(controller, " old ", GEEZER_SEARCH_ALL);
    WAIT_UNTIL(gate_entered(&fixture, old));
    g_assert_true(geezer_controller_suggesting(controller));
    geezer_controller_suggest(controller, "  café & music  ", GEEZER_SEARCH_ALL);
    WAIT_UNTIL(!geezer_controller_suggesting(controller));
    const GeezerListing *suggestions = geezer_controller_suggestions(controller);
    g_assert_true(suggestions->search_all);
    g_assert_cmpuint(suggestions->length, ==, 4);
    g_assert_cmpstr(geezer_controller_suggestion_query(controller), ==, "café & music");
    g_assert_cmpstr(suggestions->entries[0].title, ==, "Search café & music");
    g_assert_null(geezer_controller_suggestion_error(controller));
    g_assert_true(listing->entries == entries);
    g_assert_cmpuint(fixture.listing_changes, ==, changes);
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/playlist/12");
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PAUSED);
    g_mutex_lock(&fixture.mutex);
    g_assert_cmpuint(fixture.max_search_limit, ==, 2);
    g_mutex_unlock(&fixture.mutex);
    guint updates = fixture.suggestion_changes;
    gate_release(&fixture, old);
    pump(60);
    g_assert_cmpuint(fixture.suggestion_changes, ==, updates);
    g_assert_cmpstr(geezer_controller_suggestion_query(controller), ==, "café & music");
    guint requests = search_calls(&fixture);
    geezer_controller_suggest(controller, "café & music", GEEZER_SEARCH_ALL);
    pump(20);
    g_assert_cmpuint(search_calls(&fixture), ==, requests);
    /* The input aliases the suggestion model that navigation clears. */
    const gchar *artist = suggestions->entries[1].path;
    geezer_controller_browse(controller, artist, FALSE);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/artist/77");
    g_assert_cmpuint(suggestions->length, ==, 0);
    g_assert_null(geezer_controller_suggestion_query(controller));
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_suggestions_append(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    browse(&f, "/playlist/13", FALSE);
    guint held = gate_add(&f, "search:keep");
    geezer_controller_suggest(c, "keep", GEEZER_SEARCH_ALL);
    WAIT_UNTIL(gate_entered(&f, held));
    browse(&f, "/playlist/13", TRUE);
    g_assert_true(geezer_controller_suggesting(c));
    gate_release(&f, held);
    WAIT_UNTIL(!geezer_controller_suggesting(c));
    const GeezerListing *suggestions = geezer_controller_suggestions(c);
    g_assert_cmpuint(suggestions->length, ==, 4);
    guint changes = f.suggestion_changes;
    browse(&f, "/playlist/13", TRUE);
    g_assert_cmpuint(geezer_controller_listing(c)->length, ==, 125);
    g_assert_cmpuint(f.suggestion_changes, ==, changes);
    g_assert_cmpuint(suggestions->length, ==, 4);
    g_assert_cmpstr(geezer_controller_suggestion_query(c), ==, "keep");
    browse(&f, "/playlist/12", FALSE);
    g_assert_cmpuint(suggestions->length, ==, 0);
    g_assert_null(geezer_controller_suggestion_query(c));
    fixture_clear(&f);
}

static void test_suggestions_filters(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    track_paused(&fixture);
    browse(&fixture, "/playlist/12", FALSE);
    GeezerEntry *entries = geezer_controller_listing(controller)->entries;
    guint changes = fixture.listing_changes;
    guint64 serial = geezer_controller_current(controller)->serial;
    guint64 revision = geezer_controller_queue_revision(controller);
    const GeezerSearchFilter filters[] = {GEEZER_SEARCH_TRACK, GEEZER_SEARCH_ARTIST,
        GEEZER_SEARCH_ALBUM, GEEZER_SEARCH_PLAYLIST};
    const GeezerEntityKind kinds[] = {GEEZER_ENTITY_TRACK, GEEZER_ENTITY_ARTIST,
        GEEZER_ENTITY_ALBUM, GEEZER_ENTITY_PLAYLIST};
    for (guint i = 0; i < G_N_ELEMENTS(filters); ++i) {
        guint requests = search_calls(&fixture);
        /* An identical query with a different category must replace the old
         * suggestions and make only that category's bounded service request. */
        geezer_controller_suggest(controller, " full-context ", filters[i]);
        WAIT_UNTIL(!geezer_controller_suggesting(controller));
        const GeezerListing *suggestions = geezer_controller_suggestions(controller);
        g_assert_cmpuint(search_calls(&fixture), ==, requests + 1);
        g_assert_cmpint(geezer_controller_suggestion_filter(controller), ==, filters[i]);
        g_assert_cmpstr(geezer_controller_suggestion_query(controller), ==, "full-context");
        g_assert_false(suggestions->search_all);
        g_assert_cmpuint(suggestions->length, ==, i ? 1 : 8);
        for (gsize j = 0; j < suggestions->length; ++j)
            g_assert_cmpint(suggestions->entries[j].kind, ==, kinds[i]);
        guint updates = fixture.suggestion_changes;
        geezer_controller_suggest(controller, "full-context", filters[i]);
        pump(20);
        g_assert_cmpuint(search_calls(&fixture), ==, requests + 1);
        g_assert_cmpuint(fixture.suggestion_changes, ==, updates);
    }
    g_mutex_lock(&fixture.mutex);
    g_assert_cmpuint(fixture.max_search_limit, ==, 8);
    g_mutex_unlock(&fixture.mutex);

    guint requests = search_calls(&fixture);
    geezer_controller_suggest(controller, "full-context", GEEZER_SEARCH_ALL);
    WAIT_UNTIL(!geezer_controller_suggesting(controller));
    const GeezerListing *suggestions = geezer_controller_suggestions(controller);
    g_assert_cmpuint(search_calls(&fixture), ==, requests + 4);
    g_assert_cmpint(geezer_controller_suggestion_filter(controller), ==, GEEZER_SEARCH_ALL);
    g_assert_true(suggestions->search_all);
    g_assert_cmpuint(suggestions->length, ==, 5); /* Two tracks and one of each other kind. */
    g_assert_cmpint(suggestions->entries[1].kind, ==, GEEZER_ENTITY_TRACK);
    g_assert_cmpint(suggestions->entries[2].kind, ==, GEEZER_ENTITY_ARTIST);

    guint old = gate_add(&fixture, "search:same query");
    geezer_controller_suggest(controller, "same query", GEEZER_SEARCH_TRACK);
    WAIT_UNTIL(gate_entered(&fixture, old));
    geezer_controller_suggest(controller, "same query", GEEZER_SEARCH_ARTIST);
    WAIT_UNTIL(!geezer_controller_suggesting(controller));
    g_assert_cmpint(geezer_controller_suggestion_filter(controller), ==, GEEZER_SEARCH_ARTIST);
    g_assert_cmpuint(suggestions->length, ==, 1);
    g_assert_cmpint(suggestions->entries[0].kind, ==, GEEZER_ENTITY_ARTIST);
    guint updates = fixture.suggestion_changes;
    gate_release(&fixture, old);
    pump(60);
    g_assert_cmpuint(fixture.suggestion_changes, ==, updates);
    g_assert_cmpint(geezer_controller_suggestion_filter(controller), ==, GEEZER_SEARCH_ARTIST);
    g_assert_cmpint(suggestions->entries[0].kind, ==, GEEZER_ENTITY_ARTIST);

    requests = search_calls(&fixture);
    geezer_controller_suggest(controller, "same query", (GeezerSearchFilter)-1);
    geezer_controller_suggest(controller, "same query", GEEZER_SEARCH_COUNT);
    pump(20);
    g_assert_cmpuint(search_calls(&fixture), ==, requests);
    g_assert_false(geezer_controller_suggesting(controller));
    g_assert_null(geezer_controller_suggestion_query(controller));
    g_assert_cmpuint(suggestions->length, ==, 0);
    g_assert_true(geezer_controller_listing(controller)->entries == entries);
    g_assert_cmpuint(fixture.listing_changes, ==, changes);
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/playlist/12");
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PAUSED);
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_suggestions_errors_and_account(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    guint held = gate_add(&fixture, "search:account");
    geezer_controller_suggest(controller, "account", GEEZER_SEARCH_ALBUM);
    WAIT_UNTIL(gate_entered(&fixture, held));
    GeezerConfig empty = {0};
    geezer_config_init(&empty);
    geezer_controller_set_account(controller, &empty);
    geezer_config_clear(&empty);
    guint updates = fixture.suggestion_changes;
    gate_release(&fixture, held);
    pump(60);
    g_assert_false(geezer_controller_authenticated(controller));
    g_assert_false(geezer_controller_suggesting(controller));
    g_assert_cmpuint(geezer_controller_suggestions(controller)->length, ==, 0);
    g_assert_null(geezer_controller_suggestion_query(controller));
    g_assert_cmpuint(fixture.suggestion_changes, ==, updates);
    guint requests = search_calls(&fixture);
    geezer_controller_suggest(controller, "disconnected", GEEZER_SEARCH_ALL);
    pump(20);
    g_assert_cmpuint(search_calls(&fixture), ==, requests);

    GeezerConfig connected = {.arl=g_strdup(token), .quality=g_strdup("MP3_128")};
    geezer_controller_set_account(controller, &connected);
    geezer_config_clear(&connected);
    WAIT_UNTIL(geezer_controller_authenticated(controller) && !geezer_controller_browsing(controller));
    g_mutex_lock(&fixture.mutex); fixture.search_error = TRUE; g_mutex_unlock(&fixture.mutex);
    geezer_controller_suggest(controller, "unavailable", GEEZER_SEARCH_ALL);
    WAIT_UNTIL(!geezer_controller_suggesting(controller));
    g_assert_nonnull(geezer_controller_suggestion_error(controller));
    g_assert_null(strstr(geezer_controller_suggestion_error(controller), "CANARY"));
    g_assert_cmpuint(geezer_controller_suggestions(controller)->length, ==, 0);
    g_assert_cmpuint(fixture.errors, ==, 0);
    g_mutex_lock(&fixture.mutex); fixture.search_error = FALSE; g_mutex_unlock(&fixture.mutex);
    geezer_controller_suggest(controller, "unavailable", GEEZER_SEARCH_ALL);
    WAIT_UNTIL(!geezer_controller_suggesting(controller));
    g_assert_null(geezer_controller_suggestion_error(controller));
    g_assert_cmpuint(geezer_controller_suggestions(controller)->length, ==, 4);

    requests = search_calls(&fixture);
    const gchar *invalid[] = {"x", "", "  ", "bad\nquery", "\xff"};
    for (guint i = 0; i < G_N_ELEMENTS(invalid); ++i) {
        geezer_controller_suggest(controller, invalid[i], GEEZER_SEARCH_ALL);
        g_assert_false(geezer_controller_suggesting(controller));
        g_assert_cmpuint(geezer_controller_suggestions(controller)->length, ==, 0);
    }
    gchar *oversized = g_strnfill(257, 'a');
    geezer_controller_suggest(controller, oversized, GEEZER_SEARCH_ALL);
    g_free(oversized);
    pump(20);
    g_assert_cmpuint(search_calls(&fixture), ==, requests);
    g_assert_null(geezer_controller_suggestion_query(controller));
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_suggestions_shutdown(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    guint held = gate_add(&fixture, "search:shutdown");
    geezer_controller_suggest(controller, "shutdown", GEEZER_SEARCH_PLAYLIST);
    WAIT_UNTIL(gate_entered(&fixture, held));
    guint updates = fixture.suggestion_changes;
    geezer_controller_shutdown(controller);
    g_assert_false(geezer_controller_suggesting(controller));
    g_assert_null(geezer_controller_suggestion_query(controller));
    gate_release(&fixture, held);
    pump(60);
    g_assert_cmpuint(geezer_controller_suggestions(controller)->length, ==, 0);
    g_assert_cmpuint(fixture.suggestion_changes, ==, updates);
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_history_restore(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    track_paused(&fixture);
    guint64 serial = geezer_controller_current(controller)->serial;
    guint64 revision = geezer_controller_queue_revision(controller);
    guint changes = fixture.listing_changes;
    geezer_controller_restore_ordered(controller, "/playlist/13", 125, 0, GEEZER_RELEASE_ORDER_RANK);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    const GeezerListing *listing = geezer_controller_listing(controller);
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/playlist/13");
    g_assert_cmpuint(listing->length, ==, 125);
    g_assert_false(listing->has_more);
    g_assert_cmpuint(playlist_calls(&fixture, 13), ==, 3);
    g_assert_cmpuint(fixture.listing_changes, ==, changes + 1);
    g_assert_cmpstr(listing->entries[77].path, ==, "/track/500001");
    geezer_controller_restore_ordered(controller, "/playlist/13", 75, 0, GEEZER_RELEASE_ORDER_RANK);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    g_assert_cmpuint(listing->length, ==, 75);
    g_assert_true(listing->has_more);
    browse(&fixture, "/playlist/13", TRUE);
    g_assert_cmpuint(listing->length, ==, 125);
    g_assert_false(listing->has_more);

    g_mutex_lock(&fixture.mutex); fixture.release_total = 125; g_mutex_unlock(&fixture.mutex);
    geezer_controller_restore_ordered(controller, "/artist/77", 10, 112, GEEZER_RELEASE_ORDER_RANK);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    g_assert_cmpuint(listing->length, ==, 10);
    g_assert_cmpuint(listing->releases_length, ==, 112);
    g_assert_true(listing->releases_has_more);
    g_assert_false(listing->releases_failed);
    g_assert_cmpstr(listing->play_path, ==, "/artist/77/top");
    assert_discography_entries(listing->releases, listing->releases_length, FALSE);
    finish_discography(controller);
    g_assert_cmpuint(listing->releases_length, ==, 125);
    g_assert_false(listing->releases_has_more);

    /* Dynamic mixes get one new batch, never repeated requests to rebuild an
     * obsolete saved count from an earlier random batch. */
    guint mixes = mix_calls(&fixture);
    geezer_controller_restore_ordered(controller, "/radio/77", 10000, 0, GEEZER_RELEASE_ORDER_RANK);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    g_assert_cmpuint(mix_calls(&fixture), ==, mixes + 1);
    g_assert_cmpuint(listing->length, ==, 4);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PAUSED);
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_history_restore_partial_and_stale(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    g_mutex_lock(&fixture.mutex); fixture.fail_playlist_offset = 50; g_mutex_unlock(&fixture.mutex);
    geezer_controller_restore_ordered(controller, "/playlist/13", 125, 0, GEEZER_RELEASE_ORDER_RANK);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    const GeezerListing *listing = geezer_controller_listing(controller);
    g_assert_cmpuint(listing->length, ==, 50);
    g_assert_true(listing->has_more);
    g_assert_true(listing->more_failed);
    g_assert_nonnull(listing->notice);
    g_assert_nonnull(strstr(listing->notice, "Retry"));
    g_assert_null(strstr(listing->notice, "CANARY"));
    g_assert_cmpuint(fixture.errors, ==, 0);
    g_mutex_lock(&fixture.mutex); fixture.fail_playlist_offset = 0; g_mutex_unlock(&fixture.mutex);
    browse(&fixture, "/playlist/13", TRUE);
    g_assert_cmpuint(listing->length, ==, 100);
    g_assert_false(listing->more_failed);
    g_assert_null(listing->notice);

    g_mutex_lock(&fixture.mutex);
    fixture.release_total = 125; fixture.fail_release_offset = 12;
    g_mutex_unlock(&fixture.mutex);
    geezer_controller_restore_ordered(controller, "/artist/77", 10, 112, GEEZER_RELEASE_ORDER_RANK);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    g_assert_cmpuint(listing->releases_length, ==, 12);
    g_assert_true(listing->releases_has_more);
    g_assert_true(listing->releases_failed);
    g_assert_nonnull(listing->notice);
    g_mutex_lock(&fixture.mutex); fixture.fail_release_offset = 0; g_mutex_unlock(&fixture.mutex);
    geezer_controller_load_more_releases(controller);
    WAIT_UNTIL(!geezer_controller_loading_continuation(controller));
    g_assert_cmpuint(listing->releases_length, ==, 62);
    g_assert_false(listing->releases_failed);
    g_assert_null(listing->notice);

    guint held = gate_add(&fixture, "playlist:13");
    geezer_controller_restore_ordered(controller, "/playlist/13", 125, 0, GEEZER_RELEASE_ORDER_RANK);
    WAIT_UNTIL(gate_entered(&fixture, held));
    browse(&fixture, "/playlist/12", FALSE);
    guint changes = fixture.listing_changes;
    gate_release(&fixture, held);
    pump(60);
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/playlist/12");
    g_assert_cmpuint(listing->length, ==, 6);
    g_assert_cmpuint(fixture.listing_changes, ==, changes);

    /* Initial failure must not replace the current destination or its rows. */
    g_mutex_lock(&fixture.mutex); fixture.search_error = TRUE; g_mutex_unlock(&fixture.mutex);
    GeezerEntry *entries = listing->entries;
    geezer_controller_restore_ordered(controller, "/search/track?q=failed", 100, 0, GEEZER_RELEASE_ORDER_RANK);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    g_assert_cmpuint(fixture.errors, ==, 1);
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/playlist/12");
    g_assert_true(listing->entries == entries);
    g_assert_cmpuint(fixture.listing_changes, ==, changes);
    fixture.errors = 0;

    guint account = gate_add(&fixture, "releases:77:studio:12");
    geezer_controller_restore_ordered(controller, "/artist/77", 10, 112, GEEZER_RELEASE_ORDER_RANK);
    WAIT_UNTIL(gate_entered(&fixture, account));
    GeezerConfig empty = {0};
    geezer_config_init(&empty);
    geezer_controller_set_account(controller, &empty);
    geezer_config_clear(&empty);
    changes = fixture.listing_changes;
    gate_release(&fixture, account);
    pump(60);
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/");
    g_assert_cmpuint(listing->length, ==, 0);
    g_assert_cmpuint(listing->releases_length, ==, 0);
    g_assert_cmpuint(fixture.listing_changes, ==, changes);
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_album_snapshot_limit(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    g_mutex_lock(&f.mutex); f.collection_total = GEEZER_BROWSE_LIMIT + 1; g_mutex_unlock(&f.mutex);
    geezer_controller_restore_ordered(f.controller, "/album/13", 100, 0, GEEZER_RELEASE_ORDER_RANK);
    WAIT_UNTIL(!geezer_controller_browsing(f.controller));
    const GeezerListing *listing = geezer_controller_listing(f.controller);
    g_assert_cmpuint(listing->length, ==, GEEZER_BROWSE_LIMIT);
    g_assert_true(listing->has_more);
    g_assert_true(listing->local_snapshot);
    geezer_controller_set_page_find(f.controller, TRUE);
    g_assert_false(geezer_controller_loading_continuation(f.controller));
    g_assert_cmpint(g_atomic_int_get(&f.album_reads), ==, 1);
    g_assert_cmpint(g_atomic_int_get(&f.album_headers), ==, 1);
    g_assert_cmpuint(f.errors, ==, 0);
    fixture_clear(&f);
}

static void test_history_restore_limit(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    g_mutex_lock(&fixture.mutex); fixture.collection_total = 10050; g_mutex_unlock(&fixture.mutex);
    GeezerController *controller = fixture.controller;
    geezer_controller_restore_ordered(controller, "/playlist/13", G_MAXSIZE, G_MAXSIZE, GEEZER_RELEASE_ORDER_RANK);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    const GeezerListing *listing = geezer_controller_listing(controller);
    g_assert_cmpuint(listing->length, ==, 10000);
    g_assert_true(listing->has_more);
    g_assert_cmpuint(playlist_calls(&fixture, 13), ==, 200);
    g_assert_cmpuint(fixture.errors, ==, 0);

    /* A restored/short final page need not end on a multiple of 50. The next
     * ordinary Load More must use only the remaining capacity, not overshoot
     * the loaded-item limit with another full page. */
    geezer_controller_restore_ordered(controller, "/playlist/13", 9999, 0, GEEZER_RELEASE_ORDER_RANK);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    g_assert_cmpuint(listing->length, ==, 9999);
    geezer_controller_browse(controller, "/playlist/13", TRUE);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    g_assert_cmpuint(listing->length, ==, 10000);
    g_assert_true(listing->has_more);
    g_assert_cmpuint(fixture.errors, ==, 0);
    guint calls = playlist_calls(&fixture, 13);
    geezer_controller_browse(controller, "/playlist/13", TRUE);
    g_assert_cmpuint(playlist_calls(&fixture, 13), ==, calls);
    g_assert_cmpuint(listing->length, ==, 10000);
    g_assert_cmpuint(fixture.errors, ==, 1);
    fixture_clear(&fixture);
}

static void test_mixed_search_play_context(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    browse(&fixture, "/search/all?q=full-context", FALSE);
    const GeezerListing *listing = geezer_controller_listing(controller);
    g_assert_true(listing->search_all);
    g_assert_false(listing->playable);
    g_assert_cmpuint(listing->length, ==, 9);
    g_assert_cmpstr(listing->play_path, ==, "/search/track?q=full-context");
    geezer_controller_play_listing(controller, 6); /* First artist. */
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 0);
    g_assert_false(geezer_controller_loading(controller));
    geezer_controller_play_listing(controller, 4);
    geezer_controller_pause(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 125);
    GeezerQueueItem *item = geezer_controller_current(controller);
    g_assert_cmpstr(item->source_path, ==, "/search/track?q=full-context");
    g_assert_cmpstr(item->source_track_id, ==, "500001");
    g_assert_cmpuint(item->source_position, ==, 4);
    g_assert_cmpuint(item->source_occurrence, ==, 0);
    guint64 serial = item->serial, revision = geezer_controller_queue_revision(controller);
    geezer_controller_play_listing(controller, 4);
    ready(&fixture, GEEZER_PLAYER_PLAYING);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
    geezer_controller_play_listing(controller, 7); /* An album cannot replace the track context. */
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static GeezerQueueItem *queue_item(GeezerController *controller, guint position)
{
    GPtrArray *queue = geezer_controller_queue(controller);
    g_assert_cmpuint(position, <, queue->len);
    return g_ptr_array_index(queue, position);
}

static void capture_serials(GeezerController *controller, guint64 *serials, gsize count)
{
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, count);
    for (gsize i = 0; i < count; ++i) serials[i] = queue_item(controller, (guint)i)->serial;
}

static void assert_serials(GeezerController *controller, const guint64 *serials, gsize count)
{
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, count);
    for (gsize i = 0; i < count; ++i)
        g_assert_cmpuint(queue_item(controller, (guint)i)->serial, ==, serials[i]);
}

static void queue_path(Fixture *fixture, const gchar *path, GeezerQueueInsert mode)
{
    const gchar *paths[] = {path};
    g_assert_true(geezer_controller_queue_paths(fixture->controller, paths, G_N_ELEMENTS(paths), mode));
    WAIT_UNTIL(!geezer_controller_loading(fixture->controller));
    g_assert_cmpuint(fixture->errors, ==, 0);
}

typedef struct { guint64 id; gboolean success; guint queue_length; } BatchResult;
typedef struct { BatchResult entries[16]; guint count; } BatchResults;

static void batch_finished(GeezerController *controller, guint64 id, gboolean success,
                           BatchResults *results)
{
    g_assert_true(g_main_context_is_owner(g_main_context_default()));
    g_assert_cmpuint(id, !=, 0);
    g_assert_cmpuint(results->count, <, G_N_ELEMENTS(results->entries));
    for (guint i = 0; i < results->count; ++i)
        g_assert_cmpuint(results->entries[i].id, !=, id); /* Exactly once. */
    results->entries[results->count++] = (BatchResult){id, success,
        geezer_controller_queue(controller)->len};
}

static const BatchResult *batch_result(const BatchResults *results, guint64 id)
{
    for (guint i = 0; i < results->count; ++i)
        if (results->entries[i].id == id) return &results->entries[i];
    return NULL;
}

static void test_queue_track_batches(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    browse(&f, "/playlist/13", FALSE);
    guint positions[125];
    for (guint i = 0; i < G_N_ELEMENTS(positions); ++i) positions[i] = 124 - i;
    BatchResults results = {0};
    g_signal_connect(c, "queue-batch-finished", G_CALLBACK(batch_finished), &results);
    guint64 id;
    g_assert_true(geezer_controller_queue_listing_tracked(c, positions + 75, 50, GEEZER_QUEUE_NEXT, &id));
    WAIT_UNTIL(results.count == 1);
    g_assert_true(batch_result(&results, id)->success);
    g_assert_cmpint(g_atomic_int_get(&f.track_reads), ==, 1);
    g_assert_cmpint(g_atomic_int_get(&f.track_ids), ==, 50);
    g_assert_cmpuint(geezer_controller_queue(c)->len, ==, 50);
    geezer_controller_undo(c);
    g_assert_cmpuint(geezer_controller_queue(c)->len, ==, 0);

    browse(&f, "/playlist/13", TRUE);
    browse(&f, "/playlist/13", TRUE);
    guint held = gate_add(&f, "tracks:3");
    g_assert_true(geezer_controller_queue_listing_tracked(c, positions, 125, GEEZER_QUEUE_NEXT, &id));
    WAIT_UNTIL(gate_entered(&f, held));
    g_assert_cmpuint(geezer_controller_queue(c)->len, ==, 0);
    g_assert_cmpint(g_atomic_int_get(&f.track_ids), ==, 150);
    browse(&f, "/", FALSE);
    gate_release(&f, held);
    WAIT_UNTIL(results.count == 2);
    g_assert_true(batch_result(&results, id)->success);
    g_assert_cmpint(g_atomic_int_get(&f.track_reads), ==, 4);
    g_assert_cmpuint(geezer_controller_queue(c)->len, ==, 125);
    for (guint i = 0; i < G_N_ELEMENTS(positions); ++i) {
        GeezerQueueItem *item = queue_item(c, i);
        guint pos = positions[i];
        g_autofree gchar *expected = g_strdup_printf("%u", pos == 4 || pos == 77 ? 500001 : 600000 + pos);
        g_assert_cmpstr(item->source_track_id, ==, expected);
        g_assert_cmpstr(item->track->id, ==, expected);
        g_assert_cmpstr(item->source_path, ==, "/playlist/13");
        g_assert_cmpuint(item->source_position, ==, pos);
        g_assert_cmpuint(item->source_occurrence, ==, pos == 77);
    }
    g_assert_cmpuint(media_calls(&f), ==, 0);
    g_assert_cmpuint(f.errors, ==, 0);
    fixture_clear(&f);
}

static void test_queue_mixed_tracks(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    const gchar *paths[] = {"/track/17", "/track/919191", "/track/17", "/playlist/2", "/track/19", "/track/18"};
    g_assert_true(geezer_controller_queue_paths(c, paths, G_N_ELEMENTS(paths), GEEZER_QUEUE_NEXT));
    WAIT_UNTIL(!geezer_controller_loading(c));
    g_assert_cmpuint(f.errors, ==, 0);
    g_assert_cmpint(g_atomic_int_get(&f.track_reads), ==, 2);
    g_assert_cmpint(g_atomic_int_get(&f.track_ids), ==, 4);
    g_assert_cmpuint(playlist_calls(&f, 2), ==, 1);
    g_assert_cmpuint(geezer_controller_queue(c)->len, ==, 5);
    const guint kept[] = {0, 2, 3, 4, 5};
    for (guint i = 0; i < G_N_ELEMENTS(kept); ++i) {
        GeezerQueueItem *item = queue_item(c, i);
        g_assert_cmpstr(item->source_path, ==, paths[kept[i]]);
        g_assert_cmpuint(item->source_position, ==, 0);
        g_assert_cmpuint(item->source_occurrence, ==, 0);
        if (i != 2) {
            g_assert_cmpstr(item->source_track_id, ==, paths[kept[i]] + 7);
            g_assert_cmpstr(item->source_title, ==, "Resolved fixture");
        }
    }
    g_assert_true(queue_item(c, 0)->track != queue_item(c, 1)->track);
    g_assert_cmpuint(queue_item(c, 0)->serial, !=, queue_item(c, 1)->serial);
    fixture_clear(&f);
}

static void test_single_track_substitution(gconstpointer open)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    guint64 revision = geezer_controller_queue_revision(c);
    g_atomic_int_set(&f.bad_track_read, 1);
    const gchar *paths[] = {"/track/17"};
    if (open) g_assert_true(geezer_controller_open_uri(c, "https://www.deezer.com/track/17"));
    else g_assert_true(geezer_controller_queue_paths(c, paths, 1, GEEZER_QUEUE_NEXT));
    WAIT_UNTIL(!geezer_controller_loading(c));
    g_assert_cmpuint(geezer_controller_queue(c)->len, ==, 0);
    g_assert_cmpuint(geezer_controller_queue_revision(c), ==, revision);
    g_assert_cmpuint(f.errors, ==, 1);
    g_assert_cmpint(g_atomic_int_get(&f.track_reads), ==, 1);
    g_assert_cmpuint(media_calls(&f), ==, 0);
    fixture_clear(&f);
}

static void test_queue_track_batch_failure(gconstpointer data)
{
    gboolean cancel = GPOINTER_TO_INT(data);
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    browse(&f, "/playlist/13", FALSE);
    browse(&f, "/playlist/13", TRUE);
    guint positions[100];
    for (guint i = 0; i < G_N_ELEMENTS(positions); ++i) positions[i] = i;
    BatchResults results = {0};
    g_signal_connect(c, "queue-batch-finished", G_CALLBACK(batch_finished), &results);
    guint64 id, revision = geezer_controller_queue_revision(c);
    guint held = gate_add(&f, "tracks:2");
    if (!cancel) g_atomic_int_set(&f.bad_track_read, 2);
    g_assert_true(geezer_controller_queue_listing_tracked(c, positions, 100, GEEZER_QUEUE_NEXT, &id));
    WAIT_UNTIL(gate_entered(&f, held));
    if (cancel) geezer_controller_stop(c);
    gate_release(&f, held);
    WAIT_UNTIL(results.count == 1 && !read_admitted(c, GEEZER_TEST_READ_COLLECTION));
    g_assert_false(batch_result(&results, id)->success);
    g_assert_cmpuint(geezer_controller_queue_revision(c), ==, revision);
    g_assert_cmpuint(geezer_controller_queue(c)->len, ==, 0);
    g_assert_cmpuint(f.errors, ==, cancel ? 0 : 1);
    g_assert_cmpint(g_atomic_int_get(&f.track_reads), ==, 2);
    fixture_clear(&f);
}

static void test_queue_changed_playlist(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    track_paused(&f);
    guint64 serial = geezer_controller_current(c)->serial;
    guint64 revision = geezer_controller_queue_revision(c);
    BatchResults results = {0};
    g_signal_connect(c, "queue-batch-finished", G_CALLBACK(batch_finished), &results);
    const gchar *paths[] = {"/playlist/12", "/playlist/13"};
    guint64 id;
    gate_release(&f, gate_add(&f, "playlist:13"));
    guint second = gate_add(&f, "playlist:13");
    g_assert_true(geezer_controller_queue_paths_tracked(c, paths, G_N_ELEMENTS(paths), GEEZER_QUEUE_APPEND, &id));
    WAIT_UNTIL(gate_entered(&f, second));
    /* The playlist shrinks from 125 to 100 tracks between requests. */
    g_mutex_lock(&f.mutex);
    f.collection_total = 100;
    g_mutex_unlock(&f.mutex);
    gate_release(&f, second);
    WAIT_UNTIL(results.count == 1);
    g_assert_cmpuint(results.entries[0].id, ==, id);
    g_assert_false(results.entries[0].success);
    g_assert_cmpuint(results.entries[0].queue_length, ==, 1);
    g_assert_cmpuint(f.errors, ==, 1);
    g_assert_cmpuint(geezer_controller_queue_revision(c), ==, revision);
    g_assert_cmpuint(geezer_controller_current(c)->serial, ==, serial);
    fixture_clear(&f);
}

static void test_queue_tracked_outcomes(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    track_paused(&fixture);
    BatchResults results = {0};
    g_signal_connect(controller, "queue-batch-finished", G_CALLBACK(batch_finished), &results);
    queue_path(&fixture, "/playlist/1", GEEZER_QUEUE_APPEND);
    g_assert_cmpuint(results.count, ==, 0); /* Ordinary callers do not request tracking. */
    guint held = gate_add(&fixture, "playlist:2");
    guint later = gate_add(&fixture, "playlist:3");
    const gchar *first[] = {"/playlist/12", "/playlist/2"}, *second[] = {"/playlist/3"};
    guint64 a = 0, b = 0;
    g_assert_true(geezer_controller_queue_paths_tracked(controller, first, G_N_ELEMENTS(first),
        GEEZER_QUEUE_APPEND, &a));
    WAIT_UNTIL(gate_entered(&fixture, held));
    g_assert_true(geezer_controller_queue_paths_tracked(controller, second, 1, GEEZER_QUEUE_NEXT, &b));
    g_assert_cmpuint(a, >, 0);
    g_assert_cmpuint(b, >, a);
    g_assert_cmpuint(results.count, ==, 0); /* Accepted and partly collected is not committed. */
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 2);
    gate_release(&fixture, held);
    WAIT_UNTIL(gate_entered(&fixture, later));
    g_assert_cmpuint(results.count, ==, 1);
    g_assert_cmpuint(results.entries[0].id, ==, a);
    g_assert_true(results.entries[0].success);
    g_assert_cmpuint(results.entries[0].queue_length, ==, 9);
    gate_release(&fixture, later);
    WAIT_UNTIL(results.count == 2);
    g_assert_cmpuint(results.entries[1].id, ==, b);
    g_assert_true(results.entries[1].success);
    g_assert_cmpuint(results.entries[1].queue_length, ==, 10);

    g_mutex_lock(&fixture.mutex);
    fixture.fail_playlist_offset = 100;
    g_mutex_unlock(&fixture.mutex);
    const gchar *failed[] = {"/playlist/12", "/playlist/13"}, *empty[] = {"/playlist/63"};
    guint64 failed_id = 0, empty_id = 0;
    g_assert_true(geezer_controller_queue_paths_tracked(controller, failed, G_N_ELEMENTS(failed),
        GEEZER_QUEUE_APPEND, &failed_id));
    WAIT_UNTIL(results.count == 3);
    g_assert_cmpuint(results.entries[2].id, ==, failed_id);
    g_assert_false(results.entries[2].success);
    g_assert_cmpuint(results.entries[2].queue_length, ==, 10); /* The first path was not committed. */
    g_assert_cmpuint(fixture.errors, ==, 1);
    g_assert_true(geezer_controller_queue_paths_tracked(controller, empty, 1, GEEZER_QUEUE_NEXT, &empty_id));
    WAIT_UNTIL(results.count == 4);
    g_assert_cmpuint(results.entries[3].id, ==, empty_id);
    g_assert_false(results.entries[3].success);
    g_assert_cmpuint(results.entries[3].queue_length, ==, 10);
    g_assert_cmpuint(fixture.errors, ==, 2);
    guint64 rejected = G_MAXUINT64;
    g_assert_false(geezer_controller_queue_paths_tracked(controller, NULL, 1, GEEZER_QUEUE_APPEND, &rejected));
    g_assert_cmpuint(rejected, ==, 0);
    pump(10);
    g_assert_cmpuint(results.count, ==, 4); /* Synchronous rejection has no completion. */
    fixture_clear(&fixture);
}

typedef struct { guint64 trigger, submitted; } BatchFollowup;

static void batch_after_cancellation(GeezerController *controller, guint64 id, gboolean success,
                                     BatchFollowup *followup)
{
    if (id != followup->trigger) return;
    g_assert_false(success);
    g_assert_false(geezer_controller_loading(controller));
    const gchar *paths[] = {"/playlist/3"};
    g_assert_true(geezer_controller_queue_paths_tracked(controller, paths, 1,
        GEEZER_QUEUE_NEXT, &followup->submitted));
}

static void test_queue_tracked_cancellation(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    track_paused(&fixture);
    BatchResults results = {0};
    g_signal_connect(controller, "queue-batch-finished", G_CALLBACK(batch_finished), &results);
    guint held = gate_add(&fixture, "playlist:1");
    const gchar *first[] = {"/playlist/1"}, *second[] = {"/playlist/2"};
    guint64 a = 0, b = 0;
    g_assert_true(geezer_controller_queue_paths_tracked(controller, first, 1, GEEZER_QUEUE_APPEND, &a));
    WAIT_UNTIL(gate_entered(&fixture, held));
    g_assert_true(geezer_controller_queue_paths_tracked(controller, second, 1, GEEZER_QUEUE_NEXT, &b));
    BatchFollowup followup = {.trigger=b};
    g_signal_connect(controller, "queue-batch-finished", G_CALLBACK(batch_after_cancellation), &followup);
    geezer_controller_stop(controller);
    g_assert_cmpuint(results.count, ==, 0); /* No observer sees a half-finished Stop. */
    WAIT_UNTIL(batch_result(&results, b) && batch_result(&results, followup.submitted));
    g_assert_false(batch_result(&results, b)->success);
    g_assert_true(batch_result(&results, followup.submitted)->success);
    g_assert_cmpuint(followup.submitted, >, b);
    g_assert_cmpuint(playlist_calls(&fixture, 2), ==, 0);
    gate_release(&fixture, held);
    WAIT_UNTIL(batch_result(&results, a));
    g_assert_false(batch_result(&results, a)->success);
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 2);
    g_signal_handlers_disconnect_by_data(controller, &followup);

    /* Clearing upcoming entries while a replacement runs cancels only the
     * queued insertion; the replacement must still complete normally. */
    held = gate_add(&fixture, "playlist:4");
    geezer_controller_play_path(controller, "/playlist/4", FALSE);
    geezer_controller_pause(controller);
    WAIT_UNTIL(gate_entered(&fixture, held));
    const gchar *pending[] = {"/playlist/5"};
    guint64 pending_id = 0;
    g_assert_true(geezer_controller_queue_paths_tracked(controller, pending, 1, GEEZER_QUEUE_NEXT, &pending_id));
    geezer_controller_clear_upcoming(controller);
    WAIT_UNTIL(batch_result(&results, pending_id));
    g_assert_false(batch_result(&results, pending_id)->success);
    g_assert_true(geezer_controller_loading(controller));
    gate_release(&fixture, held);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    g_assert_cmpuint(playlist_calls(&fixture, 5), ==, 0);

    /* Both active and waiting old-account requests finish false, and their
     * IDs remain distinct from accepted work after the account reset. */
    held = gate_add(&fixture, "playlist:6");
    const gchar *old[] = {"/playlist/6"}, *waiting[] = {"/playlist/7"}, *fresh[] = {"/playlist/8"};
    guint64 old_id = 0, waiting_id = 0, fresh_id = 0;
    g_assert_true(geezer_controller_queue_paths_tracked(controller, old, 1, GEEZER_QUEUE_NEXT, &old_id));
    WAIT_UNTIL(gate_entered(&fixture, held));
    g_assert_true(geezer_controller_queue_paths_tracked(controller, waiting, 1, GEEZER_QUEUE_APPEND, &waiting_id));
    GeezerConfig replacement = {.arl=g_strdup(other_token), .quality=g_strdup("MP3_128")};
    geezer_controller_set_account(controller, &replacement);
    geezer_config_clear(&replacement);
    gate_release(&fixture, held);
    WAIT_UNTIL(batch_result(&results, old_id) && batch_result(&results, waiting_id) &&
        geezer_controller_authenticated(controller) && !geezer_controller_browsing(controller));
    g_assert_false(batch_result(&results, old_id)->success);
    g_assert_false(batch_result(&results, waiting_id)->success);
    g_assert_true(geezer_controller_queue_paths_tracked(controller, fresh, 1, GEEZER_QUEUE_NEXT, &fresh_id));
    WAIT_UNTIL(batch_result(&results, fresh_id));
    g_assert_true(batch_result(&results, fresh_id)->success);
    g_assert_cmpuint(fresh_id, >, waiting_id);
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 1);
    g_assert_cmpuint(playlist_calls(&fixture, 7), ==, 0);
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

typedef struct { guint64 pending, observed; } BatchSubmission;

static void cancel_during_submission(GeezerController *controller, BatchSubmission *request)
{
    if (!request->pending || request->observed) return;
    request->observed = request->pending;
    request->pending = 0;
    geezer_controller_stop(controller);
}

static void test_queue_tracked_submission_reentrancy(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    track_paused(&fixture);
    BatchResults results = {0};
    BatchSubmission request = {0};
    g_signal_connect(controller, "queue-batch-finished", G_CALLBACK(batch_finished), &results);
    g_signal_connect(controller, "changed", G_CALLBACK(cancel_during_submission), &request);
    const gchar *paths[] = {"/playlist/1"};
    g_assert_true(geezer_controller_queue_paths_tracked(controller, paths, 1,
        GEEZER_QUEUE_APPEND, &request.pending));
    g_assert_cmpuint(request.observed, >, 0); /* ID was visible before changed. */
    g_assert_cmpuint(request.pending, ==, 0); /* The API did not overwrite the observer. */
    WAIT_UNTIL(results.count == 1);
    g_assert_cmpuint(results.entries[0].id, ==, request.observed);
    g_assert_false(results.entries[0].success);
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 1);
    g_signal_handlers_disconnect_by_data(controller, &request);
    fixture_clear(&fixture);
}

static void test_queue_batch_order_and_inputs(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    track_paused(&fixture);
    GPtrArray *queue = geezer_controller_queue(controller);
    guint64 current = geezer_controller_current(controller)->serial;
    guint first = gate_add(&fixture, "playlist:12");
    guint last = gate_add(&fixture, "playlist:2");
    gchar *owned[] = {g_strdup("/playlist/12"), g_strdup("/playlist/2")};
    g_assert_true(geezer_controller_queue_paths(controller, (const gchar *const *)owned,
                                               G_N_ELEMENTS(owned), GEEZER_QUEUE_APPEND));
    for (guint i = 0; i < G_N_ELEMENTS(owned); ++i) g_free(owned[i]);
    WAIT_UNTIL(gate_entered(&fixture, first));
    const gchar *later[] = {"/playlist/3", "/playlist/4"};
    g_assert_true(geezer_controller_queue_paths(controller, later, G_N_ELEMENTS(later), GEEZER_QUEUE_APPEND));
    g_assert_false(geezer_controller_can_undo(controller));
    g_assert_cmpuint(queue->len, ==, 1);
    g_assert_cmpuint(playlist_calls(&fixture, 3), ==, 0);
    gate_release(&fixture, first);
    WAIT_UNTIL(gate_entered(&fixture, last));
    /* Collecting the first path must not expose half of an atomic batch. */
    g_assert_cmpuint(queue->len, ==, 1);
    g_assert_cmpuint(fixture.queue_edits, ==, 0);
    g_assert_cmpuint(playlist_calls(&fixture, 3), ==, 0);
    gate_release(&fixture, last);
    WAIT_UNTIL(!geezer_controller_loading(controller));
    g_assert_true(geezer_controller_queue(controller) == queue);
    g_assert_cmpuint(queue->len, ==, 10);
    static const gchar *ids[] = {"400001", "400002", "400001", "400003", "400001", "400004"};
    for (guint i = 0; i < G_N_ELEMENTS(ids); ++i) {
        GeezerQueueItem *item = queue_item(controller, i + 1);
        g_assert_cmpstr(item->source_path, ==, "/playlist/12");
        g_assert_cmpstr(item->source_track_id, ==, ids[i]);
        g_assert_cmpuint(item->source_position, ==, i);
    }
    g_assert_cmpuint(queue_item(controller, 5)->source_occurrence, ==, 2);
    g_assert_cmpstr(queue_item(controller, 7)->track->title, ==, "Playlist 2");
    g_assert_cmpstr(queue_item(controller, 8)->track->title, ==, "Playlist 3");
    g_assert_cmpstr(queue_item(controller, 9)->track->title, ==, "Playlist 4");
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, current);
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PAUSED);
    g_assert_cmpuint(media_calls(&fixture), ==, 1);
    g_assert_cmpuint(fixture.queue_edits, ==, 2);
    g_assert_true(geezer_controller_can_undo(controller));
    g_assert_cmpstr(fixture.last_edit, ==, "Added to Queue");
    geezer_controller_undo(controller);
    g_assert_true(geezer_controller_queue(controller) == queue);
    g_assert_cmpuint(queue->len, ==, 8); /* Only the last completed batch is undone. */
    g_assert_cmpstr(queue_item(controller, 7)->track->title, ==, "Playlist 2");
    g_assert_cmpuint(fixture.queue_edits, ==, 2);
    g_assert_false(geezer_controller_can_undo(controller));
    guint64 revision = geezer_controller_queue_revision(controller);
    geezer_controller_undo(controller);
    g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
    fixture_clear(&fixture);
}

typedef struct { gboolean submitted; } ReentrantQueue;

static void queue_from_edit(GeezerController *controller, const gchar *description,
                            ReentrantQueue *request)
{
    (void)description;
    if (request->submitted) return;
    request->submitted = TRUE;
    const gchar *paths[] = {"/playlist/3"};
    g_assert_true(geezer_controller_queue_paths(controller, paths, 1, GEEZER_QUEUE_APPEND));
}

static void test_queue_reentrant_fifo(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    track_paused(&fixture);
    guint64 current = geezer_controller_current(controller)->serial;
    guint first = gate_add(&fixture, "playlist:1");
    guint second = gate_add(&fixture, "playlist:2");
    ReentrantQueue request = {0};
    g_signal_connect(controller, "queue-edited", G_CALLBACK(queue_from_edit), &request);
    const gchar *a[] = {"/playlist/1"}, *b[] = {"/playlist/2"};
    g_assert_true(geezer_controller_queue_paths(controller, a, 1, GEEZER_QUEUE_APPEND));
    WAIT_UNTIL(gate_entered(&fixture, first));
    g_assert_true(geezer_controller_queue_paths(controller, b, 1, GEEZER_QUEUE_APPEND));
    gate_release(&fixture, first);
    WAIT_UNTIL(gate_entered(&fixture, second));
    /* A's completion emits synchronously before its queued successor starts.
     * A new C accepted by that signal must remain behind the older B. */
    g_assert_true(request.submitted);
    g_assert_cmpuint(playlist_calls(&fixture, 3), ==, 0);
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 2);
    g_assert_false(geezer_controller_can_undo(controller));
    gate_release(&fixture, second);
    WAIT_UNTIL(!geezer_controller_loading(controller));
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 4);
    for (guint i = 1; i <= 3; ++i) {
        gchar *title = g_strdup_printf("Playlist %u", i);
        g_assert_cmpstr(queue_item(controller, i)->track->title, ==, title);
        g_free(title);
    }
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, current);
    g_assert_cmpuint(fixture.queue_edits, ==, 3);
    g_assert_cmpuint(fixture.errors, ==, 0);
    g_signal_handlers_disconnect_by_data(controller, &request);
    fixture_clear(&fixture);
}

static void test_queue_next_order_and_state(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    track_paused(&fixture);
    queue_path(&fixture, "/playlist/12", GEEZER_QUEUE_APPEND);
    geezer_controller_set_shuffle(controller, TRUE);
    guint64 existing[7];
    capture_serials(controller, existing, G_N_ELEMENTS(existing));
    guint edits = fixture.queue_edits;
    guint held = gate_add(&fixture, "playlist:1");
    const gchar *first[] = {"/playlist/1", "/playlist/2"};
    const gchar *second[] = {"/playlist/3", "/playlist/4"};
    g_assert_true(geezer_controller_queue_paths(controller, first, G_N_ELEMENTS(first), GEEZER_QUEUE_NEXT));
    WAIT_UNTIL(gate_entered(&fixture, held));
    g_assert_true(geezer_controller_queue_paths(controller, second, G_N_ELEMENTS(second), GEEZER_QUEUE_NEXT));
    g_assert_cmpuint(playlist_calls(&fixture, 3), ==, 0);
    gate_release(&fixture, held);
    WAIT_UNTIL(!geezer_controller_loading(controller));
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 11);
    const gchar *titles[] = {"Playlist 3", "Playlist 4", "Playlist 1", "Playlist 2"};
    for (guint i = 0; i < G_N_ELEMENTS(titles); ++i)
        g_assert_cmpstr(queue_item(controller, i + 1)->track->title, ==, titles[i]);
    for (guint i = 1; i < G_N_ELEMENTS(existing); ++i)
        g_assert_cmpuint(queue_item(controller, i + 4)->serial, ==, existing[i]);
    g_assert_true(geezer_controller_shuffle(controller));
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, existing[0]);
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PAUSED);
    g_assert_cmpuint(media_calls(&fixture), ==, 1);
    g_assert_cmpuint(fixture.queue_edits, ==, edits + 2);
    guint64 first_serials[] = {queue_item(controller, 3)->serial, queue_item(controller, 4)->serial};
    geezer_controller_undo(controller);
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 9);
    g_assert_cmpuint(queue_item(controller, 1)->serial, ==, first_serials[0]);
    g_assert_cmpuint(queue_item(controller, 2)->serial, ==, first_serials[1]);
    for (guint i = 1; i < G_N_ELEMENTS(existing); ++i)
        g_assert_cmpuint(queue_item(controller, i + 2)->serial, ==, existing[i]);
    g_assert_cmpuint(fixture.queue_edits, ==, edits + 2);
    geezer_controller_stop(controller);
    queue_path(&fixture, "/playlist/5", GEEZER_QUEUE_NEXT);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, existing[0]);
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_STOPPED);
    g_assert_false(geezer_controller_active(controller));
    g_assert_cmpuint(media_calls(&fixture), ==, 1);
    g_assert_true(geezer_controller_can_undo(controller));
    geezer_controller_undo(controller);
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 9);
    fixture_clear(&fixture);
}

static void reset_during_removal(GeezerController *controller, gboolean *called)
{
    if (*called) return;
    *called = TRUE;
    geezer_controller_set_account(controller, &(GeezerConfig){0});
}

static void test_remove_current_account_reset(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    geezer_controller_play_path(controller, "/playlist/12", FALSE);
    geezer_controller_pause(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    g_assert_cmpuint(geezer_controller_queue(controller)->len, >, 1);
    gboolean called = FALSE;
    g_signal_connect(controller, "changed", G_CALLBACK(reset_during_removal), &called);
    geezer_controller_remove_serial(controller, geezer_controller_current(controller)->serial);
    g_assert_true(called);
    g_assert_false(geezer_controller_authenticated(controller));
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 0);
    g_assert_false(geezer_controller_active(controller));
    g_assert_false(geezer_controller_loading(controller));
    fixture_clear(&fixture);
}

static void queue_during_reset(GeezerPlayer *player, GeezerController **target)
{
    (void)player;
    GeezerController *controller = g_steal_pointer(target);
    if (!controller) return;
    g_assert_false(geezer_controller_can_switch(controller));
    const gchar *paths[] = {"/playlist/5"};
    guint64 id = 1;
    g_assert_false(geezer_controller_queue_paths_tracked(controller, paths, 1, GEEZER_QUEUE_APPEND, &id));
    g_assert_cmpuint(id, ==, 0);
    geezer_controller_play_path(controller, paths[0], FALSE);
    g_assert_false(geezer_controller_open_uri(controller, paths[0]));
}

static void test_queue_during_account_reset(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    /* Stop still notifies the player synchronously, but the controller waits
     * until the new account is complete before publishing its own changes. */
    GeezerPlayer *player = geezer_controller_player(controller);
    GeezerController *target = controller;
    gulong handler = g_signal_connect(player, "changed", G_CALLBACK(queue_during_reset), &target);
    geezer_controller_activate_account(controller, &(GeezerConfig){0}, NULL, NULL, 0);
    g_signal_handler_disconnect(player, handler);
    g_assert_null(target);
    WAIT_UNTIL(!read_admitted(controller, GEEZER_TEST_READ_COLLECTION));
    g_assert_false(geezer_controller_loading(controller));
    g_assert_cmpuint(playlist_calls(&fixture, 5), ==, 0);
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_queue_serial_edits_and_undo(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    browse(&fixture, "/playlist/12", FALSE);
    geezer_controller_play_listing(controller, 2);
    geezer_controller_pause(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    GeezerPlayer *player = geezer_controller_player(controller);
    geezer_controller_seek(controller, 2200000);
    WAIT_UNTIL(geezer_player_get_position(player) >= 2100000);
    GPtrArray *queue = geezer_controller_queue(controller);
    guint64 serials[6];
    capture_serials(controller, serials, G_N_ELEMENTS(serials));
    guint calls = media_calls(&fixture), edits = fixture.queue_edits;
    guint64 revision = geezer_controller_queue_revision(controller);
    g_assert_false(geezer_controller_move_serial(controller, serials[2], serials[3]));
    g_assert_false(geezer_controller_move_serial(controller, serials[0], 0));
    g_assert_false(geezer_controller_move_serial(controller, serials[3], serials[1]));
    g_assert_false(geezer_controller_move_serial(controller, G_MAXUINT64, 0));
    g_assert_false(geezer_controller_move_serial(controller, serials[3], serials[3]));
    g_assert_false(geezer_controller_move_serial(controller, serials[3], serials[4]));
    g_assert_false(geezer_controller_move_serial(controller, serials[5], 0));
    g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
    g_assert_true(geezer_controller_move_serial(controller, serials[5], serials[3]));
    guint64 reordered[] = {serials[0], serials[1], serials[2], serials[5], serials[3], serials[4]};
    assert_serials(controller, reordered, G_N_ELEMENTS(reordered));
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serials[2]);
    g_assert_cmpuint(queue_item(controller, 3)->source_position, ==, 5);
    g_assert_cmpstr(queue_item(controller, 3)->source_path, ==, "/playlist/12");
    g_assert_false(geezer_controller_move_serial(controller, serials[0], 0));
    g_assert_true(geezer_controller_can_undo(controller));
    geezer_controller_undo(controller);
    assert_serials(controller, serials, G_N_ELEMENTS(serials));
    g_assert_true(geezer_controller_queue(controller) == queue);
    g_assert_cmpuint(fixture.queue_edits, ==, edits + 1);

    const guint64 remove[] = {serials[3], serials[5], serials[3], G_MAXUINT64};
    geezer_controller_remove_serials(controller, remove, G_N_ELEMENTS(remove));
    guint64 remaining[] = {serials[0], serials[1], serials[2], serials[4]};
    assert_serials(controller, remaining, G_N_ELEMENTS(remaining));
    g_assert_cmpuint(fixture.queue_edits, ==, edits + 2);
    geezer_controller_undo(controller);
    assert_serials(controller, serials, G_N_ELEMENTS(serials));
    g_assert_cmpuint(queue_item(controller, 4)->source_occurrence, ==, 2);
    geezer_controller_remove_serials(controller, serials, 1); /* Past-only removal is reversible. */
    g_assert_cmpuint(geezer_controller_current_index(controller), ==, 1);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serials[2]);
    g_assert_true(geezer_controller_can_undo(controller));
    geezer_controller_undo(controller);
    assert_serials(controller, serials, G_N_ELEMENTS(serials));
    g_assert_cmpuint(geezer_controller_current_index(controller), ==, 2);

    geezer_controller_clear_upcoming(controller);
    assert_serials(controller, serials, 3);
    g_assert_false(geezer_controller_can_next(controller));
    g_assert_true(geezer_controller_can_undo(controller));
    geezer_controller_undo(controller);
    assert_serials(controller, serials, G_N_ELEMENTS(serials));
    g_assert_true(geezer_controller_can_next(controller));
    g_assert_cmpuint(fixture.queue_edits, ==, edits + 4);
    g_assert_cmpint(geezer_player_get_position(player), >=, 2100000);
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PAUSED);
    g_assert_cmpuint(media_calls(&fixture), ==, calls);

    g_assert_true(geezer_controller_move_serial(controller, serials[5], serials[3]));
    geezer_controller_remove_serials(controller, &serials[4], 1);
    geezer_controller_undo(controller);
    assert_serials(controller, reordered, G_N_ELEMENTS(reordered));
    g_assert_false(geezer_controller_can_undo(controller));
    g_assert_cmpuint(fixture.queue_edits, ==, edits + 6);
    fixture_clear(&fixture);
}

static guint64 assert_queue_move_target(Fixture *fixture, guint64 source,
    guint64 target, gboolean after, gboolean valid, guint64 expected_before)
{
    GeezerController *controller = fixture->controller;
    GPtrArray *queue = geezer_controller_queue(controller);
    GeezerQueueItem *current = geezer_controller_current(controller);
    guint64 revision = geezer_controller_queue_revision(controller);
    guint edits = fixture->queue_edits;
    gboolean undo = geezer_controller_can_undo(controller);
    gchar *description = g_strdup(fixture->last_edit);
    guint64 before = G_MAXUINT64;
    g_assert_cmpint(geezer_controller_queue_move_target(controller, source, target,
                                                       after, &before), ==, valid);
    g_assert_cmpuint(before, ==, valid ? expected_before : G_MAXUINT64);
    g_assert_true(geezer_controller_queue(controller) == queue);
    g_assert_true(geezer_controller_current(controller) == current);
    g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
    g_assert_cmpuint(fixture->queue_edits, ==, edits);
    g_assert_cmpint(geezer_controller_can_undo(controller), ==, undo);
    g_assert_cmpstr(fixture->last_edit, ==, description);
    g_free(description);
    return before;
}

static void test_queue_move_targets(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    browse(&fixture, "/playlist/12", FALSE);
    geezer_controller_play_listing(controller, 2);
    geezer_controller_pause(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    GeezerPlayer *player = geezer_controller_player(controller);
    geezer_controller_seek(controller, 2200000);
    WAIT_UNTIL(geezer_player_get_position(player) >= 2100000);
    guint calls = media_calls(&fixture);
    GPtrArray *queue = geezer_controller_queue(controller);
    guint64 serials[6];
    capture_serials(controller, serials, G_N_ELEMENTS(serials));

    /* The lower half of the immediate successor moves down by one. */
    guint64 before = assert_queue_move_target(&fixture, serials[3], serials[4],
                                               TRUE, TRUE, serials[5]);
    assert_serials(controller, serials, G_N_ELEMENTS(serials));
    g_assert_true(geezer_controller_move_serial(controller, serials[3], before));
    guint64 down[] = {serials[0], serials[1], serials[2], serials[4], serials[3], serials[5]};
    assert_serials(controller, down, G_N_ELEMENTS(down));
    /* Hovering another valid destination must not replace the move's Undo. */
    assert_queue_move_target(&fixture, serials[3], serials[4], FALSE, TRUE, serials[4]);
    g_assert_true(geezer_controller_can_undo(controller));
    geezer_controller_undo(controller);
    assert_serials(controller, serials, G_N_ELEMENTS(serials));

    before = assert_queue_move_target(&fixture, serials[5], serials[3],
                                       FALSE, TRUE, serials[3]);
    g_assert_true(geezer_controller_move_serial(controller, serials[5], before));
    guint64 up[] = {serials[0], serials[1], serials[2], serials[5], serials[3], serials[4]};
    assert_serials(controller, up, G_N_ELEMENTS(up));
    geezer_controller_undo(controller);
    assert_serials(controller, serials, G_N_ELEMENTS(serials));

    /* The lower half of the last entry resolves to the end sentinel. */
    before = assert_queue_move_target(&fixture, serials[3], serials[5], TRUE, TRUE, 0);
    g_assert_true(geezer_controller_move_serial(controller, serials[3], before));
    guint64 end[] = {serials[0], serials[1], serials[2], serials[4], serials[5], serials[3]};
    assert_serials(controller, end, G_N_ELEMENTS(end));
    geezer_controller_undo(controller);
    assert_serials(controller, serials, G_N_ELEMENTS(serials));

    /* A retained hover identity is resolved again after an intervening edit. */
    assert_queue_move_target(&fixture, serials[3], serials[4], TRUE, TRUE, serials[5]);
    g_assert_true(geezer_controller_move_serial(controller, serials[5], serials[4]));
    guint64 intervening[] = {serials[0], serials[1], serials[2], serials[3], serials[5], serials[4]};
    assert_serials(controller, intervening, G_N_ELEMENTS(intervening));
    before = assert_queue_move_target(&fixture, serials[3], serials[4], TRUE, TRUE, 0);
    g_assert_true(geezer_controller_move_serial(controller, serials[3], before));
    guint64 refreshed[] = {serials[0], serials[1], serials[2], serials[5], serials[4], serials[3]};
    assert_serials(controller, refreshed, G_N_ELEMENTS(refreshed));
    geezer_controller_undo(controller);
    assert_serials(controller, intervening, G_N_ELEMENTS(intervening));
    g_assert_true(geezer_controller_queue(controller) == queue);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serials[2]);
    g_assert_cmpuint(geezer_controller_current_index(controller), ==, 2);
    g_assert_cmpint(geezer_player_get_position(player), >=, 2100000);
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PAUSED);
    g_assert_cmpuint(media_calls(&fixture), ==, calls);
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_queue_move_target_rejections(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    assert_queue_move_target(&fixture, 1, 2, FALSE, FALSE, 0);
    browse(&fixture, "/playlist/12", FALSE);
    geezer_controller_play_listing(controller, 2);
    geezer_controller_pause(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    guint64 serials[6];
    capture_serials(controller, serials, G_N_ELEMENTS(serials));
    g_assert_true(geezer_controller_move_serial(controller, serials[5], serials[3]));
    const struct { guint64 source, target; gboolean after; } invalid[] = {
        {serials[2], serials[3], FALSE}, /* Current source. */
        {serials[0], serials[3], TRUE},  /* Already played source. */
        {serials[3], serials[2], FALSE}, /* Current hover, before or after. */
        {serials[3], serials[2], TRUE},
        {serials[3], serials[1], FALSE}, /* Already played hover. */
        {serials[3], serials[1], TRUE},
        {0, serials[3], TRUE},
        {serials[3], 0, TRUE},
        {G_MAXUINT64, serials[3], FALSE},
        {serials[3], G_MAXUINT64, TRUE},
        {serials[3], serials[3], FALSE},
        {serials[3], serials[3], TRUE},
        {serials[5], serials[3], FALSE}, /* Before immediate successor. */
        {serials[3], serials[5], TRUE},  /* After immediate predecessor. */
        {serials[4], serials[3], TRUE},  /* Already last. */
    };
    for (guint i = 0; i < G_N_ELEMENTS(invalid); ++i)
        assert_queue_move_target(&fixture, invalid[i].source, invalid[i].target,
                                   invalid[i].after, FALSE, 0);
    guint64 reordered[] = {serials[0], serials[1], serials[2], serials[5], serials[3], serials[4]};
    assert_serials(controller, reordered, G_N_ELEMENTS(reordered));
    /* Failure preserves the real edit's Undo snapshot, not just its label. */
    geezer_controller_undo(controller);
    assert_serials(controller, serials, G_N_ELEMENTS(serials));
    geezer_controller_remove_serial(controller, serials[4]);
    assert_queue_move_target(&fixture, serials[4], serials[5], FALSE, FALSE, 0);
    assert_queue_move_target(&fixture, serials[3], serials[4], TRUE, FALSE, 0);
    geezer_controller_undo(controller);
    assert_serials(controller, serials, G_N_ELEMENTS(serials));
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serials[2]);
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_queue_undo_transport_and_invalidation(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    track_paused(&fixture);
    guint64 current = geezer_controller_current(controller)->serial;
    queue_path(&fixture, "/playlist/12", GEEZER_QUEUE_APPEND);
    geezer_controller_clear_upcoming(controller);
    g_assert_true(geezer_controller_can_undo(controller));
    geezer_controller_next(controller);
    geezer_controller_previous(controller);
    geezer_controller_play_serial(controller, current);
    ready(&fixture, GEEZER_PLAYER_PLAYING);
    geezer_controller_seek(controller, 2200000);
    WAIT_UNTIL(geezer_player_get_position(geezer_controller_player(controller)) >= 2100000);
    geezer_controller_pause(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    geezer_controller_set_repeat(controller, GEEZER_REPEAT_TRACK);
    geezer_controller_set_shuffle(controller, FALSE);
    browse(&fixture, "/search/track?q=preserve-undo", FALSE);
    g_assert_true(geezer_controller_can_undo(controller));
    geezer_controller_undo(controller);
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 7);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, current);
    g_assert_cmpuint(media_calls(&fixture), ==, 1);

    guint64 first = queue_item(controller, 1)->serial, last = queue_item(controller, 6)->serial;
    g_assert_true(geezer_controller_move_serial(controller, last, first));
    geezer_controller_next(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    g_assert_false(geezer_controller_can_undo(controller));

    track_paused(&fixture);
    queue_path(&fixture, "/playlist/1", GEEZER_QUEUE_APPEND);
    g_assert_true(geezer_controller_can_undo(controller));
    geezer_controller_stop(controller);
    g_assert_false(geezer_controller_can_undo(controller));
    track_paused(&fixture);
    queue_path(&fixture, "/playlist/1", GEEZER_QUEUE_APPEND);
    geezer_controller_set_shuffle(controller, TRUE);
    g_assert_false(geezer_controller_can_undo(controller));
    geezer_controller_set_shuffle(controller, FALSE);
    track_paused(&fixture);
    queue_path(&fixture, "/playlist/1", GEEZER_QUEUE_APPEND);
    track_paused(&fixture);
    g_assert_false(geezer_controller_can_undo(controller));

    queue_path(&fixture, "/playlist/1", GEEZER_QUEUE_APPEND);
    guint held = gate_add(&fixture, "playlist:5");
    geezer_controller_play_path(controller, "/playlist/5", FALSE);
    WAIT_UNTIL(gate_entered(&fixture, held));
    g_assert_false(geezer_controller_can_undo(controller));
    geezer_controller_pause(controller);
    gate_release(&fixture, held);
    ready(&fixture, GEEZER_PLAYER_PAUSED);

    track_paused(&fixture);
    queue_path(&fixture, "/playlist/1", GEEZER_QUEUE_APPEND);
    current = geezer_controller_current(controller)->serial;
    guint64 next = queue_item(controller, 1)->serial;
    const guint64 remove[] = {current, current, G_MAXUINT64};
    geezer_controller_remove_serials(controller, remove, G_N_ELEMENTS(remove));
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, next);
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 1);
    g_assert_false(geezer_controller_can_undo(controller));
    queue_path(&fixture, "/playlist/2", GEEZER_QUEUE_APPEND);
    g_assert_true(geezer_controller_can_undo(controller));
    GeezerConfig empty = {0};
    geezer_config_init(&empty);
    geezer_controller_set_account(controller, &empty);
    geezer_config_clear(&empty);
    g_assert_false(geezer_controller_can_undo(controller));
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 0);
    fixture_clear(&fixture);
}

static void test_queue_undo_eos_repeat(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    track_paused(&fixture);
    queue_path(&fixture, "/playlist/1", GEEZER_QUEUE_APPEND);
    guint64 serial = geezer_controller_current(controller)->serial;
    geezer_controller_set_repeat(controller, GEEZER_REPEAT_TRACK);
    g_assert_true(geezer_controller_can_undo(controller));
    geezer_controller_play(controller);
    ready(&fixture, GEEZER_PLAYER_PLAYING);
    guint64 revision = geezer_controller_queue_revision(controller);
    geezer_controller_seek(controller, 7950000);
    WAIT_UNTIL(geezer_controller_queue_revision(controller) != revision);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_false(geezer_controller_can_undo(controller));
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_queue_pending_cancellation(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    g_assert_false(geezer_controller_can_play(controller));
    guint empty_append = gate_add(&fixture, "playlist:9");
    const gchar *initial[] = {"/playlist/9", "/playlist/10"};
    g_assert_true(geezer_controller_queue_paths(controller, initial, G_N_ELEMENTS(initial), GEEZER_QUEUE_APPEND));
    WAIT_UNTIL(gate_entered(&fixture, empty_append));
    g_assert_true(geezer_controller_active(controller));
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 0);
    g_assert_true(geezer_controller_can_play(controller));
    geezer_controller_toggle(controller);
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PAUSED);
    g_assert_true(geezer_controller_can_play(controller));
    geezer_controller_toggle(controller);
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PLAYING);
    geezer_controller_clear_upcoming(controller);
    g_assert_false(geezer_controller_active(controller));
    g_assert_false(geezer_controller_can_play(controller));
    g_assert_false(geezer_controller_loading(controller));
    g_assert_null(geezer_controller_current(controller));
    g_assert_false(geezer_controller_can_undo(controller));
    gate_release(&fixture, empty_append);
    pump(80);
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 0);
    g_assert_cmpuint(playlist_calls(&fixture, 10), ==, 0);
    g_assert_cmpuint(fixture.queue_edits, ==, 0);
    track_paused(&fixture);
    queue_path(&fixture, "/playlist/12", GEEZER_QUEUE_APPEND);
    guint64 serials[7];
    capture_serials(controller, serials, G_N_ELEMENTS(serials));
    guint held = gate_add(&fixture, "playlist:1");
    const gchar *first[] = {"/playlist/1", "/playlist/2"};
    const gchar *second[] = {"/playlist/3", "/playlist/4"};
    g_assert_true(geezer_controller_queue_paths(controller, first, G_N_ELEMENTS(first), GEEZER_QUEUE_APPEND));
    WAIT_UNTIL(gate_entered(&fixture, held));
    g_assert_true(geezer_controller_queue_paths(controller, second, G_N_ELEMENTS(second), GEEZER_QUEUE_NEXT));
    g_assert_false(geezer_controller_can_undo(controller));
    guint64 revision = geezer_controller_queue_revision(controller);
    geezer_controller_undo(controller);
    g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
    guint edits = fixture.queue_edits;
    geezer_controller_clear_upcoming(controller);
    g_assert_false(geezer_controller_loading(controller));
    assert_serials(controller, serials, 1);
    g_assert_cmpuint(fixture.queue_edits, ==, edits + 1);
    g_assert_true(geezer_controller_can_undo(controller));
    geezer_controller_undo(controller);
    assert_serials(controller, serials, G_N_ELEMENTS(serials));
    gate_release(&fixture, held);
    pump(80);
    assert_serials(controller, serials, G_N_ELEMENTS(serials));
    g_assert_cmpuint(playlist_calls(&fixture, 2), ==, 0);
    g_assert_cmpuint(playlist_calls(&fixture, 3), ==, 0);
    g_assert_cmpuint(playlist_calls(&fixture, 4), ==, 0);
    g_assert_cmpuint(fixture.queue_edits, ==, edits + 1);

    held = gate_add(&fixture, "playlist:5");
    const gchar *replaced[] = {"/playlist/5", "/playlist/6"};
    g_assert_true(geezer_controller_queue_paths(controller, replaced, G_N_ELEMENTS(replaced), GEEZER_QUEUE_NEXT));
    WAIT_UNTIL(gate_entered(&fixture, held));
    track_paused(&fixture);
    guint64 replacement = geezer_controller_current(controller)->serial;
    gate_release(&fixture, held);
    pump(80);
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 1);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, replacement);
    g_assert_cmpuint(playlist_calls(&fixture, 6), ==, 0);
    g_assert_false(geezer_controller_can_undo(controller));

    held = gate_add(&fixture, "playlist:7");
    const gchar *account[] = {"/playlist/7", "/playlist/8"};
    g_assert_true(geezer_controller_queue_paths(controller, account, G_N_ELEMENTS(account), GEEZER_QUEUE_APPEND));
    WAIT_UNTIL(gate_entered(&fixture, held));
    GeezerConfig empty = {0};
    geezer_config_init(&empty);
    geezer_controller_set_account(controller, &empty);
    geezer_config_clear(&empty);
    gate_release(&fixture, held);
    pump(80);
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 0);
    g_assert_cmpuint(playlist_calls(&fixture, 8), ==, 0);
    g_assert_false(geezer_controller_can_undo(controller));
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_queue_empty_atomic_failure_and_limits(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    GPtrArray *queue = geezer_controller_queue(controller);
    queue_path(&fixture, "/playlist/12", GEEZER_QUEUE_NEXT);
    g_assert_cmpuint(queue->len, ==, 6);
    g_assert_null(geezer_controller_current(controller));
    g_assert_cmpuint(geezer_controller_current_index(controller), ==, G_MAXUINT);
    g_assert_false(geezer_controller_active(controller));
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_STOPPED);
    g_assert_cmpuint(media_calls(&fixture), ==, 0);
    g_assert_true(geezer_controller_can_undo(controller));
    geezer_controller_undo(controller);
    g_assert_true(geezer_controller_queue(controller) == queue);
    g_assert_cmpuint(queue->len, ==, 0);
    const gchar *start[] = {"/playlist/1"};
    g_assert_true(geezer_controller_queue_paths(controller, start, G_N_ELEMENTS(start), GEEZER_QUEUE_APPEND));
    geezer_controller_pause(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    g_assert_cmpuint(queue->len, ==, 1);
    g_assert_nonnull(geezer_controller_current(controller));
    g_assert_false(geezer_controller_can_undo(controller));

    queue_path(&fixture, "/playlist/2", GEEZER_QUEUE_APPEND);
    guint64 serials[2];
    capture_serials(controller, serials, G_N_ELEMENTS(serials));
    guint edits = fixture.queue_edits;
    g_mutex_lock(&fixture.mutex);
    fixture.fail_playlist_offset = 100;
    g_mutex_unlock(&fixture.mutex);
    const gchar *failed[] = {"/playlist/12", "/playlist/13"};
    g_assert_true(geezer_controller_queue_paths(controller, failed, G_N_ELEMENTS(failed), GEEZER_QUEUE_APPEND));
    WAIT_UNTIL(!geezer_controller_loading(controller));
    assert_serials(controller, serials, G_N_ELEMENTS(serials));
    g_assert_cmpuint(fixture.errors, ==, 1);
    g_assert_null(strstr(fixture.last_error, "private-CANARY"));
    g_assert_cmpuint(fixture.queue_edits, ==, edits);
    g_assert_true(geezer_controller_can_undo(controller));
    geezer_controller_undo(controller); /* The previous completed append remains undoable. */
    assert_serials(controller, serials, 1);
    g_mutex_lock(&fixture.mutex);
    fixture.fail_playlist_offset = 0;
    g_mutex_unlock(&fixture.mutex);

    guint64 revision = geezer_controller_queue_revision(controller);
    g_assert_false(geezer_controller_queue_paths(controller, NULL, 1, GEEZER_QUEUE_APPEND));
    g_assert_false(geezer_controller_queue_paths(controller, start, 0, GEEZER_QUEUE_APPEND));
    g_assert_false(geezer_controller_queue_paths(controller, start, 1, (GeezerQueueInsert)99));
    const gchar *missing[] = {NULL};
    g_assert_false(geezer_controller_queue_paths(controller, missing, 1, GEEZER_QUEUE_APPEND));
    gchar *long_path = g_strnfill(GEEZER_QUEUE_MAX_PATH_BYTES + 1, '1');
    memcpy(long_path, "/playlist/", strlen("/playlist/"));
    const gchar *oversize[] = {long_path};
    g_assert_false(geezer_controller_queue_paths(controller, oversize, 1, GEEZER_QUEUE_APPEND));
    g_free(long_path);
    const gchar **many = g_new(const gchar *, GEEZER_QUEUE_MAX_BATCH_PATHS + 1);
    for (guint i = 0; i <= GEEZER_QUEUE_MAX_BATCH_PATHS; ++i) many[i] = "/playlist/5";
    g_assert_false(geezer_controller_queue_paths(controller, many,
        GEEZER_QUEUE_MAX_BATCH_PATHS + 1, GEEZER_QUEUE_APPEND));
    g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
    assert_serials(controller, serials, 1);

    guint held = gate_add(&fixture, "playlist:3");
    const gchar *active[] = {"/playlist/3"}, *pending[] = {"/playlist/4"};
    g_assert_true(geezer_controller_queue_paths(controller, active, 1, GEEZER_QUEUE_APPEND));
    WAIT_UNTIL(gate_entered(&fixture, held));
    for (guint i = 1; i < GEEZER_QUEUE_MAX_PENDING_BATCHES; ++i)
        g_assert_true(geezer_controller_queue_paths(controller, pending, 1, GEEZER_QUEUE_APPEND));
    g_assert_false(geezer_controller_queue_paths(controller, pending, 1, GEEZER_QUEUE_APPEND));
    geezer_controller_clear_upcoming(controller);
    gate_release(&fixture, held);
    pump(80);
    assert_serials(controller, serials, 1);
    g_assert_cmpuint(playlist_calls(&fixture, 4), ==, 0);

    held = gate_add(&fixture, "playlist:5");
    g_assert_cmpuint(GEEZER_QUEUE_MAX_PENDING_PATHS, <=, GEEZER_QUEUE_MAX_BATCH_PATHS);
    g_assert_true(geezer_controller_queue_paths(controller, many,
        GEEZER_QUEUE_MAX_PENDING_PATHS, GEEZER_QUEUE_APPEND));
    WAIT_UNTIL(gate_entered(&fixture, held));
    g_assert_false(geezer_controller_queue_paths(controller, start, 1, GEEZER_QUEUE_APPEND));
    geezer_controller_clear_upcoming(controller);
    gate_release(&fixture, held);
    pump(80);
    assert_serials(controller, serials, 1);
    g_assert_cmpuint(playlist_calls(&fixture, 5), ==, 1);
    g_free(many);
    fixture_clear(&fixture);
}

static guint favourite_requests(Fixture *fixture, gboolean writes)
{
    g_mutex_lock(&fixture->mutex);
    guint count = writes ? fixture->favourite_writes : fixture->favourite_reads;
    g_mutex_unlock(&fixture->mutex);
    return count;
}

static void assert_shared_playlist_page(GeezerController *c, guint total, guint shown, gboolean more)
{
    const GeezerListing *page = geezer_controller_listing(c), *picker = geezer_controller_playlists(c);
    g_assert_nonnull(picker);
    g_assert_cmpuint(picker->length, ==, total);
    g_assert_true(page->entries == picker->entries);
    g_assert_cmpuint(page->length, ==, total);
    g_assert_cmpuint(page->playlist_shown, ==, shown);
    if (shown) g_assert_nonnull(page->playlist_order);
    g_assert_cmpint(page->has_more, ==, more);
}

static void assert_picker_entries(GeezerController *c)
{
    const GeezerListing *listing = geezer_controller_playlists(c);
    g_assert_nonnull(listing);
    g_assert_null(listing->playlist_order);
    gboolean second = !g_strcmp0(geezer_controller_account_id(c), "43");
    for (guint i = 0; i < listing->length; ++i) {
        g_autofree gchar *path = g_strdup_printf("/playlist/%u", i < 2 ? 12 + i : 1000 + i);
        g_assert_cmpstr(listing->entries[i].path, ==, path);
        g_assert_cmpint(listing->entries[i].playlist_owned, ==, second == (i % 2 != 0));
    }
}

static void on_playlists_changed(GeezerController *c, Fixture *f)
{
    g_assert_true(g_thread_self() == f->owner);
    if (!geezer_controller_playlists(c)) { ++f->menu_invalidations; return; }
    assert_picker_entries(c);
    g_assert_true(geezer_controller_ensure_playlists(c));
    ++f->publications;
}

static void on_playlists_error(GeezerController *c, const gchar *message, Fixture *f)
{
    (void)c;
    g_assert_true(g_thread_self() == f->owner);
    g_assert_cmpstr(message, ==, "Your playlists could not be loaded.");
    ++f->menu_errors;
}

static void on_playlist_edited(GeezerController *controller, const gchar *playlist, gboolean add, Fixture *f)
{
    g_assert_true(g_thread_self() == f->owner);
    g_assert_cmpstr(playlist, ==, "/playlist/12");
    g_assert_false(geezer_controller_edit_playlist_track(controller, playlist, "/track/101", TRUE));
    if (add) ++f->confirmed_adds; else ++f->confirmed_removes;
}

static void on_playlist_managed(GeezerController *c, const gchar *path, gint action, Fixture *f)
{
    g_assert_true(g_thread_self() == f->owner);
    g_assert_cmpuint((guint)action, <, G_N_ELEMENTS(f->managed));
    g_assert_cmpstr(path, ==, action == GEEZER_PLAYLIST_CREATE ? "/playlist/1002" :
                              action == GEEZER_PLAYLIST_DELETE ? "/playlist/12" : "/playlist/13");
    g_assert_false(geezer_controller_edit_playlist_track(c, "/playlist/12", "/track/101", TRUE));
    ++f->managed[action];
}

static void on_playlist_error(GeezerController *controller, const gchar *message, Fixture *f)
{
    g_assert_true(g_thread_self() == f->owner);
    g_assert_nonnull(message);
    g_assert_true(*message != '\0');
    g_assert_null(strstr(message, "CANARY"));
    g_assert_null(strstr(message, token));
    g_assert_nonnull(f->expected_playlist_reason);
    g_assert_nonnull(strstr(message, f->expected_playlist_reason));
    g_assert_false(geezer_controller_edit_playlist_track(controller, "/playlist/12", "/track/101", TRUE));
    ++f->playlist_errors;
}

static void observe_playlist_jobs(Fixture *f)
{
    g_signal_connect(f->controller, "playlists-changed", G_CALLBACK(on_playlists_changed), f);
    g_signal_connect(f->controller, "playlists-error", G_CALLBACK(on_playlists_error), f);
    g_signal_connect(f->controller, "playlist-track-edited", G_CALLBACK(on_playlist_edited), f);
    g_signal_connect(f->controller, "playlist-managed", G_CALLBACK(on_playlist_managed), f);
    g_signal_connect(f->controller, "playlist-error", G_CALLBACK(on_playlist_error), f);
}

static void test_playlist_jobs(void)
{
    Fixture f;
    fixture_init(&f, FALSE);
    observe_playlist_jobs(&f);
    GeezerController *c = f.controller;
    g_assert_false(geezer_controller_ensure_playlists(c));
    g_assert_false(geezer_controller_edit_playlist_track(c, "/playlist/12", "/track/101", TRUE));
    geezer_controller_authenticate(c);
    WAIT_UNTIL(geezer_controller_authenticated(c) && !geezer_controller_browsing(c) &&
               !geezer_controller_refreshing_favourites(c));
    track_paused(&f);
    queue_path(&f, "/playlist/12", GEEZER_QUEUE_APPEND);
    guint count, repeats;
    g_autoptr(GeezerQueuePlaylist) snapshot = geezer_controller_queue_playlist(c, &count, &repeats, NULL);
    g_assert_nonnull(snapshot);
    guint64 serials[7], revision = geezer_controller_queue_revision(c);
    capture_serials(c, serials, G_N_ELEMENTS(serials));
    guint favourites = f.favourite_changes;
    g_assert_null(geezer_controller_playlists(c));
    g_assert_false(geezer_controller_edit_playlist_track(c, "/playlist/12", "file:///a.wav", TRUE));
    g_assert_false(geezer_controller_edit_playlist_track(c, NULL, "/track/101", TRUE));
    g_assert_false(geezer_controller_edit_playlist_track(c, "/playlist/12/tracks", "/track/101", TRUE));
    g_assert_false(geezer_controller_edit_playlist_track(c, "/playlist/12", "/track/0", FALSE));

    guint read = gate_add(&f, "playlist-menu");
    g_assert_true(geezer_controller_ensure_playlists(c));
    WAIT_UNTIL(gate_entered(&f, read));
    g_assert_true(geezer_controller_can_switch(c));
    guint held = gate_add(&f, "playlist-write:add");
    g_assert_true(geezer_controller_edit_playlist_track(c, "/playlist/12", "/track/101", TRUE));
    WAIT_UNTIL(gate_entered(&f, held));
    gate_release(&f, read);
    WAIT_UNTIL(f.publications == 1);
    g_assert_true(geezer_controller_ensure_playlists(c));
    g_assert_false(geezer_controller_edit_playlist_track(c, "/playlist/12", "/track/101", TRUE));
    g_assert_false(geezer_controller_edit_playlist_track(c, "/playlist/12", "/track/400002", FALSE));
    browse(&f, "/search/track?q=playlist", FALSE);
    gate_release(&f, held);
    /* Let the final transport return without delivering on the owner context. */
    g_mutex_lock(&f.mutex);
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while (f.in_transport && g_cond_wait_until(&f.condition, &f.mutex, deadline)) {}
    g_assert_cmpuint(f.in_transport, ==, 0);
    g_mutex_unlock(&f.mutex);
    g_assert_cmpuint(f.confirmed_adds, ==, 0);
    g_assert_false(geezer_controller_can_switch(c));
    g_assert_false(geezer_controller_edit_playlist_track(c, "/playlist/12", "/track/101", TRUE));
    g_assert_false(geezer_controller_save_queue_playlist(c, snapshot, "Busy", NULL, GEEZER_PLAYLIST_PRIVATE));
    WAIT_UNTIL(f.confirmed_adds == 1);
    g_assert_true(geezer_controller_can_switch(c));
    g_assert_true(geezer_controller_edit_playlist_track(c, "/playlist/12", "/track/400002", FALSE));
    WAIT_UNTIL(f.confirmed_removes == 1);

    g_assert_cmpuint(f.errors, ==, 0);
    g_assert_cmpuint(f.playlist_writes, ==, 2);
    g_assert_cmpuint(f.confirmed_adds, ==, 1);
    g_assert_cmpuint(f.confirmed_removes, ==, 1);
    g_assert_cmpuint(f.publications, ==, 1);
    g_assert_cmpuint(f.menu_reads, ==, 1);
    g_assert_cmpstr(geezer_controller_path(c), ==, "/search/track?q=playlist");
    g_assert_cmpuint(f.favourite_changes, ==, favourites);
    g_assert_cmpuint(geezer_controller_queue_revision(c), ==, revision);
    assert_serials(c, serials, G_N_ELEMENTS(serials));
    g_assert_cmpuint(geezer_controller_current(c)->serial, ==, serials[0]);
    g_assert_true(geezer_controller_can_undo(c));
    g_assert_cmpint(geezer_controller_state(c), ==, GEEZER_PLAYER_PAUSED);
    fixture_clear(&f);
}

static void test_create_playlist(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    observe_playlist_jobs(&f);
    geezer_controller_set_send_listening_history(c, FALSE);
    browse(&f, "/playlists", FALSE);
    guint published = f.publications;
    guint64 queue = geezer_controller_queue_revision(c);
    guint write = gate_add(&f, "playlist-write:create");
    g_mutex_lock(&f.mutex);
    f.playlist_write_reply = "{\"error\":[],\"results\":1002}";
    f.menu_rows = 3;
    g_mutex_unlock(&f.mutex);
    g_assert_true(geezer_controller_create_playlist(c, "New mix", NULL, GEEZER_PLAYLIST_PRIVATE, "/track/101"));
    WAIT_UNTIL(gate_entered(&f, write));
    g_assert_false(geezer_controller_create_playlist(c, "New mix", NULL, GEEZER_PLAYLIST_PRIVATE, NULL));
    gate_release(&f, write);
    WAIT_UNTIL(f.managed[GEEZER_PLAYLIST_CREATE] == 1 && f.publications == published + 1);
    g_assert_cmpstr(geezer_controller_deletable_playlist(c, "/playlist/1002"), !=, NULL);
    g_assert_cmpuint(f.confirmed_adds, ==, 0); /* Only the playlist ID was confirmed. */
    g_mutex_lock(&f.mutex); f.playlist_transport_error = TRUE; g_mutex_unlock(&f.mutex);
    f.expected_playlist_reason = "Check My Playlists";
    g_assert_true(geezer_controller_create_playlist(c, "Other mix", NULL, GEEZER_PLAYLIST_PUBLIC, NULL));
    WAIT_UNTIL(f.playlist_errors == 1 && f.publications == published + 2);
    g_assert_cmpuint(f.managed[GEEZER_PLAYLIST_CREATE], ==, 1);
    g_assert_cmpuint(f.playlist_writes, ==, 2);
    g_assert_cmpuint(geezer_controller_queue_revision(c), ==, queue);
    fixture_clear(&f);
}

static void test_queue_playlist_order(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    observe_playlist_jobs(&f);
    GeezerController *c = f.controller;
    g_mutex_lock(&f.mutex);
    f.collection_total = 3;
    f.playlist_write_reply = "{\"error\":[],\"results\":1002}";
    /* Verification can only succeed in the moved order, not provider or serial order. */
    f.playlist_header_reply = "{\"results\":{\"DATA\":{\"PLAYLIST_ID\":1002,\"TYPE\":0,\"PARENT_USER_ID\":42},"
        "\"SONGS\":{\"total\":3,\"data\":[{\"SNG_ID\":100002},{\"SNG_ID\":100000},{\"SNG_ID\":100001}]}}}";
    g_mutex_unlock(&f.mutex);
    queue_path(&f, "/playlist/12", GEEZER_QUEUE_NEXT);
    guint64 serials[3];
    capture_serials(c, serials, G_N_ELEMENTS(serials));
    g_assert_true(geezer_controller_move_serial(c, serials[2], serials[0]));
    guint64 moved[] = {serials[2], serials[0], serials[1]}, revision = geezer_controller_queue_revision(c);
    g_assert_null(geezer_controller_current(c));
    guint count, repeats;
    g_autoptr(GeezerQueuePlaylist) snapshot = geezer_controller_queue_playlist(c, &count, &repeats, NULL);
    g_assert_nonnull(snapshot);
    g_assert_cmpuint(count, ==, 3);
    g_assert_cmpuint(repeats, ==, 0);
    guint read = gate_add(&f, "playlist-header");
    g_assert_true(geezer_controller_save_queue_playlist(c, snapshot, "Moved", NULL, GEEZER_PLAYLIST_PRIVATE));
    g_clear_pointer(&snapshot, geezer_queue_playlist_free);
    WAIT_UNTIL(gate_entered(&f, read));
    g_assert_cmpuint(f.managed[GEEZER_PLAYLIST_CREATE], ==, 0);
    g_assert_false(geezer_controller_create_playlist(c, "Busy", NULL, GEEZER_PLAYLIST_PRIVATE, NULL));
    gate_release(&f, read);
    WAIT_UNTIL(f.managed[GEEZER_PLAYLIST_CREATE] == 1);
    g_assert_cmpuint(f.playlist_writes, ==, 1);
    g_assert_cmpuint(f.playlist_headers, ==, 1);
    g_assert_cmpuint(geezer_controller_queue_revision(c), ==, revision);
    g_assert_null(geezer_controller_current(c));
    assert_serials(c, moved, G_N_ELEMENTS(moved));
    geezer_controller_undo(c);
    assert_serials(c, serials, G_N_ELEMENTS(serials));
    fixture_clear(&f);
}

static void test_queue_playlist_preflight(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    guint count, repeats;
    g_autoptr(GError) error = NULL;
    g_assert_null(geezer_controller_queue_playlist(c, &count, &repeats, NULL));
    /* A valid catalogue string can still be unsafe in a numeric song tuple. */
    f.song_pages[0] = "{\"results\":{\"total\":2,\"data\":[{\"SNG_ID\":1},{\"SNG_ID\":\"9007199254740992\"}]}}";
    queue_path(&f, "/playlist/12", GEEZER_QUEUE_NEXT);
    g_assert_null(geezer_controller_queue_playlist(c, &count, &repeats, &error));
    g_assert_nonnull(error);
    g_clear_error(&error);
    geezer_controller_undo(c);

    /* Playlist 13 repeats one ID at positions 4 and 77. */
    g_mutex_lock(&f.mutex); f.collection_total = 1001; g_mutex_unlock(&f.mutex);
    queue_path(&f, "/playlist/13", GEEZER_QUEUE_NEXT);
    g_autoptr(GeezerQueuePlaylist) snapshot = geezer_controller_queue_playlist(c, &count, &repeats, &error);
    g_assert_no_error(error);
    g_assert_nonnull(snapshot);
    g_assert_cmpuint(count, ==, 1000);
    g_assert_cmpuint(repeats, ==, 1);
    queue_path(&f, "/track/101", GEEZER_QUEUE_NEXT);
    g_assert_null(geezer_controller_queue_playlist(c, &count, &repeats, &error));
    g_assert_nonnull(error);
    fixture_clear(&f);
    g_assert_cmpuint(f.playlist_writes, ==, 0);
}

static void test_queue_playlist_mixed_owners(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    queue_path(&f, "/track/101", GEEZER_QUEUE_NEXT);
    guint64 old = queue_item(c, 0)->serial;
    g_mutex_lock(&f.mutex); f.verified_id_override = 43; g_mutex_unlock(&f.mutex);
    geezer_controller_authenticate(c);
    WAIT_UNTIL(!g_strcmp0(geezer_controller_account_id(c), "43") && !geezer_controller_browsing(c));
    queue_path(&f, "/track/101", GEEZER_QUEUE_NEXT);
    /* The second occurrence would be skipped, but still has to belong to 43. */
    g_assert_cmpuint(queue_item(c, 1)->serial, ==, old);
    guint count, repeats;
    g_assert_null(geezer_controller_queue_playlist(c, &count, &repeats, NULL));
    geezer_controller_remove_serial(c, old);
    g_autoptr(GeezerQueuePlaylist) own = geezer_controller_queue_playlist(c, &count, &repeats, NULL);
    g_assert_nonnull(own);
    g_assert_cmpuint(count, ==, 1);
    fixture_clear(&f);
    g_assert_cmpuint(f.playlist_writes, ==, 0);
}

static void test_queue_playlist_failures(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    observe_playlist_jobs(&f);
    GeezerController *c = f.controller;
    queue_path(&f, "/track/101", GEEZER_QUEUE_NEXT);
    guint count, repeats;
    g_autoptr(GeezerQueuePlaylist) snapshot = geezer_controller_queue_playlist(c, &count, &repeats, NULL);
    g_assert_nonnull(snapshot);
    g_mutex_lock(&f.mutex); f.auth_error = TRUE; g_mutex_unlock(&f.mutex);
    f.expected_playlist_reason = "No change was sent";
    g_assert_true(geezer_controller_save_queue_playlist(c, snapshot, "Unsent", NULL, GEEZER_PLAYLIST_PRIVATE));
    WAIT_UNTIL(f.playlist_errors == 1);
    g_assert_cmpuint(f.playlist_writes, ==, 0);

    g_mutex_lock(&f.mutex); f.auth_error = FALSE; f.playlist_transport_error = TRUE; g_mutex_unlock(&f.mutex);
    f.expected_playlist_reason = "Playlist creation could not be confirmed";
    g_assert_true(geezer_controller_save_queue_playlist(c, snapshot, "Lost", NULL, GEEZER_PLAYLIST_PRIVATE));
    WAIT_UNTIL(f.playlist_errors == 2);
    g_assert_cmpuint(f.playlist_writes, ==, 1);
    g_assert_cmpuint(f.playlist_headers, ==, 0);

    g_mutex_lock(&f.mutex);
    f.playlist_transport_error = FALSE;
    f.playlist_write_reply = "{\"error\":[],\"results\":1002}";
    f.header_error = TRUE;
    g_mutex_unlock(&f.mutex);
    f.expected_playlist_reason = "Playlist created, but";
    g_assert_true(geezer_controller_save_queue_playlist(c, snapshot, "Unverified", NULL, GEEZER_PLAYLIST_PRIVATE));
    WAIT_UNTIL(f.playlist_errors == 3);
    fixture_clear(&f);
    g_assert_cmpuint(f.playlist_writes, ==, 2);
    g_assert_cmpuint(f.playlist_headers, ==, 1);
    g_assert_cmpuint(f.managed[GEEZER_PLAYLIST_CREATE], ==, 0);
}

static void test_queue_playlist_account(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    observe_playlist_jobs(&f);
    GeezerController *c = f.controller;
    queue_path(&f, "/track/101", GEEZER_QUEUE_NEXT);
    guint count, repeats;
    g_autoptr(GeezerQueuePlaylist) stale = geezer_controller_queue_playlist(c, &count, &repeats, NULL);
    g_assert_nonnull(stale);
    /* Neither the listener ID nor the credential distinguishes these sessions. */
    GeezerConfig renewal = {.active_id = "42", .arl = (gchar *)token};
    geezer_controller_activate_account(c, &renewal, "Renewed", NULL, 0);
    g_assert_false(geezer_controller_save_queue_playlist(c, stale, "Old", NULL, GEEZER_PLAYLIST_PRIVATE));
    g_autoptr(GeezerQueuePlaylist) fresh = geezer_controller_queue_playlist(c, &count, &repeats, NULL);
    g_assert_nonnull(fresh);
    guint held = gate_add(&f, "playlist-write:create");
    g_mutex_lock(&f.mutex); f.playlist_write_reply = "{\"error\":[],\"results\":1002}"; g_mutex_unlock(&f.mutex);
    g_assert_true(geezer_controller_save_queue_playlist(c, fresh, "New", NULL, GEEZER_PLAYLIST_PRIVATE));
    WAIT_UNTIL(gate_entered(&f, held));
    GeezerConfig next = {.active_id = "43", .arl = (gchar *)other_token};
    geezer_controller_activate_account(c, &next, "Second", NULL, 0);
    g_assert_false(geezer_controller_can_switch(c));
    gate_release(&f, held);
    WAIT_UNTIL(geezer_controller_can_switch(c));
    g_assert_false(geezer_controller_save_queue_playlist(c, fresh, "Wrong account", NULL, GEEZER_PLAYLIST_PRIVATE));
    fixture_clear(&f);
    g_assert_cmpuint(f.playlist_writes, ==, 1);
    g_assert_cmpuint(f.playlist_headers, ==, 0);
    g_assert_cmpuint(f.managed[GEEZER_PLAYLIST_CREATE] + f.playlist_errors + f.menu_invalidations, ==, 0);
}

static void test_manage_foreign_playlist(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    observe_playlist_jobs(&f);
    GeezerController *c = f.controller;
    const gchar *foreign = "/playlist/13", *own = "/playlist/12";
    track_paused(&f);
    guint64 serial = geezer_controller_current(c)->serial, revision = geezer_controller_queue_revision(c);
    guint favourites = f.favourite_changes;
    browse(&f, foreign, FALSE);
    g_assert_true(geezer_controller_listing(c)->playlist_foreign);
    g_assert_cmpint(geezer_controller_playlist_membership(c, foreign), ==, GEEZER_FAVOURITE_UNKNOWN);
    g_assert_false(geezer_controller_manage_playlist(c, foreign, GEEZER_PLAYLIST_FOLLOW));
    g_assert_false(geezer_controller_manage_playlist(c, foreign, GEEZER_PLAYLIST_UNFOLLOW));
    g_assert_false(geezer_controller_manage_playlist(c, foreign, GEEZER_PLAYLIST_DELETE));
    g_assert_false(geezer_controller_manage_playlist(c, own, GEEZER_PLAYLIST_DELETE));
    g_assert_cmpuint(f.menu_reads, ==, 0);

    g_mutex_lock(&f.mutex); f.menu_rows = 1; g_mutex_unlock(&f.mutex);
    g_assert_true(geezer_controller_ensure_playlists(c));
    WAIT_UNTIL(f.publications == 1);
    g_assert_cmpint(geezer_controller_playlist_membership(c, foreign), ==, GEEZER_FAVOURITE_NO);
    g_assert_cmpint(geezer_controller_playlist_membership(c, "/playlist/013"), ==, GEEZER_FAVOURITE_UNKNOWN);
    g_assert_false(geezer_controller_manage_playlist(c, foreign, GEEZER_PLAYLIST_UNFOLLOW));
    g_assert_false(geezer_controller_manage_playlist(c, foreign, (GeezerPlaylistAction)-1));
    guint track = gate_add(&f, "playlist-write:add");
    g_assert_true(geezer_controller_edit_playlist_track(c, own, "/track/101", TRUE));
    WAIT_UNTIL(gate_entered(&f, track));
    g_assert_false(geezer_controller_manage_playlist(c, foreign, GEEZER_PLAYLIST_FOLLOW));
    gate_release(&f, track);
    WAIT_UNTIL(f.confirmed_adds == 1);

    guint held = gate_add(&f, "playlist-write:follow");
    g_assert_true(geezer_controller_manage_playlist(c, foreign, GEEZER_PLAYLIST_FOLLOW));
    WAIT_UNTIL(gate_entered(&f, held));
    g_assert_false(geezer_controller_manage_playlist(c, foreign, GEEZER_PLAYLIST_FOLLOW));
    g_assert_false(geezer_controller_edit_playlist_track(c, own, "/track/101", TRUE));
    g_mutex_lock(&f.mutex); f.menu_rows = 2; g_mutex_unlock(&f.mutex);
    gate_release(&f, held);
    WAIT_UNTIL(f.managed[GEEZER_PLAYLIST_FOLLOW] == 1 && f.publications == 2);
    g_assert_cmpint(geezer_controller_playlist_membership(c, foreign), ==, GEEZER_FAVOURITE_YES);
    g_assert_false(geezer_controller_manage_playlist(c, foreign, GEEZER_PLAYLIST_FOLLOW));
    held = gate_add(&f, "playlist-write:unfollow");
    g_assert_true(geezer_controller_manage_playlist(c, foreign, GEEZER_PLAYLIST_UNFOLLOW));
    WAIT_UNTIL(gate_entered(&f, held));
    g_mutex_lock(&f.mutex); f.menu_rows = 1; g_mutex_unlock(&f.mutex);
    gate_release(&f, held);
    WAIT_UNTIL(f.managed[GEEZER_PLAYLIST_UNFOLLOW] == 1 && f.publications == 3);
    g_assert_cmpint(geezer_controller_playlist_membership(c, foreign), ==, GEEZER_FAVOURITE_NO);
    g_assert_cmpstr(geezer_controller_path(c), ==, foreign);
    g_assert_cmpuint(f.menu_invalidations, ==, 2);
    g_assert_cmpuint(f.playlist_writes, ==, 3);
    g_assert_cmpuint(f.favourite_changes, ==, favourites);
    g_assert_cmpuint(geezer_controller_queue_revision(c), ==, revision);
    g_assert_cmpuint(geezer_controller_current(c)->serial, ==, serial);
    g_assert_cmpint(geezer_controller_state(c), ==, GEEZER_PLAYER_PAUSED);
    fixture_clear(&f);
}

static void test_manage_delete_during_snapshot(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    observe_playlist_jobs(&f);
    GeezerController *c = f.controller;
    const gchar *own = "/playlist/12";
    g_mutex_lock(&f.mutex); f.menu_rows = 1; g_mutex_unlock(&f.mutex);
    browse(&f, "/playlists", FALSE);
    g_assert_cmpstr(geezer_controller_deletable_playlist(c, own), ==, "Evening selection");
    g_assert_false(geezer_controller_manage_playlist(c, "/playlist/13", GEEZER_PLAYLIST_DELETE));
    browse(&f, own, FALSE);
    g_assert_false(geezer_controller_manage_playlist(c, own, GEEZER_PLAYLIST_UNFOLLOW));
    guint write = gate_add(&f, "playlist-write:delete");
    g_assert_true(geezer_controller_manage_playlist(c, own, GEEZER_PLAYLIST_DELETE));
    WAIT_UNTIL(gate_entered(&f, write));
    guint stale = gate_add(&f, "playlist-menu");
    browse(&f, "/playlists", FALSE);
    WAIT_UNTIL(gate_entered(&f, stale));
    assert_shared_playlist_page(c, 1, 1, FALSE);
    guint fresh = gate_add(&f, "playlist-menu");
    gate_release(&f, write);
    WAIT_UNTIL(f.managed[GEEZER_PLAYLIST_DELETE] == 1);
    g_assert_cmpuint(geezer_controller_listing(c)->length, ==, 0);
    g_assert_null(geezer_controller_playlists(c));
    gate_release(&f, stale);
    WAIT_UNTIL(gate_entered(&f, fresh));
    g_assert_cmpuint(f.publications, ==, 1); /* Old reply still contained the deleted destination. */
    g_assert_cmpint(geezer_controller_playlist_membership(c, own), ==, GEEZER_FAVOURITE_UNKNOWN);
    g_assert_true(geezer_controller_browsing(c));
    g_mutex_lock(&f.mutex); f.menu_rows = 0; g_mutex_unlock(&f.mutex);
    gate_release(&f, fresh);
    WAIT_UNTIL(f.publications == 2 && !geezer_controller_browsing(c));
    g_assert_cmpstr(geezer_controller_path(c), ==, "/playlists");
    g_assert_cmpint(geezer_controller_playlist_membership(c, own), ==, GEEZER_FAVOURITE_NO);
    assert_shared_playlist_page(c, 0, 0, FALSE);
    g_assert_cmpuint(f.playlist_writes, ==, 1);
    fixture_clear(&f);
}

static void test_manage_uncertain_delete(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    observe_playlist_jobs(&f);
    GeezerController *c = f.controller;
    const gchar *own = "/playlist/12";
    browse(&f, own, FALSE);
    guint header = gate_add(&f, "playlist-header");
    geezer_controller_browse(c, own, FALSE);
    WAIT_UNTIL(gate_entered(&f, header));
    g_assert_false(geezer_controller_manage_playlist(c, own, GEEZER_PLAYLIST_DELETE));
    gate_release(&f, header);
    WAIT_UNTIL(!geezer_controller_browsing(c));
    g_mutex_lock(&f.mutex); f.playlist_transport_error = TRUE; f.menu_error = TRUE; g_mutex_unlock(&f.mutex);
    f.expected_playlist_reason = "not be confirmed";
    guint write = gate_add(&f, "playlist-write:delete");
    g_assert_true(geezer_controller_manage_playlist(c, own, GEEZER_PLAYLIST_DELETE));
    WAIT_UNTIL(gate_entered(&f, write));
    header = gate_add(&f, "playlist-header");
    geezer_controller_browse(c, own, FALSE);
    WAIT_UNTIL(gate_entered(&f, header));
    gate_release(&f, write);
    WAIT_UNTIL(f.playlist_errors == 1 && f.menu_errors == 1);
    g_assert_false(geezer_controller_listing(c)->playlist_owned);
    gate_release(&f, header);
    WAIT_UNTIL(!geezer_controller_browsing(c));
    g_assert_false(geezer_controller_listing(c)->playlist_owned);
    g_assert_false(geezer_controller_manage_playlist(c, own, GEEZER_PLAYLIST_DELETE));
    g_assert_cmpuint(f.managed[GEEZER_PLAYLIST_DELETE], ==, 0);
    g_assert_cmpuint(f.playlist_writes, ==, 1);
    g_assert_cmpuint(f.menu_reads, ==, 1);
    fixture_clear(&f);
}

static void test_manage_membership_proof(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    observe_playlist_jobs(&f);
    GeezerController *c = f.controller;
    const gchar *foreign = "/playlist/13";
    browse(&f, "/playlists", FALSE);
    g_assert_cmpint(geezer_controller_playlist_membership(c, foreign), ==, GEEZER_FAVOURITE_YES);
    g_mutex_lock(&f.mutex); f.menu_omits_total = TRUE; g_mutex_unlock(&f.mutex);
    browse(&f, "/playlists", FALSE);
    WAIT_UNTIL(f.publications == 2);
    g_assert_cmpint(geezer_controller_playlist_membership(c, foreign), ==, GEEZER_FAVOURITE_YES);
    g_assert_cmpint(geezer_controller_playlist_membership(c, "/playlist/99"), ==, GEEZER_FAVOURITE_UNKNOWN);
    g_assert_cmpint(geezer_controller_playlist_follow_state(c, "/playlist/12"), ==, GEEZER_FAVOURITE_UNKNOWN);
    g_assert_cmpint(geezer_controller_playlist_follow_state(c, foreign), ==, GEEZER_FAVOURITE_YES);
    g_assert_false(geezer_controller_manage_playlist(c, foreign, GEEZER_PLAYLIST_FOLLOW));
    browse(&f, foreign, FALSE);
    g_assert_cmpint(geezer_controller_playlist_follow_state(c, foreign), ==, GEEZER_FAVOURITE_YES);
    browse(&f, "/playlists", FALSE);
    WAIT_UNTIL(f.publications == 3);
    g_assert_true(geezer_controller_manage_playlist(c, foreign, GEEZER_PLAYLIST_UNFOLLOW));
    WAIT_UNTIL(f.managed[GEEZER_PLAYLIST_UNFOLLOW] == 1);
    g_assert_cmpuint(f.playlist_writes, ==, 1);
    fixture_clear(&f);
}

static void test_manage_superseded_cards(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    observe_playlist_jobs(&f);
    GeezerController *c = f.controller;
    const gchar *foreign = "/playlist/13";
    browse(&f, "/playlists", FALSE);
    guint refresh = gate_add(&f, "playlist-menu"), away = gate_add(&f, "search:away");
    geezer_controller_browse(c, "/playlists", FALSE);
    WAIT_UNTIL(gate_entered(&f, refresh));
    geezer_controller_browse(c, "/search/track?q=away", FALSE);
    WAIT_UNTIL(gate_entered(&f, away));
    gate_release(&f, refresh);
    WAIT_UNTIL(f.publications == 2);
    geezer_controller_cancel_browse(c);
    /* Both versions contain the ID. Membership alone must not authorize a
     * stale card that survived the cancelled navigation. */
    g_assert_cmpstr(geezer_controller_path(c), ==, "/playlists");
    g_assert_true(geezer_controller_listing(c)->entries != geezer_controller_playlists(c)->entries);
    g_assert_cmpint(geezer_controller_playlist_membership(c, foreign), ==, GEEZER_FAVOURITE_YES);
    g_assert_cmpint(geezer_controller_playlist_follow_state(c, foreign), ==, GEEZER_FAVOURITE_UNKNOWN);
    g_assert_false(geezer_controller_manage_playlist(c, foreign, GEEZER_PLAYLIST_UNFOLLOW));
    gate_release(&f, away);
    fixture_clear(&f);
}

static void test_manage_search_cards(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    observe_playlist_jobs(&f);
    GeezerController *c = f.controller;
    const gchar *foreign = "/playlist/13";
    g_mutex_lock(&f.mutex); f.menu_rows = 1; g_mutex_unlock(&f.mutex);
    browse(&f, "/search/all?q=follow-cards", FALSE);
    g_assert_cmpint(geezer_controller_playlist_follow_state(c, foreign), ==, GEEZER_FAVOURITE_UNKNOWN);
    g_assert_cmpuint(f.menu_reads, ==, 0);
    g_assert_true(geezer_controller_ensure_playlists(c));
    WAIT_UNTIL(f.publications == 1);
    g_assert_cmpint(geezer_controller_playlist_follow_state(c, foreign), ==, GEEZER_FAVOURITE_NO);
    g_assert_false(geezer_controller_manage_playlist(c, "/playlist/99", GEEZER_PLAYLIST_FOLLOW));
    g_assert_false(geezer_controller_manage_playlist(c, foreign, GEEZER_PLAYLIST_DELETE));
    guint write = gate_add(&f, "playlist-write:follow");
    g_assert_true(geezer_controller_manage_playlist(c, foreign, GEEZER_PLAYLIST_FOLLOW));
    WAIT_UNTIL(gate_entered(&f, write));
    g_mutex_lock(&f.mutex); f.menu_rows = 2; g_mutex_unlock(&f.mutex);
    gate_release(&f, write);
    WAIT_UNTIL(f.managed[GEEZER_PLAYLIST_FOLLOW] == 1 && f.publications == 2);
    browse(&f, "/search/playlist?q=follow-cards", FALSE);
    g_assert_cmpint(geezer_controller_playlist_follow_state(c, foreign), ==, GEEZER_FAVOURITE_YES);
    g_assert_false(geezer_controller_manage_playlist(c, foreign, GEEZER_PLAYLIST_FOLLOW));
    guint next = gate_add(&f, "search:duplicate-cards");
    geezer_controller_browse(c, "/search/playlist?q=duplicate-cards", FALSE);
    WAIT_UNTIL(gate_entered(&f, next));
    g_assert_false(geezer_controller_manage_playlist(c, foreign, GEEZER_PLAYLIST_UNFOLLOW));
    gate_release(&f, next);
    WAIT_UNTIL(!geezer_controller_browsing(c));
    g_assert_cmpuint(geezer_controller_listing(c)->length, ==, 2);
    g_assert_cmpint(geezer_controller_playlist_follow_state(c, foreign), ==, GEEZER_FAVOURITE_UNKNOWN);
    browse(&f, "/search/playlist?q=other", FALSE);
    g_assert_cmpint(geezer_controller_playlist_follow_state(c, "/playlist/12"), ==, GEEZER_FAVOURITE_UNKNOWN);
    g_assert_false(geezer_controller_manage_playlist(c, foreign, GEEZER_PLAYLIST_UNFOLLOW));
    browse(&f, "/search/track?q=follow-cards", FALSE);
    geezer_controller_suggest(c, "follow-cards", GEEZER_SEARCH_PLAYLIST);
    WAIT_UNTIL(!geezer_controller_suggesting(c));
    g_assert_false(geezer_controller_manage_playlist(c, foreign, GEEZER_PLAYLIST_UNFOLLOW));
    g_assert_cmpuint(f.playlist_writes, ==, 1);
    fixture_clear(&f);
}

static void test_manage_search_append(gconstpointer find)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    browse(&f, "/playlists", FALSE);
    const gchar *path = "/search/playlist?q=paged-cards";
    browse(&f, path, FALSE);
    g_assert_cmpint(geezer_controller_playlist_follow_state(c, "/playlist/13"), ==, GEEZER_FAVOURITE_YES);
    g_assert_cmpint(geezer_controller_playlist_follow_state(c, "/playlist/15"), ==, GEEZER_FAVOURITE_UNKNOWN);
    if (find) {
        geezer_controller_set_page_find(c, TRUE);
        WAIT_UNTIL(!geezer_controller_finding_page(c));
    } else browse(&f, path, TRUE);
    g_assert_cmpint(geezer_controller_playlist_follow_state(c, "/playlist/14"), ==, GEEZER_FAVOURITE_NO); /* Prefix. */
    g_assert_cmpint(geezer_controller_playlist_follow_state(c, "/playlist/15"), ==, GEEZER_FAVOURITE_NO); /* New. */
    g_assert_cmpint(geezer_controller_playlist_follow_state(c, "/playlist/13"), ==, GEEZER_FAVOURITE_UNKNOWN);
    g_assert_false(geezer_controller_manage_playlist(c, "/playlist/13", GEEZER_PLAYLIST_UNFOLLOW));
    fixture_clear(&f);
}

static void test_manage_conflicting_member(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    g_mutex_lock(&f.mutex); f.menu_denies_favourite = TRUE; g_mutex_unlock(&f.mutex);
    GeezerController *c = f.controller;
    const gchar *foreign = "/playlist/13";
    const gchar *views[] = {"/playlists", "/search/playlist?q=follow-cards", foreign};
    for (guint i = 0; i < G_N_ELEMENTS(views); ++i) {
        browse(&f, views[i], FALSE);
        g_assert_cmpint(geezer_controller_playlist_follow_state(c, foreign), ==, GEEZER_FAVOURITE_UNKNOWN);
        g_assert_false(geezer_controller_manage_playlist(c, foreign, GEEZER_PLAYLIST_FOLLOW));
        g_assert_false(geezer_controller_manage_playlist(c, foreign, GEEZER_PLAYLIST_UNFOLLOW));
    }
    g_assert_cmpuint(f.playlist_writes, ==, 0);
    fixture_clear(&f);
}

static void test_manage_search_identity(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    observe_playlist_jobs(&f);
    GeezerController *c = f.controller;
    const gchar *foreign = "/playlist/13";
    browse(&f, "/playlists", FALSE);
    /* Occupy the reusable page session. The new search worker verifies a
     * different account, for which the very same card also looks foreign. */
    guint busy = gate_add(&f, "search:hold");
    geezer_controller_browse(c, "/search/track?q=hold", FALSE);
    WAIT_UNTIL(gate_entered(&f, busy));
    g_mutex_lock(&f.mutex); f.verified_id_override = 44; g_mutex_unlock(&f.mutex);
    guint searches = search_calls(&f);
    geezer_controller_browse(c, "/search/playlist?q=follow-cards", FALSE);
    WAIT_UNTIL(!geezer_controller_browsing(c));
    g_assert_cmpuint(f.errors, ==, 1);
    g_assert_cmpuint(search_calls(&f), ==, searches);
    g_assert_cmpstr(geezer_controller_path(c), ==, "/playlists");
    f.errors = 0;
    gate_release(&f, busy);
    WAIT_UNTIL(!read_admitted(c, GEEZER_TEST_READ_PAGE));
    g_mutex_lock(&f.mutex); f.verified_id_override = 42; g_mutex_unlock(&f.mutex);
    browse(&f, "/search/playlist?q=follow-cards", FALSE);
    g_assert_cmpint(geezer_controller_playlist_follow_state(c, foreign), ==, GEEZER_FAVOURITE_YES);
    /* Reverification can replace the account without replacing the token. A
     * fresh snapshot for 43 must not reauthorize a retained card from 42. */
    guint home = gate_add(&f, "history:0");
    g_mutex_lock(&f.mutex); f.verified_id_override = 43; g_mutex_unlock(&f.mutex);
    geezer_controller_authenticate(c);
    WAIT_UNTIL(gate_entered(&f, home));
    geezer_controller_cancel_browse(c);
    g_assert_true(geezer_controller_ensure_playlists(c));
    WAIT_UNTIL(f.publications == 2);
    g_assert_cmpint(geezer_controller_playlist_membership(c, foreign), ==, GEEZER_FAVOURITE_YES);
    g_assert_cmpint(geezer_controller_playlist_follow_state(c, foreign), ==, GEEZER_FAVOURITE_UNKNOWN);
    g_assert_false(geezer_controller_manage_playlist(c, foreign, GEEZER_PLAYLIST_UNFOLLOW));
    gate_release(&f, home);
    fixture_clear(&f);
}

static void test_manage_fallback_overlap(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    observe_playlist_jobs(&f);
    GeezerController *c = f.controller;
    browse(&f, "/playlist/12", FALSE);
    guint write = gate_add(&f, "playlist-write:delete");
    g_assert_true(geezer_controller_manage_playlist(c, "/playlist/12", GEEZER_PLAYLIST_DELETE));
    WAIT_UNTIL(gate_entered(&f, write));
    g_mutex_lock(&f.mutex); f.menu_rows = 1005; g_mutex_unlock(&f.mutex);
    guint stale = gate_add(&f, "playlist-browse");
    geezer_controller_restore_ordered(c, "/playlists", 73, 0, GEEZER_RELEASE_ORDER_RANK);
    WAIT_UNTIL(gate_entered(&f, stale));
    g_assert_null(geezer_controller_playlists(c));
    gate_release(&f, write);
    /* Still too large: the new navigation also needs a browse-only fallback. */
    guint fallback = gate_add(&f, "playlist-browse");
    WAIT_UNTIL(f.managed[GEEZER_PLAYLIST_DELETE] == 1 && gate_entered(&f, fallback));
    gate_release(&f, stale);
    WAIT_UNTIL(read_admitted(c, GEEZER_TEST_READ_PAGE) == 1);
    g_assert_true(geezer_controller_browsing(c));
    g_assert_cmpstr(geezer_controller_path(c), ==, "/playlist/12");
    g_assert_false(geezer_controller_listing(c)->playlist_owned);

    /* A picker read now qualifies before the fallback delivers. It satisfies
     * that same 73-row navigation. A late browse must not replace its prefix. */
    g_mutex_lock(&f.mutex); f.menu_rows = 80; g_mutex_unlock(&f.mutex);
    g_assert_true(geezer_controller_ensure_playlists(c));
    WAIT_UNTIL(f.publications == 1 && !geezer_controller_browsing(c));
    g_mutex_lock(&f.mutex); f.menu_rows = 0; g_mutex_unlock(&f.mutex);
    gate_release(&f, fallback);
    WAIT_UNTIL(!read_admitted(c, GEEZER_TEST_READ_PAGE));
    g_assert_cmpstr(geezer_controller_path(c), ==, "/playlists");
    assert_shared_playlist_page(c, 80, 73, TRUE);
    g_assert_cmpuint(f.playlist_writes, ==, 1);
    fixture_clear(&f);
}

static void test_manage_during_navigation_away(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    observe_playlist_jobs(&f);
    GeezerController *c = f.controller;
    browse(&f, "/playlists", FALSE);
    browse(&f, "/playlist/13", FALSE);
    guint write = gate_add(&f, "playlist-write:unfollow");
    g_assert_true(geezer_controller_manage_playlist(c, "/playlist/13", GEEZER_PLAYLIST_UNFOLLOW));
    WAIT_UNTIL(gate_entered(&f, write));
    browse(&f, "/playlists", FALSE);
    WAIT_UNTIL(f.publications == 2);
    guint away = gate_add(&f, "search:away");
    geezer_controller_browse(c, "/search/track?q=away", FALSE);
    WAIT_UNTIL(gate_entered(&f, away));
    g_mutex_lock(&f.mutex); f.menu_rows = 1; g_mutex_unlock(&f.mutex);
    gate_release(&f, write);
    WAIT_UNTIL(f.managed[GEEZER_PLAYLIST_UNFOLLOW] == 1 && f.publications == 3);
    /* Cancelling the pending destination must reveal the refreshed library,
     * not the invalidated empty page. Refreshing it cannot finish navigation. */
    g_assert_true(geezer_controller_browsing(c));
    geezer_controller_cancel_browse(c);
    gate_release(&f, away);
    WAIT_UNTIL(!read_admitted(c, GEEZER_TEST_READ_PAGE));
    g_assert_cmpstr(geezer_controller_path(c), ==, "/playlists");
    assert_shared_playlist_page(c, 1, 1, FALSE);
    fixture_clear(&f);
}

static void test_manage_lost_follow_reply(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    observe_playlist_jobs(&f);
    GeezerController *c = f.controller;
    const gchar *foreign = "/playlist/13";
    browse(&f, "/playlists", FALSE);
    browse(&f, foreign, FALSE);
    g_mutex_lock(&f.mutex); f.playlist_transport_error = TRUE; g_mutex_unlock(&f.mutex);
    f.expected_playlist_reason = "not be confirmed";
    guint write = gate_add(&f, "playlist-write:unfollow");
    g_assert_true(geezer_controller_manage_playlist(c, foreign, GEEZER_PLAYLIST_UNFOLLOW));
    WAIT_UNTIL(gate_entered(&f, write));
    g_mutex_lock(&f.mutex); f.menu_rows = 1; f.menu_error = TRUE; g_mutex_unlock(&f.mutex);
    gate_release(&f, write);
    WAIT_UNTIL(f.playlist_errors == 1 && f.menu_errors == 1);
    g_assert_null(geezer_controller_playlists(c));
    g_assert_cmpint(geezer_controller_playlist_membership(c, foreign), ==, GEEZER_FAVOURITE_UNKNOWN);
    g_assert_false(geezer_controller_manage_playlist(c, foreign, GEEZER_PLAYLIST_FOLLOW));
    g_assert_false(geezer_controller_manage_playlist(c, foreign, GEEZER_PLAYLIST_UNFOLLOW));
    g_mutex_lock(&f.mutex); f.menu_error = FALSE; g_mutex_unlock(&f.mutex);
    g_assert_true(geezer_controller_ensure_playlists(c));
    WAIT_UNTIL(f.publications == 2);
    g_assert_cmpint(geezer_controller_playlist_membership(c, foreign), ==, GEEZER_FAVOURITE_NO);
    g_assert_cmpuint(f.managed[GEEZER_PLAYLIST_UNFOLLOW], ==, 0);
    g_assert_cmpuint(f.playlist_writes, ==, 1);
    fixture_clear(&f);
}

static void test_manage_stale_account(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    observe_playlist_jobs(&f);
    GeezerController *c = f.controller;
    browse(&f, "/playlist/12", FALSE);
    guint write = gate_add(&f, "playlist-write:delete");
    g_assert_true(geezer_controller_manage_playlist(c, "/playlist/12", GEEZER_PLAYLIST_DELETE));
    WAIT_UNTIL(gate_entered(&f, write));
    GeezerConfig config = {.arl=(gchar *)other_token};
    geezer_controller_set_account(c, &config);
    WAIT_UNTIL(!g_strcmp0(geezer_controller_account_id(c), "43") && !geezer_controller_browsing(c));
    browse(&f, "/playlists", FALSE);
    browse(&f, "/playlist/13", FALSE);
    g_assert_true(geezer_controller_listing(c)->playlist_owned);
    g_assert_false(geezer_controller_manage_playlist(c, "/playlist/13", GEEZER_PLAYLIST_DELETE));
    gate_release(&f, write);
    /* An accepted track edit proves the obsolete write has finished delivery. */
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while (!geezer_controller_edit_playlist_track(c, "/playlist/13", "/track/101", TRUE)) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        pump(2);
    }
    fixture_clear(&f);
    g_assert_cmpuint(f.menu_invalidations, ==, 0);
    g_assert_cmpuint(f.managed[GEEZER_PLAYLIST_DELETE], ==, 0);
    g_assert_cmpuint(f.playlist_errors, ==, 0);
    g_assert_cmpuint(f.menu_reads, ==, 1);
}

static void restore_on_first_publication(GeezerController *c, Fixture *f)
{
    if (f->publications == 1) geezer_controller_restore_ordered(c, "/playlists", 73, 0, GEEZER_RELEASE_ORDER_RANK);
}

static void test_shared_playlists(gconstpointer data)
{
    Fixture f;
    fixture_init(&f, TRUE);
    observe_playlist_jobs(&f);
    GeezerController *c = f.controller;
    g_mutex_lock(&f.mutex); f.menu_rows = 125; g_mutex_unlock(&f.mutex);
    guint held = gate_add(&f, "playlist-menu");
    gboolean menu_first = GPOINTER_TO_INT(data);
    if (menu_first) {
        g_signal_connect(c, "playlists-changed", G_CALLBACK(restore_on_first_publication), &f);
        g_assert_true(geezer_controller_ensure_playlists(c));
    } else geezer_controller_browse(c, "/playlists", FALSE);
    WAIT_UNTIL(gate_entered(&f, held));
    geezer_controller_restore_ordered(c, "/playlists", menu_first ? 50 : 73, 0, GEEZER_RELEASE_ORDER_RANK);
    g_assert_true(geezer_controller_browsing(c));
    gate_release(&f, held);
    /* The worker may finish, but nobody has delivered the snapshot yet. */
    for (guint i = 0; i < 10; ++i) g_assert_true(geezer_controller_ensure_playlists(c));
    g_assert_null(geezer_controller_playlists(c));
    WAIT_UNTIL(!geezer_controller_browsing(c));
    g_assert_cmpuint(f.publications, ==, 1);
    assert_shared_playlist_page(c, 125, 73, TRUE);
    guint64 generation = geezer_controller_listing_generation(c);
    geezer_controller_browse(c, "/playlists", TRUE);
    assert_shared_playlist_page(c, 125, 123, TRUE);
    geezer_controller_browse(c, "/playlists", TRUE);
    assert_shared_playlist_page(c, 125, 125, FALSE);
    g_assert_cmpuint(geezer_controller_listing_generation(c), ==, generation);
    g_assert_true(geezer_controller_ensure_playlists(c));
    g_assert_cmpuint(f.menu_reads, ==, 1);

    /* Both cold paths now have the same snapshot. Exercise warm refresh once. */
    if (menu_first) {
        fixture_clear(&f);
        return;
    }
    browse(&f, "/search/track?q=elsewhere", FALSE);
    held = gate_add(&f, "playlist-menu");
    geezer_controller_browse(c, "/playlists", FALSE);
    g_assert_false(geezer_controller_browsing(c));
    g_assert_cmpstr(geezer_controller_path(c), ==, "/playlists");
    assert_shared_playlist_page(c, 125, 50, TRUE);
    WAIT_UNTIL(gate_entered(&f, held));
    geezer_controller_restore_ordered(c, "/playlists", 86, 0, GEEZER_RELEASE_ORDER_RANK);
    assert_shared_playlist_page(c, 125, 86, TRUE);
    g_assert_true(geezer_controller_ensure_playlists(c));
    geezer_controller_browse(c, "/playlists", TRUE);
    assert_shared_playlist_page(c, 125, 125, FALSE);
    g_mutex_lock(&f.mutex); f.menu_rows = 107; g_mutex_unlock(&f.mutex);
    gate_release(&f, held);
    WAIT_UNTIL(f.publications == 2);
    assert_shared_playlist_page(c, 107, 107, FALSE);
    g_assert_cmpuint(f.menu_reads, ==, 2);
    /* Same-page refresh after delivery must start another read. */
    geezer_controller_restore_ordered(c, "/playlists", 75, 0, GEEZER_RELEASE_ORDER_RANK);
    assert_shared_playlist_page(c, 107, 75, TRUE);
    WAIT_UNTIL(f.publications == 3);
    assert_shared_playlist_page(c, 107, 75, TRUE);
    g_assert_cmpuint(f.menu_reads, ==, 3);
    fixture_clear(&f);
}

static void assert_playlist_indices(const GeezerListing *page, gint first, gint step)
{
    for (gsize i = 0; i < page->playlist_shown; ++i, first += step)
        g_assert_cmpuint(page->playlist_order[i], ==, (guint)first);
}

static void test_playlist_filter_pages(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    observe_playlist_jobs(&f);
    GeezerController *c = f.controller;
    g_mutex_lock(&f.mutex); f.menu_rows = 200; g_mutex_unlock(&f.mutex);
    browse(&f, "/playlists", FALSE);
    const GeezerListing *page = geezer_controller_listing(c), *picker = geezer_controller_playlists(c);
    assert_shared_playlist_page(c, 200, 50, TRUE);
    assert_playlist_indices(page, 0, 1);
    g_assert_cmpint(geezer_controller_playlist_follow_state(c, "/playlist/13"), ==, GEEZER_FAVOURITE_YES);
    g_assert_cmpint(geezer_controller_playlist_membership(c, "/playlist/1101"), ==, GEEZER_FAVOURITE_YES);
    g_assert_false(geezer_controller_manage_playlist(c, "/playlist/1101", GEEZER_PLAYLIST_UNFOLLOW)); /* Unpublished. */
    guint changes = f.listing_changes, requests = f.requests;
    guint64 generation = geezer_controller_listing_generation(c);
    geezer_controller_set_playlist_view(c, GEEZER_PLAYLIST_PERSONAL, GEEZER_CATALOGUE_SORT_ADDED);
    g_assert_cmpuint(f.listing_changes, ==, changes + 1);
    geezer_controller_set_playlist_view(c, GEEZER_PLAYLIST_PERSONAL, GEEZER_CATALOGUE_SORT_ADDED);
    g_assert_cmpuint(f.listing_changes, ==, changes + 1);
    assert_shared_playlist_page(c, 200, 50, TRUE);
    assert_playlist_indices(page, 0, 2);
    g_assert_null(geezer_controller_deletable_playlist(c, "/playlist/1100")); /* Next personal card. */
    g_assert_cmpint(geezer_controller_playlist_follow_state(c, "/playlist/13"), ==, GEEZER_FAVOURITE_UNKNOWN);
    g_assert_false(geezer_controller_manage_playlist(c, "/playlist/13", GEEZER_PLAYLIST_UNFOLLOW)); /* Filtered. */
    geezer_controller_browse(c, "/playlists", TRUE);
    assert_shared_playlist_page(c, 200, 100, FALSE);
    assert_playlist_indices(page, 0, 2);
    g_assert_cmpstr(geezer_controller_deletable_playlist(c, "/playlist/1100"), ==, "Fixture list");
    geezer_controller_set_playlist_view(c, GEEZER_PLAYLIST_ADDED, GEEZER_CATALOGUE_SORT_ADDED);
    assert_shared_playlist_page(c, 200, 100, FALSE); /* Keep the expanded card budget. */
    assert_playlist_indices(page, 1, 2);
    g_assert_null(geezer_controller_deletable_playlist(c, "/playlist/1100"));
    g_assert_false(geezer_controller_manage_playlist(c, "/playlist/1100", GEEZER_PLAYLIST_DELETE));
    g_assert_cmpint(geezer_controller_playlist_follow_state(c, "/playlist/1101"), ==, GEEZER_FAVOURITE_YES);
    geezer_controller_set_playlist_view(c, GEEZER_PLAYLIST_ADDED, GEEZER_CATALOGUE_SORT_TITLE_ASC);
    assert_shared_playlist_page(c, 200, 100, FALSE);
    g_assert_cmpuint(page->playlist_order[99], ==, 1); /* Long mix follows the Fixture lists. */
    g_assert_true(geezer_controller_ensure_playlists(c));
    g_assert_true(geezer_controller_playlists(c) == picker && page->entries == picker->entries);
    g_assert_cmpuint(picker->length, ==, 200);
    g_assert_cmpstr(picker->entries[100].path, ==, "/playlist/1100");
    g_assert_true(picker->entries[100].playlist_owned);
    g_assert_cmpint(geezer_controller_playlist_membership(c, "/playlist/1100"), ==, GEEZER_FAVOURITE_YES);
    g_assert_cmpuint(geezer_controller_listing_generation(c), ==, generation);
    fixture_clear(&f);
    g_assert_cmpuint(f.requests, ==, requests);
    g_assert_cmpuint(f.publications, ==, 1);
}

static void test_playlist_cross_page_sort_actions(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    observe_playlist_jobs(&f);
    GeezerController *c = f.controller;
    g_mutex_lock(&f.mutex); f.menu_rows = 80; f.menu_dates = TRUE; g_mutex_unlock(&f.mutex);
    browse(&f, "/playlists", FALSE);
    const GeezerListing *page = geezer_controller_listing(c), *picker = geezer_controller_playlists(c);
    assert_shared_playlist_page(c, 80, 50, TRUE);
    assert_playlist_indices(page, 79, -1);

    /* Raw 78/79 are on screen; raw 0/1 are still picker members but not cards. */
    g_assert_cmpstr(geezer_controller_deletable_playlist(c, "/playlist/1078"), ==, "Fixture list");
    g_assert_cmpint(geezer_controller_playlist_follow_state(c, "/playlist/1079"), ==, GEEZER_FAVOURITE_YES);
    g_assert_null(geezer_controller_deletable_playlist(c, "/playlist/12"));
    g_assert_cmpint(geezer_controller_playlist_membership(c, "/playlist/13"), ==, GEEZER_FAVOURITE_YES);
    g_assert_cmpint(geezer_controller_playlist_follow_state(c, "/playlist/13"), ==, GEEZER_FAVOURITE_UNKNOWN);
    g_assert_false(geezer_controller_manage_playlist(c, "/playlist/12", GEEZER_PLAYLIST_DELETE));
    g_assert_false(geezer_controller_manage_playlist(c, "/playlist/13", GEEZER_PLAYLIST_UNFOLLOW));

    geezer_controller_set_playlist_view(c, GEEZER_PLAYLIST_PERSONAL, GEEZER_CATALOGUE_SORT_PLAYLIST_UPDATED);
    assert_shared_playlist_page(c, 80, 40, FALSE);
    g_assert_cmpuint(page->playlist_order[0], ==, 2); /* Neither first by creation nor first by provider. */
    g_assert_cmpint(geezer_controller_playlist_follow_state(c, "/playlist/1079"), ==, GEEZER_FAVOURITE_UNKNOWN);
    geezer_controller_set_playlist_view(c, GEEZER_PLAYLIST_ADDED, GEEZER_CATALOGUE_SORT_PLAYLIST_UPDATED);
    assert_shared_playlist_page(c, 80, 40, FALSE);
    assert_playlist_indices(page, 79, -2);
    g_assert_null(geezer_controller_deletable_playlist(c, "/playlist/1078"));

    const GeezerCatalogueSort normalized[] = {
        GEEZER_CATALOGUE_SORT_PROVIDER, GEEZER_CATALOGUE_SORT_PLAYLIST_UPDATED,
        GEEZER_CATALOGUE_SORT_TITLE_DESC, GEEZER_CATALOGUE_SORT_COUNT
    };
    for (guint i = 0; i < G_N_ELEMENTS(normalized); ++i) {
        /* Start each normalization from a distinguishable, supported order. */
        geezer_controller_set_playlist_view(c, GEEZER_PLAYLIST_ALL, GEEZER_CATALOGUE_SORT_TITLE_ASC);
        assert_shared_playlist_page(c, 80, 50, TRUE);
        g_assert_cmpuint(page->playlist_order[0], ==, 0);
        g_assert_cmpuint(page->playlist_order[1], ==, 2);
        g_assert_cmpstr(geezer_controller_deletable_playlist(c, "/playlist/12"), ==, "Evening selection");
        geezer_controller_set_playlist_view(c, GEEZER_PLAYLIST_ALL, normalized[i]);
        assert_shared_playlist_page(c, 80, 50, TRUE);
        assert_playlist_indices(page, 79, -1);
    }
    g_assert_true(geezer_controller_playlists(c) == picker);
    assert_picker_entries(c);
    fixture_clear(&f);
    g_assert_cmpuint(f.publications, ==, 1);
    g_assert_cmpuint(f.menu_reads, ==, 1);
    g_assert_cmpuint(f.browse_menu_reads, ==, 0);
    g_assert_cmpuint(f.playlist_writes, ==, 0);
}

static void test_playlist_filter_restore(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    observe_playlist_jobs(&f);
    GeezerController *c = f.controller;
    const GeezerListing *page = geezer_controller_listing(c);
    g_mutex_lock(&f.mutex); f.menu_rows = 401; f.menu_dates = TRUE; g_mutex_unlock(&f.mutex);
    guint changes = f.listing_changes;
    /* UI sets the view on the outgoing page before restoring history. */
    geezer_controller_set_playlist_view(c, GEEZER_PLAYLIST_ADDED, GEEZER_CATALOGUE_SORT_ADDED);
    g_assert_cmpuint(f.listing_changes, ==, changes);
    geezer_controller_restore_ordered(c, "/playlists", 50, 0, GEEZER_RELEASE_ORDER_RANK);
    WAIT_UNTIL(f.publications == 1 && !geezer_controller_browsing(c));
    assert_shared_playlist_page(c, 401, 50, TRUE);
    assert_playlist_indices(page, 399, -2);

    guint refresh = gate_add(&f, "playlist-menu");
    geezer_controller_restore_ordered(c, "/playlists", 137, 0, GEEZER_RELEASE_ORDER_RANK);
    assert_shared_playlist_page(c, 401, 137, TRUE); /* 137 matching cards, not 137 provider rows. */
    assert_playlist_indices(page, 399, -2);
    WAIT_UNTIL(gate_entered(&f, refresh));
    geezer_controller_browse(c, "/playlists", TRUE);
    assert_shared_playlist_page(c, 401, 187, TRUE);
    assert_playlist_indices(page, 399, -2);
    geezer_controller_set_playlist_view(c, GEEZER_PLAYLIST_PERSONAL, GEEZER_CATALOGUE_SORT_ADDED);
    assert_shared_playlist_page(c, 401, 187, TRUE);
    assert_playlist_indices(page, 400, -2);
    g_mutex_lock(&f.mutex); f.menu_rows = 403; g_mutex_unlock(&f.mutex);
    gate_release(&f, refresh);
    WAIT_UNTIL(f.publications == 2);
    /* New snapshot, but the latest filter and expanded budget still apply. */
    assert_shared_playlist_page(c, 403, 187, TRUE);
    assert_playlist_indices(page, 402, -2);
    g_assert_cmpuint(f.menu_reads, ==, 2);
    g_assert_cmpuint(f.browse_menu_reads, ==, 0);

    geezer_controller_set_playlist_view(c, GEEZER_PLAYLIST_ADDED, GEEZER_CATALOGUE_SORT_ADDED);
    GeezerConfig other = {.arl=(gchar *)other_token};
    geezer_controller_set_account(c, &other);
    WAIT_UNTIL(!g_strcmp0(geezer_controller_account_id(c), "43") && !geezer_controller_browsing(c));
    browse(&f, "/playlists", FALSE);
    assert_shared_playlist_page(c, 403, 50, TRUE); /* New account starts in All. */
    assert_playlist_indices(page, 0, 1); /* Dates supplied for account 42 don't apply to 43. */
    g_assert_nonnull(geezer_controller_deletable_playlist(c, "/playlist/13"));
    fixture_clear(&f);
}

static void test_playlist_browse_slices(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    observe_playlist_jobs(&f);
    GeezerController *c = f.controller;
    const GeezerListing *page = geezer_controller_listing(c);
    g_mutex_lock(&f.mutex); f.menu_rows = 1005; g_mutex_unlock(&f.mutex);
    browse(&f, "/playlists", FALSE);
    guint64 generation = geezer_controller_listing_generation(c);
    for (guint i = 1; i <= 21; ++i) {
        if (i > 1) browse(&f, "/playlists", TRUE);
        g_assert_cmpuint(page->length, ==, MIN(i * 50, 1005u));
        g_assert_cmpint(page->has_more, ==, i < 21);
        g_assert_false(geezer_listing_find_more(page));
        g_assert_null(page->playlist_order);
        g_assert_cmpuint(geezer_controller_listing_generation(c), ==, generation);
        g_assert_null(geezer_controller_playlists(c));
        g_assert_cmpint(geezer_controller_playlist_membership(c, "/playlist/13"), ==, GEEZER_FAVOURITE_UNKNOWN);
        g_assert_null(geezer_controller_deletable_playlist(c, "/playlist/12"));
    }
    g_assert_cmpuint(f.menu_reads, ==, 1);
    g_assert_cmpuint(f.browse_menu_reads, ==, 1);
    for (guint i = 0; i < page->length; ++i) {
        g_autofree gchar *path = g_strdup_printf("/playlist/%u", i < 2 ? 12 + i : 1000 + i);
        g_assert_cmpstr(page->entries[i].path, ==, path);
        g_assert_false(page->entries[i].playlist_followable || page->entries[i].playlist_owned);
    }
    /* A new visit must not reuse a previous response, even with the same listener. */
    browse(&f, "/search/track?q=away", FALSE);
    g_mutex_lock(&f.mutex); f.menu_rows = 1003; g_mutex_unlock(&f.mutex);
    geezer_controller_restore_ordered(c, "/playlists", 1004, 0, GEEZER_RELEASE_ORDER_RANK);
    WAIT_UNTIL(!geezer_controller_browsing(c));
    g_assert_cmpuint(f.browse_menu_reads, ==, 2);
    g_assert_cmpuint(page->length, ==, 1003);
    g_assert_false(page->has_more);
    fixture_clear(&f);
}

static void test_playlist_browse_bound(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    observe_playlist_jobs(&f);
    GeezerController *c = f.controller;
    const GeezerListing *page = geezer_controller_listing(c);
    g_mutex_lock(&f.mutex);
    f.menu_rows = GEEZER_BROWSE_LIMIT + 1;
    f.menu_hidden = TRUE;
    g_mutex_unlock(&f.mutex);
    browse(&f, "/playlists", FALSE);
    const GeezerEntry *allocation = page->entries;
    g_assert_cmpuint(page->length, ==, 50);
    g_assert_cmpuint(page->buffered, ==, GEEZER_BROWSE_LIMIT - 2);
    g_assert_cmpuint(geezer_listing_retained(page), ==, 50); /* No hidden selection/Find projection. */
    g_assert_cmpstr(page->entries[0].path, ==, "/playlist/13");
    g_assert_cmpstr(page->entries[49].path, ==, "/playlist/1051");
    for (guint i = 1; i < 200; ++i) {
        browse(&f, "/playlists", TRUE);
        g_assert_true(page->entries == allocation);
        g_assert_cmpuint(page->length, ==, MIN((i + 1) * 50, GEEZER_BROWSE_LIMIT - 2));
    }
    g_assert_false(page->has_more);
    g_assert_true(page->saved_partial);
    g_assert_nonnull(page->notice);
    g_assert_cmpstr(page->entries[page->length - 1].path, ==, "/playlist/10999");
    g_assert_cmpuint(f.menu_reads, ==, 1);
    g_assert_cmpuint(f.browse_menu_reads, ==, 1);
    g_assert_null(geezer_controller_playlists(c));
    g_test_message("%zu bytes of entry storage at the raw cap, excluding strings (%zu published)",
        sizeof *allocation * GEEZER_BROWSE_LIMIT, page->buffered);
    browse(&f, "/search/track?q=away", FALSE);
    g_assert_cmpuint(page->buffered, ==, 0);
    g_mutex_lock(&f.mutex); f.menu_rows = 1001; f.menu_omits_total = TRUE; g_mutex_unlock(&f.mutex);
    browse(&f, "/playlists", FALSE);
    g_assert_true(page->saved_partial);
    g_assert_cmpuint(page->buffered, ==, 999);
    GeezerConfig other = {.arl=(gchar *)other_token};
    geezer_controller_set_account(c, &other);
    g_assert_cmpuint(page->buffered, ==, 0);
    WAIT_UNTIL(!g_strcmp0(geezer_controller_account_id(c), "43") && !geezer_controller_browsing(c));
    fixture_clear(&f);
}

static void test_playlist_browse_invalidation(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    observe_playlist_jobs(&f);
    GeezerController *c = f.controller;
    const GeezerListing *page = geezer_controller_listing(c);
    g_mutex_lock(&f.mutex); f.menu_rows = 1005; g_mutex_unlock(&f.mutex);
    browse(&f, "/playlists", FALSE);
    g_assert_false(page->saved_partial);
    /* Refresh can fail. Keep visible rows, but never reveal the old tail. */
    g_mutex_lock(&f.mutex); f.menu_error = TRUE; g_mutex_unlock(&f.mutex);
    geezer_controller_browse(c, "/playlists", FALSE);
    WAIT_UNTIL(!geezer_controller_browsing(c));
    g_assert_cmpuint(f.errors, ==, 1);
    f.errors = 0;
    g_assert_cmpuint(page->length, ==, 50);
    g_mutex_lock(&f.mutex); f.menu_error = FALSE; f.menu_rows = 1003; g_mutex_unlock(&f.mutex);
    browse(&f, "/playlists", TRUE);
    g_assert_cmpuint(f.browse_menu_reads, ==, 2);
    g_assert_cmpuint(page->buffered, ==, 1003);
    g_assert_cmpuint(page->length, ==, 100);
    /* A song edit can change modification dates and counts, even though
     * this view cannot itself supply a destination for that edit. */
    g_assert_true(geezer_controller_edit_playlist_track(c, "/playlist/12", "/track/101", TRUE));
    WAIT_UNTIL(f.confirmed_adds == 1);
    g_mutex_lock(&f.mutex); f.menu_rows = 1002; g_mutex_unlock(&f.mutex);
    browse(&f, "/playlists", TRUE);
    g_assert_cmpuint(f.browse_menu_reads, ==, 3);
    g_assert_cmpuint(page->buffered, ==, 1002);
    g_assert_cmpuint(page->length, ==, 150);

    guint held = gate_add(&f, "playlist-browse");
    geezer_controller_browse(c, "/playlists", FALSE);
    WAIT_UNTIL(gate_entered(&f, held));
    g_assert_true(geezer_controller_edit_playlist_track(c, "/playlist/12", "/track/102", TRUE));
    WAIT_UNTIL(f.confirmed_adds == 2);
    gate_release(&f, held);
    WAIT_UNTIL(!geezer_controller_browsing(c));
    g_assert_true(page->edited);
    g_assert_cmpuint(page->length, ==, 50);
    browse(&f, "/playlists", TRUE);
    g_assert_cmpuint(page->length, ==, 100);
    g_assert_false(page->edited);
    g_assert_cmpuint(f.browse_menu_reads, ==, 5);
    g_assert_cmpuint(f.playlist_writes, ==, 2);
    g_assert_null(geezer_controller_playlists(c));
    fixture_clear(&f);
}

static void test_playlist_browse_only(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    observe_playlist_jobs(&f);
    GeezerController *c = f.controller;
    const GeezerListing *page = geezer_controller_listing(c);
    g_mutex_lock(&f.mutex); f.menu_rows = 1005; g_mutex_unlock(&f.mutex);
    /* A picker-only rejection does not read the wider menu. An interested
     * browse restores its exact prefix without retrying the picker per page. */
    g_assert_true(geezer_controller_ensure_playlists(c));
    WAIT_UNTIL(f.menu_errors == 1);
    g_assert_cmpuint(f.browse_menu_reads, ==, 0);
    browse(&f, "/playlists", FALSE);
    g_assert_cmpuint(page->length, ==, 50);
    g_assert_true(page->has_more);
    g_assert_null(page->playlist_order);
    guint changes = f.listing_changes;
    geezer_controller_set_playlist_view(c, GEEZER_PLAYLIST_ADDED, GEEZER_CATALOGUE_SORT_TITLE_ASC);
    g_assert_cmpuint(f.listing_changes, ==, changes); /* UI projects only the loaded browse-only rows. */
    g_assert_cmpuint(page->length, ==, 50);
    g_assert_true(page->has_more);
    geezer_controller_restore_ordered(c, "/playlists", 980, 0, GEEZER_RELEASE_ORDER_RANK);
    WAIT_UNTIL(!geezer_controller_browsing(c));
    g_assert_cmpuint(page->length, ==, 980);
    g_assert_null(page->playlist_order);
    browse(&f, "/playlists", TRUE);
    g_assert_cmpuint(page->length, ==, 1005);
    g_assert_null(page->playlist_order);
    g_assert_cmpstr(page->entries[980].path, ==, "/playlist/1980");
    g_assert_cmpstr(page->entries[1004].path, ==, "/playlist/2004");
    g_assert_false(page->has_more);
    for (gsize i = 0; i < page->length; ++i) g_assert_false(page->entries[i].playlist_owned);
    g_assert_null(geezer_controller_playlists(c));
    g_assert_cmpuint(f.publications, ==, 0);
    g_assert_cmpuint(f.menu_reads, ==, 3);
    g_assert_cmpuint(f.browse_menu_reads, ==, 2); /* First visit and explicit restore, not Load More. */
    g_assert_cmpint(geezer_controller_playlist_follow_state(c, "/playlist/13"), ==, GEEZER_FAVOURITE_UNKNOWN);
    g_assert_false(geezer_controller_manage_playlist(c, "/playlist/13", GEEZER_PLAYLIST_UNFOLLOW));

    /* A later good refresh upgrades both consumers; a subsequent policy
     * rejection keeps those same rows, not a browse-only replacement. */
    g_mutex_lock(&f.mutex); f.menu_rows = 2; g_mutex_unlock(&f.mutex);
    browse(&f, "/playlists", FALSE);
    const GeezerListing *good = geezer_controller_playlists(c);
    assert_shared_playlist_page(c, 2, 1, FALSE);
    g_assert_cmpuint(page->playlist_order[0], ==, 1);
    g_mutex_lock(&f.mutex); f.menu_rows = 1005; g_mutex_unlock(&f.mutex);
    browse(&f, "/playlists", FALSE);
    WAIT_UNTIL(f.menu_errors == 4);
    g_assert_true(geezer_controller_playlists(c) == good);
    g_assert_cmpint(geezer_controller_playlist_membership(c, "/playlist/13"), ==, GEEZER_FAVOURITE_UNKNOWN);
    g_assert_false(geezer_controller_manage_playlist(c, "/playlist/13", GEEZER_PLAYLIST_UNFOLLOW));
    g_assert_true(page->entries == good->entries);
    fixture_clear(&f);
    g_assert_cmpuint(f.browse_menu_reads, ==, 2);
    g_assert_cmpuint(f.playlist_writes, ==, 0);
}

static void test_playlist_fallback_superseded(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    observe_playlist_jobs(&f);
    g_mutex_lock(&f.mutex); f.menu_rows = 1005; g_mutex_unlock(&f.mutex);
    guint held = gate_add(&f, "playlist-browse");
    geezer_controller_browse(f.controller, "/playlists", FALSE);
    WAIT_UNTIL(gate_entered(&f, held));
    browse(&f, "/search/track?q=newer", FALSE);
    guint changes = f.listing_changes;
    gate_release(&f, held);
    WAIT_UNTIL(!read_admitted(f.controller, GEEZER_TEST_READ_PAGE));
    g_assert_cmpstr(geezer_controller_path(f.controller), ==, "/search/track?q=newer");
    g_assert_cmpuint(f.listing_changes, ==, changes);
    g_assert_cmpuint(f.publications, ==, 0);
    fixture_clear(&f);
}

static void test_playlist_fallback_wrong_user(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    observe_playlist_jobs(&f);
    /* Occupy the idle page session. The separate fallback worker will have
     * to authenticate after the strict request has verified the original user. */
    guint busy = gate_add(&f, "search:hold"), strict = gate_add(&f, "playlist-menu");
    geezer_controller_browse(f.controller, "/search/track?q=hold", FALSE);
    WAIT_UNTIL(gate_entered(&f, busy));
    geezer_controller_browse(f.controller, "/playlists", FALSE);
    WAIT_UNTIL(gate_entered(&f, strict));
    g_mutex_lock(&f.mutex);
    f.menu_rows = 1005;
    f.verified_id_override = 43;
    g_mutex_unlock(&f.mutex);
    gate_release(&f, strict);
    WAIT_UNTIL(!geezer_controller_browsing(f.controller));
    g_assert_nonnull(strstr(f.last_error, "different Deezer account"));
    g_assert_cmpuint(f.browse_menu_reads, ==, 0);
    g_assert_null(geezer_controller_playlists(f.controller));
    g_assert_cmpstr(geezer_controller_path(f.controller), ==, "/");
    fixture_clear(&f);
}

static void test_playlists_error_empty(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    observe_playlist_jobs(&f);
    GeezerController *c = f.controller;
    g_mutex_lock(&f.mutex); f.menu_error = TRUE; g_mutex_unlock(&f.mutex);
    geezer_controller_browse(c, "/playlists", FALSE);
    WAIT_UNTIL(!geezer_controller_browsing(c));
    g_assert_cmpuint(f.menu_errors, ==, 1);
    g_assert_cmpuint(f.errors, ==, 1);
    g_assert_cmpstr(f.last_error, ==, "Your playlists could not be loaded.");
    g_assert_cmpstr(geezer_controller_path(c), ==, "/");
    g_assert_null(geezer_controller_playlists(c));
    g_mutex_lock(&f.mutex); f.menu_error = FALSE; g_mutex_unlock(&f.mutex);
    g_assert_true(geezer_controller_ensure_playlists(c));
    WAIT_UNTIL(f.publications == 1);
    const GeezerListing *good = geezer_controller_playlists(c);
    g_assert_cmpuint(good->length, ==, 2);
    g_assert_cmpint(geezer_controller_playlist_membership(c, "/playlist/13"), ==, GEEZER_FAVOURITE_YES);
    g_assert_cmpint(geezer_controller_playlist_membership(c, "/playlist/99"), ==, GEEZER_FAVOURITE_NO);
    g_mutex_lock(&f.mutex); f.menu_error = TRUE; g_mutex_unlock(&f.mutex);
    geezer_controller_browse(c, "/playlists", FALSE);
    assert_shared_playlist_page(c, 2, 2, FALSE);
    WAIT_UNTIL(f.menu_errors == 2);
    g_assert_true(geezer_controller_playlists(c) == good);
    assert_shared_playlist_page(c, 2, 2, FALSE);
    g_assert_cmpstr(good->entries[1].path, ==, "/playlist/13");
    g_assert_cmpint(geezer_controller_playlist_membership(c, "/playlist/13"), ==, GEEZER_FAVOURITE_UNKNOWN);
    g_assert_cmpint(geezer_controller_playlist_membership(c, "/playlist/99"), ==, GEEZER_FAVOURITE_UNKNOWN);
    g_assert_cmpuint(f.errors, ==, 1); /* Warm failure doesn't roll back navigation. */
    g_mutex_lock(&f.mutex); f.menu_error = FALSE; f.menu_rows = 0; g_mutex_unlock(&f.mutex);
    geezer_controller_browse(c, "/playlists", FALSE);
    WAIT_UNTIL(f.publications == 2);
    assert_shared_playlist_page(c, 0, 0, FALSE);
    g_assert_cmpint(geezer_controller_playlist_membership(c, "/playlist/13"), ==, GEEZER_FAVOURITE_NO);
    g_assert_true(geezer_controller_ensure_playlists(c));
    fixture_clear(&f);
    g_assert_cmpuint(f.menu_reads, ==, 4);
    g_assert_cmpuint(f.browse_menu_reads, ==, 0);
    g_assert_cmpuint(f.playlist_errors, ==, 0);
    g_assert_cmpuint(f.playlist_writes, ==, 0);
}

static void test_playlists_navigation(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    observe_playlist_jobs(&f);
    GeezerController *c = f.controller;
    guint held = gate_add(&f, "playlist-menu");
    geezer_controller_browse(c, "/playlists", FALSE);
    WAIT_UNTIL(gate_entered(&f, held));
    geezer_controller_cancel_browse(c);
    gate_release(&f, held);
    WAIT_UNTIL(f.publications == 1);
    g_assert_cmpstr(geezer_controller_path(c), ==, "/");
    held = gate_add(&f, "playlist-menu");
    geezer_controller_browse(c, "/playlists", FALSE);
    WAIT_UNTIL(gate_entered(&f, held));
    guint next = gate_add(&f, "search:newer");
    geezer_controller_browse(c, "/search/track?q=newer", FALSE);
    WAIT_UNTIL(gate_entered(&f, next));
    guint changes = f.listing_changes;
    geezer_controller_set_playlist_view(c, GEEZER_PLAYLIST_PERSONAL, GEEZER_CATALOGUE_SORT_PLAYLIST_UPDATED);
    g_assert_cmpuint(f.listing_changes, ==, changes); /* Do not republish over a pending navigation. */
    g_mutex_lock(&f.mutex); f.menu_rows = 1; g_mutex_unlock(&f.mutex);
    gate_release(&f, held);
    WAIT_UNTIL(f.publications == 2);
    g_assert_true(geezer_controller_browsing(c));
    g_assert_cmpuint(f.listing_changes, ==, changes);
    g_assert_cmpuint(geezer_controller_playlists(c)->length, ==, 1);
    const GeezerListing *page = geezer_controller_listing(c);
    g_assert_cmpuint(page->playlist_shown, ==, 2);
    assert_playlist_indices(page, 0, 1);
    g_assert_cmpstr(page->entries[1].title, ==, "Long mix");
    gate_release(&f, next);
    WAIT_UNTIL(!geezer_controller_browsing(c));
    g_assert_cmpstr(geezer_controller_path(c), ==, "/search/track?q=newer");
    held = gate_add(&f, "playlist-menu");
    geezer_controller_browse(c, "/playlists", FALSE);
    WAIT_UNTIL(gate_entered(&f, held));
    browse(&f, "/playlist/12", FALSE);
    gate_release(&f, held);
    WAIT_UNTIL(f.publications == 3);
    g_assert_cmpstr(geezer_controller_path(c), ==, "/playlist/12");
    fixture_clear(&f);
}

static void test_playlist_listener_mismatch(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    observe_playlist_jobs(&f);
    GeezerController *c = f.controller;
    browse(&f, "/playlist/12", FALSE);
    g_mutex_lock(&f.mutex); f.verified_id_override = 43; g_mutex_unlock(&f.mutex);
    f.expected_playlist_reason = "No change was sent. The credential belongs to a different Deezer account.";
    g_assert_true(geezer_controller_edit_playlist_track(c, "/playlist/12", "/track/101", TRUE));
    WAIT_UNTIL(f.playlist_errors == 1);
    g_assert_false(geezer_controller_listing(c)->edited);
    g_assert_true(geezer_controller_create_playlist(c, "New", NULL, GEEZER_PLAYLIST_PRIVATE, NULL));
    WAIT_UNTIL(f.playlist_errors == 2);
    fixture_clear(&f);
    g_assert_cmpuint(f.playlist_writes, ==, 0);
}

static void test_playlist_error_reasons(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    observe_playlist_jobs(&f);
    GeezerController *c = f.controller;
    f.expected_playlist_reason = "exactly once";
    g_assert_true(geezer_controller_edit_playlist_track(c, "/playlist/12", "/track/400001", FALSE));
    WAIT_UNTIL(f.playlist_errors == 1);
    /* A single matching song in a partial snapshot is no safer than a duplicate. */
    g_mutex_lock(&f.mutex); f.remove_earlier_duplicate = TRUE; g_mutex_unlock(&f.mutex);
    g_assert_true(geezer_controller_edit_playlist_track(c, "/playlist/12", "/track/400002", FALSE));
    WAIT_UNTIL(f.playlist_errors == 2);
    f.expected_playlist_reason = "own";
    g_assert_true(geezer_controller_edit_playlist_track(c, "/playlist/13", "/track/101", TRUE));
    WAIT_UNTIL(f.playlist_errors == 3);
    g_mutex_lock(&f.mutex);
    g_assert_cmpuint(f.playlist_writes, ==, 0);
    f.remove_earlier_duplicate = FALSE;
    f.playlist_write_reply = "{\"error\":[\"private-CANARY\"]}";
    g_mutex_unlock(&f.mutex);
    f.expected_playlist_reason = "rejected";
    g_assert_true(geezer_controller_edit_playlist_track(c, "/playlist/12", "/track/101", TRUE));
    WAIT_UNTIL(f.playlist_errors == 4);
    g_mutex_lock(&f.mutex); f.playlist_write_reply = "{\"results\":null}"; g_mutex_unlock(&f.mutex);
    f.expected_playlist_reason = "not be confirmed";
    g_assert_true(geezer_controller_edit_playlist_track(c, "/playlist/12", "/track/101", TRUE));
    WAIT_UNTIL(f.playlist_errors == 5);
    g_mutex_lock(&f.mutex); f.playlist_transport_error = TRUE; g_mutex_unlock(&f.mutex);
    g_assert_true(geezer_controller_edit_playlist_track(c, "/playlist/12", "/track/400002", FALSE));
    WAIT_UNTIL(f.playlist_errors == 6);
    g_mutex_lock(&f.mutex); f.auth_error = TRUE; g_mutex_unlock(&f.mutex);
    g_assert_null(geezer_controller_playlists(c));
    g_assert_cmpuint(f.menu_reads, ==, 0); /* No incidental reads on write success or failure. */
    g_assert_true(geezer_controller_ensure_playlists(c));
    WAIT_UNTIL(f.menu_errors == 1);
    g_assert_cmpuint(f.playlist_errors, ==, 6);
    fixture_clear(&f);
    g_assert_cmpuint(f.playlist_writes, ==, 3);
    g_assert_cmpuint(f.confirmed_adds + f.confirmed_removes + f.publications, ==, 0);
    g_assert_cmpuint(f.errors, ==, 0);
}

static void switch_on_publication(GeezerController *c, Fixture *f)
{
    on_playlists_changed(c, f);
    GeezerConfig replacement = {.arl=g_strdup(other_token)};
    geezer_controller_set_account(c, &replacement);
    geezer_config_clear(&replacement);
}

static void test_playlist_reentrant_delivery(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    g_signal_connect(c, "playlists-changed", G_CALLBACK(switch_on_publication), &f);
    observe_playlist_jobs(&f);
    geezer_controller_browse(c, "/playlists", FALSE);
    WAIT_UNTIL(!g_strcmp0(geezer_controller_account_id(c), "43"));
    fixture_clear(&f);
    /* The first handler invalidated account 42: its rows must not reach the second. */
    g_assert_cmpuint(f.publications, ==, 1);
    g_assert_cmpuint(f.errors, ==, 0);
}

static void assert_playlist_page_cleared(GeezerController *c, const gchar *account_id)
{
    g_assert_cmpstr(geezer_controller_account_id(c), ==, account_id);
    g_assert_cmpint(geezer_controller_authenticated(c), ==, account_id != NULL);
    g_assert_null(geezer_controller_playlists(c));
    g_assert_cmpuint(geezer_controller_listing(c)->length, ==, 0);
    g_assert_cmpuint(geezer_controller_listing(c)->playlist_shown, ==, 0);
    g_assert_null(geezer_controller_listing(c)->playlist_order);
}

static void test_playlist_verified_profile(gconstpointer data)
{
    const gchar *id = data;
    gboolean same = !strcmp(id, "42");
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    browse(&f, "/playlists", FALSE);
    const GeezerListing *snapshot = geezer_controller_playlists(c);
    g_assert_cmpstr(snapshot->entries[0].title, ==, "Evening selection");
    guint changes = f.listing_changes;
    guint home = gate_add(&f, "history:0");
    gulong handler = g_signal_connect(c, "listing-changed", G_CALLBACK(assert_playlist_page_cleared), (gpointer)id);
    g_mutex_lock(&f.mutex); f.verified_id_override = same ? 42 : 43; g_mutex_unlock(&f.mutex);
    geezer_controller_authenticate(c);
    WAIT_UNTIL(gate_entered(&f, home));
    g_assert_cmpuint(f.listing_changes, ==, changes + !same);
    if (same) g_assert_true(geezer_controller_playlists(c) == snapshot);
    g_signal_handler_disconnect(c, handler);
    gate_release(&f, home);
    WAIT_UNTIL(!geezer_controller_browsing(c));

    /* A partial header may use the menu's title only within its verified account. */
    g_mutex_lock(&f.mutex); f.partial_header = TRUE; g_mutex_unlock(&f.mutex);
    browse(&f, "/playlist/12", FALSE);
    g_assert_cmpstr(geezer_controller_listing(c)->title, ==, same ? "Evening selection" : "Playlist 12");
    fixture_clear(&f);
}

static void test_playlist_reverification(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    observe_playlist_jobs(&f);
    GeezerController *c = f.controller;
    browse(&f, "/playlists", FALSE);
    g_assert_cmpuint(f.publications, ==, 1);
    guint held = gate_add(&f, "playlist-menu");
    geezer_controller_browse(c, "/playlists", FALSE);
    WAIT_UNTIL(gate_entered(&f, held));
    /* Verification can fail and then succeed for the same ID without any
     * explicit set_account or change to the stored token. */
    guint changes = f.listing_changes;
    gulong handler = g_signal_connect(c, "listing-changed", G_CALLBACK(assert_playlist_page_cleared), NULL);
    g_mutex_lock(&f.mutex); f.auth_error = TRUE; g_mutex_unlock(&f.mutex);
    geezer_controller_authenticate(c);
    WAIT_UNTIL(!geezer_controller_authenticated(c));
    g_assert_cmpuint(f.listing_changes, ==, changes + 1);
    g_signal_handler_disconnect(c, handler);
    g_assert_cmpuint(f.errors, ==, 1); /* Authentication's own error. */
    g_assert_null(geezer_controller_playlists(c));
    g_assert_cmpuint(geezer_controller_listing(c)->length, ==, 0);
    g_assert_false(geezer_controller_ensure_playlists(c));
    g_mutex_lock(&f.mutex); f.auth_error = FALSE; f.partial_header = TRUE; g_mutex_unlock(&f.mutex);
    geezer_controller_authenticate(c);
    WAIT_UNTIL(!g_strcmp0(geezer_controller_account_id(c), "42") && !geezer_controller_browsing(c) &&
               !geezer_controller_refreshing_favourites(c));
    g_assert_null(geezer_controller_playlists(c));
    geezer_controller_browse(c, "/playlist/12", FALSE);
    WAIT_UNTIL(!geezer_controller_browsing(c));
    g_assert_cmpstr(geezer_controller_listing(c)->title, ==, "Playlist 12");
    g_mutex_lock(&f.mutex); f.partial_header = FALSE; g_mutex_unlock(&f.mutex);
    g_assert_true(geezer_controller_ensure_playlists(c));
    geezer_controller_browse(c, "/playlists", FALSE);
    g_assert_true(geezer_controller_edit_playlist_track(c, "/playlist/12", "/track/101", TRUE));
    WAIT_UNTIL(f.confirmed_adds == 1);
    g_mutex_lock(&f.mutex); g_assert_cmpuint(f.menu_reads, ==, 2); f.menu_rows = 1; g_mutex_unlock(&f.mutex);
    gate_release(&f, held);
    WAIT_UNTIL(!geezer_controller_browsing(c));
    g_assert_cmpuint(f.publications, ==, 2);
    g_assert_cmpuint(f.menu_errors, ==, 0);
    g_assert_cmpuint(f.menu_reads, ==, 3);
    assert_shared_playlist_page(c, 1, 1, FALSE);
    g_assert_cmpuint(f.playlist_errors, ==, 0);
    g_assert_cmpuint(f.errors, ==, 1);
    fixture_clear(&f);
}

static void test_profile_privacy_account_replacement(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    guint changes = 0;
    g_signal_connect(c, "profile-privacy-changed", G_CALLBACK(count_change), &changes);

    /* First replace 42 during its read; then replace 43 during its explicit write. */
    for (guint mutation = 0; mutation < 2; ++mutation) {
        guint stale = gate_add(&f, mutation ? "privacy-write" : "auth:0");
        geezer_controller_request_profile_privacy(c, mutation ? GEEZER_PROFILE_PRIVATE : GEEZER_PROFILE_UNKNOWN);
        WAIT_UNTIL(gate_entered(&f, stale));
        g_assert_cmpint(geezer_controller_can_switch(c), ==, !mutation);
        g_assert_cmpint(geezer_controller_profile_privacy(c), ==, GEEZER_PROFILE_BUSY);
        g_assert_false(geezer_controller_profile_privacy_editable(c));
        guint before = changes;
        geezer_controller_request_profile_privacy(c, mutation ? GEEZER_PROFILE_PRIVATE : GEEZER_PROFILE_PUBLIC);
        g_assert_cmpuint(changes, ==, before);

        GeezerConfig replacement = {.arl=g_strdup(mutation ? token : other_token)};
        geezer_controller_set_account(c, &replacement);
        geezer_config_clear(&replacement);
        WAIT_UNTIL(!g_strcmp0(geezer_controller_account_id(c), mutation ? "42" : "43") &&
                   !geezer_controller_browsing(c) && !geezer_controller_refreshing_favourites(c));
        g_assert_cmpint(geezer_controller_profile_privacy(c), ==, GEEZER_PROFILE_UNKNOWN);
        g_assert_false(geezer_controller_profile_privacy_editable(c));

        guint fresh = gate_add(&f, mutation ? "auth:0" : "auth:1");
        geezer_controller_request_profile_privacy(c, GEEZER_PROFILE_UNKNOWN);
        before = changes;
        gate_release(&f, stale);
        WAIT_UNTIL(gate_entered(&f, fresh)); /* The stale callback has returned its slot. */
        g_assert_cmpuint(changes, ==, before);
        g_assert_cmpint(geezer_controller_profile_privacy(c), ==, GEEZER_PROFILE_BUSY);
        g_assert_false(geezer_controller_profile_privacy_editable(c));
        geezer_controller_request_profile_privacy(c, mutation ? GEEZER_PROFILE_PUBLIC : GEEZER_PROFILE_PRIVATE);
        gate_release(&f, fresh);
        WAIT_UNTIL(geezer_controller_profile_privacy(c) != GEEZER_PROFILE_BUSY);
        g_assert_cmpint(geezer_controller_profile_privacy(c), ==, mutation ? GEEZER_PROFILE_PRIVATE : GEEZER_PROFILE_PUBLIC);
        g_assert_true(geezer_controller_profile_privacy_editable(c));
        g_assert_cmpuint(changes, ==, before + 1);
    }
    fixture_clear(&f);
    g_assert_cmpuint(f.privacy_writes, ==, 1);
}

static void test_playlist_account_switch_shutdown(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    observe_playlist_jobs(&f);
    GeezerController *c = f.controller;
    browse(&f, "/playlists", FALSE);
    guint held = gate_add(&f, "playlist-write:add");
    g_assert_true(geezer_controller_edit_playlist_track(c, "/playlist/12", "/track/101", TRUE));
    WAIT_UNTIL(gate_entered(&f, held));
    GeezerConfig replacement = {.arl=g_strdup(other_token)};
    geezer_controller_set_account(c, &replacement);
    geezer_config_clear(&replacement);
    WAIT_UNTIL(!g_strcmp0(geezer_controller_account_id(c), "43") && !geezer_controller_browsing(c) &&
               !geezer_controller_refreshing_favourites(c));
    g_assert_false(geezer_controller_edit_playlist_track(c, "/playlist/13", "/track/101", TRUE));
    g_assert_null(geezer_controller_playlists(c));
    g_assert_true(geezer_controller_ensure_playlists(c));
    WAIT_UNTIL(f.publications == 2);
    gate_release(&f, held);
    /* The stale write emits nothing; write admission reopens only after delivery. */
    held = gate_add(&f, "auth:1");
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while (!geezer_controller_edit_playlist_track(c, "/playlist/13", "/track/101", TRUE)) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        pump(2);
    }
    WAIT_UNTIL(gate_entered(&f, held));
    guint read = gate_add(&f, "playlist-menu");
    geezer_controller_browse(c, "/playlists", FALSE);
    WAIT_UNTIL(gate_entered(&f, read));
    geezer_controller_prepare_shutdown(c);
    g_assert_null(geezer_controller_playlists(c));
    g_assert_cmpuint(geezer_controller_listing(c)->length, ==, 0);
    g_assert_false(geezer_controller_ensure_playlists(c));
    g_assert_false(geezer_controller_edit_playlist_track(c, "/playlist/13", "/track/101", TRUE));
    fixture_clear(&f); /* Releases the gate and waits for actual task/controller destruction. */
    g_assert_cmpuint(f.playlist_writes, ==, 1);
    g_assert_cmpuint(f.confirmed_adds, ==, 0);
    g_assert_cmpuint(f.confirmed_removes, ==, 0);
    g_assert_cmpuint(f.publications, ==, 2);
    g_assert_cmpuint(f.menu_errors, ==, 0);
    g_assert_cmpuint(f.playlist_errors, ==, 0);
    g_assert_cmpuint(f.errors, ==, 0);
}

static void test_favourites_initial_sync(void)
{
    Fixture fixture;
    fixture_init(&fixture, FALSE);
    GeezerController *controller = fixture.controller;
    remote_favourite(&fixture, 0, "/track/101", TRUE);
    remote_favourite(&fixture, 0, "/album/201", TRUE);
    remote_favourite(&fixture, 0, "/artist/301", TRUE);
    guint held = gate_add(&fixture, "favourites:albums:0");
    geezer_controller_authenticate(controller);
    WAIT_UNTIL(gate_entered(&fixture, held));
    g_assert_true(geezer_controller_authenticated(controller));
    g_assert_true(geezer_controller_refreshing_favourites(controller));
    guint reads = favourite_requests(&fixture, FALSE);
    for (guint i = 0; i < 100; ++i) {
        g_assert_cmpint(geezer_controller_favourite_state(controller, "/track/101"), ==, GEEZER_FAVOURITE_UNKNOWN);
        g_assert_cmpint(geezer_controller_favourite_state(controller, "/track/102"), ==, GEEZER_FAVOURITE_UNKNOWN);
    }
    g_assert_cmpuint(favourite_requests(&fixture, FALSE), ==, reads); /* Queries are cache-only. */
    g_assert_cmpuint(favourite_requests(&fixture, TRUE), ==, 0);
    gate_release(&fixture, held);
    WAIT_UNTIL(!geezer_controller_refreshing_favourites(controller));
    const gchar *saved[] = {"/track/000101", "/album/201", "/artist/301"};
    for (guint i = 0; i < G_N_ELEMENTS(saved); ++i)
        g_assert_cmpint(geezer_controller_favourite_state(controller, saved[i]), ==, GEEZER_FAVOURITE_YES);
    g_assert_cmpint(geezer_controller_favourite_state(controller, "/track/102"), ==, GEEZER_FAVOURITE_NO);
    const gchar *invalid[] = {NULL, "/artist/301/top", "/playlist/55", "file:///track.wav", "/track/0"};
    for (guint i = 0; i < G_N_ELEMENTS(invalid); ++i)
        g_assert_cmpint(geezer_controller_favourite_state(controller, invalid[i]), ==, GEEZER_FAVOURITE_UNKNOWN);
    g_assert_cmpuint(fixture.favourite_refreshes, ==, 1);

    remote_favourite(&fixture, 0, "/track/101", FALSE);
    remote_favourite(&fixture, 0, "/track/102", TRUE);
    held = gate_add(&fixture, "favourites:tracks:0");
    reads = favourite_requests(&fixture, FALSE);
    geezer_controller_refresh_favourites(controller);
    WAIT_UNTIL(gate_entered(&fixture, held));
    for (guint i = 0; i < 10; ++i) geezer_controller_refresh_favourites(controller);
    g_assert_cmpint(geezer_controller_favourite_state(controller, "/track/101"), ==, GEEZER_FAVOURITE_YES);
    gate_release(&fixture, held);
    WAIT_UNTIL(!geezer_controller_refreshing_favourites(controller));
    g_assert_cmpuint(favourite_requests(&fixture, FALSE), ==, reads + 3);
    g_assert_cmpint(geezer_controller_favourite_state(controller, "/track/101"), ==, GEEZER_FAVOURITE_NO);
    g_assert_cmpint(geezer_controller_favourite_state(controller, "/track/102"), ==, GEEZER_FAVOURITE_YES);
    g_assert_null(geezer_controller_favourites_error(controller));
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/");
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 0);
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_favourites_write_order_independence(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    track_paused(&fixture);
    queue_path(&fixture, "/playlist/12", GEEZER_QUEUE_NEXT);
    GPtrArray *queue = geezer_controller_queue(controller);
    guint64 current = geezer_controller_current(controller)->serial;
    guint64 revision = geezer_controller_queue_revision(controller);
    g_assert_true(geezer_controller_can_undo(controller));
    guint held = gate_add(&fixture, "favourite-write:/track/101");
    g_assert_true(geezer_controller_set_favourite(controller, "/track/000101", TRUE));
    WAIT_UNTIL(gate_entered(&fixture, held));
    g_assert_true(geezer_controller_favourite_pending(controller, "/track/101"));
    g_assert_cmpint(geezer_controller_favourite_state(controller, "/track/101"), ==, GEEZER_FAVOURITE_NO);
    g_assert_false(geezer_controller_set_favourite(controller, "/track/101", TRUE));
    g_assert_true(geezer_controller_set_favourite(controller, "/album/201", TRUE));
    g_assert_false(geezer_controller_can_switch(controller));
    guint reads = favourite_requests(&fixture, FALSE);
    geezer_controller_refresh_favourites(controller);
    geezer_controller_refresh_favourites(controller);
    browse(&fixture, "/search/track?q=favourites", FALSE);
    g_assert_cmpuint(favourite_requests(&fixture, TRUE), ==, 1);
    g_assert_cmpuint(favourite_requests(&fixture, FALSE), ==, reads);
    gate_release(&fixture, held);
    WAIT_UNTIL(!geezer_controller_favourite_pending(controller, "/album/201") &&
               !geezer_controller_refreshing_favourites(controller));
    g_assert_cmpuint(favourite_requests(&fixture, TRUE), ==, 2);
    g_assert_cmpuint(favourite_requests(&fixture, FALSE), ==, reads + 3);
    g_assert_true(geezer_controller_can_switch(controller));
    g_assert_cmpint(geezer_controller_favourite_state(controller, "/track/101"), ==, GEEZER_FAVOURITE_YES);
    g_assert_cmpint(geezer_controller_favourite_state(controller, "/album/201"), ==, GEEZER_FAVOURITE_YES);
    g_assert_true(geezer_controller_queue(controller) == queue);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, current);
    g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
    g_assert_true(geezer_controller_can_undo(controller));
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PAUSED);
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/search/track?q=favourites");
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void favourite_from_refresh(GeezerController *controller, gboolean *submitted)
{
    if (*submitted) return;
    *submitted = TRUE;
    g_assert_cmpint(geezer_controller_favourite_state(controller, "/track/101"), ==, GEEZER_FAVOURITE_YES);
    g_assert_true(geezer_controller_set_favourite(controller, "/artist/301", TRUE));
    geezer_controller_refresh_favourites(controller);
}

static void test_favourites_refresh_write_reentrancy(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    gboolean submitted = FALSE;
    g_signal_connect(controller, "favourites-refreshed", G_CALLBACK(favourite_from_refresh), &submitted);
    remote_favourite(&fixture, 0, "/track/101", TRUE);
    guint held = gate_add(&fixture, "favourites:tracks:0");
    guint write = gate_add(&fixture, "favourite-write:/album/201");
    geezer_controller_refresh_favourites(controller);
    WAIT_UNTIL(gate_entered(&fixture, held));
    g_assert_true(geezer_controller_set_favourite(controller, "/album/201", TRUE));
    g_assert_cmpuint(favourite_requests(&fixture, TRUE), ==, 0);
    gate_release(&fixture, held);
    WAIT_UNTIL(gate_entered(&fixture, write));
    g_assert_true(submitted);
    g_assert_true(geezer_controller_favourite_pending(controller, "/artist/301"));
    g_assert_cmpuint(favourite_requests(&fixture, TRUE), ==, 1);
    gate_release(&fixture, write);
    WAIT_UNTIL(!geezer_controller_favourite_pending(controller, "/artist/301") &&
               !geezer_controller_refreshing_favourites(controller));
    g_assert_cmpuint(favourite_requests(&fixture, TRUE), ==, 2);
    g_assert_cmpuint(fixture.favourite_refreshes, ==, 3);
    g_assert_cmpint(geezer_controller_favourite_state(controller, "/album/201"), ==, GEEZER_FAVOURITE_YES);
    g_assert_cmpint(geezer_controller_favourite_state(controller, "/artist/301"), ==, GEEZER_FAVOURITE_YES);
    g_signal_handlers_disconnect_by_data(controller, &submitted);
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_favourites_failures_and_resync(void)
{
    Fixture fixture;
    fixture_init(&fixture, FALSE);
    GeezerController *controller = fixture.controller;
    remote_favourite(&fixture, 0, "/track/101", TRUE);
    fixture.favourite_read_error = TRUE;
    geezer_controller_authenticate(controller);
    WAIT_UNTIL(geezer_controller_authenticated(controller) &&
               !geezer_controller_refreshing_favourites(controller));
    g_assert_cmpint(geezer_controller_favourite_state(controller, "/track/101"), ==, GEEZER_FAVOURITE_UNKNOWN);
    g_assert_cmpint(geezer_controller_favourite_state(controller, "/album/201"), ==, GEEZER_FAVOURITE_UNKNOWN);
    g_assert_nonnull(geezer_controller_favourites_error(controller));
    g_assert_null(strstr(geezer_controller_favourites_error(controller), "CANARY"));
    g_mutex_lock(&fixture.mutex); fixture.favourite_read_error = FALSE; g_mutex_unlock(&fixture.mutex);
    geezer_controller_refresh_favourites(controller);
    WAIT_UNTIL(!geezer_controller_refreshing_favourites(controller));
    g_assert_cmpint(geezer_controller_favourite_state(controller, "/track/101"), ==, GEEZER_FAVOURITE_YES);
    g_assert_null(geezer_controller_favourites_error(controller));

    g_mutex_lock(&fixture.mutex);
    fixture.favourite_write_error = fixture.favourite_write_applied = TRUE;
    g_mutex_unlock(&fixture.mutex);
    guint verify = gate_add(&fixture, "favourites:tracks:0");
    g_assert_true(geezer_controller_set_favourite(controller, "/album/201", TRUE));
    WAIT_UNTIL(gate_entered(&fixture, verify));
    g_assert_cmpint(geezer_controller_favourite_state(controller, "/album/201"), ==, GEEZER_FAVOURITE_UNKNOWN);
    g_assert_cmpint(geezer_controller_favourite_state(controller, "/track/101"), ==, GEEZER_FAVOURITE_YES);
    g_assert_false(geezer_controller_favourite_pending(controller, "/album/201"));
    g_assert_nonnull(strstr(fixture.last_error, "may already have reached Deezer"));
    gate_release(&fixture, verify);
    WAIT_UNTIL(!geezer_controller_refreshing_favourites(controller));
    g_assert_cmpint(geezer_controller_favourite_state(controller, "/album/201"), ==, GEEZER_FAVOURITE_YES);
    g_assert_cmpuint(favourite_requests(&fixture, TRUE), ==, 1); /* No mutation retry. */

    g_mutex_lock(&fixture.mutex); fixture.favourite_read_error = TRUE; g_mutex_unlock(&fixture.mutex);
    g_assert_true(geezer_controller_set_favourite(controller, "/artist/301", TRUE));
    WAIT_UNTIL(!geezer_controller_favourite_pending(controller, "/artist/301") &&
               !geezer_controller_refreshing_favourites(controller));
    g_assert_cmpint(geezer_controller_favourite_state(controller, "/artist/301"), ==, GEEZER_FAVOURITE_UNKNOWN);
    g_assert_cmpint(geezer_controller_favourite_state(controller, "/album/201"), ==, GEEZER_FAVOURITE_YES);
    g_assert_nonnull(geezer_controller_favourites_error(controller));
    g_mutex_lock(&fixture.mutex);
    fixture.favourite_read_error = fixture.favourite_write_error = FALSE;
    g_mutex_unlock(&fixture.mutex);
    geezer_controller_refresh_favourites(controller);
    WAIT_UNTIL(!geezer_controller_refreshing_favourites(controller));
    g_assert_cmpint(geezer_controller_favourite_state(controller, "/artist/301"), ==, GEEZER_FAVOURITE_YES);
    g_assert_true(geezer_controller_set_favourite(controller, "/track/101", FALSE));
    WAIT_UNTIL(!geezer_controller_favourite_pending(controller, "/track/101"));
    g_assert_cmpint(geezer_controller_favourite_state(controller, "/track/101"), ==, GEEZER_FAVOURITE_NO);
    g_assert_cmpuint(favourite_requests(&fixture, TRUE), ==, 3);
    fixture_clear(&fixture);
}

static void test_favourites_account_isolation(gconstpointer verifying)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    remote_favourite(&fixture, 1, "/artist/301", TRUE);
    guint held = gate_add(&fixture, verifying ? "auth:0" : "favourite-write:/track/101");
    g_assert_true(geezer_controller_set_favourite(controller, "/track/101", TRUE));
    WAIT_UNTIL(gate_entered(&fixture, held));
    g_assert_true(geezer_controller_set_favourite(controller, "/album/201", TRUE));
    guint reads = favourite_requests(&fixture, FALSE);
    GeezerConfig replacement = {.arl=g_strdup(other_token), .quality=g_strdup("MP3_128")};
    geezer_controller_set_account(controller, &replacement);
    geezer_config_clear(&replacement);
    WAIT_UNTIL(geezer_controller_authenticated(controller) && !geezer_controller_browsing(controller));
    g_assert_cmpuint(favourite_requests(&fixture, FALSE), ==, reads);
    g_assert_cmpint(geezer_controller_favourite_state(controller, "/track/101"), ==, GEEZER_FAVOURITE_UNKNOWN);
    g_assert_false(geezer_controller_favourite_pending(controller, "/album/201"));
    gate_release(&fixture, held);
    WAIT_UNTIL(!geezer_controller_refreshing_favourites(controller));
    g_assert_cmpint(geezer_controller_favourite_state(controller, "/track/101"), ==, GEEZER_FAVOURITE_NO);
    g_assert_cmpint(geezer_controller_favourite_state(controller, "/album/201"), ==, GEEZER_FAVOURITE_NO);
    g_assert_cmpint(geezer_controller_favourite_state(controller, "/artist/301"), ==, GEEZER_FAVOURITE_YES);
    /* Only a write already in transport can reach the old listener. */
    g_assert_cmpuint(favourite_requests(&fixture, TRUE), ==, verifying ? 0 : 1);
    g_mutex_lock(&fixture.mutex);
    g_assert_cmpint(g_hash_table_contains(fixture.remote_favourites[0], "/track/101"), ==, !verifying);
    g_assert_false(g_hash_table_contains(fixture.remote_favourites[1], "/track/101"));
    g_mutex_unlock(&fixture.mutex);
    held = gate_add(&fixture, "favourites:tracks:0");
    geezer_controller_refresh_favourites(controller);
    WAIT_UNTIL(gate_entered(&fixture, held));
    GeezerConfig empty = {0};
    geezer_config_init(&empty);
    geezer_controller_set_account(controller, &empty);
    geezer_config_clear(&empty);
    guint changes = fixture.favourite_changes;
    gate_release(&fixture, held);
    pump(60);
    g_assert_cmpint(geezer_controller_favourite_state(controller, "/artist/301"), ==, GEEZER_FAVOURITE_UNKNOWN);
    g_assert_cmpuint(fixture.favourite_changes, ==, changes);
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_favourites_pending_limit_shutdown(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    guint held = gate_add(&fixture, "favourite-write:/track/1000");
    g_assert_true(geezer_controller_set_favourite(controller, "/track/1000", TRUE));
    WAIT_UNTIL(gate_entered(&fixture, held));
    for (guint i = 1; i < GEEZER_FAVOURITES_MAX_PENDING_WRITES; ++i) {
        gchar *path = g_strdup_printf("/track/%u", 1000 + i);
        g_assert_true(geezer_controller_set_favourite(controller, path, TRUE));
        g_free(path);
    }
    g_assert_false(geezer_controller_set_favourite(controller, "/track/9999", TRUE));
    geezer_controller_refresh_favourites(controller);
    geezer_controller_shutdown(controller);
    g_assert_false(geezer_controller_favourite_pending(controller, "/track/1000"));
    g_assert_false(geezer_controller_refreshing_favourites(controller));
    guint changes = fixture.favourite_changes;
    gate_release(&fixture, held);
    pump(60);
    g_assert_cmpuint(favourite_requests(&fixture, TRUE), ==, 1);
    g_assert_cmpuint(fixture.favourite_changes, ==, changes);
    fixture_clear(&fixture);
}

static void seed_library(Fixture *fixture, const gchar *kind, guint count)
{
    for (guint i = 0; i < count; ++i) {
        gchar *path = g_strdup_printf("/%s/%u", kind, 100000 + i);
        remote_favourite(fixture, 0, path, TRUE);
        g_free(path);
    }
}

static void assert_library_range(const GeezerListing *listing, const gchar *kind,
                                  guint first, guint count)
{
    g_assert_cmpuint(listing->length, ==, count);
    for (guint i = 0; i < count; ++i) {
        gchar *path = g_strdup_printf("/%s/%u", kind, 100000 + first + i);
        g_assert_cmpstr(listing->entries[i].path, ==, path);
        g_free(path);
    }
}

typedef enum { NO_REFRESH, UI_REFRESH, DURING_APPEND, DURING_OPEN, DURING_RESTORE, DURING_FIND } PlaylistRefresh;

static void refresh_visible_playlist(GeezerController *c, const gchar *path, gboolean add, gpointer unused)
{
    (void)add; (void)unused;
    if (!geezer_controller_browsing(c) && !g_strcmp0(geezer_controller_path(c), path))
        geezer_controller_browse(c, path, FALSE);
}

typedef enum { CONFIRMED_EDIT, LOST_APPLIED, LOST_UNAPPLIED, AMBIGUOUS_EDIT, REFUSED_EDIT } PlaylistReply;

static void check_playlist_pagination(PlaylistRefresh mode, PlaylistReply reply)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    const GeezerListing *listing = geezer_controller_listing(c);
    const gchar *path = "/playlist/12";
    observe_playlist_jobs(&f);
    if (mode != NO_REFRESH && mode != DURING_FIND)
        g_signal_connect(c, "playlist-track-edited", G_CALLBACK(refresh_visible_playlist), NULL);
    g_mutex_lock(&f.mutex); f.collection_total = 55; g_mutex_unlock(&f.mutex);
    guint held = 0;
    if (mode == DURING_OPEN || mode == DURING_RESTORE) {
        /* The first page is already fetched; a restore still has a tail to read. */
        held = gate_add(&f, "playlist-header");
        if (mode == DURING_RESTORE) geezer_controller_restore_ordered(c, path, 100, 0, GEEZER_RELEASE_ORDER_RANK);
        else geezer_controller_browse(c, path, FALSE);
        WAIT_UNTIL(gate_entered(&f, held));
    } else {
        browse(&f, path, FALSE);
        assert_library_range(listing, "track", 0, 50);
        if (mode == DURING_APPEND || mode == DURING_FIND) {
            held = gate_add(&f, "playlist:12");
            if (mode == DURING_FIND) geezer_controller_set_page_find(c, TRUE);
            else geezer_controller_browse(c, path, TRUE);
            WAIT_UNTIL(gate_entered(&f, held));
        }
    }
    guint reads = playlist_calls(&f, 12);
    g_mutex_lock(&f.mutex);
    f.playlist_transport_error = reply == LOST_APPLIED || reply == LOST_UNAPPLIED;
    if (reply == AMBIGUOUS_EDIT) f.playlist_write_reply = "{\"results\":true,\"results\":false}";
    g_mutex_unlock(&f.mutex);
    f.expected_playlist_reason = reply == REFUSED_EDIT ? "exactly once" : "not be confirmed";
    const gchar *target = reply == REFUSED_EDIT ? "/track/999999" : "/track/100000";
    g_assert_true(geezer_controller_edit_playlist_track(c, path, target, FALSE));
    WAIT_UNTIL(f.confirmed_removes + f.playlist_errors == 1);
    g_assert_cmpuint(f.confirmed_removes, ==, reply == CONFIRMED_EDIT);
    if (reply == LOST_APPLIED) {
        /* The lost reply says nothing about the server's new first row. */
        g_mutex_lock(&f.mutex); f.remove_earlier_duplicate = TRUE; g_mutex_unlock(&f.mutex);
    }
    if (mode == DURING_FIND) {
        g_assert_true(listing->edited);
        g_assert_false(geezer_controller_finding_page(c));
        gate_release(&f, held);
        WAIT_UNTIL(read_admitted(c, GEEZER_TEST_READ_PAGE) == 0);
    } else if (mode == DURING_OPEN || mode == DURING_RESTORE || mode == DURING_APPEND) {
        g_assert_true(geezer_controller_browsing(c));
        gate_release(&f, held);
    }
    WAIT_UNTIL(!geezer_controller_browsing(c));
    g_assert_cmpuint(playlist_calls(&f, 12), ==, reads + (mode == UI_REFRESH || mode == DURING_RESTORE));
    g_assert_cmpstr(geezer_controller_path(c), ==, path);
    assert_library_range(listing, "track", mode == UI_REFRESH ? 1 : 0, 50);
    gboolean stale = mode != UI_REFRESH && reply != REFUSED_EDIT;
    g_assert_cmpint(listing->edited, ==, stale);
    if (stale) {
        geezer_controller_set_page_find(c, TRUE);
        g_assert_false(geezer_controller_finding_page(c));
    }
    reads = playlist_calls(&f, 12);
    browse(&f, path, TRUE);
    gboolean applied = reply == CONFIRMED_EDIT || reply == LOST_APPLIED;
    assert_library_range(listing, "track", applied, 55 - applied);
    g_assert_false(listing->edited);
    g_assert_false(listing->has_more);
    g_assert_cmpuint(playlist_calls(&f, 12), ==, reads + (stale ? 2 : 1));
    fixture_clear(&f);
    g_assert_cmpuint(f.playlist_writes, ==, reply != REFUSED_EDIT);
}

static void test_playlist_pagination(gconstpointer data)
{
    check_playlist_pagination(GPOINTER_TO_INT(data), CONFIRMED_EDIT);
}

static void test_playlist_uncertain_offsets(void)
{
    check_playlist_pagination(NO_REFRESH, LOST_APPLIED);
    check_playlist_pagination(NO_REFRESH, LOST_UNAPPLIED);
    check_playlist_pagination(NO_REFRESH, AMBIGUOUS_EDIT);
    check_playlist_pagination(DURING_APPEND, LOST_APPLIED);
    check_playlist_pagination(DURING_FIND, LOST_APPLIED);
    check_playlist_pagination(DURING_OPEN, LOST_APPLIED);
    check_playlist_pagination(DURING_RESTORE, LOST_APPLIED);
    check_playlist_pagination(NO_REFRESH, REFUSED_EDIT);
}

static void test_playlist_page_before_reply(gconstpointer data)
{
    PlaylistRefresh mode = GPOINTER_TO_INT(data);
    gboolean refused = mode == NO_REFRESH;
    Fixture f;
    fixture_init(&f, TRUE);
    observe_playlist_jobs(&f);
    GeezerController *c = f.controller;
    const GeezerListing *listing = geezer_controller_listing(c);
    const gchar *path = "/playlist/12";
    f.collection_total = 4;
    /* Without totals the second response is individually valid, even after
     * deleting the first row shifted track 100002 behind the requested offset. */
    f.song_pages[0] = "{\"results\":{\"has_more\":true,\"data\":[{\"SNG_ID\":100000},{\"SNG_ID\":100001}]}}";
    f.song_pages[1] = refused ? "{\"results\":{\"data\":[{\"SNG_ID\":100002},{\"SNG_ID\":100003}]}}" :
                                "{\"results\":{\"data\":[{\"SNG_ID\":100003}]}}";
    guint page;
    if (mode == DURING_RESTORE) {
        page = gate_add(&f, "playlist-header");
        geezer_controller_restore_ordered(c, path, 50, 0, GEEZER_RELEASE_ORDER_RANK);
    } else {
        browse(&f, path, FALSE);
        page = gate_add(&f, "playlist:12");
        if (mode == DURING_FIND) geezer_controller_set_page_find(c, TRUE);
        else geezer_controller_browse(c, path, TRUE);
    }
    WAIT_UNTIL(gate_entered(&f, page));
    guint write = gate_add(&f, refused ? "playlist-header" : "playlist-write:remove");
    f.expected_playlist_reason = refused ? "exactly once" : "not be confirmed";
    g_mutex_lock(&f.mutex); f.playlist_transport_error = TRUE; g_mutex_unlock(&f.mutex);
    g_assert_true(geezer_controller_edit_playlist_track(c, path, refused ? "/track/999999" : "/track/100000", FALSE));
    WAIT_UNTIL(gate_entered(&f, write));
    gate_release(&f, page);
    WAIT_UNTIL(!read_admitted(c, GEEZER_TEST_READ_PAGE));
    g_assert_false(geezer_controller_finding_page(c) || geezer_controller_browsing(c));
    g_assert_cmpstr(geezer_controller_path(c), ==, path);
    assert_library_range(listing, "track", 0, refused ? 4 : 2);
    g_assert_cmpint(listing->edited, ==, !refused);
    g_assert_cmpint(listing->has_more, ==, !refused);
    gate_release(&f, write);
    WAIT_UNTIL(f.playlist_errors == 1);
    assert_library_range(listing, "track", 0, refused ? 4 : 2);
    g_assert_cmpint(listing->edited, ==, !refused);
    g_assert_cmpuint(f.playlist_writes, ==, !refused);
    g_assert_cmpuint(f.errors, ==, 0);
    fixture_clear(&f);
}

static void test_playlist_refresh_at_limit(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    observe_playlist_jobs(&f);
    GeezerController *c = f.controller;
    const GeezerListing *listing = geezer_controller_listing(c);
    g_autoptr(GString) page = g_string_new("{\"results\":{\"has_more\":false,\"data\":[");
    for (guint i = 0; i <= GEEZER_BROWSE_LIMIT; ++i)
        g_string_append_printf(page, "%s{\"SNG_ID\":%u}", i ? "," : "", i + 1);
    f.song_pages[0] = g_string_append(page, "]}}")->str;
    browse(&f, "/playlist/12", FALSE);
    g_assert_cmpuint(listing->length, ==, GEEZER_BROWSE_LIMIT);
    g_assert_true(listing->has_more && listing->local_snapshot);
    geezer_controller_browse(c, "/playlist/12", TRUE);
    g_assert_cmpuint(f.errors, ==, 1);
    g_assert_cmpuint(playlist_calls(&f, 12), ==, 1);
    f.errors = 0;
    f.expected_playlist_reason = "not be confirmed";
    f.playlist_transport_error = TRUE;
    g_assert_true(geezer_controller_edit_playlist_track(c, "/playlist/12", "/track/101", TRUE));
    WAIT_UNTIL(f.playlist_errors == 1);
    g_assert_true(listing->edited);
    f.song_pages[0] = "{\"results\":{\"data\":[{\"SNG_ID\":100000}]}}";
    browse(&f, "/playlist/12", TRUE);
    assert_library_range(listing, "track", 0, 1);
    g_assert_false(listing->edited || listing->has_more);
    g_assert_cmpuint(playlist_calls(&f, 12), ==, 2);
    g_assert_cmpuint(f.playlist_writes, ==, 1);
    fixture_clear(&f);
}

static void test_playlist_edit_during_navigation(gconstpointer data)
{
    gboolean lost = GPOINTER_TO_INT(data);
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    observe_playlist_jobs(&f);
    g_signal_connect(c, "playlist-track-edited", G_CALLBACK(refresh_visible_playlist), NULL);
    browse(&f, "/playlist/12", FALSE);
    guint held = gate_add(&f, "playlist:13");
    geezer_controller_browse(c, "/playlist/13", FALSE);
    WAIT_UNTIL(gate_entered(&f, held));
    g_mutex_lock(&f.mutex); f.playlist_transport_error = lost; g_mutex_unlock(&f.mutex);
    f.expected_playlist_reason = "not be confirmed";
    g_assert_true(geezer_controller_edit_playlist_track(c, "/playlist/12", "/track/101", TRUE));
    WAIT_UNTIL(f.confirmed_adds + f.playlist_errors == 1);
    g_assert_cmpuint(f.playlist_errors, ==, lost);
    g_assert_true(geezer_controller_listing(c)->edited);
    gate_release(&f, held);
    WAIT_UNTIL(!geezer_controller_browsing(c));
    g_assert_cmpstr(geezer_controller_path(c), ==, "/playlist/13");
    g_assert_false(geezer_controller_listing(c)->edited);
    browse(&f, "/playlist/13", TRUE);
    g_assert_cmpuint(geezer_controller_listing(c)->length, ==, 100);
    g_assert_cmpuint(playlist_calls(&f, 13), ==, 2); /* Clean offset, not a prefix rebuild. */
    g_assert_cmpuint(playlist_calls(&f, 12), ==, 1);
    fixture_clear(&f);
}

static void test_playlist_ownership_loss(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    const GeezerListing *listing = geezer_controller_listing(c);
    browse(&f, "/playlist/12", FALSE);
    g_assert_true(listing->playlist_owned);
    guint held = gate_add(&f, "playlist-header");
    geezer_controller_browse(c, "/playlist/13", FALSE);
    WAIT_UNTIL(gate_entered(&f, held));
    g_mutex_lock(&f.mutex); f.auth_error = TRUE; g_mutex_unlock(&f.mutex);
    geezer_controller_authenticate(c);
    WAIT_UNTIL(!geezer_controller_authenticated(c));
    g_assert_false(listing->playlist_owned);
    g_assert_false(geezer_controller_browsing(c));
    guint changes = f.listing_changes;
    guint64 generation = geezer_controller_listing_generation(c);
    gate_release(&f, held);
    WAIT_UNTIL(read_admitted(c, GEEZER_TEST_READ_PAGE) == 0);
    g_assert_cmpuint(f.listing_changes, ==, changes);
    g_assert_cmpuint(geezer_controller_listing_generation(c), ==, generation);
    g_assert_cmpstr(geezer_controller_path(c), ==, "/playlist/12");
    g_assert_false(listing->playlist_owned);
    g_assert_false(listing->playlist_foreign);
    g_assert_cmpuint(f.errors, ==, 1);
    f.errors = 0;
    g_mutex_lock(&f.mutex); f.auth_error = FALSE; g_mutex_unlock(&f.mutex);
    geezer_controller_authenticate(c);
    WAIT_UNTIL(geezer_controller_authenticated(c) && !geezer_controller_browsing(c));
    browse(&f, "/playlist/13", FALSE);
    g_assert_true(listing->playlist_foreign);
    /* Same credential, different verified identity. Delay Home to inspect
     * the old listing, then revisit using the page lane's reusable handle. */
    held = gate_add(&f, "history:0");
    g_mutex_lock(&f.mutex); f.verified_id_override = 43; g_mutex_unlock(&f.mutex);
    geezer_controller_authenticate(c);
    WAIT_UNTIL(gate_entered(&f, held));
    g_assert_cmpstr(geezer_controller_account_id(c), ==, "43");
    g_assert_cmpstr(geezer_controller_path(c), ==, "/playlist/13");
    g_assert_false(listing->playlist_owned);
    g_assert_false(listing->playlist_foreign);
    gate_release(&f, held);
    WAIT_UNTIL(!geezer_controller_browsing(c));
    browse(&f, "/playlist/13", FALSE);
    g_assert_true(listing->playlist_owned);
    g_assert_false(listing->playlist_foreign);
    fixture_clear(&f);
}

/* Start counting after the fake account's Home and membership reads settle.
 * Only explicit browse/restore requests see the special profile response. */
static guint init_saved_profile(Fixture *f, const gchar *kind, ProfileReply profile)
{
    fixture_init(f, TRUE);
    seed_library(f, kind, 53);
    g_mutex_lock(&f->mutex);
    f->saved_profile = profile;
    guint reads = f->favourite_reads;
    g_mutex_unlock(&f->mutex);
    return reads;
}

static void assert_saved_profile_page(Fixture *f, const gchar *kind, guint shown, guint batches)
{
    const GeezerListing *page = geezer_controller_listing(f->controller);
    gboolean albums = !strcmp(kind, "album");
    if (shown < 53) g_assert_cmpuint(page->saved_total, ==, 53);
    g_assert_false(page->saved_partial);
    g_assert_cmpuint(page->length, ==, shown);
    g_assert_cmpint(page->has_more, ==, shown < 53);
    for (guint i = 0; i < shown; ++i) {
        g_autofree gchar *path = g_strdup_printf("/%s/%u", kind, 100000 + (i ? i - 1 : 52));
        const GeezerEntry *entry = &page->entries[i];
        g_assert_cmpstr(entry->path, ==, path);
        g_assert_cmpuint(entry->added_key, >, 0);
        if (i) g_assert_cmpuint(page->entries[i - 1].added_key, >, entry->added_key);
        if (albums) g_assert_cmpstr(entry->release_date, ==, "1998-06-07");
    }
    /* Only requested IDs can receive that release date. Counting them also
     * rules out enriching hidden cards early or re-enriching the prefix. */
    g_mutex_lock(&f->mutex);
    g_assert_cmpuint(f->album_date_batches, ==, albums ? batches : 0);
    g_assert_cmpuint(f->album_date_ids, ==, albums ? shown : 0);
    g_mutex_unlock(&f->mutex);
}

static void test_saved_profile_pages(gconstpointer data)
{
    const gchar *kind = data;
    g_autofree gchar *route = g_strdup_printf("/%ss", kind);
    Fixture f;
    guint reads = init_saved_profile(&f, kind, PROFILE_FULL);
    guint publications = f.listing_changes;
    browse(&f, route, FALSE);
    g_assert_cmpuint(f.listing_changes, ==, publications + 1);
    g_assert_cmpuint(f.saved_profile_offset, ==, 0);
    g_assert_cmpuint(f.saved_profile_limit, ==, 50);
    g_assert_cmpuint(favourite_requests(&f, FALSE), ==, reads + 1);
    assert_saved_profile_page(&f, kind, 50, 1);

    browse(&f, route, TRUE);
    assert_saved_profile_page(&f, kind, 53, 2);
    g_assert_cmpuint(favourite_requests(&f, FALSE), ==, reads + 1);
    fixture_clear(&f);
}

static void test_find_profile(gconstpointer data)
{
    const gchar *kind = data;
    gboolean albums = !strcmp(kind, "album");
    const gchar *path = albums ? "/albums" : "/artists";
    Fixture f;
    fixture_init(&f, TRUE);
    seed_library(&f, kind, 317);
    g_mutex_lock(&f.mutex); f.saved_profile = PROFILE_FIND; g_mutex_unlock(&f.mutex);
    guint reads = favourite_requests(&f, FALSE);
    GeezerController *c = f.controller;
    browse(&f, path, FALSE);
    const GeezerListing *listing = geezer_controller_listing(c);
    guint64 generation = geezer_controller_listing_generation(c);
    g_assert_cmpuint(listing->length, ==, 50);
    geezer_controller_set_page_find(c, TRUE);
    WAIT_UNTIL(!geezer_controller_finding_page(c));
    g_assert_cmpuint(favourite_requests(&f, FALSE), ==, reads + 6);
    g_assert_cmpuint(listing->saved_total, ==, 300);
    g_assert_cmpuint(listing->length, ==, 50);
    browse(&f, path, TRUE); /* Publish from the retained prefix before resuming Find. */
    g_assert_cmpuint(listing->length, ==, 100);
    g_assert_cmpuint(favourite_requests(&f, FALSE), ==, reads + 6);
    geezer_controller_set_page_find(c, TRUE);
    WAIT_UNTIL(!geezer_controller_finding_page(c));
    g_assert_cmpuint(f.saved_profile_offset, ==, 300);
    g_assert_cmpuint(listing->saved_total, ==, 317);
    g_assert_cmpuint(listing->length, ==, 100);
    g_assert_cmpstr(listing->entries[316].title, ==, "100316");
    g_assert_cmpuint(f.album_date_ids, ==, albums ? 100 : 0);
    if (albums) g_assert_null(listing->entries[316].release_date);
    geezer_controller_set_page_find(c, TRUE);
    g_assert_false(geezer_controller_finding_page(c));
    for (guint i = 0; i < 5; ++i) browse(&f, path, TRUE);
    g_assert_cmpuint(listing->length, ==, 317);
    g_assert_false(listing->has_more);
    g_assert_cmpuint(favourite_requests(&f, FALSE), ==, reads + 7);
    g_assert_cmpuint(f.album_date_ids, ==, albums ? 317 : 0);
    if (albums) g_assert_cmpstr(listing->entries[316].release_date, ==, "1998-06-07");
    g_assert_cmpuint(geezer_controller_listing_generation(c), ==, generation);
    fixture_clear(&f);
}

static void test_find_search_overlap(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    const gchar *path = "/search/track?q=overlap";
    const GeezerListing *listing = geezer_controller_listing(c);
    for (guint pass = 0; pass < 3; ++pass) {
        if (pass == 2) {
            geezer_controller_restore_ordered(c, path, 50, 0, GEEZER_RELEASE_ORDER_RANK);
            WAIT_UNTIL(!geezer_controller_browsing(c));
        } else {
            browse(&f, path, FALSE);
            if (pass == 0) {
                browse(&f, path, TRUE);
                g_assert_cmpuint(listing->length, ==, 3);
                g_assert_true(listing->has_more);
            }
            geezer_controller_set_page_find(c, TRUE);
            WAIT_UNTIL(!geezer_controller_finding_page(c));
        }
        g_assert_null(listing->notice);
        g_assert_false(listing->has_more);
        g_assert_cmpuint(listing->length, ==, 5);
        for (guint i = 1; i <= 3; ++i) g_assert_cmpstr(listing->entries[i].path, ==, "/track/2");
        g_assert_cmpstr(listing->entries[4].path, ==, "/track/3");
    }
    fixture_clear(&f);
}

static void test_find_search_repeat(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    browse(&f, "/search/artist?q=repeat-page", FALSE);
    const GeezerListing *listing = geezer_controller_listing(c);
    g_assert_true(geezer_listing_find_more(listing));
    geezer_controller_set_page_find(c, TRUE);
    WAIT_UNTIL(!geezer_controller_finding_page(c));
    g_assert_false(listing->has_more);
    g_assert_cmpuint(listing->length, ==, 50);
    g_assert_nonnull(strstr(listing->notice, "repeated"));
    fixture_clear(&f);
}

static void test_find_bad_page(void)
{
    Fixture f;
    guint reads = init_saved_profile(&f, "artist", PROFILE_OVERLAP);
    GeezerController *c = f.controller;
    const GeezerListing *listing = geezer_controller_listing(c);
    browse(&f, "/artists", FALSE);
    geezer_controller_set_page_find(c, TRUE);
    WAIT_UNTIL(!geezer_controller_finding_page(c));
    assert_library_range(listing, "artist", 0, 50);
    g_assert_true(listing->saved_partial);
    g_assert_false(geezer_listing_find_more(listing));
    g_assert_cmpuint(favourite_requests(&f, FALSE), ==, reads + 2);
    g_mutex_lock(&f.mutex); f.saved_profile = PROFILE_FULL; g_mutex_unlock(&f.mutex);
    browse(&f, "/artists", FALSE);
    g_assert_true(listing->has_more); /* Local only. */
    geezer_controller_set_page_find(c, TRUE);
    g_assert_false(geezer_controller_finding_page(c));
    g_assert_cmpuint(favourite_requests(&f, FALSE), ==, reads + 3);
    fixture_clear(&f);
}

static void test_saved_profile_restore(gconstpointer data)
{
    const gchar *kind = data;
    g_autofree gchar *route = g_strdup_printf("/%ss", kind);
    Fixture f;
    guint reads = init_saved_profile(&f, kind, PROFILE_FULL);
    geezer_controller_restore_ordered(f.controller, route, 52, 0, GEEZER_RELEASE_ORDER_RANK);
    WAIT_UNTIL(!geezer_controller_browsing(f.controller));
    g_assert_cmpuint(f.errors, ==, 0);
    g_assert_cmpstr(geezer_controller_path(f.controller), ==, route);
    assert_saved_profile_page(&f, kind, 52, 2);
    g_assert_cmpuint(favourite_requests(&f, FALSE), ==, reads + 1);

    browse(&f, route, TRUE);
    assert_saved_profile_page(&f, kind, 53, 3);
    g_assert_cmpuint(favourite_requests(&f, FALSE), ==, reads + 1);
    fixture_clear(&f);
}

static void check_saved_profile_bad_offset(const gchar *kind, ProfileReply profile)
{
    g_autofree gchar *route = g_strdup_printf("/%ss", kind);
    Fixture f;
    guint reads = init_saved_profile(&f, kind, profile);
    browse(&f, route, FALSE);
    const GeezerListing *page = geezer_controller_listing(f.controller);
    assert_library_range(page, kind, 0, 50);
    g_assert_true(page->has_more);
    geezer_controller_browse(f.controller, route, TRUE);
    WAIT_UNTIL(!geezer_controller_browsing(f.controller));
    g_assert_cmpuint(favourite_requests(&f, FALSE), ==, reads + 2);
    g_assert_cmpuint(f.saved_profile_offset, ==, 50);
    assert_library_range(page, kind, 0, 50); /* Reject the whole bad page. */
    fixture_clear(&f);
}

static void test_saved_profile_repeated_offset(gconstpointer kind)
{ check_saved_profile_bad_offset(kind, PROFILE_REPEAT); }

static void test_saved_profile_mixed_offset(gconstpointer kind)
{ check_saved_profile_bad_offset(kind, PROFILE_OVERLAP); }

static void test_favourites_library_pagination(void)
{
    Fixture fixture;
    fixture_init(&fixture, FALSE);
    GeezerController *controller = fixture.controller;
    const gchar *kinds[] = {"track", "album", "artist"};
    const gchar *routes[] = {"/loved", "/albums", "/artists"};
    for (guint i = 0; i < G_N_ELEMENTS(kinds); ++i) seed_library(&fixture, kinds[i], 120);
    geezer_controller_authenticate(controller);
    WAIT_UNTIL(geezer_controller_authenticated(controller) &&
               !geezer_controller_browsing(controller) &&
               !geezer_controller_refreshing_favourites(controller));
    const GeezerListing *listing = geezer_controller_listing(controller);
    for (guint i = 0; i < G_N_ELEMENTS(kinds); ++i) {
        browse(&fixture, routes[i], FALSE);
        guint64 generation = geezer_controller_listing_generation(controller);
        guint reads = favourite_requests(&fixture, FALSE);
        browse(&fixture, routes[i], TRUE);
        g_assert_cmpuint(geezer_controller_listing_generation(controller), ==, generation);
        g_assert_cmpuint(favourite_requests(&fixture, FALSE), ==, reads + 1); /* Clean append. */
        assert_library_range(listing, kinds[i], 0, 100);
        GeezerEntry *entries = listing->entries;
        guint changes = fixture.listing_changes;
        gchar *path = g_strdup_printf("/%s/100000", kinds[i]);
        for (guint edit = 0; edit < 3; ++edit) {
            gboolean saved = edit == 1;
            g_assert_true(geezer_controller_set_favourite(controller, path, saved));
            WAIT_UNTIL(!geezer_controller_favourite_pending(controller, path));
            g_assert_cmpint(geezer_controller_favourite_state(controller, path), ==,
                            saved ? GEEZER_FAVOURITE_YES : GEEZER_FAVOURITE_NO);
            g_assert_true(listing->entries == entries);
            g_assert_cmpuint(fixture.listing_changes, ==, changes);
            assert_library_range(listing, kinds[i], 0, 100);
        }
        g_assert_true(listing->edited);
        /* Refresh is an explicit fresh view: remove the old row and rebuild
         * from zero, rather than skip an unseen item at the shifted offset. */
        reads = favourite_requests(&fixture, FALSE);
        browse(&fixture, routes[i], TRUE);
        g_assert_cmpuint(geezer_controller_listing_generation(controller), >, generation);
        generation = geezer_controller_listing_generation(controller);
        g_assert_cmpuint(favourite_requests(&fixture, FALSE), ==, reads + 3);
        assert_library_range(listing, kinds[i], 1, 119);
        g_assert_false(listing->edited);
        g_assert_false(listing->has_more);
        g_assert_true(geezer_controller_set_favourite(controller, path, TRUE));
        WAIT_UNTIL(!geezer_controller_favourite_pending(controller, path));
        assert_library_range(listing, kinds[i], 1, 119); /* No injected replacement row. */
        browse(&fixture, routes[i], FALSE);
        g_assert_cmpuint(geezer_controller_listing_generation(controller), >, generation);
        assert_library_range(listing, kinds[i], 0, 50);
        g_free(path);
    }
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_find_stale(gconstpointer data)
{
    const gchar *kind = data;
    gboolean tracks = !strcmp(kind, "track");
    const gchar *path = tracks ? "/loved" : "/artists";
    g_autofree gchar *first = g_strdup_printf("/%s/100000", kind);
    g_autofree gchar *key = g_strdup_printf("favourites:%ss:50", kind);
    Fixture f;
    fixture_init(&f, FALSE);
    GeezerController *c = f.controller;
    seed_library(&f, kind, 125);
    geezer_controller_authenticate(c);
    WAIT_UNTIL(geezer_controller_authenticated(c) && !geezer_controller_browsing(c) && !geezer_controller_refreshing_favourites(c));
    browse(&f, path, FALSE);
    const GeezerListing *listing = geezer_controller_listing(c);
    guint edit = gate_add(&f, key);
    geezer_controller_set_page_find(c, TRUE);
    WAIT_UNTIL(gate_entered(&f, edit));
    g_assert_true(geezer_controller_set_favourite(c, first, FALSE));
    WAIT_UNTIL(!geezer_controller_favourite_pending(c, first));
    g_assert_true(listing->edited);
    g_assert_false(geezer_controller_finding_page(c));
    geezer_controller_set_page_find(c, TRUE);
    g_assert_false(geezer_controller_finding_page(c));
    gate_release(&f, edit);
    WAIT_UNTIL(read_admitted(c, GEEZER_TEST_READ_PAGE) == 0);
    assert_library_range(listing, kind, 0, 50);
    g_assert_cmpuint(listing->saved_total, ==, 0);
    browse(&f, path, FALSE);
    guint navigation = gate_add(&f, key);
    geezer_controller_set_page_find(c, TRUE);
    WAIT_UNTIL(gate_entered(&f, navigation));
    browse(&f, "/playlist/13", FALSE);
    gate_release(&f, navigation);
    WAIT_UNTIL(read_admitted(c, GEEZER_TEST_READ_PAGE) == 0);
    g_assert_cmpuint(listing->length, ==, 50);
    g_assert_cmpstr(listing->entries[0].path, ==, "/track/600000");

    /* After navigation the pending Find belongs to the playlist, not the library. */
    if (tracks) {
        guint account = gate_add(&f, "playlist:13");
        geezer_controller_set_page_find(c, TRUE);
        WAIT_UNTIL(gate_entered(&f, account));
        GeezerConfig empty = {0};
        geezer_config_init(&empty);
        geezer_controller_set_account(c, &empty);
        geezer_config_clear(&empty);
        gate_release(&f, account);
        WAIT_UNTIL(read_admitted(c, GEEZER_TEST_READ_PAGE) == 0);
        g_assert_null(listing->entries);
        g_assert_false(geezer_controller_finding_page(c));
    }
    g_assert_cmpuint(f.errors, ==, 0);
    fixture_clear(&f);
}

static void test_favourite_restore_epoch(gconstpointer data)
{
    gboolean snapshot = !data;
    const gchar *kind = snapshot ? "artist" : data;
    gboolean tracks = !strcmp(kind, "track");
    const gchar *path = tracks ? "/loved" : "/artists";
    const gchar *first = tracks ? "/track/100000" : "/artist/100000";
    Fixture f;
    fixture_init(&f, FALSE);
    seed_library(&f, kind, 53);
    GeezerController *c = f.controller;
    geezer_controller_authenticate(c);
    WAIT_UNTIL(geezer_controller_authenticated(c) && !geezer_controller_browsing(c) && !geezer_controller_refreshing_favourites(c));
    if (snapshot) f.saved_profile = PROFILE_FULL;
    guint held = gate_add(&f, tracks ? "favourites:tracks:0" : "favourites:artists:0");
    geezer_controller_restore_ordered(c, path, 52, 0, GEEZER_RELEASE_ORDER_RANK);
    WAIT_UNTIL(gate_entered(&f, held));
    g_assert_true(geezer_controller_set_favourite(c, first, FALSE));
    WAIT_UNTIL(!geezer_controller_favourite_pending(c, first));
    /* Keep the total unchanged: count checks cannot detect the shifted offset. */
    remote_favourite(&f, 0, tracks ? "/track/100053" : "/artist/100053", TRUE);
    gate_release(&f, held);
    WAIT_UNTIL(!geezer_controller_browsing(c));
    const GeezerListing *listing = geezer_controller_listing(c);
    g_assert_true(listing->edited && listing->has_more);
    if (snapshot) {
        g_assert_cmpuint(listing->length, ==, 52);
        g_assert_cmpuint(listing->saved_total, ==, 53);
        g_assert_cmpstr(listing->entries[0].path, ==, "/artist/100052");
        g_assert_cmpstr(listing->entries[52].path, ==, "/artist/100051");
    } else {
        assert_library_range(listing, kind, 0, 50);
        g_assert_cmpuint(geezer_listing_retained(listing), ==, 50);
        browse(&f, path, TRUE);
        assert_library_range(listing, kind, 1, 53);
        g_assert_false(listing->edited || listing->has_more);
    }
    g_assert_cmpuint(f.errors, ==, 0);
    fixture_clear(&f);
}

static void test_favourites_library_refresh_races(void)
{
    Fixture fixture;
    fixture_init(&fixture, FALSE);
    GeezerController *controller = fixture.controller;
    seed_library(&fixture, "track", 160);
    geezer_controller_authenticate(controller);
    WAIT_UNTIL(geezer_controller_authenticated(controller) &&
               !geezer_controller_browsing(controller) &&
               !geezer_controller_refreshing_favourites(controller));
    browse(&fixture, "/loved", FALSE);
    g_assert_true(geezer_controller_set_favourite(controller, "/track/100000", FALSE));
    WAIT_UNTIL(!geezer_controller_favourite_pending(controller, "/track/100000"));
    guint held = gate_add(&fixture, "favourites:tracks:0");
    geezer_controller_browse(controller, "/loved", TRUE);
    WAIT_UNTIL(gate_entered(&fixture, held));
    g_assert_true(geezer_controller_set_favourite(controller, "/track/100001", FALSE));
    WAIT_UNTIL(!geezer_controller_favourite_pending(controller, "/track/100001"));
    gate_release(&fixture, held);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    const GeezerListing *listing = geezer_controller_listing(controller);
    assert_library_range(listing, "track", 1, 50);
    g_assert_true(listing->edited && listing->has_more);
    /* Rebuild from zero, then continue from the repaired prefix. */
    browse(&fixture, "/loved", TRUE);
    assert_library_range(listing, "track", 2, 100);
    browse(&fixture, "/loved", TRUE);
    assert_library_range(listing, "track", 2, 150);

    held = gate_add(&fixture, "favourites:tracks:150");
    geezer_controller_browse(controller, "/loved", TRUE);
    WAIT_UNTIL(gate_entered(&fixture, held));
    remote_favourite(&fixture, 0, "/track/100002", FALSE);
    geezer_controller_refresh_favourites(controller);
    WAIT_UNTIL(!geezer_controller_refreshing_favourites(controller));
    gate_release(&fixture, held);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    g_assert_true(listing->has_more); /* A stale end marker must permit repair. */
    browse(&fixture, "/loved", TRUE);
    assert_library_range(listing, "track", 3, 157);
    g_assert_false(listing->has_more);

    browse(&fixture, "/loved", FALSE);
    g_assert_true(geezer_controller_set_favourite(controller, "/track/100003", FALSE));
    WAIT_UNTIL(!geezer_controller_favourite_pending(controller, "/track/100003"));
    held = gate_add(&fixture, "favourites:tracks:0");
    geezer_controller_browse(controller, "/loved", TRUE);
    WAIT_UNTIL(gate_entered(&fixture, held));
    browse(&fixture, "/albums", FALSE);
    guint changes = fixture.listing_changes;
    gate_release(&fixture, held);
    pump(60);
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/albums");
    g_assert_cmpuint(listing->length, ==, 0);
    g_assert_cmpuint(fixture.listing_changes, ==, changes);

    browse(&fixture, "/loved", FALSE);
    g_assert_true(geezer_controller_set_favourite(controller, "/track/100004", FALSE));
    WAIT_UNTIL(!geezer_controller_favourite_pending(controller, "/track/100004"));
    held = gate_add(&fixture, "favourites:tracks:0");
    geezer_controller_browse(controller, "/loved", TRUE);
    WAIT_UNTIL(gate_entered(&fixture, held));
    GeezerConfig empty = {0};
    geezer_config_init(&empty);
    geezer_controller_set_account(controller, &empty);
    geezer_config_clear(&empty);
    changes = fixture.listing_changes;
    gate_release(&fixture, held);
    pump(60);
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/");
    g_assert_cmpuint(listing->length, ==, 0);
    g_assert_cmpuint(fixture.listing_changes, ==, changes);
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_favourites_library_partial_refresh(void)
{
    Fixture fixture;
    fixture_init(&fixture, FALSE);
    GeezerController *controller = fixture.controller;
    seed_library(&fixture, "album", 120);
    geezer_controller_authenticate(controller);
    WAIT_UNTIL(geezer_controller_authenticated(controller) &&
               !geezer_controller_browsing(controller) &&
               !geezer_controller_refreshing_favourites(controller));
    browse(&fixture, "/albums", FALSE);
    browse(&fixture, "/albums", TRUE);
    g_assert_true(geezer_controller_set_favourite(controller, "/album/100000", FALSE));
    WAIT_UNTIL(!geezer_controller_favourite_pending(controller, "/album/100000"));
    const GeezerListing *listing = geezer_controller_listing(controller);
    g_mutex_lock(&fixture.mutex); fixture.favourite_read_error = TRUE; g_mutex_unlock(&fixture.mutex);
    geezer_controller_browse(controller, "/albums", TRUE);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    assert_library_range(listing, "album", 0, 100); /* Failed first page preserves the view. */
    g_assert_cmpuint(fixture.errors, ==, 1);
    fixture.errors = 0;
    g_mutex_lock(&fixture.mutex);
    fixture.favourite_read_error = FALSE;
    fixture.fail_favourite_offset = 50;
    g_mutex_unlock(&fixture.mutex);
    browse(&fixture, "/albums", TRUE);
    assert_library_range(listing, "album", 1, 50);
    g_assert_true(listing->has_more);
    g_assert_nonnull(listing->notice);
    g_assert_null(strstr(listing->notice, "CANARY"));
    g_assert_cmpuint(fixture.errors, ==, 0); /* Partial restore uses its existing notice. */
    g_mutex_lock(&fixture.mutex); fixture.fail_favourite_offset = 0; g_mutex_unlock(&fixture.mutex);
    guint reads = favourite_requests(&fixture, FALSE);
    browse(&fixture, "/albums", TRUE);
    g_assert_cmpuint(favourite_requests(&fixture, FALSE), ==, reads + 1);
    assert_library_range(listing, "album", 1, 100);
    g_assert_null(listing->notice);
    browse(&fixture, "/albums", TRUE);
    assert_library_range(listing, "album", 1, 119);
    g_assert_false(listing->has_more);
    fixture_clear(&fixture);
}

static void test_favourites_edited_loved_playback(void)
{
    Fixture fixture;
    fixture_init(&fixture, FALSE);
    GeezerController *controller = fixture.controller;
    seed_library(&fixture, "track", 120);
    guint held = gate_add(&fixture, "favourites:albums:0");
    geezer_controller_authenticate(controller);
    WAIT_UNTIL(gate_entered(&fixture, held));
    browse(&fixture, "/loved", FALSE);
    gate_release(&fixture, held);
    WAIT_UNTIL(!geezer_controller_refreshing_favourites(controller));
    g_assert_true(geezer_controller_set_favourite(controller, "/album/201", TRUE));
    WAIT_UNTIL(!geezer_controller_favourite_pending(controller, "/album/201"));
    geezer_controller_refresh_favourites(controller);
    WAIT_UNTIL(!geezer_controller_refreshing_favourites(controller));
    guint calls = playlist_calls(&fixture, 55);
    geezer_controller_play_listing(controller, 0);
    geezer_controller_pause(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    GPtrArray *queue = geezer_controller_queue(controller);
    /* Initial membership, unrelated edits and unchanged reconciliation must
     * leave an ordinary row's full-collection playback intact. A fresh
     * collection may need several provider pages; the length proves scope. */
    g_assert_cmpuint(queue->len, ==, 120);
    g_assert_cmpuint(playlist_calls(&fixture, 55), >, calls);
    geezer_controller_stop(controller);

    g_assert_true(geezer_controller_set_favourite(controller, "/track/100000", FALSE));
    WAIT_UNTIL(!geezer_controller_favourite_pending(controller, "/track/100000"));
    calls = playlist_calls(&fixture, 55);
    for (guint position = 0; position <= 20; position += 20) {
        geezer_controller_play_listing(controller, position);
        geezer_controller_pause(controller);
        ready(&fixture, GEEZER_PLAYER_PAUSED);
        g_assert_cmpuint(queue->len, ==, 50);
        g_assert_cmpuint(playlist_calls(&fixture, 55), ==, calls);
        GeezerQueueItem *current = geezer_controller_current(controller);
        gchar *id = g_strdup_printf("%u", 100000 + position);
        g_assert_cmpstr(current->source_path, ==, "/loved");
        g_assert_cmpstr(current->source_title, ==, "Favourite tracks");
        assert_source(controller, GEEZER_PLAYER_PAUSED, position);
        g_assert_cmpstr(current->source_track_id, ==, id);
        g_assert_cmpuint(current->source_position, ==, position);
        g_free(id);
        geezer_controller_stop(controller);
    }
    browse(&fixture, "/loved", TRUE);
    assert_library_range(geezer_controller_listing(controller), "track", 1, 100);
    calls = playlist_calls(&fixture, 55);
    geezer_controller_play_listing(controller, 0);
    geezer_controller_pause(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    g_assert_cmpuint(queue->len, ==, 119);
    g_assert_cmpuint(playlist_calls(&fixture, 55), >, calls);
    geezer_controller_stop(controller);

    g_assert_true(geezer_controller_set_favourite(controller, "/track/100001", FALSE));
    WAIT_UNTIL(!geezer_controller_favourite_pending(controller, "/track/100001"));
    calls = playlist_calls(&fixture, 55);
    geezer_controller_play_path(controller, "/loved", FALSE); /* Header Play remains fresh. */
    geezer_controller_pause(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    g_assert_cmpuint(queue->len, ==, 118);
    g_assert_cmpuint(playlist_calls(&fixture, 55), >, calls);
    g_assert_cmpstr(geezer_controller_current(controller)->source_track_id, ==, "100002");
    assert_source(controller, GEEZER_PLAYER_PAUSED, G_MAXUINT); /* Visible prefix still starts at 100001. */
    geezer_controller_stop(controller);
    geezer_controller_restore_ordered(controller, "/loved", 75, 0, GEEZER_RELEASE_ORDER_RANK);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    assert_library_range(geezer_controller_listing(controller), "track", 2, 75);
    calls = playlist_calls(&fixture, 55);
    geezer_controller_play_listing(controller, 20);
    geezer_controller_pause(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    g_assert_cmpuint(queue->len, ==, 118);
    g_assert_cmpuint(playlist_calls(&fixture, 55), >, calls);
    g_assert_cmpstr(geezer_controller_current(controller)->source_track_id, ==, "100022");
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

typedef struct { Fixture *fixture; gboolean replaced; } FavouriteAccountChange;

static void replace_account_from_favourites(GeezerController *controller, FavouriteAccountChange *request)
{
    if (request->replaced) return;
    request->replaced = TRUE;
    g_mutex_lock(&request->fixture->mutex);
    request->fixture->auth_error = FALSE;
    g_mutex_unlock(&request->fixture->mutex);
    GeezerConfig replacement = {.arl=g_strdup(other_token), .quality=g_strdup("MP3_128")};
    geezer_controller_set_account(controller, &replacement);
    geezer_config_clear(&replacement);
}

static void test_favourites_auth_failure_reentrancy(void)
{
    Fixture fixture;
    fixture_init(&fixture, FALSE);
    GeezerController *controller = fixture.controller;
    remote_favourite(&fixture, 1, "/artist/301", TRUE);
    fixture.auth_error = TRUE;
    FavouriteAccountChange request = {&fixture, FALSE};
    g_signal_connect(controller, "favourites-changed", G_CALLBACK(replace_account_from_favourites), &request);
    geezer_controller_authenticate(controller);
    WAIT_UNTIL(request.replaced && geezer_controller_authenticated(controller) &&
               !geezer_controller_refreshing_favourites(controller));
    /* The obsolete failed authentication must not publish an error or an
     * extra account change after its notification installed another account. */
    g_assert_cmpuint(fixture.errors, ==, 0);
    g_assert_cmpuint(fixture.account_changes, ==, 2);
    g_assert_cmpint(geezer_controller_favourite_state(controller, "/artist/301"), ==, GEEZER_FAVOURITE_YES);
    g_assert_cmpstr(geezer_controller_config(controller)->arl, ==, other_token);
    g_signal_handlers_disconnect_by_data(controller, &request);
    fixture_clear(&fixture);
}

static guint listen_count(Fixture *fixture, gboolean report)
{
    guint count = 0;
    g_mutex_lock(&fixture->mutex);
    for (guint i = 0; i < fixture->listens->len; ++i) {
        const ListenEvent *event = g_ptr_array_index(fixture->listens, i);
        if (event->report == report) ++count;
    }
    g_mutex_unlock(&fixture->mutex);
    return count;
}

static cJSON *listen_body(Fixture *fixture, gboolean report, guint occurrence,
                           guint *account)
{
    gchar *text = NULL;
    g_mutex_lock(&fixture->mutex);
    for (guint i = 0; i < fixture->listens->len; ++i) {
        const ListenEvent *event = g_ptr_array_index(fixture->listens, i);
        if (event->report != report) continue;
        if (occurrence) { --occurrence; continue; }
        text = g_strdup(event->body);
        if (account) *account = event->account;
        break;
    }
    g_mutex_unlock(&fixture->mutex);
    g_assert_nonnull(text);
    cJSON *body = geezer_json_parse(text);
    g_assert_true(cJSON_IsObject(body));
    g_free(text);
    return body;
}

static gint64 listened_us(Fixture *fixture)
{
    GeezerListeningSnapshot snapshot;
    geezer_player_listening_snapshot(geezer_controller_player(fixture->controller), &snapshot);
    return snapshot.listened_us;
}

static void start_listen(Fixture *fixture, const gchar *path)
{
    geezer_controller_play_path(fixture->controller, path, FALSE);
    ready(fixture, GEEZER_PLAYER_PLAYING);
    WAIT_UNTIL(listened_us(fixture) >= 1200000);
    WAIT_UNTIL(!geezer_controller_listening_pending(fixture->controller));
    g_assert_cmpuint(fixture->errors, ==, 0);
}

static const cJSON *report_params_format(const cJSON *body, const gchar *expected_format)
{
    const cJSON *params = cJSON_GetObjectItemCaseSensitive(body, "params");
    g_assert_true(cJSON_IsObject(params));
    const cJSON *media = cJSON_GetObjectItemCaseSensitive(params, "media");
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(media, "id");
    const cJSON *format = cJSON_GetObjectItemCaseSensitive(media, "format");
    /* Synthetic catalogue 17 resolves to 123456; the report uses actual media. */
    g_assert_cmpstr(id->valuestring, ==, "123456");
    g_assert_cmpstr(format->valuestring, ==, expected_format);
    return params;
}

static const cJSON *report_params(const cJSON *body)
{
    return report_params_format(body, "MP3_128");
}

static void test_listening_pause_seek_stop(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    GeezerPlayer *player = geezer_controller_player(controller);
    start_listen(&fixture, "/track/17");
    g_assert_cmpuint(listen_count(&fixture, FALSE), ==, 1);
    g_assert_cmpuint(listen_count(&fixture, TRUE), ==, 0);
    GeezerListeningSnapshot initial;
    geezer_player_listening_snapshot(player, &initial);
    geezer_controller_pause(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    pump(150);
    gint64 paused = listened_us(&fixture);
    pump(350);
    g_assert_cmpint(listened_us(&fixture), ==, paused);
    g_assert_cmpuint(listen_count(&fixture, FALSE), ==, 1);
    g_assert_cmpuint(listen_count(&fixture, TRUE), ==, 0);
    geezer_controller_play(controller);
    geezer_controller_play(controller); /* Repeated Play does not start another listen. */
    ready(&fixture, GEEZER_PLAYER_PLAYING);
    WAIT_UNTIL(listened_us(&fixture) >= paused + 300000);
    gint64 before_seek = listened_us(&fixture);
    geezer_controller_seek(controller, 6000000);
    WAIT_UNTIL(geezer_player_get_position(player) >= 5900000);
    g_assert_cmpint(listened_us(&fixture) - before_seek, <, 1000000);
    geezer_controller_stop(controller);
    WAIT_UNTIL(listen_count(&fixture, TRUE) == 1 && !geezer_controller_listening_pending(controller));
    g_assert_cmpuint(listen_count(&fixture, FALSE), ==, 1);
    cJSON *body = listen_body(&fixture, TRUE, 0, NULL);
    const cJSON *params = report_params(body);
    const cJSON *lt = cJSON_GetObjectItemCaseSensitive(params, "lt");
    g_assert_cmpint(lt->valueint, >=, 1);
    g_assert_cmpint(lt->valueint, <, 5); /* Seeking to six seconds did not count six seconds. */
    const cJSON *timestamp = cJSON_GetObjectItemCaseSensitive(params, "timestamp");
    g_assert_cmpfloat(timestamp->valuedouble, ==, (double)(initial.started_at_us / G_USEC_PER_SEC));
    const cJSON *stat = cJSON_GetObjectItemCaseSensitive(params, "stat");
    g_assert_cmpint(cJSON_GetObjectItemCaseSensitive(stat, "pause")->valueint, ==, 1);
    g_assert_cmpint(cJSON_GetObjectItemCaseSensitive(stat, "seek")->valueint, ==, 1);
    g_assert_true(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(stat, "next")));
    cJSON_Delete(body);
    geezer_controller_stop(controller);
    pump(100);
    g_assert_cmpuint(listen_count(&fixture, TRUE), ==, 1);
    g_assert_cmpuint(fixture.errors, ==, 0);
    g_assert_cmpuint(fixture.listening_warnings, ==, 0);
    fixture_clear(&fixture);
}

static void test_listening_nonstopping_error_eos(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    GeezerPlayer *player = geezer_controller_player(controller);
    start_listen(&fixture, "/track/17");
    g_assert_true(geezer_controller_active(controller));
    g_assert_cmpuint(listen_count(&fixture, FALSE), ==, 1);

    /* A rejected seek can report an error while the current pipeline keeps
     * playing. It must not abandon the session or suppress its later EOS. */
    g_signal_emit_by_name(player, "error", "This stream cannot seek to that position.");
    g_assert_cmpuint(fixture.errors, ==, 1);
    g_assert_true(geezer_controller_active(controller));
    g_assert_cmpint(geezer_player_get_state(player), ==, GEEZER_PLAYER_PLAYING);
    g_assert_cmpuint(listen_count(&fixture, TRUE), ==, 0);

    geezer_controller_seek(controller, 7650000);
    WAIT_UNTIL(listen_count(&fixture, TRUE) == 1 &&
               !geezer_controller_listening_pending(controller));
    g_assert_false(geezer_controller_active(controller));
    g_assert_cmpuint(listen_count(&fixture, FALSE), ==, 1);
    cJSON *body = listen_body(&fixture, TRUE, 0, NULL);
    const cJSON *params = report_params(body);
    const cJSON *stat = cJSON_GetObjectItemCaseSensitive(params, "stat");
    g_assert_null(cJSON_GetObjectItemCaseSensitive(stat, "next"));
    g_assert_cmpint(cJSON_GetObjectItemCaseSensitive(params, "lt")->valueint, >=, 1);
    g_assert_cmpint(cJSON_GetObjectItemCaseSensitive(params, "lt")->valueint, <, 5);
    cJSON_Delete(body);
    g_assert_cmpuint(fixture.errors, ==, 1);
    g_assert_cmpuint(fixture.listening_warnings, ==, 0);
    fixture_clear(&fixture);
}

typedef struct { Fixture *fixture; gboolean observed; } BackgroundQuit;

static void check_background_quit(GeezerController *c, BackgroundQuit *quit)
{
    if (!geezer_controller_active(c) && geezer_controller_listening_pending(c)) {
        /* The windowless app requests Quit here and stops showing errors. */
        g_assert_cmpstr(quit->fixture->last_error, ==, "Synthetic playback failure");
        quit->observed = TRUE;
    }
}

static void test_listening_terminal_error_order(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    start_listen(&f, "/track/17");
    GeezerPlayer *player = geezer_controller_player(f.controller);
    BackgroundQuit quit = {.fixture = &f};
    g_signal_connect(f.controller, "changed", G_CALLBACK(check_background_quit), &quit);
    geezer_player_stop(player); /* Terminal engine state with a measured listen to finish. */
    g_signal_emit_by_name(player, "error", "Synthetic playback failure");
    g_assert_true(quit.observed);
    g_assert_false(geezer_controller_active(f.controller));
    g_assert_cmpuint(f.errors, ==, 1);
    g_assert_cmpuint(geezer_controller_listening_pending(f.controller), >, 0);
    WAIT_UNTIL(listen_count(&f, TRUE) == 1 && !geezer_controller_listening_pending(f.controller));
    fixture_clear(&f);
}

typedef struct {
    gboolean restarted;
} PlayBeforeEos;

static void play_before_queued_eos(GeezerController *controller, PlayBeforeEos *request)
{
    GeezerPlayer *player = geezer_controller_player(controller);
    if (request->restarted || !geezer_controller_active(controller) ||
        geezer_player_get_state(player) != GEEZER_PLAYER_STOPPED) return;
    GeezerListeningSnapshot snapshot;
    geezer_player_listening_snapshot(player, &snapshot);
    g_assert_true(snapshot.completed);
    /* The engine announces its stopped state before dispatching queued EOS.
     * Re-enter once from that notification, as an immediate Play can do. */
    request->restarted = TRUE;
    geezer_controller_play(controller);
}

static void test_listening_play_before_queued_eos(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    GeezerPlayer *player = geezer_controller_player(controller);
    start_listen(&fixture, "/track/17");
    GeezerListeningSnapshot initial;
    geezer_player_listening_snapshot(player, &initial);
    guint64 serial = geezer_controller_current(controller)->serial;
    PlayBeforeEos request = {0};
    g_signal_connect(controller, "changed", G_CALLBACK(play_before_queued_eos), &request);
    geezer_controller_seek(controller, 7650000);
    WAIT_UNTIL(request.restarted);
    ready(&fixture, GEEZER_PLAYER_PLAYING);
    WAIT_UNTIL(listened_us(&fixture) >= 1200000);
    WAIT_UNTIL(listen_count(&fixture, TRUE) == 1 &&
               listen_count(&fixture, FALSE) == 2 &&
               !geezer_controller_listening_pending(controller));
    g_assert_true(geezer_controller_active(controller));
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    GeezerListeningSnapshot restarted;
    geezer_player_listening_snapshot(player, &restarted);
    g_assert_cmpuint(restarted.generation, !=, initial.generation);
    g_assert_false(restarted.completed);

    cJSON *first = listen_body(&fixture, TRUE, 0, NULL);
    const cJSON *first_params = report_params(first);
    const cJSON *first_stat = cJSON_GetObjectItemCaseSensitive(first_params, "stat");
    g_assert_null(cJSON_GetObjectItemCaseSensitive(first_stat, "next"));
    g_assert_cmpint(cJSON_GetObjectItemCaseSensitive(first_params, "lt")->valueint, >=, 1);
    g_assert_cmpfloat(cJSON_GetObjectItemCaseSensitive(first_params, "timestamp")->valuedouble,
                      ==, (double)(initial.started_at_us / G_USEC_PER_SEC));

    geezer_controller_stop(controller);
    WAIT_UNTIL(listen_count(&fixture, TRUE) == 2 &&
               !geezer_controller_listening_pending(controller));
    cJSON *second = listen_body(&fixture, TRUE, 1, NULL);
    const cJSON *second_params = report_params(second);
    const cJSON *second_stat = cJSON_GetObjectItemCaseSensitive(second_params, "stat");
    g_assert_true(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(second_stat, "next")));
    g_assert_cmpint(cJSON_GetObjectItemCaseSensitive(second_params, "lt")->valueint, >=, 1);
    const gchar *first_uuid = cJSON_GetObjectItemCaseSensitive(first_params, "stream_id")->valuestring;
    const gchar *second_uuid = cJSON_GetObjectItemCaseSensitive(second_params, "stream_id")->valuestring;
    g_assert_true(g_uuid_string_is_valid(first_uuid));
    g_assert_true(g_uuid_string_is_valid(second_uuid));
    g_assert_cmpstr(first_uuid, !=, second_uuid);
    cJSON_Delete(first);
    cJSON_Delete(second);
    g_assert_cmpuint(listen_count(&fixture, FALSE), ==, 2);
    g_assert_cmpuint(fixture.errors, ==, 0);
    g_assert_cmpuint(fixture.listening_warnings, ==, 0);
    g_signal_handlers_disconnect_by_data(controller, &request);
    fixture_clear(&fixture);
}

static void test_listening_eos_repeat(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    geezer_controller_set_repeat(controller, GEEZER_REPEAT_TRACK);
    start_listen(&fixture, "/track/17");
    guint64 serial = geezer_controller_current(controller)->serial;
    geezer_controller_seek(controller, 7650000);
    WAIT_UNTIL(listen_count(&fixture, TRUE) == 1 && listen_count(&fixture, FALSE) == 2);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    WAIT_UNTIL(listened_us(&fixture) >= 1200000);
    geezer_controller_set_repeat(controller, GEEZER_REPEAT_NONE);
    geezer_controller_seek(controller, 7650000);
    WAIT_UNTIL(listen_count(&fixture, TRUE) == 2 && !geezer_controller_listening_pending(controller));
    g_assert_false(geezer_controller_active(controller));
    g_assert_cmpuint(listen_count(&fixture, FALSE), ==, 2);
    gchar *first_uuid = NULL;
    for (guint i = 0; i < 2; ++i) {
        cJSON *body = listen_body(&fixture, TRUE, i, NULL);
        const cJSON *params = report_params(body);
        const cJSON *stat = cJSON_GetObjectItemCaseSensitive(params, "stat");
        g_assert_null(cJSON_GetObjectItemCaseSensitive(stat, "next"));
        g_assert_cmpint(cJSON_GetObjectItemCaseSensitive(params, "lt")->valueint, >=, 1);
        g_assert_cmpint(cJSON_GetObjectItemCaseSensitive(params, "lt")->valueint, <, 5);
        const cJSON *uuid = cJSON_GetObjectItemCaseSensitive(params, "stream_id");
        g_assert_true(g_uuid_string_is_valid(uuid->valuestring));
        if (!i) first_uuid = g_strdup(uuid->valuestring);
        else g_assert_cmpstr(uuid->valuestring, !=, first_uuid);
        cJSON_Delete(body);
    }
    g_free(first_uuid);
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_listening_blocked_failure_independence(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    start_listen(&fixture, "/playlist/12");
    guint64 old_serial = geezer_controller_current(controller)->serial;
    guint held = gate_add(&fixture, "listen-report");
    g_mutex_lock(&fixture.mutex); fixture.listen_report_error = TRUE; g_mutex_unlock(&fixture.mutex);
    geezer_controller_next(controller);
    WAIT_UNTIL(gate_entered(&fixture, held));
    ready(&fixture, GEEZER_PLAYER_PLAYING);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, !=, old_serial);
    WAIT_UNTIL(geezer_player_get_position(geezer_controller_player(controller)) >= 300000);
    guint changes = fixture.changes;
    browse(&fixture, "/search/track?q=while-report-blocked", FALSE);
    pump(300);
    g_assert_cmpuint(fixture.changes, >, changes);
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PLAYING);
    g_assert_cmpuint(listen_count(&fixture, TRUE), ==, 1);
    gate_release(&fixture, held);
    WAIT_UNTIL(fixture.listening_warnings == 1 && !geezer_controller_listening_pending(controller));
    g_assert_cmpuint(fixture.errors, ==, 0);
    g_assert_cmpuint(listen_count(&fixture, FALSE), ==, 2);
    g_assert_cmpuint(listen_count(&fixture, TRUE), ==, 1);
    pump(100);
    g_assert_cmpuint(listen_count(&fixture, TRUE), ==, 1); /* No retry after failure. */
    fixture_clear(&fixture);
}

static void test_listening_account_cancel(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;

    guint media = gate_add(&fixture, "media");
    geezer_controller_play_path(controller, "/track/17", FALSE);
    WAIT_UNTIL(gate_entered(&fixture, media));
    geezer_controller_stop(controller);
    gate_release(&fixture, media);
    pump(100);
    g_assert_cmpuint(listen_count(&fixture, FALSE), ==, 0);
    g_assert_cmpuint(listen_count(&fixture, TRUE), ==, 0);

    start_listen(&fixture, "/track/17");
    guint held = gate_add(&fixture, "listen-report");
    geezer_controller_stop(controller);
    WAIT_UNTIL(gate_entered(&fixture, held));
    g_mutex_lock(&fixture.mutex); fixture.listen_report_error = TRUE; g_mutex_unlock(&fixture.mutex);
    GeezerConfig replacement = {.arl=g_strdup(other_token), .quality=g_strdup("MP3_128")};
    geezer_controller_set_account(controller, &replacement);
    geezer_config_clear(&replacement);
    gate_release(&fixture, held);
    WAIT_UNTIL(geezer_controller_authenticated(controller) &&
        !geezer_controller_listening_pending(controller) && !geezer_controller_refreshing_favourites(controller));
    g_assert_cmpuint(fixture.listening_warnings, ==, 0); /* Old-account failure is stale. */
    g_mutex_lock(&fixture.mutex); fixture.listen_report_error = FALSE; g_mutex_unlock(&fixture.mutex);
    start_listen(&fixture, "/track/18");
    geezer_controller_stop(controller);
    WAIT_UNTIL(listen_count(&fixture, TRUE) == 2 && !geezer_controller_listening_pending(controller));
    for (guint i = 0; i < 2; ++i) {
        guint account = G_MAXUINT;
        cJSON *body = listen_body(&fixture, TRUE, i, &account);
        g_assert_cmpuint(account, ==, i);
        (void)report_params(body);
        cJSON_Delete(body);
    }
    g_assert_cmpuint(listen_count(&fixture, FALSE), ==, 2);
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_listening_shutdown_drain(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    start_listen(&fixture, "/track/17");
    guint held = gate_add(&fixture, "listen-report");
    geezer_controller_prepare_shutdown(controller);
    geezer_controller_prepare_shutdown(controller);
    WAIT_UNTIL(gate_entered(&fixture, held));
    g_assert_cmpint(geezer_player_get_state(geezer_controller_player(controller)), ==, GEEZER_PLAYER_STOPPED);
    g_assert_false(geezer_controller_active(controller));
    g_assert_cmpuint(geezer_controller_listening_pending(controller), ==, 1);
    g_assert_cmpuint(listen_count(&fixture, TRUE), ==, 1);
    gate_release(&fixture, held);
    WAIT_UNTIL(!geezer_controller_listening_pending(controller));
    geezer_controller_prepare_shutdown(controller);
    cJSON *body = listen_body(&fixture, TRUE, 0, NULL);
    const cJSON *params = report_params(body);
    g_assert_cmpint(cJSON_GetObjectItemCaseSensitive(params, "lt")->valueint, >=, 1);
    const cJSON *stat = cJSON_GetObjectItemCaseSensitive(params, "stat");
    g_assert_true(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(stat, "next")));
    cJSON_Delete(body);
    g_assert_cmpuint(listen_count(&fixture, TRUE), ==, 1);
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_home_and_profile_account_isolation(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    g_assert_nonnull(strstr(geezer_controller_account_art_uri(controller),
        "/user/0123456789abcdef0123456789abcdef/64x64-"));
    track_paused(&fixture);
    guint64 serial = geezer_controller_current(controller)->serial;
    guint64 revision = geezer_controller_queue_revision(controller);
    g_mutex_lock(&fixture.mutex);
    fixture.history_total[0] = 12;
    fixture.history_total[1] = 3;
    g_mutex_unlock(&fixture.mutex);
    browse(&fixture, "/", FALSE);
    const GeezerListing *listing = geezer_controller_listing(controller);
    g_assert_cmpstr(listing->title, ==, "Home");
    const gchar *albums[] = {"/album/91", "/album/88", "/album/42", "/album/17", "/album/85", "/album/73"};
    g_assert_cmpuint(listing->length, ==, G_N_ELEMENTS(albums));
    g_assert_false(listing->playable);
    g_assert_false(listing->has_more);
    for (guint i = 0; i < G_N_ELEMENTS(albums); ++i) {
        g_assert_cmpint(listing->entries[i].kind, ==, GEEZER_ENTITY_ALBUM);
        g_assert_cmpstr(listing->entries[i].path, ==, albums[i]);
        g_assert_cmpstr(listing->entries[i].play_path, ==, albums[i]);
    }
    geezer_controller_play_listing(controller, 0); /* No implicit Home collection. */
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
    g_assert_cmpuint(listen_count(&fixture, FALSE), ==, 0);

    g_mutex_lock(&fixture.mutex);
    fixture.history_error[0] = TRUE;
    g_mutex_unlock(&fixture.mutex);
    browse(&fixture, "/", FALSE);
    g_assert_cmpuint(listing->length, ==, 0);
    g_assert_nonnull(listing->notice);
    g_assert_cmpuint(fixture.errors, ==, 0);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
    g_mutex_lock(&fixture.mutex);
    fixture.history_error[0] = FALSE;
    g_mutex_unlock(&fixture.mutex);

    guint held = gate_add(&fixture, "history:0");
    geezer_controller_browse(controller, "/", FALSE);
    WAIT_UNTIL(gate_entered(&fixture, held));
    GeezerConfig replacement = {.arl=g_strdup(other_token), .quality=g_strdup("MP3_128")};
    geezer_controller_set_account(controller, &replacement);
    geezer_config_clear(&replacement);
    g_assert_null(geezer_controller_account_name(controller));
    g_assert_null(geezer_controller_account_art_uri(controller));
    g_assert_cmpuint(listing->length, ==, 0);
    WAIT_UNTIL(geezer_controller_authenticated(controller) &&
               !geezer_controller_browsing(controller) &&
               !geezer_controller_refreshing_favourites(controller));
    g_assert_nonnull(strstr(geezer_controller_account_art_uri(controller),
        "/user/abcdef0123456789abcdef0123456789/64x64-"));
    g_assert_cmpuint(listing->length, ==, 2);
    g_assert_cmpstr(listing->entries[0].path, ==, "/album/1091");
    g_assert_cmpstr(listing->entries[1].path, ==, "/album/1088");
    guint changes = fixture.listing_changes;
    gate_release(&fixture, held);
    pump(60);
    g_assert_cmpuint(fixture.listing_changes, ==, changes);
    g_assert_cmpstr(listing->entries[0].path, ==, "/album/1091");
    g_assert_nonnull(strstr(geezer_controller_account_art_uri(controller),
        "/user/abcdef0123456789abcdef0123456789/"));

    g_mutex_lock(&fixture.mutex);
    fixture.auth_error = TRUE;
    g_mutex_unlock(&fixture.mutex);
    geezer_controller_authenticate(controller);
    WAIT_UNTIL(fixture.errors == 1);
    g_assert_false(geezer_controller_authenticated(controller));
    g_assert_null(geezer_controller_account_name(controller));
    g_assert_null(geezer_controller_account_art_uri(controller));
    fixture.errors = 0;
    fixture_clear(&fixture);
}

static void test_recents_bounded_refresh_and_failure(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    track_paused(&fixture);
    guint64 serial = geezer_controller_current(controller)->serial;
    guint64 revision = geezer_controller_queue_revision(controller);
    g_mutex_lock(&fixture.mutex);
    fixture.history_total[0] = 100;
    g_mutex_unlock(&fixture.mutex);
    guint home_reads = history_calls(&fixture, 0);
    guint initial = gate_add(&fixture, "history:0");
    geezer_controller_browse(controller, "/recents", FALSE);
    WAIT_UNTIL(gate_entered(&fixture, initial));
    g_assert_true(geezer_controller_browsing(controller));
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/");
    gate_release(&fixture, initial);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    const GeezerListing *listing = geezer_controller_listing(controller);
    g_assert_cmpuint(fixture.errors, ==, 0);
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/recents");
    g_assert_cmpstr(listing->title, ==, "Recents");
    g_assert_cmpuint(listing->length, ==, 100);
    g_assert_cmpstr(listing->entries[0].path, ==, "/track/17");
    g_assert_cmpstr(listing->entries[2].path, ==, "/track/17");
    g_assert_cmpstr(listing->entries[99].path, ==, "/track/116");
    g_assert_false(listing->has_more);
    g_assert_cmpuint(history_calls(&fixture, 0), ==, home_reads + 1);
    geezer_controller_browse(controller, "/recents", TRUE);
    g_assert_false(geezer_controller_browsing(controller));
    g_assert_cmpuint(history_calls(&fixture, 0), ==, home_reads + 1);

    GeezerEntry *prior = listing->entries;
    g_mutex_lock(&fixture.mutex);
    fixture.history_revision[0] = 1;
    g_mutex_unlock(&fixture.mutex);
    guint refresh = gate_add(&fixture, "history:0");
    geezer_controller_browse(controller, geezer_controller_path(controller), FALSE);
    WAIT_UNTIL(gate_entered(&fixture, refresh));
    g_assert_true(geezer_controller_browsing(controller));
    g_assert_true(geezer_controller_listing(controller)->entries == prior);
    gate_release(&fixture, refresh);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    g_assert_cmpstr(listing->entries[0].path, ==, "/track/117");
    g_assert_cmpuint(listing->length, ==, 100);
    g_assert_cmpuint(history_calls(&fixture, 0), ==, home_reads + 2);

    prior = listing->entries;
    guint changes = fixture.listing_changes;
    g_mutex_lock(&fixture.mutex);
    fixture.history_error[0] = TRUE;
    g_mutex_unlock(&fixture.mutex);
    geezer_controller_browse(controller, "/recents", FALSE);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    g_assert_cmpuint(fixture.errors, ==, 1);
    g_assert_null(strstr(fixture.last_error, "CANARY"));
    g_assert_true(listing->entries == prior);
    g_assert_cmpuint(listing->length, ==, 100);
    g_assert_cmpuint(fixture.listing_changes, ==, changes);
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/recents");

    /* A successful empty snapshot is a committed page, not the same state
     * as a failed refresh that retained the previous 100 rows. */
    fixture.errors = 0;
    g_mutex_lock(&fixture.mutex);
    fixture.history_error[0] = FALSE;
    fixture.history_total[0] = 0;
    g_mutex_unlock(&fixture.mutex);
    geezer_controller_restore_ordered(controller, "/recents", 10000, 0, GEEZER_RELEASE_ORDER_RANK);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    g_assert_cmpuint(fixture.errors, ==, 0);
    g_assert_cmpuint(listing->length, ==, 0);
    g_assert_cmpuint(fixture.listing_changes, ==, changes + 1);
    g_assert_cmpuint(history_calls(&fixture, 0), ==, home_reads + 4);

    browse(&fixture, "/search/track?q=outside-recents", FALSE);
    g_mutex_lock(&fixture.mutex);
    fixture.history_total[0] = 100;
    g_mutex_unlock(&fixture.mutex);
    geezer_controller_restore_ordered(controller, "/recents", 10000, 0, GEEZER_RELEASE_ORDER_RANK);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    g_assert_cmpuint(listing->length, ==, 100);
    g_assert_false(listing->has_more);
    g_assert_cmpuint(history_calls(&fixture, 0), ==, home_reads + 5);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PAUSED);
    g_assert_cmpuint(listen_count(&fixture, FALSE), ==, 0);
    g_assert_cmpuint(listen_count(&fixture, TRUE), ==, 0);
    fixture_clear(&fixture);
}

static void test_recents_navigation_cancellation(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    guint home_reads = history_calls(&fixture, 0);
    fixture.history_total[0] = 4;
    browse(&fixture, "/recents", FALSE);
    guint old = gate_add(&fixture, "history:0");
    geezer_controller_restore_ordered(controller, "/recents", 100, 0, GEEZER_RELEASE_ORDER_RANK);
    WAIT_UNTIL(gate_entered(&fixture, old));
    browse(&fixture, "/search/track?q=after-recents", FALSE);
    guint changes = fixture.listing_changes;
    gate_release(&fixture, old);
    pump(60);
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/search/track?q=after-recents");
    g_assert_cmpstr(geezer_controller_listing(controller)->entries[0].title, ==, "Search after-recents");
    g_assert_cmpuint(fixture.listing_changes, ==, changes);
    g_assert_cmpuint(history_calls(&fixture, 0), ==, home_reads + 2);
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static gboolean reject_favourite_option(gpointer data, CURLoption option, long value)
{
    (void)data; (void)value;
    return option != CURLOPT_HTTP_VERSION;
}

static void test_favourite_unsent(void)
{
    Fixture f;
    fixture_init(&f, FALSE);
    GeezerController *c = f.controller;
    remote_favourite(&f, 0, "/track/17", TRUE);
    geezer_controller_authenticate(c);
    WAIT_UNTIL(geezer_controller_authenticated(c) && !geezer_controller_browsing(c) &&
               !geezer_controller_refreshing_favourites(c));
    browse(&f, "/loved", FALSE);
    guint reads = favourite_requests(&f, FALSE);
    geezer_controller_test_favourite_write_options(c, reject_favourite_option);
    g_assert_true(geezer_controller_set_favourite(c, "/track/17", FALSE));
    WAIT_UNTIL(!geezer_controller_favourite_pending(c, "/track/17"));
    g_assert_cmpuint(favourite_requests(&f, TRUE), ==, 0);
    g_assert_cmpuint(f.errors, ==, 1);
    g_assert_nonnull(strstr(f.last_error, "single-attempt"));
    g_assert_false(geezer_controller_listing(c)->edited);
    g_assert_false(geezer_controller_refreshing_favourites(c));
    g_assert_cmpuint(favourite_requests(&f, FALSE), ==, reads);
    g_assert_cmpint(geezer_controller_favourite_state(c, "/track/17"), ==, GEEZER_FAVOURITE_YES);
    fixture_clear(&f);
}

static void test_favourite_listener_mismatch(gconstpointer write)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    guint reads = favourite_requests(&f, FALSE);
    g_mutex_lock(&f.mutex); f.verified_id_override = 43; g_mutex_unlock(&f.mutex);
    if (write) {
        g_assert_true(geezer_controller_set_favourite(c, "/track/17", TRUE));
        WAIT_UNTIL(!geezer_controller_favourite_pending(c, "/track/17"));
    } else geezer_controller_refresh_favourites(c);
    WAIT_UNTIL(!geezer_controller_refreshing_favourites(c));
    g_assert_cmpuint(favourite_requests(&f, TRUE), ==, 0);
    g_assert_cmpuint(favourite_requests(&f, FALSE), ==, reads);
    g_assert_cmpuint(f.errors, >, 0);
    g_assert_cmpstr(geezer_controller_account_id(c), ==, "42");
    g_assert_cmpint(geezer_controller_favourite_state(c, "/track/17"), ==, GEEZER_FAVOURITE_NO);
    fixture_clear(&f);
}

static void test_loved_listener_mismatch(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    remote_favourite(&f, 0, "/track/17", TRUE);
    guint reads = favourite_requests(&f, FALSE);
    guint hold = gate_add(&f, "search:hold");
    geezer_controller_browse(c, "/search/track?q=hold", FALSE);
    WAIT_UNTIL(gate_entered(&f, hold));
    g_mutex_lock(&f.mutex); f.verified_id_override = 43; g_mutex_unlock(&f.mutex);
    geezer_controller_browse(c, "/loved", FALSE);
    WAIT_UNTIL(!geezer_controller_browsing(c));
    g_assert_cmpuint(favourite_requests(&f, FALSE), ==, reads);
    g_assert_cmpuint(f.errors, ==, 1);
    g_assert_cmpstr(geezer_controller_path(c), ==, "/");
    g_mutex_lock(&f.mutex); f.verified_id_override = 0; g_mutex_unlock(&f.mutex);
    f.errors = 0;
    browse(&f, "/loved", FALSE);
    gate_release(&f, hold);
    WAIT_UNTIL(!read_admitted(c, GEEZER_TEST_READ_PAGE));
    g_assert_cmpuint(favourite_requests(&f, FALSE), ==, reads + 1);
    g_assert_cmpuint(geezer_controller_listing(c)->length, ==, 1);
    g_assert_cmpstr(geezer_controller_listing(c)->entries[0].path, ==, "/track/17");
    fixture_clear(&f);
}

static void test_history_listener_mismatch(gconstpointer data)
{
    const gchar *path = data;
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    browse(&f, "/album/12", FALSE);
    guint reads = history_calls(&f, 0);
    /* Keep the reusable page session busy so the history worker signs in afresh. */
    guint busy = gate_add(&f, "search:hold");
    geezer_controller_browse(c, "/search/track?q=hold", FALSE);
    WAIT_UNTIL(gate_entered(&f, busy));
    g_mutex_lock(&f.mutex);
    f.verified_id_override = 43;
    f.history_total[0] = 2;
    g_mutex_unlock(&f.mutex);
    guint auth = gate_add(&f, "auth:0");
    geezer_controller_browse(c, path, FALSE);
    WAIT_UNTIL(gate_entered(&f, auth));
    gate_release(&f, auth);
    WAIT_UNTIL(!geezer_controller_browsing(c));
    g_assert_cmpuint(history_calls(&f, 0), ==, reads);
    g_assert_cmpstr(geezer_controller_account_id(c), ==, "42");
    if (!strcmp(path, "/")) {
        const GeezerListing *home = geezer_controller_listing(c);
        g_assert_cmpstr(geezer_controller_path(c), ==, "/");
        g_assert_cmpstr(home->title, ==, "Home");
        g_assert_cmpuint(home->length, ==, 0);
        g_assert_nonnull(home->notice);
        g_assert_nonnull(strstr(home->notice, "Recent listening is unavailable"));
        g_assert_cmpuint(f.errors, ==, 0);
    } else {
        g_assert_cmpuint(f.errors, ==, 1);
        g_assert_cmpstr(geezer_controller_path(c), ==, "/album/12");
    }
    gate_release(&f, busy);
    fixture_clear(&f);
}

static void test_recents_append_listener_mismatch(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    track_paused(&f);
    guint64 serial = geezer_controller_current(c)->serial;
    guint64 revision = geezer_controller_queue_revision(c);
    guint reads = history_calls(&f, 0);
    g_mutex_lock(&f.mutex);
    f.verified_id_override = 43;
    f.history_total[0] = 2;
    g_mutex_unlock(&f.mutex);
    geezer_controller_play_path(c, "/recents", TRUE);
    WAIT_UNTIL(!geezer_controller_loading(c));
    g_assert_cmpuint(f.errors, ==, 1);
    g_assert_cmpuint(history_calls(&f, 0), ==, reads);
    g_assert_cmpstr(geezer_controller_account_id(c), ==, "42");
    g_assert_cmpuint(geezer_controller_queue_revision(c), ==, revision);
    g_assert_cmpuint(geezer_controller_current(c)->serial, ==, serial);
    fixture_clear(&f);
}

static void test_recents_account_change_failed_auth(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    guint first_home_reads = history_calls(&fixture, 0);
    fixture.history_total[0] = 4;
    fixture.history_total[1] = 3;
    browse(&fixture, "/recents", FALSE);
    guint old = gate_add(&fixture, "history:0");
    geezer_controller_browse(controller, "/recents", FALSE);
    WAIT_UNTIL(gate_entered(&fixture, old));
    g_mutex_lock(&fixture.mutex);
    fixture.auth_error = TRUE;
    g_mutex_unlock(&fixture.mutex);
    GeezerConfig replacement = {.arl=g_strdup(other_token), .quality=g_strdup("MP3_128")};
    geezer_controller_set_account(controller, &replacement);
    geezer_config_clear(&replacement);
    g_assert_false(geezer_controller_authenticated(controller));
    g_assert_false(geezer_controller_browsing(controller));
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/");
    g_assert_cmpuint(geezer_controller_listing(controller)->length, ==, 0);
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 0);
    WAIT_UNTIL(fixture.errors == 1);
    guint changes = fixture.listing_changes;
    gate_release(&fixture, old);
    pump(60);
    g_assert_cmpuint(fixture.errors, ==, 1);
    g_assert_false(geezer_controller_authenticated(controller));
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/");
    g_assert_cmpuint(geezer_controller_listing(controller)->length, ==, 0);
    g_assert_cmpuint(fixture.listing_changes, ==, changes);
    g_assert_cmpuint(history_calls(&fixture, 1), ==, 0);

    fixture.errors = 0;
    g_mutex_lock(&fixture.mutex);
    fixture.auth_error = FALSE;
    g_mutex_unlock(&fixture.mutex);
    geezer_controller_authenticate(controller);
    WAIT_UNTIL(geezer_controller_authenticated(controller) &&
               !geezer_controller_browsing(controller) &&
               !geezer_controller_refreshing_favourites(controller));
    guint second_home_reads = history_calls(&fixture, 1);
    browse(&fixture, "/recents", FALSE);
    const GeezerListing *listing = geezer_controller_listing(controller);
    g_assert_cmpuint(listing->length, ==, 3);
    g_assert_cmpstr(listing->entries[0].path, ==, "/track/1017");
    g_assert_cmpstr(listing->entries[2].path, ==, "/track/1017");
    g_assert_cmpuint(history_calls(&fixture, 0), ==, first_home_reads + 2);
    g_assert_cmpuint(history_calls(&fixture, 1), ==, second_home_reads + 1);
    fixture_clear(&fixture);
}

static void test_recents_context_snapshot_and_fresh_collection(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    guint home_reads = history_calls(&fixture, 0);
    fixture.history_total[0] = 4;
    browse(&fixture, "/recents", FALSE);
    /* History changes remotely before the click. The selected second
     * occurrence must still use the provider order the user actually saw. */
    g_mutex_lock(&fixture.mutex);
    fixture.history_revision[0] = 1;
    g_mutex_unlock(&fixture.mutex);
    geezer_controller_play_listing(controller, 2);
    geezer_controller_pause(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    g_assert_cmpuint(history_calls(&fixture, 0), ==, home_reads + 1);
    GPtrArray *queue = geezer_controller_queue(controller);
    g_assert_cmpuint(queue->len, ==, 4);
    g_assert_cmpuint(geezer_controller_current_index(controller), ==, 2);
    /* Upcoming entries have not been resolved. Their album metadata must
     * survive snapshot collection and worker-job cleanup without extra reads. */
    GeezerQueueItem *upcoming = g_ptr_array_index(queue, 3);
    g_assert_cmpstr(upcoming->track->album, ==, "Fixture album");
    g_assert_cmpstr(upcoming->track->album_path, ==, "/album/88");
    GeezerQueueItem *current = geezer_controller_current(controller);
    g_assert_cmpstr(current->source_path, ==, "/recents");
    g_assert_cmpstr(current->source_title, ==, "Recents");
    g_assert_cmpstr(current->source_track_id, ==, "17");
    g_assert_cmpuint(current->source_occurrence, ==, 1);
    g_assert_cmpuint(current->source_position, ==, 2);
    guint64 serial = current->serial;
    guint media = media_calls(&fixture);
    geezer_controller_play_listing(controller, 2);
    geezer_controller_pause(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_cmpuint(media_calls(&fixture), ==, media);
    geezer_controller_next(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    g_assert_cmpuint(geezer_controller_current_index(controller), ==, 3);
    g_assert_false(geezer_controller_can_next(controller));
    geezer_controller_next(controller);
    g_assert_cmpuint(history_calls(&fixture, 0), ==, home_reads + 1);

    /* Collection-level Append and Play intentionally fetch a fresh bounded
     * snapshot, unlike a row click with an already displayed occurrence. */
    serial = geezer_controller_current(controller)->serial;
    geezer_controller_play_path(controller, "/recents", TRUE);
    WAIT_UNTIL(!geezer_controller_loading(controller) && queue->len == 8);
    g_assert_cmpuint(history_calls(&fixture, 0), ==, home_reads + 2);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    GeezerQueueItem *appended = g_ptr_array_index(queue, 4);
    g_assert_cmpstr(appended->source_track_id, ==, "117");
    g_assert_cmpstr(appended->source_title, ==, "Recents");
    appended = g_ptr_array_index(queue, 6);
    g_assert_cmpstr(appended->source_track_id, ==, "117");
    g_assert_cmpuint(appended->source_occurrence, ==, 1);
    geezer_controller_play_path(controller, "/recents", FALSE);
    geezer_controller_pause(controller);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    g_assert_cmpuint(queue->len, ==, 4);
    g_assert_cmpuint(history_calls(&fixture, 0), ==, home_reads + 3);
    g_assert_cmpstr(geezer_controller_current(controller)->source_track_id, ==, "117");

    geezer_controller_play(controller);
    ready(&fixture, GEEZER_PLAYER_PLAYING);
    WAIT_UNTIL(listened_us(&fixture) >= 1200000);
    geezer_controller_stop(controller);
    WAIT_UNTIL(listen_count(&fixture, TRUE) == 1 && !geezer_controller_listening_pending(controller));
    cJSON *report = listen_body(&fixture, TRUE, 0, NULL);
    const cJSON *params = report_params(report);
    g_assert_cmpint(cJSON_GetObjectItemCaseSensitive(params, "type")->valueint, ==, 0);
    cJSON_Delete(report);
    g_assert_cmpuint(history_calls(&fixture, 0), ==, home_reads + 3); /* No polling after a report. */
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

typedef struct {
    GeezerController *controller;
    gboolean replaced;
} ResolveReplacement;

static void replace_account_during_load(GeezerPlayer *player, ResolveReplacement *replacement)
{
    GeezerQueueItem *current = geezer_controller_current(replacement->controller);
    if (replacement->replaced || !geezer_player_get_loading(player) || !current ||
        g_strcmp0(current->track->id, "123456")) return;
    /* The unresolved fixture ID is 400001. Do not depend on media_uri being
     * present: the old load-time reentrancy bug must remain reproducible. */
    replacement->replaced = TRUE;
    GeezerConfig config = {0};
    geezer_config_init(&config);
    geezer_controller_set_account(replacement->controller, &config);
    geezer_config_clear(&config);
}

static void test_resolve_load_reentrancy(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    GeezerPlayer *player = geezer_controller_player(controller);
    browse(&fixture, "/playlist/12", FALSE);
    ResolveReplacement replacement = {.controller = controller};
    g_signal_connect(player, "changed", G_CALLBACK(replace_account_during_load), &replacement);
    geezer_controller_play_listing(controller, 2);
    geezer_controller_pause(controller);
    WAIT_UNTIL(replacement.replaced && !geezer_controller_loading(controller));
    WAIT_UNTIL(!geezer_controller_listening_pending(controller));
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 0);
    g_assert_null(geezer_controller_current(controller));
    g_assert_false(geezer_controller_authenticated(controller));
    g_assert_false(geezer_controller_active(controller));
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_STOPPED);
    g_assert_cmpuint(fixture.listens->len, ==, 0);
    g_assert_cmpuint(fixture.listening_warnings, ==, 0);
    g_assert_cmpuint(fixture.errors, ==, 0);
    g_signal_handlers_disconnect_by_data(player, &replacement);
    fixture_clear(&fixture);
}

static void assert_read_counts(GeezerController *controller, GeezerTestReadLane lane,
                               guint expected_admitted, guint expected_pending)
{
    guint admitted, pending;
    geezer_controller_test_read_counts(controller, lane, &admitted, &pending, NULL);
    g_assert_cmpuint(admitted, ==, expected_admitted);
    g_assert_cmpuint(pending, ==, expected_pending);
}

static void shutdown_on_suggestions_cleared(GeezerController *controller, gboolean *called)
{
    g_assert_cmpuint(geezer_controller_suggestions(controller)->length, ==, 0);
    *called = TRUE;
    geezer_controller_shutdown(controller);
}

static void test_navigation_shutdown_on_suggestion_clear(gconstpointer restore)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    geezer_controller_suggest(controller, "artist", GEEZER_SEARCH_ARTIST);
    WAIT_UNTIL(!geezer_controller_suggesting(controller));
    const GeezerListing *suggestions = geezer_controller_suggestions(controller);
    g_assert_cmpuint(suggestions->length, >, 0);
    const gchar *path = suggestions->entries[0].path;
    gboolean called = FALSE;
    g_signal_connect(controller, "suggestions-changed", G_CALLBACK(shutdown_on_suggestions_cleared), &called);
    if (GPOINTER_TO_INT(restore))
        geezer_controller_restore_ordered(controller, path, 1, 0, GEEZER_RELEASE_ORDER_RANK);
    else
        geezer_controller_browse(controller, path, FALSE);
    g_assert_true(called);
    assert_read_counts(controller, GEEZER_TEST_READ_PAGE, 0, 0);
    g_assert_false(geezer_controller_browsing(controller));
    fixture_clear(&fixture);
}

static void test_discography_find_cancel(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    g_mutex_lock(&f.mutex); f.release_total = 400; g_mutex_unlock(&f.mutex);
    browse(&f, "/artist/77", FALSE);
    const GeezerListing *artist = geezer_controller_listing(c);
    guint ordinary = gate_add(&f, "releases:77:studio:12");
    geezer_controller_load_more_releases(c);
    WAIT_UNTIL(gate_entered(&f, ordinary));
    geezer_controller_set_page_find(c, TRUE);
    g_assert_false(geezer_controller_finding_page(c));
    geezer_controller_set_page_find(c, FALSE);
    g_assert_true(geezer_controller_loading_continuation(c));
    gate_release(&f, ordinary);
    WAIT_UNTIL(!geezer_controller_loading_continuation(c));
    g_assert_cmpuint(artist->releases_length, ==, 62);

    guint held = gate_add(&f, "releases:77:studio:112");
    geezer_controller_set_page_find(c, TRUE);
    WAIT_UNTIL(gate_entered(&f, held));
    g_autofree gchar *checkpoint = g_strdup(artist->release_cursor);
    geezer_controller_set_page_find(c, FALSE);
    g_assert_false(geezer_controller_loading_continuation(c));
    g_assert_cmpuint(artist->releases_length, ==, 112);
    guint second = gate_add(&f, "releases:77:studio:112");
    geezer_controller_set_page_find(c, TRUE);
    WAIT_UNTIL(gate_entered(&f, second));
    geezer_controller_set_page_find(c, FALSE);
    geezer_controller_set_page_find(c, TRUE);
    assert_read_counts(c, GEEZER_TEST_READ_PAGE, 2, 1);
    geezer_controller_set_page_find(c, FALSE);
    assert_read_counts(c, GEEZER_TEST_READ_PAGE, 2, 0);
    guint changes = f.release_changes;
    gate_release(&f, held);
    gate_release(&f, second);
    WAIT_UNTIL(read_admitted(c, GEEZER_TEST_READ_PAGE) == 0);
    g_assert_cmpuint(f.release_changes, ==, changes);
    g_assert_cmpstr(artist->release_cursor, ==, checkpoint);
    g_assert_cmpuint(artist->releases_length, ==, 112);
    g_assert_false(artist->releases_failed);

    /* Order replacement is an ordinary read, never another Find batch. */
    guint order = gate_add(&f, "releases:77:studio:112");
    geezer_controller_set_page_find(c, TRUE);
    WAIT_UNTIL(gate_entered(&f, order));
    geezer_controller_set_release_order(c, GEEZER_RELEASE_ORDER_DATE);
    g_assert_false(geezer_controller_finding_page(c));
    gate_release(&f, order);
    WAIT_UNTIL(read_admitted(c, GEEZER_TEST_READ_PAGE) == 0);
    g_assert_cmpuint(artist->releases_length, ==, 50);
    g_assert_cmpint(artist->release_order, ==, GEEZER_RELEASE_ORDER_DATE);
    guint nav = gate_add(&f, "releases:77:studio:50");
    geezer_controller_set_page_find(c, TRUE);
    WAIT_UNTIL(gate_entered(&f, nav));
    browse(&f, "/artist/78", FALSE);
    g_assert_false(geezer_controller_finding_page(c));
    gate_release(&f, nav);
    WAIT_UNTIL(read_admitted(c, GEEZER_TEST_READ_PAGE) == 0);
    g_assert_cmpuint(artist->releases_length, ==, 12);
    guint account = gate_add(&f, "releases:78:studio:12");
    geezer_controller_set_page_find(c, TRUE);
    WAIT_UNTIL(gate_entered(&f, account));
    GeezerConfig empty = {0};
    geezer_config_init(&empty);
    geezer_controller_set_account(c, &empty);
    geezer_config_clear(&empty);
    g_assert_false(geezer_controller_finding_page(c));
    gate_release(&f, account);
    WAIT_UNTIL(read_admitted(c, GEEZER_TEST_READ_PAGE) == 0);
    g_assert_null(artist->releases);
    g_assert_null(artist->release_cursor);
    g_assert_cmpuint(f.errors, ==, 0);
    fixture_clear(&f);
}

static void test_discography_order_stale_and_bounded(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    track_paused(&fixture);
    g_mutex_lock(&fixture.mutex); fixture.release_total = 125; g_mutex_unlock(&fixture.mutex);
    browse(&fixture, "/artist/77", FALSE);
    const GeezerListing *artist = geezer_controller_listing(controller);
    GeezerEntry *top = artist->entries;
    guint64 generation = geezer_controller_listing_generation(controller);
    guint64 revision = geezer_controller_queue_revision(controller);
    guint64 serial = geezer_controller_current(controller)->serial;
    guint changes = fixture.listing_changes;
    guint detail_calls = fixture.artist_detail_calls;
    guint old = gate_add(&fixture, "releases:77:studio:0");
    guint other = gate_add(&fixture, "releases:77:studio:0");
    guint latest = gate_add(&fixture, "releases:77:studio:0");
    geezer_controller_set_release_order(controller, GEEZER_RELEASE_ORDER_DATE);
    WAIT_UNTIL(gate_entered(&fixture, old));
    g_assert_cmpuint(artist->releases_length, ==, 0);
    g_assert_null(artist->release_cursor);
    g_assert_cmpuint(fixture.release_changes, ==, 1);
    geezer_controller_set_release_order(controller, GEEZER_RELEASE_ORDER_DATE);
    g_assert_cmpuint(fixture.release_changes, ==, 1);
    geezer_controller_set_release_order(controller, GEEZER_RELEASE_ORDER_ALPHA);
    WAIT_UNTIL(gate_entered(&fixture, other));
    for (guint i = 0; i < 7; ++i) {
        geezer_controller_set_release_order(controller, i % 2 ? GEEZER_RELEASE_ORDER_ALPHA : GEEZER_RELEASE_ORDER_DATE);
        assert_read_counts(controller, GEEZER_TEST_READ_PAGE, 2, 1);
        g_assert_false(geezer_controller_browsing(controller));
    }
    guint signals = fixture.release_changes;
    g_assert_cmpuint(release_calls(&fixture), ==, 3); /* Landing plus the two held reads. */
    /* Old DATE and latest DATE target exactly the same artist and offset.
     * Deliver the cancelled job while the latest one still awaits admission. */
    gate_release(&fixture, old);
    WAIT_UNTIL(gate_entered(&fixture, latest));
    gate_release(&fixture, other);
    WAIT_UNTIL(read_admitted(controller, GEEZER_TEST_READ_PAGE) == 1);
    g_assert_cmpuint(fixture.release_changes, ==, signals);
    g_assert_true(geezer_controller_loading_continuation(controller));
    g_assert_false(artist->releases_failed);
    g_assert_cmpuint(artist->releases_length, ==, 0);
    g_assert_null(artist->release_cursor);
    gate_release(&fixture, latest);
    WAIT_UNTIL(!geezer_controller_loading_continuation(controller));
    assert_read_counts(controller, GEEZER_TEST_READ_PAGE, 0, 0);
    g_assert_cmpuint(fixture.release_changes, ==, signals + 1);
    g_assert_cmpint(artist->release_order, ==, GEEZER_RELEASE_ORDER_DATE);
    g_assert_cmpuint(release_order_calls(&fixture, GEEZER_RELEASE_ORDER_DATE), ==, 2);
    g_assert_cmpuint(release_order_calls(&fixture, GEEZER_RELEASE_ORDER_ALPHA), ==, 1);
    g_assert_cmpuint(artist->releases_length, ==, 50);
    g_assert_nonnull(artist->release_cursor);
    g_assert_cmpuint(fixture.listing_changes, ==, changes);
    g_assert_cmpuint(fixture.artist_detail_calls, ==, detail_calls);
    g_assert_cmpuint(geezer_controller_listing_generation(controller), ==, generation);
    g_assert_true(artist->entries == top);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static guint authentication_calls(Fixture *fixture, guint account)
{
    g_mutex_lock(&fixture->mutex);
    guint count = fixture->authentications[account];
    g_mutex_unlock(&fixture->mutex);
    return count;
}

static void test_read_bounds_and_delivery(void)
{
    for (guint suggestions = 0; suggestions < 2; ++suggestions) {
        Fixture fixture;
        fixture_init(&fixture, TRUE);
        GeezerController *controller = fixture.controller;
        GeezerTestReadLane lane = suggestions ? GEEZER_TEST_READ_SUGGEST : GEEZER_TEST_READ_PAGE;
        guint gates[8];
        for (guint i = 0; i < G_N_ELEMENTS(gates); ++i) {
            gchar *key = g_strdup_printf("search:bounded-%u", i);
            gates[i] = gate_add(&fixture, key);
            g_free(key);
        }
        for (guint i = 0; i < 2; ++i) {
            gchar *query = g_strdup_printf("bounded-%u", i);
            gchar *path = geezer_search_build_route(query, GEEZER_SEARCH_TRACK);
            if (suggestions) geezer_controller_suggest(controller, query, GEEZER_SEARCH_TRACK);
            else geezer_controller_browse(controller, path, FALSE);
            g_free(path); g_free(query);
            WAIT_UNTIL(gate_entered(&fixture, gates[i]));
        }
        assert_read_counts(controller, lane, 2, 0);
        /* Let the newer transport finish without dispatching the owning main
         * context. A response ready for delivery still occupies its slot. */
        gate_release(&fixture, gates[1]);
        g_mutex_lock(&fixture.mutex);
        gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
        while (fixture.in_transport != 1 &&
               g_cond_wait_until(&fixture.condition, &fixture.mutex, deadline)) {}
        g_assert_cmpuint(fixture.in_transport, ==, 1);
        g_mutex_unlock(&fixture.mutex);
        for (guint i = 2; i < G_N_ELEMENTS(gates); ++i) {
            gchar *query = g_strdup_printf("bounded-%u", i);
            gchar *path = geezer_search_build_route(query, GEEZER_SEARCH_TRACK);
            if (suggestions) geezer_controller_suggest(controller, query, GEEZER_SEARCH_TRACK);
            else geezer_controller_browse(controller, path, FALSE);
            g_free(path); g_free(query);
            assert_read_counts(controller, lane, 2, 1);
            g_assert_false(gate_entered(&fixture, gates[i]));
        }
        WAIT_UNTIL(gate_entered(&fixture, gates[7]));
        /* The newest request starts as soon as one delivery releases a slot,
         * while the oldest cancelled transport is deliberately still stuck. */
        assert_read_counts(controller, lane, 2, 0);
        for (guint i = 2; i < 7; ++i) g_assert_false(gate_entered(&fixture, gates[i]));
        gate_release(&fixture, gates[7]);
        WAIT_UNTIL(suggestions ? !geezer_controller_suggesting(controller) : !geezer_controller_browsing(controller));
        const GeezerListing *listing = suggestions ? geezer_controller_suggestions(controller) :
                                                     geezer_controller_listing(controller);
        g_assert_cmpstr(listing->entries[0].title, ==, "Search bounded-7");
        gate_release(&fixture, gates[0]);
        WAIT_UNTIL(read_admitted(controller, lane) == 0);
        assert_read_counts(controller, lane, 0, 0);
        g_assert_cmpstr(listing->entries[0].title, ==, "Search bounded-7");
        g_assert_cmpuint(fixture.errors, ==, 0);
        fixture_clear(&fixture);
    }
}

static void test_read_auth_bound(void)
{
    Fixture fixture;
    fixture_init(&fixture, FALSE);
    GeezerController *controller = fixture.controller;
    guint first = gate_add(&fixture, "auth:0");
    guint second = gate_add(&fixture, "auth:0");
    guint latest = gate_add(&fixture, "auth:0");
    fixture.quality_options[0] = "\"web_sound_quality\":{\"high\":false,\"lossless\":false},";
    geezer_controller_authenticate(controller);
    WAIT_UNTIL(gate_entered(&fixture, first));
    geezer_controller_authenticate(controller);
    WAIT_UNTIL(gate_entered(&fixture, second));
    for (guint i = 0; i < 6; ++i) geezer_controller_authenticate(controller);
    assert_read_counts(controller, GEEZER_TEST_READ_ACCOUNT, 2, 1);
    g_assert_cmpuint(authentication_calls(&fixture, 0), ==, 2);
    gate_release(&fixture, second);
    WAIT_UNTIL(gate_entered(&fixture, latest));
    assert_read_counts(controller, GEEZER_TEST_READ_ACCOUNT, 2, 0);
    g_assert_cmpuint(authentication_calls(&fixture, 0), ==, 3);
    geezer_controller_set_quality(controller, GEEZER_QUALITY_FLAC);
    gate_release(&fixture, latest);
    WAIT_UNTIL(geezer_controller_authenticated(controller) && !geezer_controller_browsing(controller));
    const guint both = (1u << GEEZER_QUALITY_320) | (1u << GEEZER_QUALITY_FLAC);
    g_assert_cmpuint(geezer_controller_quality_limits(controller), ==, both);
    g_assert_cmpint(geezer_controller_effective_quality(controller), ==, GEEZER_QUALITY_128);
    g_mutex_lock(&fixture.mutex); fixture.quality_options[0] = NULL; g_mutex_unlock(&fixture.mutex);
    gate_release(&fixture, first);
    WAIT_UNTIL(read_admitted(controller, GEEZER_TEST_READ_ACCOUNT) == 0);
    g_assert_true(geezer_controller_authenticated(controller));
    g_assert_cmpuint(fixture.account_changes, ==, 1);
    g_assert_cmpuint(geezer_controller_quality_limits(controller), ==, both);
    /* A successful refresh can lift the limits. The choice saved during the
     * earlier auth now applies without another setter. */
    geezer_controller_authenticate(controller);
    WAIT_UNTIL(fixture.account_changes == 2);
    g_assert_cmpuint(geezer_controller_quality_limits(controller), ==, 0);
    g_assert_cmpint(geezer_controller_effective_quality(controller), ==, GEEZER_QUALITY_FLAC);
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_collection_replacement_bound(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    track_paused(&fixture);
    guint gates[8];
    for (guint i = 0; i < G_N_ELEMENTS(gates); ++i) {
        gchar *key = g_strdup_printf("playlist:%u", 20 + i);
        gates[i] = gate_add(&fixture, key);
        g_free(key);
    }
    for (guint i = 0; i < G_N_ELEMENTS(gates); ++i) {
        gchar *path = g_strdup_printf("/playlist/%u", 20 + i);
        geezer_controller_play_path(controller, path, FALSE);
        geezer_controller_pause(controller);
        g_free(path);
        if (i < 2) WAIT_UNTIL(gate_entered(&fixture, gates[i]));
        else assert_read_counts(controller, GEEZER_TEST_READ_COLLECTION, 2, 1);
    }
    /* Cancellation cannot force a blocked transport to return. Only the two
     * admitted workers may have entered it; replacements wait without tasks. */
    assert_read_counts(controller, GEEZER_TEST_READ_COLLECTION, 2, 1);
    for (guint i = 2; i < G_N_ELEMENTS(gates); ++i)
        g_assert_false(gate_entered(&fixture, gates[i]));
    gate_release(&fixture, gates[1]);
    WAIT_UNTIL(gate_entered(&fixture, gates[7]));
    assert_read_counts(controller, GEEZER_TEST_READ_COLLECTION, 2, 0);
    for (guint i = 2; i < 7; ++i)
        g_assert_cmpuint(playlist_calls(&fixture, 20 + i), ==, 0);
    gate_release(&fixture, gates[7]);
    ready(&fixture, GEEZER_PLAYER_PAUSED);
    g_assert_cmpstr(geezer_controller_source_path(controller), ==, "/playlist/27");
    guint64 serial = geezer_controller_current(controller)->serial;
    gate_release(&fixture, gates[0]);
    WAIT_UNTIL(read_admitted(controller, GEEZER_TEST_READ_COLLECTION) == 0);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_collection_pending_batch_cancellation(void)
{
    for (guint action = 0; action < 4; ++action) {
        Fixture fixture;
        fixture_init(&fixture, TRUE);
        GeezerController *controller = fixture.controller;
        track_paused(&fixture);
        guint first = gate_add(&fixture, "playlist:20");
        guint second = gate_add(&fixture, "playlist:21");
        geezer_controller_play_path(controller, "/playlist/20", FALSE);
        WAIT_UNTIL(gate_entered(&fixture, first));
        geezer_controller_play_path(controller, "/playlist/21", FALSE);
        WAIT_UNTIL(gate_entered(&fixture, second));
        geezer_controller_stop(controller);
        assert_read_counts(controller, GEEZER_TEST_READ_COLLECTION, 2, 0);

        BatchResults results = {0};
        g_signal_connect(controller, "queue-batch-finished", G_CALLBACK(batch_finished), &results);
        const gchar *paths[] = {"/playlist/22"}, *later[] = {"/playlist/23"};
        guint64 a = 0, b = 0;
        g_assert_true(geezer_controller_queue_paths_tracked(controller, paths, 1,
            GEEZER_QUEUE_APPEND, &a));
        g_assert_true(geezer_controller_queue_paths_tracked(controller, later, 1,
            GEEZER_QUEUE_NEXT, &b));
        /* The first accepted batch waits at admission; the second remains
         * in the ordered batch queue. Both still owe a completion signal. */
        assert_read_counts(controller, GEEZER_TEST_READ_COLLECTION, 2, 1);
        if (action == 0) geezer_controller_stop(controller);
        else if (action == 1) {
            GeezerConfig replacement = {.arl=g_strdup(other_token), .quality=g_strdup("MP3_128")};
            geezer_controller_set_account(controller, &replacement);
            geezer_config_clear(&replacement);
        } else if (action == 2) geezer_controller_shutdown(controller);
        else {
            geezer_controller_play_path(controller, "/playlist/24", FALSE);
            geezer_controller_pause(controller);
        }
        g_assert_cmpuint(results.count, ==, 0);
        assert_read_counts(controller, GEEZER_TEST_READ_COLLECTION, 2, action == 3 ? 1 : 0);
        WAIT_UNTIL(results.count == 2);
        g_assert_false(batch_result(&results, a)->success);
        g_assert_false(batch_result(&results, b)->success);
        g_assert_cmpuint(playlist_calls(&fixture, 22), ==, 0);
        g_assert_cmpuint(playlist_calls(&fixture, 23), ==, 0);

        guint64 followup = 0;
        const gchar *fresh[] = {"/playlist/25"};
        if (action == 0)
            g_assert_true(geezer_controller_queue_paths_tracked(controller, fresh, 1,
                GEEZER_QUEUE_NEXT, &followup));
        gate_release(&fixture, first);
        gate_release(&fixture, second);
        if (action == 0) {
            WAIT_UNTIL(batch_result(&results, followup));
            g_assert_true(batch_result(&results, followup)->success);
            g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 2);
        } else if (action == 1) {
            WAIT_UNTIL(geezer_controller_authenticated(controller) && !geezer_controller_browsing(controller));
            g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 0);
        } else if (action == 3) {
            ready(&fixture, GEEZER_PLAYER_PAUSED);
            g_assert_cmpstr(geezer_controller_source_path(controller), ==, "/playlist/24");
        }
        WAIT_UNTIL(read_admitted(controller, GEEZER_TEST_READ_COLLECTION) == 0);
        g_assert_cmpuint(results.count, ==, action == 0 ? 3 : 2);
        g_assert_cmpuint(fixture.errors, ==, 0);
        fixture_clear(&fixture);
    }
}

static void test_read_account_shutdown_independence(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    guint first = gate_add(&fixture, "search:blocked-first");
    guint second = gate_add(&fixture, "search:blocked-second");
    guint pending = gate_add(&fixture, "search:never-dispatched");
    geezer_controller_browse(controller, "/search/track?q=blocked-first", FALSE);
    WAIT_UNTIL(gate_entered(&fixture, first));
    geezer_controller_browse(controller, "/search/track?q=blocked-second", FALSE);
    WAIT_UNTIL(gate_entered(&fixture, second));
    geezer_controller_browse(controller, "/search/track?q=never-dispatched", FALSE);
    assert_read_counts(controller, GEEZER_TEST_READ_PAGE, 2, 1);
    /* Independent writes, suggestions, collection/resolution and listening
     * make progress while both page slots are occupied. */
    geezer_controller_suggest(controller, "independent", GEEZER_SEARCH_TRACK);
    WAIT_UNTIL(!geezer_controller_suggesting(controller));
    g_assert_true(geezer_controller_set_favourite(controller, "/track/1000", TRUE));
    WAIT_UNTIL(!geezer_controller_favourite_pending(controller, "/track/1000"));
    g_assert_cmpint(geezer_controller_favourite_state(controller, "/track/1000"), ==, GEEZER_FAVOURITE_YES);
    geezer_controller_play_path(controller, "/track/123456", FALSE);
    ready(&fixture, GEEZER_PLAYER_PLAYING);
    WAIT_UNTIL(listen_count(&fixture, FALSE) == 1);
    geezer_controller_stop(controller);
    WAIT_UNTIL(!geezer_controller_listening_pending(controller));
    g_assert_cmpuint(fixture.listens->len, >=, 1);
    GeezerConfig replacement = {.arl=g_strdup(other_token), .quality=g_strdup("FLAC")};
    geezer_controller_set_account(controller, &replacement);
    geezer_config_clear(&replacement);
    WAIT_UNTIL(geezer_controller_authenticated(controller));
    /* Old pending work was freed; the new account's Home is the only pending
     * page, and old active counts were not reset at the account boundary. */
    assert_read_counts(controller, GEEZER_TEST_READ_PAGE, 2, 1);
    g_assert_false(gate_entered(&fixture, pending));
    gate_release(&fixture, second);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/");
    g_assert_cmpuint(history_calls(&fixture, 1), ==, 1);
    g_assert_cmpuint(authentication_calls(&fixture, 1), >=, 2);
    /* A second blocked page fills the free slot; Quit drops the sole pending
     * request synchronously and never counts either live task as drained. */
    guint current = gate_add(&fixture, "search:quit-held");
    geezer_controller_browse(controller, "/search/track?q=quit-held", FALSE);
    WAIT_UNTIL(gate_entered(&fixture, current));
    geezer_controller_browse(controller, "/search/track?q=never-dispatched", FALSE);
    assert_read_counts(controller, GEEZER_TEST_READ_PAGE, 2, 1);
    geezer_controller_shutdown(controller);
    assert_read_counts(controller, GEEZER_TEST_READ_PAGE, 2, 0);
    gate_release(&fixture, first); gate_release(&fixture, current);
    WAIT_UNTIL(read_admitted(controller, GEEZER_TEST_READ_PAGE) == 0);
    g_assert_false(gate_entered(&fixture, pending));
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

typedef struct {
    gboolean account_signal, replaced;
} ReadReplacement;

static void replace_account_during_read(GeezerController *controller, ReadReplacement *replacement)
{
    if (replacement->replaced ||
        (replacement->account_signal ? !geezer_controller_authenticated(controller) :
         g_strcmp0(geezer_controller_path(controller), "/search/track?q=replace-account"))) return;
    replacement->replaced = TRUE;
    GeezerTestReadLane lane = replacement->account_signal ? GEEZER_TEST_READ_ACCOUNT : GEEZER_TEST_READ_PAGE;
    assert_read_counts(controller, lane, 1, 0);
    GeezerConfig config = {.arl=g_strdup(other_token), .quality=g_strdup("FLAC")};
    geezer_controller_set_account(controller, &config);
    geezer_config_clear(&config);
    /* The old delivering task still occupies its slot after reset. The new
     * authentication may use the second auth slot but no old session is idle. */
    for (guint i = 0; i < 3; ++i) {
        guint idle;
        geezer_controller_test_read_counts(controller, (GeezerTestReadLane)i, NULL, NULL, &idle);
        g_assert_cmpuint(idle, ==, 0);
    }
}

static void test_read_reentrant_account_reset(void)
{
    for (guint auth = 0; auth < 2; ++auth) {
        Fixture fixture;
        fixture_init(&fixture, !auth);
        ReadReplacement replacement = {.account_signal = auth};
        g_signal_connect(fixture.controller, auth ? "account-changed" : "listing-changed",
            G_CALLBACK(replace_account_during_read), &replacement);
        if (auth) geezer_controller_authenticate(fixture.controller);
        else geezer_controller_browse(fixture.controller, "/search/track?q=replace-account", FALSE);
        WAIT_UNTIL(replacement.replaced && geezer_controller_authenticated(fixture.controller) &&
            !geezer_controller_browsing(fixture.controller) &&
            !geezer_controller_refreshing_favourites(fixture.controller));
        g_assert_cmpstr(geezer_controller_config(fixture.controller)->arl, ==, other_token);
        g_assert_cmpstr(geezer_controller_path(fixture.controller), ==, "/");
        g_assert_cmpuint(history_calls(&fixture, 0), ==, auth ? 0 : 1);
        g_assert_cmpuint(history_calls(&fixture, 1), ==, 1);
        g_assert_cmpuint(fixture.errors, ==, 0);
        g_signal_handlers_disconnect_by_data(fixture.controller, &replacement);
        fixture_clear(&fixture);
    }
}

static void test_read_session_reuse_and_failure(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *controller = fixture.controller;
    guint initial = authentication_calls(&fixture, 0);
    guint held = gate_add(&fixture, "search:quality-edit");
    geezer_controller_browse(controller, "/search/track?q=quality-edit", FALSE);
    WAIT_UNTIL(gate_entered(&fixture, held));
    geezer_controller_set_quality(controller, GEEZER_QUALITY_FLAC);
    gate_release(&fixture, held);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    for (guint i = 0; i < 10; ++i) {
        gchar *path = g_strdup_printf("/search/track?q=reused-%u", i);
        browse(&fixture, path, FALSE);
        g_free(path);
    }
    /* Home already warmed the page lane's exclusive session. */
    g_assert_cmpuint(authentication_calls(&fixture, 0), ==, initial);
    guint before = fixture.requests;
    for (guint i = 0; i < 10; ++i) {
        gchar *query = g_strdup_printf("suggestion-%u", i);
        geezer_controller_suggest(controller, query, GEEZER_SEARCH_TRACK);
        g_free(query);
        WAIT_UNTIL(!geezer_controller_suggesting(controller));
    }
    g_assert_cmpuint(fixture.requests - before, ==, 12);
    g_assert_cmpuint(authentication_calls(&fixture, 0), ==, initial + 1);
    g_mutex_lock(&fixture.mutex); fixture.search_error = TRUE; g_mutex_unlock(&fixture.mutex);
    geezer_controller_browse(controller, "/search/track?q=failed", FALSE);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    g_assert_cmpuint(fixture.errors, ==, 1);
    g_mutex_lock(&fixture.mutex); fixture.search_error = FALSE; g_mutex_unlock(&fixture.mutex);
    geezer_controller_browse(controller, "/search/track?q=fresh-after-failure", FALSE);
    WAIT_UNTIL(!geezer_controller_browsing(controller));
    g_assert_cmpuint(authentication_calls(&fixture, 0), ==, initial + 2);
    g_assert_cmpstr(geezer_controller_listing(controller)->entries[0].title, ==, "Search fresh-after-failure");
    fixture_clear(&fixture);
}

/* Native integration uses the real encrypted reader and service jobs. These
 * explicitly selected fixtures adjust duration; established eight-second
 * EOS/transport/listening regressions retain their original timing. */
static void fixture_audio_duration(Fixture *fixture, guint seconds)
{
    g_assert_cmpuint(fixture->audio_connections->len, ==, 0);
    guint bytes = seconds * 16000 * 2;
    guint8 *wave = g_malloc0(44 + bytes);
    memcpy(wave, "RIFF", 4); put32(wave + 4, bytes + 36);
    memcpy(wave + 8, "WAVEfmt ", 8); put32(wave + 16, 16);
    put16(wave + 20, 1); put16(wave + 22, 1);
    put32(wave + 24, 16000); put32(wave + 28, 32000);
    put16(wave + 32, 2); put16(wave + 34, 16);
    memcpy(wave + 36, "data", 4); put32(wave + 40, bytes);
    audio_encrypt(wave, 44 + bytes);
    g_free(fixture->audio_data);
    fixture->audio_data = wave;
    fixture->audio_length = 44 + bytes;
}

static void gapless_queue_paused(Fixture *fixture, guint count)
{
    GeezerController *controller = fixture->controller;
    geezer_controller_play_path(controller, "/playlist/12", FALSE);
    geezer_controller_pause(controller);
    ready(fixture, GEEZER_PLAYER_PAUSED);
    GPtrArray *queue = geezer_controller_queue(controller);
    g_assert_cmpuint(queue->len, ==, 6);
    g_assert_cmpuint(count, >, 0);
    g_assert_cmpuint(count, <=, 6);
    guint64 removed[6];
    for (guint i = count; i < 6; ++i)
        removed[i - count] = ((GeezerQueueItem *)g_ptr_array_index(queue, i))->serial;
    if (count < 6) geezer_controller_remove_serials(controller, removed, 6 - count);
    guint64 token = 1;
    geezer_controller_test_preparation(controller, &token, NULL, NULL, NULL, NULL);
    g_assert_cmpuint(token, ==, 0); /* Pause holds no speculative URL/work. */
}

static void test_quality_limits(void)
{
    Fixture f;
    fixture_init(&f, FALSE);
    GeezerController *c = f.controller;
    f.quality_options[0] = "\"web_sound_quality\":{\"lossless\":false},";
    f.quality_options[1] = "\"web_sound_quality\":{\"high\":false},";
    g_assert_cmpuint(geezer_controller_quality_limits(c), ==, 0);
    geezer_controller_set_quality(c, GEEZER_QUALITY_FLAC);
    g_assert_cmpint(geezer_controller_effective_quality(c), ==, GEEZER_QUALITY_FLAC);
    geezer_controller_authenticate(c);
    WAIT_UNTIL(geezer_controller_authenticated(c));
    g_assert_cmpuint(geezer_controller_quality_limits(c), ==, 1u << GEEZER_QUALITY_FLAC);
    g_assert_cmpint(geezer_controller_effective_quality(c), ==, GEEZER_QUALITY_128);
    g_assert_cmpuint(f.account_changes, ==, 1);

    /* A saved but restricted preference still resolves and prepares at 128. */
    gapless_queue_paused(&f, 2);
    g_assert_cmpstr(geezer_controller_current(c)->track->media_format, ==, "MP3_128");
    guint next = gate_add(&f, "media");
    geezer_controller_play(c);
    WAIT_UNTIL(gate_entered(&f, next));
    assert_media_format(&f, 0, "MP3_128");
    assert_media_format(&f, 1, "MP3_128");
    g_assert_cmpstr(geezer_controller_config(c)->quality, ==, "FLAC");
    geezer_controller_stop(c);
    gate_release(&f, next);
    WAIT_UNTIL(!read_admitted(c, GEEZER_TEST_READ_PLAYBACK));

    guint old = gate_add(&f, "auth:0");
    geezer_controller_authenticate(c);
    WAIT_UNTIL(gate_entered(&f, old));
    GeezerConfig replacement = {.arl=g_strdup(other_token), .quality=g_strdup("FLAC")};
    geezer_controller_set_account(c, &replacement);
    geezer_config_clear(&replacement);
    g_assert_cmpuint(geezer_controller_quality_limits(c), ==, 0);
    g_assert_cmpint(geezer_controller_effective_quality(c), ==, GEEZER_QUALITY_FLAC);
    g_assert_cmpuint(f.account_changes, ==, 2);
    WAIT_UNTIL(geezer_controller_authenticated(c));
    g_assert_cmpuint(geezer_controller_quality_limits(c), ==, 1u << GEEZER_QUALITY_320);
    gate_release(&f, old);
    WAIT_UNTIL(!read_admitted(c, GEEZER_TEST_READ_ACCOUNT));
    g_assert_cmpuint(geezer_controller_quality_limits(c), ==, 1u << GEEZER_QUALITY_320);
    g_assert_cmpuint(f.account_changes, ==, 3);

    geezer_controller_play_path(c, "/track/17", FALSE);
    geezer_controller_pause(c);
    ready(&f, GEEZER_PLAYER_PAUSED);
    assert_media_format(&f, 2, "FLAC"); /* A 320 restriction does not imply a FLAC restriction. */
    geezer_controller_set_quality(c, GEEZER_QUALITY_320);
    g_assert_cmpint(geezer_controller_effective_quality(c), ==, GEEZER_QUALITY_128);
    geezer_controller_play_index(c, 0);
    ready(&f, GEEZER_PLAYER_PAUSED);
    assert_media_format(&f, 3, "MP3_128");

    g_mutex_lock(&f.mutex); f.auth_error = TRUE; g_mutex_unlock(&f.mutex);
    geezer_controller_authenticate(c);
    WAIT_UNTIL(!geezer_controller_authenticated(c));
    g_assert_cmpuint(f.errors, ==, 1);
    g_assert_cmpuint(geezer_controller_quality_limits(c), ==, 0);
    g_assert_cmpstr(geezer_controller_config(c)->quality, ==, "MP3_320");
    g_assert_cmpint(geezer_controller_effective_quality(c), ==, GEEZER_QUALITY_320);
    g_assert_cmpuint(f.account_changes, ==, 4);
    fixture_clear(&f);
}

static gboolean preparation_ready(GeezerController *controller)
{
    gboolean ready;
    geezer_controller_test_preparation(controller, NULL, NULL, NULL, &ready, NULL);
    return ready;
}

static gboolean gain_matches(GstElement *preamp, gfloat expected)
{
    gfloat gain;
    g_object_get(preamp, "amplification", &gain, NULL);
    return ABS(gain - expected) < 0.001;
}

static void test_normalise_source(gconstpointer album_first)
{
    Fixture f;
    fixture_init_config(&f, token, TRUE, TRUE);
    GeezerController *c = f.controller;
    GeezerPlayer *p = geezer_controller_player(c);
    if (!geezer_player_has_preamp(p)) {
        g_test_skip("Optional GStreamer preamp unavailable");
        fixture_clear(&f);
        return;
    }
    g_autoptr(GstElement) sink = geezer_player_test_audio_sink_ref(p);
    g_autoptr(GstObject) output = gst_object_get_parent(GST_OBJECT(sink));
    g_autoptr(GstIterator) it = gst_bin_iterate_all_by_element_factory_name(GST_BIN(output), "audioamplify");
    g_auto(GValue) element = G_VALUE_INIT;
    g_assert_cmpint(gst_iterator_next(it, &element), ==, GST_ITERATOR_OK);
    GstElement *preamp = g_value_get_object(&element);

    /* Same source track, same fallback recording, same album metadata; only provenance differs. */
    g_mutex_lock(&f.mutex); f.collection_total = 1; g_mutex_unlock(&f.mutex);
    fixture_audio_duration(&f, 3);
    const gchar *album = "/album/12", *single = "/track/100000";
    geezer_controller_play_path(c, album_first ? album : single, FALSE);
    geezer_controller_pause(c);
    ready(&f, GEEZER_PLAYER_PAUSED);
    queue_path(&f, album_first ? single : album, GEEZER_QUEUE_APPEND);
    geezer_controller_play(c);
    WAIT_UNTIL(preparation_ready(c) && gain_matches(preamp, album_first ? 1.0 : 0.5012));
    g_assert_cmpuint(geezer_controller_current_index(c), ==, 0);
    g_assert_cmpfloat(geezer_controller_current(c)->track->normalise_db, ==, -6.0);
    WAIT_UNTIL(geezer_controller_current_index(c) == 1 && gain_matches(preamp, album_first ? 0.5012 : 1.0));
    g_assert_cmpuint(media_calls(&f), ==, 2);
    if (album_first) { /* Toggle the promoted single without re-resolving it. */
        geezer_controller_set_normalise_volume(c, FALSE);
        g_assert_false(geezer_controller_config(c)->normalise_volume);
        WAIT_UNTIL(gain_matches(preamp, 1.0));
        geezer_controller_set_normalise_volume(c, TRUE);
        g_assert_true(geezer_controller_config(c)->normalise_volume);
        WAIT_UNTIL(gain_matches(preamp, 0.5012));
        g_assert_cmpuint(media_calls(&f), ==, 2);
    }
    g_assert_cmpuint(f.errors, ==, 0);
    fixture_clear(&f);
}

static void deny_rows(Fixture *f, guint mask)
{
    g_mutex_lock(&f->mutex);
    f->denied_rows = mask;
    g_mutex_unlock(&f->mutex);
}

static void test_availability_context(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    deny_rows(&f, (1u << 0) | (1u << 3)); /* First of three identical IDs and a later, different song. */
    browse(&f, "/album/12", FALSE);
    g_assert_cmpuint(geezer_controller_listing(c)->length, ==, 6);
    geezer_controller_set_shuffle(c, TRUE);
    geezer_controller_play_listing(c, 2);
    geezer_controller_pause(c);
    ready(&f, GEEZER_PLAYER_PAUSED);
    g_assert_cmpuint(geezer_controller_queue(c)->len, ==, 4);
    g_assert_cmpuint(geezer_controller_current_index(c), ==, 1);
    assert_source(c, GEEZER_PLAYER_PAUSED, 2);
    geezer_controller_set_shuffle(c, FALSE);
    const guint positions[] = {1, 2, 4, 5};
    for (guint i = 0; i < G_N_ELEMENTS(positions); ++i)
        g_assert_cmpuint(queue_item(c, i)->source_position, ==, positions[i]);
    g_assert_cmpuint(queue_item(c, 1)->source_occurrence, ==, 1);
    g_assert_cmpuint(queue_item(c, 2)->source_occurrence, ==, 2);
    g_assert_cmpstr(queue_item(c, 1)->source_track_id, ==, queue_item(c, 2)->source_track_id);
    g_assert_cmpuint(queue_item(c, 1)->serial, !=, queue_item(c, 2)->serial);

    /* Captured rows, not a fresh generated mix. */
    browse(&f, "/flow", FALSE);
    guint mixes = mix_calls(&f);
    geezer_controller_play_listing(c, 2);
    geezer_controller_pause(c);
    ready(&f, GEEZER_PLAYER_PAUSED);
    g_assert_cmpuint(geezer_controller_queue(c)->len, ==, 2);
    g_assert_cmpuint(mix_calls(&f), ==, mixes);
    assert_source(c, GEEZER_PLAYER_PAUSED, 2);

    /* An unknown/eligible first track is attempted at the requested quality;
     * an actual resolution error does not advance to another eligible row. */
    g_mutex_lock(&f.mutex); f.media_error = TRUE; g_mutex_unlock(&f.mutex);
    geezer_controller_set_quality(c, GEEZER_QUALITY_FLAC);
    guint calls = media_calls(&f);
    geezer_controller_play_path(c, "/album/12", FALSE);
    WAIT_UNTIL(f.errors && !geezer_controller_loading(c));
    g_assert_cmpuint(f.errors, ==, 1);
    g_assert_cmpuint(media_calls(&f), ==, calls + 1);
    assert_media_format(&f, calls, "FLAC");
    g_assert_false(geezer_controller_active(c));
    g_assert_cmpuint(geezer_controller_current(c)->source_position, ==, 1);
    fixture_clear(&f);
}

static void test_availability_direct_album_eos(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    fixture_audio_duration(&f, 60); /* Keep the first song outside the successor preparation window. */
    GeezerController *c = f.controller;
    geezer_controller_play_path(c, "/album/15", FALSE); /* No preceding album browse. */
    ready(&f, GEEZER_PLAYER_PLAYING);
    g_assert_cmpuint(geezer_controller_queue(c)->len, ==, 13);
    for (guint i = 0; i < 13; ++i) {
        GeezerQueueItem *item = queue_item(c, i);
        g_autofree gchar *id = g_strdup_printf("%u", i + 2);
        g_assert_cmpstr(item->source_track_id, ==, id);
        g_assert_cmpuint(item->source_position + 1, ==, i + 2);
    }
    g_assert_cmpuint(geezer_controller_current_index(c), ==, 0);
    g_assert_cmpuint(media_calls(&f), ==, 1);

    guint64 last = queue_item(c, 12)->serial;
    geezer_controller_play_serial(c, last);
    ready(&f, GEEZER_PLAYER_PLAYING);
    g_assert_cmpuint(geezer_controller_current(c)->serial, ==, last);
    geezer_controller_seek(c, geezer_controller_duration(c) - 350 * G_TIME_SPAN_MILLISECOND);
    WAIT_UNTIL(!geezer_controller_active(c));
    GeezerListeningSnapshot final;
    geezer_player_listening_snapshot(geezer_controller_player(c), &final);
    g_assert_true(final.completed);
    g_assert_cmpuint(geezer_controller_current(c)->serial, ==, last);
    g_assert_cmpint(geezer_controller_state(c), ==, GEEZER_PLAYER_STOPPED);
    g_assert_cmpuint(media_calls(&f), ==, 2);
    g_assert_cmpuint(f.errors, ==, 0);
    fixture_clear(&f);
}

static void test_availability_batch(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    track_paused(&f);
    deny_rows(&f, (1u << 0) | (1u << 3));
    browse(&f, "/album/12", FALSE);
    BatchResults results = {0};
    g_signal_connect(c, "queue-batch-finished", G_CALLBACK(batch_finished), &results);
    guint64 id;
    const gchar *paths[] = {"/track/919191", "/album/12"};
    g_assert_true(geezer_controller_queue_paths_tracked(c, paths, 2, GEEZER_QUEUE_APPEND, &id));
    WAIT_UNTIL(results.count == 1);
    g_assert_true(batch_result(&results, id)->success);
    g_assert_cmpuint(geezer_controller_queue(c)->len, ==, 5);
    g_assert_cmpuint(queue_item(c, 1)->source_position, ==, 1);
    g_assert_cmpuint(queue_item(c, 3)->source_occurrence, ==, 2);
    const guint denied[] = {3, 0}, invalid[] = {2, G_MAXUINT};
    g_assert_false(geezer_controller_queue_listing_tracked(c, denied, 2, GEEZER_QUEUE_APPEND, &id));
    g_assert_cmpuint(id, ==, 0);
    g_assert_false(geezer_controller_queue_listing_tracked(c, invalid, 2, GEEZER_QUEUE_NEXT, &id));
    g_assert_cmpuint(f.errors, ==, 2);
    g_assert_cmpuint(results.count, ==, 1); /* Neither synchronous rejection was accepted. */
    /* The first (denied) and third occurrences of 400001 have identical paths. */
    const guint rows[] = {4, 0, 2, 3};
    g_assert_true(geezer_controller_queue_listing_tracked(c, rows, 4, GEEZER_QUEUE_NEXT, &id));
    geezer_controller_browse(c, "/", FALSE);
    WAIT_UNTIL(results.count == 2 && !geezer_controller_browsing(c));
    g_assert_true(batch_result(&results, id)->success);
    g_assert_cmpuint(geezer_controller_queue(c)->len, ==, 7);
    for (guint i = 1; i <= 2; ++i) {
        g_assert_cmpstr(queue_item(c, i)->source_path, ==, "/album/12");
        g_assert_cmpuint(queue_item(c, i)->source_position, ==, i == 1 ? 4 : 2);
        g_assert_cmpuint(queue_item(c, i)->source_occurrence, ==, i == 1 ? 2 : 1);
    }
    guint64 serials[7];
    capture_serials(c, serials, 7);
    g_assert_true(geezer_controller_queue_paths_tracked(c, paths, 1, GEEZER_QUEUE_NEXT, &id));
    WAIT_UNTIL(results.count == 3);
    g_assert_false(batch_result(&results, id)->success);
    g_assert_cmpuint(f.errors, ==, 3);
    assert_serials(c, serials, 7);
    g_assert_true(geezer_controller_can_undo(c));
    fixture_clear(&f);
}

static void test_availability_rejected_play(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    fixture_audio_duration(&f, 25); /* Inside the prepare window, well away from natural EOS. */
    deny_rows(&f, (1u << 0) | (1u << 2));
    browse(&f, "/playlist/12", FALSE);
    geezer_controller_play_path(c, "/playlist/12", FALSE);
    ready(&f, GEEZER_PLAYER_PLAYING);
    WAIT_UNTIL(preparation_ready(c));
    guint64 token, successor, serials[4], rev = geezer_controller_queue_revision(c);
    geezer_controller_test_preparation(c, &token, &successor, NULL, NULL, NULL);
    capture_serials(c, serials, 4);
    g_assert_cmpuint(successor, ==, serials[1]);
    g_assert_cmpuint(queue_item(c, 1)->source_position, ==, 3);
    GeezerPlayer *player = geezer_controller_player(c);
    GeezerListeningSnapshot prior, after;
    geezer_player_listening_snapshot(player, &prior);
    guint media = media_calls(&f);
    guint reads = playlist_calls(&f, 12);
    geezer_controller_play_listing(c, 0); /* Direct known denial: no refetch. */
    g_assert_cmpuint(f.errors, ==, 1);
    g_assert_cmpuint(playlist_calls(&f, 12), ==, reads);

    deny_rows(&f, G_MAXUINT);
    guint hold = gate_add(&f, "playlist:12");
    geezer_controller_play_path(c, "/playlist/12", FALSE);
    WAIT_UNTIL(gate_entered(&f, hold));
    assert_source(c, GEEZER_PLAYER_PLAYING, 1);
    guint64 held_token;
    geezer_controller_test_preparation(c, &held_token, NULL, NULL, NULL, NULL);
    g_assert_cmpuint(held_token, ==, token);
    gate_release(&f, hold);
    WAIT_UNTIL(!geezer_controller_loading(c));
    g_assert_cmpuint(f.errors, ==, 2);
    geezer_controller_play_path(c, "/track/919191", FALSE);
    WAIT_UNTIL(!geezer_controller_loading(c));
    g_assert_cmpuint(f.errors, ==, 3);
    deny_rows(&f, 1u << 4); /* Only the clicked duplicate is newly denied. */
    geezer_controller_play_listing(c, 4);
    WAIT_UNTIL(!geezer_controller_loading(c));
    g_assert_cmpuint(f.errors, ==, 4);
    geezer_player_listening_snapshot(player, &after);
    g_assert_cmpuint(after.generation, ==, prior.generation);
    assert_serials(c, serials, 4);
    assert_source(c, GEEZER_PLAYER_PLAYING, 1);
    geezer_controller_test_preparation(c, &held_token, NULL, NULL, NULL, NULL);
    g_assert_cmpuint(held_token, ==, token);
    g_assert_true(preparation_ready(c));
    g_assert_cmpuint(geezer_controller_queue_revision(c), ==, rev);
    g_assert_cmpuint(media_calls(&f), ==, media);
    fixture_clear(&f);
}

typedef enum { FLOW_HANDOFF, FLOW_NEXT, FLOW_PREVIOUS_PAUSED, FLOW_DENIED } FlowHandoff;

static void check_flow_hold(GeezerController *c, guint *notifications)
{
    if (geezer_controller_listening_pending(c)) {
        ++*notifications;
        g_assert_true(geezer_controller_active(c)); /* A windowless app would otherwise quit. */
    }
}

static void test_flow_handoff(gconstpointer data)
{
    FlowHandoff action = GPOINTER_TO_INT(data);
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    browse(&f, "/flow", FALSE);
    geezer_controller_play_listing(c, 3);
    ready(&f, GEEZER_PLAYER_PLAYING);
    guint64 last = queue_item(c, 3)->serial, prior = queue_item(c, 2)->serial;
    WAIT_UNTIL(listened_us(&f) >= 1200000);
    guint mix = gate_add(&f, "mix"), report = gate_add(&f, "listen-report");
    if (action == FLOW_DENIED) deny_rows(&f, G_MAXUINT);
    geezer_controller_seek(c, 7650000);
    WAIT_UNTIL(gate_entered(&f, mix) && gate_entered(&f, report));
    g_assert_true(geezer_controller_active(c));
    g_assert_cmpint(geezer_controller_state(c), ==, GEEZER_PLAYER_PLAYING);
    guint notifications = 0;
    if (action != FLOW_DENIED)
        g_signal_connect(c, "changed", G_CALLBACK(check_flow_hold), &notifications);
    if (action == FLOW_NEXT) geezer_controller_next(c);
    else if (action == FLOW_PREVIOUS_PAUSED) {
        geezer_controller_pause(c);
        geezer_controller_previous(c);
    } else gate_release(&f, mix);
    WAIT_UNTIL(!geezer_controller_loading(c));
    if (action == FLOW_DENIED) {
        g_assert_cmpuint(f.errors, ==, 1);
        g_assert_false(geezer_controller_active(c));
        g_assert_cmpint(geezer_controller_state(c), ==, GEEZER_PLAYER_STOPPED);
        g_assert_cmpuint(geezer_controller_current(c)->serial, ==, last);
    } else {
        ready(&f, action == FLOW_PREVIOUS_PAUSED ? GEEZER_PLAYER_PAUSED : GEEZER_PLAYER_PLAYING);
        guint64 serial = geezer_controller_current(c)->serial;
        if (action == FLOW_PREVIOUS_PAUSED) g_assert_cmpuint(serial, ==, prior);
        else g_assert_cmpuint(serial, >, last);
        gate_release(&f, mix); /* A superseded collection may still deliver. */
        WAIT_UNTIL(!read_admitted(c, GEEZER_TEST_READ_COLLECTION));
        g_assert_cmpuint(geezer_controller_current(c)->serial, ==, serial);
        g_assert_cmpuint(notifications, >, 0);
        g_signal_handlers_disconnect_by_data(c, &notifications);
    }
    gate_release(&f, report);
    fixture_clear(&f);
}

/* Let the synthetic audio run to EOS; neither a Next command nor seeking to
 * the end proves that this occurrence was actually heard. */
static GeezerController *continuation_fixture(Fixture *f)
{
    fixture_init(f, TRUE);
    fixture_audio_duration(f, 2);
    geezer_controller_set_queue_continuation(f->controller, TRUE);
    return f->controller;
}

static void test_continuation_refill(void)
{
    Fixture f;
    GeezerController *c = continuation_fixture(&f);
    geezer_controller_set_send_listening_history(c, FALSE);
    guint history = history_calls(&f, 0); /* Home may have read it at sign-in. */
    g_mutex_lock(&f.mutex); f.radio_track = 730003; g_mutex_unlock(&f.mutex);
    guint first = gate_add(&f, "mix:artist:93"), second = gate_add(&f, "mix:artist:93");
    geezer_controller_play_path(c, "/track/730005", FALSE);
    ready(&f, GEEZER_PLAYER_PLAYING);
    guint64 original = geezer_controller_current(c)->serial;
    WAIT_UNTIL(gate_entered(&f, first));
    GeezerListeningSnapshot ended;
    geezer_player_listening_snapshot(geezer_controller_player(c), &ended);
    g_assert_true(ended.completed);
    assert_serials(c, &original, 1);
    gate_release(&f, first);
    WAIT_UNTIL(geezer_controller_current_index(c) == 1);
    ready(&f, GEEZER_PLAYER_PLAYING);
    g_assert_cmpstr(queue_item(c, 0)->source_track_id, ==, "730005");
    g_assert_cmpstr(queue_item(c, 1)->source_track_id, ==, "730003");
    guint64 serials[] = {original, queue_item(c, 1)->serial};
    g_assert_cmpuint(serials[1], !=, original);
    assert_serials(c, serials, G_N_ELEMENTS(serials));

    /* Keep the user's seed, not the recommendation's artist. The second
     * response repeats an earlier occurrence, not the current track or its
     * resolved fallback ID. Filtering only the current track would loop. */
    WAIT_UNTIL(gate_entered(&f, second));
    g_mutex_lock(&f.mutex); f.radio_track = 730005; g_mutex_unlock(&f.mutex);
    gate_release(&f, second);
    WAIT_UNTIL(!geezer_controller_active(c) && !read_admitted(c, GEEZER_TEST_READ_COLLECTION));
    assert_serials(c, serials, G_N_ELEMENTS(serials));
    g_assert_cmpuint(geezer_controller_current(c)->serial, ==, serials[1]);
    g_assert_cmpint(geezer_controller_state(c), ==, GEEZER_PLAYER_STOPPED);
    g_assert_cmpuint(mix_calls(&f), ==, 2);
    g_assert_cmpuint(media_calls(&f), ==, 2);
    WAIT_UNTIL(!geezer_controller_listening_pending(c));
    g_assert_cmpuint(listen_count(&f, FALSE), ==, 0);
    g_assert_cmpuint(listen_count(&f, TRUE), ==, 0);
    g_assert_cmpuint(history_calls(&f, 0), ==, history);
    g_assert_true(geezer_controller_config(c)->disable_listening_history);
    g_assert_cmpuint(f.errors, ==, 0);
    fixture_clear(&f);
}

static void test_track_mix_replace(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    fixture_audio_duration(&f, 60);
    GeezerController *c = f.controller;
    geezer_controller_play_path(c, "/track/730005", FALSE);
    ready(&f, GEEZER_PLAYER_PLAYING);
    guint64 serial = geezer_controller_current(c)->serial, revision = geezer_controller_queue_revision(c);
    guint gate = gate_add(&f, "mix:track");
    geezer_controller_play_path(c, "/mix/800010", FALSE);
    WAIT_UNTIL(gate_entered(&f, gate));
    assert_serials(c, &serial, 1);
    g_assert_cmpint(geezer_controller_source_state(c), ==, GEEZER_PLAYER_PLAYING);
    g_mutex_lock(&f.mutex); f.radio_reply = RADIO_FAILURE; g_mutex_unlock(&f.mutex);
    gate_release(&f, gate);
    WAIT_UNTIL(f.errors == 1);
    g_assert_null(strstr(f.last_error, "CANARY"));
    g_assert_cmpuint(geezer_controller_queue_revision(c), ==, revision);
    assert_serials(c, &serial, 1);
    g_assert_cmpint(geezer_controller_source_state(c), ==, GEEZER_PLAYER_PLAYING);
    g_assert_cmpuint(media_calls(&f), ==, 1);
    f.errors = 0;
    g_mutex_lock(&f.mutex); f.radio_reply = RADIO_TRACKS; f.denied_rows = 2; g_mutex_unlock(&f.mutex);
    gate = gate_add(&f, "mix:track");
    geezer_controller_play_path(c, "/mix/800010", FALSE);
    WAIT_UNTIL(gate_entered(&f, gate));
    geezer_controller_play_path(c, "/mix/800010", FALSE);
    ready(&f, GEEZER_PLAYER_PLAYING);
    guint64 seed = geezer_controller_current(c)->serial;
    gate_release(&f, gate);
    WAIT_UNTIL(!read_admitted(c, GEEZER_TEST_READ_COLLECTION));
    g_assert_cmpuint(geezer_controller_current(c)->serial, ==, seed);
    g_assert_cmpuint(seed, !=, serial);
    g_assert_cmpuint(geezer_controller_queue(c)->len, ==, 3);
    g_assert_cmpstr(geezer_controller_source_path(c), ==, "/mix/800010");
    g_assert_cmpstr(geezer_controller_source_title(c), ==, "Track Mix — Mix fixture");
    g_assert_cmpstr(queue_item(c, 0)->source_track_id, ==, "800010");
    g_assert_cmpstr(queue_item(c, 0)->track->id, ==, "123456"); /* Resolved substitute, not the seed. */
    g_assert_cmpstr(queue_item(c, 1)->source_track_id, ==, "800012");
    g_assert_cmpstr(queue_item(c, 2)->source_track_id, ==, "800013");
    g_assert_cmpuint(media_calls(&f), ==, 2);
    g_assert_cmpuint(f.errors, ==, 0);
    fixture_clear(&f);
}

static void count_eos(GeezerPlayer *player G_GNUC_UNUSED, guint *count)
{
    ++*count;
}

static void test_track_mix_eos_failure(gconstpointer data)
{
    gboolean interrupted_refill = GPOINTER_TO_INT(data);
    Fixture f;
    GeezerController *c = continuation_fixture(&f);
    guint ended = 0, mix = gate_add(&f, "mix:track"), radio = gate_add(&f, "mix:artist:93");
    g_signal_connect_after(geezer_controller_player(c), "end-of-stream", G_CALLBACK(count_eos), &ended);
    geezer_controller_play_path(c, "/track/730005", FALSE);
    ready(&f, GEEZER_PLAYER_PLAYING);
    guint64 original = geezer_controller_current(c)->serial;
    if (interrupted_refill) WAIT_UNTIL(gate_entered(&f, radio));
    geezer_controller_play_path(c, "/mix/800010", FALSE);
    if (interrupted_refill) gate_release(&f, radio);
    WAIT_UNTIL(gate_entered(&f, mix));
    if (!interrupted_refill) g_assert_cmpuint(ended, ==, 0);
    WAIT_UNTIL(ended == 1); /* Controller has processed the natural end, not just the stopped state. */
    assert_serials(c, &original, 1);
    g_assert_cmpint(gate_entered(&f, radio), ==, interrupted_refill);
    g_mutex_lock(&f.mutex); f.radio_reply = RADIO_FAILURE; g_mutex_unlock(&f.mutex);
    gate_release(&f, mix);
    WAIT_UNTIL(f.errors == 1);
    if (interrupted_refill) {
        WAIT_UNTIL(!read_admitted(c, GEEZER_TEST_READ_COLLECTION));
        g_assert_false(geezer_controller_active(c));
        assert_serials(c, &original, 1);
    } else {
        WAIT_UNTIL(gate_entered(&f, radio) || !geezer_controller_active(c));
        g_assert_true(gate_entered(&f, radio));
        g_assert_true(geezer_controller_active(c));
        f.errors = 0;
        deny_rows(&f, 14); /* One successor, no speculative load of a third song. */
        g_mutex_lock(&f.mutex); f.radio_reply = RADIO_TRACKS; g_mutex_unlock(&f.mutex);
        gate_release(&f, radio);
        ready(&f, GEEZER_PLAYER_PLAYING);
        g_assert_cmpuint(queue_item(c, 0)->serial, ==, original);
        g_assert_cmpuint(geezer_controller_current_index(c), ==, 1);
        g_assert_cmpstr(geezer_controller_source_path(c), ==, "/artist/93/radio");
    }
    g_assert_cmpuint(mix_calls(&f), ==, 2);
    g_assert_cmpuint(media_calls(&f), ==, interrupted_refill ? 1 : 2);
    fixture_clear(&f);
}

static void test_track_mix_end(gconstpointer data)
{
    Fixture f;
    fixture_init(&f, TRUE);
    fixture_audio_duration(&f, 2);
    GeezerController *c = f.controller;
    gboolean enabled = GPOINTER_TO_INT(data);
    geezer_controller_set_queue_continuation(c, enabled);
    g_mutex_lock(&f.mutex); f.denied_rows = 14; g_mutex_unlock(&f.mutex);
    geezer_controller_play_path(c, "/mix/800010", FALSE);
    ready(&f, GEEZER_PLAYER_PLAYING);
    GeezerSession *snapshot = geezer_controller_snapshot(c);
    g_assert_nonnull(snapshot);
    g_assert_false(snapshot->flow);
    g_assert_cmpuint(snapshot->items->len, ==, 1);
    geezer_session_free(snapshot);
    if (enabled) {
        WAIT_UNTIL(!g_strcmp0(geezer_controller_source_path(c), "/artist/77/radio"));
        ready(&f, GEEZER_PLAYER_PLAYING);
    } else WAIT_UNTIL(!geezer_controller_active(c));
    g_assert_cmpuint(mix_calls(&f), ==, enabled ? 2 : 1);
    g_assert_cmpuint(f.errors, ==, 0);
    fixture_clear(&f);
}

static void test_continuation_default(void)
{
    Fixture f;
    fixture_init(&f, TRUE); /* Deliberately do not call the setter. */
    fixture_audio_duration(&f, 2);
    GeezerController *c = f.controller;
    geezer_controller_play_path(c, "/track/123456", FALSE);
    ready(&f, GEEZER_PLAYER_PLAYING);
    guint64 original = geezer_controller_current(c)->serial;
    WAIT_UNTIL(!geezer_controller_active(c) && !read_admitted(c, GEEZER_TEST_READ_COLLECTION));
    assert_serials(c, &original, 1);
    g_assert_cmpuint(mix_calls(&f), ==, 0);
    g_assert_cmpuint(f.errors, ==, 0);
    fixture_clear(&f);
}

static void test_continuation_mixed(gconstpointer data)
{
    gboolean tie = GPOINTER_TO_INT(data);
    Fixture f;
    GeezerController *c = continuation_fixture(&f);
    geezer_controller_set_send_listening_history(c, FALSE);
    const gchar *paths[] = {"/track/730005", "/track/730005", "/track/730003", "/track/730004", "/track/730005"};
    g_assert_true(geezer_controller_queue_paths(c, paths, G_N_ELEMENTS(paths), GEEZER_QUEUE_NEXT));
    WAIT_UNTIL(!geezer_controller_loading(c));
    guint64 original[G_N_ELEMENTS(paths)];
    capture_serials(c, original, G_N_ELEMENTS(original));
    /* Hear 77,77,93 (majority) or only 77,93 (most recent wins the tie).
     * Counting the two unheard opening rows would always choose 93. */
    guint start = tie ? 3 : 2, radio = gate_add(&f, tie ? "mix:artist:93" : "mix:artist:77");
    geezer_controller_play_serial(c, original[start]);
    ready(&f, GEEZER_PLAYER_PLAYING);
    for (guint i = start; i < G_N_ELEMENTS(original); ++i) {
        WAIT_UNTIL(geezer_controller_current(c)->serial == original[i]);
        g_assert_cmpuint(mix_calls(&f), ==, 0);
    }
    WAIT_UNTIL(gate_entered(&f, radio));
    gate_release(&f, radio);
    WAIT_UNTIL(geezer_controller_current_index(c) == G_N_ELEMENTS(original));
    ready(&f, GEEZER_PLAYER_PLAYING);
    for (guint i = 0; i < G_N_ELEMENTS(original); ++i) {
        g_assert_cmpuint(queue_item(c, i)->serial, ==, original[i]);
        g_assert_cmpstr(queue_item(c, i)->source_path, ==, paths[i]);
    }
    g_assert_cmpuint(f.errors, ==, 0);
    fixture_clear(&f);
}

static void test_continuation_album_seed(void)
{
    Fixture f;
    GeezerController *c = continuation_fixture(&f);
    fixture_audio_duration(&f, 45);
    browse(&f, "/album/61", FALSE);
    guint radio = gate_add(&f, "mix:artist:77");
    geezer_controller_play_listing(c, geezer_controller_listing(c)->length - 1);
    ready(&f, GEEZER_PLAYER_PLAYING);
    g_assert_cmpstr(geezer_controller_current(c)->track->artist_path, ==, "/artist/93");
    GeezerPlayer *player = geezer_controller_player(c);
    WAIT_UNTIL(geezer_player_get_seekable(player));
    geezer_controller_seek(c, geezer_player_get_duration(player) - 2 * G_TIME_SPAN_SECOND);
    WAIT_UNTIL(gate_entered(&f, radio)); /* The only heard track is not the album lead. */
    gate_release(&f, radio);
    WAIT_UNTIL(!g_strcmp0(geezer_controller_source_path(c), "/artist/77/radio"));
    ready(&f, GEEZER_PLAYER_PLAYING);
    g_assert_cmpuint(f.errors, ==, 0);
    fixture_clear(&f);
}

static void test_continuation_repeat(gconstpointer data)
{
    Fixture f;
    GeezerController *c = continuation_fixture(&f);
    geezer_controller_set_repeat(c, GPOINTER_TO_INT(data));
    geezer_controller_play_path(c, "/track/730005", FALSE);
    ready(&f, GEEZER_PLAYER_PLAYING);
    guint64 original = geezer_controller_current(c)->serial;
    WAIT_UNTIL(listen_count(&f, FALSE) >= 2); /* A new playback, not just a retained current row. */
    assert_serials(c, &original, 1);
    g_assert_cmpuint(mix_calls(&f), ==, 0);
    g_assert_cmpuint(f.errors, ==, 0);
    fixture_clear(&f);
}

static void test_continuation_flow(gconstpointer data)
{
    Fixture f;
    GeezerController *c = continuation_fixture(&f);
    const gchar *path = data;
    g_mutex_lock(&f.mutex);
    f.expected_flow = g_str_has_prefix(path, "/flow/") ? path + strlen("/flow/") : NULL;
    g_mutex_unlock(&f.mutex);
    browse(&f, path, FALSE);
    guint last = geezer_controller_listing(c)->length - 1;
    guint flow = gate_add(&f, "mix"), calls = mix_calls(&f);
    geezer_controller_play_listing(c, last);
    ready(&f, GEEZER_PLAYER_PLAYING);
    guint64 original = geezer_controller_current(c)->serial;
    WAIT_UNTIL(gate_entered(&f, flow)); /* Not the artist-radio endpoint. */
    gate_release(&f, flow);
    WAIT_UNTIL(geezer_controller_current(c)->serial != original);
    ready(&f, GEEZER_PLAYER_PLAYING);
    g_assert_cmpstr(geezer_controller_source_path(c), ==, path);
    g_assert_cmpuint(mix_calls(&f), ==, calls + 1);
    g_assert_cmpuint(f.errors, ==, 0);
    fixture_clear(&f);
}

static GeezerController *flow_after_profile_failure(Fixture *f)
{
    GeezerController *c = continuation_fixture(f);
    geezer_controller_set_send_listening_history(c, FALSE);
    g_mutex_lock(&f->mutex); f->expected_flow = "genre_12"; g_mutex_unlock(&f->mutex);
    browse(f, "/flow/genre_12", FALSE);
    geezer_controller_play_listing(c, geezer_controller_listing(c)->length - 1);
    geezer_controller_pause(c);
    ready(f, GEEZER_PLAYER_PAUSED);
    g_mutex_lock(&f->mutex); f->auth_error = TRUE; g_mutex_unlock(&f->mutex);
    geezer_controller_authenticate(c);
    WAIT_UNTIL(f->errors == 1);
    g_assert_null(geezer_controller_account_id(c));
    f->errors = 0;
    g_mutex_lock(&f->mutex); f->auth_error = FALSE; g_mutex_unlock(&f->mutex);
    return c;
}

static void test_flow_profile_retry(gconstpointer eos)
{
    Fixture f;
    GeezerController *c = flow_after_profile_failure(&f);
    guint64 original = geezer_controller_current(c)->serial;
    guint calls = mix_calls(&f);
    if (eos) geezer_controller_play(c);
    else geezer_controller_next(c);
    WAIT_UNTIL(f.errors || geezer_controller_current(c)->serial != original);
    ready(&f, eos ? GEEZER_PLAYER_PLAYING : GEEZER_PLAYER_PAUSED);
    g_assert_cmpuint(mix_calls(&f), ==, calls + 1);
    g_assert_cmpstr(geezer_controller_source_path(c), ==, "/flow/genre_12");
    g_assert_false(geezer_controller_authenticated(c));
    GeezerSession *saved = geezer_controller_snapshot(c);
    g_assert_nonnull(saved);
    g_assert_cmpstr(saved->account_id, ==, "42");
    geezer_session_free(saved);
    fixture_clear(&f);
}

static void test_flow_wrong_id(void)
{
    Fixture f;
    GeezerController *c = flow_after_profile_failure(&f);
    guint64 original = geezer_controller_current(c)->serial;
    guint calls = mix_calls(&f), media = media_calls(&f);
    g_mutex_lock(&f.mutex); f.verified_id_override = 43; g_mutex_unlock(&f.mutex);
    geezer_controller_next(c);
    WAIT_UNTIL(!geezer_controller_loading(c));
    g_assert_cmpuint(f.errors, ==, 1);
    g_assert_nonnull(strstr(f.last_error, "different Deezer account"));
    g_assert_cmpuint(mix_calls(&f), ==, calls);
    g_assert_cmpuint(media_calls(&f), ==, media);
    g_assert_cmpuint(geezer_controller_current(c)->serial, ==, original);
    fixture_clear(&f);
}

static GstState sink_state(GstElement *sink)
{
    GstState state;
    gst_element_get_state(sink, &state, NULL, 0);
    return state;
}

typedef enum { FLOW_PENDING_NEXT, FLOW_PENDING_EOS, FLOW_PENDING_RESOLVE } PendingFlow;

static void test_flow_changed_owner(gconstpointer data)
{
    PendingFlow pending = GPOINTER_TO_INT(data);
    gboolean resolving = pending == FLOW_PENDING_RESOLVE;
    Fixture f;
    GeezerController *c = flow_after_profile_failure(&f);
    g_autoptr(GstElement) sink = geezer_player_test_audio_sink_ref(geezer_controller_player(c));
    guint gate = gate_add(&f, resolving ? "media" : "mix");
    if (pending == FLOW_PENDING_EOS) geezer_controller_play(c);
    else geezer_controller_next(c);
    WAIT_UNTIL(gate_entered(&f, gate));
    guint64 serial = geezer_controller_current(c)->serial;
    guint calls = mix_calls(&f), media = media_calls(&f);
    g_mutex_lock(&f.mutex); f.verified_id_override = 43; g_mutex_unlock(&f.mutex);
    geezer_controller_authenticate(c);
    WAIT_UNTIL(geezer_controller_authenticated(c) && !read_admitted(c, GEEZER_TEST_READ_PAGE) &&
               !geezer_controller_refreshing_favourites(c));
    g_assert_cmpstr(geezer_controller_account_id(c), ==, "43");
    gate_release(&f, gate);
    WAIT_UNTIL(!read_admitted(c, resolving ? GEEZER_TEST_READ_PLAYBACK : GEEZER_TEST_READ_COLLECTION));
    g_assert_cmpuint(geezer_controller_current(c)->serial, ==, serial);
    g_assert_false(geezer_controller_loading(c));
    g_assert_cmpuint(f.errors, ==, 0);
    if (pending != FLOW_PENDING_NEXT) {
        g_assert_false(geezer_controller_active(c));
        WAIT_UNTIL(sink_state(sink) == GST_STATE_NULL);
    }
    /* Neither the old reply nor a fresh playback request may use the new listener. */
    guint auth = authentication_calls(&f, 0);
    if (resolving) geezer_controller_play(c);
    else geezer_controller_next(c);
    WAIT_UNTIL(!geezer_controller_loading(c));
    g_assert_cmpuint(authentication_calls(&f, 0), ==, auth);
    g_assert_cmpuint(f.errors, ==, 1);
    g_assert_cmpuint(mix_calls(&f), ==, calls);
    g_assert_cmpuint(media_calls(&f), ==, media);
    fixture_clear(&f);
}

typedef enum { CLEAR_FLOW, CLEAR_FLOW_EMPTY, CLEAR_FLOW_DENIED, CLEAR_FLOW_EXPLICIT, CLEAR_FLOW_NEXT } ClearFlow;

static void test_clear_flow_refill(gconstpointer data)
{
    ClearFlow action = GPOINTER_TO_INT(data);
    gboolean explicit = action == CLEAR_FLOW_EXPLICIT || action == CLEAR_FLOW_NEXT;
    Fixture f;
    GeezerController *c = continuation_fixture(&f);
    browse(&f, "/flow", FALSE);
    guint last = geezer_controller_listing(c)->length - 1;
    guint refill = gate_add(&f, "mix");
    geezer_controller_play_listing(c, last);
    ready(&f, GEEZER_PLAYER_PLAYING);
    guint64 original = geezer_controller_current(c)->serial;
    g_autoptr(GstElement) sink = geezer_player_test_audio_sink_ref(geezer_controller_player(c));
    WAIT_UNTIL(sink_state(sink) == GST_STATE_PLAYING);
    WAIT_UNTIL(gate_entered(&f, refill));
    GeezerListeningSnapshot ended;
    geezer_player_listening_snapshot(geezer_controller_player(c), &ended);
    g_assert_true(ended.completed);
    guint calls = mix_calls(&f), media = media_calls(&f);
    guint replacement = 0;
    if (explicit) {
        /* Same path, but a user selection now owns the replacement. */
        replacement = gate_add(&f, "mix");
        if (action == CLEAR_FLOW_NEXT) geezer_controller_next(c);
        else geezer_controller_play_path(c, "/flow", FALSE);
        geezer_controller_pause(c);
        WAIT_UNTIL(gate_entered(&f, replacement));
    } else if (action == CLEAR_FLOW_EMPTY) {
        g_mutex_lock(&f.mutex); f.radio_reply = RADIO_EMPTY; g_mutex_unlock(&f.mutex);
    } else if (action == CLEAR_FLOW_DENIED) deny_rows(&f, G_MAXUINT);
    g_assert_true(geezer_controller_can_clear_upcoming(c));
    geezer_controller_clear_upcoming(c);
    g_assert_cmpint(geezer_controller_loading(c), ==, explicit);
    gate_release(&f, refill);
    WAIT_UNTIL(read_admitted(c, GEEZER_TEST_READ_COLLECTION) == (guint)explicit);
    g_assert_cmpuint(geezer_controller_current(c)->serial, ==, original);
    g_assert_cmpuint(media_calls(&f), ==, media);
    g_assert_cmpuint(f.errors, ==, 0);
    if (explicit) {
        g_assert_true(geezer_controller_loading(c));
        gate_release(&f, replacement);
        ready(&f, GEEZER_PLAYER_PAUSED);
        g_assert_cmpuint(geezer_controller_current(c)->serial, >, original);
        g_assert_cmpuint(mix_calls(&f), ==, calls + 1);
    } else {
        g_assert_false(geezer_controller_active(c));
        g_assert_false(geezer_controller_loading(c));
        g_assert_false(geezer_controller_can_next(c));
        g_assert_cmpuint(mix_calls(&f), ==, calls);
        /* EOS alone reports Stopped without releasing the native output. */
        WAIT_UNTIL(sink_state(sink) == GST_STATE_NULL);
        GeezerSession *saved = geezer_controller_snapshot(c);
        g_assert_nonnull(saved);
        g_assert_false(saved->flow);
        geezer_session_free(saved);
        g_assert_true(geezer_controller_can_undo(c));
        geezer_controller_undo(c);
        g_assert_true(geezer_controller_can_next(c));
        g_assert_false(geezer_controller_active(c));
    }
    fixture_clear(&f);
}

typedef enum {
    CONT_STOP, CONT_CLEAR, CONT_DISABLE, CONT_ACCOUNT, CONT_APPEND, CONT_DENIED,
    CONT_EMPTY, CONT_FAILURE, CONT_STALE_FAILURE
} ContinuationAction;

static void test_continuation_delayed(gconstpointer data)
{
    ContinuationAction action = GPOINTER_TO_INT(data);
    Fixture f;
    GeezerController *c = continuation_fixture(&f);
    guint radio = gate_add(&f, "mix:artist:93");
    geezer_controller_play_path(c, "/track/730005", FALSE);
    ready(&f, GEEZER_PLAYER_PLAYING);
    guint64 original = geezer_controller_current(c)->serial;
    WAIT_UNTIL(gate_entered(&f, radio));
    switch (action) {
    case CONT_STOP: geezer_controller_stop(c); break;
    case CONT_CLEAR: geezer_controller_clear_upcoming(c); break;
    case CONT_DISABLE:
        geezer_controller_set_queue_continuation(c, FALSE);
        geezer_controller_set_queue_continuation(c, TRUE); /* Does not revalidate the old request. */
        break;
    case CONT_ACCOUNT: {
        GeezerConfig replacement = {.arl=g_strdup(other_token), .quality=g_strdup("MP3_128")};
        geezer_controller_set_account(c, &replacement);
        geezer_config_clear(&replacement);
        WAIT_UNTIL(!g_strcmp0(geezer_controller_account_id(c), "43"));
        geezer_controller_set_queue_continuation(c, TRUE);
        break;
    }
    case CONT_APPEND: {
        const gchar *paths[] = {"/track/17"};
        g_assert_true(geezer_controller_queue_paths(c, paths, 1, GEEZER_QUEUE_APPEND));
        break;
    }
    case CONT_DENIED: deny_rows(&f, G_MAXUINT); break;
    case CONT_EMPTY:
    case CONT_FAILURE:
    case CONT_STALE_FAILURE:
        if (action == CONT_STALE_FAILURE) geezer_controller_stop(c);
        g_mutex_lock(&f.mutex);
        f.radio_reply = action == CONT_EMPTY ? RADIO_EMPTY : RADIO_FAILURE;
        g_mutex_unlock(&f.mutex);
        break;
    }
    g_assert_cmpuint(f.errors, ==, 0);
    gate_release(&f, radio);
    WAIT_UNTIL(!read_admitted(c, GEEZER_TEST_READ_COLLECTION) && !geezer_controller_loading(c));
    if (action == CONT_APPEND) {
        g_assert_cmpuint(geezer_controller_queue(c)->len, ==, 2);
        g_assert_cmpuint(queue_item(c, 0)->serial, ==, original);
        g_assert_cmpstr(queue_item(c, 1)->source_track_id, ==, "17");
        ready(&f, GEEZER_PLAYER_PLAYING);
        g_assert_cmpuint(geezer_controller_current_index(c), ==, 1);
        g_assert_cmpuint(media_calls(&f), ==, 2);
    } else {
        if (action == CONT_ACCOUNT) {
            g_assert_null(geezer_controller_current(c));
            g_assert_cmpuint(geezer_controller_queue(c)->len, ==, 0);
        } else assert_serials(c, &original, 1);
        g_assert_false(geezer_controller_active(c));
        g_assert_cmpint(geezer_controller_state(c), ==, GEEZER_PLAYER_STOPPED);
        g_assert_cmpuint(media_calls(&f), ==, 1);
    }
    g_assert_cmpuint(mix_calls(&f), ==, 1);
    g_assert_cmpuint(f.errors, ==, action == CONT_FAILURE ? 1 : 0);
    if (action == CONT_FAILURE)
        g_assert_cmpstr(f.last_error, ==, "Could not load Artist Radio to continue playback.");
    fixture_clear(&f);
}

static void test_continuation_clear_before_eos(void)
{
    Fixture f;
    GeezerController *c = continuation_fixture(&f);
    g_assert_false(geezer_controller_can_clear_upcoming(c));
    geezer_controller_play_path(c, "/track/730005", FALSE);
    ready(&f, GEEZER_PLAYER_PLAYING);
    WAIT_UNTIL(listened_us(&f) > 0);
    guint64 original = geezer_controller_current(c)->serial;
    assert_serials(c, &original, 1); /* There are no visible upcoming rows to clear. */
    g_assert_true(geezer_controller_can_clear_upcoming(c));
    geezer_controller_clear_upcoming(c);
    g_assert_false(geezer_controller_can_clear_upcoming(c));
    g_assert_cmpint(geezer_controller_state(c), ==, GEEZER_PLAYER_PLAYING);
    WAIT_UNTIL(!geezer_controller_active(c) && !read_admitted(c, GEEZER_TEST_READ_COLLECTION));
    GeezerListeningSnapshot final;
    geezer_player_listening_snapshot(geezer_controller_player(c), &final);
    g_assert_true(final.completed);
    assert_serials(c, &original, 1);
    g_assert_false(geezer_controller_can_clear_upcoming(c));
    g_assert_cmpuint(mix_calls(&f), ==, 0);

    /* Suppression belongs to the old queue, not to the preference. */
    geezer_controller_play_path(c, "/track/17", FALSE);
    ready(&f, GEEZER_PLAYER_PLAYING);
    WAIT_UNTIL(listened_us(&f) > 0);
    g_assert_true(geezer_controller_can_clear_upcoming(c));
    WAIT_UNTIL(geezer_controller_current_index(c) == 1);
    g_assert_cmpuint(mix_calls(&f), ==, 1);
    g_assert_cmpuint(f.errors, ==, 0);
    fixture_clear(&f);
}

static void test_continuation_committed_tail_append(void)
{
    Fixture f;
    GeezerController *c = continuation_fixture(&f);
    geezer_controller_play_path(c, "/track/730005", FALSE);
    ready(&f, GEEZER_PLAYER_PLAYING);
    guint64 seed = geezer_controller_current(c)->serial;
    WAIT_UNTIL(geezer_controller_current_index(c) == 1);
    geezer_controller_pause(c); /* Keep the same generated occurrence throughout the edits. */
    ready(&f, GEEZER_PLAYER_PAUSED);
    guint n = geezer_controller_queue(c)->len;
    g_assert_cmpuint(n, >, 2); /* A generated future really was committed. */
    /* Unlike resume below, an explicit playlist includes the committed tail. */
    guint count, repeats;
    g_autoptr(GeezerQueuePlaylist) playlist = geezer_controller_queue_playlist(c, &count, &repeats, NULL);
    g_assert_nonnull(playlist);
    g_assert_cmpuint(count + repeats, ==, n - 1);
    g_autofree guint64 *serials = g_new(guint64, n);
    capture_serials(c, serials, n);
    g_assert_cmpuint(serials[0], ==, seed);

    GeezerSession *saved = geezer_controller_snapshot(c);
    g_assert_nonnull(saved);
    g_assert_cmpuint(saved->items->len, ==, 2);
    g_assert_cmpuint(saved->cursor, ==, 1);
    for (guint i = 0; i < saved->items->len; ++i)
        g_assert_cmpuint(((GeezerSessionItem *)saved->items->pdata[i])->serial, ==, serials[i]);
    geezer_session_free(saved);

    BatchResults results = {0};
    g_signal_connect(c, "queue-batch-finished", G_CALLBACK(batch_finished), &results);
    g_mutex_lock(&f.mutex); f.fail_playlist_offset = 100; g_mutex_unlock(&f.mutex);
    /* A failed later page, then an entirely denied selection, then a valid append. */
    const gchar *paths[] = {"/playlist/13", "/track/919191", "/track/17"};
    for (guint i = 0; i < G_N_ELEMENTS(paths); ++i) {
        guint64 id;
        g_assert_true(geezer_controller_queue_paths_tracked(c, &paths[i], 1, GEEZER_QUEUE_APPEND, &id));
        assert_serials(c, serials, n); /* Submission is not a commit. */
        WAIT_UNTIL(batch_result(&results, id));
        gboolean success = i == 2;
        g_assert_cmpint(batch_result(&results, id)->success, ==, success);
        g_assert_cmpuint(geezer_controller_current(c)->serial, ==, serials[1]);
        if (!success) assert_serials(c, serials, n);
    }
    g_assert_cmpuint(geezer_controller_queue(c)->len, ==, 3);
    g_assert_cmpuint(queue_item(c, 0)->serial, ==, seed);
    g_assert_cmpuint(queue_item(c, 1)->serial, ==, serials[1]);
    g_assert_cmpstr(queue_item(c, 2)->source_track_id, ==, "17");
    guint64 committed[] = {seed, serials[1], queue_item(c, 2)->serial};
    geezer_controller_set_queue_continuation(c, FALSE);
    assert_serials(c, committed, G_N_ELEMENTS(committed));
    g_assert_cmpuint(geezer_controller_current(c)->serial, ==, serials[1]);
    g_assert_cmpint(geezer_controller_state(c), ==, GEEZER_PLAYER_PAUSED);
    g_assert_cmpuint(f.errors, ==, 2);
    fixture_clear(&f);
}

static void test_continuation_restore(void)
{
    Fixture f;
    GeezerController *c = continuation_fixture(&f);
    geezer_controller_play_path(c, "/track/730005", FALSE);
    ready(&f, GEEZER_PLAYER_PLAYING);
    GeezerSession *saved = geezer_controller_snapshot(c);
    g_assert_nonnull(saved);

    g_assert_cmpuint(f.errors, ==, 0);
    fixture_clear(&f);

    c = continuation_fixture(&f);
    g_assert_true(geezer_controller_restore_session(c, saved));
    geezer_session_free(saved);
    WAIT_UNTIL(!read_admitted(c, GEEZER_TEST_READ_PLAYBACK) && !geezer_player_get_loading(geezer_controller_player(c)));
    g_assert_cmpuint(geezer_controller_queue(c)->len, ==, 1);
    g_assert_cmpstr(geezer_controller_current(c)->source_track_id, ==, "730005");
    g_assert_false(geezer_controller_active(c));
    g_assert_cmpuint(media_calls(&f), ==, 1);
    g_assert_cmpuint(mix_calls(&f), ==, 0);
    g_assert_cmpuint(f.errors, ==, 0);
    fixture_clear(&f);
}

static void test_replacement_resume_current(gconstpointer listing)
{
    Fixture f;
    fixture_init(&f, TRUE);
    fixture_audio_duration(&f, 60); /* No speculative media request after resuming. */
    GeezerController *c = f.controller;
    browse(&f, "/playlist/12", FALSE);
    geezer_controller_play_listing(c, 2);
    geezer_controller_pause(c);
    ready(&f, GEEZER_PLAYER_PAUSED);
    geezer_controller_seek(c, 2200000);
    WAIT_UNTIL(geezer_controller_position(c) >= 2100000);
    guint64 serial = geezer_controller_current(c)->serial, revision = geezer_controller_queue_revision(c);
    guint media = media_calls(&f), reads = playlist_calls(&f, 12);
    guint hold = gate_add(&f, "playlist:13");
    geezer_controller_play_path(c, "/playlist/13", FALSE);
    WAIT_UNTIL(gate_entered(&f, hold));
    if (listing) geezer_controller_play_listing(c, 2);
    else geezer_controller_play_serial(c, serial);
    ready(&f, GEEZER_PLAYER_PLAYING);
    gate_release(&f, hold);
    WAIT_UNTIL(!read_admitted(c, GEEZER_TEST_READ_COLLECTION));
    g_assert_cmpuint(geezer_controller_current(c)->serial, ==, serial);
    g_assert_cmpuint(geezer_controller_queue_revision(c), ==, revision);
    g_assert_cmpint(geezer_controller_position(c), >=, 2100000);
    g_assert_cmpuint(media_calls(&f), ==, media);
    g_assert_cmpuint(playlist_calls(&f, 12), ==, reads);
    g_assert_cmpuint(f.errors, ==, 0);
    fixture_clear(&f);
}

static gboolean preparation_failed(GeezerController *controller)
{
    gboolean failed;
    geezer_controller_test_preparation(controller, NULL, NULL, NULL, NULL, &failed);
    return failed;
}

typedef struct {
    Fixture *fixture;
    guint transitions;
    guint64 serials[3], first_generation;
    gint64 started_us;
} GaplessObservation;

static void gapless_transition_observed(GeezerPlayer *player,
    const GeezerPlayerTransition *transition, GaplessObservation *observed)
{
    GeezerController *controller = observed->fixture->controller;
    guint index = ++observed->transitions;
    g_assert_cmpuint(index, <=, 2);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, observed->serials[index]);
    assert_source(controller, GEEZER_PLAYER_PLAYING, index);
    g_assert_cmpuint(geezer_controller_current_index(controller), ==, index);
    g_assert_cmpstr(geezer_controller_current(controller)->track->id, ==, "123456");
    g_assert_true(geezer_controller_current(controller)->track->recording_verified);
    g_assert_null(geezer_controller_current(controller)->track->media_uri);
    g_assert_cmpuint(transition->previous.generation, ==, observed->first_generation + index - 1);
    g_assert_cmpuint(transition->current.generation, ==, observed->first_generation + index);
    g_assert_true(transition->previous.completed);
    g_assert_false(transition->current.completed);
    g_assert_cmpint(geezer_player_get_state(player), ==, GEEZER_PLAYER_PLAYING);
    g_assert_true(geezer_controller_active(controller));
    g_test_message("native boundary %u: previous listened=%" G_GINT64_FORMAT
        " us, started=%d, current position=%" G_GINT64_FORMAT
        " us, elapsed=%" G_GINT64_FORMAT " us", index,
        transition->previous.listened_us, transition->previous.started,
        geezer_player_get_position(player), g_get_monotonic_time() - observed->started_us);
}

static void test_gapless_native_sequence(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    browse(&fixture, "/playlist/12", FALSE);
    fixture_audio_duration(&fixture, 2);
    gapless_queue_paused(&fixture, 3);
    GeezerController *controller = fixture.controller;
    GeezerPlayer *player = geezer_controller_player(controller);
    GPtrArray *queue = geezer_controller_queue(controller);
    GaplessObservation observed = {.fixture = &fixture};
    for (guint i = 0; i < 3; ++i)
        observed.serials[i] = ((GeezerQueueItem *)g_ptr_array_index(queue, i))->serial;
    GeezerListeningSnapshot snapshot;
    geezer_player_listening_snapshot(player, &snapshot);
    observed.first_generation = snapshot.generation;
    gchar *unresolved = g_strdup(((GeezerQueueItem *)g_ptr_array_index(queue, 1))->track->id);
    g_signal_connect(player, "transition", G_CALLBACK(gapless_transition_observed), &observed);
    observed.started_us = g_get_monotonic_time();
    /* A keeps its loaded format. B captures FLAC before the next edit, even
     * while its request is held; editing again after preparation leaves that
     * ticket intact. Only C should use the final preference. */
    geezer_controller_set_quality(controller, GEEZER_QUALITY_FLAC);
    guint gate = gate_add(&fixture, "media");
    geezer_controller_play(controller);
    WAIT_UNTIL(gate_entered(&fixture, gate));
    guint64 revision = geezer_controller_queue_revision(controller), pending, prepared;
    geezer_controller_test_preparation(controller, &pending, NULL, NULL, NULL, NULL);
    geezer_controller_set_quality(controller, GEEZER_QUALITY_128);
    gate_release(&fixture, gate);
    WAIT_UNTIL(preparation_ready(controller));
    geezer_controller_set_quality(controller, GEEZER_QUALITY_320);
    geezer_controller_test_preparation(controller, &prepared, NULL, NULL, NULL, NULL);
    g_assert_true(preparation_ready(controller));
    g_assert_cmpuint(prepared, ==, pending);
    assert_source(controller, GEEZER_PLAYER_PLAYING, 0); /* B is prepared; A is still current. */
    g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
    g_assert_cmpstr(geezer_controller_current(controller)->track->media_format, ==, "MP3_128");
    g_assert_cmpuint(geezer_controller_current_index(controller), ==, 0);
    g_assert_cmpstr(((GeezerQueueItem *)g_ptr_array_index(queue, 1))->track->id, ==, unresolved);
    g_free(unresolved);
    WAIT_UNTIL(observed.transitions == 1);
    WAIT_UNTIL(observed.transitions == 2);
    WAIT_UNTIL(!geezer_controller_active(controller));
    WAIT_UNTIL(!geezer_controller_listening_pending(controller));
    g_assert_cmpuint(media_calls(&fixture), ==, 3);
    g_assert_cmpuint(listen_count(&fixture, FALSE), ==, 3);
    g_assert_cmpuint(listen_count(&fixture, TRUE), ==, 3);
    const gchar *formats[] = {"MP3_128", "FLAC", "MP3_320"};
    for (guint i = 0; i < 3; ++i) {
        assert_media_format(&fixture, i, formats[i]);
        cJSON *body = listen_body(&fixture, TRUE, i, NULL);
        const cJSON *params = report_params_format(body, formats[i]);
        g_assert_null(cJSON_GetObjectItemCaseSensitive(
            cJSON_GetObjectItemCaseSensitive(params, "stat"), "next"));
        g_assert_cmpint(cJSON_GetObjectItemCaseSensitive(params, "lt")->valueint, >=, 1);
        g_assert_cmpint(cJSON_GetObjectItemCaseSensitive(params, "lt")->valueint, <=, 2);
        cJSON_Delete(body);
    }
    g_assert_cmpuint(fixture.errors, ==, 0);
    g_assert_cmpuint(fixture.listening_warnings, ==, 0);
    g_signal_handlers_disconnect_by_data(player, &observed);
    fixture_clear(&fixture);
}

typedef struct {
    GeezerController *controller;
    guint64 serial, initial_generation;
    guint transitions, discontinuities;
} GaplessRepeat;

static void gapless_repeat_transition(GeezerPlayer *player,
    const GeezerPlayerTransition *transition, GaplessRepeat *repeat)
{
    (void)player;
    ++repeat->transitions;
    g_assert_cmpuint(geezer_controller_current(repeat->controller)->serial, ==, repeat->serial);
    g_assert_cmpuint(transition->previous.generation, ==, repeat->initial_generation);
    g_assert_cmpuint(transition->current.generation, >, repeat->initial_generation);
    g_assert_cmpuint(transition->previous.seeks, ==, 0);
    g_assert_cmpuint(transition->current.seeks, ==, 0);
    g_assert_true(transition->previous.completed);
}

static void gapless_repeat_seeked(GeezerController *controller, gint64 position,
    GaplessRepeat *repeat)
{
    ++repeat->discontinuities;
    g_assert_cmpint(position, ==, 0);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, repeat->serial);
    GeezerListeningSnapshot snapshot;
    geezer_player_listening_snapshot(geezer_controller_player(controller), &snapshot);
    g_assert_cmpuint(snapshot.generation, >, repeat->initial_generation);
    g_assert_cmpuint(snapshot.seeks, ==, 0);
}

static void test_gapless_repeat_position_notification(gconstpointer data)
{
    gboolean fallback = GPOINTER_TO_INT(data);
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    fixture_audio_duration(&fixture, 2);
    gapless_queue_paused(&fixture, 1);
    GeezerController *controller = fixture.controller;
    GeezerPlayer *player = geezer_controller_player(controller);
    GeezerListeningSnapshot initial;
    geezer_player_listening_snapshot(player, &initial);
    GaplessRepeat repeat = {.controller = controller,
        .serial = geezer_controller_current(controller)->serial,
        .initial_generation = initial.generation};
    g_signal_connect(player, "transition", G_CALLBACK(gapless_repeat_transition), &repeat);
    g_signal_connect(controller, "seeked", G_CALLBACK(gapless_repeat_seeked), &repeat);
    geezer_controller_set_repeat(controller, GEEZER_REPEAT_TRACK);
    if (fallback) {
        g_mutex_lock(&fixture.mutex); fixture.media_error = TRUE; g_mutex_unlock(&fixture.mutex);
    }
    geezer_controller_play(controller);
    if (fallback) {
        WAIT_UNTIL(preparation_failed(controller));
        g_mutex_lock(&fixture.mutex); fixture.media_error = FALSE; g_mutex_unlock(&fixture.mutex);
        guint calls = media_calls(&fixture);
        WAIT_UNTIL(media_calls(&fixture) > calls);
        ready(&fixture, GEEZER_PLAYER_PLAYING);
    } else WAIT_UNTIL(repeat.transitions == 1 && repeat.discontinuities == 1);
    g_assert_cmpstr(geezer_controller_current(controller)->track->art_uri, ==, FIXTURE_COVER_URI);
    geezer_controller_stop(controller);
    WAIT_UNTIL(!geezer_controller_listening_pending(controller));
    g_assert_cmpuint(repeat.transitions, ==, fallback ? 0 : 1);
    g_assert_cmpuint(repeat.discontinuities, ==, 1);
    g_assert_cmpuint(fixture.errors, ==, 0);
    g_signal_handlers_disconnect_by_data(player, &repeat);
    g_signal_handlers_disconnect_by_data(controller, &repeat);
    fixture_clear(&fixture);
}

static void test_gapless_preparation_bound_and_priority(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    gapless_queue_paused(&fixture, 3);
    GeezerController *controller = fixture.controller;
    GPtrArray *queue = geezer_controller_queue(controller);
    guint64 current = geezer_controller_current(controller)->serial;
    guint64 b = ((GeezerQueueItem *)g_ptr_array_index(queue, 1))->serial;
    guint64 c = ((GeezerQueueItem *)g_ptr_array_index(queue, 2))->serial;
    guint gate = gate_add(&fixture, "media");
    geezer_controller_play(controller);
    WAIT_UNTIL(gate_entered(&fixture, gate));
    assert_read_counts(controller, GEEZER_TEST_READ_PLAYBACK, 1, 0);
    guint calls = media_calls(&fixture);
    guint64 token, same;
    geezer_controller_test_preparation(controller, &token, NULL, NULL, NULL, NULL);
    g_assert_cmpuint(token, >, 0);
    /* Unrelated metadata/position changes and tail appends retain eligibility. */
    geezer_controller_set_volume(controller, 0.7);
    geezer_controller_play_path(controller, "/playlist/4", TRUE);
    WAIT_UNTIL(queue->len == 4 && !geezer_controller_loading(controller));
    geezer_controller_test_preparation(controller, &same, NULL, NULL, NULL, NULL);
    g_assert_cmpuint(same, ==, token);
    g_assert_cmpuint(media_calls(&fixture), ==, calls);
    for (guint i = 0; i < 1000; ++i) {
        g_assert_true(geezer_controller_move_serial(controller, i % 2 ? b : c, i % 2 ? c : b));
        assert_read_counts(controller, GEEZER_TEST_READ_PLAYBACK, 1, 1);
        g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, current);
    }
    g_assert_true(geezer_controller_move_serial(controller, c, b));
    assert_read_counts(controller, GEEZER_TEST_READ_PLAYBACK, 1, 1);
    g_assert_cmpuint(media_calls(&fixture), ==, calls);
    /* Foreground Next replaces the newest pending speculation; the cancelled
     * worker still occupies its only slot until its late reply is delivered. */
    geezer_controller_set_quality(controller, GEEZER_QUALITY_320);
    geezer_controller_next(controller);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, c);
    assert_read_counts(controller, GEEZER_TEST_READ_PLAYBACK, 1, 1);
    geezer_controller_set_quality(controller, GEEZER_QUALITY_FLAC);
    gate_release(&fixture, gate);
    ready(&fixture, GEEZER_PLAYER_PLAYING);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, c);
    assert_media_format(&fixture, calls, "MP3_320"); /* Captured before admission. */
    g_assert_cmpstr(geezer_controller_current(controller)->track->media_format, ==, "MP3_320");
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_media_listener_mismatch(gconstpointer prepare)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    geezer_controller_set_send_listening_history(c, FALSE);
    gapless_queue_paused(&f, 2);
    guint calls = media_calls(&f);
    gint reads = g_atomic_int_get(&f.track_reads);
    g_mutex_lock(&f.mutex); f.verified_id_override = 43; g_mutex_unlock(&f.mutex);
    if (prepare) {
        geezer_controller_play(c);
        WAIT_UNTIL(preparation_failed(c) || preparation_ready(c));
    } else {
        geezer_controller_next(c);
        WAIT_UNTIL(!geezer_controller_loading(c));
    }
    g_assert_cmpint(g_atomic_int_get(&f.track_reads), ==, reads);
    g_assert_cmpuint(media_calls(&f), ==, calls);
    g_assert_cmpuint(f.errors, ==, prepare ? 0 : 1);
    if (prepare) g_assert_true(preparation_failed(c));
    fixture_clear(&f);
}

static void test_single_track_preparation(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    g_assert_true(geezer_controller_open_uri(c, "/track/17"));
    geezer_controller_pause(c);
    ready(&f, GEEZER_PLAYER_PAUSED);
    GeezerQueueItem *current = geezer_controller_current(c);
    g_assert_cmpstr(current->source_track_id, ==, "17");
    g_assert_cmpstr(current->track->id, ==, "123456");
    g_assert_true(current->track->recording_verified);
    const gchar *paths[] = {"/track/18"};
    g_assert_true(geezer_controller_queue_paths(c, paths, 1, GEEZER_QUEUE_NEXT));
    WAIT_UNTIL(!geezer_controller_loading(c));
    g_assert_cmpuint(geezer_controller_queue(c)->len, ==, 2);
    GeezerQueueItem *next = queue_item(c, 1);
    g_assert_cmpstr(next->source_track_id, ==, "18");
    g_assert_cmpstr(next->track->id, ==, "18");
    /* The same recording as the valid nested fallback, now returned at top level. */
    g_atomic_int_set(&f.bad_track_read, g_atomic_int_get(&f.track_reads) + 1);
    geezer_controller_play(c);
    WAIT_UNTIL(preparation_ready(c) || preparation_failed(c));
    g_assert_true(preparation_failed(c));
    g_assert_false(preparation_ready(c));
    g_assert_true(geezer_controller_current(c) == current);
    g_assert_cmpstr(next->track->id, ==, "18");
    g_assert_cmpuint(media_calls(&f), ==, 1);
    g_assert_cmpuint(f.errors, ==, 0);
    fixture_clear(&f);
}

static void test_gapless_preparation_failure_fallback(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    fixture_audio_duration(&fixture, 2);
    gapless_queue_paused(&fixture, 2);
    GeezerController *controller = fixture.controller;
    geezer_controller_set_quality(controller, GEEZER_QUALITY_FLAC); /* No verified restriction. */
    g_mutex_lock(&fixture.mutex); fixture.media_error = TRUE; g_mutex_unlock(&fixture.mutex);
    geezer_controller_play(controller);
    WAIT_UNTIL(preparation_failed(controller));
    g_assert_cmpuint(geezer_controller_quality_limits(controller), ==, 0);
    guint calls = media_calls(&fixture);
    g_assert_cmpuint(geezer_controller_current_index(controller), ==, 0);
    g_assert_true(geezer_controller_active(controller));
    g_assert_cmpuint(fixture.errors, ==, 0);
    g_mutex_lock(&fixture.mutex); fixture.media_error = FALSE; g_mutex_unlock(&fixture.mutex);
    pump(500);
    g_assert_cmpuint(media_calls(&fixture), ==, calls); /* No per-tick retry. */
    WAIT_UNTIL(geezer_controller_current_index(controller) == 1);
    ready(&fixture, GEEZER_PLAYER_PLAYING);
    g_assert_cmpuint(media_calls(&fixture), ==, calls + 1); /* One foreground fallback. */
    assert_media_format(&fixture, calls - 1, "FLAC");
    assert_media_format(&fixture, calls, "FLAC"); /* A track error does not downgrade the retry. */
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void await_undelivered_handoff(GeezerController *c)
{
    GeezerPlayer *player = geezer_controller_player(c);
    geezer_controller_play(c);
    WAIT_UNTIL(preparation_ready(c));
    /* Hold main-context delivery. Once B reaches output the player exposes
     * A's completed snapshot until the owner reconciles the handoff. */
    GeezerListeningSnapshot a;
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    do {
        geezer_player_listening_snapshot(player, &a);
        if (a.completed) break;
        g_usleep(5 * G_TIME_SPAN_MILLISECOND);
    } while (g_get_monotonic_time() < deadline);
    g_assert_true(a.completed);
    g_assert_cmpuint(geezer_controller_current_index(c), ==, 0);
}

typedef enum { SEEK_CURRENT, SEEK_ROW, SEEK_REPEAT, SEEK_REPEAT_ROW, SEEK_PAST_END } StaleSeek;

static void test_gapless_stale_seek(gconstpointer data)
{
    StaleSeek action = GPOINTER_TO_INT(data);
    gboolean repeat = action == SEEK_REPEAT || action == SEEK_REPEAT_ROW;
    Fixture f;
    fixture_init(&f, TRUE);
    fixture_audio_duration(&f, 2);
    gapless_queue_paused(&f, repeat ? 1 : action == SEEK_PAST_END ? 3 : 2);
    GeezerController *c = f.controller;
    GeezerPlayer *player = geezer_controller_player(c);
    if (repeat) geezer_controller_set_repeat(c, GEEZER_REPEAT_TRACK);
    guint64 outgoing = geezer_controller_current(c)->serial;
    GeezerListeningSnapshot before, after;
    geezer_player_listening_snapshot(player, &before);
    await_undelivered_handoff(c);
    g_assert_true(geezer_controller_can_seek(c));
    g_assert_cmpuint(geezer_controller_current(c)->serial, ==, outgoing);
    if (action == SEEK_PAST_END) geezer_controller_seek_past_end(c);
    else if (action == SEEK_ROW || action == SEEK_REPEAT_ROW)
        g_assert_false(geezer_controller_seek_serial(c, outgoing, 1500000));
    else g_assert_false(geezer_controller_seek(c, 1500000));
    g_assert_cmpuint(geezer_controller_current_index(c), ==, repeat ? 0 : 1);
    geezer_player_listening_snapshot(player, &after);
    g_assert_cmpuint(after.generation, ==, before.generation + 1);
    g_assert_cmpint(geezer_player_get_resume_position(player), <, G_USEC_PER_SEC);
    g_assert_cmpuint(after.seeks, ==, 0);
    if (repeat) {
        /* An intent made after publication on this same row is legitimate. */
        g_assert_cmpuint(geezer_controller_current(c)->serial, ==, outgoing);
        g_assert_true(geezer_controller_seek_serial(c, outgoing, 1500000));
        g_assert_cmpint(geezer_player_get_resume_position(player), >=, 1500000);
    } else if (action == SEEK_PAST_END) {
        geezer_controller_seek_past_end(c); /* Now the intent is B's, so advance to C. */
        g_assert_cmpuint(geezer_controller_current_index(c), ==, 2);
    }
    g_assert_cmpuint(f.errors, ==, 0);
    fixture_clear(&f);
}

static void test_seek_error_before_queued_eos(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    fixture_audio_duration(&f, 2);
    gapless_queue_paused(&f, 2);
    GeezerController *c = f.controller;
    GeezerPlayer *player = geezer_controller_player(c);
    guint held = gate_add(&f, "media"); /* Force ordinary EOS rather than native handoff. */
    geezer_controller_play(c);
    WAIT_UNTIL(gate_entered(&f, held));
    GeezerListeningSnapshot sample;
    geezer_player_listening_snapshot(player, &sample);
    g_assert_cmpint(geezer_player_get_state(player), ==, GEEZER_PLAYER_PLAYING);
    /* Queue the nonterminal error on this first load, but hold delivery until
     * the engine has stopped naturally. The error must not consume EOS. */
    geezer_player_test_notify(player, sample.generation, "error", "This stream cannot seek to that position.", 0);
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while (geezer_player_get_state(player) != GEEZER_PLAYER_STOPPED && g_get_monotonic_time() < deadline)
        g_usleep(5 * G_TIME_SPAN_MILLISECOND);
    geezer_player_listening_snapshot(player, &sample);
    g_assert_true(sample.completed);
    WAIT_UNTIL(f.errors && (!geezer_controller_active(c) || geezer_controller_current_index(c) == 1));
    g_assert_cmpuint(geezer_controller_current_index(c), ==, 1);
    gate_release(&f, held);
    WAIT_UNTIL(!geezer_controller_loading(c));
    g_assert_cmpint(geezer_player_get_state(player), ==, GEEZER_PLAYER_PLAYING);
    g_assert_cmpuint(f.errors, ==, 1);
    fixture_clear(&f);
}

static void test_gapless_history_opt_in(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    fixture_audio_duration(&f, 2);
    GeezerController *c = f.controller;
    geezer_controller_set_send_listening_history(c, FALSE);
    gapless_queue_paused(&f, 3);
    await_undelivered_handoff(c);
    geezer_controller_set_send_listening_history(c, TRUE);
    geezer_player_sync_transition(geezer_controller_player(c));
    g_assert_cmpuint(geezer_controller_current_index(c), ==, 1);
    WAIT_UNTIL(listened_us(&f) >= G_TIME_SPAN_SECOND && !geezer_controller_listening_pending(c));
    g_assert_cmpuint(listen_count(&f, FALSE), ==, 0);

    /* Only C may generate a start and a duration report. */
    WAIT_UNTIL(geezer_controller_current_index(c) == 2 && listened_us(&f) >= G_TIME_SPAN_SECOND);
    geezer_controller_stop(c);
    WAIT_UNTIL(!geezer_controller_listening_pending(c));
    g_assert_cmpuint(listen_count(&f, FALSE), ==, 1);
    g_assert_cmpuint(listen_count(&f, TRUE), ==, 1);
    g_assert_cmpuint(f.errors, ==, 0);
    fixture_clear(&f);
}

static void test_gapless_pending_transition_removal(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    fixture_audio_duration(&fixture, 2);
    gapless_queue_paused(&fixture, 3);
    GeezerController *controller = fixture.controller;
    GPtrArray *queue = geezer_controller_queue(controller);
    guint64 b = ((GeezerQueueItem *)g_ptr_array_index(queue, 1))->serial;
    guint64 c = ((GeezerQueueItem *)g_ptr_array_index(queue, 2))->serial;
    /* Removal must reconcile B's promotion and select C, not keep A playing. */
    await_undelivered_handoff(controller);
    geezer_controller_remove_serial(controller, b);
    ready(&fixture, GEEZER_PLAYER_PLAYING);
    g_assert_cmpuint(queue->len, ==, 2);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, c);
    g_assert_cmpuint(geezer_controller_current_index(controller), ==, 1);
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void test_gapless_preparation_account_cancellation(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    gapless_queue_paused(&fixture, 2);
    GeezerController *controller = fixture.controller;
    guint gate = gate_add(&fixture, "media");
    geezer_controller_play(controller);
    WAIT_UNTIL(gate_entered(&fixture, gate));
    GeezerConfig empty = {0};
    geezer_config_init(&empty);
    geezer_controller_set_account(controller, &empty);
    geezer_config_clear(&empty);
    guint64 token = 1;
    geezer_controller_test_preparation(controller, &token, NULL, NULL, NULL, NULL);
    g_assert_cmpuint(token, ==, 0);
    assert_read_counts(controller, GEEZER_TEST_READ_PLAYBACK, 1, 0);
    gate_release(&fixture, gate);
    WAIT_UNTIL(read_admitted(controller, GEEZER_TEST_READ_PLAYBACK) == 0);
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 0);
    g_assert_null(geezer_controller_current(controller));
    g_assert_false(geezer_controller_active(controller));
    g_assert_cmpuint(fixture.errors, ==, 0);
    fixture_clear(&fixture);
}

static void assert_session_clock(GeezerController *c, guint count, guint cursor,
                                 gboolean resumable, gint64 position)
{
    GeezerSession *s = geezer_controller_snapshot(c);
    g_assert_nonnull(s);
    g_assert_cmpstr(s->account_id, ==, geezer_controller_account_id(c));
    g_assert_cmpuint(s->items->len, ==, count);
    g_assert_cmpuint(s->cursor, ==, cursor);
    if (cursor < count) {
        GeezerSessionItem *item = g_ptr_array_index(s->items, cursor);
        g_assert_cmpuint(item->serial, ==, geezer_controller_current(c)->serial);
    }
    g_assert_cmpint(s->resumable, ==, resumable);
    g_assert_cmpint(s->position_us, ==, position);
    geezer_session_free(s);
}

typedef struct { GeezerController *controller; GeezerSession *snapshot; } CaptureOnLoad;

static void capture_on_load(GeezerPlayer *player, CaptureOnLoad *capture)
{
    /* load_at emits changed synchronously, before its controller caller can
     * confirm that the player's clock belongs to this serial. */
    if (!capture->snapshot && geezer_player_get_state(player) == GEEZER_PLAYER_PLAYING) {
        assert_source(capture->controller, GEEZER_PLAYER_STOPPED, G_MAXUINT);
        capture->snapshot = geezer_controller_snapshot(capture->controller);
    }
}

static void test_account_startup_mismatch(void)
{
    Fixture f;
    fixture_init(&f, FALSE);
    GeezerController *c = f.controller;
    GeezerConfig config = {.active_id = "42", .arl = g_strdup(token), .quality = g_strdup("FLAC")};
    f.verified_id_override = 43;
    f.quality_options[0] = "\"web_sound_quality\":{\"lossless\":false},";
    geezer_controller_set_account(c, &config);
    geezer_config_clear(&config);
    g_assert_false(geezer_controller_can_switch(c));
    WAIT_UNTIL(!read_admitted(c, GEEZER_TEST_READ_ACCOUNT));
    g_assert_cmpuint(f.errors, ==, 1);
    g_assert_nonnull(strstr(f.last_error, "different Deezer account"));
    g_assert_false(geezer_controller_authenticated(c));
    g_assert_null(geezer_controller_account_id(c));
    g_assert_null(geezer_controller_account_name(c));
    g_assert_null(geezer_controller_account_art_uri(c));
    g_assert_cmpuint(geezer_controller_quality_limits(c), ==, 0);
    g_assert_null(geezer_controller_snapshot(c));
    g_assert_cmpuint(history_calls(&f, 0), ==, 0);
    g_assert_cmpuint(favourite_requests(&f, FALSE), ==, 0);
    g_assert_cmpstr(geezer_controller_config(c)->active_id, ==, "42");
    f.verified_id_override = 0;
    geezer_controller_authenticate(c);
    WAIT_UNTIL(geezer_controller_authenticated(c));
    g_assert_cmpstr(geezer_controller_account_id(c), ==, "42");
    g_assert_cmpuint(geezer_controller_quality_limits(c), ==, 1u << GEEZER_QUALITY_FLAC);
    fixture_clear(&f);
}

static gpointer verify_candidate(gpointer service)
{
    g_autoptr(GError) error = NULL;
    gchar *name = NULL;
    if (!geezer_service_authenticate(service, &name, &error)) g_assert_nonnull(error);
    return name;
}

static void observe_switch(GeezerController *c, guint *changes)
{
    ++*changes;
    g_assert_cmpstr(geezer_controller_account_id(c), ==, "43");
    g_assert_cmpstr(geezer_controller_config(c)->active_id, ==, "43");
    g_assert_true(geezer_controller_config(c)->disable_listening_history);
    g_assert_cmpint(geezer_controller_effective_quality(c), ==, GEEZER_QUALITY_128);
    g_assert_cmpstr(geezer_controller_path(c), ==, "/");
    g_assert_cmpuint(geezer_controller_listing(c)->length, ==, 0);
    g_assert_null(geezer_controller_playlists(c));
    g_assert_false(geezer_controller_active(c));
    g_assert_false(geezer_controller_can_undo(c));
    g_assert_false(geezer_controller_shuffle(c));
    g_assert_cmpint(geezer_controller_repeat(c), ==, GEEZER_REPEAT_NONE);
    assert_session_clock(c, 0, G_MAXUINT, FALSE, 0);
}

static void test_account_switch(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    GeezerPlayer *player = geezer_controller_player(c);
    browse(&f, "/playlists", FALSE);
    geezer_controller_set_volume(c, 0.5);
    geezer_controller_set_shuffle(c, TRUE);
    geezer_controller_set_repeat(c, GEEZER_REPEAT_ALL);
    gapless_queue_paused(&f, 2);
    guint listen = gate_add(&f, "listen-start");
    geezer_controller_play(c);
    WAIT_UNTIL(preparation_ready(c) && gate_entered(&f, listen) && listened_us(&f) >= G_USEC_PER_SEC);
    g_assert_true(geezer_controller_can_undo(c));
    guint64 revision = geezer_controller_queue_revision(c);

    /* Verification is independent of the playing account, including failure. */
    g_autoptr(GCancellable) cancel = g_cancellable_new();
    GeezerService *candidate = geezer_controller_account_service(c, other_token, cancel);
    g_assert_nonnull(candidate);
    g_assert_cmpuint(authentication_calls(&f, 1), ==, 0);
    g_mutex_lock(&f.mutex); f.auth_error = TRUE; g_mutex_unlock(&f.mutex);
    g_assert_null(g_thread_join(g_thread_new("candidate", verify_candidate, candidate)));
    geezer_service_free(candidate);
    g_assert_cmpstr(geezer_controller_account_id(c), ==, "42");
    g_assert_cmpint(geezer_player_get_state(player), ==, GEEZER_PLAYER_PLAYING);
    g_assert_cmpuint(geezer_controller_queue_revision(c), ==, revision);
    g_mutex_lock(&f.mutex);
    f.auth_error = FALSE;
    f.quality_options[1] = "\"web_sound_quality\":{\"lossless\":false},";
    f.history_total[1] = 3;
    g_mutex_unlock(&f.mutex);
    candidate = geezer_controller_account_service(c, other_token, cancel);
    g_autofree gchar *name = g_thread_join(g_thread_new("candidate", verify_candidate, candidate));
    g_assert_cmpstr(geezer_service_account_id(candidate), ==, "43");
    g_assert_cmpstr(name, ==, "Fixture Listener");
    remote_favourite(&f, 1, "/album/201", TRUE);
    guint page = gate_add(&f, "history:0"), favourites = gate_add(&f, "favourites:tracks:0");
    geezer_controller_browse(c, "/", FALSE);
    geezer_controller_refresh_favourites(c);
    WAIT_UNTIL(gate_entered(&f, page) && gate_entered(&f, favourites));
    g_assert_true(geezer_controller_can_switch(c)); /* Background reads, preparation and reports don't block. */
    GeezerSession *saved = geezer_controller_snapshot(c);
    g_assert_nonnull(saved);
    g_assert_cmpint(saved->position_us, >, 0);
    guint media = media_calls(&f), changes = 0;
    gulong handler = g_signal_connect(c, "changed", G_CALLBACK(observe_switch), &changes);
    GeezerConfig next = {.active_id = "43", .arl = g_strdup(other_token), .quality = g_strdup("FLAC"),
                         .disable_listening_history = TRUE};
    geezer_controller_activate_account(c, &next, name, geezer_service_account_art_uri(candidate),
                                       geezer_service_quality_limits(candidate));
    g_signal_handler_disconnect(c, handler);
    g_assert_cmpuint(changes, >, 0);
    geezer_config_clear(&next);
    geezer_service_free(candidate);
    g_clear_pointer(&name, g_free);
    assert_read_counts(c, GEEZER_TEST_READ_ACCOUNT, 0, 0);
    g_assert_cmpuint(f.account_changes, ==, 2);
    g_assert_cmpstr(geezer_controller_account_name(c), ==, "Fixture Listener");
    g_assert_nonnull(strstr(geezer_controller_account_art_uri(c), "/user/abcdef0123456789abcdef0123456789/"));
    g_assert_true(player == geezer_controller_player(c));
    g_assert_cmpint(geezer_player_get_state(player), ==, GEEZER_PLAYER_STOPPED);
    g_assert_cmpfloat(geezer_player_get_volume(player), ==, 0.5);
    g_assert_false(preparation_ready(c));
    g_assert_false(geezer_controller_restore_session(c, saved));
    g_assert_true(geezer_controller_browsing(c));
    g_assert_true(geezer_controller_refreshing_favourites(c));
    gate_release(&f, page);
    gate_release(&f, favourites);
    gate_release(&f, listen);
    WAIT_UNTIL(!read_admitted(c, GEEZER_TEST_READ_PAGE) && !geezer_controller_refreshing_favourites(c) &&
               !geezer_controller_listening_pending(c));
    g_assert_cmpuint(history_calls(&f, 1), ==, 1);
    g_assert_cmpuint(geezer_controller_listing(c)->length, ==, 2);
    g_assert_cmpstr(geezer_controller_listing(c)->entries[0].path, ==, "/album/1091");
    g_assert_cmpint(geezer_controller_favourite_state(c, "/album/201"), ==, GEEZER_FAVOURITE_YES);
    g_assert_cmpuint(listen_count(&f, TRUE), ==, 0);
    g_assert_cmpuint(f.listening_warnings, ==, 0);

    GeezerSession *empty = geezer_controller_snapshot(c);
    g_assert_true(geezer_controller_restore_session(c, empty));
    g_assert_cmpuint(media_calls(&f), ==, media);
    g_signal_emit_by_name(player, "error", "Late error from the previous listener");
    g_assert_cmpuint(f.errors, ==, 0);
    start_listen(&f, "/track/17");
    geezer_controller_pause(c);
    g_assert_true(geezer_controller_can_switch(c));
    assert_media_format(&f, media, "MP3_128");
    g_assert_cmpuint(listen_count(&f, FALSE), ==, 1); /* Only the start for 42. */
    GeezerConfig back = {.active_id = "42", .arl = g_strdup(token), .quality = g_strdup("MP3_320")};
    geezer_controller_activate_account(c, &back, "First", NULL, 0);
    geezer_config_clear(&back);
    g_assert_false(geezer_controller_restore_session(c, empty));
    g_assert_true(geezer_controller_restore_session(c, saved));
    WAIT_UNTIL(!read_admitted(c, GEEZER_TEST_READ_PLAYBACK) && !geezer_player_get_loading(player));
    g_assert_cmpint(geezer_controller_state(c), ==, GEEZER_PLAYER_PAUSED);
    g_assert_cmpint(geezer_player_get_state(player), ==, GEEZER_PLAYER_PAUSED);
    g_assert_false(geezer_controller_active(c));
    g_assert_false(preparation_ready(c));
    g_assert_false(geezer_controller_config(c)->disable_listening_history);
    g_assert_cmpint(geezer_controller_effective_quality(c), ==, GEEZER_QUALITY_320);
    g_assert_true(geezer_controller_shuffle(c));
    g_assert_cmpint(geezer_controller_repeat(c), ==, GEEZER_REPEAT_ALL);
    geezer_controller_activate_account(c, geezer_controller_config(c), geezer_controller_account_name(c), NULL, 0);
    assert_session_clock(c, 2, saved->cursor, TRUE, saved->position_us);
    g_assert_false(geezer_controller_restore_session(c, saved));
    g_assert_cmpuint(media_calls(&f), ==, media + 2);
    assert_media_format(&f, media + 1, "MP3_320");
    g_assert_cmpuint(listen_count(&f, FALSE), ==, 1);
    g_assert_cmpuint(listen_count(&f, TRUE), ==, 0);
    g_assert_cmpuint(f.errors, ==, 0);
    geezer_session_free(empty);
    geezer_session_free(saved);
    fixture_clear(&f);
}

static void test_account_renewal(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    gapless_queue_paused(&f, 2);
    geezer_controller_play(c);
    WAIT_UNTIL(preparation_ready(c));
    GeezerPlayer *player = geezer_controller_player(c);
    GeezerListeningSnapshot before, after;
    geezer_player_listening_snapshot(player, &before);
    guint64 revision = geezer_controller_queue_revision(c);
    guint stale = gate_add(&f, "auth:0");
    geezer_controller_authenticate(c);
    WAIT_UNTIL(gate_entered(&f, stale));
    g_assert_false(geezer_controller_can_switch(c));
    GeezerConfig renewal = {.active_id = "42", .arl = g_strnfill(64, 'a'), .quality = g_strdup("FLAC"),
                            .disable_listening_history = TRUE};
    geezer_controller_activate_account(c, &renewal, "Renewed", NULL, 1u << GEEZER_QUALITY_FLAC);
    g_assert_cmpstr(geezer_controller_config(c)->arl, ==, renewal.arl);
    geezer_config_clear(&renewal);
    gate_release(&f, stale);
    WAIT_UNTIL(!read_admitted(c, GEEZER_TEST_READ_ACCOUNT) && !geezer_controller_browsing(c) &&
               !geezer_controller_refreshing_favourites(c));
    g_assert_cmpstr(geezer_controller_account_name(c), ==, "Renewed");
    g_assert_cmpint(geezer_controller_effective_quality(c), ==, GEEZER_QUALITY_128);
    g_assert_cmpuint(f.account_changes, ==, 2);
    g_assert_true(geezer_controller_can_switch(c));
    g_assert_cmpuint(geezer_controller_queue_revision(c), ==, revision);
    g_assert_true(geezer_controller_can_undo(c));
    g_assert_true(preparation_ready(c));
    geezer_player_listening_snapshot(player, &after);
    g_assert_cmpuint(after.generation, ==, before.generation);
    g_assert_cmpint(geezer_player_get_state(player), ==, GEEZER_PLAYER_PLAYING);
    geezer_controller_activate_account(c, &(GeezerConfig){0}, NULL, NULL, 0);
    g_assert_null(geezer_controller_snapshot(c));
    g_assert_false(geezer_controller_authenticated(c));
    g_assert_null(geezer_controller_account_id(c));
    g_assert_cmpuint(geezer_controller_quality_limits(c), ==, 0);
    g_assert_false(geezer_controller_browsing(c));
    g_assert_false(geezer_controller_refreshing_favourites(c));
    g_assert_cmpuint(geezer_controller_queue(c)->len, ==, 0);
    g_assert_cmpint(geezer_player_get_state(player), ==, GEEZER_PLAYER_STOPPED);
    g_assert_cmpuint(f.errors, ==, 0);
    fixture_clear(&f);
}

static void check_seek_delivery(GeezerController *c, gint64 position, guint *count)
{
    ++*count;
    g_assert_cmpuint(*count, <=, 2);
    g_assert_cmpint(position, ==, (*count == 1 ? 1 : 3) * G_USEC_PER_SEC);
    if (*count == 1) g_assert_false(geezer_controller_can_switch(c));
    else g_assert_true(geezer_controller_can_switch(c));
}

static void test_session_delayed_seek(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    track_paused(&f);
    GeezerController *c = f.controller;
    GeezerPlayer *player = geezer_controller_player(c);
    guint delivered = 0;
    g_signal_connect(c, "seeked", G_CALLBACK(check_seek_delivery), &delivered);
    /* Let both seeks finish on the engine without dispatching either result.
     * Even a confirmed clock cannot settle the second on the first delivery. */
    for (gint i = 1; i <= 2; ++i) {
        geezer_controller_seek(c, (i == 1 ? 1 : 3) * G_USEC_PER_SEC);
        gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
        while (geezer_player_test_seek_notifications(player) < i && g_get_monotonic_time() < deadline)
            g_usleep(5 * G_TIME_SPAN_MILLISECOND);
        g_assert_cmpint(geezer_player_test_seek_notifications(player), ==, i);
        g_assert_false(geezer_controller_can_switch(c));
    }
    g_assert_cmpuint(delivered, ==, 0);
    WAIT_UNTIL(delivered == 2);
    assert_session_clock(c, 1, 0, TRUE, 3 * G_USEC_PER_SEC);
    g_assert_cmpuint(f.errors, ==, 0);
    fixture_clear(&f);
}

static void test_session_immediate_seek(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    track_paused(&f);
    /* Quit can run in the same owner-context turn as a user seek. An older
     * seek still in flight must not hide the latest accepted target. */
    geezer_controller_seek(f.controller, G_USEC_PER_SEC);
    geezer_controller_seek(f.controller, 3 * G_USEC_PER_SEC);
    g_assert_false(geezer_controller_can_switch(f.controller));
    assert_session_clock(f.controller, 1, 0, TRUE, 3 * G_USEC_PER_SEC);
    WAIT_UNTIL(geezer_controller_can_switch(f.controller));
    fixture_clear(&f);
}

static void test_session_resume_clock(void)
{
    Fixture from, to;
    fixture_init(&from, TRUE);
    track_paused(&from);
    geezer_controller_seek(from.controller, 3 * G_USEC_PER_SEC);
    WAIT_UNTIL(geezer_controller_position(from.controller) >= 3 * G_USEC_PER_SEC);
    GeezerSession *saved = geezer_controller_snapshot(from.controller);
    g_assert_nonnull(saved);
    g_assert_cmpstr(saved->account_id, ==, "42");
    GeezerSessionItem *first = g_ptr_array_index(saved->items, 0);
    g_assert_cmpstr(first->id, ==, "123456");
    g_assert_cmpint(first->duration_us, ==, 8 * G_USEC_PER_SEC);

    fixture_init(&to, TRUE);
    geezer_controller_play(to.controller); /* No occurrence: still eligible for a late restore. */
    g_assert_true(geezer_controller_restore_session(to.controller, saved));
    g_assert_false(geezer_controller_restore_session(to.controller, saved));
    geezer_controller_pause(to.controller); /* Play can arrive before the worker result. */
    g_assert_cmpint(geezer_controller_state(to.controller), ==, GEEZER_PLAYER_PAUSED);
    g_assert_cmpint(geezer_player_get_state(geezer_controller_player(to.controller)), ==, GEEZER_PLAYER_STOPPED);
    g_assert_false(geezer_controller_active(to.controller));
    g_assert_false(geezer_controller_loading(to.controller));
    assert_session_clock(to.controller, 1, 0, TRUE, saved->position_us);
    g_assert_cmpint(geezer_controller_position(to.controller), ==, saved->position_us);
    g_assert_cmpint(geezer_controller_duration(to.controller), ==, first->duration_us);
    g_assert_cmpstr(geezer_controller_current(to.controller)->track->title, ==, first->title);
    CaptureOnLoad capture = {.controller=to.controller};
    GeezerPlayer *player = geezer_controller_player(to.controller);
    g_signal_connect(player, "changed", G_CALLBACK(capture_on_load), &capture);
    geezer_controller_play(to.controller);
    WAIT_UNTIL(capture.snapshot);
    g_signal_handlers_disconnect_by_data(player, &capture);
    g_assert_true(capture.snapshot->resumable);
    g_assert_cmpint(capture.snapshot->position_us, ==, saved->position_us);
    geezer_session_free(capture.snapshot);
    geezer_session_free(saved);
    ready(&to, GEEZER_PLAYER_PLAYING);
    g_assert_cmpint(geezer_player_get_position(player), >=, 3 * G_USEC_PER_SEC);
    GeezerListeningSnapshot listen;
    geezer_player_listening_snapshot(player, &listen);
    g_assert_cmpint(listen.listened_us, <, 3 * G_USEC_PER_SEC);
    g_assert_cmpuint(listen.seeks, ==, 0);
    g_assert_cmpuint(media_calls(&to), ==, 1);
    fixture_clear(&to);
    fixture_clear(&from);
}

static void test_session_remote(void)
{
    Fixture from, other, to;
    fixture_init(&from, TRUE);
    browse(&from, "/playlist/12", FALSE);
    geezer_controller_play_listing(from.controller, 2); /* Second occurrence; provider fallback on load. */
    geezer_controller_pause(from.controller);
    ready(&from, GEEZER_PLAYER_PAUSED);
    geezer_controller_seek(from.controller, 3 * G_USEC_PER_SEC);
    WAIT_UNTIL(geezer_controller_position(from.controller) >= 3 * G_USEC_PER_SEC);
    geezer_controller_set_shuffle(from.controller, TRUE);
    geezer_controller_set_volume(from.controller, 0.25);
    geezer_controller_set_repeat(from.controller, GEEZER_REPEAT_ALL);
    GeezerSession *saved = geezer_controller_snapshot(from.controller);
    g_assert_nonnull(saved);
    g_assert_cmpstr(saved->account_id, ==, "42");
    GeezerSessionItem *selected = g_ptr_array_index(saved->items, saved->cursor);
    g_assert_cmpstr(selected->id, ==, "400001");
    g_assert_cmpstr(selected->source_path, ==, "/playlist/12");
    g_assert_cmpuint(selected->source_occurrence, ==, 1);
    g_assert_cmpuint(selected->source_position, ==, 2);

    g_assert_cmpstr(geezer_controller_current(from.controller)->track->art_uri, ==, FIXTURE_COVER_URI);
    fixture_clear(&from);

    fixture_init_account(&other, other_token, TRUE); /* Same name, different verified ID. */
    g_assert_cmpstr(geezer_controller_account_id(other.controller), ==, "43");
    g_assert_false(geezer_controller_restore_session(other.controller, saved));
    g_assert_cmpuint(geezer_controller_queue(other.controller)->len, ==, 0);
    fixture_clear(&other);
    fixture_init(&to, FALSE);
    GeezerController *c = to.controller;
    g_assert_false(geezer_controller_restore_session(c, saved));
    guint config_changes = 0;
    g_signal_connect(c, "config-changed", G_CALLBACK(count_change), &config_changes);
    geezer_controller_set_volume(c, 0.75); /* Device settings cannot invalidate an account restore. */
    geezer_controller_set_quality(c, GEEZER_QUALITY_FLAC);
    geezer_controller_authenticate(c);
    WAIT_UNTIL(geezer_controller_authenticated(c));
    guint changes = to.changes;
    g_mutex_lock(&to.mutex);
    to.quality_options[0] = "\"web_sound_quality\":{\"high\":false},";
    g_mutex_unlock(&to.mutex);
    guint gate = gate_add(&to, "media");
    g_assert_true(geezer_controller_restore_session(c, saved));
    g_assert_cmpuint(to.changes, ==, changes + 1);
    g_assert_true(geezer_controller_shuffle(c));
    g_assert_cmpuint(geezer_controller_repeat(c), ==, GEEZER_REPEAT_ALL);
    g_assert_cmpfloat(geezer_player_get_volume(geezer_controller_player(c)), ==, 0.75);
    g_assert_cmpuint(geezer_controller_current(c)->serial, ==, selected->serial);
    browse(&to, "/playlist/12", FALSE);
    WAIT_UNTIL(gate_entered(&to, gate));
    assert_source(c, GEEZER_PLAYER_PAUSED, 2); /* Speculation does not change the saved occurrence. */
    g_assert_true(geezer_controller_can_switch(c));
    g_assert_cmpint(geezer_controller_state(c), ==, GEEZER_PLAYER_PAUSED);
    g_assert_false(geezer_controller_active(c));
    for (guint i = 0; i < saved->items->len; ++i) {
        GeezerSessionItem *item = g_ptr_array_index(saved->items, i);
        GeezerQueueItem *q = queue_item(c, i);
        g_assert_cmpuint(q->serial, ==, item->serial);
        g_assert_cmpstr(q->source_track_id, ==, item->id);
        g_assert_cmpstr(q->track->id, ==, item->id);
        gboolean has_cover = !strcmp(item->id, "400001");
        g_assert_cmpstr(q->track->art_uri, ==, has_cover ? FIXTURE_COVER_URI : NULL);
        g_assert_cmpstr(item->cover_id, ==, has_cover ? FIXTURE_COVER_ID : NULL);
        g_assert_null(q->track->media_uri);
        g_assert_cmpstr(q->source_title, ==, item->source_title);
        g_assert_cmpstr(q->track->album, ==, item->album);
        g_assert_cmpstr(q->track->artist, ==, item->artist);
        g_assert_cmpstr(q->track->title, ==, item->title);
        g_assert_cmpstr(q->track->artist_path, ==, item->artist_path);
        g_assert_cmpstr(q->track->album_path, ==, item->album_path);
    }
    g_assert_cmpuint(listen_count(&to, FALSE), ==, 0);
    geezer_controller_set_shuffle(c, FALSE);
    for (guint i = 0; i < saved->items->len; ++i)
        g_assert_cmpuint(queue_item(c, i)->source_position, ==, i);
    /* A resolve authenticates its own service, but only a current JOB_AUTH
     * may publish limits to the controller or change a future request. */
    geezer_controller_play(c);
    geezer_controller_pause(c);
    WAIT_UNTIL(gate_entered(&to, gate));
    assert_source(c, GEEZER_PLAYER_STOPPED, G_MAXUINT); /* Resume bookmark is not a committed load. */
    g_assert_cmpint(geezer_controller_position(c), ==, saved->position_us);
    assert_session_clock(c, saved->items->len, saved->cursor, TRUE, saved->position_us);
    geezer_controller_set_quality(c, GEEZER_QUALITY_320); /* Does not restart the pending resolve. */
    gate_release(&to, gate);
    ready(&to, GEEZER_PLAYER_PAUSED);
    g_assert_cmpint(geezer_player_get_position(geezer_controller_player(c)), >=, 3 * G_USEC_PER_SEC);
    g_assert_cmpstr(geezer_controller_current(c)->track->id, ==, "123456");
    g_assert_cmpstr(geezer_controller_current(c)->track->media_format, ==, "FLAC");
    g_assert_cmpuint(media_calls(&to), ==, 1);
    assert_media_format(&to, 0, "FLAC");
    g_assert_cmpuint(geezer_controller_quality_limits(c), ==, 0);
    g_assert_cmpint(geezer_controller_effective_quality(c), ==, GEEZER_QUALITY_320);
    g_assert_cmpuint(config_changes, ==, 0);
    g_assert_cmpuint(to.account_changes, ==, 1); /* Only the verified profile, not preference edits. */
    geezer_session_free(saved);
    fixture_clear(&to);
}

static void test_session_gapless_capture(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    fixture_audio_duration(&fixture, 2);
    gapless_queue_paused(&fixture, 2);
    GeezerController *c = fixture.controller;
    geezer_controller_play(c);
    WAIT_UNTIL(preparation_ready(c));
    /* Do not dispatch the owner's queued transition. Snapshot must show A
     * while B is prepared and must itself reconcile B once output commits. */
    GeezerSession *s = geezer_controller_snapshot(c);
    g_assert_nonnull(s);
    g_assert_cmpuint(s->cursor, ==, 0);
    geezer_session_free(s);
    gint64 deadline = g_get_monotonic_time() + 4 * G_TIME_SPAN_SECOND;
    do {
        g_usleep(10 * G_TIME_SPAN_MILLISECOND);
        g_assert_cmpuint(geezer_controller_current_index(c), ==, 0);
        s = geezer_controller_snapshot(c);
        if (s && s->cursor == 1) break;
        geezer_session_free(s);
        s = NULL;
    } while (g_get_monotonic_time() < deadline);
    g_assert_nonnull(s);
    GeezerSessionItem *current = g_ptr_array_index(s->items, s->cursor);
    g_assert_cmpstr(current->id, ==, queue_item(c, 1)->source_track_id);
    g_assert_cmpuint(current->serial, ==, queue_item(c, 1)->serial);
    g_assert_cmpint(s->position_us, <, G_TIME_SPAN_SECOND);
    geezer_session_free(s);
    fixture_clear(&fixture);
}

static void test_session_stop_pending_play(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerSession *s = geezer_session_new();
    GeezerSessionItem *item = g_new0(GeezerSessionItem, 1);
    item->serial = 77;
    item->id = g_strdup("400001");
    g_ptr_array_add(s->items, item);
    s->cursor = 0;
    s->resumable = TRUE;
    s->position_us = 4 * G_USEC_PER_SEC;
    s->account_id = g_strdup("42");
    s->flow = TRUE;
    GeezerController *c = f.controller;
    guint gate = gate_add(&f, "media");
    g_assert_true(geezer_controller_restore_session(c, s));
    geezer_controller_play_serial(c, 77);
    WAIT_UNTIL(gate_entered(&f, gate));
    geezer_controller_stop(c);
    gate_release(&f, gate);
    WAIT_UNTIL(!read_admitted(c, GEEZER_TEST_READ_PLAYBACK));
    GeezerSession *again = geezer_controller_snapshot(c);
    g_assert_nonnull(again);
    g_assert_true(again->flow);
    g_assert_false(again->resumable);
    g_assert_cmpint(geezer_controller_state(c), ==, GEEZER_PLAYER_STOPPED);
    g_assert_cmpint(again->position_us, ==, 0);
    geezer_controller_play(c);
    geezer_controller_pause(c);
    ready(&f, GEEZER_PLAYER_PAUSED);
    g_assert_cmpint(geezer_controller_position(c), <, G_USEC_PER_SEC);
    geezer_session_free(again);
    geezer_session_free(s);
    fixture_clear(&f);
}

static void test_session_cursor_and_binding(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerController *c = fixture.controller;
    GeezerSession *saved = geezer_session_new();
    GeezerSessionItem *first = g_new0(GeezerSessionItem, 1);
    first->serial = 99;
    first->id = g_strdup("17");
    g_ptr_array_add(saved->items, first);
    GeezerSessionItem *second = g_new0(GeezerSessionItem, 1);
    second->serial = 100;
    second->id = g_strdup("23");
    g_ptr_array_add(saved->items, second);
    /* Nonempty queues need a verified owner, even when there is no cursor. */
    g_assert_false(geezer_controller_restore_session(c, saved));
    g_assert_cmpuint(geezer_controller_queue(c)->len, ==, 0);
    saved->account_id = g_strdup("42");
    g_clear_pointer(&second->id, g_free);
    g_assert_false(geezer_controller_restore_session(c, saved));
    g_assert_cmpuint(geezer_controller_queue(c)->len, ==, 0);
    second->id = g_strdup("23");
    g_assert_true(geezer_controller_restore_session(c, saved));
    g_assert_null(geezer_controller_current(c));
    GeezerSession *again = geezer_controller_snapshot(c);
    g_assert_nonnull(again);
    g_assert_cmpuint(again->cursor, ==, G_MAXUINT);
    g_assert_cmpint(again->position_us, ==, 0);
    g_assert_cmpuint(again->items->len, ==, 2);
    geezer_session_free(again);
    geezer_session_free(saved);
    fixture_clear(&fixture);
}

static void test_session_late_restore(void)
{
    Fixture fixture;
    fixture_init(&fixture, TRUE);
    GeezerSession *empty = geezer_session_new();
    GeezerController *c = fixture.controller;
    g_assert_false(geezer_controller_restore_session(c, empty));
    empty->account_id = g_strdup("0042");
    g_assert_false(geezer_controller_restore_session(c, empty));
    g_free(empty->account_id);
    empty->account_id = g_strdup("42");
    guint gate = gate_add(&fixture, "playlist:12");
    const gchar *paths[] = {"/playlist/12"};
    g_assert_true(geezer_controller_queue_paths(c, paths, 1, GEEZER_QUEUE_NEXT));
    WAIT_UNTIL(gate_entered(&fixture, gate));
    g_assert_false(geezer_controller_restore_session(c, empty));
    assert_session_clock(c, 0, G_MAXUINT, FALSE, 0); /* Accepted job, no committed rows yet. */
    geezer_controller_stop(c);
    gate_release(&fixture, gate);
    WAIT_UNTIL(!read_admitted(c, GEEZER_TEST_READ_COLLECTION));
    g_assert_false(geezer_controller_restore_session(c, empty)); /* Still empty, but no longer pristine. */
    assert_session_clock(c, 0, G_MAXUINT, FALSE, 0); /* Empty still belongs to this listener. */
    g_assert_false(geezer_controller_has_session(c)); /* Don't replace an existing bookmark. */
    geezer_session_free(empty);
    fixture_clear(&fixture);
}

static void test_session_pending_edits(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    track_paused(&f);
    geezer_controller_seek(c, 3 * G_USEC_PER_SEC);
    WAIT_UNTIL(geezer_controller_position(c) >= 3 * G_USEC_PER_SEC);
    gint64 position = geezer_controller_position(c);
    guint append = gate_add(&f, "playlist:12");
    const gchar *paths[] = {"/playlist/12"};
    g_assert_true(geezer_controller_queue_paths(c, paths, 1, GEEZER_QUEUE_APPEND));
    WAIT_UNTIL(gate_entered(&f, append));
    g_assert_false(geezer_controller_can_switch(c));
    assert_session_clock(c, 1, 0, TRUE, position); /* Do not lose the current clock on append. */
    guint replace = gate_add(&f, "playlist:13");
    geezer_controller_play_path(c, "/playlist/13", FALSE);
    WAIT_UNTIL(gate_entered(&f, replace));
    g_assert_false(geezer_controller_can_switch(c));
    /* The pending replacement has not earned the right to stop the old media. */
    assert_session_clock(c, 1, 0, TRUE, position);
    guint resolve = gate_add(&f, "media");
    gate_release(&f, append);
    gate_release(&f, replace);
    WAIT_UNTIL(gate_entered(&f, resolve));
    g_assert_false(geezer_controller_can_switch(c));
    assert_session_clock(c, 125, 0, TRUE, 0);
    fixture_clear(&f);
}

static void assert_unsupported_opens(Fixture *f)
{
    const gchar *inputs[] = {NULL, "", "music.wav", "/tmp/fixture.wav", "file:///track/17",
        "https://example.invalid/track/17", "https://www.deezer.com.example.invalid/track/17",
        "https://www.deezer.com/en/track/title", "/album/0", "/track/17.wav", "/playlist/12/track/17",
        "https://www.deezer.com/artist/77", "/artist/77"};
    guint requests = f->requests, errors = f->errors;
    for (guint i = 0; i < G_N_ELEMENTS(inputs); ++i) {
        g_assert_false(geezer_controller_open_uri(f->controller, inputs[i]));
        g_assert_cmpuint(f->errors, ==, errors + i + 1);
        g_assert_nonnull(strstr(f->last_error, "Deezer"));
    }
    assert_read_counts(f->controller, GEEZER_TEST_READ_COLLECTION, 0, 0);
    assert_read_counts(f->controller, GEEZER_TEST_READ_PLAYBACK, 0, 0);
    g_assert_cmpuint(f->requests, ==, requests);
}

static void test_open_rejection(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    assert_unsupported_opens(&f);
    assert_session_clock(c, 0, G_MAXUINT, FALSE, 0);
    GeezerSession *saved = geezer_session_new();
    saved->account_id = g_strdup("42");
    saved->cursor = 0;
    GeezerSessionItem *item = g_new0(GeezerSessionItem, 1);
    item->id = g_strdup("123456");
    item->serial = 42;
    g_ptr_array_add(saved->items, item);
    g_assert_true(geezer_controller_restore_session(c, saved));
    geezer_session_free(saved);

    f.errors = 0;
    geezer_controller_set_send_listening_history(c, FALSE);
    geezer_controller_play(c);
    ready(&f, GEEZER_PLAYER_PLAYING);
    guint64 revision = geezer_controller_queue_revision(c);
    assert_unsupported_opens(&f);
    g_assert_cmpuint(geezer_controller_queue(c)->len, ==, 1);
    g_assert_cmpuint(geezer_controller_current(c)->serial, ==, 42);
    g_assert_cmpuint(geezer_controller_queue_revision(c), ==, revision);
    g_assert_cmpint(geezer_player_get_state(geezer_controller_player(c)), ==, GEEZER_PLAYER_PLAYING);
    fixture_clear(&f);
}

static void test_session_modes(gconstpointer data)
{
    gboolean reset = GPOINTER_TO_INT(data);
    Fixture f;
    fixture_init(&f, reset);
    GeezerController *c = f.controller;
    guint gate = 0;
    if (!reset) {
        gate = gate_add(&f, "auth:0");
        geezer_controller_authenticate(c);
        WAIT_UNTIL(gate_entered(&f, gate));
    }
    geezer_controller_set_shuffle(c, TRUE);
    geezer_controller_set_repeat(c, GEEZER_REPEAT_TRACK);
    if (reset) {
        geezer_controller_set_shuffle(c, FALSE);
        geezer_controller_set_repeat(c, GEEZER_REPEAT_NONE);
    } else {
        gate_release(&f, gate);
        WAIT_UNTIL(geezer_controller_authenticated(c));
    }
    g_assert_false(geezer_controller_has_session(c)); /* The queue is still unknown. */
    GeezerSession *saved = geezer_session_new();
    saved->account_id = g_strdup("42");
    saved->shuffle = reset;
    saved->repeat = GEEZER_REPEAT_ALL;
    saved->cursor = 1;
    saved->resumable = TRUE;
    saved->position_us = 3250000;
    const guint64 serials[] = {9, 3, 8, 5};
    for (guint i = 0; i < G_N_ELEMENTS(serials); ++i) {
        GeezerSessionItem *item = g_new0(GeezerSessionItem, 1);
        item->serial = serials[i];
        item->id = g_strdup("17");
        item->duration_us = 8 * G_USEC_PER_SEC;
        g_ptr_array_add(saved->items, item);
    }
    g_assert_true(geezer_controller_restore_session(c, saved));
    g_assert_true(geezer_controller_has_session(c));
    g_assert_cmpint(geezer_controller_state(c), ==, GEEZER_PLAYER_PAUSED);
    g_assert_cmpint(geezer_controller_shuffle(c), ==, !reset);
    g_assert_cmpint(geezer_controller_repeat(c), ==, reset ? GEEZER_REPEAT_NONE : GEEZER_REPEAT_TRACK);
    assert_session_clock(c, 4, 1, TRUE, saved->position_us);
    g_assert_cmpuint(queue_item(c, 0)->serial, ==, 9);
    g_assert_cmpuint(geezer_controller_current(c)->serial, ==, 3);
    if (!reset) geezer_controller_set_shuffle(c, FALSE);
    g_assert_cmpuint(queue_item(c, 2)->serial, ==, 5);
    g_assert_cmpuint(queue_item(c, 3)->serial, ==, 8);
    geezer_session_free(saved);
    fixture_clear(&f);
}

static void test_session_open_during_auth(void)
{
    Fixture f;
    fixture_init(&f, FALSE);
    GeezerController *c = f.controller;
    guint gate = gate_add(&f, "auth:0");
    geezer_controller_authenticate(c);
    WAIT_UNTIL(gate_entered(&f, gate));
    g_assert_true(geezer_controller_open_uri(c, "https://www.deezer.com/track/123456"));
    g_assert_cmpuint(f.errors, ==, 1);
    g_assert_nonnull(strstr(f.last_error, "Connecting"));
    gate_release(&f, gate);
    WAIT_UNTIL(geezer_controller_authenticated(c));
    GeezerSession *saved = geezer_session_new();
    saved->account_id = g_strdup("42");
    g_assert_false(geezer_controller_restore_session(c, saved));
    assert_session_clock(c, 0, G_MAXUINT, FALSE, 0);
    geezer_session_free(saved);
    fixture_clear(&f);
}

static void test_session_empty_save(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    geezer_controller_play(c);
    assert_session_clock(c, 0, G_MAXUINT, FALSE, 0);
    g_assert_false(geezer_controller_open_uri(c, "https://example.invalid/not-a-local-file"));
    g_assert_cmpuint(f.errors, ==, 1);
    assert_session_clock(c, 0, G_MAXUINT, FALSE, 0);

    f.errors = 0;
    track_paused(&f);
    geezer_controller_remove_serial(c, geezer_controller_current(c)->serial);
    assert_session_clock(c, 0, G_MAXUINT, FALSE, 0); /* Deliberately removed the last item. */
    g_assert_true(geezer_controller_has_session(c));
    fixture_clear(&f);
}

static void test_session_text_limits(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    GeezerSession *input = geezer_session_new();
    input->account_id = g_strdup("42");
    input->cursor = 0;
    g_autofree gchar *caption = g_strnfill(GEEZER_SESSION_MAX_TEXT, 'x');
    for (guint i = 0; i < GEEZER_SESSION_MAX_BYTES / GEEZER_SESSION_MAX_TEXT; ++i) {
        GeezerSessionItem *item = g_new0(GeezerSessionItem, 1);
        item->serial = i + 1;
        item->id = g_strdup("17");
        item->source_title = i ? g_strdup(caption) : g_strconcat(caption, "x", NULL);
        g_ptr_array_add(input->items, item);
    }
    g_assert_true(geezer_controller_restore_session(c, input));
    geezer_session_free(input);
    /* Ref-counted queue captions fit; independently owned copies do not. */
    g_assert_null(geezer_controller_snapshot(c));
    geezer_controller_clear_upcoming(c);
    GeezerSession *s = geezer_controller_snapshot(c);
    g_assert_nonnull(s);
    g_assert_cmpuint(s->items->len, ==, 1);
    GeezerSessionItem *first = g_ptr_array_index(s->items, 0);
    g_assert_cmpuint(first->serial, ==, 1);
    g_assert_null(first->source_title); /* Omit the oversized field, not the occurrence. */
    geezer_session_free(s);
    fixture_clear(&f);
}

static void test_session_profile_retry(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    queue_path(&f, "/playlist/12", GEEZER_QUEUE_NEXT);
    g_mutex_lock(&f.mutex); f.auth_error = TRUE; g_mutex_unlock(&f.mutex);
    geezer_controller_authenticate(c);
    WAIT_UNTIL(f.errors == 1);
    g_assert_false(geezer_controller_authenticated(c));
    GeezerSession *saved = geezer_controller_snapshot(c);
    g_assert_nonnull(saved);
    g_assert_cmpstr(saved->account_id, ==, "42"); /* Verified when collected. */
    geezer_session_free(saved);
    g_mutex_lock(&f.mutex);
    f.auth_error = FALSE;
    f.verified_id_override = 43;
    g_mutex_unlock(&f.mutex);
    geezer_controller_play(c);
    WAIT_UNTIL(f.errors == 2);
    g_assert_nonnull(strstr(f.last_error, "different Deezer account"));
    g_assert_cmpint(g_atomic_int_get(&f.track_reads), ==, 0);
    g_assert_cmpuint(media_calls(&f), ==, 0);
    g_mutex_lock(&f.mutex); f.verified_id_override = 0; g_mutex_unlock(&f.mutex);
    f.errors = 0;
    /* A transient profile failure does not disable the resolver's own auth. */
    geezer_controller_play(c);
    geezer_controller_pause(c);
    ready(&f, GEEZER_PLAYER_PAUSED);
    g_assert_false(geezer_controller_authenticated(c));
    fixture_clear(&f);
}

static GeezerSession *resume_fixture(void)
{
    GeezerSession *saved = geezer_session_new();
    saved->account_id = g_strdup("42");
    GeezerSessionItem *item = g_new0(GeezerSessionItem, 1);
    item->id = g_strdup("400001");
    item->serial = 1;
    g_ptr_array_add(saved->items, item);
    saved->cursor = 0;
    saved->resumable = TRUE;
    saved->position_us = G_TIME_SPAN_SECOND;
    return saved;
}

static void test_session_preload(gconstpointer data)
{
    gboolean expire = GPOINTER_TO_INT(data);
    Fixture f;
    fixture_init(&f, TRUE);
    fixture_audio_duration(&f, 32);
    GeezerController *c = f.controller;
    GeezerPlayer *player = geezer_controller_player(c);
    GeezerSession *saved = resume_fixture();
    saved->position_us = 23 * G_TIME_SPAN_SECOND;
    g_assert_true(geezer_controller_restore_session(c, saved));
    WAIT_UNTIL(geezer_player_get_state(player) == GEEZER_PLAYER_PAUSED && !geezer_player_get_loading(player));
    g_assert_cmpint(geezer_player_get_position(player), ==, saved->position_us);
    g_assert_cmpuint(audio_requests(&f), >=, 2);
    g_assert_false(geezer_controller_active(c));
    g_assert_false(geezer_controller_can_seek(c));
    g_assert_true(geezer_controller_can_switch(c));
    g_assert_cmpint(listened_us(&f), ==, 0);
    g_assert_cmpuint(listen_count(&f, FALSE), ==, 0);
    g_assert_cmpuint(geezer_controller_listening_pending(c), ==, 0);
    g_assert_cmpstr(geezer_controller_current(c)->track->id, ==, "400001");
    g_assert_cmpuint(media_calls(&f), ==, 1);
    queue_path(&f, "/track/400002", GEEZER_QUEUE_APPEND);
    guint64 removed = queue_item(c, 1)->serial;
    geezer_controller_remove_serial(c, removed);
    g_assert_true(geezer_controller_can_undo(c));
    if (expire) {
        geezer_controller_test_expire_preload(c);
        WAIT_UNTIL(geezer_player_get_state(player) == GEEZER_PLAYER_STOPPED);
        g_assert_cmpint(geezer_controller_state(c), ==, GEEZER_PLAYER_PAUSED);
        g_assert_cmpuint(f.errors, ==, 0);
    }
    geezer_controller_seek(c, 0); /* No clock edits until an explicit Play. */
    assert_session_clock(c, 1, 0, TRUE, saved->position_us);
    g_assert_true(geezer_controller_can_undo(c));
    geezer_controller_play_serial(c, 1);
    ready(&f, GEEZER_PLAYER_PLAYING);
    WAIT_UNTIL(listen_count(&f, FALSE) == 1);
    g_assert_true(geezer_controller_can_seek(c));
    g_assert_cmpuint(media_calls(&f), ==, expire ? 2 : 1);
    g_assert_cmpstr(geezer_controller_current(c)->track->id, ==, "123456");
    g_assert_cmpint(geezer_controller_position(c), >=, saved->position_us);
    g_assert_true(geezer_controller_can_undo(c));
    geezer_controller_pause(c);
    geezer_controller_undo(c);
    g_assert_cmpuint(geezer_controller_current(c)->serial, ==, 1);
    g_assert_cmpuint(queue_item(c, 1)->serial, ==, removed);
    g_assert_false(geezer_controller_can_undo(c));
    geezer_session_free(saved);
    fixture_clear(&f);
}

static void count_player_error(GeezerPlayer *player G_GNUC_UNUSED, const gchar *message G_GNUC_UNUSED, guint *errors)
{
    ++*errors;
}

static void test_session_preload_bad_audio(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    GeezerPlayer *player = geezer_controller_player(c);
    GeezerSession *saved = resume_fixture();
    guint engine_errors = 0;
    g_signal_connect(player, "error", G_CALLBACK(count_player_error), &engine_errors);
    /* The first connection serves an undecodable body. Keep it alive while
     * the retry's independent connection uses the normal fixture. */
    guint8 *valid = f.audio_data;
    g_autofree guint8 *invalid = g_malloc0(f.audio_length);
    audio_encrypt(invalid, f.audio_length);
    f.audio_data = invalid;
    g_assert_true(geezer_controller_restore_session(c, saved));
    WAIT_UNTIL(engine_errors == 1);
    g_assert_cmpuint(f.errors, ==, 0);
    g_assert_cmpint(geezer_controller_state(c), ==, GEEZER_PLAYER_PAUSED);
    g_assert_false(geezer_controller_active(c));
    assert_session_clock(c, 1, 0, TRUE, saved->position_us);
    f.audio_data = valid;
    geezer_controller_play(c);
    ready(&f, GEEZER_PLAYER_PLAYING);
    g_assert_cmpuint(media_calls(&f), ==, 2);
    g_assert_cmpint(geezer_controller_position(c), >=, saved->position_us);
    geezer_session_free(saved);
    fixture_clear(&f);
}

static void test_session_preload_switch(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    GeezerSession *saved = resume_fixture();
    guint gate = gate_add(&f, "media");
    g_assert_true(geezer_controller_restore_session(c, saved));
    WAIT_UNTIL(gate_entered(&f, gate));
    g_assert_true(geezer_controller_can_switch(c));
    GeezerConfig next = {.active_id = "43", .arl = g_strdup(other_token), .quality = g_strdup("MP3_128")};
    geezer_controller_activate_account(c, &next, "Second", NULL, 0);
    geezer_config_clear(&next);
    gate_release(&f, gate);
    WAIT_UNTIL(!read_admitted(c, GEEZER_TEST_READ_PLAYBACK));
    g_assert_cmpstr(geezer_controller_account_id(c), ==, "43");
    g_assert_null(geezer_controller_current(c));
    g_assert_cmpint(geezer_player_get_state(geezer_controller_player(c)), ==, GEEZER_PLAYER_STOPPED);
    g_assert_cmpuint(audio_requests(&f), ==, 0);
    g_assert_cmpuint(listen_count(&f, FALSE), ==, 0);
    g_assert_cmpuint(f.errors, ==, 0);
    geezer_session_free(saved);
    fixture_clear(&f);
}

static void test_session_failed_resume(void)
{
    Fixture f;
    fixture_init(&f, TRUE);
    GeezerController *c = f.controller;
    GeezerSession *saved = resume_fixture();
    g_mutex_lock(&f.mutex); f.media_error = TRUE; g_mutex_unlock(&f.mutex);
    g_assert_true(geezer_controller_restore_session(c, saved));
    WAIT_UNTIL(!read_admitted(c, GEEZER_TEST_READ_PLAYBACK));
    g_assert_cmpuint(media_calls(&f), ==, 1);
    g_assert_cmpuint(f.errors, ==, 0);
    assert_session_clock(c, 1, 0, TRUE, saved->position_us);
    geezer_controller_toggle(c);
    WAIT_UNTIL(f.errors == 1);
    g_assert_false(geezer_controller_active(c));
    g_assert_cmpint(geezer_controller_state(c), ==, GEEZER_PLAYER_PAUSED);
    assert_session_clock(c, 1, 0, TRUE, saved->position_us);
    g_mutex_lock(&f.mutex); f.media_error = FALSE; g_mutex_unlock(&f.mutex);
    f.errors = 0;
    geezer_controller_play(c);
    geezer_controller_pause(c);
    ready(&f, GEEZER_PLAYER_PAUSED);
    g_assert_cmpint(geezer_player_get_position(geezer_controller_player(c)), >=, saved->position_us);
    geezer_session_free(saved);
    fixture_clear(&f);
}

static void test_session_invalidation(void)
{
    GeezerSession *saved = geezer_session_new();
    saved->account_id = g_strdup("42");
    for (guint i = 0; i < 3; ++i) {
        GeezerSessionItem *item = g_new0(GeezerSessionItem, 1);
        item->serial = i + 10;
        item->id = g_strdup("17");
        item->duration_us = 8 * G_USEC_PER_SEC;
        g_ptr_array_add(saved->items, item);
    }
    saved->cursor = 1;
    saved->resumable = TRUE;
    saved->position_us = 3 * G_USEC_PER_SEC;
    for (guint i = 0; i < 4; ++i) {
        Fixture fixture;
        fixture_init(&fixture, TRUE);
        GeezerController *c = fixture.controller;
        g_assert_true(geezer_controller_restore_session(c, saved));
        if (i == 0) geezer_controller_stop(c);
        else if (i == 1) {
            geezer_controller_remove_serial(c, 10);
            g_assert_true(geezer_controller_can_undo(c));
            geezer_controller_next(c); /* Same ID, different occurrence. */
            geezer_controller_previous(c);
            g_assert_cmpuint(geezer_controller_current(c)->serial, ==, 11);
            g_assert_false(geezer_controller_can_undo(c));
        }
        else if (i == 2) geezer_controller_remove_serial(c, 11);
        else { /* Changing the row number alone must not discard the offset. */
            geezer_controller_remove_serial(c, 10);
            g_assert_cmpuint(geezer_controller_current_index(c), ==, 0);
            g_assert_cmpuint(geezer_controller_current(c)->serial, ==, 11);
        }
        GeezerSession *again = geezer_controller_snapshot(c);
        g_assert_nonnull(again);
        g_assert_cmpint(again->resumable, ==, i != 0);
        g_assert_cmpint(again->position_us, ==, i == 3 ? saved->position_us : 0);
        Fixture reopened;
        fixture_init(&reopened, TRUE);
        g_assert_true(geezer_controller_restore_session(reopened.controller, again));
        g_assert_cmpint(geezer_controller_state(reopened.controller), ==,
                        i ? GEEZER_PLAYER_PAUSED : GEEZER_PLAYER_STOPPED);
        g_assert_false(geezer_controller_active(reopened.controller));
        fixture_clear(&reopened);
        g_assert_cmpuint(fixture.errors, ==, 0);
        geezer_session_free(again);
        fixture_clear(&fixture);
    }
    geezer_session_free(saved);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_setenv("GIO_USE_NETWORK_MONITOR", "base", TRUE); /* Fixtures never use the host's metering policy. */
    g_assert_cmpint(curl_global_init(CURL_GLOBAL_DEFAULT), ==, 0);
    g_test_add_func("/controller/open-rejection", test_open_rejection);
    g_test_add_func("/controller/single-track-boundaries", test_single_track_boundaries);
    g_test_add_data_func("/controller/single-track/queue", NULL, test_single_track_substitution);
    g_test_add_data_func("/controller/single-track/open", GINT_TO_POINTER(TRUE), test_single_track_substitution);
    g_test_add_func("/controller/single-track/preparation", test_single_track_preparation);
    g_test_add_func("/controller/continuation/refill-no-history", test_continuation_refill);
    g_test_add_func("/controller/continuation/off-by-default", test_continuation_default);
    g_test_add_data_func("/controller/continuation/mixed-heard-seed", NULL, test_continuation_mixed);
    g_test_add_data_func("/controller/continuation/mixed-tie", GINT_TO_POINTER(TRUE), test_continuation_mixed);
    g_test_add_func("/controller/continuation/album-seed", test_continuation_album_seed);
    g_test_add_data_func("/controller/continuation/repeat-track", GINT_TO_POINTER(GEEZER_REPEAT_TRACK), test_continuation_repeat);
    g_test_add_data_func("/controller/continuation/repeat-all", GINT_TO_POINTER(GEEZER_REPEAT_ALL), test_continuation_repeat);
    g_test_add_data_func("/controller/continuation/flow", "/flow", test_continuation_flow);
    g_test_add_data_func("/controller/flow/genre-eos", "/flow/genre_12", test_continuation_flow);
    g_test_add_func("/controller/home-mix", test_home_mix);
    g_test_add_func("/controller/track-mix/replace", test_track_mix_replace);
    g_test_add_data_func("/controller/track-mix/deferred-eos", NULL, test_track_mix_eos_failure);
    g_test_add_data_func("/controller/track-mix/no-refill-retry", GINT_TO_POINTER(TRUE), test_track_mix_eos_failure);
    g_test_add_data_func("/controller/track-mix/stop", NULL, test_track_mix_end);
    g_test_add_data_func("/controller/track-mix/continue", GINT_TO_POINTER(TRUE), test_track_mix_end);
    g_test_add_func("/controller/flow/choices", test_flow_choices);
    g_test_add_func("/controller/flow/without-choices", test_flow_without_choices);
    g_test_add_func("/controller/flow/refill", test_flow_refill);
    g_test_add_data_func("/controller/flow/retry-next", NULL, test_flow_profile_retry);
    g_test_add_data_func("/controller/flow/retry-eos", GINT_TO_POINTER(TRUE), test_flow_profile_retry);
    g_test_add_func("/controller/flow/wrong-id", test_flow_wrong_id);
    g_test_add_data_func("/controller/flow/changed-owner", GINT_TO_POINTER(FLOW_PENDING_NEXT), test_flow_changed_owner);
    g_test_add_data_func("/controller/flow/changed-during-eos", GINT_TO_POINTER(FLOW_PENDING_EOS), test_flow_changed_owner);
    g_test_add_data_func("/controller/flow/changed-during-resolve", GINT_TO_POINTER(FLOW_PENDING_RESOLVE), test_flow_changed_owner);
    g_test_add_data_func("/controller/flow/clear-refill", GINT_TO_POINTER(CLEAR_FLOW), test_clear_flow_refill);
    g_test_add_data_func("/controller/flow/clear-empty", GINT_TO_POINTER(CLEAR_FLOW_EMPTY), test_clear_flow_refill);
    g_test_add_data_func("/controller/flow/clear-denied", GINT_TO_POINTER(CLEAR_FLOW_DENIED), test_clear_flow_refill);
    g_test_add_data_func("/controller/flow/clear-explicit", GINT_TO_POINTER(CLEAR_FLOW_EXPLICIT), test_clear_flow_refill);
    g_test_add_data_func("/controller/flow/clear-next", GINT_TO_POINTER(CLEAR_FLOW_NEXT), test_clear_flow_refill);
    g_test_add_data_func("/controller/continuation/stop", GINT_TO_POINTER(CONT_STOP), test_continuation_delayed);
    g_test_add_data_func("/controller/continuation/clear-upcoming", GINT_TO_POINTER(CONT_CLEAR), test_continuation_delayed);
    g_test_add_data_func("/controller/continuation/disable", GINT_TO_POINTER(CONT_DISABLE), test_continuation_delayed);
    g_test_add_data_func("/controller/continuation/account-reset", GINT_TO_POINTER(CONT_ACCOUNT), test_continuation_delayed);
    g_test_add_data_func("/controller/continuation/explicit-append", GINT_TO_POINTER(CONT_APPEND), test_continuation_delayed);
    g_test_add_data_func("/controller/continuation/all-denied", GINT_TO_POINTER(CONT_DENIED), test_continuation_delayed);
    g_test_add_data_func("/controller/continuation/empty-radio", GINT_TO_POINTER(CONT_EMPTY), test_continuation_delayed);
    g_test_add_data_func("/controller/continuation/request-failure", GINT_TO_POINTER(CONT_FAILURE), test_continuation_delayed);
    g_test_add_data_func("/controller/continuation/stale-request-failure", GINT_TO_POINTER(CONT_STALE_FAILURE), test_continuation_delayed);
    g_test_add_func("/controller/continuation/restored", test_continuation_restore);
    g_test_add_func("/controller/continuation/committed-tail-append", test_continuation_committed_tail_append);
    g_test_add_func("/controller/continuation/clear-before-eos", test_continuation_clear_before_eos);
    g_test_add_func("/controller/availability/context", test_availability_context);
    g_test_add_func("/controller/availability/direct-album-eos", test_availability_direct_album_eos);
    g_test_add_func("/controller/availability/batch", test_availability_batch);
    g_test_add_func("/controller/availability/rejected-play", test_availability_rejected_play);
    g_test_add_data_func("/controller/replacement/flow-handoff", GINT_TO_POINTER(FLOW_HANDOFF), test_flow_handoff);
    g_test_add_data_func("/controller/replacement/flow-next", GINT_TO_POINTER(FLOW_NEXT), test_flow_handoff);
    g_test_add_data_func("/controller/replacement/flow-previous-paused", GINT_TO_POINTER(FLOW_PREVIOUS_PAUSED), test_flow_handoff);
    g_test_add_data_func("/controller/replacement/flow-denied", GINT_TO_POINTER(FLOW_DENIED), test_flow_handoff);
    g_test_add_data_func("/controller/replacement/resume-serial", NULL, test_replacement_resume_current);
    g_test_add_data_func("/controller/replacement/resume-listing", GINT_TO_POINTER(TRUE), test_replacement_resume_current);
    g_test_add_func("/controller/account/startup-mismatch", test_account_startup_mismatch);
    g_test_add_data_func("/controller/identity/favourite-write", GINT_TO_POINTER(TRUE), test_favourite_listener_mismatch);
    g_test_add_data_func("/controller/identity/favourite-snapshot", NULL, test_favourite_listener_mismatch);
    g_test_add_func("/controller/identity/loved", test_loved_listener_mismatch);
    g_test_add_data_func("/controller/identity/resolve", NULL, test_media_listener_mismatch);
    g_test_add_data_func("/controller/identity/prepare", GINT_TO_POINTER(TRUE), test_media_listener_mismatch);
    g_test_add_func("/controller/account/switch", test_account_switch);
    g_test_add_func("/controller/account/renewal", test_account_renewal);
    g_test_add_func("/controller/session/resume-clock", test_session_resume_clock);
    g_test_add_func("/controller/session/remote", test_session_remote);
    g_test_add_func("/controller/session/late-restore", test_session_late_restore);
    g_test_add_func("/controller/session/gapless-capture", test_session_gapless_capture);
    g_test_add_func("/controller/session/cursor-and-binding", test_session_cursor_and_binding);
    g_test_add_func("/controller/session/stop-pending-play", test_session_stop_pending_play);
    g_test_add_func("/controller/session/invalidation", test_session_invalidation);
    g_test_add_func("/controller/session/pending-edits", test_session_pending_edits);
    g_test_add_data_func("/controller/session/modes-during-auth", NULL, test_session_modes);
    g_test_add_data_func("/controller/session/modes-before-restore", GINT_TO_POINTER(TRUE), test_session_modes);
    g_test_add_func("/controller/session/open-during-auth", test_session_open_during_auth);
    g_test_add_func("/controller/session/empty-save", test_session_empty_save);
    g_test_add_func("/controller/session/text-limits", test_session_text_limits);
    g_test_add_func("/controller/session/failed-resume", test_session_failed_resume);
    g_test_add_data_func("/controller/session/preload", NULL, test_session_preload);
    g_test_add_data_func("/controller/session/preload-expiry", GINT_TO_POINTER(TRUE), test_session_preload);
    g_test_add_func("/controller/session/preload-switch", test_session_preload_switch);
    g_test_add_func("/controller/session/preload-bad-audio", test_session_preload_bad_audio);
    g_test_add_func("/controller/session/profile-retry", test_session_profile_retry);
    g_test_add_func("/controller/session/immediate-seek", test_session_immediate_seek);
    g_test_add_func("/controller/session/delayed-seek", test_session_delayed_seek);
    g_test_add_data_func("/controller/normalise/single-to-album", NULL, test_normalise_source);
    g_test_add_data_func("/controller/normalise/album-to-single", GINT_TO_POINTER(TRUE), test_normalise_source);
    g_test_add_func("/controller/gapless/native-sequence", test_gapless_native_sequence);
    g_test_add_data_func("/controller/gapless/repeat-position-notification", GINT_TO_POINTER(FALSE), test_gapless_repeat_position_notification);
    g_test_add_data_func("/controller/gapless/repeat-position-fallback", GINT_TO_POINTER(TRUE), test_gapless_repeat_position_notification);
    g_test_add_func("/controller/gapless/preparation-bound-priority", test_gapless_preparation_bound_and_priority);
    g_test_add_func("/controller/gapless/preparation-failure-fallback", test_gapless_preparation_failure_fallback);
    g_test_add_func("/controller/gapless/history-opt-in", test_gapless_history_opt_in);
    g_test_add_data_func("/controller/gapless/lyric-seek", GINT_TO_POINTER(SEEK_ROW), test_gapless_stale_seek);
    g_test_add_data_func("/controller/gapless/published-seek", GINT_TO_POINTER(SEEK_CURRENT), test_gapless_stale_seek);
    g_test_add_data_func("/controller/gapless/repeat-seek", GINT_TO_POINTER(SEEK_REPEAT), test_gapless_stale_seek);
    g_test_add_data_func("/controller/gapless/repeat-lyric-seek", GINT_TO_POINTER(SEEK_REPEAT_ROW), test_gapless_stale_seek);
    g_test_add_data_func("/controller/gapless/seek-past-end", GINT_TO_POINTER(SEEK_PAST_END), test_gapless_stale_seek);
    g_test_add_func("/controller/gapless/pending-transition-removal", test_gapless_pending_transition_removal);
    g_test_add_func("/controller/gapless/preparation-account-cancellation", test_gapless_preparation_account_cancellation);
    g_test_add_func("/controller/quality/account-limits", test_quality_limits);
    g_test_add_func("/controller/resolve-load-reentrancy", test_resolve_load_reentrancy);
    g_test_add_func("/controller/related-artist-paging", test_related_artist_paging);
    g_test_add_func("/controller/artist-panes/lazy", test_artist_panes_lazy);
    g_test_add_func("/controller/artist-panes/find-pages", test_artist_find_pages);
    g_test_add_func("/controller/artist-panes/retry", test_artist_panes_retry);
    g_test_add_func("/controller/artist-panes/stale", test_artist_panes_stale);
    g_test_add_func("/controller/artist-panes/reset", test_artist_panes_reset);
    g_test_add_func("/controller/artist-panes/featured-paging", test_featured_paging);
    g_test_add_func("/controller/artist-panes/featured-sort-stale", test_featured_sort_stale);
    g_test_add_func("/controller/reads/bounds-delivery", test_read_bounds_and_delivery);
    g_test_add_func("/controller/reads/auth-bound", test_read_auth_bound);
    g_test_add_func("/controller/reads/collection-replacement-bound", test_collection_replacement_bound);
    g_test_add_func("/controller/reads/collection-pending-batch-cancellation", test_collection_pending_batch_cancellation);
    g_test_add_func("/controller/reads/account-shutdown-independence", test_read_account_shutdown_independence);
    g_test_add_func("/controller/reads/reentrant-account-reset", test_read_reentrant_account_reset);
    g_test_add_func("/controller/reads/session-reuse-failure", test_read_session_reuse_and_failure);
    g_test_add_func("/controller/recents/bounded-refresh-failure", test_recents_bounded_refresh_and_failure);
    g_test_add_func("/controller/home-profile/account-isolation", test_home_and_profile_account_isolation);
    g_test_add_func("/controller/profile-privacy/account-replacement", test_profile_privacy_account_replacement);
    g_test_add_func("/controller/recents/navigation-cancellation", test_recents_navigation_cancellation);
    g_test_add_data_func("/controller/home-profile/history-listener-mismatch", "/", test_history_listener_mismatch);
    g_test_add_data_func("/controller/recents/history-listener-mismatch", "/recents", test_history_listener_mismatch);
    g_test_add_func("/controller/recents/append-listener-mismatch", test_recents_append_listener_mismatch);
    g_test_add_func("/controller/recents/account-change-failed-auth", test_recents_account_change_failed_auth);
    g_test_add_func("/controller/recents/context-snapshot-fresh-collection", test_recents_context_snapshot_and_fresh_collection);
    g_test_add_func("/controller/listening/pause-seek-stop", test_listening_pause_seek_stop);
    g_test_add_func("/controller/listening/nonstopping-error-eos", test_listening_nonstopping_error_eos);
    g_test_add_func("/controller/listening/seek-error-before-eos", test_seek_error_before_queued_eos);
    g_test_add_func("/controller/listening/terminal-error-order", test_listening_terminal_error_order);
    g_test_add_func("/controller/listening/play-before-queued-eos", test_listening_play_before_queued_eos);
    g_test_add_func("/controller/listening/eos-repeat", test_listening_eos_repeat);
    g_test_add_func("/controller/listening/blocked-failure-independence", test_listening_blocked_failure_independence);
    g_test_add_func("/controller/listening/account-cancel", test_listening_account_cancel);
    g_test_add_func("/controller/listening/shutdown-drain", test_listening_shutdown_drain);
    g_test_add_data_func("/controller/playlist/pagination", GINT_TO_POINTER(NO_REFRESH), test_playlist_pagination);
    g_test_add_data_func("/controller/playlist/ui-refresh", GINT_TO_POINTER(UI_REFRESH), test_playlist_pagination);
    g_test_add_data_func("/controller/playlist/edit-during-append", GINT_TO_POINTER(DURING_APPEND), test_playlist_pagination);
    g_test_add_data_func("/controller/find-tracks/playlist-edit", GINT_TO_POINTER(DURING_FIND), test_playlist_pagination);
    g_test_add_data_func("/controller/playlist/edit-during-open", GINT_TO_POINTER(DURING_OPEN), test_playlist_pagination);
    g_test_add_func("/controller/playlist/uncertain-offsets", test_playlist_uncertain_offsets);
    g_test_add_data_func("/controller/playlist/append-before-reply", GINT_TO_POINTER(DURING_APPEND), test_playlist_page_before_reply);
    g_test_add_data_func("/controller/playlist/find-before-reply", GINT_TO_POINTER(DURING_FIND), test_playlist_page_before_reply);
    g_test_add_data_func("/controller/playlist/restore-before-reply", GINT_TO_POINTER(DURING_RESTORE), test_playlist_page_before_reply);
    g_test_add_data_func("/controller/playlist/append-before-refusal", GINT_TO_POINTER(NO_REFRESH), test_playlist_page_before_reply);
    g_test_add_func("/controller/playlist/refresh-at-limit", test_playlist_refresh_at_limit);
    g_test_add_data_func("/controller/playlist/edit-during-navigation", NULL, test_playlist_edit_during_navigation);
    g_test_add_data_func("/controller/playlist/lost-edit-during-navigation", GINT_TO_POINTER(TRUE), test_playlist_edit_during_navigation);
    g_test_add_func("/controller/playlist/ownership-loss", test_playlist_ownership_loss);
    g_test_add_data_func("/controller/playlist/profile-switch", "43", test_playlist_verified_profile);
    g_test_add_data_func("/controller/playlist/same-profile", "42", test_playlist_verified_profile);
    g_test_add_func("/controller/playlist/jobs", test_playlist_jobs);
    g_test_add_func("/controller/playlist/create", test_create_playlist);
    g_test_add_func("/controller/playlist/queue-order", test_queue_playlist_order);
    g_test_add_func("/controller/playlist/queue-preflight", test_queue_playlist_preflight);
    g_test_add_func("/controller/playlist/queue-mixed-owners", test_queue_playlist_mixed_owners);
    g_test_add_func("/controller/playlist/queue-failures", test_queue_playlist_failures);
    g_test_add_func("/controller/playlist/queue-account", test_queue_playlist_account);
    g_test_add_func("/controller/playlist/manage-foreign", test_manage_foreign_playlist);
    g_test_add_func("/controller/playlist/manage-delete-during-snapshot", test_manage_delete_during_snapshot);
    g_test_add_func("/controller/playlist/manage-uncertain-delete", test_manage_uncertain_delete);
    g_test_add_func("/controller/playlist/manage-membership-proof", test_manage_membership_proof);
    g_test_add_func("/controller/playlist/manage-superseded-cards", test_manage_superseded_cards);
    g_test_add_func("/controller/playlist/manage-search-cards", test_manage_search_cards);
    g_test_add_func("/controller/playlist/manage-search-identity", test_manage_search_identity);
    g_test_add_data_func("/controller/playlist/manage-search-append", NULL, test_manage_search_append);
    g_test_add_data_func("/controller/playlist/manage-search-find", GINT_TO_POINTER(TRUE), test_manage_search_append);
    g_test_add_func("/controller/playlist/manage-conflicting-member", test_manage_conflicting_member);
    g_test_add_func("/controller/playlist/manage-fallback-overlap", test_manage_fallback_overlap);
    g_test_add_func("/controller/playlist/manage-during-navigation-away", test_manage_during_navigation_away);
    g_test_add_func("/controller/playlist/manage-lost-follow-reply", test_manage_lost_follow_reply);
    g_test_add_func("/controller/playlist/manage-stale-account", test_manage_stale_account);
    g_test_add_data_func("/controller/playlist/browse-first", GINT_TO_POINTER(FALSE), test_shared_playlists);
    g_test_add_data_func("/controller/playlist/menu-first", GINT_TO_POINTER(TRUE), test_shared_playlists);
    g_test_add_func("/controller/playlist/filter-pages", test_playlist_filter_pages);
    g_test_add_func("/controller/playlist/cross-page-sort-actions", test_playlist_cross_page_sort_actions);
    g_test_add_func("/controller/playlist/filter-restore", test_playlist_filter_restore);
    g_test_add_func("/controller/playlist/refresh-error-empty", test_playlists_error_empty);
    g_test_add_func("/controller/playlist/browse-only", test_playlist_browse_only);
    g_test_add_func("/controller/playlist/browse-slices", test_playlist_browse_slices);
    g_test_add_func("/controller/playlist/browse-bound", test_playlist_browse_bound);
    g_test_add_func("/controller/playlist/browse-invalidation", test_playlist_browse_invalidation);
    g_test_add_func("/controller/playlist/fallback-superseded", test_playlist_fallback_superseded);
    g_test_add_func("/controller/playlist/fallback-wrong-user", test_playlist_fallback_wrong_user);
    g_test_add_func("/controller/playlist/snapshot-navigation", test_playlists_navigation);
    g_test_add_func("/controller/playlist/listener-mismatch", test_playlist_listener_mismatch);
    g_test_add_func("/controller/playlist/error-reasons", test_playlist_error_reasons);
    g_test_add_func("/controller/playlist/reentrant-delivery", test_playlist_reentrant_delivery);
    g_test_add_func("/controller/playlist/account-switch-shutdown", test_playlist_account_switch_shutdown);
    g_test_add_func("/controller/playlist/reverification", test_playlist_reverification);
    g_test_add_func("/controller/favourites-initial-sync", test_favourites_initial_sync);
    g_test_add_func("/controller/favourites-write-order-independence", test_favourites_write_order_independence);
    g_test_add_func("/controller/favourites-refresh-write-reentrancy", test_favourites_refresh_write_reentrancy);
    g_test_add_func("/controller/favourites-unsent", test_favourite_unsent);
    g_test_add_func("/controller/favourites-failures-resync", test_favourites_failures_and_resync);
    g_test_add_data_func("/controller/favourites-account-isolation", NULL, test_favourites_account_isolation);
    g_test_add_data_func("/controller/identity/cancel-verification", GINT_TO_POINTER(TRUE), test_favourites_account_isolation);
    g_test_add_func("/controller/favourites-pending-limit-shutdown", test_favourites_pending_limit_shutdown);
    g_test_add_func("/controller/saved-profile/find-bad-page", test_find_bad_page);
    g_test_add_data_func("/controller/saved-profile/artists-find", "artist", test_find_profile);
    g_test_add_data_func("/controller/saved-profile/albums-find", "album", test_find_profile);
    g_test_add_data_func("/controller/saved-profile/artists-pages", "artist", test_saved_profile_pages);
    g_test_add_data_func("/controller/saved-profile/albums-pages", "album", test_saved_profile_pages);
    g_test_add_data_func("/controller/saved-profile/artists-restore", "artist", test_saved_profile_restore);
    g_test_add_data_func("/controller/saved-profile/albums-restore", "album", test_saved_profile_restore);
    g_test_add_data_func("/controller/saved-profile/artists-repeated-offset", "artist", test_saved_profile_repeated_offset);
    g_test_add_data_func("/controller/saved-profile/albums-repeated-offset", "album", test_saved_profile_repeated_offset);
    g_test_add_data_func("/controller/saved-profile/artists-mixed-offset", "artist", test_saved_profile_mixed_offset);
    g_test_add_data_func("/controller/saved-profile/albums-mixed-offset", "album", test_saved_profile_mixed_offset);
    g_test_add_func("/controller/favourites-library-pagination", test_favourites_library_pagination);
    g_test_add_func("/controller/favourites-library-refresh-races", test_favourites_library_refresh_races);
    g_test_add_data_func("/controller/find-tracks/restore-epoch", "track", test_favourite_restore_epoch);
    g_test_add_data_func("/controller/saved-profile/restore-epoch", "artist", test_favourite_restore_epoch);
    g_test_add_data_func("/controller/saved-profile/restore-snapshot-epoch", NULL, test_favourite_restore_epoch);
    g_test_add_func("/controller/favourites-library-partial-refresh", test_favourites_library_partial_refresh);
    g_test_add_func("/controller/favourites-edited-loved-playback", test_favourites_edited_loved_playback);
    g_test_add_func("/controller/favourites-auth-failure-reentrancy", test_favourites_auth_failure_reentrancy);
    g_test_add_func("/controller/append-order-transport", test_append_order_and_transport);
    g_test_add_func("/controller/collection-cancellation", test_collection_cancellation);
    g_test_add_func("/controller/append-replacement-end", test_append_replacement_and_end);
    g_test_add_func("/controller/resolve-cancellation", test_resolve_cancellation);
    g_test_add_func("/controller/browse-account-isolation", test_browse_account_isolation);
    g_test_add_func("/controller/context-resume-serials", test_context_resume_and_serials);
    g_test_add_func("/controller/find-tracks/pages", test_find_track_pages);
    g_test_add_func("/controller/find-tracks/continuation", test_song_page_continuation);
    g_test_add_func("/controller/find-tracks/blocks", test_song_page_blocks);
    g_test_add_data_func("/controller/find-tracks/stale", "track", test_find_stale);
    g_test_add_data_func("/controller/saved-profile/find-stale", "artist", test_find_stale);
    g_test_add_func("/controller/find-search/repeated", test_find_search_repeat);
    g_test_add_func("/controller/find-search/overlap", test_find_search_overlap);
    g_test_add_func("/controller/context-pagination-shuffle", test_context_pagination_shuffle);
    g_test_add_func("/controller/context-missing-selection", test_context_missing_selection);
    g_test_add_func("/controller/context-cancellation", test_context_cancellation);
    g_test_add_func("/controller/source/stable", test_source_stable);
    g_test_add_func("/controller/source/trailing-slash", test_source_trailing_slash);
    g_test_add_func("/controller/source/dynamic-batch", test_source_dynamic_batch);
    g_test_add_func("/controller/source-append-navigation", test_source_append_and_navigation);
    g_test_add_func("/controller/artist-radio/explicit-start", test_artist_radio_explicit_start);
    g_test_add_func("/controller/context-dynamic-mixes", test_context_dynamic_mixes);
    g_test_add_func("/controller/artist-context-and-headers", test_artist_context_and_headers);
    g_test_add_func("/controller/album-artist-continuation", test_album_artist_continuation);
    g_test_add_func("/controller/album-snapshot-limit", test_album_snapshot_limit);
    g_test_add_func("/controller/detail-jobs-and-fallback", test_detail_jobs_and_fallback);
    g_test_add_func("/controller/discography-progression", test_discography_progression);
    g_test_add_func("/controller/discography-find-pages", test_discography_find_pages);
    g_test_add_func("/controller/discography-find-retry", test_discography_find_retry);
    g_test_add_func("/controller/discography-find-cancel", test_discography_find_cancel);
    g_test_add_func("/controller/discography-order-retry-restore", test_discography_order_retry_restore);
    g_test_add_func("/controller/discography-order-stale-bounded", test_discography_order_stale_and_bounded);
    g_test_add_func("/controller/discography-other-cursor", test_discography_other_cursor);
    g_test_add_func("/controller/artist-release-empty-page", test_artist_release_empty_page);
    g_test_add_func("/controller/artist-release-limit", test_artist_release_limit);
    g_test_add_func("/controller/discography-failure-cancellation", test_discography_failure_and_cancellation);
    g_test_add_func("/controller/discography-shutdown", test_discography_shutdown);
    g_test_add_func("/controller/suggestions-isolation", test_suggestions_isolation);
    g_test_add_func("/controller/suggestions-append", test_suggestions_append);
    g_test_add_func("/controller/suggestions-filters", test_suggestions_filters);
    g_test_add_func("/controller/suggestions-errors-account", test_suggestions_errors_and_account);
    g_test_add_func("/controller/suggestions-shutdown", test_suggestions_shutdown);
    g_test_add_data_func("/controller/shutdown-on-suggestion-clear/browse", GINT_TO_POINTER(FALSE),
                         test_navigation_shutdown_on_suggestion_clear);
    g_test_add_data_func("/controller/shutdown-on-suggestion-clear/restore", GINT_TO_POINTER(TRUE),
                         test_navigation_shutdown_on_suggestion_clear);
    g_test_add_func("/controller/history-restore", test_history_restore);
    g_test_add_func("/controller/history-restore-partial-stale", test_history_restore_partial_and_stale);
    g_test_add_func("/controller/history-restore-limit", test_history_restore_limit);
    g_test_add_func("/controller/mixed-search-play-context", test_mixed_search_play_context);
    g_test_add_func("/controller/queue-batch-order-inputs", test_queue_batch_order_and_inputs);
    g_test_add_func("/controller/queue-changed-playlist", test_queue_changed_playlist);
    g_test_add_func("/controller/track-batches/listing", test_queue_track_batches);
    g_test_add_func("/controller/track-batches/mixed", test_queue_mixed_tracks);
    g_test_add_data_func("/controller/track-batches/invalid", NULL, test_queue_track_batch_failure);
    g_test_add_data_func("/controller/track-batches/cancel", GINT_TO_POINTER(TRUE), test_queue_track_batch_failure);
    g_test_add_func("/controller/queue-tracked-outcomes", test_queue_tracked_outcomes);
    g_test_add_func("/controller/queue-tracked-cancellation", test_queue_tracked_cancellation);
    g_test_add_func("/controller/queue-tracked-submission-reentrancy", test_queue_tracked_submission_reentrancy);
    g_test_add_func("/controller/queue-reentrant-fifo", test_queue_reentrant_fifo);
    g_test_add_func("/controller/queue-next-order-state", test_queue_next_order_and_state);
    g_test_add_func("/controller/remove-current-account-reset", test_remove_current_account_reset);
    g_test_add_func("/controller/queue-during-account-reset", test_queue_during_account_reset);
    g_test_add_func("/controller/queue-serial-edits-undo", test_queue_serial_edits_and_undo);
    g_test_add_func("/controller/queue-move-targets", test_queue_move_targets);
    g_test_add_func("/controller/queue-move-target-rejections", test_queue_move_target_rejections);
    g_test_add_func("/controller/queue-undo-transport-invalidation", test_queue_undo_transport_and_invalidation);
    g_test_add_func("/controller/queue-undo-eos-repeat", test_queue_undo_eos_repeat);
    g_test_add_func("/controller/queue-pending-cancellation", test_queue_pending_cancellation);
    g_test_add_func("/controller/queue-empty-failure-limits", test_queue_empty_atomic_failure_and_limits);
    int result = g_test_run();
    curl_global_cleanup();
    return result;
}
