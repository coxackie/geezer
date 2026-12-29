#include "service.h"
#include "service-private.h"
#include "config.h"
#include "json.h"
#include "lyrics.h"
#include "discography_fixture.h"

#include <curl/curl.h>
#include <locale.h>
#include <stdlib.h>
#include <string.h>

static const gchar token[] =
    "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
static const gchar anonymous_auth_url[] = "https://auth.deezer.com/login/anonymous?jo=p&rto=c";
static const gchar catalogue_url[] = "https://pipe.deezer.com/api";

typedef struct {
    guint calls;
    guint authentications;
    guint fresh_connect, http11;
    CURLoption reject_option;
    guint media_requests;
    guint playlist_requests;
    gsize last_offset;
    gchar *last_query;
    gboolean reject_auth;
    const gchar *user_reply;
    const gchar *profile_picture_json, *options_json, *offer_id_json;
    GCancellable *cancel_user_data;
    gboolean invalid_json;
    gboolean api_error;
    const gchar *discovery_page, *flow_config, *smart_page, *credit_page, *track_mix;
    gboolean media_error;
    const gchar *media_format_json, *expected_format, *track_object, *track_reply, *expected_track_body;
    gboolean fallback_track;
    gboolean missing_script;
    gboolean malformed_script;
    gboolean repeat_page;
    const gchar *song_pages[2];
    gboolean header_error, partial_header, top_error, releases_error, empty_top, empty_releases;
    guint header_requests;
    guint anonymous_requests;
    const gchar *album_tracks_json, *album_header_json;
    const gchar *album_date_json;
    guint album_date_requests;
    gboolean album_date_transport_error;
    guint album_requests;
    guint release_requests;
    gsize last_release_offset, raw_edges;
    guint fail_release_request, studio_total;
    gboolean long_filtered_page;
    const gchar *rate_limited_url;
    const gchar *expected_release_order, *anonymous_auth_json, *release_reply;
    gsize last_release_limit;
    gboolean mixed_releases, role_discography;
    GCancellable *cancel_anonymous_auth, *cancel_releases;
    GCancellable *cancel_during_response;
    GCancellable *cancel_header;
    GCancellable *cancel_album_date;
} Fixture;

static cJSON *track_json(guint id)
{
    cJSON *track = cJSON_CreateObject();
    cJSON_AddNumberToObject(track, "SNG_ID", id);
    cJSON_AddStringToObject(track, "SNG_TITLE", "Fixture song");
    cJSON_AddStringToObject(track, "ART_NAME", "Fixture artist");
    cJSON_AddNumberToObject(track, "ART_ID", 77);
    cJSON_AddStringToObject(track, "ALB_TITLE", "Fixture album");
    cJSON_AddNumberToObject(track, "ALB_ID", 88);
    cJSON_AddStringToObject(track, "ALB_PICTURE", "abcdef0123456789abcdef0123456789");
    cJSON_AddStringToObject(track, "PHYSICAL_RELEASE_DATE", "2026-01-02");
    cJSON_AddNumberToObject(track, "DURATION", 180);
    cJSON_AddNumberToObject(track, "TRACK_NUMBER", 3);
    cJSON_AddNumberToObject(track, "DISK_NUMBER", 1);
    cJSON_AddBoolToObject(track, "AVAILABLE", TRUE);
    cJSON_AddStringToObject(track, "TRACK_TOKEN", "synthetic-track-token");
    return track;
}

static gchar *track_page(gsize offset, gsize limit, gsize total, gboolean omit_total)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *results = cJSON_AddObjectToObject(root, "results");
    cJSON *data = cJSON_AddArrayToObject(results, "data");
    if (!omit_total) cJSON_AddNumberToObject(results, "total", (double)total);
    for (gsize i = offset; i < total && i < offset + limit; ++i)
        cJSON_AddItemToArray(data, track_json((guint)(1000 + i)));
    gchar *text = geezer_json_print(root);
    cJSON_Delete(root);
    return text;
}

static gsize json_number(const cJSON *body, const gchar *key)
{
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(body, key);
    return cJSON_IsNumber(value) && value->valuedouble >= 0 ? (gsize)value->valuedouble : 0;
}

#define PLAYLIST_TAB(section) "\"TAB\":{\"playlists\":" section "}"
#define PLAYLIST_PROFILE(section) "{\"results\":{" PLAYLIST_TAB(section) "}}"

static gboolean playlist_profile_request(const char *url, const char *json, const char *cookie,
                                         const char *user_id, guint limit)
{
    if (!strstr(url, "method=deezer.pageProfile&")) return FALSE;
    cJSON *body = geezer_json_parse(json);
    const char *tab = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(body, "tab"));
    gboolean playlists = !g_strcmp0(tab, "playlists");
    if (playlists) {
        g_assert_nonnull(cookie);
        g_assert_nonnull(strstr(cookie, token));
        g_assert_cmpstr(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(body, "user_id")), ==, user_id);
        g_assert_cmpfloat(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(body, "start")), ==, 0);
        g_assert_cmpfloat(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(body, "nb")), ==, limit);
    }
    cJSON_Delete(body);
    return playlists;
}

enum { STUDIO, EP, SINGLE, LIVE, COMPILATION, OTHER, N_SECTIONS };

static guint release_section(const gchar *query, const cJSON *vars)
{
    g_assert_nonnull(strstr(query, "artist(artistId:$artistId)"));
    /* The separate MAIN filter on contributors controls display credits, not album membership. */
    const gchar *albums = strstr(query, "albums(");
    g_assert_nonnull(albums);
    const gchar *end = strchr(albums, ')');
    g_assert_nonnull(end);
    g_autofree gchar *args = g_strndup(albums, end - albums);
    g_assert_nonnull(strstr(args, "types:$types"));
    g_assert_nonnull(strstr(args, "subType:$subType"));
    g_assert_nonnull(strstr(args, "order:$order"));
    g_assert_nonnull(strstr(args, "first:$first"));
    g_assert_nonnull(strstr(args, "after:$after"));
    g_assert_nonnull(strstr(args, "roles:[MAIN]"));
    g_assert_nonnull(strstr(args, "mode:OFFICIAL"));
    g_assert_nonnull(strstr(query, "... on Artist{id name}"));
    const cJSON *types = cJSON_GetObjectItemCaseSensitive(vars, "types");
    const cJSON *sub = cJSON_GetObjectItemCaseSensitive(vars, "subType");
    g_assert_true(cJSON_IsArray(types));
    if (!types->child) { g_assert_true(cJSON_IsNull(sub)); return OTHER; }
    g_assert_cmpint(cJSON_GetArraySize(types), ==, 1);
    const gchar *type = cJSON_GetStringValue(types->child);
    if (cJSON_IsNull(sub)) {
        if (!g_strcmp0(type, "EP")) return EP;
        g_assert_cmpstr(type, ==, "SINGLES");
        return SINGLE;
    }
    g_assert_cmpstr(type, ==, "ALBUM");
    const gchar *subtype = cJSON_GetStringValue(sub);
    if (!g_strcmp0(subtype, "STUDIO")) return STUDIO;
    if (!g_strcmp0(subtype, "LIVE")) return LIVE;
    g_assert_cmpstr(subtype, ==, "COMPILATION");
    return COMPILATION;
}

static void release_node(cJSON *edges, guint id, const gchar *title, const gchar *artist_id,
                         const gchar *date, guint section)
{
    gchar number[32];
    g_snprintf(number, sizeof number, "%u", id);
    cJSON *album = discography_fixture_node(edges, number, title,
        section == EP ? "EP" : section == SINGLE ? "SINGLES" : "ALBUM");
    cJSON *subtypes = cJSON_AddObjectToObject(album, "subtypes");
    cJSON_AddBoolToObject(subtypes, "isStudio", section == STUDIO);
    cJSON_AddBoolToObject(subtypes, "isLive", section == LIVE);
    cJSON_AddBoolToObject(subtypes, "isCompilation", section == COMPILATION);
    cJSON_AddBoolToObject(subtypes, "isKaraoke", section == OTHER);
    cJSON *cover = cJSON_AddObjectToObject(album, "cover");
    cJSON *urls = cJSON_AddArrayToObject(cover, "urls");
    cJSON_AddItemToArray(urls, cJSON_CreateString("https://cdn-images.dzcdn.net/images/cover/abcdef0123456789abcdef0123456789/128x128-000000-80-0-0.jpg"));
    cJSON_AddStringToObject(album, "releaseDate", date);

    cJSON *contributors = cJSON_AddObjectToObject(album, "contributors");
    cJSON *credits = cJSON_AddArrayToObject(contributors, "edges");
    if (artist_id) {
        cJSON *edge = cJSON_CreateObject();
        cJSON_AddItemToArray(credits, edge);
        cJSON *artist = cJSON_AddObjectToObject(edge, "node");
        cJSON_AddStringToObject(artist, "id", artist_id);
        cJSON_AddStringToObject(artist, "name", "Fixture artist");
    }
}

/* Each section is a distinct ordered provider connection. Its synthetic
 * cursor is deliberately scoped to BOTH section and order. */
static gchar *release_page(Fixture *fixture, guint section, const gchar *order,
                           const gchar *after, gsize limit)
{
    /* The broad connection contains all 125 typed releases again, then a
     * karaoke album and an unfamiliar output type that cannot be requested. */
    const guint section_totals[N_SECTIONS] = {100, 10, 10, 3, 2, 127};
    guint total = fixture->mixed_releases ? section_totals[section] : section != STUDIO ? 0 :
        fixture->role_discography ? 5 : 16;
    if (section == STUDIO && fixture->studio_total) total = fixture->studio_total;
    if (fixture->empty_releases) total = 0;
    if (fixture->long_filtered_page) total = section == OTHER ? 10005 : 0;
    gchar prefix[48];
    g_snprintf(prefix, sizeof prefix, "fixture:%s+%u/", order, section);
    guint64 start = 0;
    if (after) {
        g_assert_true(g_str_has_prefix(after, prefix));
        g_assert_true(g_ascii_string_to_unsigned(after + strlen(prefix), 10, 1, total, &start, NULL));
    }
    gsize end = MIN((gsize)total, start + limit);
    gchar *cursor = end ? g_strdup_printf("%s%zu", prefix, end) : NULL;
    cJSON *edges, *root = discography_fixture_connection("77", end < total, cursor, &edges);
    g_free(cursor);
    for (gsize i = start; i < end; ++i) {
        if (fixture->role_discography) {
            /* The connection defines membership; featured-only IDs 9001/3/6
             * are absent, but joint-main and missing display credits remain. */
            static const struct { guint id; const gchar *title, *artist, *date; } records[] = {
                {9000, "Basin", "77", "2000-01-01"}, {9002, "Zeta", "77", "2020-01-01"},
                {9004, "Amber", "99", "2005-01-01"}, {9005, "Delta", "77", "2010-01-01"},
                {9007, "Green", NULL, "2025-01-01"}
            };
            static const guint rank[] = {0, 1, 2, 3, 4}, date[] = {4, 1, 3, 2, 0}, alpha[] = {2, 0, 3, 4, 1};
            guint r = (!strcmp(order, "RANK") ? rank : !strcmp(order, "ALPHA") ? alpha : date)[i];
            release_node(edges, records[r].id, records[r].title, records[r].artist, records[r].date, section);
        } else {
            guint position = (guint)i, kind = section;
            if (section == OTHER) {
                if (fixture->long_filtered_page || position < 100) kind = STUDIO;
                else if (position < 110) kind = EP;
                else if (position < 120) kind = SINGLE;
                else if (position < 123) kind = LIVE;
                else if (position < 125) kind = COMPILATION;
            } else {
                for (guint s = 0; s < section; ++s) position += section_totals[s];
            }
            if (kind == OTHER && position == 126)
                discography_fixture_node(edges, "214", "Unclassified", "UNKNOWN");
            else release_node(edges, 88 + position, "Fixture album", "77",
                position ? "2026-01-02T00:00:00.000Z" : "0000-00-00", kind);
        }
    }
    if (end > start) {
        fixture->raw_edges += end - start;
        fixture->last_release_offset = start;
        fixture->last_release_limit = limit;
    }
    gchar *text = geezer_json_print(root);
    cJSON_Delete(root);
    return text;
}

static int fixture_transport(void *userdata, const char *url, const char *json,
                             const char *cookie, unsigned char **out, size_t *length,
                             char *error, size_t error_size)
{
    Fixture *fixture = userdata;
    ++fixture->calls;
    /* The test transport exposes URL/body/cookie, not curl's header list.
     * Anonymous credentials must never travel in any of those fields. */
    g_assert_null(strstr(url, "header.fixture.signature"));
    if (cookie) g_assert_null(strstr(cookie, "header.fixture.signature"));
    if (json) g_assert_null(strstr(json, "header.fixture.signature"));
    if (!g_strcmp0(url, fixture->rate_limited_url)) {
        g_strlcpy(error, "HTTP request failed (429)", error_size);
        return -1;
    }
    gchar *reply = NULL;
    if (fixture->invalid_json) reply = g_strdup("not-json");
    else if (strstr(url, "method=deezer.ping")) {
        g_assert_nonnull(cookie);
        g_assert_nonnull(strstr(cookie, token));
        reply = g_strdup("{\"error\":[],\"results\":{\"SESSION\":\"synthetic-session\"}}");
    } else if (strstr(url, "method=deezer.getUserData")) {
        ++fixture->authentications;
        reply = fixture->user_reply ? g_strdup(fixture->user_reply) :
            g_strdup_printf("{\"error\":[],\"results\":{\"checkForm\":\"synthetic-api-token\","
            "\"USER\":{\"USER_ID\":\"%s\",\"BLOG_NAME\":\"Fixture Listener\","
            "\"USER_PICTURE\":%s,\"LOVEDTRACKS_ID\":\"55\","
            "\"OPTIONS\":%s}%s%s}}",
            fixture->reject_auth ? "0" : "42",
            fixture->profile_picture_json ? fixture->profile_picture_json : "null",
            fixture->options_json ? fixture->options_json : "{\"license_token\":\"synthetic-license\"}",
            fixture->offer_id_json ? ",\"OFFER_ID\":" : "", fixture->offer_id_json ? fixture->offer_id_json : "");
        if (fixture->cancel_user_data) g_cancellable_cancel(fixture->cancel_user_data);
    } else if (!strcmp(url, anonymous_auth_url)) {
        g_assert_null(json);
        g_assert_null(cookie);
        ++fixture->anonymous_requests;
        reply = g_strdup(fixture->anonymous_auth_json ? fixture->anonymous_auth_json :
                         "{\"jwt\":\"header.fixture.signature\"}");
        if (fixture->cancel_anonymous_auth) g_cancellable_cancel(fixture->cancel_anonymous_auth);
    } else if (fixture->api_error) {
        reply = g_strdup("{\"error\":{\"oops\":\"private-request-token-CANARY\"}}");
    } else if (strstr(url, "method=page.get&")) {
        g_assert_nonnull(cookie);
        g_assert_nonnull(strstr(cookie, "sid=synthetic-session"));
        g_assert_nonnull(strstr(cookie, token));
        g_assert_nonnull(strstr(url, "api_token=synthetic-api-token"));
        g_assert_cmpstr(json, ==, "{\"PAGE\":\"home\",\"VERSION\":\"2.5\",\"LANG\":\"en\","
                                  "\"SUPPORT\":{\"filterable-grid\":[\"flow\"],\"horizontal-grid\":[\"smarttracklist\"]}}");
        if (!fixture->discovery_page) {
            g_strlcpy(error, "Synthetic Flow transport failure", error_size);
            return -1;
        }
        reply = g_strdup(fixture->discovery_page);
    } else if (strstr(url, "method=song.getSearchTrackMix&")) {
        g_assert_nonnull(strstr(cookie, token));
        g_assert_nonnull(strstr(url, "api_token=synthetic-api-token"));
        g_assert_cmpstr(json, ==, "{\"sng_id\":\"1000\",\"start_with_input_track\":true}");
        reply = g_strdup(fixture->track_mix);
    } else if (strstr(url, "method=song.getData&")) {
        g_assert_nonnull(strstr(cookie, token));
        g_assert_cmpstr(json, ==, "{\"SNG_ID\":\"87\"}");
        reply = g_strdup(fixture->credit_page);
    } else if (strstr(url, "method=deezer.pageSmartTracklist&")) {
        g_assert_nonnull(strstr(cookie, token));
        g_assert_cmpstr(json, ==, "{\"SMARTTRACKLIST_ID\":\"daily_1\",\"start\":0,\"nb\":2000}");
        reply = g_strdup(fixture->smart_page);
    } else if (strstr(url, "method=radio.getUserRadio&")) {
        cJSON *body = geezer_json_parse(json);
        const cJSON *config = cJSON_GetObjectItemCaseSensitive(body, "config_id");
        if (fixture->flow_config) g_assert_cmpstr(cJSON_GetStringValue(config), ==, fixture->flow_config);
        else g_assert_null(config);
        g_assert_cmpstr(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(body, "user_id")), ==, "42");
        g_assert_cmpfloat(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(body, "start")), ==, 0);
        reply = track_page(0, json_number(body, "nb"), 2, FALSE);
        cJSON_Delete(body);
    } else if (strstr(url, "method=search.music")) {
        cJSON *body = geezer_json_parse(json);
        g_assert_nonnull(body);
        const cJSON *query = cJSON_GetObjectItemCaseSensitive(body, "query");
        const cJSON *output = cJSON_GetObjectItemCaseSensitive(body, "output");
        g_assert_true(cJSON_IsString(query));
        g_free(fixture->last_query); fixture->last_query = g_strdup(query->valuestring);
        fixture->last_offset = json_number(body, "start");
        if (output && !strcmp(output->valuestring, "ARTIST"))
            reply = g_strdup("{\"results\":{\"total\":1,\"data\":[{\"ART_ID\":77,\"ART_NAME\":\"Fixture artist\"}]}}");
        else if (output && !strcmp(output->valuestring, "ALBUM"))
            reply = g_strdup("{\"results\":{\"total\":1,\"data\":[{\"ALB_ID\":88,\"ALB_TITLE\":\"Fixture album\",\"ART_NAME\":\"Fixture artist\",\"PHYSICAL_RELEASE_DATE\":\"2026-01-02\",\"NB_SONG\":12}]}}");
        else if (!strcmp(fixture->last_query, "invalid-links"))
            reply = g_strdup("{\"results\":{\"total\":1,\"data\":[{\"SNG_ID\":1000,\"SNG_TITLE\":\"No links\",\"ART_ID\":0,\"ALB_ID\":1.5}]}}");
        else if (g_str_has_prefix(fixture->last_query, "block-")) {
            gsize offset = fixture->last_offset;
            g_assert_true(offset == 0 || offset == 100);
            g_autofree gchar *block = track_page(0, json_number(body, "nb"), 200, FALSE);
            if (!strcmp(fixture->last_query, "block-replay")) reply = g_strdup(block);
            else {
                cJSON *doc = geezer_json_parse(block);
                cJSON_AddNumberToObject(cJSON_GetObjectItemCaseSensitive(doc, "results"), "start",
                    !strcmp(fixture->last_query, "block-stale") ? 0 : offset);
                reply = geezer_json_print(doc);
                cJSON_Delete(doc);
            }
        } else reply = track_page(fixture->last_offset, json_number(body, "nb"), 3, FALSE);
        cJSON_Delete(body);
    } else if (strstr(url, "method=playlist.getSongs")) {
        cJSON *body = geezer_json_parse(json);
        g_assert_nonnull(body);
        fixture->last_offset = json_number(body, "start");
        ++fixture->playlist_requests;
        gsize start = fixture->repeat_page ? 0 : fixture->last_offset;
        const gchar *page = fixture->song_pages[start != 0];
        reply = page ? g_strdup(page) : track_page(start, json_number(body, "nb"), 103, fixture->repeat_page);
        cJSON_Delete(body);
    } else if (playlist_profile_request(url, json, cookie, "42", 10000)) {
        reply = g_strdup(PLAYLIST_PROFILE("{\"data\":["
            "{\"PLAYLIST_ID\":55,\"TITLE\":\"Hidden favorites\",\"TYPE\":4},"
            "{\"PLAYLIST_ID\":1,\"TITLE\":\"First\",\"TYPE\":0},"
            "{\"PLAYLIST_ID\":2,\"TITLE\":\"Second\",\"TYPE\":0},"
            "{\"PLAYLIST_ID\":3,\"TITLE\":\"Third\",\"TYPE\":0}]}"));
    } else if (strstr(url, "method=album.getDiscography")) {
        g_error("Artist release requests must not fall back to gateway order");
    } else if (!strcmp(url, catalogue_url)) {
        g_assert_null(cookie);
        g_assert_nonnull(json);
        g_assert_null(strstr(json, token));
        g_assert_null(strstr(json, "synthetic-session"));
        g_assert_null(strstr(json, "synthetic-api-token"));
        g_assert_null(strstr(json, "synthetic-license"));
        cJSON *body = geezer_json_parse(json);
        const cJSON *vars = cJSON_GetObjectItemCaseSensitive(body, "variables");
        const gchar *query = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(body, "query"));
        g_assert_nonnull(query);
        g_assert_nonnull(strstr(query, "GeezerArtistReleases"));
        const gchar *artist_id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(vars, "artistId"));
        g_assert_cmpstr(artist_id, ==, "77");
        const gchar *order = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(vars, "order"));
        g_assert_cmpstr(order, ==, fixture->expected_release_order ? fixture->expected_release_order : "RANK");
        gsize first = json_number(vars, "first");
        g_assert_cmpuint(first, >, 0);
        g_assert_cmpuint(first, <=, 50);
        const cJSON *after = cJSON_GetObjectItemCaseSensitive(vars, "after");
        g_assert_true(cJSON_IsNull(after) || cJSON_IsString(after));
        guint section = release_section(query, vars);
        ++fixture->release_requests;
        reply = fixture->release_reply ? g_strdup(fixture->release_reply) :
                    fixture->releases_error || fixture->release_requests == fixture->fail_release_request ?
            g_strdup("{\"errors\":[{\"message\":\"private-CANARY\"}]}") :
            release_page(fixture, section, order, cJSON_GetStringValue(after), first);
        cJSON_Delete(body);
        if (fixture->cancel_releases) g_cancellable_cancel(fixture->cancel_releases);
    } else if (strstr(url, "method=artist.getTopTrack")) {
        cJSON *body = geezer_json_parse(json);
        g_assert_cmpuint(json_number(body, "start"), ==, 0);
        g_assert_cmpuint(json_number(body, "nb"), ==, 100);
        reply = fixture->top_error ? g_strdup("{\"error\":[\"private-CANARY\"]}") : track_page(0, 100, fixture->empty_top ? 0 : 30, FALSE);
        cJSON_Delete(body);
    } else if (strstr(url, "method=song.getListByAlbum")) {
        cJSON *body = geezer_json_parse(json);
        g_assert_cmpuint(json_number(body, "start"), ==, 0);
        g_assert_cmpfloat(cJSON_GetObjectItemCaseSensitive(body, "nb")->valuedouble, ==, -1.);
        ++fixture->album_requests;
        reply = fixture->album_tracks_json ? g_strdup(fixture->album_tracks_json) : track_page(0, 120, 120, FALSE);
        cJSON_Delete(body);
    } else if (strstr(url, "method=album.getData")) {
        ++fixture->header_requests;
        ++fixture->album_date_requests;
        g_assert_nonnull(cookie);
        cJSON *body = geezer_json_parse(json);
        g_assert_cmpuint(json_number(body, "alb_id"), ==, 88);
        g_assert_cmpint(cJSON_GetArraySize(body), ==, 1);
        cJSON_Delete(body);
        if (fixture->album_date_transport_error) {
            g_snprintf(error, error_size, "private-date-CANARY");
            return -1;
        }
        reply = g_strdup(fixture->album_date_json ? fixture->album_date_json :
                         "{\"error\":[],\"results\":{\"ALB_ID\":88}}");
        if (fixture->cancel_album_date) g_cancellable_cancel(fixture->cancel_album_date);
    } else if (!strcmp(url, "https://api.deezer.com/track/17")) {
        g_assert_null(cookie);
        g_assert_null(json);
        reply = g_strdup(fixture->track_object);
    } else if (strstr(url, "https://api.deezer.com/album/")) {
        g_assert_null(cookie);
        ++fixture->header_requests;
        reply = g_strdup(fixture->header_error ? "{\"error\":{\"message\":\"private-CANARY\"}}" :
            fixture->album_header_json ? fixture->album_header_json :
            "{\"id\":88,\"title\":\"Fixture album\",\"artist\":{\"id\":77,\"name\":\"Fixture artist\"},"
            "\"release_date\":\"2026-01-02\",\"nb_tracks\":120,\"duration\":21600,"
            "\"cover_medium\":\"https://e-cdn-images.dzcdn.net/images/cover/abcdef0123456789abcdef0123456789/250x250-000000-80-0-0.jpg\"}");
        if (fixture->cancel_header) g_cancellable_cancel(fixture->cancel_header);
    } else if (strstr(url, "https://api.deezer.com/artist/")) {
        g_assert_null(cookie);
        ++fixture->header_requests;
        reply = g_strdup(fixture->header_error ? "{\"error\":{\"message\":\"private-CANARY\"}}" :
            "{\"id\":77,\"name\":\"Fixture artist\",\"nb_fan\":42,"
            "\"picture_medium\":\"https://e-cdn-images.dzcdn.net/images/artist/abcdef0123456789abcdef0123456789/250x250-000000-80-0-0.jpg\"}");
        if (fixture->cancel_header) g_cancellable_cancel(fixture->cancel_header);
    } else if (strstr(url, "method=deezer.pagePlaylist")) {
        ++fixture->header_requests;
        g_assert_nonnull(cookie);
        cJSON *body = geezer_json_parse(json);
        g_assert_cmpuint(json_number(body, "nb"), ==, 1);
        g_assert_true(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(body, "header")));
        cJSON_Delete(body);
        reply = g_strdup(fixture->header_error ? "{\"error\":[\"private-CANARY\"]}" :
            "{\"results\":{\"DATA\":{\"PLAYLIST_ID\":1,\"TITLE\":\"Private fixture mix\",\"CREATOR_NAME\":\"Fixture curator\","
            "\"NB_SONG\":103,\"DURATION\":18540,\"PICTURE_TYPE\":\"cover\",\"PLAYLIST_PICTURE\":\"abcdef0123456789abcdef0123456789\"}}}");
        if (fixture->cancel_header) g_cancellable_cancel(fixture->cancel_header);
    } else if ((fixture->track_object || fixture->track_reply) && strstr(url, "method=song.getListData")) {
        if (fixture->expected_track_body) g_assert_cmpstr(json, ==, fixture->expected_track_body);
        reply = fixture->track_reply ? g_strdup(fixture->track_reply) :
            g_strdup_printf("{\"results\":{\"data\":[%s]}}", fixture->track_object);
    } else if (strstr(url, "method=song.getListData")) {
        cJSON *body = geezer_json_parse(json);
        const cJSON *ids = cJSON_GetObjectItemCaseSensitive(body, "sng_ids");
        cJSON *root = cJSON_CreateObject();
        cJSON *results = cJSON_AddObjectToObject(root, "results");
        cJSON *data = cJSON_AddArrayToObject(results, "data");
        const cJSON *id;
        cJSON_ArrayForEach(id, ids) {
            g_assert_true(cJSON_IsNumber(id));
            cJSON *track = track_json((guint)id->valuedouble);
            if (fixture->fallback_track) {
                g_assert_cmpfloat(id->valuedouble, ==, 17);
                cJSON *fallback = cJSON_AddObjectToObject(track, "FALLBACK");
                cJSON_AddStringToObject(fallback, "SNG_ID", "91");
                cJSON_AddStringToObject(fallback, "TRACK_TOKEN", "synthetic-fallback-token");
            }
            cJSON_AddItemToArray(data, track);
        }
        reply = geezer_json_print(root);
        cJSON_Delete(root); cJSON_Delete(body);
    } else if (strstr(url, "https://media.deezer.com/v1/get_url")) {
        ++fixture->media_requests;
        g_assert_null(cookie);
        cJSON *body = geezer_json_parse(json);
        g_assert_cmpstr(cJSON_GetObjectItemCaseSensitive(body, "license_token")->valuestring,
                        ==, "synthetic-license");
        if (fixture->expected_format) {
            const cJSON *media = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(body, "media"), 0);
            const cJSON *formats = cJSON_GetObjectItemCaseSensitive(media, "formats");
            g_assert_cmpint(cJSON_GetArraySize(formats), ==, 1);
            const cJSON *format = cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(formats, 0), "format");
            g_assert_cmpstr(format->valuestring, ==, fixture->expected_format);
        }
        if (fixture->fallback_track) {
            const cJSON *value = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(body, "track_tokens"), 0);
            g_assert_cmpstr(value->valuestring, ==, "synthetic-fallback-token");
        }
        cJSON_Delete(body);
        const gchar *format = fixture->media_format_json;
        reply = fixture->media_error ?
            g_strdup("{\"data\":[{\"errors\":[{\"message\":\"secret-signed-url-CANARY\"}]}]}") :
            g_strdup_printf("{\"data\":[{\"media\":[{\"sources\":[{\"url\":\"https://media.example.test/fixture\"}]%s%s}]}]}",
                            format ? ",\"format\":" : "", format ? format : "");
    } else if (strstr(url, "/en/channels/explore")) {
        g_assert_null(cookie);
        reply = g_strdup(fixture->missing_script ? "<html></html>" :
            "<html><script src=\"https://cdn.deezer.com/app-web.fixture.js\"></script></html>");
    } else if (strstr(url, "app-web.fixture.js")) {
        g_assert_null(cookie);
        /* The public player uses two encoded eight-byte arrays in the same
         * declaration. These are deliberately synthetic values. */
        reply = g_strdup(fixture->malformed_script ? "no usable material" :
            "const%20_left%3D%5B0x61%2C0x62%2C0x63%2C0x64%2C0x65%2C0x66%2C0x67%2C0x68%5D"
            "%2C_right%3D%5B0x69%2C0x6a%2C0x6b%2C0x6c%2C0x6d%2C0x6e%2C0x6f%2C0x70%5D%3B");
    } else {
        g_snprintf(error, error_size, "Unexpected fixture endpoint");
        return -1;
    }
    if (fixture->partial_header && (strstr(url, "https://api.deezer.com/") || strstr(url, "method=deezer.pagePlaylist"))) {
        cJSON *document = geezer_json_parse(reply);
        cJSON *object = strstr(url, "method=deezer.pagePlaylist") ?
            cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(document, "results"), "DATA") : document;
        const gchar *names[] = {"title", "name", "ALB_TITLE", "TITLE", "ART_NAME"};
        for (guint i = 0; i < G_N_ELEMENTS(names); ++i) cJSON_DeleteItemFromObjectCaseSensitive(object, names[i]);
        g_free(reply); reply = geezer_json_print(document); cJSON_Delete(document);
    }
    if (fixture->cancel_during_response) g_cancellable_cancel(fixture->cancel_during_response);
    *length = strlen(reply);
    *out = (unsigned char *)reply;
    return 0;
}

static GeezerService *new_fixture(Fixture *fixture, GCancellable *cancel)
{
    GeezerService *service = geezer_service_new(token, "MP3_128", "42", cancel);
    g_assert_nonnull(service);
    geezer_service_test_set_transport(service, fixture_transport, fixture);
    return service;
}

static void test_authentication(void)
{
    Fixture fixture = {0};
    GeezerService *service = new_fixture(&fixture, NULL);
    gchar *name = NULL;
    GError *error = NULL;
    g_assert_true(geezer_service_authenticate(service, &name, &error));
    g_assert_no_error(error);
    g_assert_cmpstr(name, ==, "Fixture Listener");
    g_free(name);
    g_assert_true(geezer_service_authenticate(service, NULL, &error));
    g_assert_cmpuint(fixture.authentications, ==, 1);
    geezer_service_free(service);

    fixture = (Fixture){.reject_auth = TRUE, .options_json = "{\"web_sound_quality\":{\"high\":false}}"};
    service = new_fixture(&fixture, NULL);
    g_assert_false(geezer_service_authenticate(service, &name, &error));
    g_assert_cmpuint(geezer_service_quality_limits(service), ==, 0);
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_assert_null(name);
    g_assert_null(strstr(error->message, token));
    g_clear_error(&error);
    geezer_service_free(service);
}

static void test_listener_binding(void)
{
    g_assert_null(geezer_service_new(token, NULL, "042", NULL));
    g_assert_null(geezer_service_new(token, NULL, "", NULL));
    Fixture f = {0};
    GeezerService *s = geezer_service_new(token, NULL, "43", NULL);
    geezer_service_test_set_transport(s, fixture_transport, &f);
    g_assert_null(geezer_service_collect(s, "/track/17", NULL));
    g_assert_cmpuint(f.calls, ==, 2);
    g_assert_null(geezer_service_account_id(s));
    g_assert_false(geezer_service_rebind(s, token, NULL, "43", NULL));
    geezer_service_free(s);

    gchar owner[] = "42";
    s = geezer_service_new(token, NULL, owner, NULL);
    owner[1] = '3';
    geezer_service_test_set_transport(s, fixture_transport, &f);
    g_assert_true(geezer_service_authenticate(s, NULL, NULL));
    g_assert_true(geezer_service_rebind(s, token, NULL, "42", NULL));
    GeezerListing page = {0};
    g_assert_true(geezer_service_browse(s, "/loved", 0, 1, &page, NULL));
    geezer_listing_clear(&page);
    g_assert_false(geezer_service_rebind(s, token, NULL, owner, NULL));
    g_assert_cmpuint(f.calls, ==, 5);
    g_assert_cmpuint(f.playlist_requests, ==, 1);
    geezer_service_free(s);

    f = (Fixture){.user_reply = "{\"results\":{\"checkForm\":\"ok\",\"USER\":{\"USER_ID\":\"9007199254740993\"}}}"};
    s = geezer_service_new(token, NULL, NULL, NULL);
    geezer_service_test_set_transport(s, fixture_transport, &f);
    g_assert_true(geezer_service_authenticate(s, NULL, NULL));
    g_assert_cmpstr(geezer_service_account_id(s), ==, "9007199254740993");
    g_assert_false(geezer_service_set_favourite(s, "/track/17", TRUE, NULL, NULL));
    g_assert_cmpuint(f.calls, ==, 2);
    geezer_service_free(s);
}

static void test_anonymous_without_verification(void)
{
    Fixture f = {.reject_auth = TRUE, .track_object = "{\"id\":17,\"title\":\"Public track\"}"};
    GeezerService *s = new_fixture(&f, NULL);
    GeezerTrack *track = geezer_service_public_recording(s, "17", NULL);
    g_assert_nonnull(track);
    geezer_track_free(track);
    GeezerListing page = {0};
    g_assert_true(geezer_service_artist_releases(s, "/artist/77", 0, 1, GEEZER_RELEASE_ORDER_RANK, NULL, &page, NULL));
    geezer_listing_clear(&page);
    g_assert_cmpuint(f.authentications, ==, 0);
    g_assert_cmpuint(f.calls, ==, 3); /* REST, anonymous token, Pipe. */
    g_assert_null(geezer_service_account_id(s));
    geezer_service_free(s);
}

static void test_listener_evidence(void)
{
    const char *bad[] = {
        "\"USER_ID\":42,\"USER_ID\":43", "\"USER_ID\":42,\"USER_ID\":42",
        "\"USER_ID\":42,\"id\":43", "\"USER_ID\":42,\"id\":42,\"id\":42",
        "\"USER_ID\":\"0042\",\"id\":\"043\"", "\"USER_ID\":42,\"id\":\"000\"",
        "\"USER_ID\":42.00000000000000001", "\"USER_ID\":42,\"id\":42.00000000000000001",
        "\"LOVEDTRACKS_ID\":55.2,\"USER_\\u0049D\":42.00000000000000001",
        "\"LOVEDTRACKS_ID\":\"55\\u0000x\",\"USER_ID\":\"42\\u0000x\"",
        "\"USER_ID\":\"42\\u0000x\"", "\"USER_ID\\u0000x\":42", "\"USER_ID\":42,\"id\":\"42\\u0000x\"",
        "\"USER_ID\":42},\"USER\":{\"USER_ID\":42", "\"USER_ID\":9007199254740993"
    };
    for (guint i = 0; i < G_N_ELEMENTS(bad); ++i) {
        g_autofree gchar *reply = g_strdup_printf("{\"results\":{\"checkForm\":\"ok\",\"USER\":{%s}}}", bad[i]);
        Fixture f = {.user_reply = reply};
        GeezerService *s = geezer_service_new(token, NULL, NULL, NULL);
        geezer_service_test_set_transport(s, fixture_transport, &f);
        g_autoptr(GError) error = NULL;
        g_assert_false(geezer_service_authenticate(s, NULL, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        g_assert_null(geezer_service_account_id(s));
        g_assert_cmpuint(f.calls, ==, 2);
        geezer_service_free(s);
    }
}

static void test_padded_listener(void)
{
    const char *users[] = {"\"USER_ID\":\"0042\",\"id\":42", "\"USER_ID\":42,\"id\":\"042\"",
                           "\"USER_ID\":\"0042\",\"id\":\"042\""};
    for (guint i = 0; i < G_N_ELEMENTS(users); ++i) {
        g_autofree gchar *reply = g_strdup_printf("{\"results\":{\"checkForm\":\"ok\","
            "\"USER\":{%s,\"LOVEDTRACKS_ID\":55}}}", users[i]);
        Fixture f = {.user_reply = reply};
        GeezerService *s = new_fixture(&f, NULL);
        g_assert_true(geezer_service_authenticate(s, NULL, NULL));
        g_assert_cmpstr(geezer_service_account_id(s), ==, "42");
        gint dispatched = TRUE;
        g_assert_false(geezer_service_edit_playlist_track(s, "42", "/playlist/81", "/track/17", TRUE, &dispatched, NULL));
        g_assert_false(dispatched);
        g_assert_cmpuint(f.calls, ==, 2);
        geezer_service_free(s);
    }
}

static void test_loved_evidence(void)
{
    const char *bad[] = {"", ",\"LOVEDTRACKS_ID\":0", ",\"LOVEDTRACKS_ID\":55,\"LOVEDTRACKS_ID\":56",
        ",\"LOVEDTRACKS_ID\":55.00000000000000001", ",\"LOVEDTRACKS_ID\":9007199254740993",
        ",\"LOVEDTRACKS_ID\":\"55\\u0000x\""};
    for (guint i = 0; i < G_N_ELEMENTS(bad); ++i) {
        g_autofree gchar *reply = g_strdup_printf("{\"results\":{\"checkForm\":\"ok\","
            "\"USER\":{\"USER_ID\":42,\"id\":\"42\"%s}}}", bad[i]);
        Fixture f = {.user_reply = reply};
        GeezerService *s = new_fixture(&f, NULL);
        GeezerListing page = {0};
        g_assert_true(geezer_service_authenticate(s, NULL, NULL));
        g_assert_cmpstr(geezer_service_account_id(s), ==, "42");
        g_assert_false(geezer_service_browse(s, "/loved", 0, 1, &page, NULL));
        g_assert_null(geezer_service_collect(s, "/loved", NULL));
        g_assert_null(geezer_service_favourites(s, NULL));
        gboolean known = TRUE;
        g_autoptr(GError) error = NULL;
        g_assert_false(geezer_service_playlists_with_membership(s, "42", &page, &known, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
        g_assert_false(known);
        g_assert_cmpuint(f.calls, ==, 2);
        g_assert_true(geezer_service_browse(s, "/flow", 0, 1, &page, NULL));
        geezer_listing_clear(&page);
        geezer_service_free(s);
    }
}

/* This suite calls the blocking service directly, with no worker threads.
 * Change cJSON's process-wide hooks only inside these synchronous checks and
 * restore them after every owned JSON allocation has been released. */
static struct {
    guint allocated, live, fail_at;
    gboolean failed;
} json_heap;

static void *fault_json_malloc(size_t size)
{
    if (++json_heap.allocated == json_heap.fail_at) {
        json_heap.failed = TRUE;
        return NULL;
    }
    void *memory = malloc(size);
    if (memory) ++json_heap.live;
    return memory;
}

static void fault_json_free(void *memory)
{
    if (memory) {
        g_assert_cmpuint(json_heap.live, >, 0);
        --json_heap.live;
    }
    free(memory);
}

typedef struct { guint calls, request_allocations; } AllocationFixture;

static int allocation_transport(void *userdata, const char *url, const char *json,
    const char *cookie, unsigned char **out, size_t *length, char *error, size_t error_size)
{
    (void)error; (void)error_size;
    AllocationFixture *fixture = userdata;
    if (!strcmp(url, anonymous_auth_url)) {
        /* Discography's preliminary GET has no request body. Keep injection
         * active through auth parsing and construction of the GraphQL POST. */
        const gchar *reply = "{\"jwt\":\"header.fixture.signature\"}";
        *out = (unsigned char *)g_strdup(reply);
        *length = strlen(reply);
        return 0;
    }
    ++fixture->calls;
    fixture->request_allocations = json_heap.allocated;
    /* Fail each outgoing request allocation in turn. Response parsing and
     * fixture data remain valid, so they cannot conceal an orphaned request. */
    json_heap.fail_at = 0;
    const gchar *reply = "{\"results\":{\"total\":1,\"data\":[{"
        "\"SNG_ID\":123456,\"SNG_TITLE\":\"Memory fixture\",\"AVAILABLE\":true,"
        "\"ALB_ID\":88,\"ALB_TITLE\":\"Memory album\","
        "\"ART_ID\":77,\"ART_NAME\":\"Fixture artist\",\"DURATION\":8}]}}";
    if (!strcmp(url, "https://api.deezer.com/artist/77/radio?limit=100")) {
        g_assert_null(json);
        g_assert_null(cookie);
        reply = "{\"data\":[{\"id\":123456,\"title\":\"Memory fixture\"}]}";
    } else if (strstr(url, "method=deezer.pageSmartTracklist&"))
        reply = "{\"results\":{\"DATA\":{\"SMARTTRACKLIST_ID\":\"daily_1\"},\"SONGS\":{\"total\":1,\"data\":[{\"SNG_ID\":123456,\"SNG_TITLE\":\"Mix\"}]}}}";
    else if (!strcmp(url, catalogue_url))
        reply = "{\"data\":{\"artist\":{\"id\":\"77\",\"albums\":{\"edges\":[{\"node\":{"
            "\"id\":\"88\",\"displayTitle\":\"Memory album\",\"type\":\"ALBUM\","
            "\"subtypes\":{\"isStudio\":true}}}],\"pageInfo\":{\"hasNextPage\":true,\"endCursor\":\"next\"}}}}}";
    *out = (unsigned char *)g_strdup(reply);
    *length = strlen(reply);
    return 0;
}

static void test_request_allocation_failures(void)
{
    const gchar *paths[] = {"/track/123456", "/mix/123456", "/artist/77/top", "/album/88",
        "/radio/4", "/playlist/5", "/flow", "/flow/genre_2", "/smart/daily_1", "/search/track?q=memory", "/artist/77/radio", "/artist/77"};
    for (guint route = 0; route < G_N_ELEMENTS(paths); ++route) {
        guint request_allocations = 0;
        for (guint fail_at = 0; fail_at <= request_allocations; ++fail_at) {
            Fixture auth = {0};
            GeezerService *service = new_fixture(&auth, NULL);
            GError *error = NULL;
            g_assert_true(geezer_service_authenticate(service, NULL, &error));
            g_assert_no_error(error);
            AllocationFixture fixture = {0};
            geezer_service_test_set_transport(service, allocation_transport, &fixture);
            memset(&json_heap, 0, sizeof json_heap);
            json_heap.fail_at = fail_at;
            cJSON_Hooks hooks = {fault_json_malloc, fault_json_free};
            cJSON_InitHooks(&hooks);
            gboolean ok;
            if (route == G_N_ELEMENTS(paths) - 1) {
                GeezerListing listing = {0};
                ok = geezer_service_artist_releases(service, paths[route], 0, 1,
                                    GEEZER_RELEASE_ORDER_RANK, NULL, &listing, &error);
                geezer_listing_clear(&listing);
            } else {
                GPtrArray *tracks = geezer_service_collect(service, paths[route], &error);
                ok = tracks != NULL;
                g_clear_pointer(&tracks, g_ptr_array_unref);
            }
            g_test_message("%s allocation %u: %u outstanding", paths[route], fail_at, json_heap.live);
            g_assert_cmpuint(json_heap.live, ==, 0);
            cJSON_InitHooks(NULL);
            geezer_service_free(service);
            if (!fail_at) {
                g_assert_true(ok);
                g_assert_no_error(error);
                request_allocations = fixture.request_allocations;
                if (!strcmp(paths[route], "/artist/77/radio")) g_assert_cmpuint(request_allocations, ==, 0);
                else g_assert_cmpuint(request_allocations, >, 0);
                g_assert_cmpuint(request_allocations, <, 128);
            } else {
                g_assert_true(json_heap.failed);
                g_assert_false(ok);
                g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
                /* Do not submit a request whose required fields are missing. */
                g_assert_cmpuint(fixture.calls, ==, 0);
            }
            g_clear_error(&error);
        }
    }
}

static void test_quality_limits(void)
{
    const guint mp3 = 1u << GEEZER_QUALITY_320, flac = 1u << GEEZER_QUALITY_FLAC;
    const struct { const gchar *offer, *options; guint limits; } cases[] = {
        {NULL, NULL, 0},
        {"0", NULL, 0}, /* An offer is not a format list. */
        {"0", "{\"web_sound_quality\":{\"high\":true,\"lossless\":true}}", 0},
        {"0", "{\"web_sound_quality\":{\"high\":false,\"lossless\":false},"
              "\"mobile_sound_quality\":{\"high\":false,\"lossless\":false}}", mp3 | flac},
        {NULL, "{\"web_sound_quality\":{\"high\":false,\"lossless\":false}}", mp3 | flac},
        {"1", "{\"web_sound_quality\":{\"high\":true,\"lossless\":false}}", flac},
        {NULL, "{\"web_sound_quality\":{\"high\":false,\"lossless\":true}}", mp3},
        {NULL, "{\"web_sound_quality\":{\"high\":false}}", mp3},
        {NULL, "{\"web_sound_quality\":{\"high\":0,\"lossless\":false}}", flac},
        {NULL, "{\"web_sound_quality\":{\"high\":false,\"lossless\":false},"
               "\"mobile_sound_quality\":{\"high\":true,\"lossless\":false}}", flac},
        {NULL, "{\"web_sound_quality\":{\"high\":false,\"lossless\":false},"
               "\"mobile_sound_quality\":{\"high\":false,\"lossless\":\"false\"}}", mp3},
        {NULL, "{\"mobile_sound_quality\":{\"lossless\":false}}", 0},
        {NULL, "{\"web_sound_quality\":{\"high\":null,\"lossless\":\"false\"}}", 0},
        {NULL, "{\"web_sound_quality\":[]}", 0},
        {NULL, "{\"high\":false,\"lossless\":false}", 0}, /* Wrong location. */
        {NULL, "null", 0}
    };
    g_assert_cmpuint(geezer_service_quality_limits(NULL), ==, 0);
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        Fixture fixture = {.offer_id_json = cases[i].offer, .options_json = cases[i].options};
        GeezerService *service = new_fixture(&fixture, NULL);
        GError *error = NULL;
        g_assert_cmpuint(geezer_service_quality_limits(service), ==, 0);
        g_assert_cmpuint(fixture.calls, ==, 0);
        g_assert_true(geezer_service_authenticate(service, NULL, &error));
        g_assert_no_error(error);
        g_assert_cmpuint(geezer_service_quality_limits(service), ==, cases[i].limits);
        g_assert_cmpuint(fixture.calls, ==, 2); /* ping + getUserData, no probe */
        geezer_service_free(service);
    }
}

/* Script only the two allowed signed-in methods. A missing/extra read,
 * reordered step or retried write fails at the transport boundary. */
typedef struct { const char *body, *reply; } PrivacyStep;
typedef struct {
    Fixture common;
    const PrivacyStep *steps;
    guint length, seen, cancel_after;
    GCancellable *cancel;
} PrivacyFixture;

#define FORM_PROFILE(form, fields) "{\"error\":[],\"results\":{" form "\"USER\":{" fields "}}}"
#define PRIVACY_PROFILE(fields) FORM_PROFILE("\"checkForm\":\"fixture-form\",", fields)
#define SOCIAL(value) "\"SETTING\":{\"global\":{\"extra\":19,\"social\":" value "}}"
#define KID(value) "\"MULTI_ACCOUNT\":{\"IS_KID\":" value "}"
#define PRIVACY_USER "\"USER_ID\":42,"
#define PUBLIC_PROFILE PRIVACY_PROFILE(PRIVACY_USER KID("false") "," SOCIAL("1"))
#define PRIVATE_PROFILE PRIVACY_PROFILE(PRIVACY_USER KID("0") "," SOCIAL("0"))
#define SET_SOCIAL(value) "{\"settings\":{\"global\":{\"social\":" value "}}}"
#define PRIVACY_ACK "{\"error\":[],\"results\":true}"

static int privacy_transport(void *data, const char *url, const char *json, const char *cookie,
                             unsigned char **out, size_t *length, char *error, size_t error_size)
{
    PrivacyFixture *f = data;
    if (strstr(url, "method=deezer.ping&"))
        return fixture_transport(&f->common, url, json, cookie, out, length, error, error_size);
    g_assert_cmpuint(f->seen, <, f->length);
    const PrivacyStep *step = &f->steps[f->seen++];
    g_assert_nonnull(strstr(url, step->body ? "method=user.setSettings&" : "method=deezer.getUserData&"));
    g_assert_cmpstr(json, ==, step->body ? step->body : "{}");
    g_assert_nonnull(cookie);
    g_assert_nonnull(strstr(cookie, "sid=synthetic-session; arl="));
    g_assert_nonnull(strstr(cookie, token));
    if (step->body) g_assert_nonnull(strstr(url, "api_token=fixture-form"));
    if (f->seen == f->cancel_after) g_cancellable_cancel(f->cancel);
    if (!step->reply) {
        g_strlcpy(error, "private-CANARY", error_size);
        return -1;
    }
    *out = (unsigned char *)g_strdup(step->reply);
    *length = strlen(step->reply);
    return 0;
}

static GeezerService *privacy_service(PrivacyFixture *f)
{
    GeezerService *s = new_fixture(&f->common, f->cancel);
    geezer_service_test_set_transport(s, privacy_transport, f);
    return s;
}

static void test_profile_privacy_roundtrip(void)
{
    const PrivacyStep steps[] = {
        {NULL, FORM_PROFILE("\"checkForm\":\"stale-form\",", PRIVACY_USER KID("false") "," SOCIAL("0"))},
        {NULL, PUBLIC_PROFILE}, {NULL, PRIVATE_PROFILE}, {NULL, PRIVATE_PROFILE},
        {NULL, PRIVACY_PROFILE(PRIVACY_USER KID("0") "," SOCIAL("true"))},
        {SET_SOCIAL("0"), "{\"results\":{\"changed\":1},\"error\":{}}"},
        {NULL, PRIVACY_PROFILE(PRIVACY_USER KID("true") "," SOCIAL("false"))},
        {NULL, PRIVATE_PROFILE}, {SET_SOCIAL("1"), PRIVACY_ACK},
        {NULL, FORM_PROFILE("", PRIVACY_USER KID("false") "," SOCIAL("true"))},
        /* A present payload is not proof: only the same-account readback confirms privacy. */
        {NULL, PUBLIC_PROFILE}, {SET_SOCIAL("0"), "{\"error\":[],\"results\":null}"}, {NULL, PRIVATE_PROFILE}
    };
    PrivacyFixture f = {.steps = steps, .length = G_N_ELEMENTS(steps)};
    GeezerService *s = privacy_service(&f);
    g_assert_true(geezer_service_authenticate(s, NULL, NULL));
    const struct { int requested, state, editable; } cases[] = {
        {-1, 0, 1}, {-1, 1, 1}, {1, 1, 1}, {1, 1, 0}, {0, 0, 0}, {1, 1, 1}
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        gboolean value = -1, editable = -1;
        g_autoptr(GError) error = NULL;
        g_assert_true(geezer_service_profile_privacy(s, "42", cases[i].requested, &value, &editable, &error));
        g_assert_no_error(error);
        g_assert_cmpint(value, ==, cases[i].state);
        g_assert_cmpint(editable, ==, cases[i].editable);
    }
    g_assert_cmpuint(f.seen, ==, f.length);
    geezer_service_free(s);
}

static void privacy_failure(const PrivacyStep *steps, guint length, guint cancel_after)
{
    g_autoptr(GCancellable) cancel = g_cancellable_new();
    PrivacyFixture f = {.steps = steps, .length = length, .cancel = cancel, .cancel_after = cancel_after};
    GeezerService *s = privacy_service(&f);
    gboolean value = -1, editable = -1;
    g_autoptr(GError) error = NULL;
    g_assert_false(geezer_service_profile_privacy(s, "42", 1, &value, &editable, &error));
    GIOErrorEnum code = cancel_after ? G_IO_ERROR_CANCELLED : G_IO_ERROR_FAILED;
    g_assert_error(error, G_IO_ERROR, (gint)code);
    g_assert_null(strstr(error->message, "private-CANARY"));
    g_assert_cmpint(value, ==, -1);
    g_assert_cmpint(editable, ==, -1);
    g_assert_cmpuint(f.seen, ==, length);
    g_assert_false(geezer_service_rebind(s, token, NULL, "42", NULL));
    geezer_service_free(s);
}

static void test_profile_privacy_read_only(void)
{
    const char *profiles[] = {
        PRIVACY_PROFILE(PRIVACY_USER SOCIAL("true")),
        PRIVACY_PROFILE(PRIVACY_USER KID("true") "," SOCIAL("true")),
        PRIVACY_PROFILE(PRIVACY_USER KID("1") "," SOCIAL("true")),
        PRIVACY_PROFILE(PRIVACY_USER KID("null") "," SOCIAL("true")),
        PRIVACY_PROFILE(PRIVACY_USER KID("\"0\"") "," SOCIAL("true")),
        PRIVACY_PROFILE(PRIVACY_USER KID("1e-999") "," SOCIAL("true")),
        PRIVACY_PROFILE(PRIVACY_USER KID("false,\"IS_KID\":true") "," SOCIAL("true")),
        FORM_PROFILE("", PRIVACY_USER KID("false") "," SOCIAL("true")),
        FORM_PROFILE("\"checkForm\":\"\",", PRIVACY_USER KID("false") "," SOCIAL("true")),
        FORM_PROFILE("\"checkForm\":true,", PRIVACY_USER KID("false") "," SOCIAL("true")),
        FORM_PROFILE("\"checkForm\":\"a\",\"checkForm\":\"b\",", PRIVACY_USER KID("false") "," SOCIAL("true"))
    };
    for (guint i = 0; i < G_N_ELEMENTS(profiles); ++i) {
        const PrivacyStep steps[] = {{NULL, profiles[i]}, {NULL, profiles[i]}, {NULL, profiles[i]}};
        PrivacyFixture f = {.steps = steps, .length = G_N_ELEMENTS(steps)};
        GeezerService *s = privacy_service(&f);
        gboolean value = -1, editable = -1;
        g_assert_true(geezer_service_profile_privacy(s, "42", -1, &value, &editable, NULL));
        g_assert_cmpint(value, ==, FALSE);
        g_assert_cmpint(editable, ==, FALSE);
        for (gint request = 0; request <= 1; ++request) {
            value = editable = -1;
            g_assert_false(geezer_service_profile_privacy(s, "42", request, &value, &editable, NULL));
            g_assert_cmpint(value, ==, -1);
            g_assert_cmpint(editable, ==, -1);
        }
        g_assert_cmpuint(f.seen, ==, f.length);
        geezer_service_free(s);
    }
}

static void test_profile_privacy_preflight(void)
{
    const char *bad[] = {
        NULL, "not JSON", "{}", "{\"error\":{\"private-CANARY\":1}}",
        PRIVACY_PROFILE(PRIVACY_USER KID("false")),
        PRIVACY_PROFILE(PRIVACY_USER KID("false") "," SOCIAL("null")),
        PRIVACY_PROFILE(PRIVACY_USER KID("false") "," SOCIAL("2")),
        PRIVACY_PROFILE(PRIVACY_USER KID("false") "," SOCIAL("\"1\"")),
        PRIVACY_PROFILE(PRIVACY_USER KID("false") "," SOCIAL("\"0\"")),
        PRIVACY_PROFILE(PRIVACY_USER KID("false") "," SOCIAL("1.00000000000000001")),
        PRIVACY_PROFILE(PRIVACY_USER KID("false") "," SOCIAL("1,\"social\":0")),
        PRIVACY_PROFILE(PRIVACY_USER KID("false") "," SOCIAL("false,\"social\":true")),
        PRIVACY_PROFILE("\"USER_ID\":43," KID("false") "," SOCIAL("1")),
        PRIVACY_PROFILE(PRIVACY_USER "\"id\":43," KID("false") "," SOCIAL("1")),
        PRIVACY_PROFILE(PRIVACY_USER "\"USER_ID\":43," KID("false") "," SOCIAL("1")),
        PRIVACY_PROFILE("\"USER_ID\":42.00000000000000001," KID("false") "," SOCIAL("1")),
        PRIVACY_PROFILE("\"USER_ID\":\"42\\u0000x\"," KID("false") "," SOCIAL("1"))
    };
    for (guint i = 0; i < G_N_ELEMENTS(bad); ++i) {
        PrivacyStep step = {NULL, bad[i]};
        privacy_failure(&step, 1, 0);
    }
    PrivacyFixture f = {0};
    GeezerService *s = privacy_service(&f);
    gboolean value = -1, editable = -1;
    const struct { const char *id; int request; } invalid[] = {{NULL, 1}, {"0", 1}, {"042", 1}, {"42", -2}, {"42", 2}};
    for (guint i = 0; i < G_N_ELEMENTS(invalid); ++i) {
        g_autoptr(GError) error = NULL;
        g_assert_false(geezer_service_profile_privacy(s, invalid[i].id, invalid[i].request, &value, &editable, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
    }
    gboolean *outputs[][2] = {{NULL, &editable}, {&value, NULL}, {&value, &value}};
    for (guint i = 0; i < G_N_ELEMENTS(outputs); ++i) {
        g_autoptr(GError) error = NULL;
        g_assert_false(geezer_service_profile_privacy(s, "42", -1, outputs[i][0], outputs[i][1], &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
    }
    g_assert_cmpint(value, ==, -1);
    g_assert_cmpint(editable, ==, -1);
    g_assert_cmpuint(f.common.calls, ==, 0);
    geezer_service_free(s);
}

static void test_profile_privacy_cached_account(void)
{
    const PrivacyStep steps[] = {{NULL, PUBLIC_PROFILE},
        {NULL, PRIVACY_PROFILE("\"USER_ID\":43," KID("false") "," SOCIAL("1"))},
        {NULL, PRIVACY_PROFILE(PRIVACY_USER KID("false"))}};
    PrivacyFixture f = {.steps = steps, .length = G_N_ELEMENTS(steps)};
    GeezerService *s = privacy_service(&f);
    g_assert_true(geezer_service_authenticate(s, NULL, NULL));
    const char *id = geezer_service_account_id(s);
    gboolean value = -1, editable = -1;
    g_assert_false(geezer_service_profile_privacy(s, id, 1, &value, &editable, NULL));
    g_assert_false(geezer_service_profile_privacy(s, id, -1, &value, &editable, NULL));
    g_assert_cmpint(editable, ==, -1);
    g_assert_cmpstr(id, ==, "42");
    g_assert_cmpint(value, ==, -1);
    g_assert_cmpuint(f.seen, ==, f.length);
    geezer_service_free(s);
}

static void test_profile_privacy_unconfirmed(void)
{
    PrivacyStep steps[] = {{NULL, PUBLIC_PROFILE}, {SET_SOCIAL("0"), PRIVACY_ACK}, {NULL, NULL}};
    const char *readbacks[] = {PUBLIC_PROFILE, NULL, PRIVACY_PROFILE(PRIVACY_USER KID("false")),
        PRIVACY_PROFILE("\"USER_ID\":43," KID("false") "," SOCIAL("0"))};
    for (guint i = 0; i < G_N_ELEMENTS(readbacks); ++i) {
        steps[2].reply = readbacks[i];
        privacy_failure(steps, 3, 0);
    }
    const char *bad_acks[] = {NULL, "not JSON", "{}", "{\"results\":true}",
        "{\"error\":[],\"results\":true,\"results\":false}", "{\"error\":{\"private-CANARY\":1},\"results\":true}"};
    for (guint i = 0; i < G_N_ELEMENTS(bad_acks); ++i) {
        steps[1].reply = bad_acks[i];
        privacy_failure(steps, 2, 0);
    }
}

static void test_profile_privacy_cancellation(void)
{
    const PrivacyStep steps[] = {{NULL, PUBLIC_PROFILE}, {SET_SOCIAL("0"), PRIVACY_ACK}, {NULL, PRIVATE_PROFILE}};
    for (guint i = 1; i <= G_N_ELEMENTS(steps); ++i) privacy_failure(steps, i, i);
}

static void test_profile_picture(void)
{
    const gchar *pictures[] = {
        "\"abcdef0123456789abcdef0123456789\"", "null", "42", "\"\"",
        "\"short\"", "\"abcdef0123456789abcdef012345678x\"",
        "\"https://example.org/private-photo\""
    };
    for (guint i = 0; i < G_N_ELEMENTS(pictures); ++i) {
        Fixture fixture = {.profile_picture_json = pictures[i]};
        GeezerService *service = new_fixture(&fixture, NULL);
        GError *error = NULL;
        g_assert_null(geezer_service_account_art_uri(service));
        g_assert_true(geezer_service_authenticate(service, NULL, &error));
        g_assert_no_error(error);
        if (!i)
            g_assert_cmpstr(geezer_service_account_art_uri(service), ==,
                "https://e-cdn-images.dzcdn.net/images/user/abcdef0123456789abcdef0123456789/64x64-000000-80-0-0.jpg");
        else g_assert_null(geezer_service_account_art_uri(service));
        g_assert_cmpuint(fixture.calls, ==, 2); /* Auth already supplies the photo. */
        geezer_service_free(service);
    }
    Fixture rejected = {.reject_auth = TRUE, .profile_picture_json = pictures[0]};
    GeezerService *service = new_fixture(&rejected, NULL);
    GError *error = NULL;
    g_assert_false(geezer_service_authenticate(service, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_clear_error(&error);
    g_assert_null(geezer_service_account_art_uri(service));
    geezer_service_free(service);
}

static void test_cover_identity(void)
{
    const gchar *id = "ABCDEF0123456789abcdef0123456789";
    const gchar *prefixes[] = {"https://cdns-images.dzcdn.net/images/cover/",
        "https://example.invalid/images/cover/", "https://cdn-images.dzcdn.net/images/artist/",
        "https://user@cdn-images.dzcdn.net/images/cover/"};
    gchar buffer[33];
    for (guint i = 0; i < G_N_ELEMENTS(prefixes); ++i) {
        g_autofree gchar *url = g_strconcat(prefixes[i], id, "/small.jpg?ignored=1", NULL);
        g_assert_cmpstr(geezer_service_cover_id(url, buffer), ==, i == 0 ? id : NULL);
    }
    g_assert_null(geezer_service_cover_uri("not-an-image-id"));
    g_autofree gchar *url = geezer_service_cover_uri(id);
    g_assert_cmpstr(geezer_service_cover_id(url, buffer), ==, id);
}

static void assert_album_detail(const gchar *actual, const gchar *iso, const gchar *extra)
{
    gchar *date = geezer_release_date_label(iso);
    if (iso) {
        gchar *year = g_strndup(iso, 4);
        g_assert_nonnull(strstr(actual, year));
        g_free(year);
    }
    gchar *expected = date && extra ? g_strconcat(date, " · ", extra, NULL) : g_strdup(date ? date : extra);
    g_assert_cmpstr(actual, ==, expected ? expected : "");
    g_free(expected);
    g_free(date);
}

static void test_search_and_metadata(void)
{
    Fixture fixture = {0};
    GeezerService *service = new_fixture(&fixture, NULL);
    GeezerListing listing = {0};
    GError *error = NULL;
    g_assert_true(geezer_service_browse(service, "/search/track?q=caf%C3%A9+music", 0, 2, &listing, &error));
    g_assert_no_error(error);
    g_assert_cmpstr(fixture.last_query, ==, "café music");
    g_assert_cmpuint(listing.length, ==, 2);
    g_assert_true(listing.playable);
    g_assert_true(listing.has_more);
    g_assert_cmpstr(listing.entries[0].path, ==, "/track/1000");
    g_assert_cmpstr(listing.entries[0].subtitle, ==, "Fixture artist");
    g_assert_cmpstr(listing.entries[0].album, ==, "Fixture album");
    g_assert_cmpint(listing.entries[0].kind, ==, GEEZER_ENTITY_TRACK);
    g_assert_cmpstr(listing.entries[0].play_path, ==, "/track/1000");
    g_assert_cmpstr(listing.entries[0].artist_path, ==, "/artist/77");
    g_assert_cmpstr(listing.entries[0].album_path, ==, "/album/88");
    g_assert_cmpstr(listing.entries[0].release_date, ==, "2026-01-02");
    geezer_listing_clear(&listing);
    g_assert_true(geezer_service_browse(service, "/search/album?q=test", 0, 20, &listing, &error));
    g_assert_false(listing.playable);
    g_assert_cmpstr(listing.entries[0].path, ==, "/album/88");
    assert_album_detail(listing.entries[0].detail, "2026-01-02", NULL);
    g_assert_cmpstr(listing.entries[0].release_date, ==, "2026-01-02");
    geezer_listing_clear(&listing);
    g_assert_true(geezer_service_browse(service, "/search/artist?q=test", 0, 20, &listing, &error));
    g_assert_cmpstr(listing.entries[0].path, ==, "/artist/77");
    g_assert_cmpstr(listing.entries[0].play_path, ==, "/artist/77/top");
    g_assert_null(listing.entries[0].release_date);
    geezer_listing_clear(&listing);
    g_assert_true(geezer_service_browse(service, "/artist/77", 0, 20, &listing, &error));
    g_assert_cmpuint(listing.length, ==, 10);
    g_assert_cmpuint(listing.releases_length, ==, 12);
    g_assert_true(listing.releases_has_more);
    g_assert_false(listing.releases_failed);
    g_assert_cmpint(listing.release_order, ==, GEEZER_RELEASE_ORDER_RANK);
    g_assert_nonnull(listing.release_cursor);
    g_assert_cmpstr(listing.play_path, ==, "/artist/77/top");
    g_assert_cmpstr(listing.entries[0].release_date, ==, "2026-01-02");
    g_assert_null(listing.releases[0].release_date);
    g_assert_cmpstr(listing.releases[1].release_date, ==, "2026-01-02");
    geezer_listing_clear(&listing);
    geezer_service_free(service);
    g_free(fixture.last_query);
}

typedef struct {
    Fixture common;
    const gchar *object, *output;
    guint search_requests, profile_requests, track_requests;
} DateFixture;

static int date_transport(void *userdata, const char *url, const char *json,
                          const char *cookie, unsigned char **out, size_t *length,
                          char *error, size_t error_size)
{
    DateFixture *fixture = userdata;
    gboolean search = strstr(url, "method=search.music") != NULL;
    gboolean albums = strstr(url, "method=deezer.pageProfile") != NULL;
    if (search) ++fixture->search_requests;
    else if (albums) ++fixture->profile_requests;
    else if (strstr(url, "method=song.getListData&")) ++fixture->track_requests;
    else return fixture_transport(&fixture->common, url, json, cookie, out, length, error, error_size);
    if (search || albums) {
        cJSON *body = geezer_json_parse(json);
        g_assert_nonnull(body);
        g_assert_cmpstr(cJSON_GetObjectItemCaseSensitive(body, albums ? "tab" : "output")->valuestring,
                        ==, albums ? "albums" : fixture->output);
        cJSON_Delete(body);
    }
    gchar *reply = g_strdup_printf(albums ?
        "{\"results\":{\"TAB\":{\"albums\":{\"total\":1,\"data\":[%s]}}}}" :
        "{\"results\":{\"total\":1,\"data\":[%s]}}", fixture->object);
    *out = (unsigned char *)reply;
    *length = strlen(reply);
    return 0;
}

static void test_track_album_metadata(void)
{
    const struct { const gchar *metadata, *album, *path; } cases[] = {
        {"\"ALB_TITLE\":\"Private title\",\"ALB_ID\":88", "Private title", "/album/88"},
        {"\"album\":{\"title\":\"Public title\",\"id\":89}", "Public title", "/album/89"},
        {"\"ALB_TITLE\":\"\",\"album\":{\"title\":\"Fallback title\",\"id\":89}", "Fallback title", "/album/89"},
        {"\"ALB_TITLE\":null,\"album\":{\"title\":\"Fallback title\"}", "Fallback title", NULL},
        {"\"ALB_TITLE\":\"Name without identity\"", "Name without identity", NULL},
        {"\"ALB_ID\":88", NULL, "/album/88"},
        {"\"ALB_ID\":88,\"album\":{\"id\":\"00088\",\"title\":\"Same album\"}", "Same album", "/album/88"},
        {"\"ALB_ID\":88,\"album\":{\"id\":89,\"title\":\"Other album\",\"cover_medium\":"
         "\"https://e-cdn-images.dzcdn.net/images/cover/abcdef0123456789abcdef0123456789/128.jpg\"}", NULL, "/album/88"},
        {"\"ALB_TITLE\":42,\"album\":{\"title\":{}}", NULL, NULL},
        {"\"ALB_TITLE\":\"\",\"album\":{}", NULL, NULL}
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        gchar *object = g_strdup_printf("{\"SNG_ID\":1000,\"SNG_TITLE\":\"A track\","
                                       "\"ART_NAME\":\"An artist\",%s}", cases[i].metadata);
        DateFixture fixture = {.object=object, .output="TRACK"};
        GeezerService *service = geezer_service_new(token, "MP3_128", "42", NULL);
        geezer_service_test_set_transport(service, date_transport, &fixture);
        const gchar *paths[] = {"/search/track?q=test", "/track/1000"};
        for (guint p = 0; p < G_N_ELEMENTS(paths); ++p) {
            GeezerListing listing = {0};
            GError *error = NULL;
            g_assert_true(geezer_service_browse(service, paths[p], 0, 10, &listing, &error));
            g_assert_no_error(error);
            g_assert_cmpuint(listing.length, ==, 1);
            g_assert_cmpstr(listing.entries[0].subtitle, ==, "An artist");
            g_assert_cmpstr(listing.entries[0].album, ==, cases[i].album);
            g_assert_cmpstr(listing.entries[0].album_path, ==, cases[i].path);
            g_assert_cmpstr(listing.entries[0].art_uri, ==, "");
            g_assert_cmpuint(fixture.search_requests, ==, 1);
            g_assert_cmpuint(fixture.track_requests, ==, p);
            geezer_listing_clear(&listing);
        }
        GError *error = NULL;
        GPtrArray *tracks = geezer_service_collect(service, "/track/1000", &error);
        g_assert_no_error(error);
        g_assert_nonnull(tracks);
        g_assert_cmpuint(tracks->len, ==, 1);
        GeezerTrack *track = g_ptr_array_index(tracks, 0);
        g_assert_cmpstr(track->album, ==, cases[i].album ? cases[i].album : "");
        g_assert_cmpstr(track->album_path, ==, cases[i].path);
        g_ptr_array_unref(tracks);
        /* Only the direct browse and collection need song.getListData. */
        g_assert_cmpuint(fixture.track_requests, ==, 2);
        g_assert_cmpuint(fixture.search_requests, ==, 1);
        g_assert_cmpuint(fixture.profile_requests, ==, 0);
        g_assert_cmpuint(fixture.common.calls, ==, 2);
        geezer_service_free(service);
        g_free(object);
    }
}

static void test_track_list_identity(void)
{
    const gchar *id = "12345678901234567890123456789012";
    g_autofree gchar *expected = g_strconcat("/track/", id, NULL);
    g_autofree gchar *path = g_strdup_printf("/track/17,%s,17", id);
    g_autofree gchar *body = g_strdup_printf("{\"sng_ids\":[17,%s,17]}", id);
    g_autofree gchar *rows = g_strdup_printf("{\"SNG_ID\":17},{\"SNG_ID\":\"%s\",\"AVAILABLE\":false,"
        "\"ART_NAME\":\"Artist Eight\",\"ARTISTS\":[{\"ART_ID\":7}]},{\"SNG_ID\":17}", id);
    Fixture fixture = {.track_object = rows, .expected_track_body = body};
    GeezerService *service = new_fixture(&fixture, NULL);
    GeezerListing listing = {0};
    g_autoptr(GError) error = NULL;
    g_assert_true(geezer_service_browse(service, path, 1, 1, &listing, &error));
    g_assert_cmpuint(listing.length, ==, 1);
    g_assert_true(listing.has_more);
    g_assert_cmpstr(listing.entries[0].path, ==, expected);
    g_assert_true(listing.entries[0].unavailable);
    g_assert_cmpstr(listing.entries[0].subtitle, ==, "Artist Eight");
    g_assert_null(listing.entries[0].artist_path);
    geezer_listing_clear(&listing);
    g_autoptr(GPtrArray) tracks = geezer_service_collect(service, path, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(tracks->len, ==, 3);
    g_assert_true(tracks->pdata[0] != tracks->pdata[2]);
    for (guint i = 0; i < tracks->len; ++i) {
        GeezerTrack *track = tracks->pdata[i];
        g_assert_cmpstr(track->id, ==, i == 1 ? id : "17");
        g_assert_cmpint(track->unavailable, ==, i == 1);
        g_assert_null(track->artist_path);
    }
    g_autofree gchar *conflict = g_strdup_printf("{\"SNG_ID\":17},{\"SNG_ID\":\"%s\",\"id\":17},{\"SNG_ID\":17}", id);
    g_autofree gchar *rounded = g_strdup_printf("{\"SNG_ID\":17},{\"SNG_ID\":\"%s\"},{\"SNG_ID\":17,\"id\":17.00000000000000001}", id);
    const char *bad[] = {conflict, rounded, "{\"SNG_ID\":17},{\"SNG_ID\":17.25},{\"SNG_ID\":17}"};
    for (guint i = 0; i < G_N_ELEMENTS(bad); ++i) {
        fixture.track_object = bad[i];
        g_assert_false(geezer_service_browse(service, path, 0, 1, &listing, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        g_assert_null(listing.entries);
        g_clear_error(&error);
    }
    g_assert_null(geezer_service_collect(service, "/track/123456789012345678901234567890123", &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    geezer_service_free(service);
}

static void test_single_track_identity(void)
{
    const gchar *bad[] = {
        "{\"results\":{\"data\":[{\"SNG_ID\":18}]}}",
        "{\"results\":{\"data\":[]}}",
        "{\"results\":{\"data\":[{\"id\":17,\"FALLBACK\":{\"SNG_ID\":17}}]}}",
        "{\"results\":{\"data\":[{\"SNG_ID\":18,\"FALLBACK\":{\"SNG_ID\":17}}]}}",
        "{\"results\":{\"data\":[{\"SNG_ID\":17},{\"SNG_ID\":18}]}}",
        "{\"results\":{\"data\":[{\"SNG_ID\":17},{\"SNG_ID\":17}]}}",
        "{\"results\":{\"data\":[{\"SNG_ID\":17,\"id\":18}]}}",
        "{\"results\":{\"data\":[{\"SNG_ID\":17,\"SNG_ID\":17}]}}",
        "{\"results\":{\"data\":[{\"SNG_ID\":17,\"id\":17,\"id\":18}]}}",
        "{\"results\":{\"data\":[{\"SNG_ID\":17.00000000000000001}]}}",
        "{\"results\":{\"data\":[{\"SNG_ID\":\"17\\u00008\"}]}}",
        "{\"results\":{\"data\":[{\"SNG_ID\\u0000other\":17}]}}",
        "{\"results\":{\"data\":[{\"SNG_ID\":17,\"id\":\"17\\u00008\"}]}}",
        "{\"results\":{\"data\":[{\"VERSION\":\"Live\\u0000X\",\"SNG_ID\":17.00000000000000001}]}}",
        "{\"results\":{\"data\":[{\"SNG_ID\":17}],\"data\":[]}}",
        "{\"results\":{\"data\":[{\"SNG_ID\":17}]},\"results\":{}}"
    };
    Fixture f = {.expected_track_body = "{\"sng_ids\":[17]}"};
    GeezerService *service = new_fixture(&f, NULL);
    for (guint i = 0; i < G_N_ELEMENTS(bad); ++i) {
        f.track_reply = bad[i];
        g_autoptr(GError) error = NULL;
        GeezerListing listing = {0};
        g_assert_false(geezer_service_browse(service, "/track/17", 0, 1, &listing, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        g_assert_null(listing.entries);
        g_clear_error(&error);
        g_assert_null(geezer_service_collect(service, "/track/17", &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        g_clear_error(&error);
        const gchar *ids[] = {"17", "17"};
        g_assert_null(geezer_service_collect_tracks(service, ids, G_N_ELEMENTS(ids), &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    }
    geezer_service_free(service);
}

static void test_single_track_resolve(void)
{
    const gchar *bad[] = {
        "{\"SNG_ID\":18,\"TRACK_TOKEN\":\"other\"}",
        "{\"SNG_ID\":17,\"TRACK_TOKEN\":\"first\"},{\"SNG_ID\":18}",
        "{\"SNG_ID\":17,\"id\":18,\"TRACK_TOKEN\":\"conflict\"}",
        "{\"SNG_ID\":17.00000000000000001,\"TRACK_TOKEN\":\"rounded\"}",
        "{\"SNG_ID\":\"17\\u00008\",\"TRACK_TOKEN\":\"truncated\"}",
        "{\"FALLBACK\":{\"SNG_ID\":17,\"TRACK_TOKEN\":\"nested\"}}"
    };
    Fixture f = {.expected_track_body = "{\"sng_ids\":[17]}"};
    GeezerService *service = new_fixture(&f, NULL);
    GeezerTrack track = {.id = g_strdup("17"), .title = g_strdup("Original")};
    for (guint i = 0; i < G_N_ELEMENTS(bad); ++i) {
        f.track_object = bad[i];
        g_autoptr(GError) error = NULL;
        g_autofree gchar *key = NULL;
        g_assert_false(geezer_service_resolve(service, &track, &key, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        g_assert_null(key);
        g_assert_cmpstr(track.id, ==, "17");
        g_assert_cmpstr(track.title, ==, "Original");
        g_assert_false(track.recording_verified);
        g_assert_cmpuint(f.media_requests, ==, 0);
    }
    f.track_object = "{\"SNG_ID\":\"17\",\"id\":17,\"TRACK_TOKEN\":\"original\",\"GAIN\":-8,"
                     "\"FALLBACK\":{\"SNG_ID\":91,\"TRACK_TOKEN\":\"synthetic-fallback-token\",\"GAIN\":-12,\"VERSION\":\"Live\"}}";
    f.fallback_track = TRUE;
    g_autoptr(GPtrArray) tracks = geezer_service_collect(service, "/track/00017", NULL);
    g_assert_nonnull(tracks);
    g_assert_cmpuint(tracks->len, ==, 1);
    g_assert_cmpstr(((GeezerTrack *)tracks->pdata[0])->id, ==, "17");
    g_assert_true(geezer_service_resolve(service, &track, NULL, NULL));
    g_assert_cmpstr(track.id, ==, "91");
    g_assert_true(track.recording_verified);
    g_assert_cmpfloat(track.normalise_db, ==, -3);
    g_assert_cmpstr(track.version, ==, "Live");
    g_assert_cmpuint(f.media_requests, ==, 1);
    geezer_track_clear(&track);
    geezer_service_free(service);
}

static void test_queue_track_batch(void)
{
    const gchar *ids[] = {"17", "12345678901234567890123456789012", "17"};
    Fixture f = {.expected_track_body = "{\"sng_ids\":[17,12345678901234567890123456789012]}",
        .track_object = "{\"SNG_ID\":\"12345678901234567890123456789012\",\"AVAILABLE\":false},"
                        "{\"SNG_ID\":17,\"id\":\"17\",\"SNG_TITLE\":\"First\"}"};
    GeezerService *service = new_fixture(&f, NULL);
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) tracks = geezer_service_collect_tracks(service, ids, G_N_ELEMENTS(ids), &error);
    g_assert_no_error(error);
    g_assert_cmpuint(tracks->len, ==, G_N_ELEMENTS(ids));
    for (guint i = 0; i < tracks->len; ++i) {
        GeezerTrack *track = tracks->pdata[i];
        g_assert_cmpstr(track->id, ==, ids[i]);
        g_assert_cmpint(track->unavailable, ==, i == 1);
    }
    g_assert_true(tracks->pdata[0] != tracks->pdata[2]);
    g_ptr_array_remove_index(tracks, 0);
    g_assert_cmpstr(((GeezerTrack *)tracks->pdata[1])->title, ==, "First");
    const gchar *bad[] = {"{\"SNG_ID\":17}", "{\"SNG_ID\":17},{\"SNG_ID\":17}",
        "{\"SNG_ID\":17},{\"SNG_ID\":18}",
        "{\"SNG_ID\":17},{\"SNG_ID\":\"12345678901234567890123456789012\"},{\"SNG_ID\":18}",
        "{\"SNG_ID\":17,\"id\":18},{\"SNG_ID\":\"12345678901234567890123456789012\"}",
        "{\"SNG_ID\":17,\"id\":17,\"id\":17},{\"SNG_ID\":\"12345678901234567890123456789012\"}",
        "{\"SNG_ID\":17.00000000000000001},{\"SNG_ID\":\"12345678901234567890123456789012\"}"};
    for (guint i = 0; i < G_N_ELEMENTS(bad); ++i) {
        f.track_object = bad[i];
        g_assert_null(geezer_service_collect_tracks(service, ids, G_N_ELEMENTS(ids), &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        g_clear_error(&error);
    }
    geezer_service_free(service);
}

static void test_album_track_identity(void)
{
    g_autoptr(GCancellable) cancel = g_cancellable_new();
    Fixture f = {.album_tracks_json = "{\"results\":{\"data\":[{\"SNG_ID\":9},{\"SNG_ID\":17.25}]}}"};
    GeezerService *service = new_fixture(&f, cancel);
    GeezerListing page = {0};
    g_autoptr(GError) error = NULL;
    g_assert_false(geezer_service_browse(service, "/album/88", 0, 2, &page, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_assert_null(page.entries);
    g_clear_error(&error);
    g_assert_null(geezer_service_collect(service, "/album/88", &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_assert_cmpuint(f.header_requests, ==, 0);
    g_clear_error(&error);

    f.album_tracks_json = "{\"results\":{\"data\":[{\"SNG_ID\":17,\"ART_ID\":7,"
        "\"artist\":{\"id\":8,\"name\":\"Artist Eight\"}},{\"SNG_ID\":17,\"AVAILABLE\":true}]}}";
    f.album_header_json = "{\"id\":88,\"ORIGINAL_RELEASE_DATE\":\"2001-01-01\","
        "\"tracks\":{\"data\":[{\"id\":17,\"readable\":false}]}}";
    g_assert_true(geezer_service_browse(service, "/album/88", 0, 2, &page, &error));
    g_assert_cmpstr(page.entries[0].subtitle, ==, "Artist Eight");
    g_assert_cmpstr(page.entries[0].artist_path, ==, "/artist/8");
    geezer_listing_clear(&page);
    g_autoptr(GPtrArray) tracks = geezer_service_collect(service, "/album/88", &error);
    g_assert_no_error(error);
    g_assert_cmpuint(tracks->len, ==, 2);
    GeezerTrack *first = tracks->pdata[0], *second = tracks->pdata[1];
    g_assert_cmpstr(first->artist, ==, "Artist Eight");
    g_assert_cmpstr(first->artist_path, ==, "/artist/8");
    g_assert_cmpstr(first->album_path, ==, "/album/88");
    g_assert_true(first->unavailable);
    g_assert_false(second->unavailable);
    f.cancel_header = cancel;
    g_assert_null(geezer_service_collect(service, "/album/88", &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    geezer_service_free(service);
}

static void test_release_dates(void)
{
    const struct {
        const gchar *kind, *output, *identity, *dates, *expected;
    } cases[] = {
        {"track", "TRACK", "\"SNG_ID\":1000,\"SNG_TITLE\":\"Original track\"",
         "\"ORIGINAL_RELEASE_DATE\":\"1966-05-16\",\"PHYSICAL_RELEASE_DATE\":\"2017-01-01\",\"DIGITAL_RELEASE_DATE\":\"2018-01-01\",\"release_date\":\"2016-01-01\"", "1966-05-16"},
        {"album", "ALBUM", "\"ALB_ID\":88,\"ALB_TITLE\":\"Original album fixture\"",
         "\"ORIGINAL_RELEASE_DATE\":\"1966-05-16\",\"PHYSICAL_RELEASE_DATE\":\"2017-01-01\",\"DIGITAL_RELEASE_DATE\":\"2018-01-01\",\"release_date\":\"2016-01-01\"", "1966-05-16"},
        {"album", "ALBUM", "\"ALB_ID\":88,\"ALB_TITLE\":\"Invalid original date\"",
         "\"ORIGINAL_RELEASE_DATE\":\"1966-02-29\",\"PHYSICAL_RELEASE_DATE\":\"2017-01-01\"", "2017-01-01"},
        {"album", "ALBUM", "\"ALB_ID\":88,\"ALB_TITLE\":\"Incomplete original date\"",
         "\"ORIGINAL_RELEASE_DATE\":\"1966\",\"DIGITAL_RELEASE_DATE\":\"2017-01-01\"", "2017-01-01"},
        {"album", "ALBUM", "\"ALB_ID\":88,\"ALB_TITLE\":\"Numeric original date\"",
         "\"ORIGINAL_RELEASE_DATE\":19660516,\"release_date\":\"2017-01-01\"", "2017-01-01"},
        {"track", "TRACK", "\"SNG_ID\":1000,\"SNG_TITLE\":\"Dated track\",\"ART_NAME\":\"Fixture artist\"",
         "\"PHYSICAL_RELEASE_DATE\":\"2024-01-02\",\"DIGITAL_RELEASE_DATE\":\"2023-12-01\",\"release_date\":\"2020-01-01\"", "2024-01-02"},
        {"track", "TRACK", "\"SNG_ID\":1000,\"SNG_TITLE\":\"Digital track\",\"ART_NAME\":\"Fixture artist\"",
         "\"PHYSICAL_RELEASE_DATE\":\"0000-00-00\",\"DIGITAL_RELEASE_DATE\":\"2025-03-04\"", "2025-03-04"},
        {"track", "TRACK", "\"SNG_ID\":1000,\"SNG_TITLE\":\"Public date track\",\"ART_NAME\":\"Fixture artist\"",
         "\"PHYSICAL_RELEASE_DATE\":\"2023-02-29\",\"DIGITAL_RELEASE_DATE\":null,\"release_date\":\"2000-02-29\"", "2000-02-29"},
        {"album", "ALBUM", "\"ALB_ID\":88,\"ALB_TITLE\":\"Digital album\",\"ART_NAME\":\"Fixture artist\"",
         "\"PHYSICAL_RELEASE_DATE\":\"0000-00-00\",\"DIGITAL_RELEASE_DATE\":\"2025-03-04\"", "2025-03-04"},
        {"album", "ALBUM", "\"id\":88,\"title\":\"Public album\",\"artist\":{\"id\":77,\"name\":\"Fixture artist\"}",
         "\"release_date\":\"2024-02-29\"", "2024-02-29"},
        {"album", "ALBUM", "\"ALB_ID\":88,\"ALB_TITLE\":\"Bad date album\"",
         "\"PHYSICAL_RELEASE_DATE\":\"2024-13-01\",\"DIGITAL_RELEASE_DATE\":\"2024-02\",\"release_date\":\"2024-02-29T00:00:00Z\"", NULL},
        {"track", "TRACK", "\"SNG_ID\":1000,\"SNG_TITLE\":\"No date track\"", "", NULL},
        {"track", "TRACK", "\"SNG_ID\":1000,\"SNG_TITLE\":\"Invalid date track\"",
         "\"PHYSICAL_RELEASE_DATE\":20240102,\"DIGITAL_RELEASE_DATE\":\"1900-02-29\"", NULL},
        {"artist", "ARTIST", "\"ART_ID\":77,\"ART_NAME\":\"An artist\"",
         "\"release_date\":\"2024-01-02\"", NULL},
        {"playlist", "PLAYLIST", "\"PLAYLIST_ID\":1,\"TITLE\":\"A playlist\"",
         "\"release_date\":\"2024-01-02\"", NULL}
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        gchar *object = g_strdup_printf("{%s%s%s}", cases[i].identity,
            *cases[i].dates ? "," : "", cases[i].dates);
        DateFixture fixture = {.common.anonymous_auth_json = "{\"jwt\":\"\"}",
                               .object=object, .output=cases[i].output};
        GeezerService *service = geezer_service_new(token, "MP3_128", "42", NULL);
        geezer_service_test_set_transport(service, date_transport, &fixture);
        gchar *path = g_strdup_printf("/search/%s?q=date", cases[i].kind);
        GeezerListing listing = {0};
        GError *error = NULL;
        g_assert_true(geezer_service_browse(service, path, 0, 1, &listing, &error));
        g_assert_no_error(error);
        g_assert_cmpuint(listing.length, ==, 1);
        g_assert_cmpstr(listing.entries[0].release_date, ==, cases[i].expected);
        gboolean album = !strcmp(cases[i].kind, "album");
        gboolean track = !strcmp(cases[i].kind, "track");
        if (album) {
            assert_album_detail(listing.entries[0].detail, cases[i].expected, NULL);
            geezer_listing_clear(&listing);
            g_assert_true(geezer_service_browse(service, "/albums", 0, 1, &listing, &error));
            g_assert_no_error(error);
            g_assert_cmpuint(listing.length, ==, 1);
            g_assert_cmpstr(listing.entries[0].release_date, ==, cases[i].expected);
            assert_album_detail(listing.entries[0].detail, cases[i].expected, NULL);
        }
        geezer_listing_clear(&listing);
        if (track) {
            g_assert_true(geezer_service_browse(service, "/track/1000", 0, 1, &listing, &error));
            g_assert_no_error(error);
            g_assert_cmpuint(listing.length, ==, 1);
            g_assert_cmpstr(listing.entries[0].release_date, ==, cases[i].expected);
            geezer_listing_clear(&listing);
        }
        g_assert_cmpuint(fixture.search_requests, ==, 1);
        g_assert_cmpuint(fixture.profile_requests, ==, album ? 1 : 0);
        g_assert_cmpuint(fixture.track_requests, ==, track ? 1 : 0);
        g_assert_cmpuint(fixture.common.calls, ==, album ? 3 : 2);
        g_assert_cmpuint(fixture.common.anonymous_requests, ==, album ? 1 : 0);
        g_assert_cmpuint(fixture.common.album_date_requests, ==, 0);
        geezer_service_free(service);
        g_free(path);
        g_free(object);
    }
}

typedef struct {
    Fixture common;
    cJSON *profile, *requested_ids;
    const gchar *auth_json, *batch_json, *tab, *pagination;
    guint profile_requests, auth_requests, batch_requests;
    gsize last_offset, last_limit;
    gboolean overdeliver, ignore_offset, auth_error, batch_error;
    GCancellable *cancel;
    guint cancel_at;
    gulong auth_delay_us;
} SavedDatesFixture;

static cJSON *saved_date_profile(guint count)
{
    /* Synthetic saved-profile rows, not a captured account response. A valid
     * but wrong ORIGINAL date proves that richer catalogue metadata wins. */
    cJSON *array = cJSON_CreateArray();
    for (guint i = 0; i < count; ++i) {
        cJSON *album = cJSON_CreateObject();
        gchar *id = g_strdup_printf("%u", 1400030 + i);
        gchar *title = g_strdup_printf("Synthetic album %s", id);
        cJSON_AddStringToObject(album, "ALB_ID", id);
        cJSON_AddStringToObject(album, "ALB_TITLE", title);
        cJSON_AddStringToObject(album, "ART_NAME", "Fixture artist");
        cJSON_AddNumberToObject(album, "ART_ID", 77);
        cJSON_AddStringToObject(album, "ALB_PICTURE", "abcdef0123456789abcdef0123456789");
        cJSON_AddNumberToObject(album, "NB_SONG", 14);
        cJSON_AddNumberToObject(album, "TYPE", 1);
        cJSON_AddStringToObject(album, "ORIGINAL_RELEASE_DATE", "2017-01-01");
        cJSON_AddStringToObject(album, "PHYSICAL_RELEASE_DATE", "2017-01-01");
        cJSON_AddStringToObject(album, "DIGITAL_RELEASE_DATE", "2018-01-01");
        cJSON_AddStringToObject(album, "DATE_ADD", "2026-12-01");
        cJSON_AddItemToArray(array, album);
        g_free(id); g_free(title);
    }
    return array;
}

static int saved_dates_transport(void *userdata, const char *url, const char *json,
                                 const char *cookie, unsigned char **out, size_t *length,
                                 char *error, size_t error_size)
{
    SavedDatesFixture *fixture = userdata;
    gchar *reply = NULL;
    guint phase = 0;
    if (strstr(url, "method=deezer.pageProfile")) {
        cJSON *body = geezer_json_parse(json);
        g_assert_nonnull(body);
        const cJSON *tab = cJSON_GetObjectItemCaseSensitive(body, "tab");
        g_assert_true(cJSON_IsString(tab));
        const gchar *requested_tab = fixture->tab ? fixture->tab : "albums";
                if (strcmp(tab->valuestring, requested_tab)) {
            cJSON_Delete(body);
            return fixture_transport(&fixture->common, url, json, cookie, out, length,
                                     error, error_size);
        }
        g_assert_nonnull(cookie);
        g_assert_nonnull(strstr(cookie, token));
        ++fixture->profile_requests;
        fixture->last_offset = json_number(body, "start");
        fixture->last_limit = json_number(body, "nb");
        cJSON_Delete(body);
        cJSON *document = cJSON_CreateObject();
        cJSON *results = cJSON_AddObjectToObject(document, "results");
        cJSON *tabs = cJSON_AddObjectToObject(results, "TAB");
        cJSON *section = fixture->pagination ? geezer_json_parse(fixture->pagination) : cJSON_CreateObject();
        g_assert_true(cJSON_AddItemToObject(tabs, requested_tab, section));
        cJSON *data = cJSON_AddArrayToObject(section, "data");
        gsize total = (gsize)cJSON_GetArraySize(fixture->profile);
        if (!fixture->pagination) cJSON_AddNumberToObject(section, "total", (double)total);
        gsize start = fixture->ignore_offset ? 0 : fixture->last_offset;
        for (gsize i = start; i < total &&
             (fixture->overdeliver || i < start + fixture->last_limit); ++i)
            cJSON_AddItemToArray(data, cJSON_Duplicate(cJSON_GetArrayItem(fixture->profile, (int)i), TRUE));
        reply = geezer_json_print(document);
        cJSON_Delete(document);
        phase = 1;
    } else if (!strcmp(url, anonymous_auth_url)) {
        g_assert_null(json);
        g_assert_null(cookie);
        ++fixture->auth_requests;
        if (fixture->auth_delay_us) g_usleep(fixture->auth_delay_us);
        phase = 2;
        if (!fixture->auth_error)
            reply = g_strdup(fixture->auth_json ? fixture->auth_json : "{\"jwt\":\"header.payload.signature\"}");
    } else if (!strcmp(url, catalogue_url)) {
        g_assert_null(cookie);
        g_assert_nonnull(json);
        ++fixture->batch_requests;
        cJSON *body = geezer_json_parse(json);
        g_assert_nonnull(body);
        const cJSON *query = cJSON_GetObjectItemCaseSensitive(body, "query");
        g_assert_true(cJSON_IsString(query));
        g_assert_cmpstr(query->valuestring, ==,
            "query GeezerAlbumDates($ids:[String!]!){albumsByIds(ids:$ids){id releaseDate}}");
        const cJSON *variables = cJSON_GetObjectItemCaseSensitive(body, "variables");
        const cJSON *ids = cJSON_GetObjectItemCaseSensitive(variables, "ids");
        g_assert_true(cJSON_IsArray(ids));
        g_assert_cmpint(cJSON_GetArraySize(body), ==, 2);
        g_assert_cmpint(cJSON_GetArraySize(variables), ==, 1);
        g_assert_cmpint(cJSON_GetArraySize(ids), >, 0);
        g_assert_cmpint(cJSON_GetArraySize(ids), <=, 50);
        GHashTable *unique = g_hash_table_new(g_str_hash, g_str_equal);
        const cJSON *id;
        cJSON_ArrayForEach(id, ids) {
            g_assert_true(cJSON_IsString(id));
            g_assert_cmpuint(strlen(id->valuestring), <=, 32);
            g_assert_true(id->valuestring[0] >= '1' && id->valuestring[0] <= '9');
            g_assert_cmpuint(strspn(id->valuestring, "0123456789"), ==, strlen(id->valuestring));
            g_assert_true(g_hash_table_add(unique, id->valuestring));
        }
        g_hash_table_unref(unique);
        cJSON_Delete(fixture->requested_ids);
        fixture->requested_ids = cJSON_Duplicate(ids, TRUE);
        if (!fixture->batch_error) {
            if (fixture->batch_json) reply = g_strdup(fixture->batch_json);
            else {
                cJSON *document = cJSON_CreateObject();
                cJSON *data = cJSON_AddObjectToObject(document, "data");
                cJSON *albums = cJSON_AddArrayToObject(data, "albumsByIds");
                cJSON_ArrayForEach(id, ids) {
                    cJSON *album = cJSON_CreateObject();
                    cJSON_AddStringToObject(album, "id", id->valuestring);
                    cJSON_AddStringToObject(album, "releaseDate", "1966-05-16T00:00:00.000Z");
                    cJSON_AddItemToArray(albums, album);
                }
                reply = geezer_json_print(document);
                cJSON_Delete(document);
            }
        }
        cJSON_Delete(body);
        phase = 3;
    } else return fixture_transport(&fixture->common, url, json, cookie, out, length,
                                    error, error_size);
    if (fixture->cancel && fixture->cancel_at == phase) g_cancellable_cancel(fixture->cancel);
    if (!reply) {
        g_strlcpy(error, "Synthetic anonymous request failure", error_size);
        return -1;
    }
    *out = (unsigned char *)reply;
    *length = strlen(reply);
    return 0;
}

static GeezerService *new_saved_dates_fixture(SavedDatesFixture *fixture)
{
    GeezerService *service = new_fixture(&fixture->common, fixture->cancel);
    geezer_service_test_set_transport(service, saved_dates_transport, fixture);
    return service;
}

static void clear_saved_dates_fixture(SavedDatesFixture *fixture, GeezerService *service)
{
    geezer_service_free(service);
    cJSON_Delete(fixture->profile);
    cJSON_Delete(fixture->requested_ids);
    g_free(fixture->common.last_query);
}

static void assert_saved_date(const GeezerEntry *entry, const gchar *expected)
{
    g_assert_cmpstr(entry->release_date, ==, expected);
    assert_album_detail(entry->detail, expected, NULL);
    g_assert_cmpuint(geezer_release_date_key(entry->release_date), ==,
                     geezer_release_date_key(expected));
}

static void test_saved_album_dates(void)
{
    SavedDatesFixture fixture = {.profile = saved_date_profile(2),
        .batch_json = "{\"data\":{\"albumsByIds\":["
            "{\"id\":\"1400031\",\"releaseDate\":\"2001-03-07\"},"
            "{\"id\":\"1400030\",\"releaseDate\":\"1966-05-16T00:00:00.000Z\"}]}}"};
    GeezerService *service = new_saved_dates_fixture(&fixture);
    GeezerListing listing = {0};
    GError *error = NULL;
    g_assert_true(geezer_service_browse(service, "/albums", 0, 50, &listing, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(listing.length, ==, 2);
    /* The original release date takes precedence over the profile’s 2017 date. */
    assert_saved_date(&listing.entries[0], "1966-05-16");
    assert_saved_date(&listing.entries[1], "2001-03-07");
    for (guint i = 0; i < 2; ++i) {
        const GeezerEntry *entry = &listing.entries[i];
        gchar *path = g_strdup_printf("/album/%u", 1400030 + i);
        gchar *title = g_strdup_printf("Synthetic album %u", 1400030 + i);
        g_assert_cmpstr(entry->path, ==, path);
        g_assert_cmpstr(entry->play_path, ==, path);
        g_assert_cmpstr(entry->title, ==, title);
        g_assert_cmpstr(entry->subtitle, ==, "Fixture artist");
        g_assert_cmpstr(entry->artist_path, ==, "/artist/77");
        g_assert_cmpint(entry->kind, ==, GEEZER_ENTITY_ALBUM);
        g_assert_cmpint(entry->release_kind, ==, GEEZER_RELEASE_ALBUM);
        g_assert_nonnull(strstr(entry->art_uri, "/cover/abcdef0123456789abcdef0123456789/"));
        g_assert_cmpuint(entry->track_number, ==, 0);
        g_assert_cmpuint(entry->disk_number, ==, 0);
        g_free(title); g_free(path);
    }
    g_assert_false(listing.has_more);
    g_assert_false(listing.playable);
    g_assert_null(listing.notice);
    g_assert_cmpuint(fixture.profile_requests, ==, 1);
    g_assert_cmpuint(fixture.auth_requests, ==, 1);
    g_assert_cmpuint(fixture.batch_requests, ==, 1);
    g_assert_cmpuint(fixture.common.header_requests, ==, 0);
    g_assert_cmpuint(fixture.common.album_date_requests, ==, 0);
    g_assert_cmpuint(fixture.common.authentications, ==, 1);
    g_assert_true(geezer_service_rebind(service, token, "MP3_128", "42", NULL));
    geezer_listing_clear(&listing);
    clear_saved_dates_fixture(&fixture, service);
}

static void test_saved_album_date_results(void)
{
    const struct { const gchar *name, *rows, *first, *second; } cases[] = {
        {"missing result", "[{\"id\":\"1400031\",\"releaseDate\":\"2001-03-07\"}]",
         "2017-01-01", "2001-03-07"},
        {"null row and date", "[null,{\"id\":\"1400030\",\"releaseDate\":null},{\"id\":\"1400031\",\"releaseDate\":\"2001-03-07\"}]",
         "2017-01-01", "2001-03-07"},
        {"unknown identity", "[{\"id\":\"999999\",\"releaseDate\":\"1966-05-16\"}]",
         "2017-01-01", "2017-01-01"},
        {"fractional identity", "[{\"id\":1400030.5,\"releaseDate\":\"1966-05-16\"}]",
         "2017-01-01", "2017-01-01"},
        {"unsafe or absent identity", "[{\"id\":\"1400030/extra\",\"releaseDate\":\"1966-05-16\"},{\"releaseDate\":\"1966-05-16\"},{\"id\":0,\"releaseDate\":\"1966-05-16\"}]",
         "2017-01-01", "2017-01-01"},
        {"identical duplicate", "[{\"id\":\"1400030\",\"releaseDate\":\"1966-05-16\"},{\"id\":1400030,\"releaseDate\":\"1966-05-16T00:00:00.000Z\"}]",
         "1966-05-16", "2017-01-01"},
        {"conflicting duplicate", "[{\"id\":\"1400030\",\"releaseDate\":\"1966-05-16\"},{\"id\":\"1400030\",\"releaseDate\":\"1967-05-16\"},{\"id\":\"1400031\",\"releaseDate\":\"2001-03-07\"}]",
         "2017-01-01", "2001-03-07"},
        {"invalid then valid duplicate", "[{\"id\":\"1400030\",\"releaseDate\":null},{\"id\":\"1400030\",\"releaseDate\":\"1966-05-16\"}]",
         "2017-01-01", "2017-01-01"},
        {"valid then invalid duplicate", "[{\"id\":\"1400030\",\"releaseDate\":\"1966-05-16\"},{\"id\":\"1400030\",\"releaseDate\":false}]",
         "2017-01-01", "2017-01-01"},
        {"sticky duplicate conflict", "[{\"id\":\"1400030\",\"releaseDate\":\"1966-05-16\"},{\"id\":\"1400030\",\"releaseDate\":\"1967-05-16\"},{\"id\":\"1400030\",\"releaseDate\":\"1966-05-16\"}]",
         "2017-01-01", "2017-01-01"},
        {"empty batch", "[]", "2017-01-01", "2017-01-01"}
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        g_test_message("%s", cases[i].name);
        gchar *response = g_strdup_printf("{\"data\":{\"albumsByIds\":%s}}", cases[i].rows);
        SavedDatesFixture fixture = {.profile = saved_date_profile(2), .batch_json = response};
        GeezerService *service = new_saved_dates_fixture(&fixture);
        GeezerListing listing = {0};
        GError *error = NULL;
        g_assert_true(geezer_service_browse(service, "/albums", 0, 50, &listing, &error));
        g_assert_no_error(error);
        g_assert_cmpuint(listing.length, ==, 2);
        assert_saved_date(&listing.entries[0], cases[i].first);
        assert_saved_date(&listing.entries[1], cases[i].second);
        g_assert_cmpstr(listing.entries[0].path, ==, "/album/1400030");
        g_assert_cmpstr(listing.entries[1].path, ==, "/album/1400031");
        g_assert_cmpuint(fixture.auth_requests, ==, 1);
        g_assert_cmpuint(fixture.batch_requests, ==, 1);
        g_assert_null(listing.notice);
        g_assert_true(geezer_service_rebind(service, token, "MP3_128", "42", NULL));
        geezer_listing_clear(&listing);
        clear_saved_dates_fixture(&fixture, service);
        g_free(response);
    }
}

static void test_saved_album_date_formats(void)
{
    const struct { const gchar *json, *expected; } cases[] = {
        {"\"1966-05-16\"", "1966-05-16"},
        {"\"1966-05-16T00:00:00.000Z\"", "1966-05-16"},
        {"\"2000-02-29T23:59:59.999Z\"", "2000-02-29"},
        {"\"1900-02-29T00:00:00.000Z\"", NULL},
        {"\"1966-02-29\"", NULL}, {"\"1966-13-01\"", NULL},
        {"\"0000-00-00\"", NULL}, {"\"1966-05\"", NULL},
        {"\"1966-05-160\"", NULL}, {"\"1966-05-16arbitrarysuffix\"", NULL},
        {"\"1966-05-16T00:00:00Z\"", NULL},
        {"\"1966-05-16T00:00:00.000+00:00\"", NULL},
        {"\"1966-05-16T24:00:00.000Z\"", NULL},
        {"\"1966-05-16T00:60:00.000Z\"", NULL},
        {"\"1966-05-16T00:00:60.000Z\"", NULL},
        {"\"1966-05-16T00:00:00.00xZ\"", NULL},
        {"\"1966-05-16 00:00:00.000Z\"", NULL},
        {"\"1966-05-16T00-00:00.000Z\"", NULL},
        {"\"1966-05-16T00:00:00.000z\"", NULL},
        {"\"1966-05-16T00:00:00.000Zextra\"", NULL},
        {"\"1966-5-16\"", NULL}, {"null", NULL}, {"19660516", NULL}, {"{}", NULL}
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        g_test_message("catalogue date %s", cases[i].json);
        gchar *reply = g_strdup_printf("{\"data\":{\"albumsByIds\":[{\"id\":\"1400030\",\"releaseDate\":%s}]}}",
                                        cases[i].json);
        SavedDatesFixture fixture = {.profile = saved_date_profile(1), .batch_json = reply};
        GeezerService *service = new_saved_dates_fixture(&fixture);
        GeezerListing listing = {0};
        GError *error = NULL;
        g_assert_true(geezer_service_browse(service, "/albums", 0, 50, &listing, &error));
        g_assert_no_error(error);
        g_assert_cmpuint(listing.length, ==, 1);
        assert_saved_date(&listing.entries[0], cases[i].expected ? cases[i].expected : "2017-01-01");
        g_assert_cmpuint(fixture.batch_requests, ==, 1);
        geezer_listing_clear(&listing);
        clear_saved_dates_fixture(&fixture, service);
        g_free(reply);
    }
}

static void test_saved_album_date_failures(void)
{
    const struct {
        const gchar *name, *auth, *batch;
        gboolean auth_error, batch_error;
        guint posts;
    } cases[] = {
        {"auth transport", NULL, NULL, TRUE, FALSE, 0},
        {"auth invalid JSON", "invalid-json", NULL, FALSE, FALSE, 0},
        {"auth wrong envelope", "{\"data\":{\"jwt\":\"a.b.c\"}}", NULL, FALSE, FALSE, 0},
        {"auth empty", "{\"jwt\":\"\"}", NULL, FALSE, FALSE, 0},
        {"auth nonstring", "{\"jwt\":123}", NULL, FALSE, FALSE, 0},
        {"auth header injection", "{\"jwt\":\"a.b.c\\r\\nCookie: private\"}", NULL, FALSE, FALSE, 0},
        {"auth space", "{\"jwt\":\"a.b.c d\"}", NULL, FALSE, FALSE, 0},
        {"auth missing segment", "{\"jwt\":\"a.b\"}", NULL, FALSE, FALSE, 0},
        {"auth empty segment", "{\"jwt\":\"a..c\"}", NULL, FALSE, FALSE, 0},
        {"auth extra segment", "{\"jwt\":\"a.b.c.d\"}", NULL, FALSE, FALSE, 0},
        {"auth trailing dot", "{\"jwt\":\"a.b.\"}", NULL, FALSE, FALSE, 0},
        {"auth invalid alphabet", "{\"jwt\":\"a.b.c/\"}", NULL, FALSE, FALSE, 0},
        {"batch transport", NULL, NULL, FALSE, TRUE, 1},
        {"batch invalid JSON", NULL, "invalid-json", FALSE, FALSE, 1},
        {"batch empty object", NULL, "{}", FALSE, FALSE, 1},
        {"batch null data", NULL, "{\"data\":null}", FALSE, FALSE, 1},
        {"batch wrong envelope", NULL, "{\"albumsByIds\":[{\"id\":\"1400030\",\"releaseDate\":\"1966-05-16\"}]}", FALSE, FALSE, 1},
        {"batch nonarray", NULL, "{\"data\":{\"albumsByIds\":{\"id\":\"1400030\",\"releaseDate\":\"1966-05-16\"}}}", FALSE, FALSE, 1},
        {"GraphQL partial error", NULL, "{\"errors\":[{\"message\":\"synthetic failure\"}],\"data\":{\"albumsByIds\":[{\"id\":\"1400030\",\"releaseDate\":\"1966-05-16\"}]}}", FALSE, FALSE, 1}
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        g_test_message("%s", cases[i].name);
        SavedDatesFixture fixture = {.profile = saved_date_profile(1),
            .auth_json = cases[i].auth, .batch_json = cases[i].batch,
            .auth_error = cases[i].auth_error, .batch_error = cases[i].batch_error};
        GeezerService *service = new_saved_dates_fixture(&fixture);
        GeezerListing listing = {0};
        GError *error = NULL;
        g_assert_true(geezer_service_browse(service, "/albums", 0, 50, &listing, &error));
        g_assert_no_error(error);
        g_assert_cmpuint(listing.length, ==, 1);
        assert_saved_date(&listing.entries[0], "2017-01-01");
        g_assert_null(listing.notice);
        g_assert_cmpuint(fixture.auth_requests, ==, 1);
        g_assert_cmpuint(fixture.batch_requests, ==, cases[i].posts);
        /* Optional anonymous failures must not discard a healthy account session. */
        g_assert_true(geezer_service_rebind(service, token, "MP3_128", "42", NULL));
        geezer_listing_clear(&listing);
        clear_saved_dates_fixture(&fixture, service);
    }
    gchar *long_segment = g_strnfill(4096, 'a');
    gchar *oversized = g_strdup_printf("{\"jwt\":\"%s.b.c\"}", long_segment);
    SavedDatesFixture fixture = {.profile = saved_date_profile(1), .auth_json = oversized};
    GeezerService *service = new_saved_dates_fixture(&fixture);
    GeezerListing listing = {0};
    GError *error = NULL;
    g_assert_true(geezer_service_browse(service, "/albums", 0, 50, &listing, &error));
    g_assert_no_error(error);
    assert_saved_date(&listing.entries[0], "2017-01-01");
    g_assert_cmpuint(fixture.auth_requests, ==, 1);
    g_assert_cmpuint(fixture.batch_requests, ==, 0);
    geezer_listing_clear(&listing);
    clear_saved_dates_fixture(&fixture, service);
    g_free(oversized); g_free(long_segment);
}

static cJSON *saved_order_profile(guint count)
{
    cJSON *rows = cJSON_CreateArray();
    for (guint i = 0; i < count; ++i) {
        cJSON *row = cJSON_CreateObject();
        cJSON_AddNumberToObject(row, "id", 100 + (i ^ 1)); /* Non-monotone within ties. */
        cJSON_AddStringToObject(row, "DATE_ADD", "2099-12-31 23:59:59");
        cJSON_AddStringToObject(row, "DATE_CREATE", "2099-12-31 23:59:59");
        cJSON_AddStringToObject(row, "ORIGINAL_RELEASE_DATE", "2017-01-01");
        const char *stamp = i == 0 ? NULL : i == 1 ? "2025-02-29 12:00:00" :
            i == 2 ? "2024-02-29 24:00:00" : i < 50 ? "2024-02-29 12:00:00" :
            i == 52 ? "2024-02-29 12:00:02" : "2024-02-29 12:00:01";
        if (stamp) cJSON_AddStringToObject(row, "DATE_FAVORITE", stamp);
        cJSON_AddItemToArray(rows, row);
    }
    return rows;
}

static void assert_saved_row(const GeezerEntry *entry, gboolean album, guint provider_index)
{
    g_autofree gchar *path = g_strdup_printf("/%s/%u", album ? "album" : "artist", 100 + (provider_index ^ 1));
    g_assert_cmpstr(entry->path, ==, path);
    guint64 key = provider_index < 3 ? 0 : provider_index < 50 ? 20240229120000 :
        provider_index == 52 ? 20240229120002 : 20240229120001;
    g_assert_cmpuint(entry->added_key, ==, key);
}

static void test_saved_buffer_order(gconstpointer pagination)
{
    const char *tabs[] = {"albums", "artists"};
    for (guint t = 0; t < G_N_ELEMENTS(tabs); ++t) {
        gboolean album = t == 0;
        SavedDatesFixture f = {.profile=saved_order_profile(53), .tab=tabs[t], .overdeliver=TRUE, .pagination=pagination};
        GeezerService *service = new_saved_dates_fixture(&f);
        GeezerListing listing = {0};
        g_autoptr(GError) error = NULL;
        g_assert_true(geezer_service_browse(service, album ? "/albums" : "/artists", 0, 50, &listing, &error));
        g_assert_no_error(error);
        g_assert_cmpuint(f.profile_requests, ==, 1);
        g_assert_cmpuint(f.last_limit, ==, 50);
        g_assert_cmpuint(f.last_offset, ==, 0);
        g_assert_cmpuint(listing.saved_total, ==, 53);
        g_assert_cmpuint(listing.length, ==, 50);
        g_assert_true(listing.has_more);
        g_assert_cmpint(listing.saved_partial, ==, pagination != NULL);
        for (guint i = 0; i < 53; ++i) {
            /* Three newer rows cross the page boundary; the 47 ties and the
             * three unknowns retain their input order (not title/ID order). */
            guint source = i == 0 ? 52 : i < 3 ? i + 49 : i < 50 ? i : i - 50;
            assert_saved_row(&listing.entries[i], album, source);
            if (album) {
                assert_saved_date(&listing.entries[i], i < 50 ? "1966-05-16" : "2017-01-01");
                if (i < 50) g_assert_cmpstr(cJSON_GetArrayItem(f.requested_ids, i)->valuestring, ==,
                                            listing.entries[i].path + strlen("/album/"));
            }
        }
        g_assert_cmpuint(f.auth_requests, ==, album ? 1 : 0);
        g_assert_cmpuint(f.batch_requests, ==, album ? 1 : 0);
        if (album) {
            g_assert_cmpint(cJSON_GetArraySize(f.requested_ids), ==, 50);
            geezer_service_free(service);
            service = new_saved_dates_fixture(&f);
            GeezerListing detached = {.entries=g_new0(GeezerEntry, 3), .length=3};
            for (guint i = 0; i < 3; ++i) detached.entries[i].path = g_strdup(listing.entries[i + 50].path);
            f.batch_json = "{\"data\":{\"albumsByIds\":[{\"id\":\"100\",\"releaseDate\":\"2004-05-06\"}]}}";
            g_assert_true(geezer_service_enrich_albums(service, &detached, FALSE, &error));
            g_assert_no_error(error);
            g_assert_cmpuint(f.profile_requests, ==, 1);
            g_assert_cmpuint(f.common.authentications, ==, 1);
            g_assert_cmpuint(f.batch_requests, ==, 2);
            g_assert_cmpint(cJSON_GetArraySize(f.requested_ids), ==, 3);
            assert_saved_date(&detached.entries[1], "2004-05-06");
            g_assert_null(detached.entries[0].detail);
            g_assert_null(detached.entries[2].release_date);
            geezer_listing_clear(&detached);
        }
        geezer_listing_clear(&listing); /* Also owns the unpublished tail. */
        clear_saved_dates_fixture(&f, service);
    }
}

static void test_saved_detached_enrichment(void)
{
    g_autoptr(GCancellable) cancel = g_cancellable_new();
    SavedDatesFixture f = {.batch_error=TRUE, .cancel=cancel};
    GeezerService *service = new_saved_dates_fixture(&f);
    g_autoptr(GError) error = NULL;
    GeezerEntry entry = {0};
    GeezerListing detached = {.entries=&entry, .length=1};
    const char *bad[] = {NULL, "", "/artist/1", "/album/", "/album/0", "/album/123/extra"};
    for (guint i = 0; i < G_N_ELEMENTS(bad); ++i) {
        entry.path = g_strdup(bad[i]);
        g_assert_false(geezer_service_enrich_albums(service, &detached, FALSE, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
        g_clear_error(&error);
        g_free(entry.path);
    }
    entry.path = g_strdup("/album/000005");
    detached.length = 51;
    g_assert_false(geezer_service_enrich_albums(service, &detached, FALSE, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
    g_clear_error(&error);
    g_assert_cmpuint(f.auth_requests, ==, 0);
    detached.length = 1;
    g_assert_true(geezer_service_enrich_albums(service, &detached, FALSE, &error));
    g_assert_no_error(error);
    g_assert_null(entry.detail);
    g_assert_null(entry.release_date);
    g_assert_cmpstr(cJSON_GetArrayItem(f.requested_ids, 0)->valuestring, ==, "5");
    f.cancel_at = 2; /* During anonymous auth: no second date batch or account request. */
    g_assert_false(geezer_service_enrich_albums(service, &detached, FALSE, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_assert_cmpuint(f.batch_requests, ==, 1);
    g_assert_cmpuint(f.profile_requests, ==, 0);
    g_assert_cmpuint(f.common.authentications, ==, 0);
    g_free(entry.path);
    clear_saved_dates_fixture(&f, service);
}

static void test_saved_ordinary_order(void)
{
    for (guint t = 0; t < 2; ++t) {
        SavedDatesFixture f = {.profile=saved_order_profile(53), .tab=t ? "artists" : "albums"};
        GeezerService *service = new_saved_dates_fixture(&f);
        for (guint p = 0; p < 2; ++p) {
            GeezerListing listing = {0};
            g_assert_true(geezer_service_browse(service, t ? "/artists" : "/albums", p * 50, 50, &listing, NULL));
            g_assert_cmpuint(f.profile_requests, ==, p + 1);
            g_assert_cmpuint(f.last_offset, ==, p * 50);
            g_assert_cmpuint(f.last_limit, ==, 50);
            g_assert_cmpuint(listing.saved_total, ==, 0);
            g_assert_cmpuint(listing.length, ==, p ? 3 : 50);
            g_assert_cmpint(listing.has_more, ==, !p);
            g_assert_false(listing.saved_partial);
            for (guint i = 0; i < listing.length; ++i) assert_saved_row(&listing.entries[i], !t, p * 50 + i);
            geezer_listing_clear(&listing);
        }
        clear_saved_dates_fixture(&f, service);
    }
}

static void test_saved_pagination_evidence(void)
{
    const struct {
        guint rows, offset, limit;
        const char *metadata;
        guint length, saved_total;
        gboolean more, partial;
    } cases[] = {
        {3, 0, 2, "{\"TOTAL\":\"3\",\"count\":3,\"filtered_count\":0,\"start\":0}", 2, 3, TRUE, FALSE},
        {3, 0, 2, "{\"has_more\":false}", 2, 3, TRUE, FALSE}, {3, 0, 2, "{\"next\":null}", 2, 3, TRUE, FALSE},
        {3, 0, 2, "{}", 2, 3, TRUE, TRUE}, {3, 0, 2, "{\"count\":3}", 2, 3, TRUE, TRUE},
        {3, 0, 2, "{\"total\":5}", 2, 3, TRUE, TRUE}, {3, 0, 2, "{\"total\":0}", 2, 0, FALSE, TRUE},
        {3, 0, 2, "{\"total\":3,\"TOTAL\":4}", 2, 0, FALSE, TRUE}, {3, 0, 2, "{\"total\":3.5}", 2, 0, FALSE, TRUE},
        {3, 0, 2, "{\"total\":3,\"total\":3}", 2, 0, FALSE, TRUE}, {3, 0, 2, "{\"total\":3,\"count\":2}", 2, 0, FALSE, TRUE},
        {3, 0, 2, "{\"total\":3,\"filtered_count\":1}", 2, 0, FALSE, TRUE},
        {3, 0, 2, "{\"total\":3,\"has_more\":true}", 2, 0, FALSE, TRUE},
        {3, 0, 2, "{\"total\":4,\"next\":null}", 2, 0, FALSE, TRUE},
        {3, 0, 2, "{\"total\":3,\"next\":\"next page\"}", 2, 0, FALSE, TRUE},
        {3, 0, 2, "{\"has_more\":false,\"start\":1}", 2, 0, FALSE, TRUE},
        {3, 0, 2, "{\"has_more\":\"false\"}", 2, 0, FALSE, TRUE},
        {3, 0, 2, "{\"next\":false}", 2, 0, FALSE, TRUE},
        {3, 0, 3, "{}", 3, 0, TRUE, FALSE}, {3, 0, 4, "{}", 3, 0, FALSE, TRUE},
        {3, 0, 4, "{\"total\":4}", 3, 0, TRUE, FALSE}, {3, 0, 4, "{\"has_more\":true}", 3, 0, TRUE, FALSE},
        {1000, 0, 2, "{\"total\":1000}", 2, 1000, TRUE, FALSE},
        {1001, 0, 2, "{\"total\":1001}", 2, 1000, TRUE, TRUE}, {1001, 0, 2, "{}", 2, 1000, TRUE, TRUE},
        {1001, 0, 1000, "{\"total\":1001}", 1000, 1000, FALSE, TRUE},
        {1001, 0, 1200, "{\"total\":1001}", 1001, 0, FALSE, FALSE},
        /* A continuation ignored start: publish nothing, not a duplicate prefix. */
        {3, 2, 2, "{}", 0, 0, FALSE, TRUE}, {2, 2, 2, "{\"start\":0}", 0, 0, FALSE, TRUE},
        {0, 0, 2, "{\"total\":1}", 0, 0, FALSE, TRUE}, {0, 0, 2, "{\"total\":0}", 0, 0, FALSE, FALSE}
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        SavedDatesFixture f = {.profile=saved_order_profile(cases[i].rows), .tab="artists", .overdeliver=TRUE,
                               .ignore_offset=TRUE, .pagination=cases[i].metadata};
        if (cases[i].rows > 1000) {
            cJSON *outside = cJSON_GetArrayItem(f.profile, 1000);
            cJSON_ReplaceItemInObjectCaseSensitive(outside, "DATE_FAVORITE", cJSON_CreateString("2099-01-01 00:00:00"));
        }
        GeezerService *service = new_saved_dates_fixture(&f);
        GeezerListing listing = {0};
        g_test_message("rows %u, offset %u, limit %u: %s", cases[i].rows, cases[i].offset, cases[i].limit, cases[i].metadata);
        g_assert_true(geezer_service_browse(service, "/artists", cases[i].offset, cases[i].limit, &listing, NULL));
        g_assert_cmpuint(f.profile_requests, ==, 1);
        g_assert_cmpuint(f.last_limit, ==, cases[i].limit);
        g_assert_cmpuint(listing.length, ==, cases[i].length);
        g_assert_cmpuint(listing.saved_total, ==, cases[i].saved_total);
        g_assert_cmpint(listing.has_more, ==, cases[i].more);
        g_assert_cmpint(listing.saved_partial, ==, cases[i].partial);
        if (listing.saved_total == 1000) {
            assert_saved_row(&listing.entries[0], FALSE, 52); /* The newer row beyond the cap is not retained. */
            assert_saved_row(&listing.entries[999], FALSE, 2);
        } else if (!listing.saved_total && listing.length) assert_saved_row(&listing.entries[0], FALSE, 0);
        geezer_listing_clear(&listing);
        clear_saved_dates_fixture(&f, service);
    }
}

static void test_saved_album_date_bounds(void)
{
    SavedDatesFixture fixture = {.profile = saved_date_profile(53)};
    GeezerService *service = new_saved_dates_fixture(&fixture);
    GeezerListing listing = {0};
    GError *error = NULL;
    for (guint page = 0; page < 2; ++page) {
        g_assert_true(geezer_service_browse(service, "/albums", page * 50, 50, &listing, &error));
        g_assert_no_error(error);
        g_assert_cmpuint(listing.length, ==, page ? 3 : 50);
        g_assert_cmpint(listing.has_more, ==, !page);
        g_assert_cmpuint(fixture.last_offset, ==, page * 50);
        g_assert_cmpuint(fixture.last_limit, ==, 50);
        g_assert_cmpint(cJSON_GetArraySize(fixture.requested_ids), ==, page ? 3 : 50);
        for (guint i = 0; i < listing.length; ++i) {
            gchar *id = g_strdup_printf("%u", 1400030 + page * 50 + i);
            g_assert_cmpstr(cJSON_GetArrayItem(fixture.requested_ids, (int)i)->valuestring, ==, id);
            assert_saved_date(&listing.entries[i], "1966-05-16");
            g_free(id);
        }
        g_assert_cmpuint(fixture.auth_requests, ==, page + 1);
        g_assert_cmpuint(fixture.batch_requests, ==, page + 1);
        geezer_listing_clear(&listing);
    }
    g_assert_cmpuint(fixture.common.authentications, ==, 1);
    clear_saved_dates_fixture(&fixture, service);

    /* A larger direct service page still admits just one bounded batch. */
    fixture = (SavedDatesFixture){.profile = saved_date_profile(60)};
    service = new_saved_dates_fixture(&fixture);
    g_assert_true(geezer_service_browse(service, "/albums", 0, 75, &listing, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(listing.length, ==, 60);
    g_assert_cmpint(cJSON_GetArraySize(fixture.requested_ids), ==, 50);
    for (guint i = 0; i < 60; ++i)
        assert_saved_date(&listing.entries[i], i < 50 ? "1966-05-16" : "2017-01-01");
    g_assert_cmpuint(fixture.auth_requests, ==, 1);
    g_assert_cmpuint(fixture.batch_requests, ==, 1);
    geezer_listing_clear(&listing);
    clear_saved_dates_fixture(&fixture, service);

    /* Provider oversupply must not enrich rows beyond the displayed prefix. */
    fixture = (SavedDatesFixture){.profile = saved_date_profile(7), .overdeliver = TRUE};
    service = new_saved_dates_fixture(&fixture);
    g_assert_true(geezer_service_browse(service, "/albums", 0, 2, &listing, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(listing.length, ==, 2);
    g_assert_true(listing.has_more);
    g_assert_cmpint(cJSON_GetArraySize(fixture.requested_ids), ==, 2);
    geezer_listing_clear(&listing);
    clear_saved_dates_fixture(&fixture, service);

    /* Deduplicate identity for the request while retaining the provider's
     * rows/order; support an absent original date and the existing public ID. */
    fixture = (SavedDatesFixture){.profile = saved_date_profile(3)};
    cJSON *first = cJSON_GetArrayItem(fixture.profile, 0);
    cJSON_DeleteItemFromObjectCaseSensitive(first, "ORIGINAL_RELEASE_DATE");
    cJSON_DeleteItemFromObjectCaseSensitive(first, "ALB_ID");
    cJSON_AddStringToObject(first, "id", "1400030");
    cJSON_ReplaceItemInObjectCaseSensitive(cJSON_GetArrayItem(fixture.profile, 1), "ALB_ID",
                                          cJSON_CreateString("0001400030"));
    service = new_saved_dates_fixture(&fixture);
    g_assert_true(geezer_service_browse(service, "/albums", 0, 50, &listing, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(listing.length, ==, 3);
    g_assert_cmpint(cJSON_GetArraySize(fixture.requested_ids), ==, 2);
    g_assert_cmpstr(cJSON_GetArrayItem(fixture.requested_ids, 0)->valuestring, ==, "1400030");
    g_assert_cmpstr(cJSON_GetArrayItem(fixture.requested_ids, 1)->valuestring, ==, "1400032");
    g_assert_cmpstr(listing.entries[1].path, ==, "/album/0001400030");
    for (guint i = 0; i < 3; ++i) assert_saved_date(&listing.entries[i], "1966-05-16");
    geezer_listing_clear(&listing);
    clear_saved_dates_fixture(&fixture, service);

    fixture = (SavedDatesFixture){.profile = saved_date_profile(0)};
    service = new_saved_dates_fixture(&fixture);
    g_assert_true(geezer_service_browse(service, "/albums", 0, 50, &listing, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(listing.length, ==, 0);
    g_assert_false(listing.has_more);
    g_assert_cmpuint(fixture.auth_requests, ==, 0);
    g_assert_cmpuint(fixture.batch_requests, ==, 0);
    geezer_listing_clear(&listing);
    clear_saved_dates_fixture(&fixture, service);

    cJSON *document = cJSON_CreateObject();
    cJSON *data = cJSON_AddObjectToObject(document, "data");
    cJSON *albums = cJSON_AddArrayToObject(data, "albumsByIds");
    for (guint i = 0; i < 51; ++i)
        cJSON_AddItemToArray(albums, geezer_json_parse("{\"id\":\"1400030\",\"releaseDate\":\"1966-05-16\"}"));
    gchar *oversized = geezer_json_print(document);
    cJSON_Delete(document);
    fixture = (SavedDatesFixture){.profile = saved_date_profile(1), .batch_json = oversized};
    service = new_saved_dates_fixture(&fixture);
    g_assert_true(geezer_service_browse(service, "/albums", 0, 50, &listing, &error));
    g_assert_no_error(error);
    assert_saved_date(&listing.entries[0], "2017-01-01");
    g_assert_cmpuint(fixture.batch_requests, ==, 1);
    geezer_listing_clear(&listing);
    clear_saved_dates_fixture(&fixture, service);
    g_free(oversized);
}

static void test_saved_album_date_cancellation(void)
{
    for (guint phase = 0; phase <= 3; ++phase) {
        g_autoptr(GCancellable) cancel = g_cancellable_new();
        SavedDatesFixture fixture = {.profile = saved_date_profile(1),
            .cancel = cancel, .cancel_at = phase};
        if (!phase) g_cancellable_cancel(cancel);
        GeezerService *service = new_saved_dates_fixture(&fixture);
        GeezerListing listing = {0};
        GError *error = NULL;
        g_assert_false(geezer_service_browse(service, "/albums", 0, 50, &listing, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
        g_clear_error(&error);
        g_assert_cmpuint(listing.length, ==, 0);
        g_assert_null(listing.entries);
        g_assert_cmpuint(fixture.profile_requests, ==, phase ? 1 : 0);
        g_assert_cmpuint(fixture.auth_requests, ==, phase >= 2 ? 1 : 0);
        g_assert_cmpuint(fixture.batch_requests, ==, phase == 3 ? 1 : 0);
        g_assert_false(geezer_service_rebind(service, token, "MP3_128", "42", NULL));
        clear_saved_dates_fixture(&fixture, service);
    }
}

static void test_saved_album_date_deadline(void)
{
    /* The fake transport deliberately outlasts the entire shared budget. A
     * successful late token must not start a fresh six-second batch request. */
    SavedDatesFixture fixture = {.profile = saved_date_profile(1), .auth_delay_us = 6050000};
    GeezerService *service = new_saved_dates_fixture(&fixture);
    GeezerListing listing = {0};
    GError *error = NULL;
    g_assert_true(geezer_service_browse(service, "/albums", 0, 50, &listing, &error));
    g_assert_no_error(error);
    assert_saved_date(&listing.entries[0], "2017-01-01");
    g_assert_cmpuint(fixture.auth_requests, ==, 1);
    g_assert_cmpuint(fixture.batch_requests, ==, 0);
    g_assert_true(geezer_service_rebind(service, token, "MP3_128", "42", NULL));
    geezer_listing_clear(&listing);
    clear_saved_dates_fixture(&fixture, service);
}

typedef struct {
    Fixture common;
    const gchar *expected_query, *playlist_reply;
    guint search_calls, requests[4], failures, malformed, empty;
    gsize requested_limit[4];
    GCancellable *cancel;
    guint cancel_after;
} SearchFixture;

static int search_transport(void *userdata, const char *url, const char *json,
                            const char *cookie, unsigned char **out, size_t *length,
                            char *error, size_t error_size)
{
    SearchFixture *fixture = userdata;
    if (!strstr(url, "method=search.music"))
        return fixture_transport(&fixture->common, url, json, cookie, out, length,
                                 error, error_size);
    static const gchar *outputs[] = {"TRACK", "ARTIST", "ALBUM", "PLAYLIST"};
    static const gchar *ids[] = {"SNG_ID", "ART_ID", "ALB_ID", "PLAYLIST_ID"};
    static const gchar *titles[] = {"SNG_TITLE", "ART_NAME", "ALB_TITLE", "TITLE"};
    cJSON *body = geezer_json_parse(json);
    g_assert_nonnull(body);
    const cJSON *query = cJSON_GetObjectItemCaseSensitive(body, "query");
    const cJSON *output = cJSON_GetObjectItemCaseSensitive(body, "output");
    g_assert_true(cJSON_IsString(query));
    g_assert_true(cJSON_IsString(output));
    if (fixture->expected_query)
        g_assert_cmpstr(query->valuestring, ==, fixture->expected_query);
    guint category = 0;
    while (category < G_N_ELEMENTS(outputs) && strcmp(output->valuestring, outputs[category]))
        ++category;
    g_assert_cmpuint(category, <, G_N_ELEMENTS(outputs));
    ++fixture->search_calls;
    ++fixture->requests[category];
    fixture->requested_limit[category] = json_number(body, "nb");
    g_assert_cmpuint(json_number(body, "start"), ==, 0);
    g_assert_cmpuint(fixture->requested_limit[category], >, 0);
    g_assert_cmpuint(fixture->requested_limit[category], <=, 6);
    cJSON_Delete(body);

    gchar *reply;
    if (category == 3 && fixture->playlist_reply) {
        reply = g_strdup(fixture->playlist_reply);
    } else if (fixture->failures & (1u << category)) {
        reply = g_strdup("{\"error\":[\"private-search-CANARY\"]}");
    } else {
        cJSON *root = cJSON_CreateObject();
        cJSON *results = cJSON_AddObjectToObject(root, "results");
        cJSON *data = cJSON_AddArrayToObject(results, "data");
        guint count = fixture->empty & (1u << category) ? 0 : 12;
        cJSON_AddNumberToObject(results, "total", count);
        /* Deliberately return more than requested. Each mixed category must
         * retain its own small bound even when the endpoint ignores nb. */
        for (guint i = 0; i < count; ++i) {
            cJSON *item = category == 0 ? track_json(1000 + i) : cJSON_CreateObject();
            if (category) {
                cJSON_AddNumberToObject(item, ids[category], 1000 * category + i);
                cJSON_AddStringToObject(item, titles[category], "Search fixture");
            }
            if (category == 2) {
                cJSON_AddNumberToObject(item, "ART_ID", 77);
                cJSON_AddStringToObject(item, "ART_NAME", "Fixture artist");
                cJSON_AddStringToObject(item, "record_type", "album");
                cJSON_AddStringToObject(item, "DIGITAL_RELEASE_DATE", "2025-03-04");
            }
            if (category == 3) cJSON_AddStringToObject(item, "CREATOR_NAME", "Fixture curator");
            if (i == 1 && (fixture->malformed & (1u << category)))
                cJSON_ReplaceItemInObjectCaseSensitive(item, ids[category], cJSON_CreateString("bad-ID"));
            cJSON_AddItemToArray(data, item);
        }
        reply = geezer_json_print(root);
        cJSON_Delete(root);
    }
    if (fixture->cancel && fixture->search_calls == fixture->cancel_after)
        g_cancellable_cancel(fixture->cancel);
    *out = (unsigned char *)reply;
    *length = strlen(reply);
    return 0;
}

static GeezerService *new_search_fixture(SearchFixture *fixture)
{
    GeezerService *service = geezer_service_new(token, "MP3_128", "42", fixture->cancel);
    g_assert_nonnull(service);
    geezer_service_test_set_transport(service, search_transport, fixture);
    return service;
}

static void test_playlist_search_candidates(void)
{
    SearchFixture f = {.empty = 7, .playlist_reply = "{\"results\":{\"data\":["
        "{\"PLAYLIST_ID\":81,\"TYPE\":0,\"PARENT_USER_ID\":43},{\"PLAYLIST_ID\":82,\"TYPE\":\"5\",\"PARENT_USER_ID\":43},"
        "{\"PLAYLIST_ID\":83,\"PARENT_USER_ID\":43},{\"PLAYLIST_ID\":84,\"TYPE\":5,\"PARENT_USER_ID\":42},"
        "{\"PLAYLIST_ID\":85,\"id\":81,\"TYPE\":5,\"PARENT_USER_ID\":43},{\"PLAYLIST_ID\":55,\"TYPE\":0,\"PARENT_USER_ID\":43}]}}"};
    GeezerService *s = new_search_fixture(&f);
    const char *paths[] = {"/search/playlist?q=test", "/search/all?q=test"};
    GeezerListing listing = {0};
    for (guint i = 0; i < G_N_ELEMENTS(paths); ++i) {
        g_assert_true(geezer_service_browse(s, paths[i], 0, 6, &listing, NULL));
        g_assert_cmpuint(listing.length, ==, 6);
        for (guint j = 0; j < listing.length; ++j) {
            g_assert_cmpint(listing.entries[j].playlist_followable, ==, j < 2);
            g_assert_false(listing.entries[j].playlist_owned);
        }
        geezer_listing_clear(&listing);
    }
    f.playlist_reply = "{\"results\":{\"data\":[{\"PLAYLIST_ID\":81,\"TYPE\":5.00000000000000001,\"PARENT_USER_ID\":43}]}}";
    g_assert_true(geezer_service_browse(s, paths[0], 0, 6, &listing, NULL));
    g_assert_false(listing.entries[0].playlist_followable);
    geezer_listing_clear(&listing);
    g_assert_cmpuint(f.search_calls, ==, 6);
    g_assert_cmpuint(f.common.calls, ==, 2); /* ping + user data; no per-card headers */
    geezer_service_free(s);
}

static void test_mixed_search_overview(void)
{
    SearchFixture fixture = {.expected_query = "café + \"music\" & #/犬"};
    GeezerService *service = new_search_fixture(&fixture);
    GeezerListing listing = {0};
    GError *error = NULL;
    const gchar *path = "/search/all?q=caf%C3%A9+%2B+%22music%22+%26+%23%2F%E7%8A%AC";
    static const GeezerEntityKind kinds[] = {GEEZER_ENTITY_TRACK, GEEZER_ENTITY_ARTIST,
        GEEZER_ENTITY_ALBUM, GEEZER_ENTITY_PLAYLIST};
    const guint limits[] = {50, 2, 1};
    for (guint attempt = 0; attempt < G_N_ELEMENTS(limits); ++attempt) {
        g_assert_true(geezer_service_browse(service, path, 0, limits[attempt], &listing, &error));
        g_assert_no_error(error);
        guint cap = MIN(limits[attempt], 6);
        g_assert_true(listing.search_all);
        g_assert_false(listing.playable);
        g_assert_false(listing.has_more);
        g_assert_cmpstr(listing.play_path, ==,
            "/search/track?q=caf%C3%A9%20%2B%20%22music%22%20%26%20%23%2F%E7%8A%AC");
        g_assert_null(listing.notice);
        g_assert_cmpuint(listing.length, ==, 4 * cap);
        for (guint category = 0; category < G_N_ELEMENTS(kinds); ++category) {
            g_assert_cmpuint(fixture.requested_limit[category], ==, cap);
            for (guint i = 0; i < cap; ++i)
                g_assert_cmpint(listing.entries[category * cap + i].kind, ==, kinds[category]);
        }
        g_assert_cmpstr(listing.entries[0].path, ==, "/track/1000");
        g_assert_cmpstr(listing.entries[0].play_path, ==, "/track/1000");
        g_assert_cmpstr(listing.entries[0].artist_path, ==, "/artist/77");
        g_assert_cmpstr(listing.entries[0].album_path, ==, "/album/88");
        g_assert_cmpstr(listing.entries[0].release_date, ==, "2026-01-02");
        g_assert_cmpstr(listing.entries[cap].path, ==, "/artist/1000");
        g_assert_cmpstr(listing.entries[cap].play_path, ==, "/artist/1000/top");
        g_assert_null(listing.entries[cap].release_date);
        g_assert_cmpstr(listing.entries[2 * cap].play_path, ==, "/album/2000");
        g_assert_cmpint(listing.entries[2 * cap].release_kind, ==, GEEZER_RELEASE_ALBUM);
        g_assert_cmpstr(listing.entries[2 * cap].release_date, ==, "2025-03-04");
        g_assert_null(listing.entries[3 * cap].release_date);
        g_assert_cmpstr(listing.entries[3 * cap].path, ==, "/playlist/3000");
        g_assert_cmpstr(listing.entries[3 * cap].subtitle, ==, "Fixture curator");
        geezer_listing_clear(&listing);
        g_assert_false(listing.search_all);
    }
    g_assert_cmpuint(fixture.search_calls, ==, 12);
    g_assert_cmpuint(fixture.common.authentications, ==, 1);
    geezer_service_free(service);
}

static void test_mixed_search_partial_failure(void)
{
    SearchFixture fixture = {.failures = 1u << 1, .expected_query = "test"};
    GeezerService *service = new_search_fixture(&fixture);
    GeezerListing listing = {0};
    GError *error = NULL;
    g_assert_true(geezer_service_browse(service, "/search/all?q=test", 0, 50, &listing, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(listing.length, ==, 18);
    g_assert_true(listing.search_all);
    g_assert_nonnull(listing.notice);
    g_assert_null(strstr(listing.notice, "CANARY"));
    for (gsize i = 0; i < listing.length; ++i)
        g_assert_cmpint(listing.entries[i].kind, !=, GEEZER_ENTITY_ARTIST);
    geezer_listing_clear(&listing);

    fixture.failures = 0;
    fixture.malformed = 1u << 2;
    g_assert_true(geezer_service_browse(service, "/search/all?q=test", 0, 2, &listing, &error));
    g_assert_cmpuint(listing.length, ==, 6);
    g_assert_nonnull(listing.notice);
    for (gsize i = 0; i < listing.length; ++i)
        g_assert_cmpint(listing.entries[i].kind, !=, GEEZER_ENTITY_ALBUM);
    geezer_listing_clear(&listing);

    fixture.malformed = 0;
    fixture.empty = 15;
    g_assert_true(geezer_service_browse(service, "/search/all?q=test", 0, 50, &listing, &error));
    g_assert_cmpuint(listing.length, ==, 0);
    g_assert_true(listing.search_all);
    g_assert_null(listing.notice);
    geezer_listing_clear(&listing);
    fixture.failures = 1u << 1;
    g_assert_true(geezer_service_browse(service, "/search/all?q=test", 0, 50, &listing, &error));
    g_assert_cmpuint(listing.length, ==, 0);
    g_assert_nonnull(listing.notice);
    geezer_listing_clear(&listing);

    fixture.failures = 15;
    g_assert_false(geezer_service_browse(service, "/search/all?q=test", 0, 50, &listing, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_assert_null(strstr(error->message, "CANARY"));
    g_assert_null(listing.entries);
    g_assert_null(listing.title);
    g_assert_null(listing.notice);
    g_assert_false(listing.search_all);
    g_clear_error(&error);
    geezer_service_free(service);
}

static void test_mixed_search_cancellation(void)
{
    for (guint stop = 0; stop <= 4; ++stop) {
        GCancellable *cancel = g_cancellable_new();
        SearchFixture fixture = {.cancel = cancel, .cancel_after = stop};
        GeezerService *service = new_search_fixture(&fixture);
        GeezerListing listing = {0};
        GError *error = NULL;
        if (!stop) g_cancellable_cancel(cancel);
        g_assert_false(geezer_service_browse(service, "/search/all?q=test", 0, 50, &listing, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
        g_assert_cmpuint(fixture.search_calls, ==, stop);
        if (!stop) g_assert_cmpuint(fixture.common.calls, ==, 0);
        g_assert_null(listing.entries);
        g_assert_null(listing.title);
        g_assert_null(listing.notice);
        g_assert_false(listing.search_all);
        g_clear_error(&error);
        geezer_service_free(service);
        g_object_unref(cancel);
    }
    SearchFixture fixture = {.common.reject_auth = TRUE};
    GeezerService *service = new_search_fixture(&fixture);
    GeezerListing listing = {0};
    GError *error = NULL;
    g_assert_false(geezer_service_browse(service, "/search/all?q=test", 0, 50, &listing, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_assert_cmpuint(fixture.search_calls, ==, 0);
    g_assert_cmpuint(fixture.common.authentications, ==, 1);
    g_assert_null(listing.entries);
    g_clear_error(&error);
    geezer_service_free(service);
}

static void test_mixed_search_validation(void)
{
    SearchFixture fixture = {0};
    GeezerService *service = new_search_fixture(&fixture);
    GeezerListing listing = {0};
    GError *error = NULL;
    const gchar *invalid[] = {"/search/all", "/search/all?q=", "/search/all?q=+++",
        "/search/all?q=%E3%80%80", "/search/all?q=%00bad", "/search/all?q=%FF",
        "/search/all?q=%01bad", "/search/all?q=bad%0A", "/search/all/more?q=test"};
    for (guint i = 0; i < G_N_ELEMENTS(invalid); ++i) {
        g_assert_false(geezer_service_browse(service, invalid[i], 0, 50, &listing, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        g_assert_null(listing.entries);
        g_assert_false(listing.search_all);
        g_clear_error(&error);
    }
    g_assert_false(geezer_service_browse(service, "/search/all?q=test", 1, 50, &listing, &error));
    g_clear_error(&error);
    g_assert_false(geezer_service_browse(service, "/search/all?q=test", 0, 0, &listing, &error));
    g_clear_error(&error);
    gchar *long_query = g_strnfill(257, 'x');
    gchar *long_path = g_strconcat("/search/all?q=", long_query, NULL);
    g_assert_false(geezer_service_browse(service, long_path, 0, 50, &listing, &error));
    g_clear_error(&error);
    g_free(long_query); g_free(long_path);
    g_assert_cmpuint(fixture.search_calls, ==, 0);
    g_assert_cmpuint(fixture.common.calls, ==, 0);

    GString *unicode_query = g_string_new(NULL);
    for (guint i = 0; i < 256; ++i) g_string_append(unicode_query, "犬");
    fixture.expected_query = unicode_query->str;
    gchar *escaped = g_uri_escape_string(unicode_query->str, NULL, FALSE);
    gchar *path = g_strconcat("/search/all?q=", escaped, NULL);
    g_assert_true(geezer_service_browse(service, path, 0, 1, &listing, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(listing.length, ==, 4);
    geezer_listing_clear(&listing);
    g_free(path); g_free(escaped);
    g_string_free(unicode_query, TRUE);
    geezer_service_free(service);
}

typedef struct {
    Fixture common;
    const gchar *reply;
    guint history_requests;
    gboolean transport_failure;
    GCancellable *cancel_history;
} RecentsFixture;

static int recents_transport(void *userdata, const char *url, const char *json,
    const char *cookie, unsigned char **out, size_t *length, char *error, size_t error_size)
{
    RecentsFixture *fixture = userdata;
    if (!strstr(url, "method=user.getSongsHistory&")) {
        /* No per-track lookup, media request or listening write belongs to
         * reading this account snapshot. Authentication is the only prelude. */
        g_assert_true(strstr(url, "method=deezer.ping&") ||
                      strstr(url, "method=deezer.getUserData&"));
        return fixture_transport(&fixture->common, url, json, cookie, out, length,
                                 error, error_size);
    }
    ++fixture->history_requests;
    g_assert_nonnull(cookie);
    g_assert_nonnull(strstr(cookie, token));
    g_assert_nonnull(strstr(cookie, "sid=synthetic-session"));
    g_assert_nonnull(strstr(url, "api_token=synthetic-api-token"));
    cJSON *body = geezer_json_parse(json);
    g_assert_true(cJSON_IsObject(body));
    g_assert_cmpint(cJSON_GetArraySize(body), ==, 1);
    g_assert_cmpfloat(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(body, "nb")), ==, 100);
    g_assert_null(cJSON_GetObjectItemCaseSensitive(body, "start"));
    cJSON_Delete(body);
    if (fixture->cancel_history) g_cancellable_cancel(fixture->cancel_history);
    if (fixture->transport_failure) {
        g_snprintf(error, error_size, "Synthetic history transport failure");
        return -1;
    }
    *out = (unsigned char *)g_strdup(fixture->reply);
    *length = strlen((const gchar *)*out);
    return 0;
}

static GeezerService *new_recents_fixture(RecentsFixture *fixture, GCancellable *cancel)
{
    GeezerService *service = new_fixture(&fixture->common, cancel);
    geezer_service_test_set_transport(service, recents_transport, fixture);
    return service;
}

static gchar *recents_snapshot(void)
{
    cJSON *document = cJSON_CreateObject();
    cJSON_AddArrayToObject(document, "error");
    cJSON *results = cJSON_AddObjectToObject(document, "results");
    cJSON *data = cJSON_AddArrayToObject(results, "data");
    const guint ids[] = {901, 700, 901};
    const gchar *titles[] = {"Zulu", "Alpha", "Zulu again"};
    const guint timestamps[] = {1700000003, 1700000001, 1700000002};
    for (guint i = 0; i < G_N_ELEMENTS(ids); ++i) {
        cJSON *track = track_json(ids[i]);
        cJSON_ReplaceItemInObjectCaseSensitive(track, "SNG_TITLE", cJSON_CreateString(titles[i]));
        cJSON_AddNumberToObject(track, "TS", timestamps[i]);
        if (i == 1) {
            cJSON_ReplaceItemInObjectCaseSensitive(track, "SNG_ID", cJSON_CreateString("700"));
            cJSON_ReplaceItemInObjectCaseSensitive(track, "AVAILABLE", cJSON_CreateFalse());
        } else
            cJSON_DeleteItemFromObjectCaseSensitive(track, "PHYSICAL_RELEASE_DATE");
        cJSON_AddItemToArray(data, track);
    }
    cJSON *minimal = cJSON_CreateObject();
    cJSON_AddStringToObject(minimal, "SNG_ID", "12345678901234567890123456789012");
    cJSON_AddItemToArray(data, minimal);
    /* A provider count must not trigger pagination or manufacture rows. */
    cJSON_AddNumberToObject(results, "total", 4000);
    gchar *reply = geezer_json_print(document);
    cJSON_Delete(document);
    return reply;
}

static void test_recents_snapshot_and_collect(void)
{
    g_autofree gchar *reply = recents_snapshot();
    RecentsFixture fixture = {.reply = reply};
    GeezerService *service = new_recents_fixture(&fixture, NULL);
    GeezerListing listing = {0};
    GError *error = NULL;
    g_assert_true(geezer_service_browse(service, "/recents", 0,
                                      GEEZER_RECENTS_MAX_ITEMS, &listing, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(listing.length, ==, 4);
    g_assert_true(listing.playable);
    g_assert_false(listing.has_more);
    g_assert_cmpstr(listing.play_path, ==, "/recents");
    const gchar *paths[] = {"/track/901", "/track/700", "/track/901",
                             "/track/12345678901234567890123456789012"};
    const gchar *titles[] = {"Zulu", "Alpha", "Zulu again", "Untitled track"};
    for (guint i = 0; i < G_N_ELEMENTS(paths); ++i) {
        g_assert_cmpstr(listing.entries[i].path, ==, paths[i]);
        g_assert_cmpstr(listing.entries[i].play_path, ==, paths[i]);
        g_assert_cmpint(listing.entries[i].unavailable, ==, i == 1);
        g_assert_cmpstr(listing.entries[i].title, ==, titles[i]);
        g_assert_cmpint(listing.entries[i].kind, ==, GEEZER_ENTITY_TRACK);
    }
    g_assert_cmpstr(listing.entries[0].subtitle, ==, "Fixture artist");
    g_assert_cmpstr(listing.entries[0].detail, ==, "3:00");
    g_assert_cmpstr(listing.entries[0].album, ==, "Fixture album");
    g_assert_cmpstr(listing.entries[0].artist_path, ==, "/artist/77");
    g_assert_cmpstr(listing.entries[0].album_path, ==, "/album/88");
    g_assert_nonnull(strstr(listing.entries[0].art_uri, "/128x128-"));
    g_assert_null(listing.entries[0].release_date); /* TS is not a release date. */
    g_assert_cmpstr(listing.entries[1].release_date, ==, "2026-01-02");
    g_assert_cmpstr(listing.entries[3].detail, ==, "");
    g_assert_cmpstr(listing.entries[3].art_uri, ==, "");
    g_assert_null(listing.entries[3].artist_path);
    g_assert_null(listing.entries[3].album_path);
    g_assert_null(listing.entries[3].album);
    g_assert_null(listing.notice);
    geezer_listing_clear(&listing);
    g_assert_cmpuint(fixture.history_requests, ==, 1);

    GPtrArray *tracks = geezer_service_collect(service, "/recents", &error);
    g_assert_no_error(error);
    g_assert_nonnull(tracks);
    g_assert_cmpuint(tracks->len, ==, 4);
    for (guint i = 0; i < tracks->len; ++i) {
        GeezerTrack *track = g_ptr_array_index(tracks, i);
        g_assert_cmpstr(track->id, ==, paths[i] + strlen("/track/"));
        g_assert_cmpint(track->unavailable, ==, i == 1);
        g_assert_null(track->media_uri);
    }
    GeezerTrack *first = g_ptr_array_index(tracks, 0);
    GeezerTrack *duplicate = g_ptr_array_index(tracks, 2);
    GeezerTrack *minimal = g_ptr_array_index(tracks, 3);
    g_assert_true(first != duplicate);
    g_assert_cmpstr(first->title, ==, "Zulu");
    g_assert_cmpstr(duplicate->title, ==, "Zulu again");
    g_assert_cmpstr(first->artist, ==, "Fixture artist");
    g_assert_cmpstr(first->album, ==, "Fixture album");
    g_assert_cmpstr(first->artist_path, ==, "/artist/77");
    g_assert_cmpstr(first->album_path, ==, "/album/88");
    g_assert_nonnull(strstr(first->art_uri, "/1024x1024-"));
    g_assert_cmpint(first->duration_us, ==, 180000000);
    g_assert_cmpint(minimal->duration_us, ==, 0);
    g_assert_cmpstr(minimal->art_uri, ==, "");
    g_ptr_array_unref(tracks);
    g_assert_cmpuint(fixture.history_requests, ==, 2);
    g_assert_cmpuint(fixture.common.calls, ==, 2);
    g_assert_cmpuint(fixture.common.authentications, ==, 1);
    geezer_service_free(service);
}

static void test_recents_requires_listener(gconstpointer rebind)
{
    g_autofree gchar *reply = recents_snapshot();
    RecentsFixture fixture = {.reply = reply};
    GeezerService *service = geezer_service_new(token, NULL, NULL, NULL);
    geezer_service_test_set_transport(service, recents_transport, &fixture);
    GError *error = NULL;
    if (rebind) {
        g_assert_true(geezer_service_authenticate(service, NULL, &error));
        g_assert_no_error(error);
        g_assert_true(geezer_service_rebind(service, token, "MP3_128", NULL, NULL));
    }
    g_assert_null(geezer_service_collect(service, "/recents", &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_clear_error(&error);
    g_assert_cmpuint(fixture.history_requests, ==, 0);
    g_assert_false(geezer_service_rebind(service, token, "MP3_128", NULL, NULL));
    geezer_service_free(service);
}

static void test_recents_bounds_and_offset(void)
{
    g_autofree gchar *reply = track_page(0, 137, 137, FALSE);
    RecentsFixture fixture = {.reply = reply};
    GeezerService *service = new_recents_fixture(&fixture, NULL);
    GeezerListing listing = {0};
    GError *error = NULL;
    const gsize limits[] = {1, 50, GEEZER_RECENTS_MAX_ITEMS, 1000};
    for (guint i = 0; i < G_N_ELEMENTS(limits); ++i) {
        gsize expected = MIN(limits[i], GEEZER_RECENTS_MAX_ITEMS);
        g_assert_true(geezer_service_browse(service, "/recents", 0, limits[i], &listing, &error));
        g_assert_no_error(error);
        g_assert_cmpuint(listing.length, ==, expected);
        g_assert_false(listing.has_more);
        g_assert_cmpstr(listing.entries[0].path, ==, "/track/1000");
        g_autofree gchar *last = g_strdup_printf("/track/%zu", 1000 + expected - 1);
        g_assert_cmpstr(listing.entries[expected - 1].path, ==, last);
        geezer_listing_clear(&listing);
        g_assert_cmpuint(fixture.history_requests, ==, i + 1);
    }
    GPtrArray *tracks = geezer_service_collect(service, "/recents", &error);
    g_assert_no_error(error);
    g_assert_cmpuint(tracks->len, ==, GEEZER_RECENTS_MAX_ITEMS);
    g_assert_cmpstr(((GeezerTrack *)g_ptr_array_index(tracks, 99))->id, ==, "1099");
    g_ptr_array_unref(tracks);
    g_assert_cmpuint(fixture.history_requests, ==, G_N_ELEMENTS(limits) + 1);
    geezer_service_free(service);

    fixture = (RecentsFixture){.reply = "must not be requested"};
    service = new_recents_fixture(&fixture, NULL);
    const gsize offsets[] = {1, 50, 100, 1000};
    for (guint i = 0; i < G_N_ELEMENTS(offsets); ++i) {
        g_assert_true(geezer_service_browse(service, "/recents", offsets[i], 100, &listing, &error));
        g_assert_no_error(error);
        g_assert_cmpuint(listing.length, ==, 0);
        g_assert_null(listing.entries);
        g_assert_false(listing.has_more);
        g_assert_true(listing.playable);
        g_assert_cmpstr(listing.play_path, ==, "/recents");
        geezer_listing_clear(&listing);
    }
    g_assert_false(geezer_service_browse(service, "/recents/7", 0, 100, &listing, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_clear_error(&error);
    g_assert_null(geezer_service_collect(service, "/recents/7", &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_clear_error(&error);
    g_assert_cmpuint(fixture.history_requests, ==, 0);
    g_assert_cmpuint(fixture.common.calls, ==, 0);
    geezer_service_free(service);
}

static void test_recents_empty(void)
{
    RecentsFixture fixture = {.reply = "{\"error\":[],\"results\":{\"data\":[],\"total\":0}}"};
    GeezerService *service = new_recents_fixture(&fixture, NULL);
    GeezerListing listing = {0};
    GError *error = NULL;
    g_assert_true(geezer_service_browse(service, "/recents", 0, 100, &listing, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(listing.length, ==, 0);
    g_assert_null(listing.entries);
    g_assert_true(listing.playable);
    g_assert_false(listing.has_more);
    g_assert_null(listing.notice);
    geezer_listing_clear(&listing);
    /* An empty history is a valid view, but not a queue to start playing. */
    g_assert_null(geezer_service_collect(service, "/recents", &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_clear_error(&error);
    g_assert_cmpuint(fixture.history_requests, ==, 2);
    g_assert_cmpuint(fixture.common.calls, ==, 2);
    geezer_service_free(service);
}

static void assert_recents_bad_response(const gchar *reply)
{
    for (guint collect = 0; collect < 2; ++collect) {
        RecentsFixture fixture = {.reply = reply};
        GeezerService *service = new_recents_fixture(&fixture, NULL);
        GeezerListing listing = {0};
        GError *error = NULL;
        if (collect)
            g_assert_null(geezer_service_collect(service, "/recents", &error));
        else {
            g_assert_false(geezer_service_browse(service, "/recents", 0, 100, &listing, &error));
            g_assert_cmpuint(listing.length, ==, 0);
            g_assert_null(listing.entries);
            g_assert_null(listing.play_path);
        }
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        g_assert_null(strstr(error->message, "CANARY"));
        g_assert_null(strstr(error->message, token));
        g_assert_null(strstr(error->message, "https://"));
        g_assert_cmpuint(strlen(error->message), <, 512);
        g_clear_error(&error);
        g_assert_cmpuint(fixture.history_requests, ==, 1);
        g_assert_cmpuint(fixture.common.calls, ==, 2);
        geezer_service_free(service);
    }
}

static void test_recents_malformed_and_errors(void)
{
    const gchar *malformed[] = {
        "not-json-private-CANARY",
        "[]", "null", "{}",
        "{\"results\":null}",
        "{\"results\":{\"data\":null}}",
        "{\"results\":{\"data\":{}}}",
        "{\"results\":[{\"data\":[]}]}",
        "{\"results\":{\"data\":[{\"SNG_ID\":7},null]}}",
        "{\"results\":{\"data\":[{\"SNG_ID\":7},\"private-CANARY\"]}}",
        "{\"results\":{\"data\":[{\"SNG_ID\":7},{}]}}",
        "{\"results\":{\"data\":[{\"SNG_ID\":7},{\"id\":8}]}}",
        "{\"error\":{\"private-CANARY\":\"https://audio.invalid/private-CANARY\"},"
          "\"results\":{\"data\":[{\"SNG_ID\":7}]}}"
    };
    for (guint i = 0; i < G_N_ELEMENTS(malformed); ++i)
        assert_recents_bad_response(malformed[i]);
    const gchar *bad_ids[] = {"null", "true", "false", "{}", "[]", "0", "-1", "1.5",
        "9007199254740992", "\"\"", "\"0\"", "\"-1\"", "\"+1\"", "\"1.5\"", "\"1e3\"",
        "\"17 \"", "\"https://audio.invalid/private-CANARY\"", "\"123456789012345678901234567890123\""};
    for (guint i = 0; i < G_N_ELEMENTS(bad_ids); ++i) {
        g_autofree gchar *reply = g_strdup_printf(
            "{\"results\":{\"data\":[{\"SNG_ID\":7},{\"SNG_ID\":%s}]}}", bad_ids[i]);
        assert_recents_bad_response(reply);
    }
    /* Capping a response must not conceal a malformed row beyond the cap. */
    g_autofree gchar *oversupplied = track_page(0, 103, 103, FALSE);
    cJSON *document = geezer_json_parse(oversupplied);
    cJSON *data = cJSON_GetObjectItemCaseSensitive(
        cJSON_GetObjectItemCaseSensitive(document, "results"), "data");
    cJSON_ReplaceItemInObjectCaseSensitive(cJSON_GetArrayItem(data, 102),
                                          "SNG_ID", cJSON_CreateNumber(0));
    g_autofree gchar *bad_tail = geezer_json_print(document);
    cJSON_Delete(document);
    assert_recents_bad_response(bad_tail);

    for (guint reject_auth = 0; reject_auth < 2; ++reject_auth) {
        RecentsFixture fixture = {.common = {.reject_auth = reject_auth},
                                   .transport_failure = TRUE};
        GeezerService *service = new_recents_fixture(&fixture, NULL);
        GeezerListing listing = {0};
        GError *error = NULL;
        g_assert_false(geezer_service_browse(service, "/recents", 0, 100, &listing, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        g_clear_error(&error);
        g_assert_cmpuint(listing.length, ==, 0);
        g_assert_null(listing.entries);
        g_assert_cmpuint(fixture.history_requests, ==, reject_auth ? 0 : 1);
        g_assert_cmpuint(fixture.common.calls, ==, 2);
        geezer_service_free(service);
    }
}

static void test_recents_cancellation(void)
{
    g_autofree gchar *reply = recents_snapshot();
    g_autoptr(GCancellable) cancel = g_cancellable_new();
    for (guint during_response = 0; during_response < 2; ++during_response) {
        for (guint collect = 0; collect < 2; ++collect) {
            g_cancellable_reset(cancel);
            if (!during_response) g_cancellable_cancel(cancel);
            RecentsFixture fixture = {.reply = reply,
                .cancel_history = during_response ? cancel : NULL};
            GeezerService *service = new_recents_fixture(&fixture, cancel);
            GeezerListing listing = {0};
            GError *error = NULL;
            if (collect)
                g_assert_null(geezer_service_collect(service, "/recents", &error));
            else {
                g_assert_false(geezer_service_browse(service, "/recents", 0, 100, &listing, &error));
                g_assert_cmpuint(listing.length, ==, 0);
                g_assert_null(listing.entries);
            }
            g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
            g_clear_error(&error);
            g_assert_cmpuint(fixture.history_requests, ==, during_response ? 1 : 0);
            g_assert_cmpuint(fixture.common.calls, ==, during_response ? 2 : 0);
            geezer_service_free(service);
        }
    }
}

typedef struct {
    RecentsFixture history;
    const gchar *expected_ids, *albums; /* NULL albums simulates a failed batch. */
    GCancellable *cancel_batch;
    guint batch_requests;
} HomeFixture;

static int home_transport(void *userdata, const char *url, const char *json,
    const char *cookie, unsigned char **out, size_t *length, char *error, size_t error_size)
{
    HomeFixture *fixture = userdata;
    Fixture *common = &fixture->history.common;
    if (!strcmp(url, anonymous_auth_url)) {
        g_assert_cmpuint(fixture->history.history_requests, ==, 1);
        g_assert_cmpuint(common->anonymous_requests, ==, 0);
        return fixture_transport(common, url, json, cookie, out, length, error, error_size);
    }
    if (strcmp(url, catalogue_url))
        return recents_transport(&fixture->history, url, json, cookie, out, length, error, error_size);

    g_assert_cmpuint(common->anonymous_requests, ==, 1);
    g_assert_cmpuint(fixture->batch_requests, ==, 0);
    ++fixture->batch_requests;
    g_assert_null(cookie);
    g_assert_nonnull(json);
    g_assert_null(strstr(json, token));
    g_assert_null(strstr(json, "synthetic-api-token"));
    g_assert_null(strstr(json, "synthetic-session"));
    g_assert_null(strstr(json, "header.fixture.signature"));
    cJSON *body = geezer_json_parse(json);
    const gchar *query = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(body, "query"));
    g_assert_nonnull(query);
    g_auto(GStrv) words = g_strsplit_set(query, " \t\r\n,", -1);
    g_autofree gchar *compact = g_strjoinv("", words);
    g_assert_true(g_str_has_prefix(compact, "queryGeezerHomeAlbums("));
    g_assert_nonnull(strstr(compact, "albumsByIds(ids:$ids){id"));
    g_assert_nonnull(strstr(compact, "releaseDate"));
    g_assert_nonnull(strstr(compact, "contributors(first:1roles:[MAIN]){edges{node{...onArtist{idname}}}}"));
    const cJSON *variables = cJSON_GetObjectItemCaseSensitive(body, "variables");
    const cJSON *ids = cJSON_GetObjectItemCaseSensitive(variables, "ids");
    g_assert_true(cJSON_IsArray(ids));
    g_assert_cmpint(cJSON_GetArraySize(ids), >, 0);
    g_assert_cmpint(cJSON_GetArraySize(ids), <=, 8);
    const gchar *requested[9] = {NULL};
    guint n = 0;
    const cJSON *id;
    cJSON_ArrayForEach(id, ids) {
        g_assert_true(cJSON_IsString(id));
        g_assert_false(g_strv_contains(requested, id->valuestring));
        requested[n++] = id->valuestring;
    }
    if (fixture->expected_ids) {
        g_auto(GStrv) expected = g_strsplit(fixture->expected_ids, " ", -1);
        g_assert_cmpuint(n, ==, g_strv_length(expected));
        for (guint i = 0; expected[i]; ++i) g_assert_true(g_strv_contains(requested, expected[i]));
    }
    cJSON_Delete(body);
    if (fixture->cancel_batch) g_cancellable_cancel(fixture->cancel_batch);
    if (!fixture->albums) {
        g_strlcpy(error, "Synthetic Home lookup failure", error_size);
        return -1;
    }
    *out = (unsigned char *)g_strdup_printf("{\"data\":{\"albumsByIds\":%s}}", fixture->albums);
    *length = strlen((const char *)*out);
    return 0;
}

static GeezerService *new_home_fixture(HomeFixture *fixture, GCancellable *cancel)
{
    GeezerService *service = new_fixture(&fixture->history.common, cancel);
    geezer_service_test_set_transport(service, home_transport, fixture);
    return service;
}

static void assert_home_requests(const HomeFixture *fixture, guint histories, guint batches)
{
    g_assert_cmpuint(fixture->history.history_requests, ==, histories);
    g_assert_cmpuint(fixture->history.common.anonymous_requests, ==, 1);
    g_assert_cmpuint(fixture->history.common.calls, ==, 3); /* Account prelude plus anonymous auth. */
    g_assert_cmpuint(fixture->batch_requests, ==, batches);
}

static void test_home_preview(void)
{
    HomeFixture fixture = {.history.reply = "{\"results\":{\"data\":["
        "{\"SNG_ID\":1,\"ALB_TITLE\":\"No ID\",\"id\":8},"
        "{\"SNG_ID\":2,\"ALB_ID\":1.5,\"album\":{\"id\":\"bad\"}},"
        "{\"SNG_ID\":3,\"ALB_ID\":\"0091\",\"ALB_TITLE\":\"Shared title\",\"ART_NAME\":\"Guest\",\"ART_ID\":42,"
          "\"ALB_PICTURE\":\"abcdef0123456789abcdef0123456789\"},"
        "{\"SNG_ID\":4,\"ALB_ID\":0,\"album\":{\"id\":17,\"title\":\"Shared title\",\"release_date\":\"2001-04-12\","
          "\"artist\":{\"id\":7,\"name\":\"Album credit\"},"
          "\"cover_medium\":\"https://cdn-images.dzcdn.net/images/cover/0123456789abcdef0123456789abcdef/250x250.jpg\"}},"
        "{\"SNG_ID\":3,\"ALB_ID\":91,\"ALB_TITLE\":\"Later title\","
          "\"album\":{\"id\":\"00091\",\"artist\":{\"id\":9,\"name\":\"First album credit\"}}},"
        "{\"SNG_ID\":5,\"ALB_ID\":33,\"SNG_TITLE\":\"Not an album title\","
          "\"ART_ID\":42,\"ART_NAME\":\"Track guest\",\"PHYSICAL_RELEASE_DATE\":\"2020-10-03\"},"
        "{\"SNG_ID\":6,\"album\":{\"id\":\"00017\"}},"
        "{\"SNG_ID\":7,\"album\":{\"id\":22}},{\"SNG_ID\":8,\"album\":{\"id\":6,\"release_date\":\"2003-04-05\"}},{\"SNG_ID\":9,\"ALB_ID\":19},"
        "{\"SNG_ID\":10,\"ALB_ID\":71},{\"SNG_ID\":11,\"ALB_ID\":14},{\"SNG_ID\":12,\"ALB_ID\":55},"
        /* The ninth album cannot displace a card, but later rows can still fill gaps. */
        "{\"SNG_ID\":13,\"ALB_ID\":91,\"ALB_PICTURE\":\"0123456789abcdef0123456789abcdef\",\"album\":{\"id\":91,"
          "\"title\":\"Replacement title\",\"release_date\":\"1995-06-07\",\"artist\":{\"id\":8,\"name\":\"Later credit\"}}},"
        "{\"SNG_ID\":14,\"album\":{\"id\":17,\"release_date\":\"2010-01-02\"}},"
        "{\"SNG_ID\":15,\"album\":{\"id\":33},\"artist\":{\"id\":43,\"name\":\"Another guest\"},\"release_date\":\"2021-03-04\"},"
        "{\"SNG_ID\":16,\"ALB_ID\":22,\"ALB_TITLE\":\"Late title\",\"ALB_PICTURE\":\"0123456789abcdef0123456789abcdef\","
          "\"album\":{\"id\":22,\"ART_NAME\":\"Named only\",\"artist\":{\"id\":8,\"name\":\"Other credit\"}}}]}}",
        .expected_ids = "33 22 6 19 71 14",
        .albums = "[{\"id\":\"22\",\"releaseDate\":\"1997-02-03\",\"contributors\":{\"edges\":[{\"node\":{\"id\":\"70\",\"name\":\"Different credit\"}}]}},"
                   "{\"id\":\"6\",\"releaseDate\":\"1999-01-02\",\"contributors\":{\"edges\":[{\"node\":{\"id\":\"71\",\"name\":\"Main credit\"}}]}}]"};
    GeezerService *service = new_home_fixture(&fixture, NULL);
    GeezerListing listing = {0};
    GError *error = NULL;
    g_assert_true(geezer_service_browse(service, "/", 0, 50, &listing, &error));
    g_assert_no_error(error);
    g_assert_true(geezer_service_enrich_albums(service, &listing, TRUE, &error));
    g_assert_no_error(error);
    g_assert_cmpstr(listing.title, ==, "Home");
    const gchar *paths[] = {"/album/91", "/album/17", "/album/33", "/album/22",
                            "/album/6", "/album/19", "/album/71", "/album/14"};
    g_assert_cmpuint(listing.length, ==, G_N_ELEMENTS(paths));
    g_assert_false(listing.playable);
    g_assert_false(listing.has_more);
    g_assert_null(listing.play_path);
    g_assert_null(listing.notice);
    for (gsize i = 0; i < listing.length; ++i) {
        g_assert_cmpstr(listing.entries[i].path, ==, paths[i]);
        g_assert_cmpstr(listing.entries[i].play_path, ==, paths[i]);
        g_assert_cmpint(listing.entries[i].kind, ==, GEEZER_ENTITY_ALBUM);
    }
    g_assert_cmpstr(listing.entries[0].title, ==, "Shared title");
    g_assert_cmpstr(listing.entries[1].title, ==, "Shared title");
    g_assert_cmpstr(listing.entries[2].title, ==, "Untitled album");
    g_assert_cmpstr(listing.entries[2].subtitle, ==, "");
    g_assert_null(listing.entries[2].artist_path);
    g_assert_null(listing.entries[2].release_date);
    g_assert_cmpstr(listing.entries[2].detail, ==, "");
    g_assert_cmpstr(listing.entries[3].title, ==, "Late title");
    g_assert_cmpstr(listing.entries[3].art_uri, ==, listing.entries[1].art_uri);
    g_assert_cmpstr(listing.entries[3].subtitle, ==, "Named only");
    g_assert_null(listing.entries[3].artist_path);
    g_assert_cmpstr(listing.entries[3].release_date, ==, "1997-02-03");
    assert_album_detail(listing.entries[3].detail, "1997-02-03", NULL);
    g_assert_cmpstr(listing.entries[4].subtitle, ==, "Main credit");
    g_assert_cmpstr(listing.entries[4].artist_path, ==, "/artist/71");
    g_assert_cmpstr(listing.entries[4].release_date, ==, "2003-04-05");
    assert_album_detail(listing.entries[4].detail, "2003-04-05", NULL);
    g_assert_cmpstr(listing.entries[0].subtitle, ==, "First album credit");
    g_assert_cmpstr(listing.entries[0].artist_path, ==, "/artist/9");
    g_autofree gchar *late_date = geezer_release_date_label("1995-06-07");
    g_assert_cmpstr(listing.entries[0].release_date, ==, "1995-06-07");
    g_assert_cmpstr(listing.entries[0].detail, ==, late_date);
    g_assert_cmpstr(listing.entries[1].subtitle, ==, "Album credit");
    g_assert_cmpstr(listing.entries[1].artist_path, ==, "/artist/7");
    g_autofree gchar *date = geezer_release_date_label("2001-04-12");
    g_assert_cmpstr(listing.entries[1].release_date, ==, "2001-04-12");
    g_assert_cmpstr(listing.entries[1].detail, ==, date);
    g_assert_cmpstr(listing.entries[0].art_uri, ==,
        "https://e-cdn-images.dzcdn.net/images/cover/abcdef0123456789abcdef0123456789/128x128-000000-80-0-0.jpg");
    g_assert_cmpstr(listing.entries[1].art_uri, ==,
        "https://e-cdn-images.dzcdn.net/images/cover/0123456789abcdef0123456789abcdef/128x128-000000-80-0-0.jpg");
    geezer_listing_clear(&listing);
    assert_home_requests(&fixture, 1, 1);
    g_assert_true(geezer_service_browse(service, "/", 0, 2, &listing, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(listing.length, ==, 2);
    g_assert_cmpstr(listing.entries[1].path, ==, paths[1]);
    g_assert_cmpstr(listing.entries[0].release_date, ==, "1995-06-07");
    g_assert_false(listing.has_more);
    geezer_listing_clear(&listing);
    assert_home_requests(&fixture, 2, 1); /* Both selected cards were already complete. */
    g_assert_true(geezer_service_browse(service, "/", 1, 50, &listing, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(listing.length, ==, 0);
    g_assert_false(listing.has_more);
    geezer_listing_clear(&listing);
    g_assert_null(geezer_service_collect(service, "/", &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_clear_error(&error);
    assert_home_requests(&fixture, 2, 1);
    geezer_service_free(service);
}

static void test_home_snapshot_bounds(void)
{
    /* Oversupplied rows must neither add cards nor enrich the retained prefix. */
    GString *json = g_string_new("{\"results\":{\"total\":500,\"data\":[");
    for (guint i = 1; i < 100; ++i)
        g_string_append_printf(json, "{\"SNG_ID\":%u,\"ALB_ID\":81},", i);
    g_string_append(json, "{\"SNG_ID\":100,\"ALB_ID\":14},{\"SNG_ID\":101,\"ALB_ID\":35},"
        "{\"SNG_ID\":102,\"album\":{\"id\":81,\"release_date\":\"2004-02-03\"}}]}}");
    HomeFixture fixture = {.history.reply = json->str, .expected_ids = "81 14", .albums = "[]"};
    GeezerService *service = new_home_fixture(&fixture, NULL);
    GeezerListing listing = {0};
    GError *error = NULL;
    g_assert_true(geezer_service_browse(service, "/", 0, 50, &listing, &error));
    g_assert_no_error(error);
    g_assert_true(geezer_service_enrich_albums(service, &listing, TRUE, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(listing.length, ==, 2);
    g_assert_cmpstr(listing.entries[0].path, ==, "/album/81");
    g_assert_null(listing.entries[0].release_date);
    g_assert_cmpstr(listing.entries[1].path, ==, "/album/14");
    g_assert_false(listing.has_more);
    g_assert_null(listing.notice);
    assert_home_requests(&fixture, 1, 1);
    geezer_listing_clear(&listing);
    geezer_service_free(service);
    g_string_free(json, TRUE);
}

static void test_home_conflicting_album_ids(void)
{
    HomeFixture fixture = {.albums = "[]", .history.reply = "{\"results\":{\"data\":["
        "{\"SNG_ID\":1,\"ALB_ID\":42},"
        "{\"SNG_ID\":2,\"ALB_ID\":41,\"album\":{\"id\":42,\"title\":\"Nested title\","
          "\"artist\":{\"name\":\"Nested credit\",\"id\":7},\"release_date\":\"2002-03-04\","
          "\"cover_medium\":\"https://cdn-images.dzcdn.net/images/cover/0123456789abcdef0123456789abcdef/250x250.jpg\"}},"
        "{\"SNG_ID\":3,\"ALB_ID\":41},"
        "{\"SNG_ID\":4,\"ALB_ID\":41,\"ALB_TITLE\":\"Flat title\",\"ALB_PICTURE\":\"abcdef0123456789abcdef0123456789\","
          "\"album\":{\"id\":42,\"artist\":{\"name\":\"Nested credit\",\"id\":7},\"release_date\":\"2002-03-04\"}}]}}"};
    GeezerService *service = new_home_fixture(&fixture, NULL);
    GeezerListing listing = {0};
    GError *error = NULL;
    g_assert_true(geezer_service_browse(service, "/", 0, 50, &listing, &error));
    g_assert_no_error(error);
    g_assert_true(geezer_service_enrich_albums(service, &listing, TRUE, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(listing.length, ==, 2);
    const GeezerEntry *nested = &listing.entries[0], *flat = &listing.entries[1];
    g_assert_cmpstr(nested->path, ==, "/album/42");
    g_assert_cmpstr(flat->path, ==, "/album/41");
    /* Both IDs have uncontested sightings. A conflicting row may be ignored;
     * what it must never do is lend either ID the other one's metadata. */
    g_assert_cmpstr(nested->title, !=, "Flat title");
    g_assert_null(strstr(nested->art_uri, "abcdef0123456789abcdef0123456789"));
    g_assert_cmpstr(flat->title, !=, "Nested title");
    g_assert_null(strstr(flat->art_uri, "0123456789abcdef0123456789abcdef"));
    g_assert_cmpstr(flat->subtitle, ==, "");
    g_assert_null(flat->artist_path);
    g_assert_cmpstr(flat->detail, ==, "");
    g_assert_null(flat->release_date);
    assert_home_requests(&fixture, 1, 1);
    geezer_listing_clear(&listing);
    geezer_service_free(service);
}

static const gchar home_flat_history[] = "{\"results\":{\"data\":["
    "{\"SNG_ID\":1,\"ALB_ID\":81,\"ALB_TITLE\":\"History title\",\"ART_ID\":8,\"ART_NAME\":\"Track guest\","
      "\"PHYSICAL_RELEASE_DATE\":\"2021-09-10\",\"ALB_PICTURE\":\"abcdef0123456789abcdef0123456789\"},"
    "{\"SNG_ID\":2,\"ALB_ID\":17},{\"SNG_ID\":3,\"ALB_ID\":\"0081\"},{\"SNG_ID\":4,\"ALB_ID\":24},"
    "{\"SNG_ID\":5,\"ALB_ID\":93},{\"SNG_ID\":6,\"ALB_ID\":35},{\"SNG_ID\":7,\"ALB_ID\":60},"
    "{\"SNG_ID\":8,\"ALB_ID\":76},{\"SNG_ID\":9,\"ALB_ID\":48},{\"SNG_ID\":10,\"ALB_ID\":99}]}}";

static void test_home_album_batch(void)
{
    HomeFixture fixture = {.history.reply = home_flat_history, .expected_ids = "81 17 24 93 35 60 76 48",
        .albums = "[{\"id\":\"48\",\"releaseDate\":\"2000-12-31\"},"
            "{\"id\":\"93\",\"releaseDate\":\"1991-02-03\",\"contributors\":{\"edges\":[{\"node\":{\"id\":\"11\",\"name\":\"First\"}}]}},"
            "{\"id\":\"99\",\"releaseDate\":\"1950-01-01\",\"contributors\":{\"edges\":[{\"node\":{\"id\":\"12\",\"name\":\"Off page\"}}]}},"
            "{\"id\":\"24\",\"releaseDate\":\"2002-03-04\",\"contributors\":{\"edges\":[{\"node\":null}]}},"
            "{\"id\":\"81\",\"releaseDate\":\"1980-05-16T00:00:00.000Z\",\"contributors\":{\"edges\":[{\"node\":{\"id\":\"13\",\"name\":\"Album artist\"}}]}},"
            "{\"id\":\"93\",\"releaseDate\":\"1992-02-03\",\"contributors\":{\"edges\":[{\"node\":{\"id\":\"14\",\"name\":\"Second\"}}]}},"
            "{\"id\":\"17\",\"releaseDate\":\"2001-02-30\",\"contributors\":{\"edges\":[{\"node\":{\"id\":\"15\",\"name\":\"Artist only\"}}]}}]"};
    const struct { const gchar *path, *artist, *link, *date; } expected[] = {
        {"/album/81", "Album artist", "/artist/13", "1980-05-16"},
        {"/album/17", "Artist only", "/artist/15", NULL},
        {"/album/24", "", NULL, "2002-03-04"},
        {"/album/93", "", NULL, NULL}, /* Both fields conflict; neither row wins. */
        {"/album/35", "", NULL, NULL}, {"/album/60", "", NULL, NULL},
        {"/album/76", "", NULL, NULL}, {"/album/48", "", NULL, "2000-12-31"}
    };
    GeezerService *service = new_home_fixture(&fixture, NULL);
    GeezerListing listing = {0};
    GError *error = NULL;
    g_assert_true(geezer_service_browse(service, "/", 0, 50, &listing, &error));
    g_assert_no_error(error);
    g_assert_true(geezer_service_enrich_albums(service, &listing, TRUE, &error));
    g_assert_no_error(error);
    g_assert_null(listing.notice);
    g_assert_false(listing.has_more);
    g_assert_cmpuint(listing.length, ==, G_N_ELEMENTS(expected));
    for (guint i = 0; i < G_N_ELEMENTS(expected); ++i) {
        const GeezerEntry *card = &listing.entries[i];
        g_assert_cmpstr(card->path, ==, expected[i].path);
        g_assert_cmpstr(card->play_path, ==, expected[i].path);
        g_assert_cmpstr(card->subtitle, ==, expected[i].artist);
        g_assert_cmpstr(card->artist_path, ==, expected[i].link);
        g_assert_cmpstr(card->release_date, ==, expected[i].date);
        assert_album_detail(card->detail, expected[i].date, NULL);
    }
    g_assert_cmpstr(listing.entries[0].title, ==, "History title");
    g_assert_nonnull(strstr(listing.entries[0].art_uri, "/cover/abcdef0123456789abcdef0123456789/"));
    assert_home_requests(&fixture, 1, 1);
    geezer_listing_clear(&listing);
    geezer_service_free(service);
}

static void test_home_album_lookup_fallback(void)
{
    const struct { const gchar *name; gboolean batch, cancel; } cases[] = {
        {"unusable token", FALSE, FALSE}, {"failed batch", TRUE, FALSE},
        {"cancel during token", FALSE, TRUE}, {"cancel during batch", TRUE, TRUE}
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        g_test_message("%s", cases[i].name);
        g_autoptr(GCancellable) cancel = g_cancellable_new();
        HomeFixture fixture = {.history.reply = home_flat_history, .expected_ids = "81"};
        if (cases[i].cancel) {
            if (cases[i].batch) fixture.cancel_batch = cancel;
            else fixture.history.common.cancel_anonymous_auth = cancel;
            fixture.albums = "[{\"id\":\"81\",\"releaseDate\":\"1980-05-16\"}]";
        } else if (!cases[i].batch) fixture.history.common.anonymous_auth_json = "{}";
        GeezerService *service = new_home_fixture(&fixture, cancel);
        GeezerListing listing = {0};
        GError *error = NULL;
        g_assert_true(geezer_service_browse(service, "/", 0, 1, &listing, &error));
        g_assert_no_error(error);
        g_assert_cmpuint(fixture.batch_requests, ==, 0);
        gboolean ok = geezer_service_enrich_albums(service, &listing, TRUE, &error);
        if (cases[i].cancel) {
            g_assert_false(ok);
            g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
            g_clear_error(&error);
            g_assert_cmpuint(listing.length, ==, 1);
            g_assert_cmpstr(listing.entries[0].title, ==, "History title");
            g_assert_null(listing.entries[0].release_date);
        } else {
            g_assert_true(ok);
            g_assert_no_error(error);
            g_assert_cmpuint(listing.length, ==, 1);
            const GeezerEntry *card = &listing.entries[0];
            g_assert_cmpstr(card->path, ==, "/album/81");
            g_assert_cmpstr(card->play_path, ==, card->path);
            g_assert_cmpstr(card->title, ==, "History title");
            g_assert_cmpstr(card->subtitle, ==, "");
            g_assert_null(card->artist_path);
            g_assert_null(card->release_date);
            g_assert_cmpstr(card->detail, ==, "");
        }
        g_assert_null(listing.notice);
        assert_home_requests(&fixture, 1, cases[i].batch);
        geezer_listing_clear(&listing);
        geezer_service_free(service);
    }
}

static void test_home_empty_failure_and_cancel(void)
{
    const struct { const gchar *reply; gboolean unavailable; } cases[] = {
        {"{\"error\":[],\"results\":{\"data\":[]}}", FALSE},
        {"{\"results\":{\"data\":[{\"SNG_ID\":17},{\"SNG_ID\":18,\"ALB_ID\":\"000\"}]}}", FALSE},
        {"{\"error\":[\"private-CANARY\"]}", TRUE},
        {"{\"results\":{\"data\":[{\"SNG_ID\":17,\"ALB_ID\":42},{\"SNG_ID\":0}]}}", TRUE},
        {"not-json", TRUE}
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        RecentsFixture fixture = {.reply = cases[i].reply};
        GeezerService *service = new_recents_fixture(&fixture, NULL);
        GeezerListing listing = {0};
        GError *error = NULL;
        g_assert_true(geezer_service_browse(service, "/", 0, 50, &listing, &error));
        g_assert_no_error(error);
        g_assert_cmpuint(listing.length, ==, 0);
        g_assert_cmpstr(listing.title, ==, "Home");
        if (cases[i].unavailable) {
            g_assert_nonnull(listing.notice);
            g_assert_null(strstr(listing.notice, "CANARY"));
        } else g_assert_null(listing.notice);
        g_assert_false(listing.playable);
        g_assert_false(listing.has_more);
        geezer_listing_clear(&listing);
        geezer_service_free(service);
    }
    g_autoptr(GCancellable) cancel = g_cancellable_new();
    for (guint during = 0; during < 2; ++during) {
        g_cancellable_reset(cancel);
        if (!during) g_cancellable_cancel(cancel);
        RecentsFixture fixture = {.reply = cases[0].reply, .cancel_history = during ? cancel : NULL};
        GeezerService *service = new_recents_fixture(&fixture, cancel);
        GeezerListing listing = {0};
        GError *error = NULL;
        g_assert_false(geezer_service_browse(service, "/", 0, 50, &listing, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
        g_clear_error(&error);
        g_assert_null(listing.title);
        g_assert_null(listing.notice);
        g_assert_null(listing.entries);
        g_assert_cmpuint(fixture.history_requests, ==, during);
        geezer_service_free(service);
    }
}

static void test_flow_choices(void)
{
    Fixture fixture = {.discovery_page = "{\"results\":{\"sections\":[null,{\"items\":{}},{\"items\":["
        "{\"type\":\"album\",\"id\":\"album\",\"title\":\"Ignore\"},"
        "{\"type\":\"flow\",\"id\":\"default\",\"title\":\"Flow\"},"
        "{\"type\":\"flow\",\"id\":\"DEFAULT\",\"title\":\"Flow\"},"
        "{\"type\":\"flow\",\"id\":\"Chill-2\",\"title\":\"Café & <calm>\",\"picture\":\"unused\","
            "\"data\":{\"id\":\"wrong\",\"title\":\"Wrong\"}},"
        "{\"type\":\"flow\",\"data\":{\"id\":\"genre_007\",\"title\":\"Électro\"}}]},"
        "{\"items\":[{\"type\":\"flow\",\"id\":\"Chill-2\",\"title\":\"Duplicate\"},"
        "{\"type\":\"flow\",\"id\":\"chill-2\",\"data\":{\"title\":\"Quiet\"}},"
        "{\"data\":{\"type\":\"flow\",\"id\":\"nested\",\"title\":\"Nested type\"}},"
        "{\"type\":\"flow\",\"id\":7.5,\"title\":\"Number\",\"data\":{\"id\":\"fallback\"}},"
        "{\"type\":\"flow\",\"id\":\"x\",\"title\":false},"
        "{\"type\":\"flow\",\"id\":\"a/b\",\"title\":\"Extra path\"},"
        "{\"type\":\"flow\",\"id\":\"a?q=x\",\"title\":\"Query\"},"
        "{\"type\":\"flow\",\"id\":\"x\",\"title\":\"  \"},"
        "{\"type\":\"flow\",\"id\":\"y\",\"title\":\"\xff\"},"
        "{\"type\":\"flow\",\"id\":\"z\"},{\"type\":\"flow\",\"title\":\"Missing ID\"}]}]}}"};
    GeezerService *service = new_fixture(&fixture, NULL);
    GeezerListing choices = {0};
    GError *error = NULL;
    g_assert_true(geezer_service_home_discovery(service, "42", &choices, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(fixture.authentications, ==, 1);
    g_assert_cmpuint(fixture.calls, ==, 3); /* Ping, authentication, one page. */
    geezer_service_free(service);
    g_assert_cmpuint(choices.length, ==, 3);
    g_assert_cmpstr(choices.entries[0].path, ==, "/flow/Chill-2");
    g_assert_cmpstr(choices.entries[0].title, ==, "Café & <calm>");
    g_assert_null(choices.entries[0].art_uri);
    g_assert_cmpstr(choices.entries[1].path, ==, "/flow/genre_007");
    g_assert_cmpstr(choices.entries[1].title, ==, "Électro");
    g_assert_cmpstr(choices.entries[2].path, ==, "/flow/chill-2");
    g_assert_cmpstr(choices.entries[2].title, ==, "Quiet");
    geezer_listing_clear(&choices);
}

static void test_flow_choices_bounds(void)
{
    Fixture fixture = {.discovery_page = "{\"results\":{\"sections\":[]}}"};
    GeezerService *service = new_fixture(&fixture, NULL);
    GeezerListing choices = {0};
    GError *error = NULL;
    g_assert_true(geezer_service_home_discovery(service, "42", &choices, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(choices.length, ==, 0);
    geezer_listing_clear(&choices);

    g_autofree gchar *id = g_strnfill(128, 'a');
    g_autoptr(GString) page = g_string_new("{\"results\":{\"sections\":[{\"items\":[");
    g_string_append_printf(page, "{\"type\":\"flow\",\"id\":\"%sa\",\"title\":\"Too long\"},"
                                 "{\"type\":\"flow\",\"id\":\"%s\",\"title\":\"Longest\"}", id, id);
    for (guint i = 1; i <= 40; ++i)
        g_string_append_printf(page, ",{\"type\":\"flow\",\"id\":\"%u\",\"title\":\"Mood\"}", i);
    g_string_append(page, "]}]}}");
    fixture.discovery_page = page->str;
    g_assert_true(geezer_service_home_discovery(service, "42", &choices, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(choices.length, ==, 32);
    g_assert_cmpstr(choices.entries[0].title, ==, "Longest");
    g_assert_cmpstr(choices.entries[31].path, ==, "/flow/31");
    g_assert_false(choices.has_more);
    geezer_listing_clear(&choices);
    g_assert_false(geezer_service_home_discovery(service, "43", &choices, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_clear_error(&error);
    g_assert_cmpuint(fixture.calls, ==, 4);
    geezer_service_free(service);
}

static void test_flow_choices_failures(void)
{
    const struct { const char *account, *reply; guint calls; gboolean reject; } cases[] = {
        {NULL, NULL, 0, FALSE}, {"042", NULL, 0, FALSE}, {"43", NULL, 2, FALSE}, {"42", NULL, 2, TRUE},
        {"42", NULL, 3, FALSE}, {"42", "not-json", 3, FALSE}, {"42", "{\"results\":{\"sections\":{}}}", 3, FALSE},
        {"42", "{\"results\":{\"sections\":[{\"items\":[{\"type\":\"flow\",\"id\":\"ok\\u0000bad\",\"title\":\"X\"}]}]}}", 3, FALSE},
        {"42", "{\"error\":[\"private-CANARY\"],\"results\":{\"sections\":[]}}", 3, FALSE}
    };
    GeezerListing choices = {0};
    GError *error = NULL;
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        Fixture fixture = {.discovery_page = cases[i].reply, .reject_auth = cases[i].reject};
        GeezerService *service = new_fixture(&fixture, NULL);
        g_assert_false(geezer_service_home_discovery(service, cases[i].account, &choices, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        g_assert_null(strstr(error->message, "CANARY"));
        g_clear_error(&error);
        g_assert_null(choices.entries);
        g_assert_cmpuint(fixture.calls, ==, cases[i].calls);
        geezer_service_free(service);
    }
    g_autoptr(GCancellable) cancel = g_cancellable_new();
    Fixture fixture = {.discovery_page = "{\"results\":{\"sections\":[{\"items\":[{\"type\":\"flow\",\"id\":\"a\",\"title\":\"A\"}]}]}}"};
    GeezerService *service = new_fixture(&fixture, cancel);
    g_assert_true(geezer_service_authenticate(service, NULL, &error));
    fixture.cancel_during_response = cancel;
    for (guint i = 0; i < 2; ++i) { /* During delivery, then already cancelled. */
        g_assert_false(geezer_service_home_discovery(service, "42", &choices, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
        g_clear_error(&error);
        g_assert_null(choices.entries);
        g_assert_cmpuint(fixture.calls, ==, 3);
    }
    geezer_service_free(service);
}

static void test_flow_browse_and_collect(void)
{
    Fixture fixture = {0};
    GeezerService *service = new_fixture(&fixture, NULL);
    const char *paths[] = {"/flow", "/flow/genre_Mix-07", "/flow/0007", "/flow"};
    GeezerListing listing = {0};
    GError *error = NULL;
    for (guint i = 0; i < G_N_ELEMENTS(paths); ++i) {
        fixture.flow_config = !strcmp(paths[i], "/flow") ? NULL : paths[i] + strlen("/flow/");
        g_assert_true(geezer_service_browse(service, paths[i], 0, 1, &listing, &error));
        g_assert_no_error(error);
        g_assert_true(listing.playable);
        g_assert_false(listing.has_more);
        g_assert_cmpstr(listing.play_path, ==, paths[i]);
        g_assert_cmpuint(listing.length, ==, 1);
        g_assert_cmpstr(listing.entries[0].path, ==, "/track/1000");
        g_assert_cmpstr(listing.entries[0].title, ==, "Fixture song");
        g_autoptr(GPtrArray) tracks = geezer_service_collect(service, listing.play_path, &error);
        g_assert_no_error(error);
        g_assert_cmpuint(tracks->len, ==, 2);
        const GeezerTrack *track = g_ptr_array_index(tracks, 0);
        g_assert_cmpstr(track->id, ==, "1000");
        g_assert_cmpstr(track->artist, ==, listing.entries[0].subtitle);
        g_assert_cmpstr(track->album_path, ==, "/album/88");
        g_assert_null(track->media_uri);
        geezer_listing_clear(&listing);
    }
    g_assert_cmpuint(fixture.calls, ==, 2 + 2 * G_N_ELEMENTS(paths));
    guint calls = fixture.calls;
    fixture.api_error = TRUE;
    g_assert_null(geezer_service_collect(service, paths[1], &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_clear_error(&error);
    g_assert_cmpuint(fixture.calls, ==, calls + 1);
    geezer_service_free(service);
}

static void test_track_mix(void)
{
    Fixture f = {0};
    GeezerService *s = new_fixture(&f, NULL);
    g_autoptr(GError) error = NULL;
    const char *bad[] = {"/mix/", "/mix/0", "/mix/01000", "/mix/1000/other", "/mix/1000?x", "/mix/1,2"};
    for (guint i = 0; i < G_N_ELEMENTS(bad); ++i) {
        g_assert_null(geezer_service_collect(s, bad[i], &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        g_clear_error(&error);
    }
    g_assert_cmpuint(f.calls, ==, 0);
    g_autofree gchar *batch = track_page(0, 80, 160, FALSE); /* Not an offset-paged list. */
    f.track_mix = batch;
    g_autoptr(GPtrArray) tracks = geezer_service_collect(s, "/mix/1000", &error);
    g_assert_no_error(error);
    g_assert_cmpuint(f.calls, ==, 3);
    g_assert_cmpuint(tracks->len, ==, 80);
    for (guint i = 0; i < tracks->len; ++i) {
        const GeezerTrack *track = tracks->pdata[i];
        g_autofree gchar *id = g_strdup_printf("%u", 1000 + i);
        g_assert_cmpstr(track->id, ==, id);
        g_assert_cmpstr(track->artist_path, ==, "/artist/77");
        g_assert_cmpstr(track->album_path, ==, "/album/88");
        g_assert_null(track->media_uri);
    }
    g_autofree gchar *oversized = track_page(0, 101, 101, FALSE);
    const char *invalid[] = {"{\"results\":{\"data\":[]}}", "{\"results\":{\"data\":[{\"SNG_ID\":2},{\"SNG_ID\":1000}]}}",
        "{\"results\":{\"data\":[{\"SNG_ID\":1000,\"AVAILABLE\":false},{\"SNG_ID\":2}]}}",
        "{\"results\":{\"data\":[{\"SNG_ID\":1000},{}]}}", "{\"results\":{\"data\":[{\"SNG_ID\":1000}],\"data\":[]}}",
        "{\"results\":{\"data\":[{\"SNG_ID\":1000.00000000000001}]}}", oversized};
    for (guint i = 0; i < G_N_ELEMENTS(invalid); ++i) {
        f.track_mix = invalid[i];
        g_assert_null(geezer_service_collect(s, "/mix/1000", &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        g_clear_error(&error);
    }
    f.track_mix = "{\"results\":{\"data\":[{\"SNG_ID\":\"1000\",\"AVAILABLE\":false,\"FALLBACK\":{\"SNG_ID\":3}},{\"SNG_ID\":4,\"AVAILABLE\":false}]}}";
    g_autoptr(GPtrArray) fallback = geezer_service_collect(s, "/mix/1000", &error);
    g_assert_no_error(error);
    g_assert_cmpstr(((GeezerTrack *)fallback->pdata[0])->id, ==, "1000");
    g_assert_false(((GeezerTrack *)fallback->pdata[0])->unavailable);
    g_assert_true(((GeezerTrack *)fallback->pdata[1])->unavailable);
    geezer_service_free(s);
}

static void test_track_credits(void)
{
    Fixture fixture = {.credit_page="{\"results\":{\"SNG_ID\":\"87\",\"SNG_TITLE\":\"<One> & Two\","
        "\"SNG_CONTRIBUTORS\":{\"main_artist\":[\"Duo\"],\"composer\":[\"One\",null,\"Two\"],\"author\":[\"Two\"],"
        "\"vocalproducer\":[\"A & B\"],\"drums\":[\"<Drummer>\"],\"unused\":[\"  \"],\"broken\":{}}}}"};
    GeezerService *s = new_fixture(&fixture, NULL);
    GError *error = NULL;
    gchar *title = NULL, *text = NULL;
    const char *bad[] = {"/track/0", "/track/87?token=1", "/artist/87", "/track/87/credits"};
    for (guint i = 0; i < G_N_ELEMENTS(bad); ++i) {
        g_assert_false(geezer_service_track_credits(s, bad[i], &title, &text, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
        g_clear_error(&error);
    }
    g_assert_cmpuint(fixture.calls, ==, 0);
    g_assert_true(geezer_service_track_credits(s, "/track/87", &title, &text, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(fixture.calls, ==, 3); /* Session, identity and just one song. */
    g_assert_cmpstr(title, ==, "<One> & Two");
    g_assert_cmpstr(text, ==, "Main artist: Duo\nComposer: One, Two\nLyricist: Two\nVocal producer: A & B\nDrums: <Drummer>");
    g_free(title); g_free(text);
    fixture.credit_page = "{\"results\":{\"SNG_ID\":87}}";
    g_assert_true(geezer_service_track_credits(s, "/track/87", &title, &text, &error));
    g_assert_no_error(error);
    g_assert_null(title);
    g_assert_cmpstr(text, ==, "");
    g_free(text);
    const char *invalid[] = {"{\"results\":{\"SNG_ID\":88}}", "{\"results\":{\"SNG_ID\":87,\"SNG_ID\":87}}",
        "{\"results\":{\"SNG_ID\":87.0000000000000001}}", "{\"error\":{\"failure\":\"CANARY\"}}"};
    for (guint i = 0; i < G_N_ELEMENTS(invalid); ++i) {
        fixture.credit_page = invalid[i];
        g_assert_false(geezer_service_track_credits(s, "/track/87", &title, &text, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        g_assert_null(strstr(error->message, "CANARY"));
        g_assert_null(title); g_assert_null(text);
        g_clear_error(&error);
    }
    geezer_service_free(s);
}

static void test_home_mixes(void)
{
    g_autoptr(GString) page = g_string_new("{\"results\":{\"sections\":[{\"items\":["
        "{\"type\":\"playlist\",\"data\":{\"PLAYLIST_ID\":42,\"TITLE\":\"Editorial\"}},"
        "{\"type\":\"smarttracklist\",\"data\":{\"SMARTTRACKLIST_ID\":\"a/b\",\"TITLE\":\"Invalid\"}},"
        "{\"type\":\"smarttracklist\",\"data\":{\"SMARTTRACKLIST_ID\":\"missing-title\"}},"
        "{\"type\":\"smarttracklist\",\"data\":{\"SMARTTRACKLIST_ID\":\"daily_1\",\"TITLE\":\"daily\","
        "\"AUTO_GENERATED_TITLE\":\"Mix & Co\",\"NB_SONG\":2,\"COVER\":{\"TYPE\":\"cover\",\"MD5\":\"abcd0123abcd0123abcd0123abcd0123\"}}},"
        "{\"type\":\"smarttracklist\",\"data\":{\"SMARTTRACKLIST_ID\":\"daily_1\",\"TITLE\":\"Duplicate\"}}");
    for (guint i = 2; i <= 12; ++i)
        g_string_append_printf(page, ",{\"type\":\"smarttracklist\",\"data\":{\"SMARTTRACKLIST_ID\":\"daily_%u\",\"TITLE\":\"Mix %u\","
                               "\"COVER\":{\"TYPE\":\"invalid\",\"MD5\":\"abcd0123abcd0123abcd0123abcd0123\"}}}", i, i);
    g_string_append(page, "]},{\"items\":[{\"type\":\"flow\",\"id\":\"daily_1\",\"title\":\"Mood\"}]}]}}");
    Fixture fixture = {.discovery_page=page->str, .smart_page="{\"results\":{\"DATA\":{\"SMARTTRACKLIST_ID\":\"daily_1\","
        "\"AUTO_GENERATED_TITLE\":\"Mix & Co\"},\"SONGS\":{\"total\":2,\"data\":[{\"SNG_ID\":123,\"SNG_TITLE\":\"First\"},"
        "{\"SNG_ID\":456,\"SNG_TITLE\":\"Second\"}]}}}"};
    GeezerService *service = new_fixture(&fixture, NULL);
    GeezerListing cards = {0}, tracks = {0};
    GError *error = NULL;
    g_assert_true(geezer_service_home_discovery(service, "42", &cards, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(fixture.calls, ==, 3);
    g_assert_cmpuint(cards.length, ==, GEEZER_HOME_MAX_ITEMS + 1);
    const GeezerEntry *first = &cards.entries[0];
    g_assert_cmpint(first->kind, ==, GEEZER_ENTITY_PLAYLIST);
    g_assert_cmpstr(first->title, ==, "Mix & Co");
    g_assert_cmpstr(first->detail, ==, "2 tracks");
    g_assert_cmpstr(first->art_uri, ==, "https://e-cdn-images.dzcdn.net/images/cover/abcd0123abcd0123abcd0123abcd0123/128x128-000000-80-0-0.jpg");
    g_assert_cmpstr(first->path, ==, "/smart/daily_1");
    g_assert_cmpstr(first->play_path, ==, first->path);
    g_assert_false(first->playlist_owned || first->playlist_followable);
    g_assert_null(cards.entries[1].art_uri);
    g_assert_cmpstr(cards.entries[7].title, ==, "Mix 8");
    g_assert_cmpstr(cards.entries[8].path, ==, "/flow/daily_1");
    g_assert_true(geezer_service_browse(service, first->path, 0, 100, &tracks, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(fixture.calls, ==, 4); /* No regular playlist metadata request. */
    g_assert_cmpstr(tracks.title, ==, first->title);
    g_assert_cmpstr(tracks.detail, ==, "2 tracks");
    g_assert_cmpint(tracks.kind, ==, GEEZER_ENTITY_PLAYLIST);
    g_assert_false(tracks.playlist_owned || tracks.playlist_foreign || tracks.has_more);
    g_assert_true(tracks.playable);
    g_assert_cmpstr(tracks.play_path, ==, first->path);
    g_assert_cmpuint(tracks.length, ==, 2);
    g_assert_cmpstr(tracks.entries[1].path, ==, "/track/456");
    g_autoptr(GPtrArray) batch = geezer_service_collect(service, first->play_path, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(batch->len, ==, 2);
    g_assert_cmpstr(((GeezerTrack *)batch->pdata[0])->id, ==, "123");
    g_assert_cmpuint(fixture.calls, ==, 5);
    geezer_listing_clear(&tracks);
    fixture.smart_page = "{\"results\":{\"DATA\":{\"SMARTTRACKLIST_ID\":\"other\"},\"SONGS\":{\"data\":[]}}}";
    g_assert_false(geezer_service_browse(service, first->path, 0, 100, &tracks, &error));
    g_clear_error(&error);
    fixture.smart_page = "{\"results\":{\"DATA\":{\"SMARTTRACKLIST_ID\":\"daily_1\"},\"SONGS\":{\"data\":[],\"total\":2}}}";
    g_assert_false(geezer_service_browse(service, first->path, 0, 100, &tracks, &error));
    g_clear_error(&error);
    geezer_listing_clear(&cards);
    geezer_service_free(service);
}

static void test_mix_artwork(void)
{
    const char *plain = "https://cdn-images.dzcdn.net/images/template/daily_mix/340/plain.jpg?hdnea=test";
    const char *titled = "https://cdn-images.dzcdn.net/images/template/daily_mix/340/titled.jpg?hdnea=test";
    const char *invalid = "{\"TITLE_EMBEDDED\":true,\"SIZES\":{\"340x340\":{\"SRCS\":[\"https://example.test/bad.jpg\"]}}}";
    g_autofree char *daily = g_strdup_printf("{\"SMARTTRACKLIST_ID\":\"daily_1\",\"TITLE\":\"Daily\","
        "\"COVER\":{\"TYPE\":\"artist\",\"MD5\":\"0123456789abcdef0123456789abcdef-0123456789abcdef0123456789abcdef\"},"
        "\"TEMPLATE_IMAGE\":{\"VARIANTS\":[{\"TITLE_EMBEDDED\":false,\"SIZES\":{\"340x340\":{\"SRCS\":[\"%s\"]}}},"
        "{\"TITLE_EMBEDDED\":true,\"SIZES\":{\"340x340\":{\"SRCS\":{\"bad\":null,\"jpeg\":\"%s\"}}}}]}}", plain, titled);
    g_autofree char *home = g_strdup_printf("{\"results\":{\"sections\":[{\"items\":["
        "{\"type\":\"smarttracklist\",\"data\":%s},"
        "{\"type\":\"smarttracklist\",\"data\":{\"SMARTTRACKLIST_ID\":\"plain\",\"TITLE\":\"Plain\","
        "\"TEMPLATE_IMAGE\":{\"VARIANTS\":[%s,{\"SIZES\":{\"340x340\":{\"SRCS\":[\"%s\"]}}}]}}},"
        "{\"type\":\"smarttracklist\",\"data\":{\"SMARTTRACKLIST_ID\":\"fallback\",\"TITLE\":\"Fallback\","
        "\"TEMPLATE_IMAGE\":{\"VARIANTS\":[%s]},\"COVER\":{\"MD5\":\"abcd0123abcd0123abcd0123abcd0123\"}}}]}]}}",
        daily, invalid, plain, invalid);
    g_autofree char *opened = g_strdup_printf("{\"results\":{\"DATA\":%s,\"SONGS\":{\"total\":1,"
        "\"data\":[{\"SNG_ID\":123,\"SNG_TITLE\":\"Track\",\"ALB_PICTURE\":\"abcd0123abcd0123abcd0123abcd0123\"}]}}}", daily);
    Fixture fixture = {.discovery_page=home, .smart_page=opened};
    GeezerService *service = new_fixture(&fixture, NULL);
    GeezerListing cards = {0}, tracks = {0};
    GError *error = NULL;
    g_assert_true(geezer_service_home_discovery(service, "42", &cards, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(cards.length, ==, 3);
    g_assert_cmpstr(cards.entries[0].art_uri, ==, titled);
    g_assert_cmpstr(cards.entries[1].art_uri, ==, plain);
    g_assert_cmpstr(cards.entries[2].art_uri, ==, "https://e-cdn-images.dzcdn.net/images/cover/abcd0123abcd0123abcd0123abcd0123/128x128-000000-80-0-0.jpg");
    g_assert_true(geezer_service_browse(service, cards.entries[0].path, 0, 100, &tracks, &error));
    g_assert_no_error(error);
    g_assert_cmpstr(tracks.art_uri, ==, titled);
    g_assert_cmpuint(tracks.length, ==, 1);
    g_assert_cmpstr(tracks.entries[0].art_uri, ==, cards.entries[2].art_uri);
    char id[33];
    g_assert_null(geezer_service_cover_id(titled, id));
    g_assert_cmpuint(fixture.calls, ==, 4);
    geezer_listing_clear(&cards);
    geezer_listing_clear(&tracks);
    geezer_service_free(service);
}

static void test_flow_invalid_paths(void)
{
    Fixture fixture = {0};
    GeezerService *service = new_fixture(&fixture, NULL);
    const char *paths[] = {"/smart", "/smart/", "/smart/a/1", "/smart/a?b", "/smart/..", "/smart/a#b",
        "flow", "//flow", "/flow/", "/flow//a", "/flow/a/", "/flow/a/top", "/flow?q=a",
        "/flow/a?", "/flow/a#b", "/flow/a%20b", "/flow/é", "/flow/..", "https://www.deezer.com/en/flow/a"};
    for (guint i = 0; i < G_N_ELEMENTS(paths); ++i) {
        GeezerListing listing = {0};
        GError *error = NULL;
        g_assert_false(geezer_service_browse(service, paths[i], 0, 1, &listing, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        g_clear_error(&error);
        g_assert_null(geezer_service_collect(service, paths[i], &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        g_clear_error(&error);
    }
    g_assert_cmpuint(fixture.calls, ==, 0);
    geezer_service_free(service);
}

static void test_song_page_evidence(void)
{
    const gchar *paths[] = {"/loved", "/playlist/1"};
    for (guint i = 0; i < G_N_ELEMENTS(paths); ++i) {
        Fixture f = {.song_pages = {
            "{\"results\":{\"data\":[{\"SNG_ID\":1},{\"SNG_ID\":2}],\"has_more\":true}}",
            "{\"results\":{\"start\":2,\"data\":[{\"SNG_ID\":2}],\"has_more\":false}}"}};
        GeezerService *service = new_fixture(&f, NULL);
        GeezerListing page = {0};
        g_assert_true(geezer_service_browse(service, paths[i], 0, 50, &page, NULL));
        g_assert_true(page.has_more);
        g_assert_cmpuint(page.length, ==, 2);
        g_assert_true(page.offset_pages);
        geezer_listing_clear(&page);
        g_assert_true(geezer_service_browse(service, paths[i], 2, 1, &page, NULL));
        g_assert_cmpuint(f.last_offset, ==, 2);
        g_assert_cmpuint(page.length, ==, 1);
        g_assert_cmpstr(page.entries[0].path, ==, "/track/2");
        g_assert_false(page.has_more);
        geezer_listing_clear(&page);
        g_autoptr(GPtrArray) tracks = geezer_service_collect(service, paths[i], NULL);
        g_assert_nonnull(tracks);
        g_assert_cmpuint(tracks->len, ==, 3);
        g_assert_cmpstr(((GeezerTrack *)tracks->pdata[2])->id, ==, "2");
        g_assert_cmpuint(f.playlist_requests, ==, 4);
        geezer_service_free(service);
    }
}

static void test_song_page_markers(void)
{
    const struct { const gchar *fields; guint limit; gboolean ok, more; } cases[] = {
        {"\"next\":3", 50, TRUE, TRUE}, {"\"next\":null", 1, TRUE, FALSE},
        {"\"count\":1", 1, TRUE, TRUE}, {"\"count\":1", 50, TRUE, FALSE},
        {"\"start\":0", 50, FALSE, FALSE}, {"\"next\":2", 50, FALSE, FALSE},
        {"\"has_more\":1", 50, FALSE, FALSE}, {"\"total\":3,\"has_more\":true", 50, FALSE, FALSE},
        {"\"has_more\":false,\"has_more\":true", 50, FALSE, FALSE},
        {"\"total\":4,\"TOTAL\":3", 50, FALSE, FALSE}, {"\"count\":2", 50, FALSE, FALSE}
    };
    Fixture f = {0};
    GeezerService *service = new_fixture(&f, NULL);
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        g_autofree gchar *reply = g_strdup_printf("{\"results\":{\"data\":[{\"SNG_ID\":3}],%s}}", cases[i].fields);
        f.song_pages[1] = reply;
        GeezerListing page = {0};
        g_assert_cmpint(geezer_service_browse(service, "/loved", 2, cases[i].limit, &page, NULL), ==, cases[i].ok);
        g_assert_cmpuint(page.length, ==, cases[i].ok ? 1 : 0);
        g_assert_cmpint(page.has_more, ==, cases[i].more);
        geezer_listing_clear(&page);
    }
    geezer_service_free(service);
}

static void test_song_page_overdelivery(void)
{
    Fixture f = {0};
    GeezerService *service = new_fixture(&f, NULL);
    GeezerListing page = {0};
    f.song_pages[0] = "{\"results\":{\"data\":[{\"SNG_ID\":1},{\"SNG_ID\":2}],\"next\":null}}";
    g_assert_true(geezer_service_browse(service, "/loved", 0, 1, &page, NULL));
    g_assert_cmpuint(page.length, ==, 1);
    g_assert_cmpuint(page.buffered, ==, 2);
    g_assert_false(page.offset_pages);
    g_assert_true(page.has_more);
    g_assert_cmpstr(page.entries[1].path, ==, "/track/2");
    geezer_listing_clear(&page);
    f.song_pages[1] = f.song_pages[0];
    g_assert_false(geezer_service_browse(service, "/loved", 1, 1, &page, NULL));
    f.song_pages[0] = "{\"results\":{\"data\":[{\"SNG_ID\":1},{\"SNG_ID\":2}]}}";
    g_assert_false(geezer_service_browse(service, "/loved", 0, 1, &page, NULL));
    g_assert_null(page.entries);
    geezer_service_free(service);
}

static void test_search_collect_blocks(void)
{
    Fixture f = {0};
    GeezerService *service = new_fixture(&f, NULL);
    g_autoptr(GPtrArray) tracks = geezer_service_collect(service, "/search/track?q=block-positioned", NULL);
    g_assert_nonnull(tracks);
    g_assert_cmpuint(tracks->len, ==, 200);
    g_assert_cmpstr(((GeezerTrack *)tracks->pdata[100])->id, ==, "1000");
    g_assert_null(geezer_service_collect(service, "/search/track?q=block-replay", NULL));
    g_assert_cmpuint(f.last_offset, ==, 100);
    g_assert_null(geezer_service_collect(service, "/search/track?q=block-stale", NULL));
    g_free(f.last_query);
    geezer_service_free(service);
}

static void test_pagination_and_collect(void)
{
    Fixture fixture = {0};
    GeezerService *service = new_fixture(&fixture, NULL);
    GeezerListing listing = {0};
    GError *error = NULL;
    g_assert_true(geezer_service_browse(service, "/playlists", 1, 1, &listing, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(listing.length, ==, 1);
    g_assert_cmpstr(listing.entries[0].title, ==, "Second");
    g_assert_true(listing.has_more);
    geezer_listing_clear(&listing);
    g_assert_true(geezer_service_browse(service, "/playlists", 2, 1, &listing, &error));
    g_assert_cmpstr(listing.entries[0].title, ==, "Third");
    g_assert_false(listing.has_more);
    geezer_listing_clear(&listing);
    GPtrArray *tracks = geezer_service_collect(service, "/playlist/1", &error);
    g_assert_no_error(error);
    g_assert_nonnull(tracks);
    g_assert_cmpuint(tracks->len, ==, 103);
    g_assert_cmpuint(fixture.playlist_requests, ==, 2);
    GeezerTrack *last = g_ptr_array_index(tracks, 102);
    g_assert_cmpstr(last->id, ==, "1102");
    g_assert_cmpint(last->duration_us, ==, 180000000);
    g_ptr_array_unref(tracks);
    geezer_service_free(service);

    fixture = (Fixture){.repeat_page = TRUE};
    service = new_fixture(&fixture, NULL);
    g_assert_null(geezer_service_collect(service, "/playlist/1", &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_assert_nonnull(strstr(error->message, "pagination"));
    g_assert_cmpuint(fixture.playlist_requests, ==, 2);
    g_clear_error(&error);
    geezer_service_free(service);
}

static void test_resolve_and_key_discovery(void)
{
    Fixture fixture = {0};
    GeezerService *service = new_fixture(&fixture, NULL);
    GeezerTrack track = {.id = g_strdup("17")};
    gchar *key = NULL;
    GError *error = NULL;
    g_assert_true(geezer_service_resolve(service, &track, &key, &error));
    g_assert_no_error(error);
    g_assert_cmpstr(track.media_uri, ==, "https://media.example.test/fixture");
    g_assert_cmpstr(track.id, ==, "17");
    g_assert_cmpstr(track.title, ==, "Fixture song");
    g_assert_true(track.recording_verified);
    g_assert_cmpstr(track.media_format, ==, "MP3_128");
    g_assert_cmpstr(key, ==, "hpgofnemdlckbjai");
    g_assert_cmpuint(fixture.media_requests, ==, 1);
    g_free(key);
    geezer_track_clear(&track);
    geezer_service_free(service);
}

static void test_resolved_media_format(void)
{
    const struct { const gchar *requested, *returned, *expected; gboolean reported; } cases[] = {
        {"MP3_128", "\"MP3_128\"", "MP3_128", TRUE},
        {"MP3_320", "\"MP3_320\"", "MP3_320", TRUE},
        {"FLAC", "\"FLAC\"", "FLAC", TRUE},
        {"FLAC", "\"MP3_128\"", "MP3_128", TRUE},
        {"MP3_320", "\"MP3_128\"", "MP3_128", TRUE},
        {"MP3_320", NULL, "MP3_320", FALSE},
        {"FLAC", "null", "FLAC", FALSE},
        {"MP3_128", "\"future-format\"", NULL, FALSE},
        {"MP3_128", "3", NULL, FALSE},
        {"MP3_128", "{}", NULL, FALSE},
        {"MP3_128", "\"FLAC\\u0000other\"", "FLAC", FALSE},
        {"MP3_128", "\"FLAC\",\"format\":\"MP3_128\"", "FLAC", FALSE}
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        Fixture fixture = {.media_format_json = cases[i].returned,
            .expected_format = cases[i].requested, .fallback_track = TRUE};
        GeezerService *service = geezer_service_new(token, cases[i].requested, "42", NULL);
        geezer_service_test_set_transport(service, fixture_transport, &fixture);
        GeezerTrack track = {.id = g_strdup("17")};
        GError *error = NULL;
        g_assert_true(geezer_service_resolve(service, &track, NULL, &error));
        g_assert_no_error(error);
        g_assert_cmpstr(track.id, ==, "91");
        g_assert_cmpstr(track.title, ==, "Fixture song");
        g_assert_cmpstr(track.media_format, ==, cases[i].expected);
        g_assert_cmpint(track.media_format_reported, ==, cases[i].reported);
        g_assert_cmpuint(geezer_service_quality_limits(service), ==, 0);
        geezer_track_clear(&track);
        g_assert_null(track.media_format);
        g_assert_false(track.media_format_reported);
        g_assert_cmpuint(fixture.media_requests, ==, 1);
        geezer_service_free(service);
    }
}

static void test_resolved_normalise_db(void)
{
    const struct { const gchar *gain, *fallback; gdouble expected; } cases[] = {
        {"-8.5", NULL, -6.5}, {"\"-1.025e1\"", NULL, -4.75},
        {"-19", NULL, 0}, {"-15", NULL, 0}, {"0", NULL, 0}, {"2", NULL, 0},
        {NULL, NULL, 0}, {"false", NULL, 0}, {"\"\"", NULL, 0}, {"\"-8dB\"", NULL, 0},
        {"\"-8\\u0000dB\"", NULL, 0}, {"\"NaN\"", NULL, 0}, {"\"-Infinity\"", NULL, 0},
        {"-8", "{\"SNG_ID\":91,\"TRACK_TOKEN\":\"replacement\",\"GAIN\":-12}", -3},
        {"-8", "{\"SNG_ID\":91,\"TRACK_TOKEN\":\"replacement\"}", 0},
        {"-8", "{\"SNG_ID\":91,\"TRACK_TOKEN\":\"replacement\",\"GAIN\":0}", 0},
        {"-8", "{\"SNG_ID\":91,\"GAIN\":-12}", 0},
        {"-8", "{\"TRACK_TOKEN\":\"replacement\",\"GAIN\":-12}", 0}
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        g_autofree gchar *object = g_strdup_printf("{\"SNG_ID\":17,\"TRACK_TOKEN\":\"original\"%s%s%s%s}",
            cases[i].gain ? ",\"GAIN\":" : "", cases[i].gain ? cases[i].gain : "",
            cases[i].fallback ? ",\"FALLBACK\":" : "", cases[i].fallback ? cases[i].fallback : "");
        Fixture fixture = {.track_object = object};
        GeezerService *service = new_fixture(&fixture, NULL);
        GError *error = NULL;
        g_autoptr(GPtrArray) tracks = geezer_service_collect(service, "/track/17", &error);
        g_assert_no_error(error);
        g_assert_cmpuint(tracks->len, ==, 1);
        GeezerTrack *track = g_ptr_array_index(tracks, 0);
        g_assert_cmpfloat(track->normalise_db, ==, 0);
        track->normalise_db = -1; /* A successful resolve replaces even a stale value. */
        g_assert_true(geezer_service_resolve(service, track, NULL, &error));
        g_assert_no_error(error);
        g_assert_cmpfloat(track->normalise_db, ==, cases[i].expected);
        g_assert_cmpuint(fixture.calls, ==, 7); /* auth pair, collect, resolve, media, key discovery pair */
        geezer_service_free(service);
    }
}

static void test_recording_identity(void)
{
    const struct { const gchar *extra, *id; gboolean verified; } cases[] = {
        {"", "17", TRUE},
        {",\"FALLBACK\":{\"SNG_ID\":91,\"TRACK_TOKEN\":\"alt\"}", "91", TRUE},
        {",\"FALLBACK\":{\"SNG_ID\":91,\"id\":\"91\",\"TRACK_TOKEN\":\"alt\"}", "91", TRUE},
        {",\"FALLBACK\":{\"SNG_ID\":91,\"id\":92,\"TRACK_TOKEN\":\"alt\",\"GAIN\":-8,\"VERSION\":\"Live\"}", "91", FALSE},
        {",\"FALLBACK\":{\"SNG_ID\":91,\"id\":91,\"id\":91,\"TRACK_TOKEN\":\"alt\"}", "91", FALSE},
        {",\"FALLBACK\":{\"SNG_ID\":91}", "91", FALSE},
        {",\"FALLBACK\":{\"TRACK_TOKEN\":\"alt\"}", "17", FALSE},
        {",\"TRACK_TOKEN\":\"duplicate\"", "17", FALSE},
        {",\"VERSION\":\"Live\\u0000X\"", "17", FALSE}
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        g_autofree gchar *object = g_strdup_printf("{\"SNG_ID\":17,\"TRACK_TOKEN\":\"original\"%s}", cases[i].extra);
        Fixture fixture = {.track_object=object};
        GeezerService *service = new_fixture(&fixture, NULL);
        GeezerTrack track = {.id=g_strdup("17")};
        g_assert_true(geezer_service_resolve(service, &track, NULL, NULL));
        g_assert_cmpstr(track.id, ==, cases[i].id);
        g_assert_cmpint(track.recording_verified, ==, cases[i].verified);
        if (!cases[i].verified) {
            g_assert_cmpfloat(track.normalise_db, ==, 0.);
            g_assert_null(track.version);
        }
        geezer_track_clear(&track);
        geezer_service_free(service);
    }
    Fixture fixture = {.track_object="{\"id\":17,\"title\":\"Song (Live)\","
                                     "\"artist\":{\"name\":\"Fixture\"},\"album\":{\"title\":\"Stage\"}}"};
    GeezerService *service = new_fixture(&fixture, NULL);
    GeezerTrack *public = geezer_service_public_recording(service, "17", NULL);
    g_assert_nonnull(public);
    g_assert_cmpstr(public->id, ==, "17");
    g_assert_cmpstr(public->title, ==, "Song (Live)");
    g_assert_cmpstr(public->artist, ==, "Fixture");
    g_assert_cmpstr(public->album, ==, "Stage");
    g_assert_null(public->media_uri);
    geezer_track_free(public);
    fixture.track_object = "{\"id\":18}";
    g_assert_null(geezer_service_public_recording(service, "17", NULL));
    fixture.track_object = "{\"id\":17,\"id\":18}";
    g_assert_null(geezer_service_public_recording(service, "17", NULL));
    g_assert_null(geezer_service_public_recording(service, "17/", NULL));
    g_assert_cmpuint(fixture.calls, ==, 3);
    geezer_service_free(service);
}

static const gchar *direct_json, *search_json;
static guint lyric_requests;

static long lyrics_request(const gchar *url, const gchar *agent, GString *body, GCancellable *cancel)
{
    g_assert_false(g_cancellable_is_cancelled(cancel));
    ++lyric_requests;
    g_assert_nonnull(strstr(agent, "https://github.com/coxackie/geezer"));
    g_assert_null(strchr(agent, '@'));
    if (g_str_has_prefix(url, "https://lrclib.net/api/search?")) {
        g_assert_cmpuint(lyric_requests, ==, 2);
        g_assert_cmpstr(url, ==, "https://lrclib.net/api/search?artist_name=A%20%26%20B&track_name=Song%20%28Live%29&album_name=ABC%2F123");
        g_string_append(body, search_json ? search_json : "[]");
    } else {
        g_assert_cmpstr(url, ==, "https://lrclib.net/api/get?artist_name=A%20%26%20B&track_name=Song%20%28Live%29&album_name=ABC%2F123&duration=60");
        g_assert_cmpuint(lyric_requests, ==, 1);
        if (!direct_json) return 404;
        if (!strcmp(direct_json, "offline")) return 500;
        if (!strcmp(direct_json, "cancel")) g_cancellable_cancel(cancel);
        g_string_append(body, direct_json);
    }
    return 200;
}

static void test_lyrics_direct(void)
{
    Fixture f = {.track_object="{\"SNG_ID\":17,\"TRACK_TOKEN\":\"original\","
                              "\"SNG_TITLE\":\"Song\",\"VERSION\":\"(Live)\",\"ART_NAME\":\"A & B\",\"ALB_TITLE\":\"ABC/123\",\"DURATION\":60}"};
    GeezerService *service = new_fixture(&f, NULL);
    GeezerTrack t = {.id=g_strdup("17")};
    g_assert_true(geezer_service_resolve(service, &t, NULL, NULL));
    geezer_service_free(service);
    g_assert_cmpstr(t.title, ==, "Song");
    g_assert_cmpstr(t.version, ==, "(Live)");
    geezer_lyrics_test_request = lyrics_request;
    g_autoptr(GCancellable) cancel = g_cancellable_new();
    g_autoptr(GError) error = NULL;
    const gchar *json = "{\"trackName\":\"SONG (live)\",\"artistName\":\"A & B\",\"albumName\":\"ABC/123\","
                        "\"duration\":62,\"instrumental\":false,\"syncedLyrics\":\"[00:10]Second\"}";
    direct_json = json;
    lyric_requests = 0;
    g_autoptr(GPtrArray) lines = geezer_lyrics_load(&t, cancel, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(lyric_requests, ==, 1);
    g_assert_nonnull(lines);
    g_assert_cmpstr(((GeezerLyric *)lines->pdata[0])->text, ==, "Second");
    const gchar *bad[][2] = {{"SONG (live)", "Song"}, {"live", "remix"}, {"A & B", "Another"},
        {"ABC/123", "Another"}, {"62", "62.01"}, {"62", "57.99"}, {"62", "null"},
        {"false", "true"}, {"syncedLyrics", "plainLyrics"}, {"Second", "Second\\u0000extra"}};
    for (guint i = 0; i < G_N_ELEMENTS(bad); ++i) {
        g_autoptr(GString) doc = g_string_new(json);
        g_assert_cmpuint(g_string_replace(doc, bad[i][0], bad[i][1], 1), ==, 1);
        direct_json = doc->str;
        lyric_requests = 0;
        g_assert_null(geezer_lyrics_load(&t, cancel, &error));
        g_assert_no_error(error);
        g_assert_cmpuint(lyric_requests, ==, 2);
    }
    direct_json = NULL;
    lyric_requests = 0;
    g_assert_null(geezer_lyrics_load(&t, cancel, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(lyric_requests, ==, 2);
    t.recording_verified = FALSE;
    lyric_requests = 0;
    g_assert_null(geezer_lyrics_load(&t, cancel, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(lyric_requests, ==, 0);
    geezer_lyrics_test_request = NULL;
    geezer_track_clear(&t);
}

static void test_lyrics_search(void)
{
    GeezerTrack track = {.id="17", .recording_verified=TRUE, .artist="A & B", .title="Song (Live)",
                         .album="ABC/123", .duration_us=60 * G_USEC_PER_SEC};
    g_autoptr(GCancellable) cancel = g_cancellable_new();
    g_autoptr(GError) error = NULL;
    geezer_lyrics_test_request = lyrics_request;
    const gchar *row = "{\"artistName\":\"A & B\",\"albumName\":\"ABC/123\",\"trackName\":\"%s\","
                       "\"duration\":%d,\"instrumental\":false,\"syncedLyrics\":\"[00:01]%s\"}";
    g_autoptr(GString) hits = g_string_new("[");
    g_string_append_printf(hits, row, "Song [ABC/123, 1994]", 60, "Missing version");
    g_string_append_c(hits, ',');
    g_string_append_printf(hits, row, "Song (Live) [Remix, 1994]", 60, "Wrong qualifier");
    g_string_append_c(hits, ',');
    g_string_append_printf(hits, row, "Song (Live)", 57, "Wrong duration");
    g_string_append_c(hits, ',');
    g_string_append_printf(hits, row, "Song (Live) [Abc/123, 1994]", 60, "Match");
    g_string_append_c(hits, ']');
    search_json = hits->str;
    const gchar *miss[] = {"{\"instrumental\":true,\"syncedLyrics\":null}", NULL};
    for (guint i = 0; i < G_N_ELEMENTS(miss); ++i) {
        direct_json = miss[i];
        lyric_requests = 0;
        g_autoptr(GPtrArray) lines = geezer_lyrics_load(&track, cancel, &error);
        g_assert_no_error(error);
        g_assert_cmpuint(lyric_requests, ==, 2);
        g_assert_nonnull(lines);
        g_assert_cmpstr(((GeezerLyric *)lines->pdata[0])->text, ==, "Match");
    }
    direct_json = "offline";
    lyric_requests = 0;
    g_assert_null(geezer_lyrics_load(&track, cancel, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_assert_cmpuint(lyric_requests, ==, 1);
    g_clear_error(&error);
    direct_json = "cancel";
    lyric_requests = 0;
    g_assert_null(geezer_lyrics_load(&track, cancel, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_assert_cmpuint(lyric_requests, ==, 1);
    direct_json = search_json = NULL;
    geezer_lyrics_test_request = NULL;
}

static void test_lyrics_duration(void)
{
    g_autoptr(GPtrArray) long_track = geezer_lyrics_parse("[00:01]First", G_MAXINT64);
    g_assert_nonnull(long_track);
    g_assert_cmpuint(long_track->len, ==, 1);
    g_autoptr(GPtrArray) at_limit = geezer_lyrics_parse("[01:02]Last", 60 * G_USEC_PER_SEC);
    g_assert_nonnull(at_limit);
    g_assert_null(geezer_lyrics_parse("[01:02.000001]Late", 60 * G_USEC_PER_SEC));
}

static void test_lyrics(void)
{
    g_autoptr(GPtrArray) lines = geezer_lyrics_parse("[ar:Test]\r\n[length:01:03]\n"
        "[00:02.03]<00:02.03>A <00:02.5>line & <b>\r\n[00:14.957]\n[01:00]Εδώ\n", 62 * G_USEC_PER_SEC);
    g_assert_nonnull(lines);
    g_assert_cmpuint(lines->len, ==, 3);
    GeezerLyric *first = lines->pdata[0], *blank = lines->pdata[1], *last = lines->pdata[2];
    g_assert_cmpstr(first->text, ==, "A line & <b>");
    g_assert_cmpint(first->at_us, ==, 2030000);
    g_assert_cmpstr(blank->text, ==, "");
    g_assert_cmpint(blank->at_us, ==, 14957000);
    g_assert_cmpstr(last->text, ==, "Εδώ");
    g_assert_cmpint(last->at_us, ==, 60000000);
    const gchar *bad[] = {"no timing", "[00:01]", "[00:00]\xff", "[00:60]x", "[99:00.0]x",
        "[00:01]x\n[00:00]y", "[length:01:10]\n[00:01]x", "[00:00.]x"};
    for (guint i = 0; i < G_N_ELEMENTS(bad); i++)
        g_assert_null(geezer_lyrics_parse(bad[i], 60 * G_USEC_PER_SEC));
    g_autoptr(GCancellable) cancel = g_cancellable_new();
    g_cancellable_cancel(cancel);
    g_autoptr(GError) error = NULL;
    GeezerTrack track = {.id="17", .recording_verified=TRUE};
    g_assert_null(geezer_lyrics_load(&track, cancel, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
}

static void test_malformed_preparation(void)
{
    Fixture fixture = {.malformed_script = TRUE};
    GeezerService *service = new_fixture(&fixture, NULL);
    GeezerTrack track = {.id = g_strdup("17"), .title = g_strdup("Original")};
    gchar *key = NULL;
    GError *error = NULL;
    g_assert_false(geezer_service_resolve(service, &track, &key, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_assert_nonnull(strstr(error->message, "Could not read stream preparation data"));
    g_assert_null(strstr(error->message, token));
    g_assert_null(strstr(error->message, "changed"));
    g_assert_null(key);
    g_assert_cmpstr(track.id, ==, "17");
    g_assert_cmpstr(track.title, ==, "Original");
    g_assert_null(track.media_uri);
    g_assert_cmpuint(fixture.media_requests, ==, 1);
    g_clear_error(&error);
    geezer_track_clear(&track);
    geezer_service_free(service);
}

static void test_errors_and_cancellation(void)
{
    GError *error = NULL;
    Fixture fixture = {.invalid_json = TRUE};
    GeezerService *service = new_fixture(&fixture, NULL);
    g_assert_false(geezer_service_authenticate(service, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_clear_error(&error);
    geezer_service_free(service);

    fixture = (Fixture){.api_error = TRUE};
    service = new_fixture(&fixture, NULL);
    GeezerListing listing;
    g_assert_false(geezer_service_browse(service, "/search/track?q=test", 0, 10, &listing, &error));
    g_assert_null(strstr(error->message, "CANARY"));
    g_clear_error(&error);
    geezer_service_free(service);

    fixture = (Fixture){.media_error = TRUE, .expected_format = "FLAC"};
    service = geezer_service_new(token, fixture.expected_format, "42", NULL);
    geezer_service_test_set_transport(service, fixture_transport, &fixture);
    GeezerTrack track = {.id = g_strdup("17"), .title = g_strdup("Original")};
    g_assert_false(geezer_service_resolve(service, &track, NULL, &error));
    g_assert_null(strstr(error->message, "CANARY"));
    g_assert_cmpstr(track.title, ==, "Original");
    g_assert_cmpuint(fixture.media_requests, ==, 1);
    g_assert_cmpuint(geezer_service_quality_limits(service), ==, 0);
    g_clear_error(&error);
    geezer_track_clear(&track);
    geezer_service_free(service);

    GCancellable *cancel = g_cancellable_new();
    fixture = (Fixture){0};
    service = new_fixture(&fixture, cancel);
    g_cancellable_cancel(cancel);
    g_assert_false(geezer_service_browse(service, "/", 0, 20, &listing, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_assert_cmpuint(fixture.calls, ==, 0);
    g_clear_error(&error);
    geezer_service_free(service);
    g_cancellable_reset(cancel);
    fixture = (Fixture){.cancel_user_data = cancel, .options_json = "{\"web_sound_quality\":{\"lossless\":false}}"};
    service = new_fixture(&fixture, cancel);
    g_assert_false(geezer_service_authenticate(service, NULL, &error));
    g_assert_cmpuint(fixture.authentications, ==, 1);
    g_assert_cmpuint(geezer_service_quality_limits(service), ==, 0);
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_clear_error(&error);
    geezer_service_free(service);
    g_object_unref(cancel);
}

static void test_bad_paths_and_missing_key(void)
{
    Fixture fixture = {0};
    GeezerService *service = new_fixture(&fixture, NULL);
    GeezerListing listing;
    GError *error = NULL;
    g_assert_false(geezer_service_browse(service, "https://example.test/track/1", 0, 20, &listing, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_assert_cmpuint(fixture.calls, ==, 0);
    g_clear_error(&error);
    g_assert_false(geezer_service_browse(service, "/search/track?q=%00bad", 0, 20, &listing, &error));
    g_clear_error(&error);
    g_assert_false(geezer_service_browse(service, "/", 0, 0, &listing, &error));
    g_clear_error(&error);
    geezer_service_free(service);
    fixture = (Fixture){.missing_script = TRUE};
    service = new_fixture(&fixture, NULL);
    GeezerTrack track = {.id = g_strdup("17")};
    gchar *key = NULL;
    g_assert_false(geezer_service_resolve(service, &track, &key, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_assert_null(key);
    g_assert_null(track.media_uri);
    g_clear_error(&error);
    geezer_track_clear(&track);
    geezer_service_free(service);
}


static void test_detail_pages_and_links(void)
{
    Fixture fixture = {0};
    GeezerService *service = new_fixture(&fixture, NULL);
    GeezerListing listing = {0};
    GError *error = NULL;
    g_assert_true(geezer_service_browse(service, "/album/88", 0, 50, &listing, &error));
    g_assert_no_error(error);
    g_assert_cmpint(listing.kind, ==, GEEZER_ENTITY_ALBUM);
    g_assert_cmpstr(listing.title, ==, "Fixture album");
    g_assert_cmpstr(listing.subtitle, ==, "Fixture artist");
    g_assert_cmpstr(listing.artist_path, ==, "/artist/77");
    g_assert_cmpstr(listing.play_path, ==, "/album/88");
    assert_album_detail(listing.detail, "2026-01-02", "120 tracks · 6:00:00");
    g_assert_nonnull(strstr(listing.art_uri, "/cover/"));
    g_assert_cmpuint(listing.length, ==, 50);
    g_assert_true(listing.has_more);
    g_assert_null(listing.notice);
    geezer_listing_clear(&listing);
    guint headers = fixture.header_requests;
    g_assert_true(geezer_service_browse(service, "/album/88", 50, 50, &listing, &error));
    g_assert_cmpuint(fixture.header_requests, ==, headers);
    g_assert_null(listing.title); /* The controller retains the first header. */
    g_assert_cmpstr(listing.entries[0].album_path, ==, "/album/88");
    g_assert_cmpstr(listing.entries[0].album, ==, "Fixture album");
    g_assert_cmpstr(listing.entries[0].release_date, ==, "2026-01-02");
    geezer_listing_clear(&listing);

    g_assert_true(geezer_service_browse(service, "/playlist/1", 0, 50, &listing, &error));
    g_assert_cmpint(listing.kind, ==, GEEZER_ENTITY_PLAYLIST);
    g_assert_cmpstr(listing.title, ==, "Private fixture mix");
    g_assert_cmpstr(listing.subtitle, ==, "Fixture curator");
    g_assert_cmpstr(listing.entries[0].release_date, ==, "2026-01-02");
    g_assert_null(listing.artist_path);
    g_assert_nonnull(strstr(listing.detail, "103 tracks"));
    g_assert_nonnull(strstr(listing.art_uri, "/cover/"));
    geezer_listing_clear(&listing);

    g_assert_true(geezer_service_browse(service, "/artist/77", 0, 50, &listing, &error));
    g_assert_cmpint(listing.kind, ==, GEEZER_ENTITY_ARTIST);
    g_assert_cmpstr(listing.title, ==, "Fixture artist");
    g_assert_cmpstr(listing.detail, ==, "42 fans");
    g_assert_nonnull(strstr(listing.art_uri, "/artist/"));
    g_assert_cmpstr(listing.top_path, ==, "/artist/77/top");
    g_assert_cmpstr(listing.play_path, ==, listing.top_path);
    g_assert_cmpstr(listing.related_path, ==, "/artist/77/related");
    g_assert_cmpstr(listing.radio_path, ==, "/artist/77/radio");
    g_assert_cmpuint(listing.length, ==, 10);
    g_assert_cmpuint(listing.releases_length, ==, 12);
    g_assert_false(listing.has_more);
    g_assert_cmpint(listing.releases[0].kind, ==, GEEZER_ENTITY_ALBUM);
    g_assert_cmpstr(listing.releases[0].play_path, ==, "/album/88");
    g_assert_cmpstr(listing.releases[0].artist_path, ==, "/artist/77");
    g_assert_cmpstr(listing.releases[0].subtitle, ==, "Fixture artist");
    g_assert_cmpstr(listing.releases[0].art_uri, ==,
        "https://e-cdn-images.dzcdn.net/images/cover/abcdef0123456789abcdef0123456789/128x128-000000-80-0-0.jpg");
    assert_album_detail(listing.releases[0].detail, NULL, NULL);
    assert_album_detail(listing.releases[1].detail, "2026-01-02", NULL);
    g_assert_null(listing.releases[0].release_date);
    g_assert_cmpstr(listing.releases[1].release_date, ==, "2026-01-02");
    gchar *cursor = g_steal_pointer(&listing.release_cursor);
    g_assert_nonnull(cursor);
    geezer_listing_clear(&listing);
    g_assert_true(geezer_service_artist_releases(service, "/artist/77", 12, 12,
        GEEZER_RELEASE_ORDER_RANK, cursor, &listing, &error));
    g_free(cursor);
    g_assert_cmpint(listing.kind, ==, GEEZER_ENTITY_NONE);
    g_assert_cmpuint(listing.length, ==, 4);
    g_assert_false(listing.has_more);
    g_assert_cmpstr(listing.entries[0].path, ==, "/album/100");
    g_assert_cmpstr(listing.entries[0].release_date, ==, "2026-01-02");
    geezer_listing_clear(&listing);
    g_assert_true(geezer_service_browse(service, "/artist/77/top", 0, 50, &listing, &error));
    g_assert_cmpint(listing.kind, ==, GEEZER_ENTITY_NONE);
    g_assert_cmpuint(listing.length, ==, 30);
    g_assert_cmpstr(listing.play_path, ==, "/artist/77/top");
    g_assert_null(listing.top_path);
    geezer_listing_clear(&listing);

    g_assert_true(geezer_service_browse(service, "/search/track?q=invalid-links", 0, 10, &listing, &error));
    g_assert_cmpuint(listing.length, ==, 1);
    g_assert_null(listing.entries[0].artist_path);
    g_assert_null(listing.entries[0].album_path);
    geezer_listing_clear(&listing);
    GeezerTrack track = {.id = g_strdup("17")};
    g_assert_true(geezer_service_resolve(service, &track, NULL, &error));
    g_assert_cmpstr(track.artist_path, ==, "/artist/77");
    g_assert_cmpstr(track.album_path, ==, "/album/88");
    fixture.track_object = "{\"SNG_ID\":17,\"ART_NAME\":\"Artist Eight\",\"TRACK_TOKEN\":\"fixture\"}";
    g_assert_true(geezer_service_resolve(service, &track, NULL, &error));
    g_assert_cmpstr(track.artist, ==, "Artist Eight");
    g_assert_null(track.artist_path);
    g_assert_cmpstr(track.album_path, ==, "/album/88");
    geezer_track_clear(&track);
    geezer_service_free(service);
    g_free(fixture.last_query);
}

static const gchar album_lead_credits[] =
    "[{\"ART_ID\":77,\"ART_NAME\":\"Fixture artist\",\"ROLE_ID\":0,\"ARTISTS_SONGS_ORDER\":1}]";
static const gchar album_lead_header[] =
    "[{\"id\":77,\"name\":\"Fixture artist\",\"role\":\"Main\"}]";

static gchar *album_credit_tracks(const gchar *last_credits, gboolean changed_primary)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *results = cJSON_AddObjectToObject(root, "results");
    cJSON_AddNumberToObject(results, "total", 3);
    cJSON *data = cJSON_AddArrayToObject(results, "data");
    for (guint i = 0; i < 3; ++i) {
        cJSON *track = track_json(1000 + i);
        cJSON_ReplaceItemInObjectCaseSensitive(track, "TRACK_NUMBER", cJSON_CreateNumber(i + 1));
        const gchar *credits = i == 2 ? last_credits : album_lead_credits;
        if (credits) cJSON_AddItemToObject(track, "ARTISTS", geezer_json_parse(credits));
        if (i == 2 && changed_primary) {
            cJSON_ReplaceItemInObjectCaseSensitive(track, "ART_ID", cJSON_CreateNumber(99));
            cJSON_ReplaceItemInObjectCaseSensitive(track, "ART_NAME", cJSON_CreateString("Different lead"));
        }
        /* Personnel credits must not be mistaken for the display roster. */
        cJSON_AddItemToObject(track, "SNG_CONTRIBUTORS", geezer_json_parse(
            "{\"composer\":[\"Extra composer\"],\"artist\":[\"Combined, Names\"]}"));
        cJSON_AddStringToObject(track, "VERSION", "(Extended Version)");
        cJSON_AddItemToArray(data, track);
    }
    gchar *json = geezer_json_print(root);
    cJSON_Delete(root);
    return json;
}

static gchar *album_credit_header(const gchar *credits, const gchar *record_type)
{
    cJSON *root = geezer_json_parse("{\"id\":88,\"title\":\"Fixture album\","
        "\"artist\":{\"id\":77,\"name\":\"Fixture artist\"},\"nb_tracks\":3}");
    if (credits) cJSON_AddItemToObject(root, "contributors", geezer_json_parse(credits));
    cJSON_AddStringToObject(root, "record_type", record_type);
    gchar *json = geezer_json_print(root);
    cJSON_Delete(root);
    return json;
}

static void test_album_artist_metadata(void)
{
    /* Both Main and Featured guest billing must survive. The guest occurs
     * beyond the first local page, so the column decision uses the full reply. */
    const guint roles[] = {0, 5};
    for (guint i = 0; i < G_N_ELEMENTS(roles); ++i) {
        gchar *credits = g_strdup_printf("["
            "{\"ART_ID\":\"00088\",\"ART_NAME\":\"Guest & <Two>\",\"ROLE_ID\":%u,\"ARTISTS_SONGS_ORDER\":2},"
            "{\"ART_ID\":77,\"ART_NAME\":\"Fixture artist\",\"ROLE_ID\":0,\"ARTISTS_SONGS_ORDER\":1},"
            "{\"ART_ID\":88,\"ART_NAME\":\"Duplicate identity\",\"ROLE_ID\":5,\"ARTISTS_SONGS_ORDER\":3}]", roles[i]);
        gchar *tracks = album_credit_tracks(credits, FALSE);
        gchar *header = album_credit_header(album_lead_header, "album");
        Fixture fixture = {.album_tracks_json = tracks, .album_header_json = header};
        GeezerService *service = new_fixture(&fixture, NULL);
        GeezerListing listing = {0};
        GError *error = NULL;
        g_assert_true(geezer_service_browse(service, "/album/88", 0, 1, &listing, &error));
        g_assert_no_error(error);
        g_assert_cmpuint(listing.length, ==, 1);
        g_assert_true(listing.has_more);
        g_assert_cmpint(listing.album_artist_mode, ==, GEEZER_ALBUM_ARTISTS_WITH);
        g_assert_cmpuint(listing.n_album_artists, ==, 1);
        g_assert_cmpstr(listing.album_artists[0].path, ==, "/artist/77");
        g_assert_cmpint(listing.album_artists[0].role, ==, 0);
        g_assert_true(listing.entries[0].artists_known);
        g_assert_cmpuint(listing.entries[0].n_artists, ==, 1);
        g_assert_cmpstr(listing.entries[0].subtitle, ==, "Fixture artist");
        g_assert_cmpstr(listing.entries[0].album, ==, "Fixture album");
        g_assert_cmpstr(listing.entries[0].title, ==, "Fixture song");
        g_assert_cmpuint(listing.entries[0].track_number, ==, 1);
        g_assert_cmpuint(fixture.album_requests, ==, 1);
        g_assert_cmpuint(fixture.header_requests, ==, 2);
        g_assert_cmpuint(fixture.album_date_requests, ==, 1);
        guint requests = fixture.calls;
        geezer_listing_clear(&listing);
        g_assert_true(geezer_service_browse(service, "/album/88", 2, 1, &listing, &error));
        g_assert_no_error(error);
        g_assert_cmpuint(fixture.calls, ==, requests + 1); /* No per-song or repeated header lookup. */
        g_assert_cmpuint(fixture.header_requests, ==, 2);
        g_assert_cmpuint(fixture.album_date_requests, ==, 1);
        g_assert_null(listing.album_artists); /* Initial header belongs to the controller. */
        g_assert_cmpuint(listing.entries[0].track_number, ==, 3);
        g_assert_true(listing.entries[0].artists_known);
        g_assert_cmpuint(listing.entries[0].n_artists, ==, 2);
        const GeezerArtistCredit *artists = listing.entries[0].artists;
        g_assert_cmpstr(artists[0].path, ==, "/artist/77");
        g_assert_cmpstr(artists[1].path, ==, "/artist/88");
        g_assert_cmpstr(artists[1].name, ==, "Guest & <Two>");
        g_assert_cmpint(artists[1].role, ==, roles[i]);
        g_assert_cmpuint(artists[1].order, ==, 2);
        GeezerArtistCredit *copy = geezer_artist_credits_copy(artists, 2);
        g_assert_true(copy[1].name != artists[1].name);
        g_assert_true(copy[1].path != artists[1].path);
        geezer_listing_clear(&listing);
        g_assert_cmpstr(copy[1].name, ==, "Guest & <Two>");
        g_assert_cmpstr(copy[1].path, ==, "/artist/88");
        geezer_artist_credits_free(copy, 2);
        geezer_service_free(service);
        g_free(credits); g_free(tracks); g_free(header);
    }
}

static void assert_album_flags(Fixture *fixture, const gboolean *expected, guint count, guint public_reads)
{
    GeezerService *service = new_fixture(fixture, NULL);
    GError *error = NULL;
    guint headers = fixture->header_requests, dates = fixture->album_date_requests;
    /* Direct thumbnail collection, before browsing or priming any header. */
    GPtrArray *tracks = geezer_service_collect(service, "/album/88", &error);
    g_assert_no_error(error);
    g_assert_nonnull(tracks);
    g_assert_cmpuint(tracks->len, ==, count);
    g_assert_cmpuint(fixture->header_requests - headers, ==, public_reads);
    g_assert_cmpuint(fixture->album_date_requests, ==, dates);
    GeezerListing page = {0};
    g_assert_true(geezer_service_browse(service, "/album/88", 0, count, &page, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(page.length, ==, count);
    g_assert_cmpuint(fixture->header_requests - headers - (fixture->album_date_requests - dates), ==, public_reads + 1);
    for (guint i = 0; i < count; ++i) {
        g_autofree gchar *path = g_strdup_printf("/track/%u", i + 1);
        GeezerTrack *track = tracks->pdata[i];
        g_assert_cmpstr(page.entries[i].path, ==, path);
        g_assert_cmpstr(track->id, ==, path + strlen("/track/"));
        g_assert_cmpint(track->unavailable, ==, expected[i]);
        g_assert_cmpint(page.entries[i].unavailable, ==, expected[i]);
    }
    geezer_listing_clear(&page);
    g_ptr_array_unref(tracks);
    geezer_service_free(service);
}

static void test_album_availability_pages(void)
{
    GString *gateway = g_string_new("{\"results\":{\"data\":[");
    GString *header = g_string_new("{\"id\":88,\"tracks\":{\"data\":[");
    gboolean expected[15] = {0};
    for (guint i = 1; i <= 15; ++i) {
        expected[i - 1] = i == 1 || i == 15;
        g_string_append_printf(gateway, "%s{\"SNG_ID\":%u,\"RIGHTS\":{%s}}", i == 1 ? "" : ",", i,
            expected[i - 1] ? "" : "\"STREAM_SUB_AVAILABLE\":true,\"STREAM_ADS_AVAILABLE\":true");
        guint id = i % 15 + 1; /* Rotate the public rows: a positional join flags the wrong songs. */
        g_string_append_printf(header, "%s{\"id\":%u,\"readable\":%s}", i == 1 ? "" : ",", id,
            id == 1 || id == 15 ? "false" : "true");
    }
    Fixture f = {.album_tracks_json = g_string_append(gateway, "]}}")->str,
                 .album_header_json = g_string_append(header, "]}}")->str};
    assert_album_flags(&f, expected, 15, 1);
    GeezerService *service = new_fixture(&f, NULL);
    guint reads = f.header_requests;
    GeezerListing page = {0};
    GError *error = NULL;
    g_assert_true(geezer_service_browse(service, "/album/88", 1, 13, &page, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(page.length, ==, 13);
    g_assert_true(page.has_more);
    g_assert_cmpuint(f.header_requests, ==, reads); /* Every displayed row supplies rights. */
    geezer_listing_clear(&page);
    g_assert_true(geezer_service_browse(service, "/album/88", 14, 1, &page, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(page.length, ==, 1);
    g_assert_false(page.has_more);
    g_assert_true(page.entries[0].unavailable);
    g_assert_null(page.title);
    g_assert_cmpuint(f.header_requests, ==, reads + 1);
    g_assert_cmpuint(f.album_date_requests, ==, 1); /* First browse only. */
    geezer_listing_clear(&page);
    geezer_service_free(service);
    g_string_free(header, TRUE);
    g_string_free(gateway, TRUE);
}

static void test_album_availability_evidence(void)
{
    Fixture f = {.album_tracks_json = "{\"results\":{\"data\":["
        "{\"SNG_ID\":1,\"AVAILABLE\":false,\"RIGHTS\":{\"STREAM_SUB_AVAILABLE\":true}},"
        "{\"SNG_ID\":2,\"RIGHTS\":{\"STREAM_SUB_AVAILABLE\":false,\"STREAM_ADS_AVAILABLE\":false}},"
        "{\"SNG_ID\":3,\"AVAILABLE\":true,\"readable\":false},"
        "{\"SNG_ID\":4,\"readable\":false,\"RIGHTS\":{\"STREAM_SUB_AVAILABLE\":false,\"STREAM_ADS_AVAILABLE\":true}},"
        "{\"SNG_ID\":5,\"AVAILABLE\":false,\"FALLBACK\":{\"SNG_ID\":\"000105\"}},"
        "{\"SNG_ID\":6,\"RIGHTS\":{}},{\"SNG_ID\":7,\"FILESIZE_MP3_128\":0},"
        "{\"SNG_ID\":8,\"RIGHTS\":{\"STREAM_SUB_AVAILABLE\":false}},"
        "{\"SNG_ID\":9},{\"SNG_ID\":10},{\"SNG_ID\":11},{\"SNG_ID\":12}]}}",
        .album_header_json = "{\"id\":88,\"tracks\":{\"data\":["
        "{\"id\":1,\"readable\":true},{\"id\":2,\"readable\":true},"
        "{\"id\":3,\"readable\":false},{\"id\":4,\"readable\":false},{\"id\":5,\"readable\":false},"
        "{\"id\":6,\"readable\":false,\"alternative\":{\"id\":\"000106\",\"readable\":true}},"
        "{\"id\":8,\"readable\":\"false\"},{\"id\":9.1,\"readable\":false},"
        "{\"id\":10,\"readable\":false},{\"id\":10,\"readable\":true},{\"id\":\"11\",\"readable\":false},"
                "{\"id\":12,\"readable\":false,\"alternative\":{\"id\":112,\"readable\":false}}]}}"};
    gboolean expected[] = {TRUE, TRUE, FALSE, FALSE, FALSE, FALSE, FALSE, FALSE, FALSE, FALSE, TRUE, TRUE};
    assert_album_flags(&f, expected, G_N_ELEMENTS(expected), 1);
    f.album_header_json = "{\"id\":89,\"tracks\":{\"data\":[{\"id\":11,\"readable\":false}]}}";
    expected[10] = expected[11] = FALSE;
    assert_album_flags(&f, expected, G_N_ELEMENTS(expected), 1);
    f.album_header_json = "{\"id\":88,\"tracks\":{\"data\":[{\"id\":\"11\\u0000x\",\"readable\":false}]}}";
    assert_album_flags(&f, expected, G_N_ELEMENTS(expected), 1);
    f.album_header_json = "{\"id\":88,\"tracks\":{\"data\":[{\"id\":11.00000000000000001,\"readable\":false}]}}";
    assert_album_flags(&f, expected, G_N_ELEMENTS(expected), 1);
    f.album_header_json = "not JSON";
    assert_album_flags(&f, expected, G_N_ELEMENTS(expected), 1);
    f.album_tracks_json = "{\"results\":{\"data\":[{\"SNG_ID\":1,\"AVAILABLE\":false},{\"SNG_ID\":2,\"AVAILABLE\":false}]}}";
    assert_album_flags(&f, expected, 2, 0); /* Even a wholly unavailable album retains both rows. */
}

static gint64 album_lookup_elapsed(gpointer userdata, long timeout_ms)
{
    Fixture *f = userdata;
    /* Two GETs, including the failed second one, consume one job's six seconds. */
    g_assert_cmpint(timeout_ms, ==, f->header_requests == 1 ? 6000 : 1500);
    return timeout_ms == 6000 ? 4500000 : 1500000;
}

static void test_album_availability_collect_budget(void)
{
    Fixture f = {.album_tracks_json = "{\"results\":{\"data\":[{\"SNG_ID\":17},{\"SNG_ID\":18,\"AVAILABLE\":false}]}}",
                 .album_header_json = "{\"id\":216431,\"tracks\":{\"data\":[{\"id\":17,\"readable\":false}]}}"};
    GeezerService *service = new_fixture(&f, NULL);
    geezer_service_test_album_elapsed(service, album_lookup_elapsed);
    const char *paths[] = {"/album/216431", "/album/89", "/album/88"};
    GError *error = NULL;
    for (guint i = 0; i < G_N_ELEMENTS(paths); ++i) {
        if (i == 1) f.album_header_json = "not JSON";
        if (i == 2) f.album_header_json = "{\"id\":88,\"ORIGINAL_RELEASE_DATE\":\"2001-01-01\","
            "\"tracks\":{\"data\":[{\"id\":17,\"readable\":false}]}}";
        g_autoptr(GPtrArray) tracks = geezer_service_collect(service, paths[i], &error);
        g_assert_no_error(error);
        g_assert_cmpuint(tracks->len, ==, 2);
        g_assert_cmpint(((GeezerTrack *)tracks->pdata[0])->unavailable, ==, i == 0);
        g_assert_true(((GeezerTrack *)tracks->pdata[1])->unavailable);
        g_assert_cmpuint(f.header_requests, ==, MIN(i + 1, 2));
        g_assert_cmpuint(f.album_requests, ==, i + 1);
    }
    /* An ordinary first-page header is independent of the collection budget. */
    GeezerListing listing = {0};
    g_assert_true(geezer_service_browse(service, "/album/88", 0, 2, &listing, &error));
    g_assert_no_error(error);
    g_assert_true(listing.entries[0].unavailable);
    g_assert_cmpuint(f.header_requests, ==, 3);
    geezer_listing_clear(&listing);
    geezer_service_free(service);
}

static void test_album_track_numbers(void)
{
    static const struct { const gchar *json; guint expected; } cases[] = {
        {"1", 1}, {"12.0", 12}, {"1e2", 100}, {"\"00007\"", 7},
        {"4294967295", G_MAXUINT}, {"\"4294967295\"", G_MAXUINT},
        {NULL, 0}, {"null", 0}, {"true", 0}, {"[]", 0}, {"{}", 0},
        {"0", 0}, {"-3", 0}, {"1.25", 0}, {"4294967295.5", 0},
        {"4294967296", 0}, {"4294967297", 0}, {"\"4294967296\"", 0},
        {"9223372036854775807", 0}, {"1e309", 0},
        {"\"999999999999999999999999999999\"", 0},
        {"\"\"", 0}, {"\"-1\"", 0}, {"\"+3\"", 0}, {"\"3.5\"", 0},
        {"\" 3\"", 0}, {"\"3/12\"", 0}
    };
    cJSON *root = cJSON_CreateObject();
    cJSON *results = cJSON_AddObjectToObject(root, "results");
    cJSON *data = cJSON_AddArrayToObject(results, "data");
    cJSON_AddNumberToObject(results, "total", G_N_ELEMENTS(cases));
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        cJSON *track = track_json(1000 + i);
        cJSON_DeleteItemFromObjectCaseSensitive(track, "TRACK_NUMBER");
        if (cases[i].json)
            cJSON_AddItemToObject(track, "TRACK_NUMBER", cJSON_CreateRaw(cases[i].json));
        /* Offset the disk cases so reading the track field accidentally
         * cannot satisfy the disk-number assertions. */
        guint disk_case = (i + 1) % G_N_ELEMENTS(cases);
        cJSON_DeleteItemFromObjectCaseSensitive(track, "DISK_NUMBER");
        if (cases[disk_case].json)
            cJSON_AddItemToObject(track, "DISK_NUMBER", cJSON_CreateRaw(cases[disk_case].json));
        cJSON_AddItemToArray(data, track);
    }
    gchar *tracks = geezer_json_print(root);
    cJSON_Delete(root);
    Fixture fixture = {.album_tracks_json = tracks, .header_error = TRUE};
    GeezerService *service = new_fixture(&fixture, NULL);
    GeezerListing listing = {0};
    GError *error = NULL;
    /* Header failure must not lose available track numbers. Malformed values
     * stay unknown instead of wrapping/truncating into a positive number. */
    g_assert_true(geezer_service_browse(service, "/album/88", 0, 50, &listing, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(listing.length, ==, G_N_ELEMENTS(cases));
    g_assert_nonnull(listing.notice);
    g_assert_true(listing.album_multiple_disks);
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        g_test_message("TRACK_NUMBER %s", cases[i].json ? cases[i].json : "missing");
        g_assert_cmpuint(listing.entries[i].track_number, ==, cases[i].expected);
        guint disk_case = (i + 1) % G_N_ELEMENTS(cases);
        g_assert_cmpuint(listing.entries[i].disk_number, ==, cases[disk_case].expected);
    }
    g_assert_cmpuint(fixture.album_requests, ==, 1);
    g_assert_cmpuint(fixture.header_requests, ==, 1);
    geezer_listing_clear(&listing);
    fixture.header_error = FALSE;
    g_assert_true(geezer_service_browse(service, "/search/track?q=fixture", 0, 1, &listing, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(listing.length, ==, 1);
    g_assert_cmpuint(listing.entries[0].track_number, ==, 0); /* Album-entry metadata only. */
    g_assert_cmpuint(listing.entries[0].disk_number, ==, 0);
    g_assert_false(listing.album_multiple_disks);
    geezer_listing_clear(&listing);
    geezer_service_free(service);
    g_free(fixture.last_query);
    g_free(tracks);
}

static void test_album_disk_sections(void)
{
    static const struct {
        const gchar *disks[3];
        guint expected[3];
        gboolean multiple;
    } cases[] = {
        {{"1", "1", "1"}, {1, 1, 1}, FALSE},
        {{NULL, NULL, NULL}, {0, 0, 0}, FALSE},
        {{"1", NULL, "1"}, {1, 0, 1}, FALSE},
        {{"1", "1.5", "4294967296"}, {1, 0, 0}, FALSE},
        {{"1", "\"2\"", "2"}, {1, 2, 2}, TRUE},
        {{"1", NULL, "2"}, {1, 0, 2}, TRUE},
        {{"2", "2", "2"}, {2, 2, 2}, TRUE},
        {{"3", "1", "3"}, {3, 1, 3}, TRUE}
    };
    for (guint c = 0; c < G_N_ELEMENTS(cases); ++c) {
        cJSON *root = cJSON_CreateObject();
        cJSON *results = cJSON_AddObjectToObject(root, "results");
        cJSON *data = cJSON_AddArrayToObject(results, "data");
        cJSON_AddNumberToObject(results, "total", 3);
        for (guint i = 0; i < 3; ++i) {
            cJSON *track = track_json(1000 + i);
            cJSON_DeleteItemFromObjectCaseSensitive(track, "DISK_NUMBER");
            if (cases[c].disks[i])
                cJSON_AddItemToObject(track, "DISK_NUMBER", cJSON_CreateRaw(cases[c].disks[i]));
            /* Restarts alone must never be interpreted as disk metadata. */
            cJSON_ReplaceItemInObjectCaseSensitive(track, "TRACK_NUMBER", cJSON_CreateNumber(i % 2 + 1));
            cJSON_AddItemToArray(data, track);
        }
        gchar *tracks = geezer_json_print(root);
        cJSON_Delete(root);
        Fixture fixture = {.album_tracks_json = tracks, .header_error = TRUE};
        GeezerService *service = new_fixture(&fixture, NULL);
        GeezerListing listing = {0};
        GError *error = NULL;
        g_assert_true(geezer_service_browse(service, "/album/88", 0, 50, &listing, &error));
        g_assert_no_error(error);
        g_assert_cmpuint(listing.length, ==, 3);
        g_assert_cmpint(listing.album_multiple_disks, ==, cases[c].multiple);
        for (guint i = 0; i < 3; ++i) {
            gchar *path = g_strdup_printf("/track/%u", 1000 + i);
            g_assert_cmpstr(listing.entries[i].path, ==, path);
            g_assert_cmpuint(listing.entries[i].disk_number, ==, cases[c].expected[i]);
            g_assert_cmpuint(listing.entries[i].track_number, ==, i % 2 + 1);
            g_free(path);
        }
        g_assert_cmpuint(fixture.album_requests, ==, 1);
        g_assert_cmpuint(fixture.header_requests, ==, 1);
        geezer_listing_clear(&listing);
        g_assert_false(listing.album_multiple_disks);
        geezer_service_free(service);
        g_free(tracks);
    }
}

static void test_album_disk_page_boundary(void)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *results = cJSON_AddObjectToObject(root, "results");
    cJSON *data = cJSON_AddArrayToObject(results, "data");
    cJSON_AddNumberToObject(results, "total", 51);
    for (guint i = 0; i < 51; ++i) {
        cJSON *track = track_json(1000 + i);
        cJSON_ReplaceItemInObjectCaseSensitive(track, "TRACK_NUMBER", cJSON_CreateNumber(i % 50 + 1));
        cJSON_ReplaceItemInObjectCaseSensitive(track, "DISK_NUMBER", cJSON_CreateNumber(i / 50 + 1));
        /* Missing artist credits make the independent artist summary stop
         * early; they must not hide Disk 2 beyond the first display page. */
        cJSON_AddItemToArray(data, track);
    }
    gchar *tracks = geezer_json_print(root);
    cJSON_Delete(root);
    Fixture fixture = {.album_tracks_json = tracks, .header_error = TRUE};
    GeezerService *service = new_fixture(&fixture, NULL);
    GeezerListing listing = {0};
    GError *error = NULL;
    g_assert_true(geezer_service_browse(service, "/album/88", 0, 50, &listing, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(listing.length, ==, 50);
    g_assert_true(listing.has_more);
    g_assert_true(listing.album_multiple_disks);
    for (guint i = 0; i < listing.length; ++i) {
        g_assert_cmpuint(listing.entries[i].disk_number, ==, 1);
        g_assert_cmpuint(listing.entries[i].track_number, ==, i + 1);
    }
    guint calls = fixture.calls;
    geezer_listing_clear(&listing);
    g_assert_true(geezer_service_browse(service, "/album/88", 50, 50, &listing, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(listing.length, ==, 1);
    g_assert_false(listing.has_more);
    g_assert_cmpstr(listing.entries[0].path, ==, "/track/1050");
    g_assert_cmpuint(listing.entries[0].disk_number, ==, 2);
    g_assert_cmpuint(listing.entries[0].track_number, ==, 1);
    /* The controller retains the initial full-response flag when appending. */
    g_assert_false(listing.album_multiple_disks);
    g_assert_cmpuint(fixture.calls, ==, calls + 1);
    g_assert_cmpuint(fixture.album_requests, ==, 2);
    g_assert_cmpuint(fixture.header_requests, ==, 1);
    geezer_listing_clear(&listing);
    geezer_service_free(service);
    g_free(tracks);
}

static void test_album_artist_modes(void)
{
    static const struct {
        const gchar *last_credits, *header_credits, *record_type;
        gboolean changed_primary, header_error;
        GeezerAlbumArtistMode expected;
    } cases[] = {
        {album_lead_credits, album_lead_header, "album", FALSE, FALSE, GEEZER_ALBUM_ARTISTS_NONE},
        {album_lead_credits, album_lead_header, "album", TRUE, FALSE, GEEZER_ALBUM_ARTISTS_ALL},
        {NULL, album_lead_header, "album", FALSE, FALSE, GEEZER_ALBUM_ARTISTS_ALL},
        {"[]", album_lead_header, "album", FALSE, FALSE, GEEZER_ALBUM_ARTISTS_ALL},
        {"[{\"ART_ID\":77,\"ART_NAME\":\"Fixture artist\",\"ROLE_ID\":0},null]",
            album_lead_header, "album", FALSE, FALSE, GEEZER_ALBUM_ARTISTS_ALL},
        {"[{\"ART_ID\":77,\"ART_NAME\":\"Fixture artist\",\"ROLE_ID\":0},"
         "{\"ART_NAME\":\"Unlinked guest\",\"ROLE_ID\":5}]",
            album_lead_header, "album", FALSE, FALSE, GEEZER_ALBUM_ARTISTS_ALL},
        {"[{\"ART_ID\":77,\"ART_NAME\":\"Fixture artist\",\"ROLE_ID\":0},"
         "{\"ART_ID\":88,\"ART_NAME\":\"Unknown role\",\"ROLE_ID\":42}]",
            album_lead_header, "album", FALSE, FALSE, GEEZER_ALBUM_ARTISTS_ALL},
        {album_lead_credits, "[{\"id\":77,\"name\":\"Fixture artist\",\"role\":\"Main\"},"
         "{\"id\":88,\"name\":\"Joint lead\",\"role\":\"Main\"}]", "album",
            FALSE, FALSE, GEEZER_ALBUM_ARTISTS_ALL},
        {album_lead_credits, album_lead_header, "compile", FALSE, FALSE, GEEZER_ALBUM_ARTISTS_ALL},
        {album_lead_credits, NULL, "album", FALSE, FALSE, GEEZER_ALBUM_ARTISTS_ALL},
        {album_lead_credits, album_lead_header, "album", FALSE, TRUE, GEEZER_ALBUM_ARTISTS_ALL},
        {album_lead_credits, "[{\"id\":77,\"name\":\"Fixture artist\",\"role\":\"Main\"},"
         "{\"id\":88,\"name\":\"Other credit\",\"role\":\"Unknown role\"}]", "album",
            FALSE, FALSE, GEEZER_ALBUM_ARTISTS_ALL}
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        gchar *tracks = album_credit_tracks(cases[i].last_credits, cases[i].changed_primary);
        gchar *header = album_credit_header(cases[i].header_credits, cases[i].record_type);
        Fixture fixture = {.album_tracks_json = tracks, .album_header_json = header,
                           .header_error = cases[i].header_error};
        GeezerService *service = new_fixture(&fixture, NULL);
        GeezerListing listing = {0};
        GError *error = NULL;
        g_assert_true(geezer_service_browse(service, "/album/88", 0, 3, &listing, &error));
        g_assert_no_error(error);
        g_assert_cmpint(listing.album_artist_mode, ==, cases[i].expected);
        g_assert_cmpuint(listing.length, ==, 3);
        g_assert_cmpstr(listing.entries[2].subtitle, ==,
                        cases[i].changed_primary ? "Different lead" : "Fixture artist");
        g_assert_cmpuint(fixture.header_requests, ==, cases[i].header_error ? 1 : 2);
        g_assert_cmpuint(fixture.album_date_requests, ==, cases[i].header_error ? 0 : 1);
        g_assert_cmpuint(fixture.album_requests, ==, 1);
        if (i == 4) {
            g_assert_false(listing.entries[2].artists_known);
            g_assert_cmpuint(listing.entries[2].n_artists, ==, 1);
        } else if (i == 5) {
            g_assert_true(listing.entries[2].artists_known);
            g_assert_cmpstr(listing.entries[2].artists[1].name, ==, "Unlinked guest");
            g_assert_null(listing.entries[2].artists[1].path);
        } else if (i == 6) {
            g_assert_cmpint(listing.entries[2].artists[1].role, ==, 42);
        } else if (i == 7) {
            g_assert_cmpuint(listing.n_album_artists, ==, 2);
            g_assert_cmpstr(listing.album_artists[1].name, ==, "Joint lead");
        }
        geezer_listing_clear(&listing);
        geezer_service_free(service);
        g_free(tracks); g_free(header);
    }
}

static void test_album_original_date_header(void)
{
    /* Synthetic metadata models the reported 1966/2017 disagreement; this is
     * not a captured response for the user's album. Only the original date
     * may be borrowed from the gateway; public credits/details stay intact. */
    const gchar *original = "{\"results\":{\"ALB_ID\":88,\"ORIGINAL_RELEASE_DATE\":\"1966-05-16\","
        "\"ALB_TITLE\":\"Private title must not replace public title\",\"ART_NAME\":\"Other artist\","
        "\"NB_SONG\":9,\"DURATION\":1,\"TYPE\":2,\"ARTISTS\":[]}}";
    const struct {
        const gchar *name, *reply, *public_original, *expected_date;
        gboolean transport_error, cancel, reusable;
    } cases[] = {
        {"matching original", original, NULL, "1966-05-16", FALSE, FALSE, TRUE},
        {"string identity", "{\"results\":{\"ALB_ID\":\"88\",\"ORIGINAL_RELEASE_DATE\":\"1966-05-16\"}}",
            NULL, "1966-05-16", FALSE, FALSE, TRUE},
        {"invalid date", "{\"results\":{\"ALB_ID\":88,\"ORIGINAL_RELEASE_DATE\":\"1966-02-29\"}}",
            NULL, "2017-01-01", FALSE, FALSE, TRUE},
        {"numeric date", "{\"results\":{\"ALB_ID\":88,\"ORIGINAL_RELEASE_DATE\":19660516}}",
            NULL, "2017-01-01", FALSE, FALSE, TRUE},
        {"missing date", "{\"results\":{\"ALB_ID\":88}}", NULL, "2017-01-01", FALSE, FALSE, TRUE},
        {"null date", "{\"results\":{\"ALB_ID\":88,\"ORIGINAL_RELEASE_DATE\":null}}",
            NULL, "2017-01-01", FALSE, FALSE, TRUE},
        {"empty date", "{\"results\":{\"ALB_ID\":88,\"ORIGINAL_RELEASE_DATE\":\"\"}}",
            NULL, "2017-01-01", FALSE, FALSE, TRUE},
        {"private fallbacks ignored", "{\"results\":{\"ALB_ID\":88,\"PHYSICAL_RELEASE_DATE\":\"1966-05-16\"}}",
            NULL, "2017-01-01", FALSE, FALSE, TRUE},
        {"different album", "{\"results\":{\"ALB_ID\":89,\"ORIGINAL_RELEASE_DATE\":\"1966-05-16\"}}",
            NULL, "2017-01-01", FALSE, FALSE, FALSE},
        {"fractional identity", "{\"results\":{\"ALB_ID\":88.5,\"ORIGINAL_RELEASE_DATE\":\"1966-05-16\"}}",
            NULL, "2017-01-01", FALSE, FALSE, FALSE},
        {"missing identity", "{\"results\":{\"ORIGINAL_RELEASE_DATE\":\"1966-05-16\"}}",
            NULL, "2017-01-01", FALSE, FALSE, FALSE},
        {"wrong envelope", "{\"results\":{\"DATA\":{\"ALB_ID\":88,\"ORIGINAL_RELEASE_DATE\":\"1966-05-16\"}}}",
            NULL, "2017-01-01", FALSE, FALSE, FALSE},
        {"gateway rejection", "{\"error\":{\"message\":\"private-date-CANARY\"}}",
            NULL, "2017-01-01", FALSE, FALSE, FALSE},
        {"invalid JSON", "not-json private-date-CANARY", NULL, "2017-01-01", FALSE, FALSE, FALSE},
        {"transport failure", NULL, NULL, "2017-01-01", TRUE, FALSE, FALSE},
        {"cancelled response", original, NULL, NULL, FALSE, TRUE, FALSE},
        {"public original already valid", original, "\"1965-01-01\"", "1965-01-01", FALSE, FALSE, TRUE},
        {"replace invalid public original", original, "\"0000-00-00\"", "1966-05-16", FALSE, FALSE, TRUE}
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        g_test_message("Original album header: %s", cases[i].name);
        gchar *tracks = album_credit_tracks(album_lead_credits, FALSE);
        gchar *initial = album_credit_header(album_lead_header, "album");
        cJSON *public = geezer_json_parse(initial);
        g_free(initial);
        cJSON_AddStringToObject(public, "release_date", "2017-01-01");
        cJSON_AddNumberToObject(public, "duration", 540);
        cJSON_AddStringToObject(public, "cover_medium",
            "https://e-cdn-images.dzcdn.net/images/cover/abcdef0123456789abcdef0123456789/250x250-000000-80-0-0.jpg");
        if (cases[i].public_original)
            cJSON_AddItemToObject(public, "ORIGINAL_RELEASE_DATE", geezer_json_parse(cases[i].public_original));
        gchar *header = geezer_json_print(public);
        cJSON_Delete(public);
        GCancellable *cancel = g_cancellable_new();
        Fixture fixture = {.album_tracks_json=tracks, .album_header_json=header,
            .album_date_json=cases[i].reply, .album_date_transport_error=cases[i].transport_error,
            .cancel_album_date=cases[i].cancel ? cancel : NULL};
        GeezerService *service = new_fixture(&fixture, cancel);
        GeezerListing listing = {0};
        GError *error = NULL;
        gboolean ok = geezer_service_browse(service, "/album/88", 0, 1, &listing, &error);
        guint extra = cases[i].public_original && !strcmp(cases[i].public_original, "\"1965-01-01\"") ? 0 : 1;
        g_assert_cmpuint(fixture.album_requests, ==, 1);
        g_assert_cmpuint(fixture.album_date_requests, ==, extra);
        g_assert_cmpuint(fixture.header_requests, ==, 1 + extra);
        g_assert_cmpuint(fixture.calls, ==, 4 + extra);
        if (cases[i].cancel) {
            g_assert_false(ok);
            g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
            g_assert_null(listing.entries); g_assert_null(listing.title);
            g_assert_null(listing.play_path); g_assert_null(listing.album_artists);
            g_clear_error(&error);
        } else {
            g_assert_true(ok);
            g_assert_no_error(error);
            g_assert_cmpstr(listing.title, ==, "Fixture album");
            g_assert_cmpstr(listing.subtitle, ==, "Fixture artist");
            g_assert_cmpstr(listing.artist_path, ==, "/artist/77");
            g_assert_nonnull(strstr(listing.art_uri, "abcdef0123456789abcdef0123456789"));
            assert_album_detail(listing.detail, cases[i].expected_date, "3 tracks · 9:00");
            g_assert_null(listing.notice);
            g_assert_cmpint(listing.album_artist_mode, ==, GEEZER_ALBUM_ARTISTS_NONE);
            g_assert_cmpuint(listing.n_album_artists, ==, 1);
            g_assert_cmpstr(listing.album_artists[0].path, ==, "/artist/77");
            g_assert_cmpuint(listing.length, ==, 1);
            g_assert_cmpuint(listing.entries[0].track_number, ==, 1);
            geezer_listing_clear(&listing);
            g_assert_true(geezer_service_browse(service, "/album/88", 2, 1, &listing, &error));
            g_assert_no_error(error);
            g_assert_cmpuint(fixture.calls, ==, 5 + extra);
            g_assert_cmpuint(fixture.album_date_requests, ==, extra);
            g_assert_cmpuint(fixture.header_requests, ==, 1 + extra);
            g_assert_null(listing.title);
        }
        g_assert_cmpint(geezer_service_rebind(service, token, "MP3_128", "42", NULL), ==, cases[i].reusable);
        geezer_listing_clear(&listing);
        geezer_service_free(service);
        g_object_unref(cancel);
        g_free(tracks); g_free(header);
    }
}

static void test_album_artist_incomplete_metadata(void)
{
    for (guint scenario = 0; scenario < 3; ++scenario) {
        cJSON *artists = geezer_json_parse(album_lead_credits);
        if (scenario == 1) {
            for (guint i = 0; i < 128; ++i) {
                cJSON *artist = cJSON_CreateObject();
                cJSON_AddNumberToObject(artist, "ART_ID", 100 + i);
                cJSON_AddStringToObject(artist, "ART_NAME", "Additional performer");
                cJSON_AddNumberToObject(artist, "ROLE_ID", 0);
                cJSON_AddItemToArray(artists, artist);
            }
        } else if (scenario == 2) {
            cJSON *artist = cJSON_CreateObject();
            gchar *name = g_strnfill(4097, 'x');
            cJSON_AddNumberToObject(artist, "ART_ID", 88);
            cJSON_AddStringToObject(artist, "ART_NAME", name);
            cJSON_AddNumberToObject(artist, "ROLE_ID", 5);
            cJSON_AddItemToArray(artists, artist);
            g_free(name);
        }
        gchar *credits = geezer_json_print(artists);
        cJSON_Delete(artists);
        gchar *tracks = album_credit_tracks(credits, FALSE);
        if (!scenario) {
            cJSON *document = geezer_json_parse(tracks);
            cJSON *results = cJSON_GetObjectItemCaseSensitive(document, "results");
            cJSON_ReplaceItemInObjectCaseSensitive(results, "total", cJSON_CreateNumber(4));
            g_free(tracks); tracks = geezer_json_print(document);
            cJSON_Delete(document);
        }
        gchar *header = album_credit_header(album_lead_header, "album");
        Fixture fixture = {.album_tracks_json = tracks, .album_header_json = header};
        GeezerService *service = new_fixture(&fixture, NULL);
        GeezerListing listing = {0};
        GError *error = NULL;
        g_assert_true(geezer_service_browse(service, "/album/88", 0, 3, &listing, &error));
        g_assert_no_error(error);
        g_assert_cmpint(listing.album_artist_mode, ==, GEEZER_ALBUM_ARTISTS_ALL);
        g_assert_cmpuint(listing.length, ==, 3);
        g_assert_cmpuint(listing.entries[2].n_artists, ==, scenario == 1 ? 128 : 1);
        g_assert_cmpint(listing.entries[2].artists_known, ==, scenario == 0);
        geezer_listing_clear(&listing);
        geezer_service_free(service);
        g_free(credits); g_free(tracks); g_free(header);
    }
}

static void test_partial_detail_pages(void)
{
    Fixture fixture = {.header_error = TRUE};
    GeezerService *service = new_fixture(&fixture, NULL);
    GeezerListing listing = {0};
    GError *error = NULL;
    g_assert_true(geezer_service_browse(service, "/album/88", 0, 50, &listing, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(listing.length, ==, 50);
    g_assert_cmpstr(listing.play_path, ==, "/album/88");
    g_assert_null(listing.title);
    g_assert_nonnull(listing.notice);
    g_assert_null(strstr(listing.notice, "CANARY"));
    geezer_listing_clear(&listing);
    fixture.header_error = FALSE; fixture.partial_header = TRUE;
    g_assert_true(geezer_service_browse(service, "/album/88", 0, 50, &listing, &error));
    g_assert_null(listing.title);
    g_assert_cmpstr(listing.subtitle, ==, "Fixture artist");
    g_assert_nonnull(strstr(listing.detail, "120 tracks"));
    g_assert_nonnull(strstr(listing.art_uri, "/cover/"));
    geezer_listing_clear(&listing);
    fixture.partial_header = FALSE;
    fixture.header_error = FALSE; fixture.top_error = TRUE;
    g_assert_true(geezer_service_browse(service, "/artist/77", 0, 50, &listing, &error));
    g_assert_cmpuint(listing.length, ==, 0);
    g_assert_cmpuint(listing.releases_length, ==, 12);
    g_assert_nonnull(listing.notice);
    g_assert_null(strstr(listing.notice, "CANARY"));
    geezer_listing_clear(&listing);
    fixture.top_error = FALSE; fixture.empty_top = TRUE;
    g_assert_true(geezer_service_browse(service, "/artist/77", 0, 50, &listing, &error));
    g_assert_cmpuint(listing.length, ==, 0);
    g_assert_cmpuint(listing.releases_length, ==, 12);
    g_assert_null(listing.notice); /* Empty is distinct from failed. */
    geezer_listing_clear(&listing);
    fixture.empty_top = FALSE; fixture.releases_error = TRUE;
    fixture.expected_release_order = "ALPHA";
    g_assert_true(geezer_service_browse_ordered(service, "/artist/77", 0, 50,
        GEEZER_RELEASE_ORDER_ALPHA, FALSE, &listing, &error));
    g_assert_cmpuint(listing.length, ==, 10);
    g_assert_cmpuint(listing.releases_length, ==, 0);
    g_assert_null(listing.notice);
    g_assert_true(listing.releases_has_more);
    g_assert_true(listing.releases_failed);
    g_assert_cmpint(listing.release_order, ==, GEEZER_RELEASE_ORDER_ALPHA);
    g_assert_null(listing.release_cursor);
    geezer_listing_clear(&listing);
    /* Retry the failed first page, not the usable header or ranked tracks. */
    guint headers = fixture.header_requests;
    fixture.releases_error = FALSE;
    g_assert_true(geezer_service_artist_releases(service, "/artist/77", 0, 12,
        GEEZER_RELEASE_ORDER_ALPHA, NULL, &listing, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(listing.length, ==, 12);
    g_assert_cmpint(listing.release_order, ==, GEEZER_RELEASE_ORDER_ALPHA);
    g_assert_nonnull(listing.release_cursor);
    g_assert_cmpuint(fixture.header_requests, ==, headers);
    geezer_listing_clear(&listing);
    fixture.expected_release_order = "RANK";
    fixture.releases_error = fixture.top_error = fixture.header_error = TRUE;
    g_assert_false(geezer_service_browse(service, "/artist/77", 0, 50, &listing, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_assert_null(strstr(error->message, "CANARY"));
    g_assert_null(listing.title); g_assert_null(listing.play_path);
    g_assert_null(listing.entries); g_assert_null(listing.releases);
    g_clear_error(&error);
    geezer_service_free(service);
}

static void test_detail_cancellation(void)
{
    const gchar *paths[] = {"/artist/77", "/album/88", "/playlist/1"};
    for (guint i = 0; i < G_N_ELEMENTS(paths); ++i) {
        GCancellable *cancel = g_cancellable_new();
        Fixture fixture = {.cancel_header = cancel};
        GeezerService *service = new_fixture(&fixture, cancel);
        GeezerListing listing = {0};
        GError *error = NULL;
        g_assert_true(geezer_service_authenticate(service, NULL, &error));
        guint calls = fixture.calls;
        g_assert_false(geezer_service_browse(service, paths[i], 0, 50, &listing, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
        g_assert_cmpuint(fixture.header_requests, ==, 1);
        g_assert_cmpuint(fixture.calls, ==, calls + (i == 0 ? 1 : 2));
        g_assert_null(listing.title); g_assert_null(listing.entries);
        g_assert_null(listing.releases); g_assert_null(listing.play_path);
        g_clear_error(&error);
        geezer_service_free(service);
        g_object_unref(cancel);
    }
}

static void test_release_types(void)
{
    static const struct { const gchar *fields; GeezerReleaseKind kind; } cases[] = {
        {"{\"TYPE\":0}", GEEZER_RELEASE_SINGLE},
        {"{\"TYPE\":\"0\"}", GEEZER_RELEASE_SINGLE},
        {"{\"TYPE\":1}", GEEZER_RELEASE_ALBUM},
        {"{\"TYPE\":\"1\"}", GEEZER_RELEASE_ALBUM},
        {"{\"TYPE\":2}", GEEZER_RELEASE_COMPILATION},
        {"{\"TYPE\":\"2\"}", GEEZER_RELEASE_COMPILATION},
        {"{\"TYPE\":3}", GEEZER_RELEASE_EP},
        {"{\"TYPE\":\"3\"}", GEEZER_RELEASE_EP},
        {"{\"TYPE\":4}", GEEZER_RELEASE_BUNDLE},
        {"{\"TYPE\":\"4\"}", GEEZER_RELEASE_BUNDLE},
        {"{}", GEEZER_RELEASE_UNKNOWN},
        {"{\"TYPE\":null}", GEEZER_RELEASE_UNKNOWN},
        {"{\"TYPE\":false}", GEEZER_RELEASE_UNKNOWN},
        {"{\"TYPE\":-1}", GEEZER_RELEASE_UNKNOWN},
        {"{\"TYPE\":0.25}", GEEZER_RELEASE_UNKNOWN},
        {"{\"TYPE\":99}", GEEZER_RELEASE_UNKNOWN},
        {"{\"TYPE\":\"0.0\"}", GEEZER_RELEASE_UNKNOWN},
        {"{\"TYPE\":\"unknown\"}", GEEZER_RELEASE_UNKNOWN},
        {"{\"TYPE\":\"999999999999999999999\"}", GEEZER_RELEASE_UNKNOWN},
        {"{\"record_type\":\"album\",\"TYPE\":0}", GEEZER_RELEASE_ALBUM},
        {"{\"record_type\":\"single\",\"TYPE\":1}", GEEZER_RELEASE_SINGLE},
        {"{\"record_type\":\"ep\",\"TYPE\":1}", GEEZER_RELEASE_EP},
        {"{\"record_type\":\"compile\",\"TYPE\":1}", GEEZER_RELEASE_COMPILATION},
        {"{\"record_type\":\"bundle\",\"TYPE\":1}", GEEZER_RELEASE_BUNDLE},
        {"{\"record_type\":\"future-format\",\"TYPE\":1}", GEEZER_RELEASE_UNKNOWN},
        {"{\"record_type\":\"compilation\",\"TYPE\":1}", GEEZER_RELEASE_UNKNOWN},
        {"{\"record_type\":\"\",\"TYPE\":3}", GEEZER_RELEASE_EP},
        {"{\"record_type\":false,\"TYPE\":3}", GEEZER_RELEASE_EP},
        {"{\"record_type\":null,\"TYPE\":3}", GEEZER_RELEASE_EP},
        {"{\"record_type\":\"\"}", GEEZER_RELEASE_UNKNOWN},
        {"{\"TYPE\":1,\"SUBTYPES\":{\"isLive\":true}}", GEEZER_RELEASE_LIVE_ALBUM},
        {"{\"record_type\":\"album\",\"TYPE\":0,\"SUBTYPES\":{\"isLive\":true}}", GEEZER_RELEASE_LIVE_ALBUM},
        {"{\"TYPE\":\"1\",\"SUBTYPES\":{\"isCompilation\":true}}", GEEZER_RELEASE_COMPILATION},
        {"{\"TYPE\":1,\"SUBTYPES\":{\"isLive\":true,\"isCompilation\":true}}", GEEZER_RELEASE_COMPILATION},
        {"{\"TYPE\":1,\"SUBTYPES\":{\"isStudio\":false,\"isLive\":false,\"isCompilation\":false}}", GEEZER_RELEASE_ALBUM},
        {"{\"TYPE\":1,\"SUBTYPES\":{\"isLive\":\"true\",\"isCompilation\":1}}", GEEZER_RELEASE_ALBUM},
        {"{\"TYPE\":2,\"SUBTYPES\":{\"isCompilation\":false,\"isLive\":true}}", GEEZER_RELEASE_COMPILATION},
        {"{\"record_type\":\"compile\",\"TYPE\":1,\"SUBTYPES\":{\"isLive\":true}}", GEEZER_RELEASE_COMPILATION},
        {"{\"TYPE\":0,\"SUBTYPES\":{\"isLive\":true}}", GEEZER_RELEASE_SINGLE},
        {"{\"TYPE\":3,\"SUBTYPES\":{\"isLive\":true}}", GEEZER_RELEASE_EP},
        {"{\"TYPE\":4,\"SUBTYPES\":{\"isCompilation\":true}}", GEEZER_RELEASE_BUNDLE},
        {"{\"record_type\":\"future-format\",\"TYPE\":1,\"SUBTYPES\":{\"isLive\":true}}", GEEZER_RELEASE_UNKNOWN},
        {"{\"SUBTYPES\":{\"isLive\":true}}", GEEZER_RELEASE_UNKNOWN},
    };
    /* Search still serves the gateway/public album metadata, independently
     * of the anonymous artist discography schema. */
    DateFixture fixture = {.output = "ALBUM"};
    GeezerService *service = new_fixture(&fixture.common, NULL);
    geezer_service_test_set_transport(service, date_transport, &fixture);
    GError *error = NULL;
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        cJSON *album = geezer_json_parse(cases[i].fields);
        cJSON_AddStringToObject(album, "ALB_ID", "88");
        gchar *object = geezer_json_print(album);
        cJSON_Delete(album);
        fixture.object = object;
        GeezerListing listing = {0};
        g_assert_true(geezer_service_browse(service, "/search/album?q=type", 0, 1, &listing, &error));
        g_assert_no_error(error);
        g_free(object);
        g_assert_cmpuint(listing.length, ==, 1);
        g_assert_cmpint(listing.entries[0].kind, ==, GEEZER_ENTITY_ALBUM);
        g_assert_cmpint(listing.entries[0].release_kind, ==, cases[i].kind);
        g_assert_cmpstr(listing.entries[0].path, ==, "/album/88");
        g_assert_cmpstr(listing.entries[0].play_path, ==, "/album/88");
        geezer_listing_clear(&listing);
    }
    geezer_service_free(service);
}

static void assert_raw_releases(const GeezerEntry *entries, gsize length, gsize offset)
{
    for (gsize i = 0; i < length; ++i) {
        gsize position = offset + i;
        gchar *expected_path = g_strdup_printf("/album/%" G_GSIZE_FORMAT, 88 + position);
        g_assert_cmpstr(entries[i].path, ==, expected_path);
        GeezerReleaseKind kind = position < 100 ? GEEZER_RELEASE_ALBUM :
            position < 110 ? GEEZER_RELEASE_EP : position < 120 ? GEEZER_RELEASE_SINGLE :
            position < 123 ? GEEZER_RELEASE_LIVE_ALBUM : position < 125 ? GEEZER_RELEASE_COMPILATION : GEEZER_RELEASE_UNKNOWN;
        g_assert_cmpint(entries[i].release_kind, ==, kind);
        g_free(expected_path);
    }
}

static void test_raw_discography_pages(void)
{
    Fixture fixture = {.mixed_releases = TRUE};
    GeezerService *service = new_fixture(&fixture, NULL);
    GeezerListing listing = {0};
    GError *error = NULL;
    g_assert_true(geezer_service_browse(service, "/artist/77", 0, 50, &listing, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(listing.length, ==, 10);
    g_assert_cmpuint(listing.releases_length, ==, 12);
    g_assert_true(listing.releases_has_more);
    g_assert_false(listing.releases_failed);
    assert_raw_releases(listing.releases, listing.releases_length, 0);
    g_assert_cmpuint(fixture.last_release_limit, ==, 12);
    gchar *cursor = g_steal_pointer(&listing.release_cursor);
    geezer_listing_clear(&listing);
    const gsize offsets[] = {12, 62, 112, 125, 125};
    const gsize lengths[] = {50, 50, 13, 0, 2};
    for (guint i = 0; i < G_N_ELEMENTS(offsets); ++i) {
        g_assert_nonnull(cursor);
        gsize raw = fixture.raw_edges;
        g_assert_true(geezer_service_artist_releases(service, "/artist/77", offsets[i], 50,
            GEEZER_RELEASE_ORDER_RANK, cursor, &listing, &error));
        g_free(cursor);
        cursor = g_steal_pointer(&listing.release_cursor);
        g_assert_cmpuint(fixture.raw_edges - raw, ==, i == 4 ? 40 : 50);
        g_assert_no_error(error);
        g_assert_cmpuint(listing.length, ==, lengths[i]);
        g_assert_cmpint(listing.has_more, ==, i + 1 < G_N_ELEMENTS(offsets));
        assert_raw_releases(listing.entries, listing.length, offsets[i]);
        geezer_listing_clear(&listing);
    }
    g_assert_null(cursor);
    g_assert_cmpuint(fixture.release_requests, ==, 11);
    g_assert_cmpuint(fixture.anonymous_requests, ==, 6);
    geezer_service_free(service);
}

static void test_artist_release_routes(void)
{
    Fixture fixture = {0};
    GeezerService *service = new_fixture(&fixture, NULL);
    GeezerListing page = {0};
    GError *error = NULL;
    const gchar *unsupported[] = {"/artist/77/unknown", "https://www.deezer.com/en/artist/77/unknown?ref=test"};
    for (guint i = 0; i < G_N_ELEMENTS(unsupported); ++i) {
        g_assert_false(geezer_service_browse(service, unsupported[i], 0, 50, &page, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        g_clear_error(&error);
        g_assert_null(geezer_service_collect(service, unsupported[i], &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        g_clear_error(&error);
    }
    const struct { const gchar *path; gsize limit; } invalid[] = {
        {unsupported[0], 50}, {"/artist/77/top", 50}, {"/artist/x", 50}, {"/album/77", 50},
        {"/artist/77", 0}, {"/artist/77", 51}
    };
    for (guint i = 0; i < G_N_ELEMENTS(invalid); ++i) {
        g_assert_false(geezer_service_artist_releases(service, invalid[i].path, 0, invalid[i].limit,
                                                      GEEZER_RELEASE_ORDER_RANK, NULL, &page, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        g_clear_error(&error);
        g_assert_null(page.entries);
    }
    const struct { GeezerReleaseOrder order; gsize offset; const gchar *cursor; } bad_pages[] = {
        {GEEZER_RELEASE_ORDER_COUNT, 0, NULL}, {(GeezerReleaseOrder)-1, 0, NULL},
        {GEEZER_RELEASE_ORDER_DATE, 1, NULL}, {GEEZER_RELEASE_ORDER_ALPHA, 1, ""},
        {GEEZER_RELEASE_ORDER_RANK, 0, "stale"}, {GEEZER_RELEASE_ORDER_RANK, 1, "bad\ncursor"}
    };
    for (guint i = 0; i < G_N_ELEMENTS(bad_pages); ++i) {
        g_assert_false(geezer_service_artist_releases(service, "/artist/77", bad_pages[i].offset, 1,
            bad_pages[i].order, bad_pages[i].cursor, &page, &error));
        g_assert_nonnull(error);
        g_clear_error(&error);
        g_assert_null(page.entries);
        g_assert_null(page.release_cursor);
    }
    g_assert_false(geezer_service_browse_ordered(service, "/artist/77", 0, 50,
        GEEZER_RELEASE_ORDER_COUNT, FALSE, &page, &error));
    g_assert_nonnull(error);
    g_clear_error(&error);
    g_assert_cmpuint(fixture.calls, ==, 0); /* Rejected before authentication or discography I/O. */
    geezer_service_free(service);
}

static void test_main_artist_discography(void)
{
    Fixture fixture = {.role_discography = TRUE};
    GeezerService *service = new_fixture(&fixture, NULL);
    GeezerListing listing = {0};
    GError *error = NULL;
    const struct {
        GeezerReleaseOrder order;
        const gchar *wire, *paths[5];
    } cases[] = {
        {GEEZER_RELEASE_ORDER_RANK, "RANK", {"/album/9000", "/album/9002", "/album/9004", "/album/9005", "/album/9007"}},
        {GEEZER_RELEASE_ORDER_DATE, "RELEASE_DATE", {"/album/9007", "/album/9002", "/album/9005", "/album/9004", "/album/9000"}},
        {GEEZER_RELEASE_ORDER_ALPHA, "ALPHA", {"/album/9004", "/album/9000", "/album/9005", "/album/9007", "/album/9002"}}
    };
    for (guint c = 0; c < G_N_ELEMENTS(cases); ++c) {
        fixture.expected_release_order = cases[c].wire;
        g_assert_true(geezer_service_browse_ordered(service, "/artist/77", 0, 50,
            cases[c].order, FALSE, &listing, &error));
        g_assert_no_error(error);
        g_assert_cmpint(listing.release_order, ==, cases[c].order);
        g_assert_false(listing.releases_failed);
        g_assert_false(listing.releases_has_more);
        g_assert_null(listing.release_cursor);
        g_assert_cmpuint(listing.releases_length, ==, 5);
        g_assert_cmpuint(listing.length, ==, 10);
        for (gsize i = 0; i < listing.length; ++i) {
            gchar *path = g_strdup_printf("/track/%zu", 1000 + i);
            g_assert_cmpstr(listing.entries[i].path, ==, path);
            g_free(path);
        }
        for (guint i = 0; i < 5; ++i)
            g_assert_cmpstr(listing.releases[i].path, ==, cases[c].paths[i]);
        if (cases[c].order == GEEZER_RELEASE_ORDER_RANK) {
            g_assert_cmpstr(listing.releases[2].artist_path, ==, "/artist/99");
            g_assert_cmpstr(listing.releases[2].title, ==, "Amber");
            g_assert_cmpstr(listing.releases[2].release_date, ==, "2005-01-01");
            g_assert_null(listing.releases[4].artist_path);
        }
        geezer_listing_clear(&listing);

        gchar *cursor = NULL;
        for (gsize offset = 0; offset < 5; offset += 2) {
            g_assert_true(geezer_service_artist_releases(service, "/artist/77", offset, 2,
                cases[c].order, cursor, &listing, &error));
            g_assert_no_error(error);
            g_assert_cmpuint(fixture.last_release_offset, ==, offset);
            g_assert_cmpuint(fixture.last_release_limit, ==, 2);
            g_assert_cmpint(listing.release_order, ==, cases[c].order);
            g_assert_cmpuint(listing.length, ==, offset == 4 ? 1 : 2);
            g_assert_cmpint(listing.has_more, ==, offset < 4);
            for (gsize i = 0; i < listing.length; ++i)
                g_assert_cmpstr(listing.entries[i].path, ==, cases[c].paths[offset + i]);
            g_free(cursor);
            cursor = g_steal_pointer(&listing.release_cursor);
            g_assert_cmpint(cursor != NULL, ==, listing.has_more);
            geezer_listing_clear(&listing);
        }
        g_assert_cmpuint(fixture.release_requests, ==, (c + 1) * (4 + 2 * (N_SECTIONS - 1)));
        g_assert_cmpuint(fixture.header_requests, ==, c + 1);
    }
    geezer_service_free(service);
}

static void test_artist_release_cancellation(void)
{
    for (guint landing = 0; landing < 2; ++landing) {
        for (guint phase = 0; phase < 3; ++phase) {
            GCancellable *cancel = g_cancellable_new();
            Fixture fixture = {.expected_release_order = "RELEASE_DATE"};
            if (phase == 0) g_cancellable_cancel(cancel);
            else if (phase == 1) fixture.cancel_anonymous_auth = cancel;
            else fixture.cancel_releases = cancel;
            GeezerService *service = new_fixture(&fixture, cancel);
            GeezerListing page = {0};
            GError *error = NULL;
            gboolean ok = landing ? geezer_service_browse_ordered(service, "/artist/77", 0, 50,
                GEEZER_RELEASE_ORDER_DATE, FALSE, &page, &error) :
                geezer_service_artist_releases(service, "/artist/77", 0, 50,
                GEEZER_RELEASE_ORDER_DATE, NULL, &page, &error);
            g_assert_false(ok);
            g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
            g_assert_null(page.entries);
            g_assert_null(page.releases);
            g_assert_null(page.title);
            g_assert_null(page.release_cursor);
            g_assert_cmpuint(fixture.anonymous_requests, ==, phase > 0);
            g_assert_cmpuint(fixture.release_requests, ==, phase == 2);
            if (phase == 0) g_assert_cmpuint(fixture.calls, ==, 0);
            if (!landing) g_assert_cmpuint(fixture.authentications, ==, 0);
            g_clear_error(&error);
            geezer_listing_clear(&page);
            geezer_service_free(service);
            g_object_unref(cancel);
        }
    }
}

static void test_artist_release_retry(void)
{
    Fixture fixture = {.expected_release_order = "ALPHA"};
    GeezerService *service = new_fixture(&fixture, NULL);
    GeezerListing first = {0}, page = {0};
    GError *error = NULL;
    g_assert_true(geezer_service_artist_releases(service, "/artist/77", 0, 12,
        GEEZER_RELEASE_ORDER_ALPHA, NULL, &first, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(first.length, ==, 12);
    g_assert_true(first.has_more);
    g_assert_nonnull(first.release_cursor);
    const gchar *invalid[] = {"not-json", "{}", "{\"data\":null}",
        "{\"errors\":[{\"message\":\"private-CANARY\"}]}"};
    for (guint i = 0; i < G_N_ELEMENTS(invalid); ++i) {
        fixture.release_reply = invalid[i];
        g_assert_false(geezer_service_artist_releases(service, "/artist/77", 12, 12,
            GEEZER_RELEASE_ORDER_ALPHA, first.release_cursor, &page, &error));
        g_assert_nonnull(error);
        g_assert_null(strstr(error->message, "CANARY"));
        g_clear_error(&error);
        g_assert_cmpuint(page.length, ==, 0);
        g_assert_null(page.entries);
        g_assert_null(page.release_cursor);
        g_assert_cmpuint(fixture.release_requests, ==, i + 2);
    }
    fixture.release_reply = NULL;
    g_assert_true(geezer_service_artist_releases(service, "/artist/77", 12, 12,
        GEEZER_RELEASE_ORDER_ALPHA, first.release_cursor, &page, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(page.length, ==, 4);
    g_assert_false(page.has_more);
    g_assert_null(page.release_cursor);
    g_assert_cmpuint(fixture.authentications, ==, 0);
    g_assert_cmpuint(fixture.header_requests, ==, 0);
    geezer_listing_clear(&page);
    geezer_listing_clear(&first);
    geezer_service_free(service);
}

static void test_discography_request_errors(void)
{
    const struct { const gchar *rate_limited_url, *auth, *reply, *message; guint calls; } cases[] = {
        {anonymous_auth_url, NULL, NULL, "HTTP request failed (429)", 1},
        {catalogue_url, NULL, NULL, "HTTP request failed (429)", 2},
        {NULL, "not-json private-CANARY", NULL, "server returned invalid JSON", 1},
        {NULL, NULL, "not-json private-CANARY", "server returned invalid JSON", 2}
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        Fixture fixture = {.rate_limited_url = cases[i].rate_limited_url,
            .anonymous_auth_json = cases[i].auth, .release_reply = cases[i].reply};
        GeezerService *service = new_fixture(&fixture, NULL);
        GeezerListing page = {0};
        GError *error = NULL;
        g_assert_false(geezer_service_artist_releases(service, "/artist/77", 0, 1,
            GEEZER_RELEASE_ORDER_RANK, NULL, &page, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        g_assert_cmpstr(error->message, ==, cases[i].message);
        g_assert_cmpuint(fixture.calls, ==, cases[i].calls);
        g_assert_null(page.entries);
        g_assert_null(page.release_cursor);
        g_clear_error(&error);
        geezer_service_free(service);
    }
}

static void test_discography_invalid_connections(void)
{
    Fixture fixture = {.anonymous_auth_json = "{\"jwt\":\"private-CANARY\\r\\n\"}"};
    GeezerService *service = new_fixture(&fixture, NULL);
    GeezerListing first = {0}, page = {0};
    GError *error = NULL;
    g_assert_false(geezer_service_artist_releases(service, "/artist/77", 0, 1,
        GEEZER_RELEASE_ORDER_RANK, NULL, &first, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_assert_null(strstr(error->message, "CANARY"));
    g_clear_error(&error);
    g_assert_cmpuint(fixture.release_requests, ==, 0);
    fixture.anonymous_auth_json = NULL;
    g_assert_true(geezer_service_artist_releases(service, "/artist/77", 0, 1,
        GEEZER_RELEASE_ORDER_RANK, NULL, &first, &error));
    const struct { const gchar *artist; guint count; gboolean more; const gchar *end; } cases[] = {
        {"78", 1, TRUE, "next"}, {"77", 2, TRUE, "next"}, {"77", 0, TRUE, "next"},
        {"77", 1, TRUE, NULL}, {"77", 1, TRUE, ""}, {"77", 1, TRUE, "next\ncursor"},
        {"77", 1, TRUE, "fixture:RANK+0/1"}, {"77", 1, FALSE, "fixture:RANK+0/1"}
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        cJSON *edges, *root = discography_fixture_connection(cases[i].artist, cases[i].more, cases[i].end, &edges);
        for (guint j = 0; j < cases[i].count; ++j) release_node(edges, 89 + j, "Album", "77", "1992-01-01", STUDIO);
        gchar *response = geezer_json_print(root);
        cJSON_Delete(root);
        fixture.release_reply = response;
        g_assert_false(geezer_service_artist_releases(service, "/artist/77", 1, 1,
            GEEZER_RELEASE_ORDER_RANK, first.release_cursor, &page, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        g_clear_error(&error);
        g_assert_null(page.entries);
        g_assert_null(page.release_cursor);
        fixture.release_reply = NULL;
        g_free(response);
    }
    g_assert_true(geezer_service_artist_releases(service, "/artist/77", 1, 1,
        GEEZER_RELEASE_ORDER_RANK, first.release_cursor, &page, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(page.length, ==, 1);
    g_assert_cmpstr(page.entries[0].path, ==, "/album/89");
    geezer_listing_clear(&first);
    geezer_listing_clear(&page);
    geezer_service_free(service);
}

static void test_discography_cross_section_retry(void)
{
    Fixture fixture = {.mixed_releases = TRUE};
    GeezerService *service = new_fixture(&fixture, NULL);
    GeezerListing page = {0};
    GError *error = NULL;
    g_assert_true(geezer_service_artist_releases(service, "/artist/77", 0, 50,
        GEEZER_RELEASE_ORDER_RANK, NULL, &page, &error));
    gchar *cursor = g_steal_pointer(&page.release_cursor);
    geezer_listing_clear(&page);
    /* Finish the studio section on an exact boundary: the next call must
     * start EP at null, not send studio's final endCursor to the EP query. */
    g_assert_true(geezer_service_artist_releases(service, "/artist/77", 50, 50,
        GEEZER_RELEASE_ORDER_RANK, cursor, &page, &error));
    g_free(cursor);
    cursor = g_steal_pointer(&page.release_cursor);
    geezer_listing_clear(&page);
    geezer_service_free(service);
    service = new_fixture(&fixture, NULL); /* No dependency on previous handle. */
    guint calls = fixture.calls;
    for (guint i = 0; i < 3; ++i) {
        g_assert_false(geezer_service_artist_releases(service, i == 0 ? "/artist/78" : "/artist/77",
            i == 1 ? 99 : 100, 20, i == 2 ? GEEZER_RELEASE_ORDER_DATE : GEEZER_RELEASE_ORDER_RANK,
            cursor, &page, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        g_clear_error(&error);
    }
    g_assert_cmpuint(fixture.calls, ==, calls);
    fixture.fail_release_request = fixture.release_requests + 2;
    g_assert_false(geezer_service_artist_releases(service, "/artist/77", 100, 20,
        GEEZER_RELEASE_ORDER_RANK, cursor, &page, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_clear_error(&error);
    g_assert_null(page.entries);
    g_assert_null(page.release_cursor);
    g_assert_true(geezer_service_artist_releases(service, "/artist/77", 100, 20,
        GEEZER_RELEASE_ORDER_RANK, cursor, &page, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(page.length, ==, 20);
    assert_raw_releases(page.entries, 20, 100);
    g_assert_nonnull(page.release_cursor);
    geezer_listing_clear(&page);
    g_free(cursor);
    geezer_service_free(service);
}

static void test_discography_raw_limit(gconstpointer data)
{
    gboolean filtered = GPOINTER_TO_INT(data);
    Fixture fixture = {.long_filtered_page = filtered, .studio_total = filtered ? 0 : 10005};
    GeezerService *service = new_fixture(&fixture, NULL);
    GeezerListing page = {0};
    GError *error = NULL;
    gchar *cursor = NULL;
    /* Leave one raw edge for a two-row request using the actual continuation.
     * Its published offset is 9999 for Studio but still zero for filtered Other. */
    gsize offset = 0;
    do {
        gsize before = fixture.raw_edges;
        gsize remaining = GEEZER_ARTIST_RELEASE_LIMIT - before;
        gsize limit = remaining == 1 ? 2 : MIN(47, remaining - 1);
        gsize expected = MIN(limit, remaining);
        if (remaining == 1) {
            g_assert_nonnull(cursor);
            g_assert_cmpuint(offset, ==, filtered ? 0 : 9999);
            guint calls = fixture.calls;
            g_assert_false(geezer_service_artist_releases(service, "/artist/77", G_MAXSIZE, limit,
                GEEZER_RELEASE_ORDER_RANK, cursor, &page, &error));
            g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
            g_clear_error(&error);
            g_assert_null(page.entries);
            g_assert_null(page.release_cursor);
            g_assert_cmpuint(fixture.calls, ==, calls);
        }
        g_assert_true(geezer_service_artist_releases(service, "/artist/77", offset, limit,
            GEEZER_RELEASE_ORDER_RANK, cursor, &page, &error));
        g_assert_no_error(error);
        g_assert_cmpuint(fixture.last_release_offset, ==, before);
        g_assert_cmpuint(page.length, ==, filtered ? 0 : expected);
        offset += page.length;
        g_assert_cmpuint(fixture.last_release_limit, ==, expected);
        g_assert_cmpuint(fixture.raw_edges - before, ==, expected);
        g_assert_cmpint(page.has_more, ==, fixture.raw_edges < GEEZER_ARTIST_RELEASE_LIMIT);
        g_assert_cmpint(page.release_cursor != NULL, ==, page.has_more);
        if (page.has_more) { g_assert_null(page.notice); g_assert_cmpstr(cursor, !=, page.release_cursor); }
        else g_assert_cmpstr(page.notice, ==, GEEZER_ARTIST_RELEASE_LIMIT_NOTICE);
        g_free(cursor);
        cursor = g_steal_pointer(&page.release_cursor);
        geezer_listing_clear(&page);
    } while (cursor);
    g_assert_cmpuint(fixture.raw_edges, ==, 10000);
    g_assert_cmpuint(fixture.authentications, ==, 0);
    geezer_service_free(service);
}

static void test_main_artist_discography_empty(void)
{
    Fixture fixture = {.empty_releases = TRUE};
    GeezerService *service = new_fixture(&fixture, NULL);
    GeezerListing listing = {0};
    GError *error = NULL;
    g_assert_true(geezer_service_browse(service, "/artist/77", 0, 50, &listing, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(listing.length, ==, 10);
    g_assert_cmpuint(listing.releases_length, ==, 0);
    g_assert_false(listing.releases_has_more);
    g_assert_false(listing.releases_failed);
    g_assert_null(listing.release_cursor);
    geezer_listing_clear(&listing);
    g_assert_true(geezer_service_artist_releases(service, "/artist/77", 0, 50,
        GEEZER_RELEASE_ORDER_RANK, NULL, &listing, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(listing.length, ==, 0);
    g_assert_false(listing.has_more);
    g_assert_cmpuint(fixture.release_requests, ==, 2 * N_SECTIONS);
    geezer_listing_clear(&listing);
    geezer_service_free(service);
}

typedef struct {
    Fixture common;
    guint totals[3], reads[3], writes, last_kind;
    gsize last_offsets[3], reject_after;
    guint reject_kind, invalid_kind, return_all_on_read, paging_kind;
    const gchar *invalid_entry, *invalid_total, *profile_data, *write_reply, *paging[2];
    gboolean omit_total, repeat_page, incomplete_page, changing_total;
    gboolean short_first, duplicate_first, transport_failure, apply_write;
    gboolean saved[3];
    gchar *saved_ids[3], *last_id, *last_method;
    GCancellable *cancel_read, *cancel_write;
} FavouriteFixture;

static int favourite_transport(void *userdata, const char *url, const char *json,
    const char *cookie, unsigned char **out, size_t *length, char *error, size_t error_size)
{
    FavouriteFixture *fixture = userdata;
    const gchar *keys[] = {"SNG_ID", "ALB_ID", "ART_ID"};
    const gchar *methods[][2] = {
        {"favorite_song.remove", "favorite_song.add"},
        {"album.deleteFavorite", "album.addFavorite"},
        {"artist.deleteFavorite", "artist.addFavorite"}
    };
    for (guint kind = 0; kind < G_N_ELEMENTS(methods); ++kind) {
        for (guint add = 0; add < 2; ++add) {
            gchar *match = g_strdup_printf("method=%s&", methods[kind][add]);
            gboolean matches = strstr(url, match) != NULL;
            g_free(match);
            if (!matches) continue;
            ++fixture->writes;
            fixture->last_kind = kind;
            g_assert_nonnull(cookie);
            g_assert_nonnull(strstr(cookie, token));
            cJSON *body = geezer_json_parse(json);
            g_assert_true(cJSON_IsObject(body));
            g_assert_cmpint(cJSON_GetArraySize(body), ==, 1);
            const cJSON *id = cJSON_GetObjectItemCaseSensitive(body, keys[kind]);
            g_assert_true(cJSON_IsString(id));
            g_free(fixture->last_id); fixture->last_id = g_strdup(id->valuestring);
            g_free(fixture->last_method); fixture->last_method = g_strdup(methods[kind][add]);
            if (fixture->apply_write) {
                fixture->saved[kind] = add;
                g_free(fixture->saved_ids[kind]);
                fixture->saved_ids[kind] = g_strdup(id->valuestring);
            }
            cJSON_Delete(body);
            if (fixture->cancel_write) g_cancellable_cancel(fixture->cancel_write);
            if (fixture->transport_failure) {
                g_snprintf(error, error_size, "Synthetic connection failure");
                return -1;
            }
            *out = (unsigned char *)g_strdup(fixture->write_reply ? fixture->write_reply :
                                            "{\"error\":[],\"results\":true}");
            *length = strlen((char *)*out);
            return 0;
        }
    }
    gboolean loved = strstr(url, "method=playlist.getSongs&") != NULL;
    gboolean profile = strstr(url, "method=deezer.pageProfile&") != NULL;
    if (!loved && !profile)
        return fixture_transport(&fixture->common, url, json, cookie, out, length, error, error_size);
    g_assert_nonnull(cookie);
    g_assert_nonnull(strstr(cookie, token));
    cJSON *body = geezer_json_parse(json);
    g_assert_true(cJSON_IsObject(body));
    g_assert_cmpuint(json_number(body, "nb"), ==, 100);
    gsize offset = json_number(body, "start"), limit = json_number(body, "nb");
    guint kind = 0;
    const gchar *tab = NULL;
    if (loved)
        g_assert_cmpstr(cJSON_GetObjectItemCaseSensitive(body, "playlist_id")->valuestring, ==, "55");
    else {
        g_assert_cmpstr(cJSON_GetObjectItemCaseSensitive(body, "user_id")->valuestring, ==, "42");
        tab = cJSON_GetObjectItemCaseSensitive(body, "tab")->valuestring;
        g_assert_true(!strcmp(tab, "albums") || !strcmp(tab, "artists"));
        kind = !strcmp(tab, "albums") ? 1 : 2;
    }
    ++fixture->reads[kind];
    fixture->last_offsets[kind] = offset;
    cJSON *root = cJSON_CreateObject();
    cJSON *parent = root;
    if (profile) {
        cJSON *results = cJSON_AddObjectToObject(root, "results");
        if (fixture->profile_data && fixture->invalid_kind == kind + 1)
            cJSON_AddRawToObject(results, "DATA", fixture->profile_data);
        parent = cJSON_AddObjectToObject(results, "TAB");
    }
    const gchar *paging = !fixture->paging_kind || fixture->paging_kind == kind + 1 ? fixture->paging[offset != 0] : NULL;
    cJSON *section = paging ? geezer_json_parse(paging) : cJSON_CreateObject();
    cJSON_AddItemToObject(parent, profile ? tab : "results", section);
    gsize total = fixture->totals[kind] + !!fixture->saved[kind];
    if (!paging && !fixture->omit_total) {
        cJSON *value = fixture->invalid_total && fixture->invalid_kind == kind + 1 ?
            cJSON_CreateRaw(fixture->invalid_total) : cJSON_CreateNumber(total +
                (fixture->changing_total && offset ? 1 : 0));
        cJSON_AddItemToObject(section, "total", value);
    }
    cJSON *data = cJSON_AddArrayToObject(section, "data");
    gsize first = fixture->repeat_page ? 0 : offset;
    if (fixture->reads[kind] == fixture->return_all_on_read) limit = total;
    if (fixture->short_first && !offset) limit = MIN(limit, 2);
    if (fixture->incomplete_page && offset) limit = 0;
    for (gsize i = first; i < total && i - first < limit; ++i) {
        cJSON *item;
        if (!i && fixture->invalid_entry && fixture->invalid_kind == kind + 1)
            /* Preserve exact numeric spelling; cJSON's printer may round a
             * boundary ID while constructing this intentionally bad reply. */
            item = cJSON_CreateRaw(fixture->invalid_entry);
        else {
            item = cJSON_CreateObject();
            if (i >= fixture->totals[kind])
                cJSON_AddStringToObject(item, keys[kind], fixture->saved_ids[kind]);
            else if (fixture->duplicate_first && kind == 0 && i == 0)
                cJSON_AddStringToObject(item, keys[kind], "0001000");
            else
                cJSON_AddNumberToObject(item, keys[kind], 1000 +
                    (fixture->duplicate_first && kind == 0 && i == 1 ? 0 : i));
        }
        g_assert_nonnull(item);
        cJSON_AddItemToArray(data, item);
    }
    if (fixture->reject_kind == kind + 1 && offset >= fixture->reject_after)
        cJSON_AddStringToObject(cJSON_AddObjectToObject(root, "error"), "rejected", "private-CANARY");
    if (fixture->cancel_read) g_cancellable_cancel(fixture->cancel_read);
    *out = (unsigned char *)geezer_json_print(root);
    *length = strlen((char *)*out);
    cJSON_Delete(root); cJSON_Delete(body);
    return 0;
}

static GeezerService *new_favourite_fixture(FavouriteFixture *fixture, GCancellable *cancel)
{
    GeezerService *service = new_fixture(&fixture->common, cancel);
    geezer_service_test_set_transport(service, favourite_transport, fixture);
    return service;
}

static void clear_favourite_fixture(FavouriteFixture *fixture, GeezerService *service)
{
    geezer_service_free(service);
    for (guint i = 0; i < G_N_ELEMENTS(fixture->saved_ids); ++i) g_free(fixture->saved_ids[i]);
    g_free(fixture->last_id); g_free(fixture->last_method);
}

/* Synthetic values, but the field types and page shape mirror the public
 * player's pageProfile/pagePlaylist data. No fallback transport for mutations. */
#define EDIT_OWNER "\"TYPE\":\"0\",\"PARENT_USER_ID\":\"42\""
#define EDIT_HEADER "{\"PLAYLIST_ID\":\"81\",\"TITLE\":\"Road trip\",\"__TYPE__\":\"playlist\"," EDIT_OWNER "}"
#define EDIT_ID "9007199254740993" /* Keep the selected string out of double arithmetic. */
#define EDIT_ROWS "[{\"SNG_ID\":9},{\"SNG_ID\":\"" EDIT_ID "\"},{\"SNG_ID\":9}]"
#define EDIT_SONGS "{\"total\":3,\"count\":3,\"filtered_count\":0,\"data\":" EDIT_ROWS "}"

typedef struct {
    Fixture common;
    const char *profile, *profile_user, *header, *songs, *ack, *user_data, *expected_pid;
    const char *manage_method, *manage_body;
    guint profiles, headers, adds, removes, manages, readback_limit;
    gint *dispatched;
    gboolean browsing, remove, lose_ack, lose_page;
    GCancellable *cancel_profile, *cancel_header, *cancel_write;
} EditFixture;

static int edit_transport(void *data, const char *url, const char *json, const char *cookie,
                          unsigned char **out, size_t *length, char *error, size_t error_size)
{
    EditFixture *f = data;
    if (f->dispatched)
        g_assert_cmpint(g_atomic_int_get(f->dispatched), ==,
                        strstr(url, "method=playlist.create&") || strstr(url, "method=deezer.pagePlaylist&"));
    g_autofree gchar *page = NULL;
    const char *reply = NULL;
    if (strstr(url, "method=deezer.getUserData&") && f->user_data) {
        ++f->common.authentications;
        reply = f->user_data;
    } else if (strstr(url, "method=deezer.getUserData&") || strstr(url, "method=deezer.ping&") ||
               (f->browsing && strstr(url, "method=playlist.getSongs&")))
        return fixture_transport(&f->common, url, json, cookie, out, length, error, error_size);
    else if (playlist_profile_request(url, json, cookie, f->profile_user ? f->profile_user : "42",
                                      f->browsing ? 10000 : 1000)) {
        ++f->profiles;
        reply = f->profile;
        if (f->cancel_profile) g_cancellable_cancel(f->cancel_profile);

    } else if (strstr(url, "method=deezer.pagePlaylist&")) {
        ++f->headers;
        cJSON *body = geezer_json_parse(json);
        g_assert_cmpstr(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(body, "playlist_id")),
                        ==, f->expected_pid ? f->expected_pid : "81");
        g_assert_true(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(body, "header")));
        g_assert_cmpfloat(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(body, "start")), ==, 0);
        guint limit = f->readback_limit ? f->readback_limit : f->remove ? 1000 : 1;
        g_assert_cmpfloat(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(body, "nb")), ==, limit);
        cJSON_Delete(body);
        if (f->readback_limit) g_assert_cmpuint(f->headers, ==, f->manages);
        if (f->lose_page) {
            g_strlcpy(error, "private-CANARY", error_size);
            return -1;
        }
        reply = page = g_strdup_printf("{\"results\":{\"DATA\":%s,\"SONGS\":%s}}",
            f->header ? f->header : EDIT_HEADER, f->songs ? f->songs : EDIT_SONGS);
        if (f->cancel_header) g_cancellable_cancel(f->cancel_header);
    } else {
        if (f->manage_method) {
            g_autofree char *method = g_strdup_printf("method=%s&", f->manage_method);
            g_assert_nonnull(strstr(url, method));
            g_assert_cmpstr(json, ==, f->manage_body);
            ++f->manages;
        } else {
            gboolean add = strstr(url, "method=playlist.addSongs&") != NULL;
            g_assert_true(add || strstr(url, "method=playlist.deleteSongs&"));
            g_assert_cmpint(add, ==, !f->remove);
            if (add) ++f->adds; else ++f->removes;
            cJSON *body = geezer_json_parse(json);
            cJSON *expected = geezer_json_parse("{\"playlist_id\":\"81\",\"songs\":[[\"" EDIT_ID "\",0]]}");
            if (add) cJSON_AddNumberToObject(expected, "offset", -1);
            g_assert_cmpint(cJSON_GetArraySize(body), ==, add ? 3 : 2);
            g_assert_true(cJSON_Compare(body, expected, 1));
            cJSON_Delete(expected);
            cJSON_Delete(body);
        }
        if (f->cancel_write) g_cancellable_cancel(f->cancel_write);
        if (f->lose_ack) {
            g_strlcpy(error, "response lost", error_size);
            return -1;
        }
        reply = f->ack ? f->ack : "{\"error\":[],\"results\":true}";
    }
    g_assert_nonnull(reply);
    g_assert_nonnull(cookie);
    g_assert_nonnull(strstr(cookie, token));
    *length = strlen(reply);
    *out = (unsigned char *)g_strdup(reply);
    return 0;
}

static GeezerService *edit_service(EditFixture *f, GCancellable *cancel)
{
    GeezerService *service = geezer_service_new(token, NULL, f->profile_user ? f->profile_user : "42", cancel);
    geezer_service_test_set_transport(service, edit_transport, f);
    return service;
}

static void test_playlist_menu(void)
{
    EditFixture f = {.profile = PLAYLIST_PROFILE("{\"total\":13,\"data\":[" EDIT_HEADER ","
        "{\"PLAYLIST_ID\":55,\"TITLE\":\"Loved ID\"," EDIT_OWNER "},"
        "{\"PLAYLIST_ID\":83,\"TITLE\":\"Followed collaborative\",\"TYPE\":0,\"STATUS\":2,\"PARENT_USER_ID\":43,"
        "\"NB_SONG\":12,\"PARENT_USERNAME\":\"Curator\",\"PLAYLIST_PICTURE\":\"abcdef0123456789abcdef0123456789\"},"
        "{\"PLAYLIST_ID\":84,\"TITLE\":\"Loved type\",\"TYPE\":4,\"PARENT_USER_ID\":42},"
        "{\"PLAYLIST_ID\":85,\"TITLE\":\"Chart\",\"TYPE\":\"5\",\"PARENT_USER_ID\":42},"
        "{\"PLAYLIST_ID\":86,\"TITLE\":\"Same name\",\"TYPE\":0,\"PARENT_USERNAME\":\"Fixture Listener\"},"
        "{\"PLAYLIST_ID\":87,\"TITLE\":\"Missing type\",\"PARENT_USER_ID\":42},"
        "{\"PLAYLIST_ID\":88,\"TITLE\":\"Contradiction\"," EDIT_OWNER ",\"creator\":{\"id\":43}},"
        "{\"id\":89,\"TITLE\":\"Fallback ID\"," EDIT_OWNER "},"
        "{\"PLAYLIST_ID\":90,\"title\":\"Fallback title\"," EDIT_OWNER "},"
        "{\"PLAYLIST_ID\":91,\"TITLE\":\"Duplicate owner\"," EDIT_OWNER ",\"PARENT_USER_ID\":42},"
        "{\"PLAYLIST_ID\":92,\"id\":100,\"TITLE\":\"Conflicting ID\"," EDIT_OWNER "},"
        "{\"PLAYLIST_ID\":82,\"TITLE\":\"Literal \\\\u0000\",\"TYPE\":0,\"PARENT_USER_ID\":42}]}")};
    GeezerService *service = edit_service(&f, NULL);
    GeezerListing listing = {0};
    gboolean known = FALSE;
    g_assert_false(geezer_service_playlists_with_membership(service, "43", &listing, &known, NULL));
    g_assert_cmpuint(f.profiles, ==, 0);
    g_assert_true(geezer_service_playlists_with_membership(service, "42", &listing, &known, NULL));
    guint ids[] = {81, 83, 85, 86, 87, 88, 89, 90, 91, 92, 82};
        const GeezerPlaylistGroup groups[] = {
            GEEZER_PLAYLIST_PERSONAL, GEEZER_PLAYLIST_ADDED, GEEZER_PLAYLIST_PERSONAL, GEEZER_PLAYLIST_ALL,
            GEEZER_PLAYLIST_PERSONAL, GEEZER_PLAYLIST_ALL, GEEZER_PLAYLIST_ALL, GEEZER_PLAYLIST_PERSONAL,
            GEEZER_PLAYLIST_ALL, GEEZER_PLAYLIST_ALL, GEEZER_PLAYLIST_PERSONAL
        };
    g_assert_cmpuint(listing.length, ==, G_N_ELEMENTS(ids));
    g_assert_false(listing.has_more);
    g_assert_false(listing.playable);
    for (guint i = 0; i < listing.length; ++i) {
        g_autofree gchar *path = g_strdup_printf("/playlist/%u", ids[i]);
        g_assert_cmpint(listing.entries[i].kind, ==, GEEZER_ENTITY_PLAYLIST);
        g_assert_cmpstr(listing.entries[i].path, ==, path);
        g_assert_cmpstr(listing.entries[i].play_path, ==, path);
        g_assert_cmpint(listing.entries[i].playlist_group, ==, groups[i]);
        g_assert_cmpint(listing.entries[i].playlist_owned, ==, ids[i] == 81 || ids[i] == 82);
        g_assert_false(listing.entries[i].playlist_followable); /* Conflicting identity elsewhere in this snapshot. */
    }
    g_assert_cmpstr(listing.entries[1].title, ==, "Followed collaborative");
    g_assert_cmpstr(listing.entries[1].subtitle, ==, "Curator");
    g_assert_cmpstr(listing.entries[1].detail, ==, "12 tracks");
    g_assert_nonnull(strstr(listing.entries[1].art_uri, "/playlist/abcdef0123456789abcdef0123456789/"));
    g_assert_cmpstr(listing.entries[listing.length - 1].title, ==, "Literal \\u0000");
    geezer_listing_clear(&listing);
    g_assert_cmpuint(f.headers, ==, 0); /* No detail request per picker row. */
    f.header = "{\"PLAYLIST_ID\":81,\"PARENT_USER_ID\":43,\"TYPE\":0}";
    g_assert_false(geezer_service_edit_playlist_track(service, "42", "/playlist/81", "/track/" EDIT_ID, TRUE, NULL, NULL));
    g_assert_cmpuint(f.profiles, ==, 1);
    g_assert_cmpuint(f.headers, ==, 1); /* Rechecked for the explicit edit only. */
    g_assert_cmpuint(f.adds + f.removes, ==, 0);
    geezer_service_free(service);
}

#define MOSAIC_ID "11111111111111111111111111111111-22222222222222222222222222222222-" \
                  "33333333333333333333333333333333-44444444444444444444444444444444"
#define MOSAIC_PLAYLIST "{\"PLAYLIST_ID\":81," EDIT_OWNER ",\"PICTURE_TYPE\":\"cover\",\"PLAYLIST_PICTURE\":\"" MOSAIC_ID "\"}"

static void test_playlist_mosaic(void)
{
    EditFixture f = {.header = MOSAIC_PLAYLIST, .profile = PLAYLIST_PROFILE("{\"total\":3,\"data\":[" MOSAIC_PLAYLIST ","
        "{\"PLAYLIST_ID\":82,\"picture_medium\":\"https://cdn-images.dzcdn.net/images/cover/" MOSAIC_ID "/250.jpg?ignored=1\"},"
        "{\"PLAYLIST_ID\":83,\"PICTURE_TYPE\":\"playlist\",\"PLAYLIST_PICTURE\":\"" MOSAIC_ID "\"}]}")};
    GeezerService *service = edit_service(&f, NULL);
    GeezerListing listing = {0};
    const char *expected = "https://e-cdn-images.dzcdn.net/images/cover/" MOSAIC_ID "/128x128-000000-80-0-0.jpg";
    gboolean known;
    g_assert_true(geezer_service_playlists_with_membership(service, "42", &listing, &known, NULL));
    g_assert_cmpuint(listing.length, ==, 3);
    g_assert_cmpstr(listing.entries[0].art_uri, ==, expected);
    g_assert_cmpstr(listing.entries[1].art_uri, ==, expected);
    g_assert_cmpstr(listing.entries[2].art_uri, ==, "");
    g_assert_cmpuint(f.headers, ==, 0);
    geezer_listing_clear(&listing);

    f.browsing = TRUE;
    g_assert_true(geezer_service_browse(service, "/playlist/81", 0, 1, &listing, NULL));
    g_assert_cmpuint(listing.length, ==, 1);
    g_assert_cmpstr(listing.art_uri, ==, expected);
    gchar id[33];
    g_assert_cmpstr(geezer_service_cover_id(listing.entries[0].art_uri, id), ==, "abcdef0123456789abcdef0123456789");
    g_assert_null(geezer_service_cover_id(listing.art_uri, id));
    g_assert_null(geezer_service_cover_uri(MOSAIC_ID));
    geezer_listing_clear(&listing);

    f.header = EDIT_HEADER; /* No playlist picture: retain the first-track fallback. */
    g_assert_true(geezer_service_browse(service, "/playlist/81", 0, 1, &listing, NULL));
    g_assert_cmpuint(listing.length, ==, 1);
    g_assert_cmpstr(listing.art_uri, ==, listing.entries[0].art_uri);
    geezer_listing_clear(&listing);
    geezer_service_free(service);
}

static void test_playlist_menu_completeness(void)
{
    const char *bad[] = {"{}", "{\"data\":null}", "{\"data\":[],\"total\":2}",
        "{\"data\":[],\"TOTAL\":1}", "{\"data\":[],\"total\":0,\"total\":1}",
        "{\"data\":[],\"total\":0.000000000000000001}", "{\"data\":[],\"count\":1}",
        "{\"data\":[],\"filtered_count\":1}", "{\"data\":[],\"start\":1}",
        "{\"data\":[],\"has_more\":true}", "{\"data\":[],\"next\":\"another page\"}",
        "{\"data\":[" EDIT_HEADER ",{}]}", "{\"data\":[" EDIT_HEADER "," EDIT_HEADER "]}",
        "{\"data\":[" EDIT_HEADER ",{\"PLAYLIST_ID\":\"081\",\"TYPE\":4}]}"};
    EditFixture f = {0};
    g_autoptr(GCancellable) cancel = g_cancellable_new();
    GeezerService *service = edit_service(&f, cancel);
    GeezerListing listing = {0};
    gboolean known = FALSE;
    for (guint i = 0; i < G_N_ELEMENTS(bad); ++i) {
        g_autofree gchar *doc = g_strdup_printf(PLAYLIST_PROFILE("%s"), bad[i]);
        f.profile = doc;
        g_autoptr(GError) error = NULL;
        g_assert_false(geezer_service_playlists_with_membership(service, "42", &listing, &known, &error));
        gint expected = i < 2 ? G_IO_ERROR_FAILED : G_IO_ERROR_NOT_SUPPORTED;
        g_assert_error(error, G_IO_ERROR, expected);
        g_assert_null(listing.entries);
        g_assert_cmpuint(listing.length, ==, 0);
    }
    f.profile = PLAYLIST_PROFILE("{\"total\":0,\"has_more\":false,\"next\":null,\"data\":[]}");
    g_assert_true(geezer_service_playlists_with_membership(service, "42", &listing, &known, NULL));
    g_assert_cmpuint(listing.length, ==, 0);
    geezer_listing_clear(&listing);
    f.profile = PLAYLIST_PROFILE("{\"total\":2,\"data\":[]}");
    f.cancel_profile = cancel;
    g_autoptr(GError) error = NULL;
    g_assert_false(geezer_service_playlists_with_membership(service, "42", &listing, &known, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_assert_null(listing.entries);
    geezer_service_free(service);
}

static void test_playlist_menu_bound(void)
{
    EditFixture f = {0};
    GeezerService *service = edit_service(&f, NULL);
    GeezerListing listing = {0};
    g_autoptr(GString) rows = g_string_new(NULL);
    for (guint i = 0; i < 1000; ++i)
        g_string_append_printf(rows, "%s{\"PLAYLIST_ID\":%u}", i ? "," : "", 2000 + i);
    const char *counts[] = {",\"count\":1000", ",\"total\":\"1000\"", ",\"total\":1000,\"next\":1"};
    gboolean known = FALSE;
    for (guint i = 0; i < G_N_ELEMENTS(counts); ++i) {
        g_autofree gchar *doc = g_strdup_printf(PLAYLIST_PROFILE("{\"data\":[%s]%s}"), rows->str, counts[i]);
        f.profile = doc;
        g_assert_cmpint(geezer_service_playlists_with_membership(service, "42", &listing, &known, NULL), ==, i == 1);
        g_assert_cmpint(known, ==, i == 1);
        g_assert_cmpuint(listing.length, ==, i == 1 ? 1000 : 0);
        geezer_listing_clear(&listing);
    }
    g_autofree gchar *oversized = g_strdup_printf(PLAYLIST_PROFILE("{\"total\":1001,\"data\":[%s," EDIT_HEADER "]}"), rows->str);
    f.profile = oversized;
    g_assert_false(geezer_service_playlists_with_membership(service, "42", &listing, &known, NULL));
    g_assert_null(listing.entries);
    f.header = "{\"PLAYLIST_ID\":81,\"TYPE\":0,\"PARENT_USER_ID\":43}";
    g_assert_false(geezer_service_manage_playlist(service, "42", "/playlist/81", GEEZER_PLAYLIST_UNFOLLOW, NULL));
    /* Ordinary browse is not limited to the edit-menu snapshot size. */
    f.browsing = TRUE;
    g_assert_true(geezer_service_browse(service, "/playlists", 1000, 10, &listing, NULL));
    g_assert_cmpuint(listing.length, ==, 1);
    g_assert_cmpstr(listing.entries[0].path, ==, "/playlist/81");
    g_assert_false(listing.entries[0].playlist_owned);
    g_assert_false(listing.has_more);
    geezer_listing_clear(&listing);
    f.profile = PLAYLIST_PROFILE("{\"start\":10,\"data\":[" EDIT_HEADER "]}");
    g_assert_false(geezer_service_browse(service, "/playlists", 0, 10000, &listing, NULL));
    g_assert_null(listing.entries);
    geezer_service_free(service);
}

static void test_playlist_browse_bad_tail(void)
{
    EditFixture f = {0};
    GeezerService *service = edit_service(&f, NULL);
    GeezerListing listing = {0};
    g_autoptr(GString) rows = g_string_new(NULL);
    for (guint i = 0; i < 50; ++i)
        g_string_append_printf(rows, "{\"PLAYLIST_ID\":%u},", 2000 + i);
    g_autofree gchar *doc = g_strdup_printf(PLAYLIST_PROFILE("{\"total\":52,\"data\":[%s{}," EDIT_HEADER "]}"), rows->str);
    f.profile = doc;
    gboolean known = TRUE;
    g_assert_false(geezer_service_playlists_with_membership(service, "42", &listing, &known, NULL));
    g_assert_false(known);
    g_assert_null(listing.entries);
    f.browsing = TRUE;
    g_assert_true(geezer_service_browse(service, "/playlists", 0, 10000, &listing, NULL));
    g_assert_cmpuint(listing.length, ==, 50);
    g_assert_cmpuint(listing.buffered, ==, 50);
    g_assert_cmpstr(listing.entries[49].path, ==, "/playlist/2049");
    g_assert_true(listing.saved_partial);
    g_assert_nonnull(listing.notice);
    g_assert_false(listing.has_more || listing.entries[0].playlist_owned || listing.entries[0].playlist_followable);
    geezer_listing_clear(&listing);
    f.profile = PLAYLIST_PROFILE("{\"total\":2,\"data\":[{}," EDIT_HEADER "]}");
    g_assert_false(geezer_service_browse(service, "/playlists", 0, 10000, &listing, NULL));
    g_assert_null(listing.entries);
    geezer_service_free(service);
}

static void test_playlist_ownership(void)
{
    const struct { const char *members; gboolean own, foreign; } cases[] = {
        {EDIT_OWNER, TRUE, FALSE}, {"\"TYPE\":0.0,\"PARENT_USER_ID\":42.00,\"gain\":0.125", TRUE, FALSE},
                {"\"TYPE\":0,\"PARENT_USER_ID\":43", FALSE, TRUE},
        {"\"TYPE\":0,\"CREATOR_NAME\":\"Fixture Listener\"", FALSE, FALSE},
        {"\"TYPE\":0,\"creator\":{\"id\":42}", FALSE, FALSE},
        {"\"TYPE\":0,\"PARENT_USER_ID\":42,\"PARENT_USER_ID\":43", FALSE, FALSE},
        {EDIT_OWNER ",\"PARENT_PLAYLIST_ID\":82", FALSE, FALSE},
                {EDIT_OWNER ",\"id\":82", FALSE, FALSE}, {EDIT_OWNER ",\"USER_ID\":null", FALSE, FALSE},
        {EDIT_OWNER ",\"__TYPE__\":\"album\"", FALSE, FALSE},
        {"\"TYPE\":0,\"PARENT_USER_ID\":42.5", FALSE, FALSE},
        {"\"TYPE\":0,\"PARENT_USER_ID\":42.00000000000000001", FALSE, FALSE},
        {"\"TYPE\":0,\"PARENT_USER_ID\":042", FALSE, FALSE},
        {"\"TYPE\":1e-999,\"PARENT_USER_ID\":42", FALSE, FALSE},
        {"\"TYPE\":0,\"PARENT_USER_ID\":\"42\\u00xz\"", FALSE, FALSE},
        {"\"TYPE\":0,\"PARENT_USER_ID\":9007199254740993", FALSE, FALSE},
        {"\"TYPE\":0,\"PARENT_USER_ID\":\"42\\u0000x\"", FALSE, FALSE},
        {"\"TYPE\":false,\"PARENT_USER_ID\":42", FALSE, FALSE},
        {"\"TYPE\":4,\"PARENT_USER_ID\":42", FALSE, FALSE},
        {"\"TYPE\":5,\"PARENT_USER_ID\":42", FALSE, FALSE},
        {"\"TYPE\":\"5\",\"PARENT_USER_ID\":43", FALSE, TRUE},
        {"\"TYPE\":999,\"PARENT_USER_ID\":42", FALSE, FALSE}, {"\"PARENT_USER_ID\":42", FALSE, FALSE}
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        g_autofree gchar *header = g_strdup_printf("{\"PLAYLIST_ID\":81,\"TITLE\":\"Fixture\",%s}", cases[i].members);
        EditFixture f = {.header = header, .browsing = TRUE};
        GeezerService *service = edit_service(&f, NULL);
        GeezerListing listing = {0};
        g_assert_true(geezer_service_browse(service, "/playlist/81", 0, 1, &listing, NULL));
        g_assert_cmpint(listing.playlist_owned, ==, cases[i].own);
        g_assert_cmpint(listing.playlist_foreign, ==, cases[i].foreign);
        geezer_listing_clear(&listing);
        f.browsing = FALSE;
        for (int remove = 0; remove <= 1; ++remove) {
            f.remove = remove;
            g_assert_cmpint(geezer_service_edit_playlist_track(service, "42", "/playlist/81", "/track/" EDIT_ID,
                !remove, NULL, NULL), ==, cases[i].own);
        }
        g_assert_cmpuint(f.adds, ==, cases[i].own);
        g_assert_cmpuint(f.removes, ==, cases[i].own);
        geezer_service_free(service);
    }
}

static void test_playlist_complete_song(void)
{
    const char *bad[] = {"null", "{}", "{\"data\":" EDIT_ROWS "}",
        "{\"total\":4,\"data\":" EDIT_ROWS "}", "{\"total\":3,\"filtered_count\":1,\"data\":" EDIT_ROWS "}",
        "{\"total\":3,\"count\":2,\"data\":" EDIT_ROWS "}", "{\"total\":3,\"start\":1,\"data\":" EDIT_ROWS "}",
        "{\"total\":3,\"has_more\":true,\"data\":" EDIT_ROWS "}", "{\"total\":3,\"next\":4,\"data\":" EDIT_ROWS "}",
        "{\"total\":1,\"data\":[{\"SNG_ID\":9}]}",
        "{\"total\":2,\"data\":[{\"SNG_ID\":\"" EDIT_ID "\"},{\"SNG_ID\":\"" EDIT_ID "\"}]}",
        "{\"total\":2,\"data\":[{\"SNG_ID\":\"" EDIT_ID "\"},{}]}",
        "{\"total\":1,\"data\":[{\"SNG_ID\":\"" EDIT_ID "\",\"__TYPE__\":\"episode\"}]}",
        "{\"total\":1,\"data\":[{\"SNG_ID\":\"" EDIT_ID "\",\"id\":7}]}"};
    EditFixture f = {.remove = TRUE};
    GeezerService *service = edit_service(&f, NULL);
    for (guint i = 0; i < G_N_ELEMENTS(bad); ++i) {
        f.songs = bad[i];
        g_assert_false(geezer_service_edit_playlist_track(service, "42", "/playlist/81", "/track/" EDIT_ID, FALSE, NULL, NULL));
    }
    g_autoptr(GString) many = g_string_new("{\"total\":1001,\"data\":[{\"SNG_ID\":\"" EDIT_ID "\"}");
    for (guint i = 0; i < 1000; ++i) g_string_append(many, ",{\"SNG_ID\":9}");
    f.songs = g_string_append(many, "]}")->str;
    g_assert_false(geezer_service_edit_playlist_track(service, "42", "/playlist/81", "/track/" EDIT_ID, FALSE, NULL, NULL));
    f.header = "{\"PLAYLIST_ID\":81," EDIT_OWNER ",\"nb_tracks\":3}";
    f.songs = "{\"data\":" EDIT_ROWS "}";
    g_assert_false(geezer_service_edit_playlist_track(service, "42", "/playlist/81", "/track/" EDIT_ID, FALSE, NULL, NULL));
    g_assert_cmpuint(f.adds + f.removes, ==, 0);
    geezer_service_free(service);
}

static void test_playlist_header_counts(void)
{
    const struct { const char *counts; gboolean safe; } cases[] = {
        {"\"NB_SONGS\":4", FALSE}, {"\"NB_TRAK\":2", FALSE}, {"\"nb_tracks\":\"4\"", FALSE},
        {"\"NB_SONG\":4", FALSE}, {"\"NB_SONG\":3,\"NB_SONGS\":4", FALSE},
        {"\"NB_TRAK\":null,\"nb_tracks\":3", FALSE}, {"\"NB_SONGS\":\"unknown\"", FALSE},
        {"\"nb_tracks\":3,\"nb_tracks\":3", FALSE}, {"\"NB_TRAK\":3.00000000000000001", FALSE},
        {"\"NB_SONGS\":\"3\"", TRUE}, {"\"NB_SONG\":3,\"NB_SONGS\":\"3\",\"NB_TRAK\":3.0,\"nb_tracks\":3", TRUE}
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        g_test_message("Header counts: %s", cases[i].counts);
        g_autofree gchar *header = g_strdup_printf("{\"PLAYLIST_ID\":81," EDIT_OWNER ",%s}", cases[i].counts);
        EditFixture f = {.remove = TRUE, .header = header};
        GeezerService *service = edit_service(&f, NULL);
        gboolean removed = geezer_service_edit_playlist_track(service, "42", "/playlist/81", "/track/" EDIT_ID, FALSE, NULL, NULL);
        g_assert_cmpuint(f.removes, ==, cases[i].safe);
        g_assert_cmpint(removed, ==, cases[i].safe);
        geezer_service_free(service);
    }
}

static void test_playlist_account_and_paths(void)
{
    EditFixture f = {0};
    GeezerService *service = edit_service(&f, NULL);
    const char *paths[][2] = {{"/loved", "/track/9"}, {"/playlist/081", "/track/9"},
        {"/playlist/81", "/album/9"}, {"/playlist/81", "/track/9,10"}, {"/playlist/81", "/track/0"}};
    for (guint i = 0; i < G_N_ELEMENTS(paths); ++i)
        g_assert_false(geezer_service_edit_playlist_track(service, "42", paths[i][0], paths[i][1], TRUE, NULL, NULL));
    g_assert_cmpuint(f.common.calls, ==, 0);
    g_assert_false(geezer_service_edit_playlist_track(service, "43", "/playlist/81", "/track/" EDIT_ID, TRUE, NULL, NULL));
    g_assert_cmpuint(f.headers, ==, 0);
    f.expected_pid = "55";
    f.header = "{\"PLAYLIST_ID\":55," EDIT_OWNER "}";
    g_assert_false(geezer_service_edit_playlist_track(service, "42", "/playlist/55", "/track/" EDIT_ID, TRUE, NULL, NULL));
    f.expected_pid = NULL;
    g_assert_false(geezer_service_edit_playlist_track(service, "42", "/playlist/81", "/track/" EDIT_ID, TRUE, NULL, NULL));
    geezer_service_free(service);
    f.header = NULL;
    const char *users[] = {"\"USER_ID\":43,\"LOVEDTRACKS_ID\":55", "\"USER_ID\":42,\"LOVEDTRACKS_ID\":81",
        "\"USER_ID\":42", "\"USER_ID\":42,\"LOVEDTRACKS_ID\":55.2", "\"USER_ID\":42,\"USER_ID\":43,\"LOVEDTRACKS_ID\":55",
                "\"USER_ID\":42,\"id\":43,\"LOVEDTRACKS_ID\":55"};
    for (guint i = 0; i < G_N_ELEMENTS(users); ++i) {
        g_autofree gchar *reply = g_strdup_printf("{\"results\":{\"checkForm\":\"ok\",\"USER\":{%s}}}", users[i]);
        guint headers = f.headers;
        f.user_data = NULL;
        service = edit_service(&f, NULL);
        g_assert_true(geezer_service_authenticate(service, NULL, NULL));
        f.user_data = reply;
        g_assert_false(geezer_service_edit_playlist_track(service, geezer_service_account_id(service),
            "/playlist/81", "/track/" EDIT_ID, TRUE, NULL, NULL));
        geezer_service_free(service);
        GeezerService *fresh = edit_service(&f, NULL);
        g_assert_false(geezer_service_edit_playlist_track(fresh, "42", "/playlist/81", "/track/" EDIT_ID, TRUE, NULL, NULL));
        geezer_service_free(fresh);
        g_assert_cmpuint(f.headers, ==, headers);
    }
    /* An unusual account envelope is not edit evidence, but must not change
     * the existing authentication policy for ordinary browsing and playback. */
    f.user_data = "{\"error\":false,\"results\":{\"checkForm\":\"ok\",\"USER\":{\"USER_ID\":42,\"LOVEDTRACKS_ID\":55}}}";
    service = edit_service(&f, NULL);
    g_assert_true(geezer_service_authenticate(service, NULL, NULL));
    g_assert_false(geezer_service_edit_playlist_track(service, "42", "/playlist/81", "/track/" EDIT_ID, TRUE, NULL, NULL));
    g_assert_cmpuint(f.adds + f.removes, ==, 0);
    geezer_service_free(service);

    /* Without a verified Loved ID ordinary browse remains available, but the
     * account-bound menu must not hand a seemingly owned row to the picker. */
    f.user_data = "{\"results\":{\"checkForm\":\"ok\",\"USER\":{\"USER_ID\":42,\"LOVEDTRACKS_ID\":9007199254740993}}}";
    f.profile = PLAYLIST_PROFILE("{\"data\":[{\"PLAYLIST_ID\":\"9007199254740992\",\"TYPE\":0}]}");
    service = edit_service(&f, NULL);
    GeezerListing listing = {0};
    g_autoptr(GError) error = NULL;
    gboolean known = FALSE;
    g_assert_false(geezer_service_playlists_with_membership(service, "43", &listing, &known, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_clear_error(&error);
    g_assert_false(geezer_service_playlists_with_membership(service, "42", &listing, &known, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
    g_assert_cmpuint(f.profiles, ==, 0);
    f.browsing = TRUE;
    g_assert_true(geezer_service_browse(service, "/playlists", 0, 1, &listing, NULL));
    g_assert_cmpuint(listing.length, ==, 1);
    g_assert_false(listing.entries[0].playlist_owned);
    geezer_listing_clear(&listing);
    geezer_service_free(service);
}

static void test_playlist_write_ack(void)
{
    const char *ack[] = {"{\"error\":[],\"results\":true}", "{\"results\":true,\"error\":{}}", "{\"results\":true}",
        "{}", "{\"results\":null}", "{\"results\":false}", "{\"results\":1}", "{\"results\":\"true\"}",
        "{\"results\":{}}", "{\"results\":true,\"results\":false}", "{\"results\":true,\"error\":[\"private-CANARY\"]}",
        "{\"results\":true,\"error\":[],\"error\":[1]}", "{\"results\":true,\"error\":\"\"}",
        "{\"results\\u0000x\":true}", "not JSON", NULL};
    for (int remove = 0; remove <= 1; ++remove) {
        EditFixture f = {.remove = remove};
        GeezerService *service = edit_service(&f, NULL);
        for (guint i = 0; i < G_N_ELEMENTS(ack); ++i) {
            f.ack = ack[i]; f.lose_ack = !ack[i];
            g_autoptr(GError) error = NULL;
            g_assert_cmpint(geezer_service_edit_playlist_track(service, "42", "/playlist/81", "/track/" EDIT_ID,
                !remove, NULL, &error), ==, i < 3);
            if (i < 3) g_assert_no_error(error);
            else {
                g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
                g_assert_null(strstr(error->message, "private-CANARY"));
            }
            g_assert_cmpuint(f.common.authentications, ==, i + 1);
            g_assert_cmpuint(f.headers, ==, i + 1);
            g_assert_cmpuint(f.adds + f.removes, ==, i + 1);
            g_assert_cmpuint(f.profiles, ==, 0);
        }
        geezer_service_free(service);
    }
}

static void test_playlist_cancellation(void)
{
    for (guint after_write = 0; after_write < 2; ++after_write) {
        g_autoptr(GCancellable) cancel = g_cancellable_new();
        EditFixture f = {.cancel_header = after_write ? NULL : cancel, .cancel_write = after_write ? cancel : NULL};
        GeezerService *service = edit_service(&f, cancel);
        g_autoptr(GError) error = NULL;
        gint dispatched = FALSE;
        g_assert_false(geezer_service_edit_playlist_track(service, "42", "/playlist/81", "/track/" EDIT_ID,
                                                         TRUE, &dispatched, &error));
        g_assert_cmpint(g_atomic_int_get(&dispatched), ==, after_write);
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
        g_assert_cmpuint(f.adds, ==, after_write);
        g_assert_false(geezer_service_rebind(service, token, NULL, "42", NULL));
        geezer_service_free(service);
    }
}

#define FOREIGN_HEADER "{\"PLAYLIST_ID\":81,\"PARENT_PLAYLIST_ID\":\"81\",\"TYPE\":0,\"PARENT_USER_ID\":43}"
#define CHART_HEADER "{\"PLAYLIST_ID\":81,\"PARENT_USER_ID\":43,\"TYPE\":\"5\"}"
#define EMPTY_PROFILE PLAYLIST_PROFILE("{\"data\":[],\"total\":0}")
#define MEMBER_SECTION "{\"data\":[" FOREIGN_HEADER "],\"total\":1}"
#define MEMBER_PROFILE PLAYLIST_PROFILE(MEMBER_SECTION)

static void test_playlist_profile_source(void)
{
    EditFixture f = {
        .user_data = "{\"results\":{\"checkForm\":\"ok\",\"USER\":{\"USER_ID\":73,\"LOVEDTRACKS_ID\":55}}}",
        .profile_user = "73", .header = FOREIGN_HEADER, .browsing = TRUE,
        .profile = "{\"results\":{\"DATA\":{\"USER_ID\":\"73\"}," PLAYLIST_TAB(MEMBER_SECTION) "}}",

        .manage_method = "playlist.deleteFavorite", .manage_body = "{\"playlist_id\":81}"
    };
    GeezerService *s = edit_service(&f, NULL);
    GeezerListing listing = {0};
    gboolean known = FALSE;
    g_assert_true(geezer_service_browse(s, "/playlists", 0, 10, &listing, NULL));
    g_assert_cmpuint(f.profiles, ==, 1);
    g_assert_cmpuint(listing.length, ==, 1);
    g_assert_cmpint(listing.entries[0].playlist_group, ==, GEEZER_PLAYLIST_ADDED);
    g_assert_false(listing.entries[0].playlist_owned);
    g_assert_false(listing.entries[0].playlist_followable);
    g_assert_cmpstr(listing.entries[0].path, ==, "/playlist/81");
    geezer_listing_clear(&listing);

    f.browsing = FALSE;
    g_assert_true(geezer_service_playlists_with_membership(s, "73", &listing, &known, NULL));
    g_assert_cmpuint(f.profiles, ==, 2);
    g_assert_true(known);
    g_assert_cmpuint(listing.length, ==, 1);
    g_assert_cmpstr(listing.entries[0].path, ==, "/playlist/81");
    g_assert_false(listing.entries[0].playlist_owned);
    g_assert_true(listing.entries[0].playlist_followable);
    geezer_listing_clear(&listing);

    g_assert_false(geezer_service_manage_playlist(s, "73", "/playlist/81", GEEZER_PLAYLIST_FOLLOW, NULL));
    g_assert_cmpuint(f.profiles, ==, 3);
    g_assert_cmpuint(f.manages, ==, 0);
    g_assert_true(geezer_service_manage_playlist(s, "73", "/playlist/81", GEEZER_PLAYLIST_UNFOLLOW, NULL));
    g_assert_cmpuint(f.profiles, ==, 4);
    g_assert_cmpuint(f.manages, ==, 1);

    geezer_service_free(s);
}

static void test_playlist_sort_keys(void)
{
    EditFixture f = {.profile = PLAYLIST_PROFILE("{\"data\":["
        "{\"PLAYLIST_ID\":81," EDIT_OWNER ",\"DATE_CREATE\":\"2024-02-29 23:59:58\","
        "\"DATE_FAVORITE\":\"2024-03-01 00:00:01\",\"DATE_MOD\":\"2024-03-02 00:00:00\"},"
        "{\"PLAYLIST_ID\":82,\"PARENT_USER_ID\":43,\"DATE_CREATE\":\"2010-01-01 00:00:00\","
        "\"DATE_FAVORITE\":\"2024-02-29 23:59:59\",\"DATE_MOD\":\"2024-03-02 00:00:00\"},"
        "{\"PLAYLIST_ID\":83," EDIT_OWNER ",\"DATE_FAVORITE\":\"2024-03-01 00:00:01\",\"DATE_MOD\":\"2024-02-29 01:02:03\"},"
        "{\"PLAYLIST_ID\":84,\"PARENT_USER_ID\":43,\"DATE_ADD\":\"2025-04-01 00:00:00\",\"DATE_CREATE\":\"2024-03-01 00:00:01\"},"
        "{\"PLAYLIST_ID\":85," EDIT_OWNER ",\"OWNER_ID\":43,\"DATE_CREATE\":\"2024-03-01 00:00:01\","
        "\"DATE_FAVORITE\":\"2024-03-01 00:00:02\",\"DATE_MOD\":\"2024-03-01 00:00:03\"},"
        "{\"PLAYLIST_ID\":86," EDIT_OWNER ",\"DATE_CREATE\":\"2023-02-29 12:34:56\",\"DATE_MOD\":\"2024-03-01 24:00:00\"},"
        "{\"PLAYLIST_ID\":87,\"PARENT_USER_ID\":43,\"DATE_FAVORITE\":20240301},"
        "{\"PLAYLIST_ID\":88," EDIT_OWNER ",\"DATE_MOD\":\"2024-03-01 00:00:00\",\"DATE_MOD\":\"2024-03-02 00:00:00\"}]}")};
    GeezerService *service = edit_service(&f, NULL);
    const struct { guint64 added, updated; } expected[] = {
        {20240229235958, 20240302000000}, {20240229235959, 0}, {0, 20240229010203},
        {0, 0}, {0, 0}, {0, 0}, {0, 0}, {0, 0}
    };
    for (guint pass = 0; pass < 2; ++pass) {
        GeezerListing listing = {0};
        gboolean known = FALSE;
        f.browsing = pass != 0;
        g_assert_true(f.browsing ? geezer_service_browse(service, "/playlists", 0, 50, &listing, NULL) :
                                   geezer_service_playlists_with_membership(service, "42", &listing, &known, NULL));
        g_assert_cmpuint(listing.length, ==, G_N_ELEMENTS(expected));
        for (guint i = 0; i < listing.length; ++i) {
            g_assert_cmpuint(listing.entries[i].added_key, ==, expected[i].added);
            g_assert_cmpuint(listing.entries[i].playlist_updated_key, ==, expected[i].updated);
        }
        geezer_listing_clear(&listing);
    }
    g_assert_cmpuint(f.profiles, ==, 2);
    g_assert_cmpuint(f.headers + f.adds + f.removes + f.manages, ==, 0);
    geezer_service_free(service);
}

static void test_playlist_profile_identity(void)
{
    const char *wrong_ids[] = {"43", "\"43\"", "null", "42,\"id\":43", "42,\"USER_ID\":42"};
    for (guint i = 0; i < G_N_ELEMENTS(wrong_ids); ++i) {
        g_autofree char *profile = g_strdup_printf("{\"results\":{\"DATA\":{\"USER_ID\":%s},"
                                                   PLAYLIST_TAB(MEMBER_SECTION) "}}", wrong_ids[i]);
        EditFixture f = {.profile = profile, .header = FOREIGN_HEADER, .browsing = TRUE};
        GeezerService *s = edit_service(&f, NULL);
        GeezerListing listing = {0};
        gboolean known = TRUE;
        g_assert_false(geezer_service_browse(s, "/playlists", 0, 10, &listing, NULL));
        g_assert_null(listing.entries);
        f.browsing = FALSE;
        g_assert_false(geezer_service_playlists_with_membership(s, "42", &listing, &known, NULL));
        g_assert_false(known);
        g_assert_null(listing.entries);
        g_assert_false(geezer_service_manage_playlist(s, "42", "/playlist/81", GEEZER_PLAYLIST_FOLLOW, NULL));
        g_assert_false(geezer_service_manage_playlist(s, "42", "/playlist/81", GEEZER_PLAYLIST_UNFOLLOW, NULL));
        g_assert_cmpuint(f.manages, ==, 0);
        geezer_service_free(s);
    }
}

static void test_playlist_membership_evidence(void)
{
    const struct { const char *profile; gboolean picker, known; } cases[] = {
        {EMPTY_PROFILE, TRUE, TRUE}, {MEMBER_PROFILE, TRUE, TRUE},
        {PLAYLIST_PROFILE("{\"data\":[{\"PLAYLIST_ID\":55,\"TYPE\":4}],\"has_more\":false}"), TRUE, TRUE},
        {PLAYLIST_PROFILE("{\"data\":[{\"PLAYLIST_ID\":81}],\"next\":null}"), TRUE, TRUE},
        {PLAYLIST_PROFILE("{\"data\":[],\"count\":0}"), TRUE, FALSE},
        {PLAYLIST_PROFILE("{\"data\":[{\"PLAYLIST_ID\":99,\"id\":81}],\"total\":1}"), TRUE, FALSE},
        {PLAYLIST_PROFILE("{\"data\":[{\"PLAYLIST_ID\":99,\"PARENT_PLAYLIST_ID\":81}],\"total\":1}"), TRUE, FALSE},
        {PLAYLIST_PROFILE("{\"data\":[{\"PLAYLIST_ID\":81,\"TYPE\":4}],\"total\":1}"), TRUE, FALSE},
        {PLAYLIST_PROFILE("{\"data\":[{\"PLAYLIST_ID\":\"081\"}],\"total\":1}"), TRUE, FALSE},
        {PLAYLIST_PROFILE("{\"data\":[],\"total\":1}"), FALSE, FALSE},
        {PLAYLIST_PROFILE("{\"data\":[" FOREIGN_HEADER "],\"total\":2}"), FALSE, FALSE},
        {PLAYLIST_PROFILE("{\"data\":[" FOREIGN_HEADER ",{}],\"total\":2}"), FALSE, FALSE},
        {PLAYLIST_PROFILE("{\"data\":[" FOREIGN_HEADER "," FOREIGN_HEADER "],\"total\":2}"), FALSE, FALSE},
        {"{\"results\":{\"PLAYLISTS\":" MEMBER_SECTION "}}", FALSE, FALSE}
    };
    EditFixture f = {.header = FOREIGN_HEADER};
    GeezerService *s = edit_service(&f, NULL);
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        f.profile = cases[i].profile;
        GeezerListing listing = {0};
        gboolean known = TRUE;
        g_assert_cmpint(geezer_service_playlists_with_membership(s, "42", &listing, &known, NULL), ==, cases[i].picker);
        g_assert_cmpint(known, ==, cases[i].known);
        geezer_listing_clear(&listing);
        if (!known) {
            g_assert_false(geezer_service_manage_playlist(s, "42", "/playlist/81", GEEZER_PLAYLIST_FOLLOW, NULL));
            g_assert_false(geezer_service_manage_playlist(s, "42", "/playlist/81", GEEZER_PLAYLIST_UNFOLLOW, NULL));
        }
    }
    geezer_service_free(s);
}

static void test_playlist_positive_membership(void)
{
    const struct { const char *rows; gboolean candidate, unfollow; } cases[] = {
        {CHART_HEADER, TRUE, TRUE},
        {CHART_HEADER ",{\"PLAYLIST_ID\":99,\"TYPE\":4}", TRUE, TRUE}, /* A distinct, hidden Loved list. */
        {"{\"PLAYLIST_ID\":81,\"TYPE\":5}", FALSE, FALSE},
        {"{\"PLAYLIST_ID\":81,\"PARENT_USER_ID\":43}", TRUE, TRUE},
        {FOREIGN_HEADER, TRUE, FALSE}, /* Individually eligible; type disagrees with fresh chart header. */
        {"{\"PLAYLIST_ID\":81,\"PARENT_USER_ID\":44}", TRUE, FALSE},
        {"{\"PLAYLIST_ID\":81,\"PARENT_USER_ID\":43,\"TYPE\":9}", FALSE, FALSE},
        {"{\"PLAYLIST_ID\":81,\"PARENT_USER_ID\":43,\"TYPE\":null}", FALSE, FALSE},
        {"{\"PLAYLIST_ID\":81,\"PARENT_USER_ID\":43,\"TYPE\":5,\"TYPE\":5}", FALSE, FALSE},
        {"{\"PLAYLIST_ID\":81,\"PARENT_USER_ID\":43,\"owner\":{\"id\":44}}", FALSE, FALSE},
        {"{\"PLAYLIST_ID\":81,\"PARENT_USER_ID\":43,\"IS_FAVORITE\":false}", FALSE, FALSE},
        {CHART_HEADER ",{\"PLAYLIST_ID\":99,\"id\":81}", FALSE, FALSE},
        {"{\"PLAYLIST_ID\":99,\"PARENT_PLAYLIST_ID\":81}," CHART_HEADER, FALSE, FALSE},
    };
    EditFixture f = {.header = CHART_HEADER, .manage_method = "playlist.deleteFavorite", .manage_body = "{\"playlist_id\":81}"};
    GeezerService *s = edit_service(&f, NULL);
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        g_autofree char *profile = g_strdup_printf(PLAYLIST_PROFILE("{\"data\":[%s]}"), cases[i].rows);
        f.profile = profile;
        GeezerListing listing = {0};
        gboolean complete = TRUE;
        g_assert_true(geezer_service_playlists_with_membership(s, "42", &listing, &complete, NULL));
        g_assert_false(complete);
        for (gsize j = 0; j < listing.length; ++j)
            g_assert_cmpint(listing.entries[j].playlist_followable, ==, cases[i].candidate);
        geezer_listing_clear(&listing);
        g_assert_false(geezer_service_manage_playlist(s, "42", "/playlist/81", GEEZER_PLAYLIST_FOLLOW, NULL));
        guint before = f.manages;
        g_assert_cmpint(geezer_service_manage_playlist(s, "42", "/playlist/81", GEEZER_PLAYLIST_UNFOLLOW, NULL), ==, cases[i].unfollow);
        g_assert_cmpuint(f.manages - before, ==, cases[i].unfollow);
    }
    f.profile = PLAYLIST_PROFILE("{\"data\":[" CHART_HEADER "],\"has_more\":true}");
    g_assert_false(geezer_service_manage_playlist(s, "42", "/playlist/81", GEEZER_PLAYLIST_UNFOLLOW, NULL));
    f.header = "{\"PLAYLIST_ID\":81,\"PARENT_USER_ID\":43,\"TYPE\":5,\"IS_FAVORITE\":false}";
    f.profile = PLAYLIST_PROFILE("{\"data\":[" CHART_HEADER "]}");
    g_assert_false(geezer_service_manage_playlist(s, "42", "/playlist/81", GEEZER_PLAYLIST_UNFOLLOW, NULL));
    f.manage_method = "playlist.addFavorite";
    f.manage_body = "{\"parent_playlist_id\":81}";
    f.profile = PLAYLIST_PROFILE("{\"data\":[]}");
    g_assert_false(geezer_service_manage_playlist(s, "42", "/playlist/81", GEEZER_PLAYLIST_FOLLOW, NULL));
    f.profile = EMPTY_PROFILE;
    g_assert_true(geezer_service_manage_playlist(s, "42", "/playlist/81", GEEZER_PLAYLIST_FOLLOW, NULL));
    geezer_service_free(s);
}

static void test_manage_playlist_actions(void)
{
    EditFixture f = {.profile = EMPTY_PROFILE, .manage_method = "playlist.delete", .manage_body = "{\"playlist_id\":\"81\"}"};
    GeezerService *s = edit_service(&f, NULL);
    g_autoptr(GError) error = NULL;
    g_assert_true(geezer_service_manage_playlist(s, "42", "/playlist/81", GEEZER_PLAYLIST_DELETE, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(f.profiles, ==, 0);
    f.header = FOREIGN_HEADER;
    f.manage_method = "playlist.addFavorite";
    f.manage_body = "{\"parent_playlist_id\":81}";
    g_assert_true(geezer_service_manage_playlist(s, "42", "/playlist/81", GEEZER_PLAYLIST_FOLLOW, &error));
    g_assert_no_error(error);
    /* Do not infer success from the previous ACK or silently invert the next action. */
    g_assert_false(geezer_service_manage_playlist(s, "42", "/playlist/81", GEEZER_PLAYLIST_UNFOLLOW, NULL));
    f.profile = MEMBER_PROFILE;
    g_assert_false(geezer_service_manage_playlist(s, "42", "/playlist/81", GEEZER_PLAYLIST_FOLLOW, NULL));
    f.manage_method = "playlist.deleteFavorite";
    f.manage_body = "{\"playlist_id\":81}";
    g_assert_true(geezer_service_manage_playlist(s, "42", "/playlist/81", GEEZER_PLAYLIST_UNFOLLOW, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(f.common.authentications, ==, 5);
    g_assert_cmpuint(f.headers, ==, 5);
    g_assert_cmpuint(f.profiles, ==, 4);
    g_assert_cmpuint(f.manages, ==, 3);
    /* cJSON number printing must not round even the largest accepted wire ID. */
    f.expected_pid = "9007199254740991";
    f.header = "{\"PLAYLIST_ID\":\"9007199254740991\",\"TYPE\":0,\"PARENT_USER_ID\":43}";
    f.profile = EMPTY_PROFILE;
    f.manage_method = "playlist.addFavorite";
    f.manage_body = "{\"parent_playlist_id\":9007199254740991}";
    g_assert_true(geezer_service_manage_playlist(s, "42", "/playlist/9007199254740991", GEEZER_PLAYLIST_FOLLOW, &error));
    g_assert_no_error(error);
    geezer_service_free(s);
}

static void test_manage_playlist_preflight(void)
{
    EditFixture f = {.profile = EMPTY_PROFILE};
    GeezerService *s = edit_service(&f, NULL);
    g_assert_false(geezer_service_manage_playlist(s, "42", "/playlist/081", GEEZER_PLAYLIST_DELETE, NULL));
    g_assert_false(geezer_service_manage_playlist(s, "42", "/playlist/81", (GeezerPlaylistAction)-1, NULL));
    g_assert_false(geezer_service_manage_playlist(s, "42", "/playlist/" EDIT_ID, GEEZER_PLAYLIST_FOLLOW, NULL));
    g_assert_cmpuint(f.common.calls, ==, 0);
    g_assert_false(geezer_service_manage_playlist(s, "42", "/playlist/55", GEEZER_PLAYLIST_DELETE, NULL));
    g_assert_cmpuint(f.headers, ==, 0);
    g_assert_false(geezer_service_manage_playlist(s, "42", "/playlist/81", GEEZER_PLAYLIST_FOLLOW, NULL));
    f.header = FOREIGN_HEADER;
    g_assert_false(geezer_service_manage_playlist(s, "42", "/playlist/81", GEEZER_PLAYLIST_DELETE, NULL));
    f.header = "{\"PLAYLIST_ID\":81,\"TYPE\":5,\"PARENT_USER_ID\":42}";
    g_assert_false(geezer_service_manage_playlist(s, "42", "/playlist/81", GEEZER_PLAYLIST_DELETE, NULL));
    const char *bad[] = {"{\"PLAYLIST_ID\":81,\"TYPE\":9,\"PARENT_USER_ID\":43}",
        "{\"PLAYLIST_ID\":81,\"PARENT_USER_ID\":43}", "{\"PLAYLIST_ID\":81,\"TYPE\":0}",
        "{\"PLAYLIST_ID\":81,\"TYPE\":0,\"PARENT_USER_ID\":43,\"owner\":{\"id\":42}}",
        "{\"PLAYLIST_ID\":81,\"TYPE\":0,\"PARENT_USER_ID\":43,\"IS_FAVORITE\":true}"};
    for (guint i = 0; i < G_N_ELEMENTS(bad); ++i) {
        f.header = bad[i];
        g_assert_false(geezer_service_manage_playlist(s, "42", "/playlist/81", GEEZER_PLAYLIST_FOLLOW, NULL));
    }
    g_assert_cmpuint(f.profiles, ==, 0);
    f.header = FOREIGN_HEADER;
    const char *conflicts[] = {EDIT_HEADER, "{\"PLAYLIST_ID\":81,\"TYPE\":5}", "{\"PLAYLIST_ID\":81,\"PARENT_USER_ID\":44}"};
    for (guint i = 0; i < G_N_ELEMENTS(conflicts); ++i) {
        g_autofree char *profile = g_strdup_printf(PLAYLIST_PROFILE("{\"data\":[%s],\"total\":1}"), conflicts[i]);
        f.profile = profile;
        g_assert_false(geezer_service_manage_playlist(s, "42", "/playlist/81", GEEZER_PLAYLIST_UNFOLLOW, NULL));
    }
    guint headers = f.headers;
    f.user_data = "{\"results\":{\"USER\":{\"USER_ID\":43,\"LOVEDTRACKS_ID\":55}}}";
    g_assert_false(geezer_service_manage_playlist(s, "42", "/playlist/81", GEEZER_PLAYLIST_DELETE, NULL));
    g_assert_cmpuint(f.headers, ==, headers);
    geezer_service_free(s);
}

static void test_manage_playlist_uncertain(void)
{
    const char *acks[] = {"{\"error\":[],\"results\":false}", "{\"results\":true}", "{\"error\":[],\"results\":1}",
        "{\"error\":{\"VALID_TOKEN_REQUIRED\":\"private-CANARY\"},\"results\":true}",
        "{\"error\":{},\"results\":true,\"results\":false}", NULL};
    EditFixture f = {.header = FOREIGN_HEADER, .profile = MEMBER_PROFILE,
                     .manage_method = "playlist.deleteFavorite", .manage_body = "{\"playlist_id\":81}"};
    GeezerService *s = edit_service(&f, NULL);
    for (guint i = 0; i < G_N_ELEMENTS(acks); ++i) {
        f.ack = acks[i]; f.lose_ack = !acks[i];
        g_autoptr(GError) error = NULL;
        g_assert_false(geezer_service_manage_playlist(s, "42", "/playlist/81", GEEZER_PLAYLIST_UNFOLLOW, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        g_assert_null(strstr(error->message, "private-CANARY"));
        g_assert_nonnull(strstr(error->message, "refresh"));
        g_assert_cmpuint(f.manages, ==, i + 1);
        g_assert_cmpuint(f.profiles, ==, i + 1);
    }
    geezer_service_free(s);
    for (guint i = 0; i < 2; ++i) {
        g_autoptr(GCancellable) cancel = g_cancellable_new();
        g_autoptr(GError) error = NULL;
        f.lose_ack = FALSE; f.manages = 0;
        f.cancel_profile = i ? NULL : cancel; f.cancel_write = i ? cancel : NULL;
        s = edit_service(&f, cancel);
        g_assert_false(geezer_service_manage_playlist(s, "42", "/playlist/81", GEEZER_PLAYLIST_UNFOLLOW, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
        g_assert_cmpuint(f.manages, ==, i);
        g_assert_false(geezer_service_rebind(s, token, NULL, "42", NULL));
        geezer_service_free(s);
    }
}

#define CREATE_EMPTY_BODY "{\"title\":\"New\",\"description\":\"\",\"songs\":[],\"status\":0}"

static void test_create_playlist_payload(void)
{
    const struct {
        GeezerPlaylistVisibility visibility;
        const char *title, *description, *track, *body, *ack, *id;
    } cases[] = {
        {GEEZER_PLAYLIST_PUBLIC, "New", NULL, NULL, CREATE_EMPTY_BODY, "{\"error\":[],\"results\":81}", "81"},
        {GEEZER_PLAYLIST_PRIVATE, "Mix \"A\"", "Été\\\nB", "/track/9007199254740991",
         "{\"title\":\"Mix \\\"A\\\"\",\"description\":\"Été\\\\\\nB\",\"songs\":[[9007199254740991,0]],\"status\":1}",
         "{\"error\":{},\"results\":\"12345678901234567890123456789012\"}", "12345678901234567890123456789012"},
        {GEEZER_PLAYLIST_COLLABORATIVE, "New", "", "/track/9",
         "{\"title\":\"New\",\"description\":\"\",\"songs\":[[9,0]],\"status\":2}",
         "{\"error\":[],\"results\":9007199254740991}", "9007199254740991"}
    };
    EditFixture f = {.manage_method = "playlist.create"};
    GeezerService *s = edit_service(&f, NULL);
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        f.manage_body = cases[i].body; f.ack = cases[i].ack;
        g_autoptr(GError) error = NULL;
        g_autofree char *id = geezer_service_create_playlist(s, "42", cases[i].title, cases[i].description,
            cases[i].visibility, cases[i].track, &error);
        g_assert_no_error(error);
        g_assert_cmpstr(id, ==, cases[i].id);
        g_assert_cmpuint(f.common.authentications, ==, i + 1);
        g_assert_cmpuint(f.manages, ==, i + 1);
    }
    g_assert_cmpuint(f.profiles + f.headers + f.adds + f.removes, ==, 0);
    geezer_service_free(s);
}

static void test_create_playlist_allocations(void)
{
    cJSON_Hooks hooks = {fault_json_malloc, fault_json_free};
    guint allocations = 0;
    for (guint i = 0; i <= allocations; ++i) {
        EditFixture f = {.manage_method = "playlist.create", .ack = "{\"error\":[],\"results\":81}",
            .manage_body = "{\"title\":\"New\",\"description\":\"\",\"songs\":[[9,0]],\"status\":1}"};
        GeezerService *s = edit_service(&f, NULL);
        g_assert_true(geezer_service_authenticate(s, NULL, NULL));
        memset(&json_heap, 0, sizeof json_heap);
        json_heap.fail_at = i;
        cJSON_InitHooks(&hooks);
        g_autofree char *id = geezer_service_create_playlist(s, "42", "New", NULL, GEEZER_PLAYLIST_PRIVATE, "/track/9", NULL);
        g_assert_cmpuint(json_heap.live, ==, 0);
        cJSON_InitHooks(NULL);
        if (!i) {
            g_assert_cmpstr(id, ==, "81");
            allocations = json_heap.allocated;
            g_assert_cmpuint(allocations, >, 0);
        } else {
            g_assert_true(json_heap.failed);
            g_assert_null(id);
        }
        /* A failure parsing the reply is already post-write. The transport
         * checks the complete body on every dispatch, not just on success. */
        g_assert_cmpuint(f.manages, <=, 1);
        geezer_service_free(s);
    }
}

static void test_create_playlist_preflight(void)
{
    EditFixture f = {0};
    GeezerService *s = edit_service(&f, NULL);
    const char *bad_tracks[] = {"", "/album/9", "/track/0", "/track/09", "/track/9/1", "/track/9,10",
        "/track/9007199254740992", "/track/123456789012345678901234567890123"};
    for (guint i = 0; i < G_N_ELEMENTS(bad_tracks); ++i) {
        g_autoptr(GError) error = NULL;
        g_assert_null(geezer_service_create_playlist(s, "42", "New", NULL, GEEZER_PLAYLIST_PUBLIC, bad_tracks[i], &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
    }
    const char *bad_titles[] = {NULL, "", " \t\u2003", "\xff"};
    for (guint i = 0; i < G_N_ELEMENTS(bad_titles); ++i)
        g_assert_null(geezer_service_create_playlist(s, "42", bad_titles[i], NULL, GEEZER_PLAYLIST_PRIVATE, NULL, NULL));
    g_assert_null(geezer_service_create_playlist(s, "42", "New", "\xff", GEEZER_PLAYLIST_PRIVATE, NULL, NULL));
    g_assert_null(geezer_service_create_playlist(s, "42", "New", NULL, (GeezerPlaylistVisibility)3, NULL, NULL));
    g_assert_null(geezer_service_create_playlist(s, "042", "New", NULL, GEEZER_PLAYLIST_PUBLIC, NULL, NULL));
    g_assert_cmpuint(f.common.calls, ==, 0);
    g_assert_null(geezer_service_create_playlist(s, "43", "New", NULL, GEEZER_PLAYLIST_PUBLIC, NULL, NULL));
    f.user_data = "{\"results\":{\"USER\":{\"USER_ID\":43,\"LOVEDTRACKS_ID\":55}}}";
    g_assert_null(geezer_service_create_playlist(s, geezer_service_account_id(s), "New", NULL, GEEZER_PLAYLIST_PUBLIC, NULL, NULL));
    g_assert_cmpuint(f.common.authentications, ==, 2);
    g_assert_cmpuint(f.manages + f.adds + f.removes, ==, 0);
    geezer_service_free(s);
}

static void test_create_playlist_uncertain(void)
{
    const char *acks[] = {NULL, "not JSON", "{}", "{\"results\":81}", "{\"error\":[]}",
        "{\"error\":false,\"results\":81}", "{\"error\":[],\"results\":81,\"results\":82}",
        "{\"error\":[],\"error\":{},\"results\":81}", "{\"error\":{\"VALID_TOKEN_REQUIRED\":\"private-CANARY\"},\"results\":81}",
        "{\"error\":[],\"results\":true}", "{\"error\":[],\"results\":{\"PLAYLIST_ID\":81}}", "{\"error\":[],\"results\":0}",
        "{\"error\":[],\"results\":\"081\"}", "{\"error\":[],\"results\":\"81\\u0000x\"}", "{\"error\":[],\"results\":55}",
        "{\"error\":[],\"results\":9007199254740992}", "{\"error\":[],\"results\":9007199254740990.01}",
        "{\"error\":[],\"results\":\"123456789012345678901234567890123\"}"};
    EditFixture f = {.manage_method = "playlist.create", .manage_body = CREATE_EMPTY_BODY};
    GeezerService *s = edit_service(&f, NULL);
    for (guint i = 0; i < G_N_ELEMENTS(acks); ++i) {
        f.ack = acks[i]; f.lose_ack = !acks[i];
        g_autoptr(GError) error = NULL;
        g_assert_null(geezer_service_create_playlist(s, "42", "New", NULL, GEEZER_PLAYLIST_PUBLIC, NULL, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        g_assert_nonnull(strstr(error->message, "refresh"));
        g_assert_null(strstr(error->message, "private-CANARY"));
        g_assert_cmpuint(f.manages, ==, i + 1);
    }
    geezer_service_free(s);
    for (guint after = 0; after < 2; ++after) {
        g_autoptr(GCancellable) cancel = g_cancellable_new();
        g_autoptr(GError) error = NULL;
        f.common.cancel_user_data = after ? NULL : cancel; f.cancel_write = after ? cancel : NULL;
        f.manages = 0; f.ack = "{\"error\":[],\"results\":81}";
        s = edit_service(&f, cancel);
        g_assert_null(geezer_service_create_playlist(s, "42", "New", NULL, GEEZER_PLAYLIST_PUBLIC, NULL, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
        g_assert_cmpuint(f.manages, ==, after);
        g_assert_false(geezer_service_rebind(s, token, NULL, "42", NULL));
        geezer_service_free(s);
    }
}

#define QUEUE_A "{\"SNG_ID\":9007199254740991,\"id\":\"9007199254740991\",\"__TYPE__\":\"song\"}"
#define QUEUE_B "{\"SNG_ID\":\"22\",\"AVAILABLE\":false}"
#define QUEUE_C "{\"SNG_ID\":33}"
#define QUEUE_ROWS "[" QUEUE_A "," QUEUE_B "," QUEUE_C "]"
#define QUEUE_SONGS "{\"total\":3,\"data\":" QUEUE_ROWS "}"

static const EditFixture queue_create = {
    .manage_method = "playlist.create", .ack = "{\"error\":[],\"results\":\"81\"}", .readback_limit = 4,
    .manage_body = "{\"title\":\"Road trip\",\"description\":\"A \\\"mix\\\"\","
                   "\"songs\":[[9007199254740991,0],[22,0],[33,0]],\"status\":1}",
    .songs = QUEUE_SONGS
};

static GPtrArray *queue_playlist_ids(void)
{
    GPtrArray *ids = g_ptr_array_new();
    g_ptr_array_add(ids, "9007199254740991");
    g_ptr_array_add(ids, "22");
    g_ptr_array_add(ids, "33");
    return ids;
}

static gchar *create_queue_playlist(GeezerService *s, const GPtrArray *ids, gint *dispatched,
                                    gboolean *verified, GError **error)
{
    return geezer_service_create_queue_playlist(s, "42", "Road trip", "A \"mix\"", GEEZER_PLAYLIST_PRIVATE,
                                                 ids, dispatched, verified, error);
}

static void assert_invalid_playlist_queue(GeezerService *s, const GPtrArray *ids)
{
    g_autoptr(GError) error = NULL;
    gint dispatched = TRUE;
    gboolean verified = TRUE;
    g_assert_null(create_queue_playlist(s, ids, &dispatched, &verified, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
    g_assert_false(g_atomic_int_get(&dispatched));
    g_assert_false(verified);
}

static void test_queue_playlist_preflight(void)
{
    EditFixture f = {0};
    GeezerService *s = edit_service(&f, NULL);
    g_autoptr(GPtrArray) ids = g_ptr_array_new();
    assert_invalid_playlist_queue(s, NULL);
    assert_invalid_playlist_queue(s, ids);
    g_assert_true(geezer_service_playlist_track_id_valid("1"));
    g_assert_true(geezer_service_playlist_track_id_valid("9007199254740991"));
    g_ptr_array_add(ids, "1");
    const char *bad[] = {NULL, "", "0", "01", "-1", "+1", "1.0", "1e2", " 1", "1 ", "/track/1", "1,2",
                         "9007199254740992", "123456789012345678901234567890123"};
    for (guint i = 0; i < G_N_ELEMENTS(bad); ++i) {
        g_assert_false(geezer_service_playlist_track_id_valid(bad[i]));
        g_ptr_array_add(ids, (gpointer)bad[i]);
        assert_invalid_playlist_queue(s, ids);
        g_ptr_array_set_size(ids, 1);
    }
    g_autofree char *duplicate = g_strdup("1");
    g_ptr_array_add(ids, "2");
    g_ptr_array_add(ids, duplicate);
    assert_invalid_playlist_queue(s, ids);
    g_assert_cmpuint(f.common.calls + f.manages + f.headers + f.profiles + f.adds + f.removes, ==, 0);
    geezer_service_free(s);
}

static void test_queue_playlist_readback(void)
{
    const struct { const char *header, *songs; gboolean verified; } cases[] = {
        {EDIT_HEADER, QUEUE_SONGS, TRUE},
        {"{\"PLAYLIST_ID\":81," EDIT_OWNER ",\"STATUS\":\"1\",\"DESCRIPTION\":\"A \\\"mix\\\"\",\"NB_SONGS\":3}",
         "{\"total\":\"3\",\"count\":3,\"start\":0,\"next\":null,\"has_more\":false,"
         "\"filtered_count\":0,\"data\":" QUEUE_ROWS "}", TRUE},
        {FOREIGN_HEADER, QUEUE_SONGS, FALSE},
        {"{\"PLAYLIST_ID\":82," EDIT_OWNER "}", QUEUE_SONGS, FALSE},
        {"{\"PLAYLIST_ID\":81,\"TYPE\":5,\"PARENT_USER_ID\":42}", QUEUE_SONGS, FALSE},
        {"{\"PLAYLIST_ID\":81," EDIT_OWNER ",\"OWNER_ID\":43}", QUEUE_SONGS, FALSE},
        {"{\"PLAYLIST_ID\":81," EDIT_OWNER ",\"STATUS\":0}", QUEUE_SONGS, FALSE},
        {"{\"PLAYLIST_ID\":81," EDIT_OWNER ",\"STATUS\":1.00000000000000001}", QUEUE_SONGS, FALSE},
        {"{\"PLAYLIST_ID\":81," EDIT_OWNER ",\"TITLE\":\"Other\"}", QUEUE_SONGS, FALSE},
        {"{\"PLAYLIST_ID\":81," EDIT_OWNER ",\"DESCRIPTION\":\"Other\"}", QUEUE_SONGS, FALSE},
        {"{\"PLAYLIST_ID\":81," EDIT_OWNER ",\"NB_TRAK\":2}", QUEUE_SONGS, FALSE},
        {NULL, "{\"total\":3,\"data\":[" QUEUE_A "," QUEUE_C "," QUEUE_B "]}", FALSE},
        {NULL, "{\"total\":3,\"data\":[" QUEUE_A "," QUEUE_B "," QUEUE_A "]}", FALSE},
        {NULL, "{\"total\":3,\"data\":[" QUEUE_A "," QUEUE_B ",{}]}", FALSE},
        {NULL, "{\"total\":3,\"data\":[" QUEUE_A "," QUEUE_B ",{\"SNG_ID\":33,\"SNG_ID\":33}]}", FALSE},
        {NULL, "{\"total\":3,\"data\":[" QUEUE_A "," QUEUE_B ",{\"SNG_ID\":33,\"id\":34}]}", FALSE},
        {NULL, "{\"total\":3,\"data\":[" QUEUE_A "," QUEUE_B ",{\"SNG_ID\":33,\"__TYPE__\":\"episode\"}]}", FALSE},
        {NULL, "{\"total\":3,\"data\":[" QUEUE_A "," QUEUE_B ",{\"SNG_ID\":33.0000000000000001}]}", FALSE},
        {NULL, "{\"total\":3,\"data\":[" QUEUE_A "," QUEUE_B ",{\"SNG_ID\":\"33\\u0000x\"}]}", FALSE},
        {NULL, "{\"total\":2,\"data\":[" QUEUE_A "," QUEUE_B "]}", FALSE},
        {NULL, "{\"total\":4,\"data\":[" QUEUE_A "," QUEUE_B "," QUEUE_C ",{}]}", FALSE},
        {NULL, "{\"total\":0,\"data\":[]}", FALSE},
        {NULL, "{\"data\":" QUEUE_ROWS "}", FALSE},
        {NULL, "{\"total\":4,\"data\":" QUEUE_ROWS "}", FALSE},
        {NULL, "{\"total\":3,\"count\":2,\"data\":" QUEUE_ROWS "}", FALSE},
        {NULL, "{\"total\":3,\"filtered_count\":1,\"data\":" QUEUE_ROWS "}", FALSE},
        {NULL, "{\"total\":3,\"has_more\":true,\"data\":" QUEUE_ROWS "}", FALSE},
        {NULL, "{\"total\":3,\"next\":3,\"data\":" QUEUE_ROWS "}", FALSE},
        {NULL, "{\"total\":3,\"start\":1,\"data\":" QUEUE_ROWS "}", FALSE},
        {NULL, "not JSON", FALSE}, {NULL, NULL, FALSE}
    };
    g_autoptr(GPtrArray) ids = queue_playlist_ids();
    EditFixture f = queue_create;
    gint dispatched = FALSE;
    f.dispatched = &dispatched;
    GeezerService *s = edit_service(&f, NULL);
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        g_test_message("Readback case %u", i);
        f.header = cases[i].header;
        f.songs = cases[i].songs;
        f.lose_page = !f.songs;
        g_autoptr(GError) error = NULL;
        gboolean verified = !cases[i].verified;
        g_autofree char *id = create_queue_playlist(s, ids, &dispatched, &verified, &error);
        g_assert_no_error(error);
        g_assert_cmpstr(id, ==, "81");
        g_assert_true(g_atomic_int_get(&dispatched));
        g_assert_cmpint(verified, ==, cases[i].verified);
        g_assert_cmpuint(f.common.authentications, ==, i + 1);
        g_assert_cmpuint(f.manages, ==, i + 1);
        g_assert_cmpuint(f.headers, ==, i + 1);
        g_assert_cmpuint(f.profiles + f.adds + f.removes, ==, 0);
    }
    geezer_service_free(s);
}

static void test_queue_playlist_uncertain(void)
{
    const char *acks[] = {NULL, "not JSON", "{\"results\":81}", "{\"error\":[],\"results\":55}",
        "{\"error\":[],\"results\":81,\"results\":82}", "{\"error\":[],\"results\":{\"PLAYLIST_ID\":81}}",
        "{\"error\":{\"message\":\"private-CANARY\"},\"results\":81}"};
    g_autoptr(GPtrArray) ids = queue_playlist_ids();
    EditFixture f = queue_create;
    gint dispatched = FALSE;
    f.dispatched = &dispatched;
    GeezerService *s = edit_service(&f, NULL);
    for (guint i = 0; i < G_N_ELEMENTS(acks); ++i) {
        f.ack = acks[i];
        f.lose_ack = !f.ack;
        g_autoptr(GError) error = NULL;
        gboolean verified = TRUE;
        g_assert_null(create_queue_playlist(s, ids, &dispatched, &verified, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        g_assert_null(strstr(error->message, "private-CANARY"));
        g_assert_true(g_atomic_int_get(&dispatched));
        g_assert_false(verified);
        g_assert_cmpuint(f.manages, ==, i + 1);
    }
    f.user_data = "{\"results\":{\"USER\":{\"USER_ID\":43,\"LOVEDTRACKS_ID\":55}}}";
    g_autoptr(GError) error = NULL;
    gboolean verified = TRUE;
    g_assert_null(create_queue_playlist(s, ids, &dispatched, &verified, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_assert_false(g_atomic_int_get(&dispatched));
    g_assert_false(verified);
    g_assert_cmpuint(f.common.authentications, ==, G_N_ELEMENTS(acks) + 1);
    g_assert_cmpuint(f.manages, ==, G_N_ELEMENTS(acks));
    g_assert_cmpuint(f.headers + f.profiles + f.adds + f.removes, ==, 0);
    geezer_service_free(s);
}

static void test_queue_playlist_cancellation(void)
{
    g_autoptr(GPtrArray) ids = queue_playlist_ids();
    for (guint step = 0; step < 3; ++step) {
        g_autoptr(GCancellable) cancel = g_cancellable_new();
        EditFixture f = queue_create;
        if (!step) f.common.cancel_user_data = cancel;
        else if (step == 1) f.cancel_write = cancel;
        else f.cancel_header = cancel;
        GeezerService *s = edit_service(&f, cancel);
        g_autoptr(GError) error = NULL;
        gint dispatched = FALSE;
        gboolean verified = TRUE;
        g_autofree char *id = create_queue_playlist(s, ids, &dispatched, &verified, &error);
        if (!step) {
            g_assert_null(id);
            g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
        } else {
            g_assert_no_error(error);
            g_assert_cmpstr(id, ==, "81");
        }
        g_assert_false(verified);
        g_assert_cmpint(g_atomic_int_get(&dispatched), ==, step != 0);
        g_assert_cmpuint(f.manages, ==, step != 0);
        g_assert_cmpuint(f.headers, ==, step == 2);
        g_assert_false(geezer_service_rebind(s, token, NULL, "42", NULL));
        geezer_service_free(s);
    }
}

static void test_queue_playlist_limit(void)
{
    g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GString) body = g_string_new("{\"title\":\"Road trip\",\"description\":\"\",\"songs\":[");
    g_autoptr(GString) songs = g_string_new("{\"total\":1000,\"data\":[");
    for (guint i = 1; i <= 1000; ++i) {
        g_ptr_array_add(ids, g_strdup_printf("%u", i));
        g_string_append_printf(body, "%s[%u,0]", i == 1 ? "" : ",", i);
        g_string_append_printf(songs, "%s{\"SNG_ID\":%u}", i == 1 ? "" : ",", i);
    }
    EditFixture f = {.manage_method = "playlist.create", .manage_body = g_string_append(body, "],\"status\":2}")->str,
        .header = "{\"PLAYLIST_ID\":81," EDIT_OWNER ",\"DESCRIPTION\":null}",
        .ack = "{\"error\":{},\"results\":81}", .readback_limit = 1000, .songs = g_string_append(songs, "]}")->str};
    GeezerService *s = edit_service(&f, NULL);
    g_autoptr(GError) error = NULL;
    gboolean verified = FALSE;
    g_autofree char *id = geezer_service_create_queue_playlist(s, "42", "Road trip", NULL, GEEZER_PLAYLIST_COLLABORATIVE,
                                                               ids, NULL, &verified, &error);
    g_assert_no_error(error);
    g_assert_cmpstr(id, ==, "81");
    g_assert_true(verified);
    g_ptr_array_add(ids, g_strdup("1001"));
    assert_invalid_playlist_queue(s, ids);
    g_assert_cmpuint(f.common.authentications, ==, 1);
    g_assert_cmpuint(f.manages, ==, 1);
    g_assert_cmpuint(f.headers, ==, 1);
    geezer_service_free(s);
}

static void test_favourite_path_validation(void)
{
    const gchar *valid[][2] = {
        {"/track/17", "/track/17"}, {"/album/00017", "/album/17"},
        {"/artist/9007199254740993", "/artist/9007199254740993"},
        {"/track/12345678901234567890123456789012", "/track/12345678901234567890123456789012"}
    };
    for (guint i = 0; i < G_N_ELEMENTS(valid); ++i) {
        gchar *path = geezer_service_favourite_path(valid[i][0]);
        g_assert_cmpstr(path, ==, valid[i][1]);
        g_free(path);
    }
    const gchar *invalid[] = {NULL, "", "track/17", "/track", "/track/", "/track/0",
        "/track/0000", "/track/-1", "/track/+1", "/track/1.5", "/track/1e3",
        "/track/ 17", "/track/17 ", "/track/１７", "/track/17?x=1", "/track/17#x",
        "/track/17/", "//track/17", "/track//17", "/artist/17/top",
        "/playlist/17", "/radio/17", "/loved", "/albums", "file:///track/17",
        "https://www.deezer.com/track/17", "/track/123456789012345678901234567890123"};
    FavouriteFixture fixture = {0};
    GeezerService *service = new_favourite_fixture(&fixture, NULL);
    for (guint i = 0; i < G_N_ELEMENTS(invalid); ++i) {
        GError *error = NULL;
        g_assert_null(geezer_service_favourite_path(invalid[i]));
        g_assert_false(geezer_service_set_favourite(service, invalid[i], TRUE, NULL, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
        g_clear_error(&error);
    }
    g_assert_cmpuint(fixture.common.calls, ==, 0);
    g_assert_cmpuint(fixture.writes, ==, 0);
    clear_favourite_fixture(&fixture, service);
}

static void test_favourites_snapshot(void)
{
    FavouriteFixture fixture = {.totals = {103, 102, 101}, .duplicate_first = TRUE};
    GeezerService *service = new_favourite_fixture(&fixture, NULL);
    GError *error = NULL;
    GHashTable *paths = geezer_service_favourites(service, &error);
    g_assert_no_error(error);
    g_assert_nonnull(paths);
    g_assert_cmpuint(g_hash_table_size(paths), ==, 305);
    g_assert_true(g_hash_table_contains(paths, "/track/1000"));
    g_assert_false(g_hash_table_contains(paths, "/track/0001000"));
    g_assert_true(g_hash_table_contains(paths, "/track/1102"));
    g_assert_true(g_hash_table_contains(paths, "/album/1101"));
    g_assert_true(g_hash_table_contains(paths, "/artist/1100"));
    for (guint i = 0; i < G_N_ELEMENTS(fixture.reads); ++i) {
        g_assert_cmpuint(fixture.reads[i], ==, 2);
        g_assert_cmpuint(fixture.last_offsets[i], ==, 100);
    }
    g_assert_cmpuint(fixture.common.authentications, ==, 1);
    g_assert_cmpuint(fixture.common.header_requests, ==, 0);
    g_assert_cmpuint(fixture.common.anonymous_requests, ==, 0);
    g_assert_cmpuint(fixture.common.calls, ==, 2);
    g_assert_cmpuint(fixture.writes, ==, 0);
    g_hash_table_unref(paths);
    clear_favourite_fixture(&fixture, service);

    /* A short provider page does not end a list with a larger known total. */
    fixture = (FavouriteFixture){.totals = {103, 0, 0}, .short_first = TRUE};
    service = new_favourite_fixture(&fixture, NULL);
    paths = geezer_service_favourites(service, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(g_hash_table_size(paths), ==, 103);
    g_assert_cmpuint(fixture.reads[0], ==, 3);
    g_assert_cmpuint(fixture.last_offsets[0], ==, 102);
    g_hash_table_unref(paths);
    clear_favourite_fixture(&fixture, service);

    fixture = (FavouriteFixture){.totals = {3, 3, 3}, .short_first = TRUE,
        .paging = {"{\"has_more\":true}", "{\"has_more\":false}"}};
    service = new_favourite_fixture(&fixture, NULL);
    paths = geezer_service_favourites(service, &error);
    g_assert_no_error(error);
    g_assert_true(g_hash_table_contains(paths, "/track/1002"));
    g_assert_true(g_hash_table_contains(paths, "/album/1002"));
    g_assert_true(g_hash_table_contains(paths, "/artist/1002"));
    g_hash_table_unref(paths);
    clear_favourite_fixture(&fixture, service);

    fixture = (FavouriteFixture){.totals = {100, 0, 0}, .omit_total = TRUE};
    service = new_favourite_fixture(&fixture, NULL);
    paths = geezer_service_favourites(service, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(g_hash_table_size(paths), ==, 100);
    g_assert_cmpuint(fixture.reads[0], ==, 2); /* Empty continuation confirms the end. */
    g_hash_table_unref(paths);
    clear_favourite_fixture(&fixture, service);

    fixture = (FavouriteFixture){0};
    service = new_favourite_fixture(&fixture, NULL);
    paths = geezer_service_favourites(service, &error);
    g_assert_no_error(error);
    g_assert_nonnull(paths);
    g_assert_cmpuint(g_hash_table_size(paths), ==, 0);
    for (guint i = 0; i < G_N_ELEMENTS(fixture.reads); ++i) g_assert_cmpuint(fixture.reads[i], ==, 1);
    g_hash_table_unref(paths);
    clear_favourite_fixture(&fixture, service);
}

static void assert_favourites_failed(FavouriteFixture *fixture, gint code)
{
    GeezerService *service = new_favourite_fixture(fixture, fixture->cancel_read);
    GError *error = NULL;
    g_assert_null(geezer_service_favourites(service, &error));
    g_assert_error(error, G_IO_ERROR, code);
    g_assert_null(strstr(error->message, "CANARY"));
    g_assert_null(strstr(error->message, token));
    g_clear_error(&error);
    clear_favourite_fixture(fixture, service);
}

static void assert_bad_playlist(FavouriteFixture *fixture, const gchar *path)
{
    GeezerService *service = new_favourite_fixture(fixture, NULL);
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) tracks = geezer_service_collect(service, path, &error);
    if (tracks) g_test_message("Accepted %u tracks for %s", tracks->len, path);
    g_assert_null(tracks);
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_assert_cmpuint(fixture->reads[0], ==, 2);
    g_assert_cmpuint(fixture->last_offsets[0], ==, 100);
    clear_favourite_fixture(fixture, service);
}

static void test_playlist_bad_continuation(gconstpointer data)
{
    gboolean repeat = GPOINTER_TO_INT(data);
    /* Two full pages fit the declared total: only the replay makes the second invalid. */
    FavouriteFixture fixture = {.totals={repeat ? 200 : 103}, .repeat_page=repeat, .incomplete_page=!repeat};
    assert_bad_playlist(&fixture, "/playlist/55");
}

static void test_playlist_page_metadata(void)
{
    FavouriteFixture cases[] = {
        {.totals={103}, .changing_total=TRUE},
        {.totals={103}, .paging={NULL, "{\"start\":0}"}},
        {.totals={103}, .paging={NULL, "{\"count\":2}"}},
        {.totals={103}, .paging={NULL, "{}"}, .incomplete_page=TRUE},
        {.totals={103}, .paging={"{\"has_more\":true}", "{}"}, .incomplete_page=TRUE},
        {.totals={104}, .paging={"{\"total\":103}", "{}"}}, /* Distinct rows overrun the first page's total. */
        {.totals={203}, .return_all_on_read=2}
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i)
        assert_bad_playlist(&cases[i], i % 2 ? "/loved" : "/playlist/55");
}

static void test_playlist_page_extent(void)
{
    FavouriteFixture cases[] = {
        {.totals={103}, .return_all_on_read=1},
        {.totals={100}, .omit_total=TRUE},
        {.totals={3}, .short_first=TRUE, .paging={"{\"has_more\":true}", "{\"has_more\":false}"}},
        {.totals={103}, .short_first=TRUE, .paging={NULL, "{}"}}
    };
    const guint reads[] = {1, 2, 2, 3};
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        FavouriteFixture *fixture = &cases[i];
        GeezerService *service = new_favourite_fixture(fixture, NULL);
        g_autoptr(GError) error = NULL;
        g_autoptr(GPtrArray) tracks = geezer_service_collect(service, "/playlist/55", &error);
        g_assert_no_error(error);
        g_assert_cmpuint(tracks->len, ==, fixture->totals[0]);
        g_assert_cmpuint(fixture->reads[0], ==, reads[i]);
        clear_favourite_fixture(fixture, service);
    }
}

static void test_playlist_page_duplicates(void)
{
    /* The last track of the first page is also the first of the next.
     * The first page's total still applies when the second omits it. */
    FavouriteFixture fixture = {.totals={100}, .saved={TRUE}, .saved_ids={g_strdup("1099")}, .paging={NULL, "{}"}};
    GeezerService *service = new_favourite_fixture(&fixture, NULL);
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) tracks = geezer_service_collect(service, "/playlist/55", &error);
    g_assert_no_error(error);
    g_assert_cmpuint(tracks->len, ==, 101);
    g_assert_cmpstr(((GeezerTrack *)tracks->pdata[99])->id, ==, "1099");
    g_assert_cmpstr(((GeezerTrack *)tracks->pdata[100])->id, ==, "1099");
    g_assert_cmpuint(fixture.reads[0], ==, 2);
    clear_favourite_fixture(&fixture, service);
    g_clear_pointer(&tracks, g_ptr_array_unref);

    /* Matching offsets can establish that even identical blocks are intentional. */
    fixture = (FavouriteFixture){.totals={200}, .repeat_page=TRUE, .paging={NULL, "{\"start\":100}"}};
    service = new_favourite_fixture(&fixture, NULL);
    tracks = geezer_service_collect(service, "/playlist/55", &error);
    g_assert_no_error(error);
    g_assert_cmpuint(tracks->len, ==, 200);
    g_assert_cmpuint(fixture.reads[0], ==, 2);
    clear_favourite_fixture(&fixture, service);
}

static void test_favourites_snapshot_errors(void)
{
    FavouriteFixture fixture = {.totals = {1, 103, 0}, .reject_kind = 2, .reject_after = 100};
    assert_favourites_failed(&fixture, G_IO_ERROR_FAILED);
    g_assert_cmpuint(fixture.reads[0], ==, 1);
    g_assert_cmpuint(fixture.reads[1], ==, 2);
    g_assert_cmpuint(fixture.reads[2], ==, 0);
    const gchar *bad_tracks[] = {"{}", "{\"SNG_ID\":0}", "{\"SNG_ID\":1.5}",
        "{\"SNG_ID\":9007199254740992}", "{\"SNG_ID\":\"-1\"}",
        "{\"SNG_ID\":\"1e3\"}", "{\"SNG_ID\":\"123456789012345678901234567890123\"}"};
    for (guint i = 0; i < G_N_ELEMENTS(bad_tracks); ++i) {
        fixture = (FavouriteFixture){.totals = {1, 0, 0}, .invalid_kind = 1, .invalid_entry = bad_tracks[i]};
        assert_favourites_failed(&fixture, G_IO_ERROR_FAILED);
    }
    const gchar *bad_totals[] = {"null", "-1", "1.5", "1.000000000000000001", "\"not-a-count\"", "100001"};
    for (guint i = 0; i < G_N_ELEMENTS(bad_totals); ++i) {
        fixture = (FavouriteFixture){.totals = {1, 0, 0}, .invalid_kind = 1, .invalid_total = bad_totals[i]};
        assert_favourites_failed(&fixture, G_IO_ERROR_FAILED);
    }
    fixture = (FavouriteFixture){.totals = {103, 0, 0}, .repeat_page = TRUE, .omit_total = TRUE};
    assert_favourites_failed(&fixture, G_IO_ERROR_FAILED);
    g_assert_cmpuint(fixture.reads[0], ==, 2);
    fixture = (FavouriteFixture){.totals = {103, 0, 0}, .incomplete_page = TRUE};
    assert_favourites_failed(&fixture, G_IO_ERROR_FAILED);
    fixture = (FavouriteFixture){.totals = {103, 0, 0}, .changing_total = TRUE};
    assert_favourites_failed(&fixture, G_IO_ERROR_FAILED);
    /* Each category fits individually; the combined snapshot must still fit. */
    fixture = (FavouriteFixture){.totals = {60000, 40001, 0}};
    assert_favourites_failed(&fixture, G_IO_ERROR_FAILED);
    g_assert_cmpuint(fixture.reads[2], ==, 0);
    GCancellable *cancel = g_cancellable_new();
    fixture = (FavouriteFixture){.totals = {103, 0, 0}, .cancel_read = cancel};
    assert_favourites_failed(&fixture, G_IO_ERROR_CANCELLED);
    g_assert_cmpuint(fixture.reads[0], ==, 1);
    g_assert_cmpuint(fixture.reads[1], ==, 0);
    fixture = (FavouriteFixture){.cancel_read = cancel};
    assert_favourites_failed(&fixture, G_IO_ERROR_CANCELLED);
    g_assert_cmpuint(fixture.common.calls, ==, 0);
    g_object_unref(cancel);
}

static void test_favourite_write_acknowledgements(void)
{
    FavouriteFixture fixture = {0};
    GeezerService *service = new_favourite_fixture(&fixture, NULL);
    const gchar *paths[] = {"/track/00017", "/album/00017", "/artist/00017"};
    const gchar *methods[][2] = {{"favorite_song.remove", "favorite_song.add"},
        {"album.deleteFavorite", "album.addFavorite"}, {"artist.deleteFavorite", "artist.addFavorite"}};
    GError *error = NULL;
    for (guint kind = 0; kind < G_N_ELEMENTS(paths); ++kind) {
        for (guint saved = 0; saved < 2; ++saved) {
            g_assert_true(geezer_service_set_favourite(service, paths[kind], saved, NULL, &error));
            g_assert_no_error(error);
            g_assert_cmpstr(fixture.last_method, ==, methods[kind][saved]);
            g_assert_cmpstr(fixture.last_id, ==, "17");
            g_assert_cmpuint(fixture.last_kind, ==, kind);
        }
    }
    g_assert_true(geezer_service_set_favourite(service,
        "/track/12345678901234567890123456789012", TRUE, NULL, &error));
    g_assert_cmpstr(fixture.last_id, ==, "12345678901234567890123456789012");
    g_assert_cmpuint(fixture.writes, ==, 7);
    for (guint i = 0; i < G_N_ELEMENTS(fixture.reads); ++i) g_assert_cmpuint(fixture.reads[i], ==, 0);
    g_assert_cmpuint(fixture.common.authentications, ==, 1);
    clear_favourite_fixture(&fixture, service);
}

static void test_favourite_write_readback(void)
{
    FavouriteFixture fixture = {.apply_write = TRUE, .write_reply = "{\"results\":{}}"};
    GeezerService *service = new_favourite_fixture(&fixture, NULL);
    const gchar *paths[] = {"/track/17", "/album/17", "/artist/17"};
    GError *error = NULL;
    for (guint kind = 0; kind < G_N_ELEMENTS(paths); ++kind) {
        g_assert_true(geezer_service_set_favourite(service, paths[kind], TRUE, NULL, &error));
        g_assert_no_error(error);
        g_assert_true(geezer_service_set_favourite(service, paths[kind], FALSE, NULL, &error));
        g_assert_no_error(error);
        g_assert_cmpuint(fixture.reads[kind], ==, 2);
        for (guint later = kind + 1; later < G_N_ELEMENTS(paths); ++later)
            g_assert_cmpuint(fixture.reads[later], ==, 0);
    }
    /* false/0 can acknowledge an idempotent change; membership decides. */
    fixture.write_reply = "{\"results\":false}";
    g_assert_true(geezer_service_set_favourite(service, "/track/17", TRUE, NULL, &error));
    fixture.apply_write = FALSE;
    g_assert_true(geezer_service_set_favourite(service, "/track/17", TRUE, NULL, &error));
    fixture.write_reply = "{\"results\":0}";
    g_assert_false(geezer_service_set_favourite(service, "/track/17", FALSE, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_clear_error(&error);
    g_assert_cmpuint(fixture.writes, ==, 9); /* No mutation was retried. */
    clear_favourite_fixture(&fixture, service);

    fixture = (FavouriteFixture){.apply_write = TRUE, .totals = {103, 0, 0},
        .write_reply = "{\"results\":{\"changed\":1}}"};
    service = new_favourite_fixture(&fixture, NULL);
    g_assert_true(geezer_service_set_favourite(service, "/track/17", TRUE, NULL, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(fixture.reads[0], ==, 2); /* Confirmation follows all pages. */
    g_assert_cmpuint(fixture.writes, ==, 1);
    clear_favourite_fixture(&fixture, service);
}

static void test_favourite_short_page(void)
{
    /* The unacknowledged removal left track 17 on the second page. */
    const struct { const gchar *first, *second; guint reads; } cases[] = {
        {"{\"has_more\":true}", "{\"has_more\":false}", 2},
        {"{\"next\":2}", "{\"next\":null}", 2},
        {"{\"total\":3}", "{}", 2},
        {"{\"total\":2,\"has_more\":true}", NULL, 1},
        {"{\"total\":2,\"TOTAL\":3}", NULL, 1},
        {"{\"total\":2,\"total\":3}", NULL, 1}
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        FavouriteFixture fixture = {.totals = {2}, .saved = {TRUE}, .saved_ids = {g_strdup("17")},
            .short_first = TRUE, .paging = {cases[i].first, cases[i].second}, .write_reply = "{\"results\":false}"};
        GeezerService *service = new_favourite_fixture(&fixture, NULL);
        g_autoptr(GError) error = NULL;
        g_assert_false(geezer_service_set_favourite(service, "/track/17", FALSE, NULL, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        g_assert_cmpuint(fixture.writes, ==, 1);
        g_assert_cmpuint(fixture.reads[0], ==, cases[i].reads);
        g_assert_cmpuint(fixture.last_offsets[0], ==, cases[i].reads == 2 ? 2 : 0);
        clear_favourite_fixture(&fixture, service);
    }
}

static void test_favourite_promised_page(void)
{
    const char *paths[] = {"/track/17", "/album/17", "/artist/17"};
    const char *more[] = {"{\"has_more\":true}", "{\"next\":2}", "{\"next\":\"more\"}"};
    for (guint kind = 0; kind < G_N_ELEMENTS(paths); ++kind) {
        for (guint i = 0; i < G_N_ELEMENTS(more); ++i) {
            FavouriteFixture f = {.short_first = TRUE, .incomplete_page = TRUE, .paging = {more[i], "{}"},
                                  .write_reply = "{\"results\":false}"};
            f.totals[kind] = 2;
            f.saved[kind] = TRUE;
            f.saved_ids[kind] = g_strdup("17");
            GeezerService *service = new_favourite_fixture(&f, NULL);
            g_autoptr(GError) error = NULL;
            g_assert_false(geezer_service_set_favourite(service, paths[kind], FALSE, NULL, &error));
            g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
            g_assert_true(f.saved[kind]);
            g_assert_cmpuint(f.writes, ==, 1);
            g_assert_cmpuint(f.reads[kind], ==, 2);
            g_assert_cmpuint(f.last_offsets[kind], ==, 2);
            g_assert_cmpuint(f.reads[0] + f.reads[1] + f.reads[2], ==, 2);
            clear_favourite_fixture(&f, service);
        }
        /* No earlier category can escape as a partial snapshot. */
        FavouriteFixture f = {.totals = {2, 2, 2}, .incomplete_page = TRUE, .paging_kind = kind + 1,
                              .paging = {"{\"has_more\":true}", "{\"next\":null}"}};
        assert_favourites_failed(&f, G_IO_ERROR_FAILED);
        g_assert_cmpuint(f.reads[kind], ==, 2);
        g_assert_cmpuint(f.reads[0] + f.reads[1] + f.reads[2], ==, kind + 2);

        /* A full unmarked page, in contrast, warrants a speculative read. */
        f = (FavouriteFixture){.omit_total = TRUE, .write_reply = "{\"results\":false}"};
        f.totals[kind] = 100;
        GeezerService *service = new_favourite_fixture(&f, NULL);
        g_assert_true(geezer_service_set_favourite(service, paths[kind], FALSE, NULL, NULL));
        g_assert_cmpuint(f.writes, ==, 1);
        g_assert_cmpuint(f.reads[kind], ==, 2);
        clear_favourite_fixture(&f, service);
    }
}

static void test_favourite_profile_owner(void)
{
    const char *paths[] = {"/album/17", "/artist/17"};
    const char *tabs[] = {"/albums", "/artists"};
    const char *profiles[] = {"{\"USER_ID\":43}", "{\"id\":43}", "{\"USER_ID\":42,\"id\":43}",
        "{\"USER_ID\":42,\"USER_ID\":42}", "{\"id\":null}", "null", "{\"USER_ID\":42,\"id\":\"42\"}"};
    for (guint i = 0; i < G_N_ELEMENTS(paths); ++i) {
        for (guint j = 0; j < G_N_ELEMENTS(profiles); ++j) {
            gboolean matches = j + 1 == G_N_ELEMENTS(profiles);
            FavouriteFixture f = {.invalid_kind = i + 2, .profile_data = profiles[j], .write_reply = "{\"results\":{}}"};
            GeezerService *s = new_favourite_fixture(&f, NULL);
            g_assert_cmpint(geezer_service_set_favourite(s, paths[i], FALSE, NULL, NULL), ==, matches);
            g_assert_cmpuint(f.writes, ==, 1);
            g_assert_cmpuint(f.reads[i + 1], ==, 1);
            g_autoptr(GHashTable) snapshot = geezer_service_favourites(s, NULL);
            g_assert_cmpint(snapshot != NULL, ==, matches);
            GeezerListing listing = {0};
            g_assert_cmpint(geezer_service_browse(s, tabs[i], 0, 100, &listing, NULL), ==, matches);
            geezer_listing_clear(&listing);
            clear_favourite_fixture(&f, s);
        }
    }
}

static void test_favourite_membership_aliases(void)
{
    const char *keys[] = {"SNG_ID", "ALB_ID", "ART_ID"};
    const char *paths[] = {"/track/17", "/album/17", "/artist/17"};
    for (guint kind = 0; kind < G_N_ELEMENTS(paths); ++kind) {
        const char *key = keys[kind];
        g_autofree char *conflict = g_strdup_printf("{\"%s\":19,\"id\":17}", key);
        g_autofree char *duplicate = g_strdup_printf("{\"%s\":19,\"%s\":17}", key, key);
        g_autofree char *invalid = g_strdup_printf("{\"%s\":19,\"id\":null}", key);
        g_autofree char *rounded = g_strdup_printf("{\"%s\":19.0000000000000001}", key);
        const char *bad[] = {conflict, duplicate, invalid, rounded, "{\"id\":19,\"id\":17}"};
        for (guint i = 0; i < G_N_ELEMENTS(bad); ++i) {
            FavouriteFixture f = {.invalid_kind = kind + 1, .invalid_entry = bad[i], .write_reply = "{\"results\":false}"};
            f.totals[kind] = 1;
            GeezerService *service = new_favourite_fixture(&f, NULL);
            g_assert_false(geezer_service_set_favourite(service, paths[kind], FALSE, NULL, NULL));
            g_assert_cmpuint(f.writes, ==, 1);
            g_assert_cmpuint(f.reads[kind], ==, 1);
            g_assert_null(geezer_service_favourites(service, NULL));
            clear_favourite_fixture(&f, service);
        }
        g_autofree char *both = g_strdup_printf("{\"id\":17,\"%s\":\"00017\"}", key);
        const char *valid[] = {both, "{\"id\":\"0017\"}"};
        for (guint i = 0; i < G_N_ELEMENTS(valid); ++i) {
            FavouriteFixture f = {.invalid_kind = kind + 1, .invalid_entry = valid[i], .write_reply = "{\"results\":false}"};
            f.totals[kind] = 1;
            GeezerService *service = new_favourite_fixture(&f, NULL);
            g_assert_true(geezer_service_set_favourite(service, paths[kind], TRUE, NULL, NULL));
            g_assert_cmpuint(f.writes, ==, 1);
            g_assert_cmpuint(f.reads[kind], ==, 1);
            clear_favourite_fixture(&f, service);
        }
    }
}

static void test_favourite_write_errors(void)
{
    const gchar *replies[] = {"not-json", "{}", "{\"results\":null}",
        "{\"error\":{\"rejected\":\"private-CANARY\"},\"results\":true}",
        "{\"error\":1,\"results\":true}",
        "{\"error\":[],\"error\":[\"private-CANARY\"],\"results\":true}",
        "{\"error\":[1],\"error\":[],\"results\":true}",
        "{\"error\":[],\"error\":{},\"results\":true}",
        "{\"results\":true,\"results\":false}", "{\"results\":false,\"results\":true}",
        "{\"results\":true,\"res\\u0075lts\":true}", "{\"results\\u0000x\":true}",
        "{\"error\":\"\\u0000private-CANARY\",\"results\":true}", "{\"error\":null,\"results\":true}"};
    for (guint i = 0; i < G_N_ELEMENTS(replies); ++i) {
        FavouriteFixture fixture = {.write_reply = replies[i]};
        GeezerService *service = new_favourite_fixture(&fixture, NULL);
        GError *error = NULL;
        g_assert_false(geezer_service_set_favourite(service, "/track/17", TRUE, NULL, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        g_assert_null(strstr(error->message, "CANARY"));
        g_assert_null(strstr(error->message, token));
        g_clear_error(&error);
        g_assert_cmpuint(fixture.writes, ==, 1);
        g_assert_cmpuint(fixture.reads[0], ==, 0);
        clear_favourite_fixture(&fixture, service);
    }
    FavouriteFixture fixture = {.transport_failure = TRUE, .apply_write = TRUE};
    GeezerService *service = new_favourite_fixture(&fixture, NULL);
    GError *error = NULL;
    g_assert_false(geezer_service_set_favourite(service, "/album/17", TRUE, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_clear_error(&error);
    g_assert_true(fixture.saved[1]); /* Remote effect despite a lost response. */
    g_assert_cmpuint(fixture.writes, ==, 1);
    g_assert_cmpuint(fixture.reads[1], ==, 0);
    clear_favourite_fixture(&fixture, service);

    fixture = (FavouriteFixture){.apply_write = TRUE, .write_reply = "{\"results\":{}}",
                                 .reject_kind = 1};
    service = new_favourite_fixture(&fixture, NULL);
    g_assert_false(geezer_service_set_favourite(service, "/track/17", TRUE, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_assert_null(strstr(error->message, "CANARY"));
    g_clear_error(&error);
    g_assert_true(fixture.saved[0]);
    g_assert_cmpuint(fixture.writes, ==, 1);
    g_assert_cmpuint(fixture.reads[0], ==, 1);
    clear_favourite_fixture(&fixture, service);

    fixture = (FavouriteFixture){.common = {.reject_auth = TRUE}};
    service = new_favourite_fixture(&fixture, NULL);
    g_assert_false(geezer_service_set_favourite(service, "/artist/17", TRUE, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_clear_error(&error);
    g_assert_cmpuint(fixture.writes, ==, 0);
    clear_favourite_fixture(&fixture, service);

    GCancellable *cancel = g_cancellable_new();
    fixture = (FavouriteFixture){.cancel_write = cancel, .apply_write = TRUE};
    service = new_favourite_fixture(&fixture, cancel);
    g_assert_false(geezer_service_set_favourite(service, "/track/17", TRUE, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_clear_error(&error);
    g_assert_cmpuint(fixture.writes, ==, 1);
    g_assert_true(fixture.saved[0]);
    clear_favourite_fixture(&fixture, service);
    fixture = (FavouriteFixture){0};
    service = new_favourite_fixture(&fixture, cancel);
    g_assert_false(geezer_service_set_favourite(service, "/track/17", TRUE, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_clear_error(&error);
    g_assert_cmpuint(fixture.common.calls, ==, 0);
    g_assert_cmpuint(fixture.writes, ==, 0);
    clear_favourite_fixture(&fixture, service);
    g_cancellable_reset(cancel);
    fixture = (FavouriteFixture){.cancel_read = cancel, .apply_write = TRUE,
                                 .write_reply = "{\"results\":{}}"};
    service = new_favourite_fixture(&fixture, cancel);
    g_assert_false(geezer_service_set_favourite(service, "/artist/17", TRUE, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_clear_error(&error);
    g_assert_cmpuint(fixture.writes, ==, 1);
    g_assert_cmpuint(fixture.reads[2], ==, 1);
    g_assert_true(fixture.saved[2]);
    clear_favourite_fixture(&fixture, service);
    g_object_unref(cancel);
}

typedef struct {
    Fixture common;
    guint writes;
    const gchar *reply;
    const gchar *auth_method, *auth_reply;
    gchar *body;
    gboolean transport_failure;
    GCancellable *cancel_write;
} ListenFixture;

static int listen_transport(void *userdata, const char *url, const char *json,
    const char *cookie, unsigned char **out, size_t *length, char *error, size_t error_size)
{
    ListenFixture *fixture = userdata;
    if (fixture->auth_method && strstr(url, fixture->auth_method)) {
        ++fixture->common.calls;
        *out = (unsigned char *)g_strdup(fixture->auth_reply);
        *length = strlen((const gchar *)*out);
        return 0;
    }
    if (!strstr(url, "method=log.listen&"))
        return fixture_transport(&fixture->common, url, json, cookie, out, length, error, error_size);
    ++fixture->writes;
    g_assert_nonnull(cookie);
    g_assert_nonnull(strstr(cookie, token));
    g_assert_nonnull(strstr(cookie, "sid=synthetic-session"));
    g_assert_nonnull(strstr(url, "api_token=synthetic-api-token"));
    g_assert_nonnull(json);
    g_assert_null(strstr(json, token));
    g_assert_null(strstr(json, "synthetic-session"));
    g_assert_null(strstr(json, "synthetic-api-token"));
    g_assert_null(strstr(json, "license_token"));
    g_assert_null(strstr(json, "https://"));
    g_free(fixture->body); fixture->body = g_strdup(json);
    if (fixture->cancel_write) g_cancellable_cancel(fixture->cancel_write);
    if (fixture->transport_failure) {
        g_snprintf(error, error_size, "Synthetic transport failure");
        return -1;
    }
    *out = (unsigned char *)g_strdup(fixture->reply ? fixture->reply :
                                    "{\"error\":[],\"results\":{}}");
    *length = strlen((const gchar *)*out);
    return 0;
}

static GeezerService *new_listen_fixture(ListenFixture *fixture, GCancellable *cancel)
{
    GeezerService *service = new_fixture(&fixture->common, cancel);
    geezer_service_test_set_transport(service, listen_transport, fixture);
    return service;
}

static void clear_listen_fixture(ListenFixture *fixture, GeezerService *service)
{
    geezer_service_free(service);
    g_free(fixture->body);
}

static GeezerListenReport listen_report_fixture(void)
{
    return (GeezerListenReport){
        .track_id = "12345678901234567890123456789012", .format = "MP3_128",
        .stream_id = "01a2426f-4256-7a2c-949d-15cec4f6833f",
        .started_at = 1700000000, .listened_seconds = 63, .pauses = 3, .seeks = 2
    };
}

static void assert_listen_number(const cJSON *object, const gchar *key, gint64 value)
{
    const cJSON *field = cJSON_GetObjectItemCaseSensitive(object, key);
    g_assert_true(cJSON_IsNumber(field));
    g_assert_cmpfloat(field->valuedouble, ==, (double)value);
}

static void assert_listen_string(const cJSON *object, const gchar *key, const gchar *value)
{
    const cJSON *field = cJSON_GetObjectItemCaseSensitive(object, key);
    g_assert_true(cJSON_IsString(field));
    g_assert_cmpstr(field->valuestring, ==, value);
}

static gboolean observe_write_option(gpointer userdata, CURLoption option, long value)
{
    Fixture *f = userdata; /* All four transports embed Fixture first. */
    if (option == CURLOPT_FRESH_CONNECT) {
        g_assert_cmpint(value, ==, 1L);
        ++f->fresh_connect;
    } else {
        g_assert_cmpint(option, ==, CURLOPT_HTTP_VERSION);
        g_assert_cmpint(value, ==, CURL_HTTP_VERSION_1_1);
        ++f->http11;
    }
    return option != f->reject_option;
}

static void test_single_attempt_writes(void)
{
    const CURLoption failures[] = {0, CURLOPT_FRESH_CONNECT, CURLOPT_HTTP_VERSION};
    for (guint i = 0; i < G_N_ELEMENTS(failures); ++i) {
        gboolean sent = !failures[i];
        FavouriteFixture fav = {.common.reject_option = failures[i], .apply_write = TRUE, .write_reply = "{\"results\":false}"};
        GeezerService *s = new_favourite_fixture(&fav, NULL);
        geezer_service_test_write_options(s, observe_write_option);
        gboolean dispatched = !sent;
        g_assert_cmpint(geezer_service_set_favourite(s, "/track/17", TRUE, &dispatched, NULL), ==, sent);
        g_assert_cmpint(dispatched, ==, sent);
        g_assert_cmpuint(fav.common.authentications, ==, 1);
        g_assert_cmpuint(fav.writes, ==, sent);
        g_assert_cmpuint(fav.reads[0], ==, sent); /* POST readback must not inherit the write policy. */
        g_assert_cmpuint(fav.common.fresh_connect, ==, 1);
        g_assert_cmpuint(fav.common.http11, ==, failures[i] != CURLOPT_FRESH_CONNECT);
        clear_favourite_fixture(&fav, s);

        ListenFixture listen = {.common.reject_option = failures[i]};
        GeezerListenReport report = listen_report_fixture();
        s = new_listen_fixture(&listen, NULL);
        geezer_service_test_write_options(s, observe_write_option);
        g_assert_cmpint(geezer_service_announce_listen(s, report.track_id, NULL), ==, sent);
        g_assert_cmpint(geezer_service_report_listen(s, &report, NULL), ==, sent);
        g_assert_cmpuint(listen.writes, ==, sent ? 2 : 0);
        g_assert_cmpuint(listen.common.authentications, ==, 1);
        g_assert_cmpuint(listen.common.fresh_connect, ==, 2);
        g_assert_cmpuint(listen.common.http11, ==, failures[i] == CURLOPT_FRESH_CONNECT ? 0 : 2);
        clear_listen_fixture(&listen, s);

        EditFixture edit = {.common.reject_option = failures[i]};
        s = edit_service(&edit, NULL);
        geezer_service_test_write_options(s, observe_write_option);
        dispatched = !sent;
        g_assert_cmpint(geezer_service_edit_playlist_track(s, "42", "/playlist/81", "/track/" EDIT_ID,
                                                          TRUE, &dispatched, NULL), ==, sent);
        g_assert_cmpint(g_atomic_int_get(&dispatched), ==, sent);
        g_assert_cmpuint(edit.headers, ==, 1);
        g_assert_cmpuint(edit.adds, ==, sent);
        g_assert_cmpuint(edit.common.fresh_connect, ==, 1);
        g_assert_cmpuint(edit.common.http11, ==, failures[i] != CURLOPT_FRESH_CONNECT);
        geezer_service_free(s);

        g_autoptr(GPtrArray) ids = queue_playlist_ids();
        EditFixture queue = queue_create;
        queue.common.reject_option = failures[i];
        s = edit_service(&queue, NULL);
        geezer_service_test_write_options(s, observe_write_option);
        dispatched = !sent;
        gboolean verified = !sent;
        g_autofree char *id = create_queue_playlist(s, ids, &dispatched, &verified, NULL);
        g_assert_cmpstr(id, ==, sent ? "81" : NULL);
        g_assert_cmpint(g_atomic_int_get(&dispatched), ==, sent);
        g_assert_cmpint(verified, ==, sent);
        g_assert_cmpuint(queue.manages, ==, sent);
        g_assert_cmpuint(queue.headers, ==, sent);
        g_assert_cmpuint(queue.common.fresh_connect, ==, 1);
        g_assert_cmpuint(queue.common.http11, ==, failures[i] != CURLOPT_FRESH_CONNECT);
        geezer_service_free(s);

        const PrivacyStep steps[] = {{NULL, PUBLIC_PROFILE}, {SET_SOCIAL("0"), PRIVACY_ACK}, {NULL, PRIVATE_PROFILE}};
        PrivacyFixture privacy = {.common.reject_option = failures[i], .steps = steps, .length = G_N_ELEMENTS(steps)};
        s = privacy_service(&privacy);
        geezer_service_test_write_options(s, observe_write_option);
        gboolean state, editable;
        g_assert_cmpint(geezer_service_profile_privacy(s, "42", 1, &state, &editable, NULL), ==, sent);
        g_assert_cmpuint(privacy.seen, ==, sent ? 3 : 1);
        g_assert_cmpuint(privacy.common.fresh_connect, ==, 1);
        g_assert_cmpuint(privacy.common.http11, ==, failures[i] != CURLOPT_FRESH_CONNECT);
        geezer_service_free(s);
    }
}

static void test_listen_payloads(void)
{
    ListenFixture fixture = {0};
    GeezerService *service = new_listen_fixture(&fixture, NULL);
    GError *error = NULL;
    GeezerListenReport report = listen_report_fixture();
    g_assert_true(geezer_service_announce_listen(service, report.track_id, &error));
    g_assert_no_error(error);
    cJSON *body = geezer_json_parse(fixture.body);
    g_assert_true(cJSON_IsObject(body));
    g_assert_cmpint(cJSON_GetArraySize(body), ==, 1);
    const cJSON *next = cJSON_GetObjectItemCaseSensitive(body, "next_media");
    const cJSON *media = cJSON_GetObjectItemCaseSensitive(next, "media");
    assert_listen_string(media, "id", report.track_id);
    assert_listen_string(media, "type", "song");
    cJSON_Delete(body);
    const gchar *formats[] = {"MP3_128", "MP3_320", "FLAC"};
    for (guint i = 0; i < G_N_ELEMENTS(formats); ++i) {
        for (guint mode = 0; mode < 2; ++mode) {
            report.format = formats[i];
            report.skipped = report.shuffled = report.in_mix = mode;
            report.listened_seconds = mode ? 63 : 0;
            g_assert_true(geezer_service_report_listen(service, &report, &error));
            g_assert_no_error(error);
            body = geezer_json_parse(fixture.body);
            g_assert_true(cJSON_IsObject(body));
            g_assert_cmpint(cJSON_GetArraySize(body), ==, 1);
            const cJSON *params = cJSON_GetObjectItemCaseSensitive(body, "params");
            assert_listen_number(params, "type", mode);
            assert_listen_number(params, "lt", report.listened_seconds);
            assert_listen_number(params, "timestamp", report.started_at);
            assert_listen_number(params, "ts_listen", report.started_at);
            const cJSON *stat = cJSON_GetObjectItemCaseSensitive(params, "stat");
            assert_listen_number(stat, "pause", 3);
            assert_listen_number(stat, "seek", 2);
            assert_listen_number(stat, "sync", 0);
            if (mode) g_assert_true(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(stat, "next")));
            else g_assert_null(cJSON_GetObjectItemCaseSensitive(stat, "next"));
            media = cJSON_GetObjectItemCaseSensitive(params, "media");
            assert_listen_string(media, "id", report.track_id);
            assert_listen_string(media, "format", report.format);
            assert_listen_string(media, "type", "song");
            g_assert_cmpint(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(params, "is_shuffle")), ==, mode);
            assert_listen_string(params, "stream_id", report.stream_id);
            const cJSON *dev = cJSON_GetObjectItemCaseSensitive(params, "dev");
            assert_listen_number(dev, "t", 0);
            const cJSON *version = cJSON_GetObjectItemCaseSensitive(dev, "v");
            g_assert_true(cJSON_IsString(version));
            g_assert_true(version->valuestring && *version->valuestring);
            g_assert_true(cJSON_IsObject(cJSON_GetObjectItemCaseSensitive(params, "payload")));
            g_assert_true(cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(params, "ls")));
            cJSON_Delete(body);
        }
    }
    g_assert_cmpuint(fixture.common.authentications, ==, 1);
    g_assert_cmpuint(fixture.common.calls, ==, 2);
    g_assert_cmpuint(fixture.writes, ==, 7);
    clear_listen_fixture(&fixture, service);
}

static void test_listen_validation(void)
{
    const gchar *bad_ids[] = {NULL, "", "0", "0017", "-1", "+1", "1.5", "1e3",
        "/track/17", "https://www.deezer.com/track/17", "17\"", "17;", "17 ",
        "123456789012345678901234567890123"};
    ListenFixture fixture = {0};
    GeezerService *service = new_listen_fixture(&fixture, NULL);
    GError *error = NULL;
    g_assert_false(geezer_service_report_listen(service, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
    g_clear_error(&error);
    for (guint i = 0; i < G_N_ELEMENTS(bad_ids); ++i) {
        GeezerListenReport report = listen_report_fixture();
        report.track_id = bad_ids[i];
        g_assert_false(geezer_service_announce_listen(service, bad_ids[i], &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
        g_clear_error(&error);
        g_assert_false(geezer_service_report_listen(service, &report, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
        g_clear_error(&error);
    }
    for (guint i = 0; i < 10; ++i) {
        GeezerListenReport report = listen_report_fixture();
        switch (i) {
        case 0: report.format = NULL; break;
        case 1: report.format = "MP3"; break;
        case 2: report.format = "FLAC\""; break;
        case 3: report.stream_id = NULL; break;
        case 4: report.stream_id = "not-a-uuid"; break;
        case 5: report.started_at = 0; break;
        case 6: report.started_at = -1; break;
        case 7: report.started_at = 9007199254740992LL; break;
        case 8: report.listened_seconds = -1; break;
        case 9: report.listened_seconds = 86401; break;
        }
        g_assert_false(geezer_service_report_listen(service, &report, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
        g_clear_error(&error);
    }
    g_assert_cmpuint(fixture.common.calls, ==, 0);
    g_assert_cmpuint(fixture.writes, ==, 0);
    clear_listen_fixture(&fixture, service);
}

static void assert_listen_reply(const gchar *reply, gboolean announcement, const gchar *expected_error)
{
    ListenFixture fixture = {.reply = reply};
    GeezerService *service = new_listen_fixture(&fixture, NULL);
    GeezerListenReport report = listen_report_fixture();
    g_autoptr(GError) error = NULL;
    gboolean success = announcement ? geezer_service_announce_listen(service, report.track_id, &error) :
        geezer_service_report_listen(service, &report, &error);
    g_assert_cmpint(success, ==, expected_error == NULL);
    if (success) g_assert_no_error(error);
    else {
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        g_assert_cmpstr(error->message, ==, expected_error);
        g_assert_cmpuint(strlen(error->message), <, 512);
        g_assert_null(strstr(error->message, "CANARY"));
        g_assert_null(strstr(error->message, token));
        g_assert_null(strstr(error->message, "synthetic-session"));
        g_assert_null(strstr(error->message, "synthetic-api-token"));
        g_assert_null(strstr(error->message, "https://"));
        g_assert_null(strstr(error->message, "987654321"));
    }
    g_assert_cmpuint(fixture.common.authentications, ==, 1);
    g_assert_cmpuint(fixture.common.calls, ==, 2);
    g_assert_cmpuint(fixture.writes, ==, 1);
    clear_listen_fixture(&fixture, service);
}

static void test_listen_gateway_error_precedence(void)
{
    /* A result that would otherwise be recognized must never hide an
     * explicit gateway failure, including the newly observed shapes. */
    g_autofree gchar *secret = g_strdup_printf(
        "\"private-CANARY arl=%s; sid=synthetic-session; token=synthetic-api-token; "
        "https://audio.invalid/private-CANARY\"", token);
    g_autofree gchar *object_error = g_strdup_printf("{\"private-key-CANARY\":%s}", secret);
    g_autofree gchar *array_error = g_strdup_printf("[%s]", secret);
    const gchar *errors[] = {object_error, array_error, secret, "true", "987654321"};
    for (guint i = 0; i < G_N_ELEMENTS(errors); ++i) {
        for (guint start = 0; start < 2; ++start) {
            g_autofree gchar *reply = g_strdup_printf("{\"error\":%s,\"results\":%s}",
                                                       errors[i], start ? "false" : secret);
            assert_listen_reply(reply, start, "Deezer rejected the log.listen request");
        }
    }
}

static void test_listen_ambiguous_envelope(void)
{
    const char *ambiguous[] = {
        "{\"error\":[],\"error\":[\"private-CANARY\"],\"results\":true}",
        "{\"error\":[1],\"error\":[],\"results\":{}}",
        "{\"results\":true,\"results\":null}", "{\"results\":null,\"results\":true}",
        "{\"results\":false,\"results\":\"opaque\"}", "{\"results\":\"opaque\",\"results\":false}"
    };
    for (guint i = 0; i < G_N_ELEMENTS(ambiguous); ++i) {
        assert_listen_reply(ambiguous[i], TRUE, "Deezer returned an ambiguous log.listen response");
        assert_listen_reply(ambiguous[i], FALSE, "Deezer returned an ambiguous log.listen response");
    }
}

static void test_listen_response_shapes(void)
{
    g_autofree gchar *secret_string = g_strdup_printf(
        "\"private-CANARY arl=%s; sid=synthetic-session; token=synthetic-api-token; "
        "https://audio.invalid/private-CANARY\"", token);
    g_autofree gchar *secret_array = g_strdup_printf("[%s]", secret_string);
    g_autofree gchar *secret_object = g_strdup_printf("{\"private-key-CANARY\":%s}", secret_string);
    g_autofree gchar *string_result = g_strdup_printf("{\"results\":%s}", secret_string);
    g_autofree gchar *array_result = g_strdup_printf("{\"results\":%s}", secret_array);
    g_autofree gchar *object_result = g_strdup_printf("{\"results\":%s}", secret_object);
    g_autofree gchar *nested_result = g_strdup_printf(
        "{\"private-key-CANARY\":{\"results\":true},\"ignored\":%s}", secret_string);
    g_autofree gchar *object_error = g_strdup_printf("{\"error\":%s,\"results\":{}}", secret_object);
    g_autofree gchar *array_error = g_strdup_printf("{\"error\":%s,\"results\":true}", secret_array);
    g_autofree gchar *string_error = g_strdup_printf("{\"error\":%s,\"results\":true}", secret_string);
    const struct {
        const gchar *reply, *shape;
        gboolean announcement_accepted, report_accepted;
    } cases[] = {
        {"null", "response=null; error=missing; results=missing", FALSE, FALSE},
        {"true", "response=true; error=missing; results=missing", FALSE, FALSE},
        {"false", "response=false; error=missing; results=missing", FALSE, FALSE},
        {"987654321", "response=number; error=missing; results=missing", FALSE, FALSE},
        {"\"\"", "response=string-empty; error=missing; results=missing", FALSE, FALSE},
        {secret_string, "response=string-nonempty; error=missing; results=missing", FALSE, FALSE},
        {"[]", "response=array-empty; error=missing; results=missing", FALSE, FALSE},
        {secret_array, "response=array-nonempty; error=missing; results=missing", FALSE, FALSE},
        {"{}", "response=object-empty; error=missing; results=missing", FALSE, FALSE},
        {secret_object, "response=object-nonempty; error=missing; results=missing", FALSE, FALSE},
        {nested_result, "response=object-nonempty; error=missing; results=missing", FALSE, FALSE},
        {"[{\"results\":true}]", "response=array-nonempty; error=missing; results=missing", FALSE, FALSE},
        {"{\"results\":null}", "response=object-nonempty; error=missing; results=null", FALSE, FALSE},
        {"{\"results\\u0000x\":true}", "response=object-nonempty; error=missing; results=true", FALSE, FALSE},
        {"{\"results\":\"opaque\\u0000x\"}", "response=object-nonempty; error=missing; results=string-nonempty", FALSE, FALSE},
        {"{\"error\":null,\"results\":true}", "response=object-nonempty; error=null; results=true", FALSE, FALSE},
        /* A false result confirms only an announcement; an opaque nonempty string only a final report. */
        {"{\"error\":[],\"results\":false}", "response=object-nonempty; error=array-empty; results=false", TRUE, FALSE},
        {"{\"error\":[],\"results\":\"opaque-CANARY\"}", "response=object-nonempty; error=array-empty; results=string-nonempty", FALSE, TRUE},
        {"{\"results\":false}", "response=object-nonempty; error=missing; results=false", TRUE, FALSE},
        {"{\"results\":1}", "response=object-nonempty; error=missing; results=number", FALSE, FALSE},
        {"{\"results\":987654321}", "response=object-nonempty; error=missing; results=number", FALSE, FALSE},
        {"{\"results\":\"\"}", "response=object-nonempty; error=missing; results=string-empty", FALSE, FALSE},
        {"{\"results\":\"ok\"}", "response=object-nonempty; error=missing; results=string-nonempty", FALSE, TRUE},
        {"{\"results\":\"https://audio.invalid/private-CANARY\"}",
         "response=object-nonempty; error=missing; results=string-nonempty", FALSE, TRUE},
        {string_result, "response=object-nonempty; error=missing; results=string-nonempty", FALSE, TRUE},
        {"{\"results\":[]}", "response=object-nonempty; error=missing; results=array-empty", FALSE, FALSE},
        {array_result, "response=object-nonempty; error=missing; results=array-nonempty", FALSE, FALSE},
        {object_result, "response=object-nonempty; error=missing; results=object-nonempty", FALSE, FALSE},
        {"{\"results\":{\"success\":false}}", "response=object-nonempty; error=missing; results=object-nonempty", FALSE, FALSE},
        {"{\"results\":{\"success\":true}}", "response=object-nonempty; error=missing; results=object-nonempty", FALSE, FALSE},
        {"{\"error\":null}", "response=object-nonempty; error=null; results=missing", FALSE, FALSE},
        {"{\"error\":false,\"results\":null}", "response=object-nonempty; error=false; results=null", FALSE, FALSE},
        {"{\"error\":0,\"results\":[]}", "response=object-nonempty; error=number; results=array-empty", FALSE, FALSE},
        {"{\"error\":\"\",\"results\":[]}", "response=object-nonempty; error=string-empty; results=array-empty", FALSE, FALSE},
        {"{\"error\":[],\"results\":[]}", "response=object-nonempty; error=array-empty; results=array-empty", FALSE, FALSE},
        {"{\"error\":{},\"results\":[]}", "response=object-nonempty; error=object-empty; results=array-empty", FALSE, FALSE},
        /* Gateway rejections keep their existing error classification even
         * if a recognized result accompanies the rejected response. */
        {object_error, NULL, FALSE, FALSE},
        {array_error, NULL, FALSE, FALSE},
        {string_error, NULL, FALSE, FALSE},
        {"{\"results\":{},\"error\":[\"private-CANARY\"]}", NULL, FALSE, FALSE},
        {"{\"results\":{},\"error\":\"https://audio.invalid/private-CANARY\"}", NULL, FALSE, FALSE},
        {"{\"error\":true,\"results\":true}", NULL, FALSE, FALSE},
        {"{\"error\":1,\"results\":{}}", NULL, FALSE, FALSE}
    };
    for (guint start = 0; start < 2; ++start) {
        assert_listen_reply("{\"error\":[],\"results\":{}}", start, NULL);
        assert_listen_reply("{\"results\":true}", start, NULL);
        assert_listen_reply("not-json-private-CANARY", start, "server returned invalid JSON");
    }
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        g_autofree gchar *failure = cases[i].shape ? g_strdup_printf(
            "Deezer did not confirm the listening report; the account outcome is uncertain (%s)",
            cases[i].shape) : g_strdup("Deezer rejected the log.listen request");
        assert_listen_reply(cases[i].reply, TRUE, cases[i].announcement_accepted ? NULL : failure);
        assert_listen_reply(cases[i].reply, FALSE, cases[i].report_accepted ? NULL : failure);
    }
}

static void test_listen_authentication_diagnostics(void)
{
    /* Reporting diagnostics may log application-owned GErrors. Even a
     * failed authentication response must not echo its secrets or URLs. */
    g_autofree gchar *secrets = g_strdup_printf(
        "private-CANARY arl=%s; sid=synthetic-session; token=synthetic-api-token; "
        "https://audio.invalid/private-CANARY", token);
    g_autofree gchar *rejected = g_strdup_printf("{\"error\":{\"request\":\"%s\"}}", secrets);
    g_autofree gchar *malformed = g_strdup_printf("not-json %s", secrets);
    g_autofree gchar *missing_session = g_strdup_printf(
        "{\"results\":{\"SESSION\":{\"request\":\"%s\"}}}", secrets);
    g_autofree gchar *invalid_user = g_strdup_printf(
        "{\"results\":{\"checkForm\":\"%s\",\"USER\":{\"USER_ID\":\"0\",\"BLOG_NAME\":\"%s\"}}}",
        secrets, secrets);
    const struct {
        const gchar *method, *reply, *message;
        guint calls;
    } cases[] = {
        {"method=deezer.ping&", rejected, "Deezer rejected the deezer.ping request", 1},
        {"method=deezer.ping&", "{\"error\":[],\"error\":[1],\"results\":{\"SESSION\":\"synthetic-session\"}}",
         "Deezer returned an ambiguous deezer.ping response", 1},
        {"method=deezer.ping&", "{\"results\":{\"SESSION\":\"synthetic-session\"},\"results\":null}",
         "Deezer returned an ambiguous deezer.ping response", 1},
        {"method=deezer.ping&", malformed, "server returned invalid JSON", 1},
        {"method=deezer.ping&", missing_session, "deezer.ping did not return a session", 1},
        {"method=deezer.getUserData&", rejected, "Deezer rejected the deezer.getUserData request", 2},
        {"method=deezer.getUserData&", malformed, "server returned invalid JSON", 2},
        {"method=deezer.getUserData&", invalid_user,
         "Deezer rejected the ARL or returned an incomplete session", 2}
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        for (guint start = 0; start < 2; ++start) {
            ListenFixture fixture = {.auth_method = cases[i].method, .auth_reply = cases[i].reply};
            GeezerService *service = new_listen_fixture(&fixture, NULL);
            GeezerListenReport report = listen_report_fixture();
            GError *error = NULL;
            gboolean success = start ? geezer_service_announce_listen(service, report.track_id, &error) :
                geezer_service_report_listen(service, &report, &error);
            g_assert_false(success);
            g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
            g_assert_cmpstr(error->message, ==, cases[i].message);
            g_assert_cmpuint(strlen(error->message), <, 512);
            g_assert_null(strstr(error->message, "CANARY"));
            g_assert_null(strstr(error->message, token));
            g_assert_null(strstr(error->message, "synthetic-session"));
            g_assert_null(strstr(error->message, "synthetic-api-token"));
            g_assert_null(strstr(error->message, "https://"));
            g_clear_error(&error);
            g_assert_cmpuint(fixture.common.calls, ==, cases[i].calls);
            g_assert_cmpuint(fixture.writes, ==, 0);
            clear_listen_fixture(&fixture, service);
        }
    }
}

static void test_listen_failures_and_cancellation(void)
{
    GeezerListenReport report = listen_report_fixture();
    GError *error = NULL;
    ListenFixture fixture = {.transport_failure = TRUE};
    GeezerService *service = new_listen_fixture(&fixture, NULL);
    g_assert_false(geezer_service_report_listen(service, &report, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_clear_error(&error);
    g_assert_cmpuint(fixture.writes, ==, 1);
    clear_listen_fixture(&fixture, service);

    fixture = (ListenFixture){.common = {.reject_auth = TRUE}};
    service = new_listen_fixture(&fixture, NULL);
    g_assert_false(geezer_service_report_listen(service, &report, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_clear_error(&error);
    g_assert_cmpuint(fixture.writes, ==, 0);
    clear_listen_fixture(&fixture, service);

    GCancellable *cancel = g_cancellable_new();
    g_cancellable_cancel(cancel);
    fixture = (ListenFixture){0};
    service = new_listen_fixture(&fixture, cancel);
    g_assert_false(geezer_service_announce_listen(service, report.track_id, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_clear_error(&error);
    g_assert_cmpuint(fixture.common.calls, ==, 0);
    g_assert_cmpuint(fixture.writes, ==, 0);
    clear_listen_fixture(&fixture, service);

    g_cancellable_reset(cancel);
    fixture = (ListenFixture){.cancel_write = cancel};
    service = new_listen_fixture(&fixture, cancel);
    g_assert_false(geezer_service_report_listen(service, &report, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_clear_error(&error);
    g_assert_cmpuint(fixture.writes, ==, 1);
    clear_listen_fixture(&fixture, service);
    g_object_unref(cancel);
}

static void test_session_reuse(void)
{
    for (guint reuse = 0; reuse < 2; ++reuse) {
        Fixture fixture = {0};
        GeezerService *service = NULL;
        for (guint i = 0; i < 10; ++i) {
            GCancellable *cancel = g_cancellable_new();
            if (!service) service = new_fixture(&fixture, cancel);
            else g_assert_true(geezer_service_rebind(service, token, "MP3_128", "42", cancel));
            GeezerListing listing = {0};
            GError *error = NULL;
            g_assert_true(geezer_service_browse(service, "/search/track?q=reuse", 0, 8, &listing, &error));
            g_assert_no_error(error);
            g_assert_cmpuint(listing.length, ==, 3);
            geezer_listing_clear(&listing);
            if (reuse) {
                g_assert_true(geezer_service_rebind(service, token, "MP3_128", "42", NULL));
                /* Cancelling a completed request cannot poison the idle
                 * session after its explicit ownership handoff. */
                g_cancellable_cancel(cancel);
            } else {
                geezer_service_free(service);
                service = NULL;
            }
            g_object_unref(cancel);
        }
        g_assert_cmpuint(fixture.calls, ==, reuse ? 12 : 30);
        g_assert_cmpuint(fixture.authentications, ==, reuse ? 1 : 10);
        geezer_service_free(service);
        g_free(fixture.last_query);
    }
}

static void test_session_reuse_cancellation(void)
{
    for (guint when = 0; when < 3; ++when) {
        GCancellable *cancel = g_cancellable_new();
        Fixture fixture = {0};
        GeezerService *service = new_fixture(&fixture, cancel);
        if (when == 0) g_cancellable_cancel(cancel);
        if (when == 1) fixture.cancel_during_response = cancel;
        GeezerListing listing = {0};
        GError *error = NULL;
        gboolean ok = geezer_service_browse(service, "/search/track?q=cancel-reuse", 0, 8, &listing, &error);
        if (when == 2) {
            g_assert_true(ok);
            g_assert_no_error(error);
            g_cancellable_cancel(cancel);
        } else {
            g_assert_false(ok);
            g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
            g_clear_error(&error);
        }
        g_assert_false(geezer_service_rebind(service, token, "MP3_128", "42", NULL));
        geezer_listing_clear(&listing);
        geezer_service_free(service);
        g_free(fixture.last_query);
        g_object_unref(cancel);
    }
}

static void test_session_reuse_invalidations(void)
{
    for (guint failure = 0; failure < 5; ++failure) {
        Fixture fixture = {0};
        GeezerService *service = new_fixture(&fixture, NULL);
        GError *error = NULL;
        g_assert_true(geezer_service_authenticate(service, NULL, &error));
        g_assert_no_error(error);
        if (failure >= 3) {
            g_assert_false(geezer_service_rebind(service,
                failure == 3 ? "different-account" : token,
                failure == 4 ? "FLAC" : "MP3_128", "42", NULL));
        } else {
            fixture.api_error = failure == 0;
            fixture.invalid_json = failure == 1;
            fixture.header_error = failure == 2;
            GeezerListing listing = {0};
            gboolean ok = geezer_service_browse(service,
                failure == 2 ? "/album/88" : "/search/track?q=bad-session", 0, 8, &listing, &error);
            if (failure == 2) {
                /* Optional enrichment failure remains a successful page,
                 * but the failed session must not enter the idle cache. */
                g_assert_true(ok);
                g_assert_no_error(error);
            } else {
                g_assert_false(ok);
                g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
                g_clear_error(&error);
            }
            g_assert_false(geezer_service_rebind(service, token, "MP3_128", "42", NULL));
            geezer_listing_clear(&listing);
        }
        geezer_service_free(service);
        g_free(fixture.last_query);
    }
}

typedef struct {
    Fixture auth;
    const char *url, *reply, *expected_language;
    const char *featured_order, *after;
    guint first;
    const char *bearer, *language; /* Borrowed only through the immediately following dispatch. */
    gboolean headers_seen, check_language;
    GCancellable *cancel_reply;
    guint reads;
} ArtistReadFixture;

static void artist_read_headers(gpointer data, const char *bearer, const char *language)
{
    ArtistReadFixture *f = data;
    g_assert_false(f->headers_seen);
    f->headers_seen = TRUE;
    f->bearer = bearer;
    f->language = language;
}

static void assert_featured_request(ArtistReadFixture *f, const char *json)
{
    cJSON *body = geezer_json_parse(json);
    const cJSON *vars = cJSON_GetObjectItemCaseSensitive(body, "variables");
    const char *query = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(body, "query"));
    g_assert_nonnull(query);
    g_assert_nonnull(strstr(query, "artist(artistId:$artistId)"));
    const char *albums = strstr(query, "albums(");
    g_assert_nonnull(albums);
    const char *end = strchr(albums, ')');
    g_assert_nonnull(end);
    g_autofree char *args = g_strndup(albums, end - albums);
    const char *expected[] = {"types:$types", "subType:$subType", "mode:ALL", "roles:[FEATURED]",
                              "onlyCanonical:true", "order:$order", "first:$first", "after:$after"};
    for (guint i = 0; i < G_N_ELEMENTS(expected); ++i) g_assert_nonnull(strstr(args, expected[i]));
    g_assert_nonnull(strstr(end, "contributors(first:1,roles:[MAIN])"));
    const cJSON *types = cJSON_GetObjectItemCaseSensitive(vars, "types");
    g_assert_true(cJSON_IsArray(types));
    g_assert_cmpint(cJSON_GetArraySize(types), ==, 3);
    const char *kinds[] = {"ALBUM", "EP", "SINGLES"};
    for (int i = 0; i < 3; ++i) g_assert_cmpstr(cJSON_GetStringValue(cJSON_GetArrayItem(types, i)), ==, kinds[i]);
    g_assert_true(cJSON_IsNull(cJSON_GetObjectItemCaseSensitive(vars, "subType")));
    g_assert_cmpstr(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(vars, "artistId")), ==, "27");
    g_assert_cmpstr(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(vars, "order")), ==, f->featured_order);
    g_assert_cmpfloat(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(vars, "first")), ==, f->first);
    const cJSON *after = cJSON_GetObjectItemCaseSensitive(vars, "after");
    if (f->after) g_assert_cmpstr(cJSON_GetStringValue(after), ==, f->after);
    else g_assert_true(cJSON_IsNull(after));
    g_assert_null(strstr(json, token));
    g_assert_null(strstr(json, "header.fixture.signature"));
    cJSON_Delete(body);
}

static int artist_read_transport(void *data, const char *url, const char *json, const char *cookie,
                                 unsigned char **out, size_t *length, char *error, size_t error_size)
{
    ArtistReadFixture *f = data;
    gboolean pipe = !strcmp(url, catalogue_url);
    g_assert_true(f->headers_seen);
    f->headers_seen = FALSE;
    g_assert_null(cookie);
    g_assert_cmpstr(f->bearer, ==, pipe ? "header.fixture.signature" : NULL);
    if (!pipe || f->check_language) g_assert_cmpstr(f->language, ==, pipe ? f->expected_language : NULL);
    f->bearer = f->language = NULL;
    if (!strcmp(url, anonymous_auth_url)) {
        g_assert_cmpstr(f->url, ==, catalogue_url);
        return fixture_transport(&f->auth, url, json, cookie, out, length, error, error_size);
    }
    g_assert_cmpstr(url, ==, f->url);
    if (pipe && f->featured_order) assert_featured_request(f, json);
    else if (pipe) {
        cJSON *body = geezer_json_parse(json);
        g_assert_cmpint(cJSON_GetArraySize(body), ==, 2);
        const cJSON *vars = cJSON_GetObjectItemCaseSensitive(body, "variables");
        g_assert_cmpint(cJSON_GetArraySize(vars), ==, 1);
        g_assert_cmpstr(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(vars, "id")), ==, "27");
        g_assert_cmpstr(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(body, "query")), ==,
                        "query GeezerArtistBio($id:String!){artist(artistId:$id){id bio{full}}}");
        cJSON_Delete(body);
    } else g_assert_null(json);
    ++f->reads;
    if (f->cancel_reply) g_cancellable_cancel(f->cancel_reply);
    if (!f->reply) {
        g_strlcpy(error, "Synthetic read failure", error_size);
        return -1;
    }
    *out = (unsigned char *)g_strdup(f->reply);
    *length = strlen(f->reply);
    return 0;
}

static GeezerService *artist_read_service(ArtistReadFixture *f, GCancellable *cancel, gboolean signed_in)
{
    GeezerService *service = geezer_service_new(signed_in ? token : NULL, NULL, signed_in ? "42" : NULL, cancel);
    g_assert_nonnull(service);
    if (signed_in) {
        geezer_service_test_set_transport(service, fixture_transport, &f->auth);
        g_assert_true(geezer_service_authenticate(service, NULL, NULL));
        g_assert_cmpstr(geezer_service_account_id(service), ==, "42");
    }
    geezer_service_test_set_transport(service, artist_read_transport, f);
    geezer_service_test_observe_headers(service, artist_read_headers);
    return service;
}

static char *featured_reply(const guint *indices, guint start, guint count, gboolean more, const char *end)
{
    cJSON *edges, *root = discography_fixture_connection("27", more, end, &edges);
    for (guint j = start; j < start + count; ++j) {
        guint i = indices ? indices[j] : j;
        release_node(edges, 9000 + i, i == 2 ? "A single" : "Two editions", i % 2 ? NULL : "99",
                     i == 1 ? "2020-03-02" : "2015-03-02", i % 2 ? EP : SINGLE);
    }
    char *text = geezer_json_print(root);
    cJSON_Delete(root);
    return text;
}

static void test_artist_featured_pages(void)
{
    const struct { GeezerReleaseOrder order; const char *wire; guint indices[3]; } cases[] = {
        {GEEZER_RELEASE_ORDER_RANK, "RANK", {0, 1, 2}}, {GEEZER_RELEASE_ORDER_DATE, "RELEASE_DATE", {1, 2, 0}},
        {GEEZER_RELEASE_ORDER_ALPHA, "ALPHA", {2, 0, 1}}
    };
    ArtistReadFixture f = {.url = catalogue_url, .first = GEEZER_ARTIST_RELEASE_PAGE_SIZE};
    GeezerService *service = artist_read_service(&f, NULL, TRUE);
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        f.featured_order = cases[i].wire;
        f.after = NULL;
        g_autofree char *reply = featured_reply(cases[i].indices, 0, 2, TRUE, "page:+/2");
        f.reply = reply;
        GeezerListing first = {0}, last = {0};
        g_autoptr(GError) error = NULL;
        g_assert_true(geezer_service_artist_featured(service, "/artist/27", cases[i].order, NULL, &first, &error));
        g_assert_no_error(error);
        g_assert_true(first.has_more);
        g_assert_nonnull(first.release_cursor);
        g_assert_cmpint(first.release_order, ==, cases[i].order);
        g_assert_cmpuint(first.length, ==, 2);
        g_assert_null(first.releases);
        for (guint j = 0; j < 2; ++j) {
            guint index = cases[i].indices[j];
            g_autofree char *path = g_strdup_printf("/album/%u", 9000 + index);
            const GeezerEntry *entry = &first.entries[j];
            g_assert_cmpstr(entry->path, ==, path);
            g_assert_cmpstr(entry->play_path, ==, path);
            g_assert_cmpstr(entry->title, ==, index == 2 ? "A single" : "Two editions");
            g_assert_cmpstr(entry->release_date, ==, index == 1 ? "2020-03-02" : "2015-03-02");
            g_assert_cmpint(entry->release_kind, ==, index % 2 ? GEEZER_RELEASE_EP : GEEZER_RELEASE_SINGLE);
            g_assert_cmpstr(entry->subtitle, ==, index % 2 ? "" : "Fixture artist");
            g_assert_cmpstr(entry->artist_path, ==, index % 2 ? NULL : "/artist/99");
        }
        f.after = "page:+/2";
        g_autofree char *tail = featured_reply(cases[i].indices, 2, 1, FALSE, "last");
        f.reply = tail;
        g_assert_true(geezer_service_artist_featured(service, "/artist/27", cases[i].order, first.release_cursor, &last, &error));
        g_assert_no_error(error);
        g_assert_cmpuint(last.length, ==, 1);
        g_autofree char *last_path = g_strdup_printf("/album/%u", 9000 + cases[i].indices[2]);
        g_assert_cmpstr(last.entries[0].path, ==, last_path);
        g_assert_false(last.has_more);
        g_assert_null(last.release_cursor);
        g_assert_null(last.notice);
        geezer_listing_clear(&first);
        geezer_listing_clear(&last);
    }
    g_assert_cmpuint(f.reads, ==, 2 * G_N_ELEMENTS(cases));
    g_assert_cmpuint(f.auth.anonymous_requests, ==, f.reads);
    geezer_service_free(service);
}

#define FEATURED_PAGE(edges, info) "{\"data\":{\"artist\":{\"id\":\"27\",\"albums\":{\"edges\":[" edges "],\"pageInfo\":{" info "}}}}}"
#define FEATURED_NODE "{\"node\":{\"id\":\"903\"}}"
#define FEATURED_MORE "\"hasNextPage\":true,\"endCursor\":"

static void test_artist_featured_retry(void)
{
    ArtistReadFixture f = {.url = catalogue_url, .first = GEEZER_ARTIST_RELEASE_PAGE_SIZE, .featured_order = "RANK",
                           .reply = FEATURED_PAGE(FEATURED_NODE, FEATURED_MORE "\"a:b\"")};
    GeezerService *service = artist_read_service(&f, NULL, FALSE);
    GeezerListing prefix = {0}, page = {0};
    g_autoptr(GError) error = NULL;
    g_assert_true(geezer_service_artist_featured(service, "/artist/27", GEEZER_RELEASE_ORDER_RANK, NULL, &prefix, &error));
    g_assert_true(prefix.has_more);
    g_assert_nonnull(prefix.release_cursor);
    geezer_service_free(service);
    service = artist_read_service(&f, NULL, FALSE);
    const struct { const char *path, *cursor; GeezerReleaseOrder order; } invalid[] = {
        {"/artist/027", NULL, GEEZER_RELEASE_ORDER_RANK}, {"/artist/28", prefix.release_cursor, GEEZER_RELEASE_ORDER_RANK},
        {"/artist/27", prefix.release_cursor, GEEZER_RELEASE_ORDER_DATE}, {"/artist/27", NULL, GEEZER_RELEASE_ORDER_COUNT},
        {"/artist/27", "v1:27:RANK:0:1:1:a:b", GEEZER_RELEASE_ORDER_RANK}, {"/artist/27", "", GEEZER_RELEASE_ORDER_RANK},
                {"/artist/27", "featured1:27:RANK:10000:c", GEEZER_RELEASE_ORDER_RANK},
                {"/artist/27", "featured1:27:RANK:0:c", GEEZER_RELEASE_ORDER_RANK},
                {"/artist/27", "featured1:27:RANK:1:a\nb", GEEZER_RELEASE_ORDER_RANK}
    };
    for (guint i = 0; i < G_N_ELEMENTS(invalid); ++i) {
        g_assert_false(geezer_service_artist_featured(service, invalid[i].path, invalid[i].order, invalid[i].cursor, &page, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
        g_clear_error(&error);
    }
    g_assert_false(geezer_service_artist_releases(service, "/artist/27", 1, 1, GEEZER_RELEASE_ORDER_RANK,
                                                  prefix.release_cursor, &page, &error));
    g_clear_error(&error);
    g_assert_cmpuint(f.auth.anonymous_requests, ==, 1);
    g_assert_cmpuint(f.reads, ==, 1);
    f.after = "a:b";
    g_autofree char *oversize = featured_reply(NULL, 0, f.first + 1, FALSE, NULL);
    const char *bad[] = {NULL, "not-json", "{\"errors\":[{\"message\":\"private-CANARY\"}]}", oversize,
        FEATURED_PAGE("", FEATURED_MORE "\"next\""), FEATURED_PAGE(FEATURED_NODE, FEATURED_MORE "null"),
        FEATURED_PAGE(FEATURED_NODE, FEATURED_MORE "\"a:b\""), FEATURED_PAGE(FEATURED_NODE, FEATURED_MORE "\"a\\u0000b\""),
        FEATURED_PAGE(FEATURED_NODE, FEATURED_MORE "\"first\",\"endCursor\":\"second\""),
        FEATURED_PAGE(FEATURED_NODE ",{\"node\":{\"id\":\"x\"}}", FEATURED_MORE "\"next\"")};
    for (guint i = 0; i < G_N_ELEMENTS(bad); ++i) {
        f.reply = bad[i];
        g_assert_false(geezer_service_artist_featured(service, "/artist/27", GEEZER_RELEASE_ORDER_RANK,
                                                     prefix.release_cursor, &page, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        g_assert_null(strstr(error->message, "CANARY"));
        g_clear_error(&error);
        g_assert_cmpuint(page.length, ==, 0);
        g_assert_null(page.entries);
        g_assert_false(page.has_more);
        g_assert_null(page.release_cursor);
    }
    f.reply = FEATURED_PAGE("", "\"hasNextPage\":false,\"endCursor\":null");
    g_assert_true(geezer_service_artist_featured(service, "/artist/27", GEEZER_RELEASE_ORDER_RANK, prefix.release_cursor, &page, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(prefix.length, ==, 1);
    g_assert_cmpuint(page.length, ==, 0);
    g_assert_false(page.has_more);
    g_assert_null(page.release_cursor);
    g_assert_cmpuint(f.reads, ==, G_N_ELEMENTS(bad) + 2);
    geezer_listing_clear(&prefix);
    geezer_listing_clear(&page);
    geezer_service_free(service);
}

static void test_artist_featured_cancelled(void)
{
    for (guint stage = 0; stage < 2; ++stage) {
        g_autoptr(GCancellable) cancel = g_cancellable_new();
        ArtistReadFixture f = {.url = catalogue_url, .first = GEEZER_ARTIST_RELEASE_PAGE_SIZE, .featured_order = "RANK",
                               .reply = FEATURED_PAGE(FEATURED_NODE, FEATURED_MORE "\"next\"")};
        if (stage == 0) f.auth.cancel_anonymous_auth = cancel;
        else f.cancel_reply = cancel;
        GeezerService *service = artist_read_service(&f, cancel, FALSE);
        GeezerListing page = {0};
        g_autoptr(GError) error = NULL;
        g_assert_false(geezer_service_artist_featured(service, "/artist/27", GEEZER_RELEASE_ORDER_RANK, NULL, &page, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
        g_assert_null(page.entries);
        g_assert_null(page.release_cursor);
        g_assert_cmpuint(f.auth.anonymous_requests, ==, 1);
        g_assert_cmpuint(f.reads, ==, stage);
        geezer_service_free(service);
    }
}

static void test_artist_featured_limit(void)
{
    ArtistReadFixture f = {.url = catalogue_url, .featured_order = "ALPHA"};
    GeezerService *service = artist_read_service(&f, NULL, FALSE);
    g_autofree char *cursor = NULL;
    for (guint raw = 0; raw < GEEZER_ARTIST_RELEASE_LIMIT; ) {
        f.first = MIN(GEEZER_ARTIST_RELEASE_PAGE_SIZE, GEEZER_ARTIST_RELEASE_LIMIT - raw);
        guint n = raw ? f.first : 1; /* A short first page forces a reduced final request. */
        g_autofree char *after = g_strdup_printf("at:%u", raw);
        g_autofree char *next = g_strdup_printf("at:%u", raw + n);
        g_autofree char *reply = featured_reply(NULL, raw, n, TRUE, next);
        f.after = raw ? after : NULL;
        f.reply = reply;
        GeezerListing page = {0};
        g_autoptr(GError) error = NULL;
        g_assert_true(geezer_service_artist_featured(service, "/artist/27", GEEZER_RELEASE_ORDER_ALPHA, cursor, &page, &error));
        g_assert_no_error(error);
        g_assert_cmpuint(page.length, ==, n);
        raw += n;
        g_assert_cmpint(page.has_more, ==, raw < GEEZER_ARTIST_RELEASE_LIMIT);
        g_assert_cmpint(page.release_cursor != NULL, ==, page.has_more);
        g_assert_cmpstr(page.notice, ==, page.has_more ? NULL : GEEZER_ARTIST_RELEASE_LIMIT_NOTICE);
        g_free(cursor);
        cursor = g_steal_pointer(&page.release_cursor);
        geezer_listing_clear(&page);
    }
    geezer_service_free(service);
}

#define BIO_FULL(full) "{\"data\":{\"artist\":{\"id\":\"27\",\"bio\":{\"full\":" full "}}}}"
#define RELATED "https://api.deezer.com/artist/27/related?index="

static void test_artist_bio_text(void)
{
    /* Change LANGUAGE only inside the isolated fixture process, not LC_* in the service. */
    if (!g_test_subprocess()) {
        g_test_trap_subprocess(NULL, 5 * G_TIME_SPAN_SECOND, 0);
        g_test_trap_assert_passed();
        return;
    }
    ArtistReadFixture f = {.url = catalogue_url, .check_language = TRUE,
        .reply = BIO_FULL("\"<P> A &amp; B&nbsp;&lt;3 <a title='a > b'>today</a>.</P>"
                          "<p>Deuxi&#232;me<br>ligne &#x2014; fin.</p><!--omit-->"
                          "<script>not text</script><style>nor this</style><p>&copy; Cr&eacute;dit &amp;amp; Co.</p>\"")};
    GeezerService *service = artist_read_service(&f, NULL, TRUE);
    const char *const locales[][2] = {{"en_GB.UTF-8", "Accept-Language: en-GB"},
        {"fr_FR.UTF-8", "Accept-Language: fr-FR"}, {"C", NULL}};
    for (gsize i = 0; i < G_N_ELEMENTS(locales); ++i) {
        g_setenv("LANGUAGE", locales[i][0], TRUE);
        f.expected_language = locales[i][1];
        g_autofree gchar *text = NULL;
        g_autoptr(GError) error = NULL;
        g_assert_true(geezer_service_artist_bio(service, "/artist/27", &text, &error));
        g_assert_no_error(error);
        g_assert_cmpstr(text, ==, "A & B <3 today.\n\nDeuxième\nligne — fin.\n\n© Crédit &amp; Co.");
    }
    g_assert_cmpuint(f.auth.anonymous_requests, ==, G_N_ELEMENTS(locales));
    g_assert_cmpuint(f.reads, ==, G_N_ELEMENTS(locales));
    geezer_service_free(service);
}

static void test_artist_bio_fragments(void)
{
    const char *const cases[][2] = {
        {BIO_FULL("\"<p>One &Alpha;<p>Two <b>words\""), "One Α\n\nTwo words"},
        {BIO_FULL("\"First line.\\r\\n\\r\\n© Fixture credit\""), "First line.\n\n© Fixture credit"},
        {BIO_FULL("\"<!DOCTYPE html SYSTEM 'urn:fixture:unused'><p>Plain<img src='urn:fixture:unused'>"
                  "&lt;i&gt;\\u202e<script>hidden\""), "Plain<i>"},
        {BIO_FULL("\" \\n \\t\""), NULL}
    };
    ArtistReadFixture f = {.url = catalogue_url};
    GeezerService *service = artist_read_service(&f, NULL, FALSE);
    for (gsize i = 0; i < G_N_ELEMENTS(cases); ++i) {
        f.reply = cases[i][0];
        g_autofree gchar *text = NULL;
        g_autoptr(GError) error = NULL;
        g_assert_true(geezer_service_artist_bio(service, "/artist/27", &text, &error));
        g_assert_no_error(error);
        g_assert_cmpstr(text, ==, cases[i][1]);
    }
    g_autoptr(GString) deep = g_string_new("prefix");
    for (guint i = 0; i < 150; ++i) g_string_append(deep, "<div>");
    g_autofree char *reply = g_strdup_printf(BIO_FULL("\"%sdeep\""), deep->str);
    f.reply = reply;
    gchar *text = NULL;
    g_autoptr(GError) error = NULL;
    g_assert_false(geezer_service_artist_bio(service, "/artist/27", &text, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_assert_null(text);
    geezer_service_free(service);
}

static void test_artist_bio_absence_errors(void)
{
    const char *absent[] = {BIO_FULL("null"), BIO_FULL("\"\""), BIO_FULL("\" <p>&nbsp;</p> \""),
        BIO_FULL("\"Not provided\""), "{\"data\":{\"artist\":{\"id\":27}}}",
        "{\"data\":{\"artist\":{\"id\":\"27\",\"bio\":null}},"
        "\"errors\":[{\"path\":[\"artist\",\"bio\"],\"message\":\"Not provided\"}]}"};
    const char *bad[] = {NULL, "{", "{}", "{\"data\":{\"artist\":null}}", BIO_FULL("42"), BIO_FULL("\"\xff\""),
        "{\"data\":{\"artist\":{\"id\":\"28\",\"bio\":null}}}",
        "{\"data\":{\"artist\":{\"id\":\"27\",\"id\":\"28\"}}}",
        "{\"data\":{\"artist\":{\"id\":\"27\\u0000X\"}}}",
        "{\"data\":{\"artist\":{\"id\":\"27\",\"bio\":null}},\"errors\":[{\"message\":\"Not provided\"}]}",
        "{\"data\":{\"artist\":{\"id\":\"27\",\"bio\":null}},\"errors\":[{\"path\":[\"artist\",\"bio\"],\"message\":\"timeout\"}]}"};
    ArtistReadFixture f = {.url = catalogue_url};
    GeezerService *service = artist_read_service(&f, NULL, FALSE);
    gchar *text = NULL;
    for (gsize i = 0; i < G_N_ELEMENTS(absent); ++i) {
        f.reply = absent[i];
        g_autoptr(GError) error = NULL;
        g_assert_true(geezer_service_artist_bio(service, "/artist/27", &text, &error));
        g_assert_no_error(error);
        g_assert_null(text);
    }
    for (gsize i = 0; i < G_N_ELEMENTS(bad); ++i) {
        f.reply = bad[i];
        g_autoptr(GError) error = NULL;
        g_assert_false(geezer_service_artist_bio(service, "/artist/27", &text, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        g_assert_null(text);
    }
    g_autofree char *large = g_strnfill(65537, 'x');
    g_autofree char *reply = g_strdup_printf(BIO_FULL("\"%s\""), large);
    f.reply = reply;
    g_autoptr(GError) error = NULL;
    g_assert_false(geezer_service_artist_bio(service, "/artist/27", &text, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_assert_null(text);
    g_clear_error(&error);
    guint reads = f.reads;
    f.auth.anonymous_auth_json = "{\"jwt\":\"bad token\"}";
    g_assert_false(geezer_service_artist_bio(service, "/artist/27", &text, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_assert_null(text);
    g_assert_cmpuint(f.reads, ==, reads);
    geezer_service_free(service);
}

static void test_similar_artist_pages(void)
{
    ArtistReadFixture f = {.url = RELATED "0&limit=2", .reply = "{\"total\":3,\"data\":["
        "{\"name\":\"First\",\"id\":91,\"picture_medium\":\"https://cdn-images.dzcdn.net/images/artist/"
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa/provider.jpg?unretained\"},{\"id\":42,\"name\":\"Second\"}],"
        "\"next\":\"https://example.invalid/do-not-follow\"}"};
    GeezerService *service = artist_read_service(&f, NULL, TRUE);
    GeezerListing page = {0};
    GError *error = NULL;
    g_assert_true(geezer_service_similar_artists(service, "/artist/27", 0, 2, &page, &error));
    g_assert_no_error(error);
    g_assert_true(page.has_more);
    g_assert_cmpuint(page.length, ==, 2);
    g_assert_cmpint(page.entries[0].kind, ==, GEEZER_ENTITY_ARTIST);
    g_assert_cmpstr(page.entries[0].path, ==, "/artist/91");
    g_assert_cmpstr(page.entries[0].play_path, ==, "/artist/91/top");
    g_assert_cmpstr(page.entries[0].title, ==, "First");
    g_assert_cmpstr(page.entries[0].art_uri, ==, "https://e-cdn-images.dzcdn.net/images/artist/"
                    "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa/128x128-000000-80-0-0.jpg");
    g_assert_cmpstr(page.entries[1].path, ==, "/artist/42");
    geezer_listing_clear(&page);
    f.url = RELATED "2&limit=2";
    f.reply = "{\"total\":3,\"data\":[{\"id\":\"17\",\"name\":\"Last\",\"picture\":\"https://example.invalid/no\"}]}";
    g_assert_true(geezer_service_similar_artists(service, "/artist/27", 2, 2, &page, &error));
    g_assert_no_error(error);
    g_assert_false(page.has_more);
    g_assert_cmpuint(page.length, ==, 1);
    g_assert_cmpstr(page.entries[0].path, ==, "/artist/17");
    g_assert_cmpstr(page.entries[0].art_uri, ==, "");
    geezer_listing_clear(&page);
    f.url = RELATED "3&limit=2";
    f.reply = "{\"total\":3,\"data\":[]}";
    g_assert_true(geezer_service_similar_artists(service, "/artist/27", 3, 2, &page, &error));
    g_assert_no_error(error);
    g_assert_false(page.has_more);
    g_assert_cmpuint(page.length, ==, 0);
    geezer_listing_clear(&page);
    g_assert_cmpuint(f.reads, ==, 3);
    g_assert_cmpuint(f.auth.anonymous_requests, ==, 0);
    geezer_service_free(service);
}

static void test_related_artist_listing(void)
{
    ArtistReadFixture f = {.url = RELATED "50&limit=50", .reply = "{\"data\":[{\"id\":91,\"name\":\"Zulu\"},"
        "{\"id\":42,\"name\":\"Alpha\"}],\"next\":\"https://example.invalid/do-not-follow\"}"};
    GeezerService *service = artist_read_service(&f, NULL, TRUE);
    GeezerListing page = {0};
    g_assert_true(geezer_service_browse(service, "/artist/027/related", 50, 50, &page, NULL));
    g_assert_true(page.offset_pages && page.has_more);
    g_assert_false(page.playable);
    g_assert_cmpuint(page.page_length, ==, 2);
    g_assert_cmpuint(page.length, ==, 2);
    g_assert_cmpint(page.entries[0].kind, ==, GEEZER_ENTITY_ARTIST);
    g_assert_cmpstr(page.entries[0].title, ==, "Zulu");
    g_assert_cmpstr(page.entries[0].play_path, ==, "/artist/91/top");
    g_assert_cmpstr(page.entries[1].path, ==, "/artist/42");
    geezer_listing_clear(&page);
    f.url = RELATED "52&limit=50";
    f.reply = "{\"data\":[{\"id\":1,\"name\":\"Valid\"},{\"id\":2,\"name\":\" \"}]}";
    g_assert_false(geezer_service_browse(service, "/artist/27/related", 52, 50, &page, NULL));
    g_assert_null(page.entries);
    g_assert_cmpuint(page.length, ==, 0);
    g_assert_cmpuint(f.reads, ==, 2);
    geezer_service_free(service);
}

static void test_artist_read_invalid(void)
{
    ArtistReadFixture f = {.url = RELATED "0&limit=2"};
    GeezerService *service = artist_read_service(&f, NULL, FALSE);
    const char *paths[] = {NULL, "/artist/0", "/artist/027", "/album/27", "/artist/27/related", "/artist/27?q=x"};
    GeezerListing page = {0};
    gchar *text = NULL;
    for (gsize i = 0; i < G_N_ELEMENTS(paths); ++i) {
        g_autoptr(GError) error = NULL;
        g_assert_false(geezer_service_artist_bio(service, paths[i], &text, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
        g_clear_error(&error);
        g_assert_false(geezer_service_similar_artists(service, paths[i], 0, 2, &page, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
    }
    g_assert_false(geezer_service_similar_artists(service, "/artist/27", 0, 0, &page, NULL));
    g_assert_false(geezer_service_similar_artists(service, "/artist/27", 0, 101, &page, NULL));
    g_assert_false(geezer_service_similar_artists(service, "/artist/27", G_MAXSIZE, 2, &page, NULL));
    g_assert_cmpuint(f.reads + f.auth.calls, ==, 0);
    const char *bad[] = {NULL, "{}", "{\"error\":{\"code\":4},\"data\":[]}", "{\"total\":1,\"data\":[]}",
        "{\"data\":[{\"name\":\"ok\",\"id\":1},{\"name\":\"inexact\",\"id\":9.00000000000000001}]}",
        "{\"data\":[{\"id\":3,\"name\":\"Discard me\"},{\"id\":2,\"name\":\" \"}]}", "{\"data\":[{}, {}, {}]}"};
    for (gsize i = 0; i < G_N_ELEMENTS(bad); ++i) {
        g_autoptr(GError) error = NULL;
        f.reply = bad[i];
        g_assert_false(geezer_service_similar_artists(service, "/artist/27", 0, 2, &page, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        g_assert_cmpuint(page.length, ==, 0);
        g_assert_null(page.entries);
        g_assert_false(page.has_more);
    }
    geezer_service_free(service);
}

static void test_artist_reads_cancelled(void)
{
    for (guint stage = 0; stage < 3; ++stage) {
        g_autoptr(GCancellable) cancel = g_cancellable_new();
        ArtistReadFixture f = {.url = catalogue_url, .reply = BIO_FULL("\"Text\"")};
        GeezerService *service = artist_read_service(&f, cancel, FALSE);
        g_autoptr(GError) error = NULL;
        if (stage == 0) f.auth.cancel_anonymous_auth = cancel;
        else f.cancel_reply = cancel;
        if (stage == 2) {
            GeezerListing page = {0};
            f.url = RELATED "0&limit=1";
            f.reply = "{\"total\":2,\"data\":[{\"id\":1,\"name\":\"Discarded\"}]}";
            g_assert_false(geezer_service_similar_artists(service, "/artist/27", 0, 1, &page, &error));
            g_assert_null(page.entries);
            g_assert_false(page.has_more);
        } else {
            gchar *text = NULL;
            g_assert_false(geezer_service_artist_bio(service, "/artist/27", &text, &error));
            g_assert_null(text);
        }
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
        g_assert_cmpuint(f.reads, ==, stage == 0 ? 0 : 1);
        geezer_service_free(service);
    }
}

int main(int argc, char **argv)
{
    /* Match GTK's regional date settings before starting any worker threads. */
    setlocale(LC_CTYPE, "");
    setlocale(LC_TIME, "");
    g_test_init(&argc, &argv, NULL);
    g_assert_cmpint(curl_global_init(CURL_GLOBAL_DEFAULT), ==, CURLE_OK);
    g_test_add_func("/service/authentication", test_authentication);
    g_test_add_func("/service/identity/binding", test_listener_binding);
    g_test_add_func("/service/identity/anonymous", test_anonymous_without_verification);
    g_test_add_func("/service/identity/listener", test_listener_evidence);
    g_test_add_func("/service/identity/padded-listener", test_padded_listener);
    g_test_add_func("/service/identity/loved", test_loved_evidence);
    g_test_add_func("/service/artist-reads/bio-text", test_artist_bio_text);
    g_test_add_func("/service/artist-reads/bio-absence-errors", test_artist_bio_absence_errors);
    g_test_add_func("/service/artist-reads/bio-fragments", test_artist_bio_fragments);
    g_test_add_func("/service/artist-reads/similar-pages", test_similar_artist_pages);
    g_test_add_func("/service/artist-reads/related-listing", test_related_artist_listing);
    g_test_add_func("/service/artist-reads/invalid", test_artist_read_invalid);
    g_test_add_func("/service/artist-reads/cancelled", test_artist_reads_cancelled);
    g_test_add_func("/service/quality-limits", test_quality_limits);
    g_test_add_func("/service/request-allocation-failures", test_request_allocation_failures);
    g_test_add_func("/service/session-reuse", test_session_reuse);
    g_test_add_func("/service/session-reuse-cancellation", test_session_reuse_cancellation);
    g_test_add_func("/service/session-reuse-invalidations", test_session_reuse_invalidations);
    g_test_add_func("/service/profile-picture", test_profile_picture);
    g_test_add_func("/service/profile-privacy/roundtrip", test_profile_privacy_roundtrip);
    g_test_add_func("/service/profile-privacy/preflight", test_profile_privacy_preflight);
    g_test_add_func("/service/profile-privacy/read-only", test_profile_privacy_read_only);
    g_test_add_func("/service/profile-privacy/cached-account", test_profile_privacy_cached_account);
    g_test_add_func("/service/profile-privacy/unconfirmed", test_profile_privacy_unconfirmed);
    g_test_add_func("/service/profile-privacy/cancellation", test_profile_privacy_cancellation);
    g_test_add_func("/service/cover-identity", test_cover_identity);
    g_test_add_func("/service/search-and-metadata", test_search_and_metadata);
    g_test_add_func("/service/track-album-metadata", test_track_album_metadata);
    g_test_add_func("/service/track-list-identity", test_track_list_identity);
    g_test_add_func("/service/single-track/identity", test_single_track_identity);
    g_test_add_func("/service/single-track/resolve", test_single_track_resolve);
    g_test_add_func("/service/queue-track-batch", test_queue_track_batch);
    g_test_add_func("/service/album-track-identity", test_album_track_identity);
    g_test_add_func("/service/release-dates", test_release_dates);
    g_test_add_func("/service/saved-album-dates", test_saved_album_dates);
    g_test_add_func("/service/saved-album-date-results", test_saved_album_date_results);
    g_test_add_func("/service/saved-album-date-formats", test_saved_album_date_formats);
    g_test_add_func("/service/saved-album-date-failures", test_saved_album_date_failures);
    g_test_add_func("/service/saved-album-date-bounds", test_saved_album_date_bounds);
    g_test_add_data_func("/service/saved-complete-order", NULL, test_saved_buffer_order);
    g_test_add_data_func("/service/saved-unknown-order", "{}", test_saved_buffer_order);
    g_test_add_data_func("/service/saved-more-order", "{\"total\":60}", test_saved_buffer_order);
    g_test_add_func("/service/saved-ordinary-order", test_saved_ordinary_order);
    g_test_add_func("/service/saved-detached-enrichment", test_saved_detached_enrichment);
    g_test_add_func("/service/saved-pagination-evidence", test_saved_pagination_evidence);
    g_test_add_func("/service/saved-album-date-cancellation", test_saved_album_date_cancellation);
    g_test_add_func("/service/saved-album-date-deadline", test_saved_album_date_deadline);
    g_test_add_func("/service/mixed-search-overview", test_mixed_search_overview);
    g_test_add_func("/service/mixed-search-partial-failure", test_mixed_search_partial_failure);
    g_test_add_func("/service/mixed-search-cancellation", test_mixed_search_cancellation);
    g_test_add_func("/service/mixed-search-validation", test_mixed_search_validation);
    g_test_add_func("/service/pagination-and-collect", test_pagination_and_collect);
    g_test_add_func("/service/song-pages/evidence", test_song_page_evidence);
    g_test_add_func("/service/song-pages/markers", test_song_page_markers);
    g_test_add_func("/service/song-pages/search-blocks", test_search_collect_blocks);
    g_test_add_func("/service/song-pages/overdelivery", test_song_page_overdelivery);
    g_test_add_data_func("/service/playlist-collect/repeat", GINT_TO_POINTER(TRUE), test_playlist_bad_continuation);
    g_test_add_data_func("/service/playlist-collect/empty", NULL, test_playlist_bad_continuation);
    g_test_add_func("/service/playlist-collect/metadata", test_playlist_page_metadata);
    g_test_add_func("/service/playlist-collect/extent", test_playlist_page_extent);
    g_test_add_func("/service/playlist-collect/duplicates", test_playlist_page_duplicates);
    g_test_add_func("/service/recents-snapshot-and-collect", test_recents_snapshot_and_collect);
    g_test_add_data_func("/service/recents-missing-listener", NULL, test_recents_requires_listener);
    g_test_add_data_func("/service/recents-discovery-rebind", GINT_TO_POINTER(TRUE), test_recents_requires_listener);
    g_test_add_func("/service/recents-bounds-and-offset", test_recents_bounds_and_offset);
    g_test_add_func("/service/recents-empty", test_recents_empty);
    g_test_add_func("/service/recents-malformed-and-errors", test_recents_malformed_and_errors);
    g_test_add_func("/service/recents-cancellation", test_recents_cancellation);
    g_test_add_func("/service/home-preview", test_home_preview);
    g_test_add_func("/service/home-snapshot-bounds", test_home_snapshot_bounds);
    g_test_add_func("/service/home-conflicting-album-ids", test_home_conflicting_album_ids);
    g_test_add_func("/service/home-empty-failure-cancel", test_home_empty_failure_and_cancel);
    g_test_add_func("/service/home-album-batch", test_home_album_batch);
    g_test_add_func("/service/home-album-lookup-fallback", test_home_album_lookup_fallback);
    g_test_add_func("/service/track-credits", test_track_credits);
    g_test_add_func("/service/track-mix", test_track_mix);
    g_test_add_func("/service/home-mixes", test_home_mixes);
    g_test_add_func("/service/mix-artwork", test_mix_artwork);
    g_test_add_func("/service/flow/choices", test_flow_choices);
    g_test_add_func("/service/flow/bounds", test_flow_choices_bounds);
    g_test_add_func("/service/flow/failures", test_flow_choices_failures);
    g_test_add_func("/service/flow/browse-collect", test_flow_browse_and_collect);
    g_test_add_func("/service/flow/invalid-paths", test_flow_invalid_paths);
    g_test_add_func("/service/resolve-and-key", test_resolve_and_key_discovery);
    g_test_add_func("/service/resolved-media-format", test_resolved_media_format);
    g_test_add_func("/service/resolved-normalise-db", test_resolved_normalise_db);
    g_test_add_func("/service/recording-identity", test_recording_identity);
    g_test_add_func("/service/lyrics/parser", test_lyrics);
    g_test_add_func("/service/lyrics/duration", test_lyrics_duration);
    g_test_add_func("/service/lyrics/direct", test_lyrics_direct);
    g_test_add_func("/service/lyrics/search", test_lyrics_search);
    g_test_add_func("/service/malformed-preparation", test_malformed_preparation);
    g_test_add_func("/service/errors-and-cancellation", test_errors_and_cancellation);
    g_test_add_func("/service/invalid-paths-and-key-failure", test_bad_paths_and_missing_key);
    g_test_add_func("/service/detail-pages-and-links", test_detail_pages_and_links);
    g_test_add_func("/service/album-artist-metadata", test_album_artist_metadata);
    g_test_add_func("/service/album-original-date-header", test_album_original_date_header);
    g_test_add_func("/service/album-track-numbers", test_album_track_numbers);
    g_test_add_func("/service/album-availability/pages", test_album_availability_pages);
    g_test_add_func("/service/album-availability/evidence", test_album_availability_evidence);
    g_test_add_func("/service/album-availability/collect-budget", test_album_availability_collect_budget);
    g_test_add_func("/service/album-disk-sections", test_album_disk_sections);
    g_test_add_func("/service/album-disk-page-boundary", test_album_disk_page_boundary);
    g_test_add_func("/service/album-artist-modes", test_album_artist_modes);
    g_test_add_func("/service/album-artist-incomplete-metadata", test_album_artist_incomplete_metadata);
    g_test_add_func("/service/partial-detail-pages", test_partial_detail_pages);
    g_test_add_func("/service/detail-cancellation", test_detail_cancellation);
    g_test_add_func("/service/release-types", test_release_types);
    g_test_add_func("/service/raw-discography-pages", test_raw_discography_pages);
    g_test_add_func("/service/artist-release-routes", test_artist_release_routes);
    g_test_add_func("/service/artist-featured/pages", test_artist_featured_pages);
    g_test_add_func("/service/artist-featured/retry", test_artist_featured_retry);
    g_test_add_func("/service/artist-featured/limit", test_artist_featured_limit);
    g_test_add_func("/service/artist-featured/cancelled", test_artist_featured_cancelled);
    g_test_add_func("/service/main-artist-discography", test_main_artist_discography);
    g_test_add_func("/service/main-artist-discography-empty", test_main_artist_discography_empty);
    g_test_add_func("/service/artist-release-cancellation", test_artist_release_cancellation);
    g_test_add_func("/service/artist-release-retry", test_artist_release_retry);
    g_test_add_func("/service/discography-request-errors", test_discography_request_errors);
    g_test_add_func("/service/discography-invalid-connections", test_discography_invalid_connections);
    g_test_add_func("/service/discography-cross-section-retry", test_discography_cross_section_retry);
    g_test_add_data_func("/service/discography-raw-limit", GINT_TO_POINTER(TRUE), test_discography_raw_limit);
    g_test_add_data_func("/service/discography-published-limit", GINT_TO_POINTER(FALSE), test_discography_raw_limit);
    g_test_add_func("/service/playlist/menu", test_playlist_menu);
    g_test_add_func("/service/playlist/mosaic", test_playlist_mosaic);
    g_test_add_func("/service/playlist/menu-completeness", test_playlist_menu_completeness);
    g_test_add_func("/service/playlist/menu-bound", test_playlist_menu_bound);
    g_test_add_func("/service/playlist/browse-bad-tail", test_playlist_browse_bad_tail);
    g_test_add_func("/service/playlist/ownership", test_playlist_ownership);
    g_test_add_func("/service/playlist/complete-song", test_playlist_complete_song);
    g_test_add_func("/service/playlist/header-counts", test_playlist_header_counts);
    g_test_add_func("/service/playlist/account-and-paths", test_playlist_account_and_paths);
    g_test_add_func("/service/playlist/profile-source", test_playlist_profile_source);
    g_test_add_func("/service/playlist/sort-keys", test_playlist_sort_keys);
    g_test_add_func("/service/playlist/profile-identity", test_playlist_profile_identity);
    g_test_add_func("/service/playlist/membership-evidence", test_playlist_membership_evidence);
    g_test_add_func("/service/playlist/positive-membership", test_playlist_positive_membership);
    g_test_add_func("/service/playlist/search-candidates", test_playlist_search_candidates);
    g_test_add_func("/service/playlist/create/payload", test_create_playlist_payload);
    g_test_add_func("/service/playlist/create/allocations", test_create_playlist_allocations);
    g_test_add_func("/service/playlist/create/preflight", test_create_playlist_preflight);
    g_test_add_func("/service/playlist/create/uncertain", test_create_playlist_uncertain);
    g_test_add_func("/service/playlist/create/queue-preflight", test_queue_playlist_preflight);
    g_test_add_func("/service/playlist/create/queue-readback", test_queue_playlist_readback);
    g_test_add_func("/service/playlist/create/queue-uncertain", test_queue_playlist_uncertain);
    g_test_add_func("/service/playlist/create/queue-limit", test_queue_playlist_limit);
    g_test_add_func("/service/playlist/create/queue-cancellation", test_queue_playlist_cancellation);
    g_test_add_func("/service/playlist/manage-actions", test_manage_playlist_actions);
    g_test_add_func("/service/playlist/manage-preflight", test_manage_playlist_preflight);
    g_test_add_func("/service/playlist/manage-uncertain", test_manage_playlist_uncertain);
    g_test_add_func("/service/playlist/write-ack", test_playlist_write_ack);
    g_test_add_func("/service/playlist/cancellation", test_playlist_cancellation);
    g_test_add_func("/service/favourite-path-validation", test_favourite_path_validation);
    g_test_add_func("/service/favourites-snapshot", test_favourites_snapshot);
    g_test_add_func("/service/favourites-snapshot-errors", test_favourites_snapshot_errors);
    g_test_add_func("/service/favourite-write-acknowledgements", test_favourite_write_acknowledgements);
    g_test_add_func("/service/favourite-write-readback", test_favourite_write_readback);
    g_test_add_func("/service/favourite-short-page", test_favourite_short_page);
    g_test_add_func("/service/favourite-promised-page", test_favourite_promised_page);
    g_test_add_func("/service/favourite-profile-owner", test_favourite_profile_owner);
    g_test_add_func("/service/favourite-membership-aliases", test_favourite_membership_aliases);
    g_test_add_func("/service/favourite-write-errors", test_favourite_write_errors);
    g_test_add_func("/service/single-attempt-writes", test_single_attempt_writes);
    g_test_add_func("/service/listen-payloads", test_listen_payloads);
    g_test_add_func("/service/listen-validation", test_listen_validation);
    g_test_add_func("/service/listen-gateway-error-precedence", test_listen_gateway_error_precedence);
    g_test_add_func("/service/listen-ambiguous-envelope", test_listen_ambiguous_envelope);
    g_test_add_func("/service/listen-response-shapes", test_listen_response_shapes);
    g_test_add_func("/service/listen-authentication-diagnostics", test_listen_authentication_diagnostics);
    g_test_add_func("/service/listen-failures-and-cancellation", test_listen_failures_and_cancellation);
    int result = g_test_run();
    curl_global_cleanup();
    return result;
}
