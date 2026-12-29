#define _POSIX_C_SOURCE 200809L
#include "service.h"
#include "config.h"
#include "identity.h"
#include "service-private.h"
#include "json.h"
#include <stdbool.h>
#include <stdint.h>
#include "crypto.h"

#include <curl/curl.h>
#include <libxml/HTMLparser.h>
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <openssl/crypto.h>
#include <stdarg.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Blocking protocol boundary. One worker exclusively owns a client, its HTTP
 * handle and its account session. JSON trees live only for an operation;
 * public results copy the needed fields and never borrow response storage.
 * Optional enrichment may fail without discarding a usable catalogue page. */
#define MAX_RESPONSE (32u * 1024u * 1024u)
#define MAX_TRACKS 100000u
#define PAGE_SIZE 100u
#define MAX_BROWSE_LIMIT 10000u
#define MAX_FLOW_CHOICES 32u
#define SMART_TRACK_LIMIT 2000u
#define SAVED_SNAPSHOT_LIMIT 1000u
#define ALBUM_DATE_BATCH_SIZE 50u
#define ALBUM_DETAIL_MS 6000L
#define MAX_BIO_BYTES (64u * 1024u)
#define ANONYMOUS_AUTH_URL "https://auth.deezer.com/login/anonymous?jo=p&rto=c"
#define CATALOGUE_URL "https://pipe.deezer.com/api"
/* Retain text credits, not complete provider artist objects. A larger or
 * malformed roster remains usable as a partial plain-text fallback, but may
 * not justify hiding an album's artist column. */
#define MAX_ARTIST_CREDITS 128u
#define MAX_ARTIST_NAME_BYTES 4096u
#define GW_URL "https://www.deezer.com/ajax/gw-light.php"

#ifndef GEEZER_TESTING
/* The public player format material is independent of the account. Keep only
 * this small value between jobs; account sessions have exclusive owners. */
static GMutex key_cache_mutex;
static char key_cache[17];
#endif

struct write_status { bool exact; gint *dispatched; };

struct _GeezerService {
    CURL *http;
    char *arl, *format;
    char cbc[17];
    char expected_id[33]; /* Immutable job owner; empty only for discovery or public reads. */
    char *session, *api_token, *license, *user_id, *loved_id, *display_name, *account_art_uri;
    bool authenticated, playlist_user_exact, playlist_account_exact;
    guint quality_limits;
    long optional_detail_ms;
    gint64 collect_album_us; /* Optional time spent on this collection job's exclusive handle. */
    struct write_status *write; /* Borrowed only during synchronous dispatch_write(). */
    bool reuse_failed;
    GCancellable *cancel;
#ifdef GEEZER_TESTING
    GeezerTestTransport transport;
    GeezerTestWriteOption observe_write_option;
    void (*observe_headers)(gpointer, const char *, const char *);
    gint64 (*album_elapsed_us)(gpointer, long);
    void *transport_userdata;
#endif
    char error[512];
};

struct response { unsigned char *data; size_t size, capacity; };
struct route {
    char kind[24], id[4096], action[24];
    char *query;
};
enum item_kind { ITEM_TRACK, ITEM_ARTIST, ITEM_ALBUM, ITEM_PLAYLIST, ITEM_RADIO, ITEM_GENRE, ITEM_COUNT };
struct page {
    cJSON *document, *array;
    enum item_kind kind;
    bool pageable, local_slice, playlist_exact, positioned;
    size_t total;
};

static const struct favourite_kind {
    const char *kind, *route, *id_key, *add_method, *remove_method;
} favourite_kinds[] = {
    {"track", "loved", "SNG_ID", "favorite_song.add", "favorite_song.remove"},
    {"album", "albums", "ALB_ID", "album.addFavorite", "album.deleteFavorite"},
    {"artist", "artists", "ART_ID", "artist.addFavorite", "artist.deleteFavorite"}
};

struct artist_ref { const char *name; const cJSON *id; };
static struct artist_ref entry_artist(const cJSON *object);
static char *format_image_url(const char *category, const char *hash, unsigned size);
static char *entry_artwork(const cJSON *object, enum item_kind kind);
static gboolean detail_header(GeezerService *client, const struct route *route,
                               GeezerListing *out, cJSON *album_document);

static int fail(GeezerService *client, const char *format, ...)
{
    client->reuse_failed = true;
    va_list args;
    va_start(args, format);
    vsnprintf(client->error, sizeof(client->error), format, args);
    va_end(args);
    return -1;
}

static bool cancelled(const GeezerService *client)
{
    return client->cancel && g_cancellable_is_cancelled(client->cancel);
}

static bool digits(const char *value)
{
    if (!value || !*value)
        return false;
    for (const char *p = value; *p; ++p)
        if (!isdigit((unsigned char)*p))
            return false;
    return true;
}

static bool supported_format(const char *value)
{
    return geezer_quality_from_name(value) != GEEZER_QUALITY_COUNT;
}

static cJSON *field(const cJSON *object, const char *key)
{
    return cJSON_GetObjectItemCaseSensitive(object, key);
}

/* For identity/permission checks, distinguish an absent member from an
 * ambiguous one. cJSON otherwise returns only the first duplicate key. */
static const cJSON *single_field(const cJSON *object, const char *key)
{
    static const cJSON invalid = {0};
    const cJSON *value = field(object, key);
    for (const cJSON *p = value ? value->next : NULL; p; p = p->next)
        if (p->string && !strcmp(p->string, key)) return &invalid;
    return value;
}

static const char *string(const cJSON *value)
{
    return cJSON_IsString(value) && value->valuestring ? value->valuestring : "";
}

static char *value_string(const cJSON *value)
{
    if (cJSON_IsString(value))
        return strdup(string(value));
    if (cJSON_IsNumber(value)) {
        char buffer[64];
        snprintf(buffer, sizeof(buffer), "%.0f", value->valuedouble);
        return strdup(buffer);
    }
    return strdup("");
}

static int64_t integer(const cJSON *value)
{
    if (cJSON_IsNumber(value)) {
        double n = value->valuedouble;
        return n >= 0 && n < (double)INT64_MAX ? (int64_t)n : -1;
    }
    const char *text = string(value);
    if (!digits(text))
        return -1;
    char *end = NULL;
    errno = 0;
    long long n = strtoll(text, &end, 10);
    return errno || !end || *end || n < 0 ? -1 : (int64_t)n;
}

static guint positive_uint(const cJSON *value)
{
    int64_t number = integer(value);
    /* Require an exact positive integer before narrowing to the stored type. */
    if (number <= 0 || (uint64_t)number > G_MAXUINT ||
        (cJSON_IsNumber(value) && value->valuedouble != (double)number))
        return 0;
    return (guint)number;
}

static cJSON *numeric_id(const char *id)
{
    if (!digits(id))
        return NULL;
    while (id[0] == '0' && id[1]) ++id;
    /* Validated decimal JSON avoids both string/number API mismatches and
     * rounding IDs through cJSON's double representation. */
    return cJSON_CreateRaw(id);
}

static char *format_string(const char *format, ...)
{
    va_list args, copy;
    va_start(args, format);
    va_copy(copy, args);
    int length = vsnprintf(NULL, 0, format, copy);
    va_end(copy);
    char *text = length >= 0 ? malloc((size_t)length + 1) : NULL;
    if (text)
        vsnprintf(text, (size_t)length + 1, format, args);
    va_end(args);
    return text;
}

/* Do not round a JSON number into somebody else's identifier. Decimal
 * strings do not pass through the parser's double representation. */
static bool inexact_numeric_id(const cJSON *value)
{
    return cJSON_IsNumber(value) && (integer(value) <= 0 ||
        (double)integer(value) != value->valuedouble || value->valuedouble > 9007199254740991.);
}

static const char *entity_id(const cJSON *value, char buf[33])
{
    if (cJSON_IsNumber(value) && !inexact_numeric_id(value)) {
        g_snprintf(buf, 33, "%.0f", value->valuedouble);
        return buf;
    }
    const char *id = string(value);
    return strnlen(id, 33) <= 32 && digits(id) && id[strspn(id, "0")] ? id : "";
}

static char *entity_path(const char *kind, const cJSON *value)
{
    char buf[33];
    const char *id = entity_id(value, buf);
    return *id ? format_string("/%s/%s", kind, id) : NULL;
}

gchar *geezer_service_favourite_path(const gchar *path)
{
    if (!path || path[0] != '/') return NULL;
    for (guint i = 0; i < G_N_ELEMENTS(favourite_kinds); ++i) {
        const char *kind = favourite_kinds[i].kind;
        size_t length = strlen(kind);
        if (strncmp(path + 1, kind, length) || path[length + 1] != '/') continue;
        const char *id = path + length + 2;
        size_t digits_count = strnlen(id, 33);
        if (!digits_count || digits_count > 32) return NULL;
        for (const char *p = id; *p; ++p)
            if (!g_ascii_isdigit(*p)) return NULL;
        while (*id == '0') ++id;
        return *id ? g_strdup_printf("/%s/%s", kind, id) : NULL;
    }
    return NULL;
}

/* Flat album fields take precedence. Borrow nested metadata only if it
 * doesn't identify a different album; a missing ID is not a contradiction. */
static const cJSON *track_album(const cJSON *object)
{
    const cJSON *album = single_field(object, "album");
    const cJSON *nested = single_field(album, "id");
    if (!nested) return album;
    char a[33], b[33];
    const char *id = entity_id(single_field(object, "ALB_ID"), a);
    const char *other = entity_id(nested, b);
    if (*id && strcmp(id + strspn(id, "0"), other + strspn(other, "0"))) return NULL;
    return album;
}

static char *album_path(const cJSON *object)
{
    char *path = entity_path("album", single_field(object, "ALB_ID"));
    if (!path) path = entity_path("album", single_field(track_album(object), "id"));
    return path;
}

static const char *track_album_title(const cJSON *object)
{
    const char *title = string(field(object, "ALB_TITLE"));
    return *title ? title : string(field(track_album(object), "title"));
}

static size_t receive(char *data, size_t size, size_t count, void *userdata)
{
    struct response *response = userdata;
    size_t length;
    if (ckd_mul(&length, size, count) || length > MAX_RESPONSE - response->size)
        return 0;
    size_t needed = response->size + length + 1;
    if (needed > response->capacity) {
        size_t capacity = response->capacity ? response->capacity : 8192;
        while (capacity < needed && capacity <= MAX_RESPONSE / 2)
            capacity *= 2;
        if (capacity < needed)
            capacity = needed;
        void *new_data = realloc(response->data, capacity);
        if (!new_data)
            return 0;
        response->data = new_data;
        response->capacity = capacity;
    }
    memcpy(response->data + response->size, data, length);
    response->size += length;
    response->data[response->size] = '\0';
    return length;
}

static int progress(void *userdata, curl_off_t dt, curl_off_t dn,
                    curl_off_t ut, curl_off_t un)
{
    (void)dt; (void)dn; (void)ut; (void)un;
    return cancelled(userdata) ? 1 : 0;
}

static bool write_option(GeezerService *client, CURLoption option, long value)
{
    if (curl_easy_setopt(client->http, option, value) != CURLE_OK) return false;
#ifdef GEEZER_TESTING
    if (client->observe_write_option) return client->observe_write_option(client->transport_userdata, option, value);
#endif
    return true;
}

static int request_full(GeezerService *client, const char *url, const char *json,
                        const char *cookie, const char *bearer, const char *language_header,
                        long timeout_ms, unsigned char **out, size_t *length)
{
    *out = NULL;
    *length = 0;
    if (cancelled(client))
        return fail(client, "request cancelled");
    if (!url || strncmp(url, "https://", 8))
        return fail(client, "request URL must use HTTPS");
    struct response response = {0};
    struct curl_slist *headers = NULL;
    char *authorization = bearer ? format_string("Authorization: Bearer %s", bearer) : NULL;
    if (bearer && !authorization)
        return fail(client, "out of memory");
    const char *values[] = {json ? "Content-Type: application/json" : NULL,
                            timeout_ms > 0 ? "Accept: application/json" : NULL,
                            authorization, language_header};
    for (size_t i = 0; i < G_N_ELEMENTS(values); ++i) {
        if (!values[i]) continue;
        struct curl_slist *next = curl_slist_append(headers, values[i]);
        if (!next) {
            free(authorization);
            curl_slist_free_all(headers);
            return fail(client, "out of memory");
        }
        headers = next;
    }
    free(authorization);
    curl_easy_reset(client->http);
    /* Curl_retry_request can replay a POST after an empty response on a
     * reused connection, or on a refused multiplexed stream. Neither retry
     * path is appropriate for an account mutation with a lost ACK. */
    if (client->write &&
        (!write_option(client, CURLOPT_FRESH_CONNECT, 1L) ||
         !write_option(client, CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_1_1))) {
        curl_slist_free_all(headers);
        return fail(client, "Cannot configure a single-attempt write request");
    }
    curl_easy_setopt(client->http, CURLOPT_URL, url);
    curl_easy_setopt(client->http, CURLOPT_NOSIGNAL, 1L);
    /* Reporting runs independently of playback and uses the normal request
     * budget. Its separate application-level Quit deadline still cancels
     * pending work; it must not shorten every request during normal use. */
    long budget_ms = timeout_ms > 0 ? timeout_ms : client->optional_detail_ms;
    curl_easy_setopt(client->http, CURLOPT_CONNECTTIMEOUT_MS, budget_ms > 0 ? MIN(budget_ms, 3000L) : 10000L);
    curl_easy_setopt(client->http, CURLOPT_TIMEOUT_MS, budget_ms > 0 ? budget_ms : 30000L);
    curl_easy_setopt(client->http, CURLOPT_LOW_SPEED_LIMIT, 128L);
    curl_easy_setopt(client->http, CURLOPT_LOW_SPEED_TIME, 10L);
    curl_easy_setopt(client->http, CURLOPT_USERAGENT, "geezer/" GEEZER_VERSION);
    /* Do not forward ARL cookies or license-bearing POST bodies on redirects. */
    curl_easy_setopt(client->http, CURLOPT_FOLLOWLOCATION,
                     !json && !cookie && !bearer && !timeout_ms ? 1L : 0L);
    curl_easy_setopt(client->http, CURLOPT_MAXREDIRS, 5L);
#if LIBCURL_VERSION_NUM >= 0x075500
    curl_easy_setopt(client->http, CURLOPT_PROTOCOLS_STR, "https");
    curl_easy_setopt(client->http, CURLOPT_REDIR_PROTOCOLS_STR, "https");
#else
    curl_easy_setopt(client->http, CURLOPT_PROTOCOLS, CURLPROTO_HTTPS);
    curl_easy_setopt(client->http, CURLOPT_REDIR_PROTOCOLS, CURLPROTO_HTTPS);
#endif
    curl_easy_setopt(client->http, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(client->http, CURLOPT_WRITEFUNCTION, receive);
    curl_easy_setopt(client->http, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(client->http, CURLOPT_XFERINFOFUNCTION, progress);
    curl_easy_setopt(client->http, CURLOPT_XFERINFODATA, client);
    curl_easy_setopt(client->http, CURLOPT_NOPROGRESS, 0L);
    if (cookie)
        curl_easy_setopt(client->http, CURLOPT_COOKIE, cookie);
    if (headers)
        curl_easy_setopt(client->http, CURLOPT_HTTPHEADER, headers);
    if (json) {
        curl_easy_setopt(client->http, CURLOPT_POSTFIELDS, json);
        curl_easy_setopt(client->http, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)strlen(json));
    }
    if (client->write) {
        if (cancelled(client)) {
            curl_slist_free_all(headers);
            return fail(client, "request cancelled");
        }
        /* Once handed to either transport, even failure can mean applied. */
        if (client->write->dispatched) g_atomic_int_set(client->write->dispatched, TRUE);
    }
#ifdef GEEZER_TESTING
    if (client->transport) {
        if (client->observe_headers) client->observe_headers(client->transport_userdata, bearer, language_header);
        int result = client->transport(client->transport_userdata, url, json, cookie,
                                       out, length, client->error, sizeof(client->error));
        curl_slist_free_all(headers);
        if (result < 0) client->reuse_failed = true;
        return result;
    }
#endif
    CURLcode result = curl_easy_perform(client->http);
    long status = 0;
    curl_easy_getinfo(client->http, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(headers);
    if (result != CURLE_OK || status < 200 || status >= 300) {
        free(response.data);
        return result != CURLE_OK ? fail(client, "HTTP request: %s", curl_easy_strerror(result)) :
                                    fail(client, "HTTP request failed (%ld)", status);
    }
    if (!response.data) {
        response.data = calloc(1, 1);
        if (!response.data)
            return fail(client, "out of memory");
    }
    *out = response.data;
    *length = response.size;
    return 0;
}

static int request(GeezerService *client, const char *url, const char *json,
                   const char *cookie, unsigned char **out, size_t *length)
{
    return request_full(client, url, json, cookie, NULL, NULL, 0, out, length);
}

static const char *const track_count_keys[] = {"NB_SONG", "NB_SONGS", "NB_TRAK", "nb_tracks", NULL};

enum wire_check { WIRE_IDS, WIRE_ALBUM_IDS, WIRE_STRINGS, WIRE_LISTENER, WIRE_SONG,
                  WIRE_SAVED_ALBUMS, WIRE_SAVED_ARTISTS, WIRE_PLAYLIST };

/* cJSON strings end at decoded NUL and its numbers have already rounded to
 * double. Check those lossy spellings before using a gateway reply as edit
 * evidence. This is not a second JSON parser: cJSON validates the document.
 * Quoted decimal IDs stay strings; unrelated fractional metadata stays valid. */
static bool wire_exact(char *text, size_t length, bool *kid_exact, enum wire_check check,
                       bool *metadata_exact)
{
    const char *metadata_text = NULL;
    bool album_ids = check == WIRE_ALBUM_IDS;
    const char *loved_string = NULL;
    static const char *const numbers[] = {"TYPE", "id", "USER_ID", "LOVEDTRACKS_ID", "PARENT_USER_ID",
        "PLAYLIST_ID", "PARENT_PLAYLIST_ID", "SNG_ID", "CREATOR_ID", "OWNER_ID", "creator_id", "owner_id", "user_id",
        "start", "count", "filtered_count", "total", "TOTAL", "results", NULL};
    static const char *const privacy_numbers[] = {"USER_ID", "id", "social", NULL};
    if (kid_exact) *kid_exact = true;
    if (!text || memchr(text, '\0', length)) return false;
    for (char *p = text; (p = strchr(p, '"')); ) {
        char *key = ++p;
        bool escaped = false;
        while (*p && *p != '"') {
            if (*p++ != '\\') continue;
            escaped = true;
            if (!*p || (*p == 'u' && strspn(p + 1, "0123456789abcdefABCDEF") < 4)) return false;
            if (*p == 'u' && !strncmp(p + 1, "0000", 4) && key != loved_string) {
                if (key != metadata_text) return false;
                *metadata_exact = false;
            }
            ++p;
        }
        if (!*p) return false;
        char *quote = p++;
        if (check == WIRE_STRINGS) continue;
        const char *v = p;
        while (*v && (unsigned char)*v <= ' ') ++v;
        if (*v++ != ':') continue;
        while (*v && (unsigned char)*v <= ' ') ++v;
        if (check == WIRE_LISTENER && !escaped) {
            /* A truncated Loved ID disables dependent operations, not login. */
            *quote = '\0';
            if (*v == '"' && !strcmp(key, "LOVEDTRACKS_ID")) loved_string = v + 1;
            bool listener_id = !strcmp(key, "USER_ID") || !strcmp(key, "id");
            *quote = '"';
            if (!listener_id) continue;
        }
        /* Lossy song metadata disables recording verification, but only
         * intact keys and IDs can establish a match. */
        if (check == WIRE_SONG && *v == '"' && !escaped) {
            *quote = '\0';
            if (strcmp(key, "SNG_ID") && strcmp(key, "id")) metadata_text = v + 1;
            *quote = '"';
        }
        if (!g_ascii_isdigit(*v) && *v != '-') continue;
        const char *digits = v + (*v == '-');
        size_t n = strspn(digits, "0123456789");
        const char *end = digits + n;
        if (*end == '.' && end[1] == '0') end += 1 + strspn(end + 1, "0");
        if (n && (n == 1 || *digits != '0') && strchr(",} \t\r\n", *end)) continue;
        /* Only the unusual numeric spelling needs a member-name check. Don't
         * let an escaped spelling of an ID key bypass this test. */
        *quote = '\0';
        /* A lossy child flag denies editing, not a verified privacy read. */
        if (kid_exact && !strcmp(key, "IS_KID")) *kid_exact = false;
        bool needs_exact = escaped || (check == WIRE_SAVED_ALBUMS && !strcmp(key, "ALB_ID")) ||
            (check == WIRE_SAVED_ARTISTS && !strcmp(key, "ART_ID")) ||
            (check == WIRE_PLAYLIST && !strcmp(key, "STATUS")) ||
            (album_ids ? !strcmp(key, "id") : kid_exact ? g_strv_contains(privacy_numbers, key) :
            (g_strv_contains(numbers, key) || g_strv_contains(track_count_keys, key)));
        *quote = '"';
        if (needs_exact && album_ids) {
            /* An unambiguously fractional/out-of-range ID is ignored per row by
             * entity_id. Only a spelling that could round into a join key matters. */
            double n = g_ascii_strtod(v, NULL);
            needs_exact = n > 0 && n <= 9007199254740991. && n == (double)(uint64_t)n;
        }
        if (needs_exact) return false;
    }
    return true;
}

static cJSON *request_json_checked(GeezerService *client, const char *url,
                                   const cJSON *body, const char *cookie,
                                   const char *bearer, const char *language_header,
                                   long timeout_ms, bool *exact, bool *kid_exact, enum wire_check check)
{
    char *json = body ? geezer_json_print(body) : NULL;
    if (body && !json) {
        fail(client, "out of memory");
        return NULL;
    }
    unsigned char *buffer = NULL;
    size_t length = 0;
    int result = request_full(client, url, json, cookie, bearer, language_header, timeout_ms, &buffer, &length);
    cJSON_free(json);
    if (result < 0)
        return NULL;
    if (exact) {
        bool metadata_exact = true;
        enum wire_check strict = check == WIRE_LISTENER ? WIRE_IDS : check;
        *exact = wire_exact((char *)buffer, length, kid_exact, strict, &metadata_exact);
        if (!*exact && check == WIRE_LISTENER &&
            !wire_exact((char *)buffer, length, NULL, WIRE_LISTENER, &metadata_exact)) {
            free(buffer);
            fail(client, "Cannot verify the Deezer listener");
            return NULL;
        }
        if (check == WIRE_SONG && !*exact) {
            free(buffer);
            fail(client, "Deezer returned ambiguous track metadata");
            return NULL;
        }
        *exact &= metadata_exact;
    }
    cJSON *document = geezer_json_parse_document((char *)buffer, length + 1);
    free(buffer);
    if (!document)
        fail(client, "server returned invalid JSON");
    return document;
}

static cJSON *request_json_full(GeezerService *client, const char *url,
                                const cJSON *body, const char *cookie,
                                const char *bearer, long timeout_ms)
{
    return request_json_checked(client, url, body, cookie, bearer, NULL, timeout_ms, NULL, NULL, WIRE_IDS);
}

static cJSON *request_json(GeezerService *client, const char *url,
                           const cJSON *body, const char *cookie)
{
    return request_json_full(client, url, body, cookie, NULL, 0);
}

static bool gateway_error_clear(const cJSON *document)
{
    const cJSON *error = single_field(document, "error");
    return !error || ((cJSON_IsArray(error) || cJSON_IsObject(error)) && !error->child);
}

static cJSON *gateway_with_token(GeezerService *client, const char *method, const cJSON *body,
                                 const char *token, bool *exact, bool *kid_exact)
{
    if (exact) *exact = false;
    char *escaped = curl_easy_escape(client->http, token ? token : "", 0);
    char *url = escaped ? format_string(GW_URL "?method=%s&input=3&api_version=1.0&api_token=%s",
                                        method, escaped) : NULL;
    curl_free(escaped);
    char *cookie = format_string("sid=%s; arl=%s", client->session ? client->session : "", client->arl);
    if (!url || !cookie) {
        free(url); free(cookie);
        fail(client, "out of memory");
        return NULL;
    }
    /* Home card identities are strings; unrelated cards need no numeric checks. */
    enum wire_check check = WIRE_IDS;
    if (!strcmp(method, "page.get")) check = WIRE_STRINGS;
    else if (!kid_exact && !strcmp(method, "deezer.getUserData")) check = WIRE_LISTENER;
    else if (!strcmp(method, "song.getListData")) check = WIRE_SONG;
    else if (!strcmp(method, "deezer.pagePlaylist")) check = WIRE_PLAYLIST;
    else if (!strcmp(method, "deezer.pageProfile")) {
        const char *tab = string(field(body, "tab"));
        if (!strcmp(tab, "albums")) check = WIRE_SAVED_ALBUMS;
        if (!strcmp(tab, "artists")) check = WIRE_SAVED_ARTISTS;
    }
    cJSON *document = request_json_checked(client, url, body, cookie, NULL, NULL, 0, exact, kid_exact, check);
    free(url); free(cookie);
    if (!document)
        return NULL;
    const cJSON *error = single_field(document, "error");
    if (cJSON_IsInvalid(error) || cJSON_IsInvalid(single_field(document, "results"))) {
        if (exact) *exact = false;
        fail(client, "Deezer returned an ambiguous %s response", method);
        cJSON_Delete(document);
        return NULL;
    }
    if (exact && error)
        *exact &= gateway_error_clear(document);
    if (error && ((cJSON_IsObject(error) || cJSON_IsArray(error)) ? error->child != NULL :
                  (cJSON_IsString(error) ? *string(error) != '\0' :
                   cJSON_IsNumber(error) ? error->valuedouble != 0. : cJSON_IsTrue(error)))) {
        /* Server error text can contain request tokens. Show a bounded,
         * application-owned message instead of forwarding the body. */
        fail(client, "Deezer rejected the %s request", method);
        cJSON_Delete(document);
        return NULL;
    }
    return document;
}

static cJSON *gateway_checked(GeezerService *client, const char *method, const cJSON *body, bool *exact)
{
    return gateway_with_token(client, method, body, client->api_token, exact, NULL);
}

static cJSON *gateway(GeezerService *client, const char *method, const cJSON *body)
{
    return gateway_checked(client, method, body, NULL);
}

GeezerService *geezer_service_new(const char *arl, const char *format,
                                 const char *expected_id, GCancellable *cancel)
{
    if (expected_id && !geezer_canonical_id_valid(expected_id)) return NULL;
    if (arl && *arl && !geezer_config_valid_arl(arl)) return NULL;
    if (!format || !*format)
        format = "MP3_128";
    if (!supported_format(format))
        return NULL;
    GeezerService *client = calloc(1, sizeof(*client));
    if (!client)
        return NULL;
    client->http = curl_easy_init();
    if (expected_id) g_strlcpy(client->expected_id, expected_id, sizeof client->expected_id);
    client->arl = strdup(arl ? arl : "");
    client->format = strdup(format);
    client->cancel = cancel ? g_object_ref(cancel) : NULL;
    if (!client->http || !client->arl || !client->format) {
        geezer_service_free(client);
        return NULL;
    }
    return client;
}

void geezer_service_free(GeezerService *client)
{
    if (!client)
        return;
    curl_easy_cleanup(client->http);
    if (client->arl)
        OPENSSL_cleanse(client->arl, strlen(client->arl));
    free(client->arl); free(client->format); free(client->session);
    free(client->api_token); free(client->license); free(client->user_id); free(client->loved_id);
    free(client->display_name); free(client->account_art_uri);
    g_clear_object(&client->cancel);
    OPENSSL_cleanse(client->cbc, sizeof(client->cbc));
    free(client);
}

gboolean geezer_service_rebind(GeezerService *client, const gchar *arl,
                               const gchar *quality, const gchar *expected_id, GCancellable *cancellable)
{
    if (!client) return FALSE;
    if (cancelled(client) || (cancellable && g_cancellable_is_cancelled(cancellable)))
        client->reuse_failed = true;
    if (client->reuse_failed || strcmp(client->arl, arl ? arl : "") ||
        g_strcmp0(*client->expected_id ? client->expected_id : NULL, expected_id) ||
        strcmp(client->format, quality && *quality ? quality : "MP3_128")) return FALSE;
    g_set_object(&client->cancel, cancellable);
    client->collect_album_us = 0;
    return TRUE;
}

#ifdef GEEZER_TESTING
void geezer_service_test_set_transport(GeezerService *client, GeezerTestTransport transport, gpointer userdata)
{
    client->transport = transport;
    client->transport_userdata = userdata;
}

void geezer_service_test_write_options(GeezerService *client, GeezerTestWriteOption observe)
{
    client->observe_write_option = observe;
}

void geezer_service_test_observe_headers(GeezerService *client,
    void (*observe)(gpointer, const char *, const char *))
{
    client->observe_headers = observe;
}

void geezer_service_test_album_elapsed(GeezerService *client, gint64 (*elapsed)(gpointer, long))
{
    client->album_elapsed_us = elapsed;
}
#endif

static bool quality_denied(const cJSON *web, const cJSON *mobile, const char *key)
{
    /* A web-only response can explicitly deny a format. Music Assistant's GW
     * client also accepts mobile grants, so if both maps are supplied require
     * both to deny it. Missing or malformed flags are not false. */
    return cJSON_IsFalse(field(web, key)) && (!mobile || cJSON_IsFalse(field(mobile, key)));
}

static guint account_quality_limits(const cJSON *options)
{
    const cJSON *web = field(options, "web_sound_quality");
    const cJSON *mobile = field(options, "mobile_sound_quality");
    guint limits = 0;
    if (quality_denied(web, mobile, "high")) limits |= 1u << GEEZER_QUALITY_320;
    if (quality_denied(web, mobile, "lossless")) limits |= 1u << GEEZER_QUALITY_FLAC;
    return limits;
}

static const char *decimal_id(const cJSON *value, char buf[33])
{
    const char *id = entity_id(value, buf);
    return *id == '0' ? "" : id;
}

static const char *track_id(const cJSON *track, bool public_fields, char buf[33])
{
    return public_fields ? decimal_id(single_field(track, "id"), buf) :
                           entity_id(single_field(track, "SNG_ID"), buf);
}

static cJSON *request_user_data(GeezerService *client, bool *exact, bool *kid_exact)
{
    cJSON *body = cJSON_CreateObject();
    cJSON *document = body ? gateway_with_token(client, "deezer.getUserData", body, client->api_token, exact, kid_exact) : NULL;
    cJSON_Delete(body);
    return document;
}

static cJSON *get_user_data(GeezerService *client)
{
    bool exact = false;
    cJSON *document = request_user_data(client, &exact, NULL);
    const cJSON *user = single_field(single_field(document, "results"), "USER");
    const cJSON *id = single_field(user, "USER_ID"), *loved = single_field(user, "LOVEDTRACKS_ID");
    char buf[33], alt[33];
    const char *user_id = entity_id(id, buf);
    const cJSON *alias = single_field(user, "id");
    const char *other = alias ? entity_id(alias, alt) : user_id;
    client->playlist_user_exact = client->playlist_account_exact = false;
    if (!document) return NULL;
    if (!*user_id || strcmp(user_id + strspn(user_id, "0"), other + strspn(other, "0"))) {
        cJSON_Delete(document);
        fail(client, "Deezer rejected the ARL or returned an incomplete session");
        return NULL;
    }
    /* Padding is harmless for login, but both supplied listener IDs must
     * already be canonical for playlist authorization. */
    client->playlist_user_exact = gateway_error_clear(document);
    client->playlist_account_exact = exact && *user_id != '0' && *other != '0' && *decimal_id(loved, alt);
    return document;
}

static int start_session(GeezerService *client)
{
    if (!*client->arl)
        return fail(client, "Deezer authentication required; provide your ARL in Geezer Account settings");
    cJSON *document = gateway(client, "deezer.ping", NULL);
    if (!document)
        return -1;
    free(client->session);
    client->session = value_string(field(field(document, "results"), "SESSION"));
    cJSON_Delete(document);
    if (!client->session || !*client->session)
        return fail(client, "deezer.ping did not return a session");
    return 0;
}

static int authenticate(GeezerService *client)
{
    if (client->authenticated) return 0;
    if (start_session(client) < 0) return -1;
    cJSON *document = get_user_data(client);
    if (!document)
        return -1;
    const cJSON *results = single_field(document, "results");
    const cJSON *user = single_field(results, "USER");
    char buf[33];
    const char *id = entity_id(single_field(user, "USER_ID"), buf);
    id += strspn(id, "0");
    if (*client->expected_id && strcmp(client->expected_id, id)) {
        cJSON_Delete(document);
        return fail(client, GEEZER_LISTENER_MISMATCH);
    }
    const cJSON *options = field(user, "OPTIONS");
    free(client->api_token); free(client->license); free(client->user_id); free(client->loved_id);
    client->api_token = value_string(single_field(results, "checkForm"));
    client->license = value_string(field(options, "license_token"));
    client->user_id = strdup(id);
    client->loved_id = value_string(client->playlist_account_exact ? single_field(user, "LOVEDTRACKS_ID") : NULL);
    free(client->display_name);
    const char *name = string(field(user, "BLOG_NAME"));
    if (!*name) name = string(field(user, "USER_NAME"));
    if (!*name) name = string(field(user, "FIRSTNAME"));
    client->display_name = strdup(*name ? name : "Deezer listener");
    free(client->account_art_uri);
    const char *picture = string(field(user, "USER_PICTURE"));
    client->account_art_uri = geezer_image_id_valid(picture) ? format_image_url("user", picture, 64) : NULL;
    guint limits = account_quality_limits(options);
    cJSON_Delete(document);
    if (!client->api_token || !client->license || !client->user_id || !client->loved_id || !client->display_name)
        return fail(client, "out of memory");
    if (!*client->api_token)
        return fail(client, "Deezer rejected the ARL or returned an incomplete session");
    if (cancelled(client)) return fail(client, "request cancelled");
    client->quality_limits = limits;
    client->authenticated = true;
    return 0;
}

/* Discovery never authorizes a dependent request, even on a cached handle. */
static int service_client_auth(GeezerService *client)
{
    if (!*client->expected_id) return fail(client, "A verified account ID is required");
    return authenticate(client);
}

static int service_client_ensure_key(GeezerService *client)
{
    if (*client->cbc)
        return 0;
#ifndef GEEZER_TESTING
    g_mutex_lock(&key_cache_mutex);
    memcpy(client->cbc, key_cache, sizeof key_cache);
    g_mutex_unlock(&key_cache_mutex);
    if (*client->cbc) return 0;
#endif
    unsigned char *html = NULL, *javascript = NULL;
    size_t length = 0;
    if (request(client, "https://www.deezer.com/en/channels/explore", NULL, NULL,
                 &html, &length) < 0)
        return -1;
    char *script = NULL;
    for (const char *p = (const char *)html; (p = strstr(p, "src=")); p += 4) {
        const char *start = p + 4;
        if (*start != '\'' && *start != '"')
            continue;
        char quote = *start++;
        const char *end = strchr(start, quote);
        const char *marker = strstr(start, "app-web");
        if (end && marker && marker < end && (size_t)(end - start) < 8192) {
            script = strndup(start, (size_t)(end - start));
            break;
        }
    }
    free(html);
    if (!script)
        return fail(client, "cannot find the Deezer web player required for stream preparation");
    CURLU *parsed = curl_url();
    char *url = NULL;
    if (!parsed || curl_url_set(parsed, CURLUPART_URL, "https://www.deezer.com/en/channels/explore", 0) ||
        curl_url_set(parsed, CURLUPART_URL, script, 0) ||
        curl_url_get(parsed, CURLUPART_URL, &url, 0)) {
        curl_url_cleanup(parsed); free(script);
        return fail(client, "invalid app-web script URL");
    }
    free(script);
    curl_url_cleanup(parsed);
    int result = request(client, url, NULL, NULL, &javascript, &length);
    curl_free(url);
    if (result < 0)
        return -1;
    result = geezer_extract_cbc((const char *)javascript, client->cbc);
    free(javascript);
#ifndef GEEZER_TESTING
    if (result == 0) {
        g_mutex_lock(&key_cache_mutex);
        memcpy(key_cache, client->cbc, sizeof key_cache);
        g_mutex_unlock(&key_cache_mutex);
    }
#endif
    return result < 0 ? fail(client, "Could not read stream preparation data from Deezer's web player") : 0;
}

static bool image_category(const char *category)
{
    return !strcmp(category, "cover") || !strcmp(category, "artist") ||
           !strcmp(category, "playlist") || !strcmp(category, "radio") ||
           !strcmp(category, "misc") || !strcmp(category, "user");
}

static char *format_image_url(const char *category, const char *hash, unsigned size)
{
    return format_string("https://e-cdn-images.dzcdn.net/images/%s/%s/%ux%u-000000-%u-0-0.jpg",
                         category, hash, size, size, size > 128 ? 100u : 80u);
}

struct image_id { char category[16], hash[4 * 33]; };

static bool entry_image_valid(enum item_kind kind, const char *category, const char *hash)
{
    return (image_category(category) && geezer_image_id_valid(hash)) ||
           (kind == ITEM_PLAYLIST && geezer_playlist_mosaic_valid(category, hash));
}

/* Extract only the public identity from an allowed CDN URL. Neither a
 * thumbnail nor a restored cover inherits the input rendition or query. */
static bool image_parts(const char *url, enum item_kind kind, struct image_id *image)
{
    static const char *prefixes[] = {
        "https://e-cdn-images.dzcdn.net/images/",
        "https://e-cdns-images.dzcdn.net/images/",
        "https://cdn-images.dzcdn.net/images/",
        "https://cdns-images.dzcdn.net/images/"
    };
    if (!url) return false;
    const char *path = NULL;
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(*prefixes); ++i) {
        size_t n = strlen(prefixes[i]);
        if (!strncmp(url, prefixes[i], n)) {
            path = url + n;
            break;
        }
    }
    if (!path) return false;
    const char *slash = strchr(path, '/');
    if (!slash || (size_t)(slash - path) >= sizeof image->category) return false;
    memcpy(image->category, path, (size_t)(slash - path));
    image->category[slash - path] = '\0';
    const char *hash = slash + 1, *end = strchr(hash, '/');
    if (!end || (size_t)(end - hash) >= sizeof image->hash) return false;
    size_t rendition = strcspn(end + 1, "?#");
    if (!rendition || memchr(end + 1, '/', rendition)) return false;
    memcpy(image->hash, hash, (size_t)(end - hash));
    image->hash[end - hash] = '\0';
    return entry_image_valid(kind, image->category, image->hash);
}

static char *image_thumbnail(const char *url)
{
    struct image_id image;
    return image_parts(url, ITEM_ALBUM, &image) ? format_image_url(image.category, image.hash, 128) : strdup("");
}

const gchar *geezer_service_cover_id(const gchar *uri, gchar id[33])
{
    struct image_id image;
    if (!image_parts(uri, ITEM_ALBUM, &image) || strcmp(image.category, "cover")) return NULL;
    return memcpy(id, image.hash, 33);
}

gchar *geezer_service_cover_uri(const gchar *id)
{
    return geezer_image_id_valid(id) ? format_image_url("cover", id, 1024) : NULL;
}

static const char *provider_release_date(const cJSON *object)
{
    const char *keys[] = {"ORIGINAL_RELEASE_DATE", "PHYSICAL_RELEASE_DATE", "DIGITAL_RELEASE_DATE", "release_date"};
    for (guint i = 0; i < G_N_ELEMENTS(keys); ++i) {
        const char *date = string(field(object, keys[i]));
        if (geezer_release_date_key(date)) return date;
    }
    return NULL;
}

enum availability { UNKNOWN, ELIGIBLE, DENIED };

/* Deezer's web client gives a track-level boolean AVAILABLE precedence over
 * RIGHTS. A grant for either mode is enough to keep the row eligible; we do
 * not know the listener's mode from this metadata. */
static enum availability advertised(const cJSON *track)
{
    const cJSON *available = single_field(track, "AVAILABLE");
    if (cJSON_IsBool(available)) return cJSON_IsTrue(available) ? ELIGIBLE : DENIED;
    const cJSON *rights = single_field(track, "RIGHTS");
    const cJSON *ads = single_field(rights, "STREAM_ADS_AVAILABLE"), *sub = single_field(rights, "STREAM_SUB_AVAILABLE");
    if (cJSON_IsTrue(ads) || cJSON_IsTrue(sub)) return ELIGIBLE;
    const cJSON *readable = single_field(track, "readable");
    if (cJSON_IsBool(readable)) return cJSON_IsTrue(readable) ? ELIGIBLE : DENIED;
    return cJSON_IsFalse(ads) && cJSON_IsFalse(sub) ? DENIED : UNKNOWN;
}

static bool replacement(const cJSON *track, const char *key)
{
    char buf[33];
    return cJSON_IsObject(track) && advertised(track) != DENIED && (*entity_id(single_field(track, key), buf) ||
        *string(single_field(track, "TRACK_TOKEN")));
}

static gboolean track_unavailable(const cJSON *track, GArray *unknown, size_t index)
{
    if (replacement(field(track, "FALLBACK"), "SNG_ID") || replacement(field(track, "alternative"), "id"))
        return FALSE;
    enum availability state = advertised(track);
    char buf[33];
    if (state == UNKNOWN && unknown && *decimal_id(single_field(track, "SNG_ID"), buf))
        g_array_append_val(unknown, index);
    return state == DENIED;
}

/* Only album rows without gateway evidence consult the anonymous header. The
 * indices survive output-array reallocations; the actual join is by exact ID.
 * Return the owned document so the first page can also present its header. */
static cJSON *album_metadata(GeezerService *client, const char *id, GArray *unknown,
                             GeezerEntry *entries, GPtrArray *tracks)
{
    /* collect_paths uses the same handle for each album. Charge only these optional
     * reads, never the gateway list or the header needed to present a browse page. */
    long budget_ms = tracks ? (ALBUM_DETAIL_MS * 1000 - client->collect_album_us) / 1000 : ALBUM_DETAIL_MS;
    if (budget_ms <= 0) return NULL;
    g_autofree char *url = g_strdup_printf("https://api.deezer.com/album/%s", id);
    long previous_ms = client->optional_detail_ms;
    client->optional_detail_ms = budget_ms;
    gint64 started = g_get_monotonic_time();
    bool exact = false;
    /* Ordinary public GET (including HTTPS redirects); lossy IDs disqualify the
     * availability overlay, not the separately usable presentation header. */
    cJSON *album = request_json_checked(client, url, NULL, NULL, NULL, NULL, 0, unknown->len ? &exact : NULL, NULL, WIRE_ALBUM_IDS);
    if (tracks) {
        gint64 elapsed = g_get_monotonic_time() - started;
#ifdef GEEZER_TESTING
        if (client->album_elapsed_us) elapsed = client->album_elapsed_us(client->transport_userdata, budget_ms);
#endif
        client->collect_album_us += elapsed;
    }
    client->optional_detail_ms = previous_ms;
    char buf[33];
    const cJSON *data = single_field(single_field(album, "tracks"), "data");
    if (!exact || !gateway_error_clear(album) || strcmp(id, decimal_id(single_field(album, "id"), buf)) ||
        !cJSON_IsArray(data) || cJSON_GetArraySize(data) > (int)MAX_TRACKS) return album;
    g_autoptr(GHashTable) states = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    const cJSON *row;
    cJSON_ArrayForEach(row, data) {
        const char *key = decimal_id(single_field(row, "id"), buf);
        if (!*key) continue;
        /* An ambiguous duplicate cannot establish a denial. */
        bool denied = !g_hash_table_contains(states, key) && cJSON_IsFalse(single_field(row, "readable")) &&
            !replacement(field(row, "alternative"), "id");
        g_hash_table_insert(states, g_strdup(key), GINT_TO_POINTER(denied));
    }
    for (guint n = 0; n < unknown->len; ++n) {
        size_t i = g_array_index(unknown, size_t, n);
        GeezerTrack *track = tracks ? g_ptr_array_index(tracks, i) : NULL;
        const char *key = track ? track->id : entries[i].path + strlen("/track/");
        if (!g_hash_table_lookup(states, key)) continue;
        if (track) track->unavailable = TRUE;
        else entries[i].unavailable = TRUE;
    }
    return album;
}

static int track_from_json(GeezerService *client, const cJSON *object, bool public_fields, GeezerTrack *out)
{
    memset(out, 0, sizeof(*out));
    char buf[33];
    const char *id = track_id(object, public_fields, buf);
    if (!*id) return fail(client, "track metadata has no valid ID");
    struct artist_ref artist = entry_artist(object);
    out->id = strdup(id);
    out->title = value_string(field(object, public_fields ? "title" : "SNG_TITLE"));
    out->artist = strdup(artist.name);
    out->album = strdup(track_album_title(object));
    out->artist_path = entity_path("artist", artist.id);
    out->album_path = album_path(object);
    const char *cover = string(field(object, "ALB_PICTURE"));
    out->art_uri = public_fields ? entry_artwork(object, ITEM_TRACK) :
        geezer_image_id_valid(cover) ? format_image_url("cover", cover, 1024) : strdup("");
    int64_t seconds = integer(field(object, public_fields ? "duration" : "DURATION"));
    out->duration_us = seconds >= 0 && seconds <= INT64_MAX / 1000000 ? seconds * 1000000 : 0;
    if (!out->id || !out->title || !out->artist || !out->album || !out->art_uri) {
        geezer_track_clear(out);
        return fail(client, "out of memory");
    }
    return 0;
}

static const char *record_id(const cJSON *object, const char *key, char buf[33]);

static cJSON *track_list(GeezerService *client, const char *ids, bool *exact)
{
    cJSON *body = cJSON_CreateObject();
    /* The combined helper frees a new array if attaching its name fails.
     * Until attachment succeeds, deleting the parent alone cannot free it. */
    cJSON *array = body ? cJSON_AddArrayToObject(body, "sng_ids") : NULL;
    if (!array) {
        cJSON_Delete(body);
        fail(client, "out of memory");
        return NULL;
    }
    const char *p = ids;
    while (*p) {
        const char *end = strchr(p, ',');
        size_t length = end ? (size_t)(end - p) : strlen(p);
        char id[33];
        if (!length || length >= sizeof id) {
            fail(client, "invalid track ID list");
            cJSON_Delete(body);
            return NULL;
        }
        memcpy(id, p, length); id[length] = '\0';
        if (!digits(id)) {
            fail(client, "invalid track ID");
            cJSON_Delete(body);
            return NULL;
        }
        cJSON *value = numeric_id(id);
        if (!value || !cJSON_AddItemToArray(array, value)) {
            cJSON_Delete(value); cJSON_Delete(body);
            fail(client, "out of memory");
            return NULL;
        }
        p += length;
        if (*p == ',') {
            ++p;
            if (!*p) {
                cJSON_Delete(body);
                fail(client, "invalid trailing comma in track ID list");
                return NULL;
            }
        }
    }
    bool single = !strchr(ids, ',');
    bool metadata_exact;
    cJSON *document = gateway_checked(client, "song.getListData", body, &metadata_exact);
    if (exact) *exact = metadata_exact;
    cJSON_Delete(body);
    if (!document) return NULL;
    const cJSON *data = single_field(single_field(document, "results"), "data");
    if (!cJSON_IsArray(data) || !data->child) {
        cJSON_Delete(document);
        fail(client, "song.getListData returned no track data");
        return NULL;
    }
    /* Match the catalogue selection before slicing, publishing or resolving.
     * Only a nested FALLBACK may subsequently change the recording ID. */
    if (single) {
        const char *expected = ids + strspn(ids, "0");
        char buf[33];
        if (!*expected || !gateway_error_clear(document) || data->child->next ||
            strcmp(expected, record_id(data->child, "SNG_ID", buf))) {
            cJSON_Delete(document);
            fail(client, "Deezer returned incomplete or inconsistent track metadata");
            return NULL;
        }
    }
    return document;
}

static int service_client_get_track_json(GeezerService *client, const char *id, cJSON **out, bool *exact)
{
    *out = NULL;
    if (!digits(id))
        return fail(client, "invalid track ID");
    if (service_client_auth(client) < 0)
        return -1;
    cJSON *document = track_list(client, id, exact);
    if (!document)
        return -1;
    cJSON *tracks = field(field(document, "results"), "data");
    const cJSON *track = cJSON_GetArrayItem(tracks, 0);
    if (cJSON_IsObject(track))
        *out = cJSON_DetachItemFromArray(tracks, 0);
    cJSON_Delete(document);
    return *out ? 0 : fail(client, "track unavailable or missing metadata");
}


static double recording_normalise_db(const cJSON *recording)
{
    const cJSON *gain = single_field(recording, "GAIN");
    double measured = cJSON_GetNumberValue(gain);
    if (cJSON_IsString(gain)) {
        const char *text = string(gain);
        char *end;
        measured = g_ascii_strtod(text, &end);
        if (end == text || *end) return 0.;
    }
    /* GAIN is measured loudness, not an adjustment; zero often means missing. */
    return isfinite(measured) && measured < 0. ? MIN(0., -15. - measured) : 0.;
}

static int service_resolve(GeezerService *client, const char *id, GeezerTrack *out)
{
    memset(out, 0, sizeof(*out));
    cJSON *track = NULL;
    bool exact;
    if (service_client_get_track_json(client, id, &track, &exact) < 0)
        return -1;
    if (track_from_json(client, track, false, out) < 0) {
        cJSON_Delete(track);
        return -1;
    }
    const cJSON *fallback = field(track, "FALLBACK");
    const char *token = string(field(fallback, "TRACK_TOKEN"));
    const cJSON *recording = *token ? fallback : track;
    if (!*token)
        token = string(field(track, "TRACK_TOKEN"));
    char buf[33];
    const char *actual_id = track_id(fallback, false, buf);
    if (*actual_id) {
        free(out->id);
        out->id = g_strdup(actual_id);
    }
    /* A partial FALLBACK can split the token and ID across recordings. Only
     * trust the token owner's metadata if its ID matches and no text was lost. */
    if (exact && fallback == single_field(track, "FALLBACK") && *string(single_field(recording, "TRACK_TOKEN")) &&
        !strcmp(out->id, record_id(recording, "SNG_ID", buf))) {
        out->normalise_db = recording_normalise_db(recording);
        out->recording_verified = TRUE;
        const gchar *version = string(single_field(recording, "VERSION"));
        if (*version && !g_str_has_suffix(out->title, version)) out->version = g_strdup(version);
    }
    if (!*token || !client->license || !*client->license) {
        cJSON_Delete(track); geezer_track_clear(out);
        return fail(client, "track has no playback token or account has no media license");
    }
    cJSON *body = cJSON_CreateObject();
    cJSON *media = body ? cJSON_AddArrayToObject(body, "media") : NULL;
    cJSON *item = cJSON_CreateObject();
    cJSON *formats = item ? cJSON_AddArrayToObject(item, "formats") : NULL;
    cJSON *format = cJSON_CreateObject();
    cJSON *tokens = body ? cJSON_AddArrayToObject(body, "track_tokens") : NULL;
    if (!body || !media || !item || !formats || !format || !tokens) {
        cJSON_Delete(body); cJSON_Delete(item); cJSON_Delete(format);
        cJSON_Delete(track); geezer_track_clear(out);
        return fail(client, "out of memory");
    }
    cJSON_AddItemToArray(media, item);
    cJSON_AddItemToArray(formats, format);
    if (!cJSON_AddStringToObject(body, "license_token", client->license) ||
        !cJSON_AddStringToObject(item, "type", "FULL") ||
        !cJSON_AddStringToObject(format, "cipher", "BF_CBC_STRIPE") ||
        !cJSON_AddStringToObject(format, "format", client->format) ||
        !cJSON_AddItemToArray(tokens, cJSON_CreateString(token))) {
        cJSON_Delete(body); cJSON_Delete(track); geezer_track_clear(out);
        return fail(client, "out of memory");
    }
    cJSON *document = request_json_checked(client, "https://media.deezer.com/v1/get_url", body,
                                           NULL, NULL, NULL, 0, &exact, NULL, WIRE_IDS);
    cJSON_Delete(body); cJSON_Delete(track);
    if (!document) {
        geezer_track_clear(out);
        return -1;
    }
    const cJSON *entry = cJSON_GetArrayItem(field(document, "data"), 0);
    const cJSON *error = cJSON_GetArrayItem(field(entry, "errors"), 0);
    if (error) {
        fail(client, "This track or requested audio quality is unavailable for this account");
        cJSON_Delete(document); geezer_track_clear(out);
        return -1;
    }
    const cJSON *resolved_media = cJSON_GetArrayItem(field(entry, "media"), 0);
    const cJSON *source = cJSON_GetArrayItem(field(resolved_media, "sources"), 0);
    const char *url = string(field(source, "url"));
    if (strncmp(url, "https://", 8)) {
        cJSON_Delete(document); geezer_track_clear(out);
        return fail(client, "media service returned no HTTPS stream URL");
    }
    out->media_uri = strdup(url);
    const cJSON *format_value = field(resolved_media, "format");
    /* This request offers exactly one format and has no codec fallback
     * ladder. An omitted format therefore uses that sole request choice;
     * a present unknown format must not be represented as a known codec. */
    const char *actual_format = !format_value || cJSON_IsNull(format_value) ?
        client->format : string(format_value);
    bool known_format = supported_format(actual_format);
    if (known_format) out->media_format = strdup(actual_format);
    out->media_format_reported = exact && known_format && cJSON_IsString(single_field(resolved_media, "format"));
    cJSON_Delete(document);
    if (!out->media_uri || (known_format && !out->media_format)) {
        geezer_track_clear(out);
        return fail(client, "out of memory");
    }
    return 0;
}

static int hex_digit(unsigned char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static char *decode_query(const char *input)
{
    char *output = malloc(strlen(input) + 1);
    if (!output)
        return NULL;
    char *target = output;
    for (const char *p = input; *p && *p != '&' && *p != '#'; ++p) {
        if (*p == '%' && p[1] && p[2] && hex_digit((unsigned char)p[1]) >= 0 && hex_digit((unsigned char)p[2]) >= 0) {
            unsigned char value = (unsigned char)(hex_digit((unsigned char)p[1]) * 16 + hex_digit((unsigned char)p[2]));
            if (!value) { free(output); return NULL; }
            *target++ = (char)value;
            p += 2;
        } else {
            *target++ = *p == '+' ? ' ' : *p;
        }
    }
    *target = '\0';
    return output;
}

static int parse_route(GeezerService *client, const char *input, struct route *route)
{
    memset(route, 0, sizeof(*route));
    const char *path = input ? input : "";
    if (digits(path)) {
        snprintf(route->kind, sizeof(route->kind), "track");
        if (strlen(path) >= sizeof(route->id))
            return fail(client, "track ID too long");
        strcpy(route->id, path);
        return 0;
    }
    if (!strncmp(path, "https://", 8) || !strncmp(path, "http://", 7)) {
        const char *host = strstr(path, "://") + 3;
        const char *slash = strchr(host, '/');
        size_t host_length = slash ? (size_t)(slash - host) : strlen(host);
        if (!((host_length == 14 && !strncmp(host, "www.deezer.com", 14)) ||
              (host_length == 10 && !strncmp(host, "deezer.com", 10))))
            return fail(client, "expected a Deezer URL");
        path = slash ? slash : "";
        /* Public links can include a two-letter locale. */
        if (path[0] == '/' && strlen(path) >= 4 && path[3] == '/' &&
            isalpha((unsigned char)path[1]) && isalpha((unsigned char)path[2]))
            path += 3;
    }
    while (*path == '/') ++path;
    const char *query = strchr(path, '?');
    size_t length = query ? (size_t)(query - path) : strcspn(path, "#");
    char *copy = strndup(path, length);
    if (!copy)
        return fail(client, "out of memory");
    char *save = NULL;
    char *part = strtok_r(copy, "/", &save);
    char *slots[] = {route->kind, route->id, route->action};
    size_t sizes[] = {sizeof(route->kind), sizeof(route->id), sizeof(route->action)};
    for (size_t i = 0; part && i < 3; ++i) {
        if (strlen(part) >= sizes[i]) {
            free(copy);
            return fail(client, "path component too long");
        }
        strcpy(slots[i], part);
        part = strtok_r(NULL, "/", &save);
    }
    free(copy);
    if (part || (!strcmp(route->kind, "flow") && !geezer_flow_path_valid(input)) ||
        (!strcmp(route->kind, "mix") && !geezer_track_mix_path_valid(input)) ||
        (!strcmp(route->kind, "smart") && !geezer_smart_path_valid(input)) ||
        (!strcmp(route->kind, "artist") && *route->action &&
         strcmp(route->action, "top") && strcmp(route->action, "related") &&
         strcmp(route->action, "radio")))
        return fail(client, "unsupported path");
    if (!strcmp(route->kind, "search")) {
        const char *q = query ? query + 1 : "";
        while (*q && strncmp(q, "q=", 2)) {
            q = strchr(q, '&');
            if (!q) break;
            ++q;
        }
        route->query = decode_query(q && !strncmp(q, "q=", 2) ? q + 2 : "");
        if (!route->query)
            return fail(client, "invalid search query");
    }
    return 0;
}

/* Reserve a bounded local window once, rather than potentially moving a
 * growing array on every row. Zeroed unused slots are safe on early failure. */
static int reserve_buffer(GeezerService *client, GeezerListing *listing, size_t count)
{
    listing->entries = g_try_new0(GeezerEntry, count);
    if (!listing->entries) return fail(client, "out of memory");
    listing->buffered = count;
    return 0;
}

/* Take the generated artwork URI, leaving the caller to free it only if
 * listing growth fails before the transfer. Other text is borrowed. */
static int add_entry(GeezerService *client, GeezerListing *listing,
                     const char *path, const char *title,
                     const char *subtitle, const char *detail, char **art_uri)
{
    if (listing->length >= MAX_TRACKS)
        return fail(client, "listing exceeds %u entries", MAX_TRACKS);
    if (listing->length >= listing->buffered) {
        GeezerEntry *items = realloc(listing->entries, (listing->length + 1) * sizeof(*items));
        if (!items) return fail(client, "out of memory");
        listing->entries = items;
    }
    GeezerEntry *item = &listing->entries[listing->length];
    memset(item, 0, sizeof(*item));
    item->path = strdup(path);
    item->title = strdup(title ? title : "");
    item->subtitle = strdup(subtitle ? subtitle : "");
    item->detail = strdup(detail ? detail : "");
    item->art_uri = art_uri && *art_uri ? g_steal_pointer(art_uri) : strdup("");
    if (!item->path || !item->title || !item->subtitle || !item->detail || !item->art_uri) {
        free(item->path);
        free(item->title); free(item->subtitle); free(item->detail);
        free(item->art_uri);
        memset(item, 0, sizeof(*item));
        return fail(client, "out of memory");
    }
    ++listing->length;
    return 0;
}

static int static_menu(GeezerService *client, const struct route *route, GeezerListing *listing)
{
    bool genre = !strcmp(route->kind, "genre");
    if (genre && digits(route->id) && !*route->action) {
        const char *genre_actions[] = {"radios", "artists"};
        const char *genre_titles[] = {"Radios", "Artists"};
        const char *genre_descriptions[] = {"Radio mixes in this genre", "Discover artists in this genre"};
        for (size_t i = 0; i < G_N_ELEMENTS(genre_actions); ++i) {
            char *path = format_string("/%s/%s/%s", route->kind, route->id, genre_actions[i]);
            int result = path ? add_entry(client, listing, path, genre_titles[i], genre_descriptions[i], "", NULL) : fail(client, "out of memory");
            free(path);
            if (result < 0)
                return -1;
        }
        return 1;
    }
    return 0;
}

static int request_recents_page(GeezerService *client, size_t offset, struct page *page)
{
    page->kind = ITEM_TRACK;
    page->pageable = false;
    /* This route is a single snapshot, not a paginated endpoint. In
     * particular, a later offset must not refetch and append its prefix. */
    if (offset) {
        page->document = page->array = cJSON_CreateArray();
        return page->document ? 0 : fail(client, "out of memory");
    }
    if (service_client_auth(client) < 0) return -1;
    if (!geezer_service_playlist_user_matches(client, client->expected_id))
        return fail(client, "Cannot verify the listening history account");
    cJSON *body = cJSON_CreateObject();
    if (!body || !cJSON_AddNumberToObject(body, "nb", GEEZER_RECENTS_MAX_ITEMS)) {
        cJSON_Delete(body);
        return fail(client, "out of memory");
    }
    page->document = gateway(client, "user.getSongsHistory", body);
    cJSON_Delete(body);
    if (!page->document) return -1;
    const cJSON *results = field(page->document, "results");
    page->array = field(results, "data");
    if (!cJSON_IsObject(page->document) || !cJSON_IsObject(results) ||
        !cJSON_IsArray(page->array)) {
        fail(client, "Deezer returned an invalid listening-history list");
        goto error;
    }
    size_t count = 0;
    for (cJSON *item = page->array->child, *next; item; item = next) {
        next = item->next;
        if (cancelled(client)) {
            fail(client, "request cancelled");
            goto error;
        }
        /* Validate every supplied row before returning any entries, including
         * excess rows. Both browse and collect then use the same positive,
         * exact ID rules instead of rounding a fractional numeric ID. */
        char buf[33];
        if (!cJSON_IsObject(item) || !*track_id(item, false, buf)) {
            fail(client, "A listening-history entry has no valid track ID");
            goto error;
        }
        /* This cap is our UI/work bound. The provider may oversupply;
         * retain its prefix and duplicate occurrences without deduplication,
         * timestamp reconstruction or requests for another page. */
        if (count++ >= GEEZER_RECENTS_MAX_ITEMS)
            cJSON_Delete(cJSON_DetachItemViaPointer(page->array, item));
    }
    page->total = MIN(count, GEEZER_RECENTS_MAX_ITEMS);
    return 0;
error:
    cJSON_Delete(page->document);
    memset(page, 0, sizeof *page);
    return -1;
}

static size_t page_total(const cJSON *results)
{
    int64_t total = integer(field(results, "total"));
    if (total < 0) total = integer(field(results, "TOTAL"));
    return total >= 0 ? (size_t)total : 0;
}

static bool artist_radio(const struct route *route)
{
    return !strcmp(route->kind, "artist") && !strcmp(route->action, "radio") && geezer_canonical_id_valid(route->id);
}

/* pageProfile may omit DATA, but every supplied identity must agree. */
static bool profile_matches(const GeezerService *client, const cJSON *results)
{
    const cJSON *profile = single_field(results, "DATA");
    const cJSON *user = single_field(profile, "USER_ID"), *alias = single_field(profile, "id");
    char buf[33];
    return (!profile || cJSON_IsObject(profile)) && (!user || !strcmp(client->user_id, decimal_id(user, buf))) &&
        (!alias || !strcmp(client->user_id, decimal_id(alias, buf)));
}

static bool count_is(const cJSON *value, gint64 count);

static int request_page(GeezerService *client, const struct route *route,
                        size_t offset, size_t limit, struct page *page, bool *check_exact)
{
    memset(page, 0, sizeof(*page));
    if (!strcmp(route->kind, "recents")) {
        if (*route->id || *route->action)
            return fail(client, "unsupported or incomplete Deezer path");
        return request_recents_page(client, offset, page);
    }
    page->kind = ITEM_TRACK;
    const char *kind = route->kind, *id = route->id, *action = route->action;
    if (!strcmp(kind, "track")) {
        if (!*id) return fail(client, "invalid track ID list");
        if (service_client_auth(client) < 0) return -1;
        page->document = track_list(client, id, NULL);
        if (!page->document) return -1;
        page->array = field(field(page->document, "results"), "data");
        page->local_slice = true;
        /* A local slice must not hide a bad identity in the requested batch. */
        const cJSON *item;
        cJSON_ArrayForEach(item, page->array) {
            char buf[33];
            if (++page->total > MAX_TRACKS || !*record_id(item, "SNG_ID", buf)) {
                cJSON_Delete(page->document);
                return fail(client, "invalid track list");
            }
        }
        return 0;
    }
    page->pageable = true;
    cJSON *body = NULL;
    double requested_count = (double)limit;
    const char *method = NULL;
    const char *array_path = "data";
    char *public_url = NULL;
    bool invalid = false;
    bool mix = !strcmp(kind, "mix"), mix_exact = false, search_exact = false;
    if (!strcmp(kind, "genre")) {
        page->pageable = false;
        page->local_slice = true;
        if (!*id) {
            page->kind = ITEM_GENRE;
            public_url = strdup("https://api.deezer.com/genre");
        } else if (digits(id) && (!strcmp(action, "artists") || !strcmp(action, "radios"))) {
            page->kind = !strcmp(action, "artists") ? ITEM_ARTIST : ITEM_RADIO;
            public_url = format_string("https://api.deezer.com/genre/%s/%s", id, action);
        } else invalid = true;
    } else if (!strcmp(kind, "radio") && !*id) {
        page->kind = ITEM_RADIO;
        page->pageable = false;
        page->local_slice = true;
        public_url = strdup("https://api.deezer.com/radio");
    } else if (artist_radio(route)) {
        page->pageable = false; /* A second request is a new mix, not a continuation page. */
        public_url = format_string("https://api.deezer.com/artist/%s/radio?limit=%zu", id, MIN(limit, PAGE_SIZE));
    } else {
        if (service_client_auth(client) < 0) return -1;
        if (!strcmp(kind, "loved") && !client->playlist_account_exact)
            return fail(client, "Cannot verify the Saved Tracks playlist");
        body = cJSON_CreateObject();
        if (!body) goto memory;
        if (!strcmp(kind, "loved")) {
            method = "playlist.getSongs";
            if (!cJSON_AddStringToObject(body, "playlist_id", client->loved_id)) goto memory;
        } else if (mix) {
            method = "song.getSearchTrackMix";
            page->pageable = false;
            check_exact = &mix_exact;
            if (!cJSON_AddStringToObject(body, "sng_id", id) ||
                !cJSON_AddBoolToObject(body, "start_with_input_track", true)) goto memory;
        } else if (!strcmp(kind, "flow")) {
            method = "radio.getUserRadio";
            page->pageable = false;
            if (!cJSON_AddStringToObject(body, "user_id", client->user_id) ||
                (*id && !cJSON_AddStringToObject(body, "config_id", id))) goto memory;
        } else if (!strcmp(kind, "artists") || !strcmp(kind, "albums")) {
            method = "deezer.pageProfile";
            array_path = kind;
            page->kind = !strcmp(kind, "artists") ? ITEM_ARTIST : ITEM_ALBUM;
            if (!cJSON_AddStringToObject(body, "user_id", client->user_id) ||
                !cJSON_AddStringToObject(body, "tab", kind)) goto memory;
        } else if (!strcmp(kind, "search")) {
            check_exact = &search_exact;
            const char *output = NULL;
            if (!strcmp(id, "track")) { output = "TRACK"; page->kind = ITEM_TRACK; }
            else if (!strcmp(id, "artist")) { output = "ARTIST"; page->kind = ITEM_ARTIST; }
            else if (!strcmp(id, "album")) { output = "ALBUM"; page->kind = ITEM_ALBUM; }
            else if (!strcmp(id, "playlist")) { output = "PLAYLIST"; page->kind = ITEM_PLAYLIST; }
            else if (!strcmp(id, "radio")) { output = "RADIO"; page->kind = ITEM_RADIO; }
            if (!output || !route->query || !*route->query) invalid = true;
            else {
                method = "search.music";
                if (!cJSON_AddStringToObject(body, "query", route->query) ||
                    !cJSON_AddStringToObject(body, "filter", "ALL") ||
                    !cJSON_AddStringToObject(body, "output", output)) goto memory;
            }
        } else if (!strcmp(kind, "artist") && digits(id) && !strcmp(action, "top")) {
            /* Literal member names need no separate allocation. With this
             * non-NULL parent, AddItemToObjectCS either owns the new value or
             * receives NULL after its allocation failed; no orphan remains. */
            if (!cJSON_AddItemToObjectCS(body, "ART_ID", numeric_id(id))) goto memory;
            method = "artist.getTopTrack";
            page->pageable = false;
            page->local_slice = true;
            requested_count = 100; /* The endpoint does not page. */
        } else if (!strcmp(kind, "album") && digits(id)) {
            method = "song.getListByAlbum";
            page->pageable = false;
            page->local_slice = true;
            if (!cJSON_AddItemToObjectCS(body, "ALB_ID", numeric_id(id))) goto memory;
            requested_count = -1;
        } else if (!strcmp(kind, "smart")) {
            method = "deezer.pageSmartTracklist";
            page->pageable = false;
            page->local_slice = true;
            requested_count = SMART_TRACK_LIMIT;
            if (!cJSON_AddStringToObject(body, "SMARTTRACKLIST_ID", id)) goto memory;
        } else if (!strcmp(kind, "playlist") && digits(id)) {
            method = "playlist.getSongs";
            if (!cJSON_AddStringToObject(body, "playlist_id", id)) goto memory;
        } else if (!strcmp(kind, "radio") && digits(id)) {
            method = "radio.getSongs";
            page->pageable = false;
            if (!cJSON_AddItemToObjectCS(body, "RADIO_ID", numeric_id(id))) goto memory;
        } else invalid = true;
    }
    if (invalid || (!method && !public_url)) {
        free(public_url); cJSON_Delete(body);
        return fail(client, "unsupported or incomplete Deezer path");
    }
    /* Choose pagination before creating its JSON values. This avoids replacing
     * freshly allocated nodes and keeps every allocation owned on failure.
     * Locally sliced endpoints always request their complete list from zero. */
    if (body && !mix && (!cJSON_AddNumberToObject(body, "start", page->local_slice ? 0 : (double)offset) ||
                         !cJSON_AddNumberToObject(body, "nb", requested_count))) goto memory;
    page->document = public_url ? request_json(client, public_url, NULL, NULL) :
        gateway_checked(client, method, body, check_exact);
    free(public_url);
    cJSON_Delete(body);
    if (!page->document)
        return -1;
    cJSON *results = method ? field(page->document, "results") : page->document;
    if (!strcmp(array_path, "artists") || !strcmp(array_path, "albums")) {
        if (!profile_matches(client, results)) {
            cJSON_Delete(page->document);
            return fail(client, "Deezer returned a different favourites profile");
        }
        results = field(field(results, "TAB"), array_path);
    }
    if (!strcmp(kind, "smart")) {
        const cJSON *data = single_field(results, "DATA");
        results = field(results, "SONGS");
        size_t count = (size_t)cJSON_GetArraySize(field(results, "data"));
        if (strcmp(string(single_field(data, "SMARTTRACKLIST_ID")), id) ||
            count > SMART_TRACK_LIMIT || page_total(results) > count) {
            cJSON_Delete(page->document);
            return fail(client, "Deezer returned an incomplete or different personalised mix");
        }
    }
    page->array = field(results, "data");
    if (mix) {
        /* One fresh batch, not a cursor. Never replace the queue with a different seed. */
        const cJSON *seed = cJSON_GetArrayItem(page->array, 0);
        char buf[33];
        if (!mix_exact || page->array != single_field(single_field(page->document, "results"), "data") ||
            !cJSON_IsArray(page->array) || cJSON_GetArraySize(page->array) > (int)PAGE_SIZE ||
            !seed || strcmp(track_id(seed, false, buf), id) || track_unavailable(seed, NULL, 0)) {
            cJSON_Delete(page->document);
            return fail(client, "Deezer could not start a mix with this track");
        }
    }
    if (!strcmp(kind, "search")) {
        const cJSON *section = single_field(page->document, "results");
        bool exact = search_exact && page->array == single_field(section, "data");
        const cJSON *start = single_field(results, "start");
        if (start && (!exact || !count_is(start, offset))) {
            cJSON_Delete(page->document);
            return fail(client, "Deezer returned an inconsistent search offset");
        }
        page->positioned = start != NULL;
        page->playlist_exact = page->kind == ITEM_PLAYLIST && exact;
    }
    page->total = page_total(results);
    if (!cJSON_IsArray(page->array) || (artist_radio(route) &&
        (!gateway_error_clear(results) || cJSON_GetArraySize(page->array) > (int)MIN(limit, PAGE_SIZE)))) {
        cJSON_Delete(page->document);
        memset(page, 0, sizeof(*page));
        return fail(client, "Deezer returned no list data");
    }
    return 0;
memory:
    free(public_url);
    cJSON_Delete(body);
    return fail(client, "out of memory");
}

enum saved_extent { SAVED_UNKNOWN, SAVED_END, SAVED_MORE, SAVED_INVALID };
static enum saved_extent saved_page_extent(const struct page *page, const char *tab,
                                            size_t offset, size_t count, gint64 *expected_total);

static int favourite_category(GeezerService *client, const struct favourite_kind *kind,
                               GHashTable *paths, size_t *raw_count)
{
    struct route route = {0};
    g_strlcpy(route.kind, kind->route, sizeof route.kind);
    size_t offset = 0;
    gint64 expected_total = -1;
    bool promised = false;
    for (;;) {
        struct page page;
        bool exact = false;
        if (request_page(client, &route, offset, PAGE_SIZE, &page, &exact) < 0) return -1;
        int result = 0;
        size_t count = (size_t)cJSON_GetArraySize(page.array);
        enum saved_extent extent = exact ?
            saved_page_extent(&page, kind->route, offset, count, &expected_total) : SAVED_INVALID;
        if (extent == SAVED_INVALID || (promised && !count))
            result = fail(client, "Deezer returned an incomplete or inconsistent favourites list");
        else if (expected_total > GEEZER_FAVOURITES_MAX_ITEMS || count > GEEZER_FAVOURITES_MAX_ITEMS - *raw_count)
            result = fail(client, "Favourites exceed the %u-entry limit", GEEZER_FAVOURITES_MAX_ITEMS);
        guint known = g_hash_table_size(paths);
        if (!result) {
            const cJSON *item;
            cJSON_ArrayForEach(item, page.array) {
                const cJSON *primary = single_field(item, kind->id_key), *alias = single_field(item, "id");
                char buf[33], alt[33];
                const char *id = entity_id(primary ? primary : alias, buf);
                id += strspn(id, "0");
                const char *other = primary && alias ? entity_id(alias, alt) : id;
                if (!*id || strcmp(id, other + strspn(other, "0"))) {
                    result = fail(client, "Deezer returned an invalid favourite identity");
                    break;
                }
                g_hash_table_add(paths, g_strdup_printf("/%s/%s", kind->kind, id));
            }
        }
        cJSON_Delete(page.document);
        if (cancelled(client)) return fail(client, "request cancelled");
        if (result < 0) return result;
        if (offset && count && g_hash_table_size(paths) == known)
            return fail(client, "Deezer favourites pagination did not advance");
        *raw_count += count;
        offset += count;
        promised = extent == SAVED_MORE;
        if (extent == SAVED_END || (extent == SAVED_UNKNOWN && count < PAGE_SIZE)) return 0;
    }
}

static void duration_text(int64_t seconds, char *output, size_t size)
{
    if (seconds < 0)
        *output = '\0';
    else if (seconds >= 3600)
        snprintf(output, size, "%" PRId64 ":%02" PRId64 ":%02" PRId64,
                 seconds / 3600, seconds / 60 % 60, seconds % 60);
    else
        snprintf(output, size, "%" PRId64 ":%02" PRId64, seconds / 60, seconds % 60);
}

/* Keep the displayed credit and its link from the same provider record. */
static struct artist_ref entry_artist(const cJSON *object)
{
    const cJSON *artist = field(object, "artist"), *first = cJSON_GetArrayItem(field(object, "ARTISTS"), 0);
    struct artist_ref credits[] = {
        {string(field(object, "ART_NAME")), field(object, "ART_ID")},
        {string(field(artist, "name")), field(artist, "id")},
        {string(field(first, "ART_NAME")), field(first, "ART_ID")}
    };
    struct artist_ref fallback = {"", NULL};
    for (size_t i = 0; i < G_N_ELEMENTS(credits); ++i) {
        char buf[33];
        if (!*entity_id(credits[i].id, buf)) credits[i].id = NULL;
        if (*credits[i].name) return credits[i];
        if (!fallback.id) fallback = credits[i];
    }
    return fallback;
}

static gchar *credit_artist_path(const cJSON *object, gboolean public_fields)
{
    char *path = entity_path("artist", field(object, public_fields ? "id" : "ART_ID"));
    gchar *canonical = geezer_service_favourite_path(path);
    free(path);
    return canonical;
}

static gint credit_role(const cJSON *object, gboolean public_fields)
{
    if (public_fields) {
        const char *role = string(field(object, "role"));
        if (!strcmp(role, "Main")) return 0;
        if (!strcmp(role, "Featured")) return 5;
        return -1;
    }
    const cJSON *value = field(object, "ROLE_ID");
    gint64 role = integer(value);
    return role >= 0 && role <= G_MAXINT &&
        (!cJSON_IsNumber(value) || value->valuedouble == (double)role) ? (gint)role : -1;
}

static gboolean credit_name_valid(const char *name)
{
    gsize bytes = strnlen(name, MAX_ARTIST_NAME_BYTES + 1u);
    if (!bytes || bytes > MAX_ARTIST_NAME_BYTES || !g_utf8_validate(name, (gssize)bytes, NULL)) return FALSE;
    for (const char *p = name; *p; p = g_utf8_next_char(p))
        if (!g_unichar_isspace(g_utf8_get_char(p))) return TRUE;
    return FALSE;
}

/* TRUE establishes a complete, nonempty roster of valid names. A name may
 * lack an identity: it remains displayable, but cannot be subtracted by name.
 * Stable ordering and identity deduplication happen once on the worker. */
static gboolean artist_credits(const cJSON *array, gboolean public_fields,
                                GeezerArtistCredit **out, gsize *length)
{
    *out = NULL;
    *length = 0;
    if (!cJSON_IsArray(array) || !cJSON_GetArraySize(array)) return FALSE;
    gboolean complete = (guint)cJSON_GetArraySize(array) <= MAX_ARTIST_CREDITS;
    gboolean ordered = !public_fields;
    GArray *credits = g_array_new(FALSE, FALSE, sizeof(GeezerArtistCredit));
    GHashTable *identities = g_hash_table_new(g_str_hash, g_str_equal);
    guint inspected = 0;
    const cJSON *item;
    cJSON_ArrayForEach(item, array) {
        if (++inspected > MAX_ARTIST_CREDITS) break;
        const char *name = string(field(item, public_fields ? "name" : "ART_NAME"));
        if (!cJSON_IsObject(item) || !credit_name_valid(name)) {
            complete = FALSE;
            continue;
        }
        GeezerArtistCredit credit = {
            .name = g_strdup(name),
            .path = credit_artist_path(item, public_fields),
            .role = credit_role(item, public_fields)
        };
        gint64 order = integer(field(item, "ARTISTS_SONGS_ORDER"));
        const cJSON *order_value = field(item, "ARTISTS_SONGS_ORDER");
        if (order > 0 && (guint64)order <= G_MAXUINT &&
            (!cJSON_IsNumber(order_value) || order_value->valuedouble == (double)order))
            credit.order = (guint)order;
        if (!credit.order) ordered = FALSE;
        if (credit.path && g_hash_table_contains(identities, credit.path)) {
            g_free(credit.name); g_free(credit.path);
            continue;
        }
        if (credit.path) g_hash_table_add(identities, credit.path);
        g_array_append_val(credits, credit);
    }
    g_hash_table_unref(identities);
    /* Insertion sort preserves source order for equal orders. If any order
     * is absent/invalid, preserve the array's source order for the whole list. */
    if (ordered) {
        for (guint i = 1; i < credits->len; ++i) {
            GeezerArtistCredit value = g_array_index(credits, GeezerArtistCredit, i);
            guint position = i;
            while (position && g_array_index(credits, GeezerArtistCredit, position - 1).order > value.order) {
                g_array_index(credits, GeezerArtistCredit, position) =
                    g_array_index(credits, GeezerArtistCredit, position - 1);
                --position;
            }
            g_array_index(credits, GeezerArtistCredit, position) = value;
        }
    }
    *length = credits->len;
    *out = (GeezerArtistCredit *)g_array_free(credits, FALSE);
    return complete && *length > 0;
}

static gboolean simple_album_header(GeezerListing *out, const cJSON *object)
{
    gboolean known = artist_credits(field(object, "contributors"), TRUE,
                                    &out->album_artists, &out->n_album_artists);
    /* The fallback preserves a readable header, but a lone primary object
     * cannot establish that an album has no second main artist. */
    if (!out->n_album_artists) {
        const cJSON *artist = field(object, "artist");
        const char *name = string(field(artist, "name"));
        if (credit_name_valid(name)) {
            out->album_artists = g_new0(GeezerArtistCredit, 1);
            out->n_album_artists = 1;
            out->album_artists[0].name = g_strdup(name);
            out->album_artists[0].path = credit_artist_path(artist, TRUE);
            out->album_artists[0].role = 0;
        }
    }
    gchar *primary = geezer_service_favourite_path(out->artist_path);
    gboolean ordinary = known && primary &&
        strcmp(string(field(object, "record_type")), "compile") &&
        strcmp(string(field(object, "record_type")), "bundle");
    guint leads = 0;
    for (gsize i = 0; i < out->n_album_artists; ++i) {
        const GeezerArtistCredit *artist = &out->album_artists[i];
        if (!artist->path || (artist->role != 0 && artist->role != 5)) ordinary = FALSE;
        if (artist->role == 0) {
            ++leads;
            if (g_strcmp0(primary, artist->path)) ordinary = FALSE;
        }
    }
    if (primary) {
        g_free(out->artist_path);
        out->artist_path = primary;
    }
    return ordinary && leads == 1;
}

struct album_artists_summary {
    gchar *primary;
    gboolean known, extra;
};

/* Summarize the complete response before local slicing is discarded. Retain
 * only one common primary identity and two flags across the optional header
 * request, so a slow header does not keep the full album JSON alive. */
static struct album_artists_summary album_artist_summary(GeezerService *client,
                                                          const cJSON *tracks)
{
    struct album_artists_summary summary = {.known = TRUE};
    const cJSON *item;
    cJSON_ArrayForEach(item, tracks) {
        if (cancelled(client)) { summary.known = FALSE; break; }
        char *raw_primary = entity_path("artist", entry_artist(item).id);
        gchar *primary = geezer_service_favourite_path(raw_primary);
        free(raw_primary);
        if (!summary.primary) summary.primary = g_strdup(primary);
        gboolean same_primary = primary && !g_strcmp0(primary, summary.primary);
        g_free(primary);
        const cJSON *artists = field(item, "ARTISTS");
        gint length = cJSON_GetArraySize(artists);
        gboolean known = cJSON_IsArray(artists) && length > 0 && length <= (gint)MAX_ARTIST_CREDITS;
        gboolean includes_primary = FALSE;
        const cJSON *artist;
        cJSON_ArrayForEach(artist, artists) {
            if (!known) break;
            gchar *path = credit_artist_path(artist, FALSE);
            gint role = credit_role(artist, FALSE);
            if (!path || !credit_name_valid(string(field(artist, "ART_NAME"))) ||
                (role != 0 && role != 5)) known = FALSE;
            if (path && !g_strcmp0(path, summary.primary)) includes_primary = TRUE;
            else summary.extra = TRUE;
            g_free(path);
        }
        if (!same_primary || !known || !includes_primary) {
            summary.known = FALSE;
            break;
        }
    }
    return summary;
}

static GeezerReleaseKind album_release_kind(const cJSON *object)
{
    const cJSON *subtypes = field(object, "SUBTYPES");
    if (cJSON_IsTrue(field(subtypes, "isCompilation"))) return GEEZER_RELEASE_COMPILATION;
    if (cJSON_IsTrue(field(subtypes, "isLive"))) return GEEZER_RELEASE_LIVE_ALBUM;
    return GEEZER_RELEASE_ALBUM;
}

static GeezerReleaseKind release_kind(const cJSON *object)
{
    const char *record = string(field(object, "record_type"));
    if (*record) {
        if (!strcmp(record, "album")) return album_release_kind(object);
        if (!strcmp(record, "single")) return GEEZER_RELEASE_SINGLE;
        if (!strcmp(record, "ep")) return GEEZER_RELEASE_EP;
        if (!strcmp(record, "compile")) return GEEZER_RELEASE_COMPILATION;
        if (!strcmp(record, "bundle")) return GEEZER_RELEASE_BUNDLE;
        /* A new explicit public type must remain visible in All, rather than
         * being silently classified as an album through a numeric fallback. */
        return GEEZER_RELEASE_UNKNOWN;
    }
    const cJSON *value = field(object, "TYPE");
    gint64 type = integer(value);
    if (cJSON_IsNumber(value)) {
        if ((double)type != value->valuedouble) return GEEZER_RELEASE_UNKNOWN;
    } else if (!cJSON_IsString(value) || !digits(value->valuestring)) {
        return GEEZER_RELEASE_UNKNOWN;
    }
    /* Deezer's private discography TYPE is distinct from entity kind and the
     * unrelated playlist TYPE field: 0 single, 1 album, 2 compilation, 3 EP,
     * 4 bundle. Missing or unfamiliar values deliberately remain unknown. */
    switch (type) {
    case 0: return GEEZER_RELEASE_SINGLE;
    case 1: return album_release_kind(object);
    case 2: return GEEZER_RELEASE_COMPILATION;
    case 3: return GEEZER_RELEASE_EP;
    case 4: return GEEZER_RELEASE_BUNDLE;
    default: return GEEZER_RELEASE_UNKNOWN;
    }
}

static void entry_detail(const cJSON *object, enum item_kind kind, char *output, size_t size)
{
    *output = '\0';
    if (kind == ITEM_TRACK) {
        int64_t seconds = integer(field(object, "DURATION"));
        if (seconds < 0) seconds = integer(field(object, "duration"));
        duration_text(seconds, output, size);
    } else if (kind == ITEM_ALBUM || kind == ITEM_PLAYLIST) {
        int64_t count = -1;
        for (size_t i = 0; track_count_keys[i] && count < 0; ++i)
            count = integer(field(object, track_count_keys[i]));
        if (count >= 0) snprintf(output, size, "%" PRId64 " track%s", count, count == 1 ? "" : "s");
    } else if (kind == ITEM_ARTIST) {
        int64_t fans = integer(field(object, "NB_FAN"));
        if (fans < 0) fans = integer(field(object, "nb_fan"));
        if (fans >= 0)
            snprintf(output, size, "%" PRId64 " fan%s", fans, fans == 1 ? "" : "s");
    }
}

static const char *smart_title(const cJSON *data)
{
    /* Daily mixes share the same TITLE; the generated name distinguishes them. */
    const char *title = string(field(data, "AUTO_GENERATED_TITLE"));
    return credit_name_valid(title) ? title : string(field(data, "TITLE"));
}

static char *smart_artwork(const cJSON *data)
{
    const cJSON *variants = field(field(data, "TEMPLATE_IMAGE"), "VARIANTS"), *variant, *source;
    const char *plain = NULL;
    cJSON_ArrayForEach(variant, variants) {
        const cJSON *size = field(field(variant, "SIZES"), "340x340");
        cJSON_ArrayForEach(source, field(size, "SRCS")) {
            const char *uri = string(source);
            if (!geezer_template_image_valid(uri)) continue;
            if (cJSON_IsTrue(field(variant, "TITLE_EMBEDDED"))) return g_strdup(uri);
            if (!plain) plain = uri;
            break;
        }
    }
    if (plain) return g_strdup(plain);
    const cJSON *cover = field(data, "COVER");
    const char *type = string(field(cover, "TYPE")), *hash = string(field(cover, "MD5"));
    if (!*type) type = "cover";
    return image_category(type) && geezer_image_id_valid(hash) ? format_image_url(type, hash, 128) : NULL;
}

static char *entry_artwork(const cJSON *object, enum item_kind kind)
{
    const char *category = "", *hash = "";
    if (kind == ITEM_TRACK || kind == ITEM_ALBUM) {
        category = "cover";
        hash = string(field(object, "ALB_PICTURE"));
    } else if (kind == ITEM_ARTIST) {
        category = "artist";
        hash = string(field(object, "ART_PICTURE"));
    } else if (kind == ITEM_PLAYLIST) {
        category = string(field(object, "PICTURE_TYPE"));
        if (!*category) category = "playlist";
        hash = string(field(object, "PLAYLIST_PICTURE"));
    }
    if (entry_image_valid(kind, category, hash)) return format_image_url(category, hash, 128);
    /* Album pictures in public track objects are nested under album. */
    const cJSON *picture = kind == ITEM_TRACK ? track_album(object) : object;
    const char *cover_keys[] = {"cover_medium", "cover_small", "cover_big", "cover_xl", "cover"};
    const char *picture_keys[] = {"picture_medium", "picture_small", "picture_big", "picture_xl", "picture"};
    const char *const *keys = kind == ITEM_TRACK || kind == ITEM_ALBUM ? cover_keys : picture_keys;
    struct image_id image;
    for (size_t i = 0; i < G_N_ELEMENTS(cover_keys); ++i)
        if (image_parts(string(field(picture, keys[i])), kind, &image))
            return format_image_url(image.category, image.hash, 128);
    return strdup("");
}

static int add_album_card(GeezerService *client, GeezerListing *out, const char *path, const char *title,
                          struct artist_ref artist, const char *date, char **art, GeezerReleaseKind kind)
{
    g_autofree gchar *label = geezer_release_date_label(date);
    if (add_entry(client, out, path, title && *title ? title : "Untitled album", artist.name, label, art) < 0) return -1;
    GeezerEntry *entry = &out->entries[out->length - 1];
    entry->kind = GEEZER_ENTITY_ALBUM;
    entry->release_kind = kind;
    entry->play_path = g_strdup(path);
    entry->release_date = g_strdup(date);
    entry->artist_path = entity_path("artist", artist.id);
    return 0;
}

static bool canonical_album_id(const cJSON *value, char id[33])
{
    char buf[33];
    const char *text = entity_id(value, buf);
    g_strlcpy(id, text + strspn(text, "0"), 33);
    return *id != '\0';
}


static int home_albums(GeezerService *client, size_t offset, size_t limit, GeezerListing *out)
{
    struct page page = {0};
    if (request_recents_page(client, offset, &page) < 0) return -1;
    /* Only the first distinct IDs get slots. Borrow album metadata from the
     * whole snapshot before applying title fallbacks or formatting dates. */
    struct home_album {
        char id[33];
        const char *title, *date;
        struct artist_ref artist;
        char *art;
    } albums[GEEZER_HOME_MAX_ITEMS] = {0};
    limit = MIN(limit, G_N_ELEMENTS(albums));
    size_t count = 0;
    int result = 0;
    const cJSON *track;
    cJSON_ArrayForEach(track, page.array) {
        const cJSON *album = field(track, "album");
        const cJSON *flat_id = field(track, "ALB_ID"), *nested_id = field(album, "id");
        char flat[33], nested[33];
        canonical_album_id(flat_id, flat);
        canonical_album_id(nested_id, nested);
        const char *id = *flat ? flat : nested;
        if (!*id) continue;
        if (*flat && nested_id && strcmp(flat, nested)) album = NULL;
        const cJSON *flat_album = !flat_id || *flat ? track : NULL;
        size_t i = 0;
        while (i < count && strcmp(albums[i].id, id)) ++i;
        if (i == limit) continue;
        struct home_album *card = &albums[i];
        if (i == count) { g_strlcpy(card->id, id, sizeof card->id); ++count; }
        if (!card->title || !*card->title) {
            const char *title = string(field(flat_album, "ALB_TITLE"));
            card->title = *title ? title : string(field(album, "title"));
        }
        if (!card->date) card->date = provider_release_date(album);
        if (album && (!card->artist.name || !*card->artist.name || !card->artist.id)) {
            struct artist_ref credit = entry_artist(album);
            if ((*credit.name || credit.id) && (!card->artist.name || !*card->artist.name ||
                                                !strcmp(card->artist.name, credit.name))) card->artist = credit;
        }
        if (!card->art || !*card->art) {
            const char *hash = string(field(flat_album, "ALB_PICTURE"));
            if (!*hash && !album) continue;
            free(card->art);
            card->art = geezer_image_id_valid(hash) ? format_image_url("cover", hash, 128) : entry_artwork(album, ITEM_ALBUM);
            if (!card->art) { result = fail(client, "out of memory"); break; }
        }
    }
    for (size_t i = 0; i < count; ++i) {
        struct home_album *card = &albums[i];
        g_autofree gchar *path = g_strconcat("/album/", card->id, NULL);
        if (!result) result = add_album_card(client, out, path, card->title, card->artist,
                                             card->date, &card->art, GEEZER_RELEASE_UNKNOWN);
        free(card->art);
    }
    bool debug = !result && !offset && !g_log_writer_default_would_drop(G_LOG_LEVEL_DEBUG, "geezer-home");
    size_t nested = 0;
    if (debug) cJSON_ArrayForEach(track, page.array) nested += cJSON_IsObject(field(track, "album")) != 0;
    cJSON_Delete(page.document);
    if (debug) g_log("geezer-home", G_LOG_LEVEL_DEBUG, "history_rows=%zu rows_with_album_object=%zu cards=%zu",
                     page.total, nested, out->length);
    return result;
}

static int entry_from_json(GeezerService *client, const cJSON *object,
                           enum item_kind kind, bool public_track, GeezerListing *listing)
{
    static const char *types[] = {"track", "artist", "album", "playlist", "radio", "genre"};
    static const char *ids[] = {NULL, "ART_ID", "ALB_ID", "PLAYLIST_ID", "RADIO_ID", "id"};
    static const char *titles[] = {"SNG_TITLE", "ART_NAME", "ALB_TITLE", "TITLE", "TITLE", "name"};
    static_assert(G_N_ELEMENTS(types) == ITEM_COUNT);
    static_assert(G_N_ELEMENTS(ids) == ITEM_COUNT);
    static_assert(G_N_ELEMENTS(titles) == ITEM_COUNT);
    const cJSON *title = field(object, titles[kind]);
    if (!title) title = field(object, "title");
    if (!title) title = field(object, "name");
    g_autofree char *path = NULL;
    if (kind == ITEM_TRACK) {
        char buf[33];
        const char *id = track_id(object, public_track, buf);
        if (*id) path = format_string("/track/%s", id);
    } else if (kind == ITEM_GENRE) {
        g_autofree char *id = value_string(field(object, "id"));
        if (digits(id)) path = format_string("/genre/%s", id);
    } else {
        const cJSON *id = field(object, ids[kind]);
        path = entity_path(types[kind], id ? id : field(object, "id"));
    }
    if (!path) return fail(client, "list entry has no valid ID");
    g_autofree char *art_uri = entry_artwork(object, kind);
    if (!art_uri) return fail(client, "out of memory");
    if (kind == ITEM_ALBUM)
        return add_album_card(client, listing, path, string(title), entry_artist(object),
                              provider_release_date(object), &art_uri, release_kind(object));
    const char *subtitle = "";
    struct artist_ref artist = {0};
    if (kind == ITEM_TRACK) {
        artist = entry_artist(object);
        subtitle = artist.name;
    } else if (kind == ITEM_PLAYLIST) {
        subtitle = string(field(object, "PARENT_USERNAME"));
        if (!*subtitle) subtitle = string(field(object, "CREATOR_NAME"));
        if (!*subtitle) subtitle = string(field(object, "USERNAME"));
        if (!*subtitle) subtitle = string(field(field(object, "creator"), "name"));
        if (!*subtitle) subtitle = string(field(field(object, "user"), "name"));
    } else if (kind == ITEM_ARTIST)
        subtitle = "Artist";
    else if (kind == ITEM_RADIO)
        subtitle = "Radio mix";
    else if (kind == ITEM_GENRE)
        subtitle = "Explore artists and radios";
    char detail[96];
    entry_detail(object, kind, detail, sizeof(detail));
    const char *display_title = string(title);
    static const char *untitled[] = {"Untitled track", "Unknown artist", NULL,
                                     "Untitled playlist", "Untitled radio", "Unknown genre"};
    static_assert(G_N_ELEMENTS(untitled) == ITEM_COUNT);
    if (!*display_title) display_title = untitled[kind];
    int result = add_entry(client, listing, path, display_title, subtitle, detail, &art_uri);
    if (result == 0) {
        GeezerEntry *entry = &listing->entries[listing->length - 1];
        static const GeezerEntityKind kinds[] = {GEEZER_ENTITY_TRACK, GEEZER_ENTITY_ARTIST,
            GEEZER_ENTITY_ALBUM, GEEZER_ENTITY_PLAYLIST, GEEZER_ENTITY_RADIO, GEEZER_ENTITY_GENRE};
        static_assert(G_N_ELEMENTS(kinds) == ITEM_COUNT);
        entry->kind = kinds[kind];

        if (kind != ITEM_GENRE) {
            entry->play_path = kind == ITEM_ARTIST ? g_strconcat(path, "/top", NULL) : g_strdup(path);
        }
        if (kind == ITEM_TRACK) {
            entry->release_date = g_strdup(provider_release_date(object));
            entry->artist_path = entity_path("artist", artist.id);
            entry->album_path = album_path(object);
            const char *album = track_album_title(object);
            entry->album = *album ? g_strdup(album) : NULL;
        }

    }
    return result;
}

static struct artist_ref catalogue_artist(const cJSON *album)
{
    const cJSON *edges = field(field(album, "contributors"), "edges");
    const cJSON *artist = field(cJSON_GetArrayItem(edges, 0), "node");
    return (struct artist_ref){string(field(artist, "name")), field(artist, "id")};
}

static bool catalogue_date(const cJSON *value, char date[11])
{
    const char *text = string(value);
    size_t length = strnlen(text, 25);
    if (length != 10 && length != 24) return false;
    memcpy(date, text, 10);
    date[10] = '\0';
    if (!geezer_release_date_key(date)) return false;
    if (length == 10) return true;
    /* The catalogue returns YYYY-MM-DDTHH:mm:ss.SSSZ. Validate the entire
     * representation before normalizing it; a plausible prefix is not a date. */
    if (text[10] != 'T' || text[13] != ':' || text[16] != ':' ||
        text[19] != '.' || text[23] != 'Z') return false;
    for (size_t i = 11; i < 23; ++i)
        if (i != 13 && i != 16 && i != 19 && !g_ascii_isdigit(text[i])) return false;
    return (text[11] - '0') * 10 + text[12] - '0' < 24 &&
           (text[14] - '0') * 10 + text[15] - '0' < 60 &&
           (text[17] - '0') * 10 + text[18] - '0' < 60;
}

static bool anonymous_jwt_valid(const char *jwt)
{
    size_t length = strnlen(jwt, 4097);
    if (!length || length > 4096) return false;
    guint separators = 0;
    bool segment = false;
    for (size_t i = 0; i < length; ++i) {
        if (jwt[i] == '.') {
            if (!segment || ++separators > 2) return false;
            segment = false;
        } else {
            if (!g_ascii_isalnum(jwt[i]) && jwt[i] != '-' && jwt[i] != '_') return false;
            segment = true;
        }
    }
    return separators == 2 && segment;
}

static long catalogue_remaining_ms(GeezerService *client, gint64 deadline)
{
    gint64 remaining = deadline - g_get_monotonic_time();
    return !cancelled(client) && remaining > 0 ? (long)(remaining / 1000) : 0;
}

/* The entry parser (or detached-page caller) validated the album path.
 * Match canonical IDs without rewriting that path or assuming reply order. */
static const char *album_card_id(const GeezerEntry *entry)
{
    const char *id = entry->path + strlen("/album/");
    return id + strspn(id, "0");
}

static void enrich_album_cards(GeezerService *client, GeezerListing *listing, bool home)
{
    struct {
        const char *id;
        const cJSON *album;
        char date[11];
        bool conflict;
    } matches[ALBUM_DATE_BATCH_SIZE] = {0};
    size_t count = 0, cap = home ? GEEZER_HOME_MAX_ITEMS : G_N_ELEMENTS(matches);
    for (size_t j = 0; j < listing->length && count < cap; ++j) {
        const GeezerEntry *entry = &listing->entries[j];
        if (home && *entry->subtitle && entry->release_date) continue;
        const char *id = album_card_id(entry);
        size_t i = 0;
        while (i < count && strcmp(matches[i].id, id)) ++i;
        if (i == count) matches[count++].id = id;
    }
    if (!count || cancelled(client)) return;
    char previous_error[sizeof client->error];
    memcpy(previous_error, client->error, sizeof previous_error);
    bool previous_reuse_failed = client->reuse_failed;
    cJSON *body = cJSON_CreateObject(), *auth = NULL, *reply = NULL;
    cJSON *variables = body ? cJSON_AddObjectToObject(body, "variables") : NULL;
    cJSON *ids = variables ? cJSON_AddArrayToObject(variables, "ids") : NULL;
    const char *query = home ? "query GeezerHomeAlbums($ids:[String!]!){albumsByIds(ids:$ids){id releaseDate "
        "contributors(first:1,roles:[MAIN]){edges{node{... on Artist{id name}}}}}}" :
        "query GeezerAlbumDates($ids:[String!]!){albumsByIds(ids:$ids){id releaseDate}}";
    if (!ids || !cJSON_AddStringToObject(body, "query", query)) goto done;
    for (size_t i = 0; i < count; ++i) {
        cJSON *id = cJSON_CreateString(matches[i].id);
        if (!id) goto done;
        if (!cJSON_AddItemToArray(ids, id)) { cJSON_Delete(id); goto done; }
    }
    gint64 deadline = g_get_monotonic_time() + 6 * G_TIME_SPAN_SECOND;
    long remaining = catalogue_remaining_ms(client, deadline);
    if (!remaining) goto done;
    auth = request_json_full(client, ANONYMOUS_AUTH_URL, NULL, NULL, NULL, remaining);
    const char *jwt = string(field(auth, "jwt"));
    remaining = catalogue_remaining_ms(client, deadline);
    if (!remaining || !anonymous_jwt_valid(jwt)) goto done;
    reply = request_json_full(client, CATALOGUE_URL, body, NULL, jwt, remaining);
    if (!catalogue_remaining_ms(client, deadline)) goto done;
    const cJSON *errors = field(reply, "errors");
    const cJSON *albums = field(field(reply, "data"), "albumsByIds");
    if ((errors && (!cJSON_IsArray(errors) || errors->child)) || !cJSON_IsArray(albums) ||
        cJSON_GetArraySize(albums) > (int)cap) goto done;
    const cJSON *album;
    cJSON_ArrayForEach(album, albums) {
        char id[33], date[11];
        if (!canonical_album_id(single_field(album, "id"), id)) continue;
        for (size_t i = 0; i < count; ++i) {
            if (strcmp(matches[i].id, id)) continue;
            bool dated = catalogue_date(field(album, "releaseDate"), date);
            if (!matches[i].album) {
                matches[i].album = album;
                if (dated) memcpy(matches[i].date, date, sizeof date);
            } else if (home || !dated || strcmp(matches[i].date, date)) matches[i].conflict = true;
            break;
        }
    }
    if (!catalogue_remaining_ms(client, deadline)) goto done;
    for (size_t j = 0; j < listing->length; ++j) {
        GeezerEntry *entry = &listing->entries[j];
        const char *id = album_card_id(entry);
        for (size_t i = 0; i < count; ++i) {
            if (strcmp(matches[i].id, id) || !matches[i].album || matches[i].conflict) continue;
            if (*matches[i].date && (!home || !entry->release_date)) {
                g_free(entry->release_date);
                entry->release_date = g_strdup(matches[i].date);
                g_free(entry->detail);
                entry->detail = geezer_release_date_label(entry->release_date);
            }
            if (home && !*entry->subtitle) {
                struct artist_ref credit = catalogue_artist(matches[i].album);
                g_autofree char *path = entity_path("artist", credit.id);
                if (credit_name_valid(credit.name) && (!entry->artist_path || !g_strcmp0(entry->artist_path, path))) {
                    g_free(entry->subtitle);
                    entry->subtitle = g_strdup(credit.name);
                    if (!entry->artist_path) entry->artist_path = g_steal_pointer(&path);
                }
            }
            break;
        }
    }
done:
    cJSON_Delete(reply);
    cJSON_Delete(auth);
    cJSON_Delete(body);
    memcpy(client->error, previous_error, sizeof client->error);
    /* An unrelated anonymous catalogue failure does not invalidate the
     * authenticated session. Cancellation still fails the outer operation. */
    client->reuse_failed = previous_reuse_failed || cancelled(client);
}

static bool count_is(const cJSON *value, gint64 count)
{
    if (cJSON_IsNumber(value)) return value->valuedouble == (double)count;
    char buf[24];
    g_snprintf(buf, sizeof buf, "%" G_GINT64_FORMAT, count);
    return !strcmp(string(value), buf);
}

/* The raw array, not the number of published cards, must agree with every
 * supplied field. Keep the first known total even when later pages omit it.
 * A returned count alone is not a collection total. */
static enum saved_extent section_extent(const cJSON *section, size_t offset, size_t count, gint64 *expected_total)
{
    const cJSON *total = single_field(section, "total"), *upper = single_field(section, "TOTAL");
    const cJSON *returned = single_field(section, "count"), *filtered = single_field(section, "filtered_count");
    const cJSON *start = single_field(section, "start"), *next = single_field(section, "next");
    const cJSON *more = single_field(section, "has_more");
    gint64 n = expected_total ? *expected_total : -1, after = (gint64)offset + count;
    if (n < 0 && (total || upper)) {
        n = integer(total ? total : upper);
        if (n < 0) return SAVED_INVALID;
        if (expected_total) *expected_total = n;
    }
    if ((n >= 0 && n < after) || (total && !count_is(total, n)) || (upper && !count_is(upper, n)) ||
        (returned && !count_is(returned, count)) || (filtered && !count_is(filtered, 0)) ||
        (start && !count_is(start, offset)) || (more && !cJSON_IsBool(more)) ||
        (next && !cJSON_IsNull(next) && !*string(next) && !count_is(next, after))) return SAVED_INVALID;
    bool end = n == after || cJSON_IsNull(next) || cJSON_IsFalse(more);
    bool continues = n > after || (next && !cJSON_IsNull(next)) || cJSON_IsTrue(more);
    if (continues && (end || !count)) return SAVED_INVALID;
    return end ? SAVED_END : continues ? SAVED_MORE : SAVED_UNKNOWN;
}

static enum saved_extent saved_page_extent(const struct page *page, const char *tab,
                                            size_t offset, size_t count, gint64 *expected_total)
{
    const cJSON *section = single_field(page->document, "results");
    if (page->kind != ITEM_TRACK) section = single_field(single_field(section, "TAB"), tab);
    if (single_field(section, "data") != page->array) return SAVED_INVALID;
    return section_extent(section, offset, count, expected_total);
}

/* playlist.getSongs has the same raw pagination contract for browsing and
 * queue collection. Only a complete first response may ignore the limit. */
static enum saved_extent song_page_extent(struct page *page, bool exact, size_t offset,
                                          size_t count, size_t limit, gint64 *total)
{
    enum saved_extent extent = exact ? saved_page_extent(page, NULL, offset, count, total) : SAVED_INVALID;
    if (count > limit && (offset || extent != SAVED_END)) return SAVED_INVALID;
    if (extent != SAVED_INVALID) page->positioned = field(field(page->document, "results"), "start") != NULL;
    return extent;
}

static gint compare_saved_entries(gconstpointer a, gconstpointer b)
{
    const GeezerEntry *left = a, *right = b;
    return geezer_date_key_newest_first(left->added_key, right->added_key);
}

static int browse_saved_entries(GeezerService *client, const struct page *page, const char *tab,
                                size_t offset, size_t limit, bool exact, GeezerListing *out)
{
    size_t count = (size_t)cJSON_GetArraySize(page->array);
    enum saved_extent extent = exact ? saved_page_extent(page, tab, offset, count, NULL) : SAVED_INVALID;
    bool buffer = !offset && extent != SAVED_INVALID &&
        (count > limit || (extent == SAVED_END && count <= SAVED_SNAPSHOT_LIMIT));
    size_t take = MIN(count, buffer ? SAVED_SNAPSHOT_LIMIT : limit);
    /* At a nonzero offset even the prefix of an overdelivery may be the
     * first page again. Never append it or advertise a further offset. */
    if (offset && (count > limit || extent == SAVED_INVALID)) take = 0;
    const cJSON *item;
    cJSON_ArrayForEach(item, page->array) {
        if (out->length == take) break;
        if (cancelled(client)) return fail(client, "request cancelled");
        if (entry_from_json(client, item, page->kind, false, out) < 0) return -1;
        out->entries[out->length - 1].added_key = geezer_profile_timestamp_key(string(single_field(item, "DATE_FAVORITE")));
    }
    if (buffer && take) {
        /* Sort only the retained prefix. g_array_sort keeps equal and missing
         * keys in wire order; neither sorting nor local paging proves the end. */
        GArray *rows = g_array_new_take(out->entries, take, FALSE, sizeof *out->entries);
        g_array_sort(rows, compare_saved_entries);
        out->entries = (GeezerEntry *)g_array_free(rows, FALSE);
        out->saved_total = take;
        out->length = MIN(take, limit);
        out->has_more = take > limit;
        out->saved_partial = extent != SAVED_END || take < count;
    } else {
        out->has_more = take && count <= limit && (extent == SAVED_MORE || (extent == SAVED_UNKNOWN && count == limit));
        out->saved_partial = !out->has_more && (extent != SAVED_END || take < count);
    }
    return 0;
}

struct playlist_access {
    const char *owner; /* Borrowed from the row or caller's buffer. */
    GeezerPlaylistGroup group;
    bool owned, followable;
};

static struct playlist_access playlist_access(GeezerService *client, const cJSON *object,
                                              const char *id, bool profile, char buf[33]);

static int browse_entries(GeezerService *client, const char *path, size_t offset,
              size_t limit, GeezerListing *out)
{
    memset(out, 0, sizeof(*out));
    if (!limit || limit > MAX_BROWSE_LIMIT || offset > MAX_TRACKS)
        return fail(client, "invalid listing offset/limit");
    struct route route;
    if (parse_route(client, path, &route) < 0)
        return -1;
    int result = static_menu(client, &route, out);
    if (!result) {
        struct page page;
        bool saved = !*route.id && !*route.action && (!strcmp(route.kind, "artists") || !strcmp(route.kind, "albums"));
        bool songs = !strcmp(route.kind, "loved") || !strcmp(route.kind, "playlist");
        bool exact = false;
        result = request_page(client, &route, offset, limit, &page, saved || songs ? &exact : NULL);
        size_t count = !result && !saved ? (size_t)cJSON_GetArraySize(page.array) : 0;
        size_t take = limit;
        if (!result && songs) {
            gint64 total = -1;
            enum saved_extent extent = song_page_extent(&page, exact, offset, count, limit, &total);
            if (extent == SAVED_INVALID)
                result = fail(client, "Deezer returned incomplete or inconsistent playlist pagination");
            else if (count > limit) {
                take = MIN(count, MAX_BROWSE_LIMIT);
                result = reserve_buffer(client, out, take);
            }
            if (result < 0) cJSON_Delete(page.document);
            out->song_total = total;
            out->song_extent_known = extent != SAVED_UNKNOWN;
            out->has_more = extent == SAVED_MORE || (extent == SAVED_UNKNOWN && count == limit);
        }
        if (!result && saved) {
            result = browse_saved_entries(client, &page, route.kind, offset, limit, exact, out);
            cJSON_Delete(page.document);
            out->offset_pages = !out->saved_total;
        } else if (result == 0) {
            gboolean album = !strcmp(route.kind, "album") && !*route.action;
            bool public_track = artist_radio(&route);
            g_autoptr(GArray) unknown = album ? g_array_new(FALSE, FALSE, sizeof(size_t)) : NULL;
            size_t visible = 0;
            const cJSON *item;
            cJSON_ArrayForEach(item, page.array) {
                if (page.local_slice && visible++ < offset)
                    continue;
                if (out->length == take) {
                    if (page.local_slice) out->has_more = true;
                    break;
                }
                if (cancelled(client)) { result = fail(client, "request cancelled"); break; }
                result = entry_from_json(client, item, page.kind, public_track, out);
                if (result < 0) break;
                GeezerEntry *entry = &out->entries[out->length - 1];
                if (page.kind == ITEM_TRACK)
                    entry->unavailable = track_unavailable(item, unknown, out->length - 1);
                if (page.playlist_exact) {
                    char buf[33];
                    entry->playlist_followable = playlist_access(client, item, entry->path + strlen("/playlist/"), false, buf).followable;
                }
                if (album) {
                    entry->track_number = positive_uint(field(item, "TRACK_NUMBER"));
                    entry->disk_number = positive_uint(field(item, "DISK_NUMBER"));
                    entry->artists_known = artist_credits(field(item, "ARTISTS"), FALSE,
                                                          &entry->artists, &entry->n_artists);
                }
            }
            out->playable = page.kind == ITEM_TRACK;
            if (!result && songs && count > limit) {
                out->length = limit;
                out->has_more = TRUE;
                out->saved_partial = take < count;
                page.total = count;
            }
            out->offset_pages = page.pageable && !page.local_slice && !out->buffered;
            if (out->offset_pages) {
                out->page_length = count;
                out->page_positioned = page.positioned;
            }
            if (!page.local_slice && !songs)
                out->has_more = page.pageable && count &&
                                (page.total ? offset + out->length < page.total : count >= limit);
            gboolean smart = !strcmp(route.kind, "smart");
            if (!offset && smart) {
                const cJSON *data = field(field(page.document, "results"), "DATA");
                const char *title = smart_title(data);
                out->title = g_strdup(credit_name_valid(title) ? title : "Made for You");
                out->subtitle = g_strdup("Deezer");
                out->art_uri = smart_artwork(data);
            }
            if (!offset && (album || smart || !strcmp(route.kind, "playlist"))) {
                size_t total = page.total ? page.total : page.local_slice ? count : !out->has_more ? count : 0;
                if (total || !count)
                    out->detail = g_strdup_printf("%zu track%s", total, total == 1 ? "" : "s");
            }
            struct album_artists_summary summary = {0};
            if (album && !offset && result == 0) {
                /* The endpoint returns the whole album before local slicing.
                 * Identify multiple disks even when Disk 2 starts after the
                 * first page, independently of incomplete artist credits. */
                cJSON_ArrayForEach(item, page.array) {
                    if (cancelled(client)) break;
                    if (positive_uint(field(item, "DISK_NUMBER")) > 1) {
                        out->album_multiple_disks = TRUE;
                        break;
                    }
                }
                summary = album_artist_summary(client, page.array);
                if (page.total && page.total != count) summary.known = FALSE;
            }
            cJSON_Delete(page.document);

            if (album && result == 0) {
                out->album_artist_mode = GEEZER_ALBUM_ARTISTS_ALL;
                cJSON *header = !offset || unknown->len ? album_metadata(client, route.id, unknown, out->entries, NULL) : NULL;
                if (!offset) {
                    if (!detail_header(client, &route, out, header))
                        out->notice = g_strdup("Some collection details are unavailable. The track list is still usable.");
                    if (out->album_artist_mode == GEEZER_ALBUM_ARTISTS_WITH) {
                        if (!summary.known || (summary.primary && g_strcmp0(summary.primary, out->artist_path)))
                            out->album_artist_mode = GEEZER_ALBUM_ARTISTS_ALL;
                        else
                            out->album_artist_mode = summary.extra ? GEEZER_ALBUM_ARTISTS_WITH : GEEZER_ALBUM_ARTISTS_NONE;
                    }
                }
                cJSON_Delete(header);
            }
            g_free(summary.primary);
        }
    }
    free(route.query);
    if (result < 0) geezer_listing_clear(out);
    return result < 0 ? -1 : 0;
}

static const char *record_id(const cJSON *object, const char *key, char buf[33])
{
    char alt[33];
    const char *id = decimal_id(single_field(object, key), buf);
    const cJSON *alias = single_field(object, "id");
    return !alias || !strcmp(id, decimal_id(alias, alt)) ? id : "";
}


static bool playlist_identity_matches(const cJSON *object, const char *id)
{
    char buf[33];
    const cJSON *entity = single_field(object, "__TYPE__"), *parent = single_field(object, "PARENT_PLAYLIST_ID");
    return *id && (!entity || !strcmp(string(entity), "playlist")) && !strcmp(id, record_id(object, "PLAYLIST_ID", buf)) &&
        (!parent || !strcmp(id, decimal_id(parent, buf)));
}

static bool playlist_owner_fields_agree(const cJSON *object, const char *owner)
{
    char alt[33];
    const char *aliases[] = {"PARENT_USER_ID", "CREATOR_ID", "OWNER_ID", "USER_ID", "creator_id", "owner_id", "user_id", "creator", "owner", "user"};
    for (guint i = 0; i < G_N_ELEMENTS(aliases); ++i) {
        const cJSON *value = single_field(object, aliases[i]);
        if (!value) continue;
        if (!strchr(aliases[i], '_')) value = single_field(value, "id");
        if (strcmp(owner, decimal_id(value, alt))) return false;
    }
    return true;
}

static bool playlist_numeric_id(const char *id)
{
    return g_ascii_string_to_unsigned(id, 10, 1, G_GUINT64_CONSTANT(9007199254740991), NULL, NULL);
}

gboolean geezer_service_playlist_track_id_valid(const gchar *id)
{
    return geezer_canonical_id_valid(id) && playlist_numeric_id(id);
}

/* Deezer uses PARENT_USER_ID, not collaborative STATUS or library membership.
 * Owning a chart never grants edit rights. Only profile cards can defer a
 * missing TYPE to write preflight; every fresh header needs an explicit type. */
static struct playlist_access playlist_access(GeezerService *client, const cJSON *object,
                                              const char *id, bool profile, char buf[33])
{
    struct playlist_access access = {0};
    if (!client->authenticated || !client->playlist_user_exact) return access;
    const char *owner = decimal_id(single_field(object, "PARENT_USER_ID"), buf);
    if (!*owner || !playlist_identity_matches(object, id) || !playlist_owner_fields_agree(object, owner)) return access;
    access.owner = owner;
    bool personal = !strcmp(owner, client->user_id);
    access.group = personal ? GEEZER_PLAYLIST_PERSONAL : GEEZER_PLAYLIST_ADDED;
    if (!client->playlist_account_exact || !strcmp(id, client->loved_id)) return access;
    const cJSON *type = single_field(object, "TYPE");
    bool regular = count_is(type, 0);
    access.owned = personal && regular;
    access.followable = !personal && playlist_numeric_id(id) && (regular || count_is(type, 5) || (profile && !type));
    return access;
}

static bool playlist_favourite_agrees(const cJSON *object, bool present)
{
    const cJSON *fav = single_field(object, "IS_FAVORITE");
    return !fav || (present ? cJSON_IsTrue(fav) : cJSON_IsFalse(fav));
}

/* Compare raw rows, before any filtering. A returned count alone cannot
 * prove the end at the cap; song snapshots always need an explicit total. */
static bool complete_playlist_section(const cJSON *section, int count, bool require_total)
{
    const cJSON *total = single_field(section, "total"), *upper = single_field(section, "TOTAL");
    const cJSON *returned = single_field(section, "count"), *filtered = single_field(section, "filtered_count");
    const cJSON *start = single_field(section, "start"), *next = single_field(section, "next");
    const cJSON *more = single_field(section, "has_more");
    return count <= (int)GEEZER_PLAYLIST_EDIT_LIMIT && (!require_total || total) &&
        (count < (int)GEEZER_PLAYLIST_EDIT_LIMIT || total || upper || next || more) &&
        (!total || count_is(total, count)) && (!upper || count_is(upper, count)) &&
        (!returned || count_is(returned, count)) && (!filtered || count_is(filtered, 0)) &&
        (!start || count_is(start, 0)) && (!next || cJSON_IsNull(next)) && (!more || cJSON_IsFalse(more));
}

enum { PLAYLIST_BROWSE_ONLY = -2 }; /* Valid session, not a verified picker snapshot. */

struct playlist_membership {
    const char *target, *owner; /* Optional write preflight, borrowed from the fresh header. */
    int type;
    bool complete, present;
};

/* The navigation menu can omit followed playlists. Use the signed-in profile's
 * playlist library for both presentation and write preflight. */
static int read_playlist_library(GeezerService *client, size_t offset, size_t limit,
                                 bool snapshot, GeezerListing *out, struct playlist_membership *membership)
{
    if (service_client_auth(client) < 0) return -1;
    bool exact = false;
    cJSON *body = cJSON_CreateObject(), *doc = NULL;
    if (body && cJSON_AddStringToObject(body, "user_id", client->user_id) && cJSON_AddStringToObject(body, "tab", "playlists") &&
        cJSON_AddNumberToObject(body, "start", 0) &&
        cJSON_AddNumberToObject(body, "nb", snapshot ? GEEZER_PLAYLIST_EDIT_LIMIT : MAX_BROWSE_LIMIT))
        doc = gateway_checked(client, "deezer.pageProfile", body, &exact);
    else fail(client, "out of memory");
    cJSON_Delete(body);
    if (!doc) return -1;

    const cJSON *results = single_field(doc, "results");
    const cJSON *section = single_field(single_field(results, "TAB"), "playlists");
    const cJSON *rows = single_field(section, "data");
    int result = 0;
    if (!profile_matches(client, results))
        result = fail(client, "Deezer returned a different playlist profile");
    else if (!cJSON_IsArray(rows) || !gateway_error_clear(doc))
        result = fail(client, "Deezer returned an invalid playlist library");
    else if (snapshot && (!exact || !complete_playlist_section(section, cJSON_GetArraySize(rows), false)))
        result = PLAYLIST_BROWSE_ONLY;
    g_autoptr(GHashTable) seen = snapshot ? g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL) : NULL;
    bool identities = true, hidden_member = false;
    size_t visible = 0, raw = 0;
    if (!result && !snapshot && out) {
        /* A wide read is a local window, not a cursor or membership proof.
         * Check the raw extent before hiding Loved or special playlists. */
        size_t count = (size_t)cJSON_GetArraySize(rows);
        const cJSON *start = single_field(section, "start");
        if (start && !count_is(start, 0))
            result = fail(client, "Deezer returned an unexpected playlist library offset");
        else if (count && !offset && limit == MAX_BROWSE_LIMIT)
            result = reserve_buffer(client, out, MIN(count, MAX_BROWSE_LIMIT));
        out->saved_partial = !exact || count > MAX_BROWSE_LIMIT ||
            section_extent(section, 0, count, NULL) != SAVED_END;
    }
    const cJSON *item;
    cJSON_ArrayForEach(item, rows) {
        if (result < 0 || cancelled(client) || (!snapshot && ++raw > MAX_BROWSE_LIMIT)) break;
        const cJSON *key = single_field(item, "PLAYLIST_ID");
        char buf[33], owner_buf[33];
        const char *id = entity_id(key ? key : single_field(item, "id"), buf);
        id += strspn(id, "0");
        /* Even a hidden row must not supply a second identity for a picker
         * destination. Leading zeroes are equivalent for this comparison only. */
        if (snapshot && (!*id || !g_hash_table_add(seen, g_strdup(id)))) {
            result = PLAYLIST_BROWSE_ONLY;
            break;
        }
        bool loved = client->playlist_account_exact && !strcmp(id, client->loved_id);
        bool hide = loved || integer(field(item, "TYPE")) == 4;
        if (snapshot) {
            /* Even a different row can alias the target. Finish checking raw
             * identities before publishing positive OR negative evidence. */
            identities &= playlist_identity_matches(item, id);
            hidden_member |= hide && !loved; /* Cannot infer absence from the visible rows. */
            if (membership && membership->target && !strcmp(id, membership->target)) {
                const cJSON *type = single_field(item, "TYPE");
                struct playlist_access access = playlist_access(client, item, id, true, owner_buf);
                membership->present = true;
                identities &= access.followable && !strcmp(access.owner, membership->owner) &&
                    (!type || count_is(type, membership->type)) && playlist_favourite_agrees(item, true);
            }
        }
        if (hide || !out) continue;
        if (visible++ < offset) continue;
        if (out->length == limit) {
            out->has_more = TRUE;
            break;
        }
        if (!*id) {
            if (!out->length) result = fail(client, "list entry has no valid ID");
            else out->saved_partial = TRUE;
            break;
        }
        result = entry_from_json(client, item, ITEM_PLAYLIST, false, out);
        if (!result && exact) {
            GeezerEntry *entry = &out->entries[out->length - 1];
            struct playlist_access access = playlist_access(client, item, id, true, owner_buf);
            entry->playlist_group = access.group;
            if (access.group == GEEZER_PLAYLIST_PERSONAL) {
                entry->added_key = geezer_profile_timestamp_key(string(single_field(item, "DATE_CREATE")));
                entry->playlist_updated_key = geezer_profile_timestamp_key(string(single_field(item, "DATE_MOD")));
            } else if (access.group == GEEZER_PLAYLIST_ADDED) {
                entry->added_key = geezer_profile_timestamp_key(string(single_field(item, "DATE_FAVORITE")));
            }
            entry->playlist_owned = snapshot && access.owned && credit_name_valid(string(single_field(item, "TITLE")));
            entry->playlist_followable = snapshot && access.followable && playlist_favourite_agrees(item, true);
        }
    }
    if (out && out->buffered) out->buffered = out->length; /* Exclude hidden rows. */
    if (!result && out && out->saved_partial)
        out->notice = g_strdup("Only the returned playlists are available. The library may be incomplete.");
    if (!identities && out)
        for (size_t i = 0; i < out->length; ++i) out->entries[i].playlist_followable = FALSE;
    if (membership) {
        membership->present &= identities;
        membership->complete = identities && !hidden_member && (field(section, "total") || field(section, "TOTAL") ||
            field(section, "has_more") || field(section, "next")); /* Validated against raw count above. */
    }
    cJSON_Delete(doc);
    return result;
}

static cJSON *playlist_page(GeezerService *client, const char *id, unsigned limit, bool *exact)
{
    cJSON *body = cJSON_CreateObject(), *document = NULL;
    if (body && cJSON_AddStringToObject(body, "playlist_id", id) &&
        cJSON_AddNumberToObject(body, "start", 0) && cJSON_AddNumberToObject(body, "nb", limit) &&
        cJSON_AddStringToObject(body, "lang", "en") && cJSON_AddNumberToObject(body, "tab", 0) &&
        cJSON_AddBoolToObject(body, "header", true))
        document = gateway_checked(client, "deezer.pagePlaylist", body, exact);
    else fail(client, "out of memory");
    cJSON_Delete(body);
    return document;
}

static gboolean detail_header(GeezerService *client, const struct route *route,
                               GeezerListing *out, cJSON *album_document)
{
    /* Header enrichment is optional: it must not prevent an already usable
     * track list from opening. Never forward a server body as a UI notice. */
    char previous_error[sizeof client->error];
    memcpy(previous_error, client->error, sizeof previous_error);
    long previous_ms = client->optional_detail_ms;
    client->optional_detail_ms = ALBUM_DETAIL_MS;
    cJSON *document = NULL;
    cJSON *object = NULL;
    enum item_kind kind;
    bool exact = false;
    if (!strcmp(route->kind, "playlist")) {
        kind = ITEM_PLAYLIST;
        document = playlist_page(client, route->id, 1, &exact);
        object = field(field(document, "results"), "DATA");
    } else if (!strcmp(route->kind, "album")) {
        kind = ITEM_ALBUM;
        object = album_document; /* Borrowed; the caller also uses its embedded track list. */
    } else {
        kind = ITEM_ARTIST;
        char *url = format_string("https://api.deezer.com/%s/%s", route->kind, route->id);
        if (url) document = request_json(client, url, NULL, NULL);
        free(url);
        object = document;
    }
    const char *key = kind == ITEM_ALBUM ? "ALB_ID" : kind == ITEM_PLAYLIST ? "PLAYLIST_ID" : "ART_ID";
    const cJSON *id_value = field(object, key);
    if (!id_value) id_value = field(object, "id");
    char *parsed_path = entity_path(route->kind, id_value);
    char *expected_path = g_strdup_printf("/%s/%s", route->kind, route->id);
    gboolean matches = parsed_path && !strcmp(parsed_path, expected_path);
    if (matches && kind == ITEM_ALBUM && !cancelled(client) &&
        !geezer_release_date_key(string(field(object, "ORIGINAL_RELEASE_DATE")))) {
        /* The public header supplies credits and duration, but its date can
         * describe digital availability. Enrich only this opened album's
         * original date; never replace its other public metadata. */
        cJSON *body = cJSON_CreateObject(), *extra = NULL;
        if (body && cJSON_AddItemToObjectCS(body, "alb_id", numeric_id(route->id))) {
            extra = gateway(client, "album.getData", body);
        }
        cJSON_Delete(body);
        const cJSON *album = field(extra, "results");
        char *path = entity_path("album", field(album, "ALB_ID"));
        const char *date = string(field(album, "ORIGINAL_RELEASE_DATE"));
        if (!path || strcmp(path, expected_path)) client->reuse_failed = true;
        else if (!cancelled(client) && geezer_release_date_key(date)) {
            cJSON_DeleteItemFromObjectCaseSensitive(object, "ORIGINAL_RELEASE_DATE");
            if (!cJSON_AddStringToObject(object, "ORIGINAL_RELEASE_DATE", date))
                client->reuse_failed = true;
        }
        free(path);
        cJSON_Delete(extra);
    }
    client->optional_detail_ms = previous_ms;
    free(parsed_path); g_free(expected_path);
    GeezerListing header = {0};
    gboolean ok = matches && entry_from_json(client, object, kind, false, &header) == 0;
    if (ok) {
        GeezerEntry *entry = &header.entries[0];
        const char *title = string(field(object, kind == ITEM_ALBUM ? "ALB_TITLE" :
                                        kind == ITEM_PLAYLIST ? "TITLE" : "ART_NAME"));
        if (!*title) title = string(field(object, "title"));
        if (!*title) title = string(field(object, "name"));
        /* A partial header can still supply counts/artwork. Do not let the
         * entry parser's synthetic fallback replace a known card title. */
        out->title = *title ? g_strdup(title) : NULL;
        out->subtitle = g_strdup(entry->subtitle);
        out->art_uri = g_strdup(entry->art_uri);
        out->artist_path = g_strdup(entry->artist_path);
        if (kind == ITEM_PLAYLIST && exact) {
            const cJSON *data = single_field(single_field(document, "results"), "DATA");
            char buf[33];
            struct playlist_access access = playlist_access(client, data, route->id, false, buf);
            out->playlist_owned = access.owned;
            out->playlist_foreign = access.followable;
        }
        if (kind == ITEM_ALBUM && simple_album_header(out, object))
            out->album_artist_mode = GEEZER_ALBUM_ARTISTS_WITH;
        char count[64] = "";
        if (kind == ITEM_ALBUM) entry_detail(object, kind, count, sizeof count);
        if (*entry->detail || *count) {
            g_free(out->detail);
            out->detail = g_strconcat(entry->detail, *entry->detail && *count ? " · " : "", count, NULL);
        }
        if (kind != ITEM_ARTIST) {
            gint64 duration = integer(field(object, "duration"));
            if (duration < 0) duration = integer(field(object, "DURATION"));
            if (duration >= 0) {
                char time[64];
                duration_text(duration, time, sizeof time);
                char *detail = g_strdup_printf("%s%s%s", out->detail ? out->detail : "",
                    out->detail && *out->detail ? " · " : "", time);
                g_free(out->detail); out->detail = detail;
            }
        }
    }
    geezer_listing_clear(&header);
    cJSON_Delete(document);
    if (!ok) client->reuse_failed = true;
    memcpy(client->error, previous_error, sizeof client->error);
    return ok;
}

/* Each connection has its own provider order and cursor. There is no UNKNOWN
 * input enum. The last connection uses the unrestricted types:[] (not null)
 * and admits only rows not covered by one of the five typed sections. */
static const struct release_section {
    const char *type, *subtype;
    GeezerReleaseKind kind;
} release_sections[] = {
    {"ALBUM", "STUDIO", GEEZER_RELEASE_ALBUM}, {"EP", NULL, GEEZER_RELEASE_EP},
    {"SINGLES", NULL, GEEZER_RELEASE_SINGLE}, {"ALBUM", "LIVE", GEEZER_RELEASE_LIVE_ALBUM},
    {"ALBUM", "COMPILATION", GEEZER_RELEASE_COMPILATION}, {NULL, NULL, GEEZER_RELEASE_UNKNOWN}
};

static const char *const release_orders[GEEZER_RELEASE_ORDER_COUNT] = {
    [GEEZER_RELEASE_ORDER_RANK] = "RANK", [GEEZER_RELEASE_ORDER_DATE] = "RELEASE_DATE",
    [GEEZER_RELEASE_ORDER_ALPHA] = "ALPHA"
};

#define RELEASE_QUERY(name, filters) \
    "query " name "($artistId:String!,$types:[AlbumTypeInput!]!,$subType:AlbumSubTypeInput," \
    "$order:AlbumOrder!,$first:Int!,$after:String){artist(artistId:$artistId){id " \
    "albums(types:$types,subType:$subType,order:$order," filters "," \
    "first:$first,after:$after){edges{node{id displayTitle type subtypes{isStudio isLive isCompilation isKaraoke} " \
    "releaseDate cover{urls(pictureRequest:{width:128,height:128},usePlaceholder:false)} " \
    "contributors(first:1,roles:[MAIN]){edges{node{... on Artist{id name}}}}}}pageInfo{hasNextPage endCursor}}}}"
static const char release_query[] = RELEASE_QUERY("GeezerArtistReleases", "mode:OFFICIAL,roles:[MAIN],onlyCanonical:false");
static const char featured_query[] = RELEASE_QUERY("GeezerArtistFeatured", "mode:ALL,roles:[FEATURED],onlyCanonical:true");

struct release_position {
    guint section;
    gsize raw;  /* Includes filtered edges, even on pages publishing no rows. */
    gchar *after;
};

static bool wire_cursor_valid(const char *after)
{
    if (!after || !*after || strnlen(after, 4097) > 4096 || !g_utf8_validate(after, -1, NULL)) return false;
    for (const char *p = after; *p; ++p)
        if (g_ascii_iscntrl(*p)) return false;
    return true;
}

/* The envelope belongs to the listing, not the session. Its final field is
 * the unmodified provider cursor (and can itself contain colons). The offset
 * is checked for stale/mismatched inputs; it is never sent to Deezer. */
static bool release_position_read(struct release_position *pos, const char *cursor,
                                  const char *id, GeezerReleaseOrder order, gsize offset)
{
    if (!cursor) return offset == 0;
    if (strnlen(cursor, 4201) > 4200) return false;
    gchar **parts = g_strsplit(cursor, ":", 7);
    guint64 section, raw, rows;
    bool ok = g_strv_length(parts) == 7 && !strcmp(parts[0], "v1") && !strcmp(parts[1], id) &&
        !strcmp(parts[2], release_orders[order]) &&
        g_ascii_string_to_unsigned(parts[3], 10, 0, G_N_ELEMENTS(release_sections) - 1, &section, NULL) &&
        g_ascii_string_to_unsigned(parts[4], 10, 1, GEEZER_ARTIST_RELEASE_LIMIT - 1, &raw, NULL) &&
        g_ascii_string_to_unsigned(parts[5], 10, 0, raw, &rows, NULL) && rows == offset &&
        (*parts[6] ? wire_cursor_valid(parts[6]) : section > 0);
    if (ok) {
        pos->section = (guint)section;
        pos->raw = (gsize)raw;
        pos->after = *parts[6] ? g_strdup(parts[6]) : NULL;
    }
    g_strfreev(parts);
    return ok;
}

/* NULL section selects the single Featured in connection. Its server-side
 * membership is independent of both the release kind and the card caption. */
static cJSON *release_request(const char *id, GeezerReleaseOrder order, const struct release_section *section,
                              const char *after, gsize first)
{
    cJSON *body = cJSON_CreateObject();
    cJSON *vars = cJSON_AddObjectToObject(body, "variables");
    static const char *const featured_types[] = {"ALBUM", "EP", "SINGLES"};
    const char *subtype = section ? section->subtype : NULL;
    if (!vars || !cJSON_AddStringToObject(body, "query", section ? release_query : featured_query) ||
        !cJSON_AddStringToObject(vars, "artistId", id) ||
        !cJSON_AddItemToObjectCS(vars, "types", cJSON_CreateStringArray(section ? &section->type : featured_types,
                    section ? (section->type != NULL) : G_N_ELEMENTS(featured_types))) ||
        !(subtype ? cJSON_AddStringToObject(vars, "subType", subtype) : cJSON_AddNullToObject(vars, "subType")) ||
        !cJSON_AddStringToObject(vars, "order", release_orders[order]) ||
        !cJSON_AddNumberToObject(vars, "first", (double)first) ||
        !(after ? cJSON_AddStringToObject(vars, "after", after) : cJSON_AddNullToObject(vars, "after"))) {
        cJSON_Delete(body);
        return NULL;
    }
    return body;
}

static GeezerReleaseKind catalogue_release_kind(const cJSON *album)
{
    const char *type = string(field(album, "type"));
    if (!strcmp(type, "EP")) return GEEZER_RELEASE_EP;
    if (!strcmp(type, "SINGLES")) return GEEZER_RELEASE_SINGLE;
    if (!strcmp(type, "ALBUM")) {
        const cJSON *sub = field(album, "subtypes");
        if (cJSON_IsTrue(field(sub, "isCompilation"))) return GEEZER_RELEASE_COMPILATION;
        if (cJSON_IsTrue(field(sub, "isLive"))) return GEEZER_RELEASE_LIVE_ALBUM;
        if (!cJSON_IsTrue(field(sub, "isKaraoke")) && cJSON_IsTrue(field(sub, "isStudio")))
            return GEEZER_RELEASE_ALBUM;
    }
    return GEEZER_RELEASE_UNKNOWN;
}

static int release_entry(GeezerService *client, const cJSON *album, const struct release_section *section, GeezerListing *out)
{
    const char *id = string(single_field(album, "id"));
    if (!geezer_canonical_id_valid(id)) return fail(client, "Deezer returned an invalid release ID");
    GeezerReleaseKind kind = catalogue_release_kind(album);
    if (section && kind != section->kind) return 0;
    const cJSON *urls = field(field(album, "cover"), "urls");
    g_autofree char *art = image_thumbnail(string(cJSON_GetArrayItem(urls, 0)));
    if (!art) return fail(client, "out of memory");
    g_autofree gchar *path = g_strconcat("/album/", id, NULL);
    char date[11];
    return add_album_card(client, out, path, string(field(album, "displayTitle")), catalogue_artist(album),
                          catalogue_date(field(album, "releaseDate"), date) ? date : NULL, &art, kind);
}

static int read_release_connection(GeezerService *client, const cJSON *reply, const char *id,
                                   const struct release_section *section, struct release_position *pos,
                                   gsize first, GeezerListing *out)
{
    const cJSON *errors = single_field(reply, "errors"), *artist = single_field(single_field(reply, "data"), "artist");
    const cJSON *albums = single_field(artist, "albums"), *edges = single_field(albums, "edges");
    const cJSON *info = single_field(albums, "pageInfo"), *more = single_field(info, "hasNextPage");
    const cJSON *end = single_field(info, "endCursor");
    const char *end_cursor = cJSON_GetStringValue(end);
    gsize count = (gsize)cJSON_GetArraySize(edges);
    if ((errors && (!cJSON_IsArray(errors) || errors->child)) || strcmp(id, string(single_field(artist, "id"))) ||
        !cJSON_IsArray(edges) || count > first || !cJSON_IsBool(more) ||
        !(cJSON_IsNull(end) || wire_cursor_valid(end_cursor)) ||
        (cJSON_IsTrue(more) && (!count || !end_cursor)) ||
        (count && end_cursor && !g_strcmp0(pos->after, end_cursor)))
        return fail(client, "Invalid discography page from Deezer. Retry to continue.");
    const cJSON *edge;
    cJSON_ArrayForEach(edge, edges)
        if (release_entry(client, single_field(edge, "node"), section, out) < 0) return -1;
    pos->raw += count;
    g_clear_pointer(&pos->after, g_free);
    if (cJSON_IsTrue(more)) pos->after = g_strdup(end_cursor);
    return 0;
}

static int artist_release_page(GeezerService *client, const char *id, size_t offset, size_t limit,
                               GeezerReleaseOrder order, const char *cursor, GeezerListing *out)
{
    struct release_position pos = {0};
    while (*id == '0') ++id;
    if (!geezer_canonical_id_valid(id) || (guint)order >= G_N_ELEMENTS(release_orders) || !limit ||
        limit > GEEZER_ARTIST_RELEASE_PAGE_SIZE ||
        !release_position_read(&pos, cursor, id, order, offset))
        return fail(client, "Invalid artist discography request");

    /* One anonymous token for this bounded call, never stored in the cursor
     * or shared with an account request. The entire multi-section page is
     * transactional: a late failure leaves the caller's old cursor retryable. */
    gint64 deadline = g_get_monotonic_time() + 30 * G_TIME_SPAN_SECOND;
    cJSON *auth = request_json_full(client, ANONYMOUS_AUTH_URL, NULL, NULL, NULL, 30000L);
    const char *jwt = string(field(auth, "jwt"));
    int result = 0;
    if (!auth) result = -1;
    else if (!anonymous_jwt_valid(jwt)) result = fail(client, "Anonymous catalogue login failed");
    gsize stop = MIN(pos.raw + limit, (gsize)GEEZER_ARTIST_RELEASE_LIMIT);
    while (!result && pos.section < G_N_ELEMENTS(release_sections) && pos.raw < stop) {
        long remaining = catalogue_remaining_ms(client, deadline);
        if (!remaining) { result = fail(client, "Discography request did not complete"); break; }
        gsize first = stop - pos.raw;
        const struct release_section *section = &release_sections[pos.section];
        cJSON *body = release_request(id, order, section, pos.after, first);
        if (!body) { result = fail(client, "out of memory"); break; }
        cJSON *reply = request_json_full(client, CATALOGUE_URL, body, NULL, jwt, remaining);
        cJSON_Delete(body);
        result = reply ? read_release_connection(client, reply, id, section, &pos, first, out) : -1;
        cJSON_Delete(reply);
        /* A short nonterminal page is still a valid checkpoint. Only step
         * across completed sections within this call, never chase a cursor. */
        if (pos.after) break;
        ++pos.section;
    }
    cJSON_Delete(auth);
    if (!result && !catalogue_remaining_ms(client, deadline)) result = fail(client, "Discography request did not complete");
    if (result < 0) geezer_listing_clear(out);
    else {
        out->release_order = order;
        if (pos.section < G_N_ELEMENTS(release_sections)) {
            if (pos.raw == GEEZER_ARTIST_RELEASE_LIMIT)
                out->notice = g_strdup(GEEZER_ARTIST_RELEASE_LIMIT_NOTICE);
            else {
                out->has_more = TRUE;
                out->release_cursor = g_strdup_printf("v1:%s:%s:%u:%zu:%zu:%s", id, release_orders[order],
                    pos.section, pos.raw, offset + out->length, pos.after ? pos.after : "");
            }
        }
    }
    g_free(pos.after);
    return result;
}

static int artist_landing(GeezerService *client, const struct route *route,
                          GeezerReleaseOrder order, GeezerListing *out)
{
    if (service_client_auth(client) < 0) return -1;
    out->kind = GEEZER_ENTITY_ARTIST;
    out->top_path = g_strdup_printf("/artist/%s/top", route->id);
    out->related_path = g_strdup_printf("/artist/%s/related", route->id);
    out->radio_path = g_strdup_printf("/artist/%s/radio", route->id);
    out->play_path = g_strdup(out->top_path);
    out->playable = TRUE;
    gboolean header_ok = detail_header(client, route, out, NULL);
    if (cancelled(client)) return fail(client, "request cancelled");
    GeezerListing top = {0}, releases = {0};
    gboolean top_ok = browse_entries(client, out->top_path, 0, 10, &top) == 0;
    if (cancelled(client)) { geezer_listing_clear(&top); return fail(client, "request cancelled"); }
    gboolean releases_ok = artist_release_page(client, route->id, 0, 12, order, NULL, &releases) == 0;
    if (cancelled(client)) {
        geezer_listing_clear(&top); geezer_listing_clear(&releases);
        return fail(client, "request cancelled");
    }
    out->entries = g_steal_pointer(&top.entries);
    out->length = top.length; top.length = 0;
    out->releases = g_steal_pointer(&releases.entries);
    out->releases_length = releases.length; releases.length = 0;
    out->release_order = order;
    out->release_cursor = g_steal_pointer(&releases.release_cursor);
    out->releases_has_more = !releases_ok || releases.has_more;
    out->releases_failed = !releases_ok;
    geezer_listing_clear(&top); geezer_listing_clear(&releases);
    if (!header_ok && !top_ok && !releases_ok)
        return fail(client, "Unable to load this artist. Try again.");
    if (!header_ok || !top_ok) {
        out->notice = g_strdup(!top_ok ?
            "Top tracks could not be loaded. Open the full top-track list to retry." :
            "Artist details are unavailable. You can still explore the music below.");
    }
    client->error[0] = '\0';
    return 0;
}

static int search_overview(GeezerService *client, struct route *route,
                            size_t offset, size_t limit, GeezerListing *out)
{
    if (offset || *route->action)
        return fail(client, "Open a search category to load more results.");
    if (!route->query || !g_utf8_validate(route->query, -1, NULL) ||
        g_utf8_strlen(route->query, -1) > 256)
        return fail(client, "Enter a search of at most 256 characters.");
    gboolean non_space = FALSE;
    for (const gchar *p = route->query; *p; p = g_utf8_next_char(p)) {
        gunichar character = g_utf8_get_char(p);
        if (g_unichar_iscntrl(character))
            return fail(client, "Search text must not contain control characters.");
        non_space |= !g_unichar_isspace(character);
    }
    if (!non_space) return fail(client, "Enter a search query.");
    g_strstrip(route->query);
    /* Authenticate once before the independent categories. An account error
     * must not become four retries or a misleading partial-result notice. */
    if (service_client_auth(client) < 0) return -1;

    static const char *categories[] = {"track", "artist", "album", "playlist"};
    gchar *escaped = g_uri_escape_string(route->query, NULL, FALSE);
    guint succeeded = 0;
    out->search_all = TRUE;
    out->title = g_strdup("Search results");
    /* Track rows keep the full typed search as their playback context. They
     * remain first and in provider order; the heterogeneous overview itself
     * is not a playable collection. */
    out->play_path = g_strdup_printf("/search/track?q=%s", escaped);
    for (guint i = 0; i < G_N_ELEMENTS(categories); ++i) {
        if (cancelled(client)) {
            g_free(escaped);
            return fail(client, "request cancelled");
        }
        gchar *path = g_strdup_printf("/search/%s?q=%s", categories[i], escaped);
        GeezerListing section = {0};
        int result = browse_entries(client, path, 0, MIN(limit, (size_t)6), &section);
        g_free(path);
        if (cancelled(client)) {
            geezer_listing_clear(&section);
            g_free(escaped);
            return fail(client, "request cancelled");
        }
        if (result < 0) {
            geezer_listing_clear(&section);
            continue;
        }
        ++succeeded; /* A successful empty category is still a valid result. */
        if (section.length) {
            GeezerEntry *entries = realloc(out->entries,
                (out->length + section.length) * sizeof *entries);
            if (!entries) {
                geezer_listing_clear(&section);
                g_free(escaped);
                return fail(client, "out of memory");
            }
            out->entries = entries;
            memcpy(out->entries + out->length, section.entries,
                   section.length * sizeof *entries);
            out->length += section.length;
            g_clear_pointer(&section.entries, g_free);
            section.length = 0;
        }
        geezer_listing_clear(&section);
    }
    g_free(escaped);
    if (!succeeded) return fail(client, "Search results could not be loaded. Try again.");
    if (succeeded != G_N_ELEMENTS(categories))
        out->notice = g_strdup("Some search categories could not be loaded. Choose a category to retry.");
    client->error[0] = '\0';
    return 0;
}

static int related_artists(GeezerService *service, const char *artist_id, gsize offset, gsize limit, GeezerListing *page);

static int service_browse(GeezerService *client, const char *path, size_t offset,
                          size_t limit, GeezerReleaseOrder order, gboolean find, GeezerListing *out)
{
    memset(out, 0, sizeof *out);
    if (!limit || limit > MAX_BROWSE_LIMIT || offset > MAX_TRACKS)
        return fail(client, "invalid listing offset/limit");
    struct route route;
    if (parse_route(client, path, &route) < 0) return -1;
    int result;
    if (!*route.kind) {
        result = home_albums(client, offset, limit, out);
        if (result < 0 && !cancelled(client)) {
            geezer_listing_clear(out);
            out->notice = g_strdup("Recent listening is unavailable. You can still use Flow and browse your library.");
            client->error[0] = '\0';
            result = 0;
        }
        if (result == 0) {
            out->playable = FALSE;
            out->title = g_strdup("Home");
        }
    } else if (!strcmp(route.kind, "artist") && digits(route.id) && !*route.action) {
        result = offset ? fail(client, "artist pages require offset zero") : artist_landing(client, &route, order, out);
    } else if (!strcmp(route.kind, "artist") && !strcmp(route.action, "related")) {
        result = related_artists(client, route.id + strspn(route.id, "0"), offset, limit, out);
        out->offset_pages = TRUE;
        out->page_length = out->length;
    } else if (!strcmp(route.kind, "playlists") && !*route.id && !*route.action) {
        result = read_playlist_library(client, offset, limit, false, out, NULL);
    } else if (!strcmp(route.kind, "search") && !strcmp(route.id, "all")) {
        result = search_overview(client, &route, offset, limit, out);
    } else {
        result = browse_entries(client, path, offset, limit, out);
        if (result == 0) {
            if (!find && !strcmp(route.kind, "albums")) enrich_album_cards(client, out, false);
            if (out->playable) out->play_path = g_strdup(path);
            gboolean album = !strcmp(route.kind, "album") && digits(route.id) && !*route.action;
            gboolean playlist = !strcmp(route.kind, "playlist") && digits(route.id) && !*route.action;
            if (album || playlist || !strcmp(route.kind, "smart")) {
                out->kind = album ? GEEZER_ENTITY_ALBUM : GEEZER_ENTITY_PLAYLIST;
                if (album)
                    for (gsize i = 0; i < out->length; ++i)
                        if (!out->entries[i].album_path)
                            out->entries[i].album_path = g_strdup_printf("/album/%s", route.id);
                if (!offset) {
                    if (playlist && !detail_header(client, &route, out, NULL))
                        out->notice = g_strdup("Some collection details are unavailable. The track list is still usable.");
                    if ((!out->art_uri || !*out->art_uri) && out->length) {
                        g_free(out->art_uri);
                        out->art_uri = g_strdup(out->entries[0].art_uri);
                    }
                }
            }
        }
    }
    free(route.query);
    if (result < 0) geezer_listing_clear(out);
    return result;
}

static int append_tracks(GeezerService *client, const struct route *route, const struct page *page,
                         size_t received, bool check_repeat, GArray *unknown, GPtrArray *tracks)
{
    if (page->kind != ITEM_TRACK) return fail(client, "path is not a playable track list");
    if (received > MAX_TRACKS - tracks->len)
        return fail(client, "queue exceeds %u tracks", MAX_TRACKS);
    bool public_fields = artist_radio(route);
    const cJSON *item;
    /* Only compare whole pages: individual duplicate occurrences belong in the queue. */
    if (check_repeat && received) {
        size_t i = tracks->len - received;
        cJSON_ArrayForEach(item, page->array) {
            const GeezerTrack *previous = g_ptr_array_index(tracks, i);
            char buf[33];
            if (strcmp(previous->id, track_id(item, public_fields, buf))) break;
            ++i;
        }
        if (i == tracks->len) return fail(client, "endpoint ignored pagination offset");
    }
    cJSON_ArrayForEach(item, page->array) {
        if (cancelled(client)) return fail(client, "request cancelled");
        GeezerTrack *track = g_try_new(GeezerTrack, 1);
        if (!track) return fail(client, "out of memory");
        if (track_from_json(client, item, public_fields, track) < 0) {
            geezer_track_free(track);
            return -1;
        }
        track->unavailable = track_unavailable(item, unknown, tracks->len);
        if (unknown && !track->album_path) track->album_path = g_strdup_printf("/album/%s", route->id);
        g_ptr_array_add(tracks, track);
    }
    return 0;
}

static int service_collect(GeezerService *client, const char *path, GPtrArray *tracks)
{
    struct route route;
    if (parse_route(client, path, &route) < 0) return -1;
    if (!*route.kind) return fail(client, "Home is not a playable collection");
    g_autoptr(GArray) unknown = !strcmp(route.kind, "album") ? g_array_new(FALSE, FALSE, sizeof(size_t)) : NULL;
    bool playlist = !strcmp(route.kind, "playlist") || !strcmp(route.kind, "loved");
    gint64 expected_total = -1;
    bool promised = false;
    size_t previous = 0;
    int result;
    for (;;) {
        struct page page;
        size_t offset = tracks->len;
        if (cancelled(client)) { result = fail(client, "request cancelled"); break; }
        bool exact = false;
        result = request_page(client, &route, offset, PAGE_SIZE, &page, playlist ? &exact : NULL);
        if (result < 0) break;
        size_t received = (size_t)cJSON_GetArraySize(page.array);
        bool more, check_repeat;
        if (playlist) {
            enum saved_extent extent = song_page_extent(&page, exact, offset, received, PAGE_SIZE, &expected_total);
            if (extent == SAVED_INVALID || (promised && !received))
                result = fail(client, "Deezer returned incomplete or inconsistent playlist pagination");
            else if (expected_total > MAX_TRACKS)
                result = fail(client, "queue exceeds %u tracks", MAX_TRACKS);
            promised = extent == SAVED_MORE;
            more = promised || (extent == SAVED_UNKNOWN && received == PAGE_SIZE);
            /* A matching start distinguishes an intentional duplicate block from a replay. */
            check_repeat = received == PAGE_SIZE && !page.positioned;
        } else {
            more = page.pageable && received && (page.total ? offset + received < page.total : received >= PAGE_SIZE);
            check_repeat = page.pageable && !page.positioned && (more || received >= PAGE_SIZE);
        }
        if (!result) result = append_tracks(client, &route, &page, received, check_repeat && previous == received, unknown, tracks);
        previous = received;
        cJSON_Delete(page.document);
        if (result < 0 || !more) break;
    }
    free(route.query);
    if (result < 0) return -1;
    if (!tracks->len && !artist_radio(&route)) return fail(client, "no playable tracks returned");
    if (unknown && unknown->len && !cancelled(client))
        cJSON_Delete(album_metadata(client, route.id, unknown, NULL, tracks));
    return 0;
}

static gboolean begin_operation(GeezerService *service, GError **error)
{
    if (!service) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "Cannot create a service session; check the ARL and quality settings");
        return FALSE;
    }
    service->error[0] = '\0';
    if (service->cancel && g_cancellable_set_error_if_cancelled(service->cancel, error)) {
        service->reuse_failed = true;
        return FALSE;
    }
    return TRUE;
}

static gboolean operation_failed(GeezerService *service, GError **error)
{
    if (service) service->reuse_failed = true;
    if (service && service->cancel &&
        g_cancellable_set_error_if_cancelled(service->cancel, error)) return FALSE;
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                        service && *service->error ? service->error : "The service request failed");
    return FALSE;
}

gboolean geezer_service_authenticate(GeezerService *service, gchar **display_name,
                                     GError **error)
{
    if (display_name) *display_name = NULL;
    if (!begin_operation(service, error)) return FALSE;
    if (authenticate(service) < 0) return operation_failed(service, error);
    if (cancelled(service)) return operation_failed(service, error);
    if (display_name) *display_name = g_strdup(service->display_name);
    return TRUE;
}

const gchar *geezer_service_account_art_uri(GeezerService *service)
{
    return service && service->authenticated ? service->account_art_uri : NULL;
}

const gchar *geezer_service_account_id(GeezerService *service)
{
    return service && service->authenticated ? service->user_id : NULL;
}

guint geezer_service_quality_limits(GeezerService *service)
{
    return service && service->authenticated ? service->quality_limits : 0;
}

/* Consumes body. Never retry, even on a token error: a lost reply does not
 * mean that the remote change didn't take effect. Auth and readback are reads. */
static cJSON *dispatch_write(GeezerService *service, const char *method, cJSON *body,
                             const char *token, struct write_status *status)
{
    service->write = status;
    cJSON *doc = gateway_with_token(service, method, body, token, &status->exact, NULL);
    service->write = NULL;
    cJSON_Delete(body);
    return doc;
}

static const char *listen_response_shape(const cJSON *value)
{
    /* Diagnostic labels are fixed application text. Never include returned
     * values, object keys, element counts or serialized response content. */
    if (!value) return "missing";
    if (cJSON_IsNull(value)) return "null";
    if (cJSON_IsTrue(value)) return "true";
    if (cJSON_IsFalse(value)) return "false";
    if (cJSON_IsNumber(value)) return "number";
    if (cJSON_IsString(value)) return *string(value) ? "string-nonempty" : "string-empty";
    if (cJSON_IsArray(value)) return value->child ? "array-nonempty" : "array-empty";
    if (cJSON_IsObject(value)) return value->child ? "object-nonempty" : "object-empty";
    return "unknown";
}

typedef enum {
    LISTEN_ANNOUNCEMENT,
    LISTEN_FINAL_REPORT
} ListenEvent;

static gboolean listen_send(GeezerService *service, ListenEvent event, cJSON *body, GError **error)
{
    if (!body) {
        fail(service, "Cannot allocate the listening report");
        return operation_failed(service, error);
    }
    if (service_client_auth(service) < 0) {
        cJSON_Delete(body);
        return operation_failed(service, error);
    }
    struct write_status status = {0};
    cJSON *document = dispatch_write(service, "log.listen", body, service->api_token, &status);
    if (!document) return operation_failed(service, error);
    const cJSON *result = field(document, "results");
    /* The gateway has already rejected explicit service errors. These two
     * event-specific result shapes were observed with an empty error array;
     * the final string is opaque and its contents are not interpreted.
     * Recognition does not independently verify history inclusion. */
    bool acknowledged = status.exact && (cJSON_IsTrue(result) ||
        (cJSON_IsObject(result) && !result->child) ||
        (event == LISTEN_ANNOUNCEMENT && cJSON_IsFalse(result)) ||
        (event == LISTEN_FINAL_REPORT && cJSON_IsString(result) && *string(result)));
    if (!acknowledged)
        fail(service, "Deezer did not confirm the listening report; the account outcome is uncertain "
                      "(response=%s; error=%s; results=%s)",
             listen_response_shape(document), listen_response_shape(field(document, "error")),
             listen_response_shape(result));
    cJSON_Delete(document);
    /* A lost/ambiguous response must never cause another log.listen write.
     * Cancellation cannot undo an already dispatched request either. */
    return acknowledged && !cancelled(service) ? TRUE : operation_failed(service, error);
}

gboolean geezer_service_announce_listen(GeezerService *service,
                                       const gchar *track_id, GError **error)
{
    if (!begin_operation(service, error)) return FALSE;
    if (!geezer_canonical_id_valid(track_id)) {
        service->reuse_failed = true;
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "A canonical positive track ID is required for a listen announcement");
        return FALSE;
    }
    /* Only the restricted decimal alphabet can reach this JSON string. */
    gchar *text = g_strdup_printf(
        "{\"next_media\":{\"media\":{\"id\":\"%s\",\"type\":\"song\"}}}", track_id);
    cJSON *body = geezer_json_parse(text);
    g_free(text);
    return listen_send(service, LISTEN_ANNOUNCEMENT, body, error);
}

gboolean geezer_service_report_listen(GeezerService *service,
                                     const GeezerListenReport *report,
                                     GError **error)
{
    if (!begin_operation(service, error)) return FALSE;
    if (!report || !geezer_canonical_id_valid(report->track_id) ||
        !supported_format(report->format) || !report->stream_id ||
        !g_uuid_string_is_valid(report->stream_id) || report->started_at <= 0 ||
        report->started_at > 9007199254740991LL || report->listened_seconds < 0 ||
        report->listened_seconds > 86400) {
        service->reuse_failed = true;
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "Listening report contains invalid identity, format or timing data");
        return FALSE;
    }
    /* Inputs above have restricted alphabets; all interpolated numbers have
     * exact JSON representations. The start epochs are observed wall-clock
     * timestamps, not reconstructed from duration after pauses/buffering. */
    gchar *text = g_strdup_printf(
        "{\"params\":{\"type\":%u,\"stat\":{\"seek\":%u,\"pause\":%u,\"sync\":0%s},"
        "\"lt\":%" G_GINT64_FORMAT ",\"timestamp\":%" G_GINT64_FORMAT ","
        "\"ts_listen\":%" G_GINT64_FORMAT ","
        "\"media\":{\"id\":\"%s\",\"type\":\"song\",\"format\":\"%s\"},"
        "\"payload\":{},\"dev\":{\"v\":\"" GEEZER_VERSION "\",\"t\":0},"
        "\"ls\":[],\"is_shuffle\":%s,\"stream_id\":\"%s\"}}",
        report->in_mix ? 1u : 0u, report->seeks, report->pauses,
        report->skipped ? ",\"next\":true" : "", report->listened_seconds,
        report->started_at, report->started_at, report->track_id, report->format,
        report->shuffled ? "true" : "false", report->stream_id);
    cJSON *body = geezer_json_parse(text);
    g_free(text);
    return listen_send(service, LISTEN_FINAL_REPORT, body, error);
}

GHashTable *geezer_service_favourites(GeezerService *service, GError **error)
{
    if (!begin_operation(service, error)) return NULL;
    GHashTable *paths = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    size_t raw_count = 0;
    for (guint i = 0; i < G_N_ELEMENTS(favourite_kinds); ++i) {
        if (favourite_category(service, &favourite_kinds[i], paths, &raw_count) < 0) {
            g_hash_table_unref(paths);
            operation_failed(service, error);
            return NULL;
        }
    }
    return paths;
}

gboolean geezer_service_set_favourite(GeezerService *service, const gchar *path,
                                      gboolean favourite, gint *dispatched, GError **error)
{
    if (dispatched) *dispatched = FALSE;
    if (!begin_operation(service, error)) return FALSE;
    gchar *canonical = geezer_service_favourite_path(path);
    if (!canonical) {
        service->reuse_failed = true;
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "Choose a valid track, album or artist to change its favourite status");
        return FALSE;
    }
    const struct favourite_kind *kind = NULL;
    const char *id = strrchr(canonical, '/') + 1;
    for (guint i = 0; i < G_N_ELEMENTS(favourite_kinds); ++i)
        if (!strncmp(canonical + 1, favourite_kinds[i].kind, strlen(favourite_kinds[i].kind))) {
            kind = &favourite_kinds[i];
            break;
        }
    cJSON *body = cJSON_CreateObject(), *document = NULL;
    struct write_status status = {.dispatched = dispatched};
    gboolean success = FALSE;
    if (!body || !cJSON_AddStringToObject(body, kind->id_key, id))
        fail(service, "out of memory");
    else if (service_client_auth(service) == 0) {
        document = dispatch_write(service, favourite ? kind->add_method : kind->remove_method,
                                  g_steal_pointer(&body), service->api_token, &status);

    }
    cJSON_Delete(body);
    if (document) {
        const cJSON *result = field(document, "results");
        if (!status.exact || !result || cJSON_IsNull(result))
            fail(service, "Deezer did not confirm the favourite change; refresh favourites to check its status");
        else if (cJSON_IsTrue(result)) success = TRUE;
        else if (!cancelled(service)) {
            /* Some gateway methods acknowledge idempotent edits differently.
             * Confirm the account state without interpreting an undocumented
             * payload as success or automatically retrying the mutation. */
            GHashTable *paths = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
            size_t raw_count = 0;
            if (favourite_category(service, kind, paths, &raw_count) == 0) {
                success = g_hash_table_contains(paths, canonical) == !!favourite;
                if (!success)
                    fail(service, "Deezer did not confirm the requested favourite status; refresh to try again");
            }
            g_hash_table_unref(paths);
        }
    }
    cJSON_Delete(document);
    g_free(canonical);
    return success && !cancelled(service) ? TRUE : operation_failed(service, error);
}


gboolean geezer_service_playlist_user_matches(GeezerService *service, const gchar *account_id)
{
    return service && service->authenticated && service->playlist_user_exact && account_id &&
        !strcmp(account_id, geezer_service_account_id(service));
}

static int playlist_account(GeezerService *service, const char *account_id, bool writing)
{
    if (!geezer_canonical_id_valid(account_id)) return fail(service, "A verified account ID is required");
    bool cached = service->authenticated;
    if (service_client_auth(service) < 0) return -1;
    if (!service->playlist_account_exact || strcmp(account_id, service->user_id)) {
        if (!writing && geezer_service_playlist_user_matches(service, account_id)) return PLAYLIST_BROWSE_ONLY;
        return fail(service, "Cannot verify the playlist account");
    }
    if (cached && writing) {
        /* A reused handle must provide fresh evidence too. Do not invalidate
         * borrowed account strings (account_id itself can be one of them). */
        cJSON *doc = get_user_data(service);
        if (!doc) return -1;
        const cJSON *user = single_field(single_field(doc, "results"), "USER");
        char buf[33];
        bool same = service->playlist_account_exact && !strcmp(account_id, decimal_id(single_field(user, "USER_ID"), buf)) &&
            !strcmp(service->loved_id, decimal_id(single_field(user, "LOVEDTRACKS_ID"), buf));
        cJSON_Delete(doc);
        if (!same) {
            service->playlist_user_exact = service->playlist_account_exact = false;
            return fail(service, "The playlist account has changed");
        }
    }
    return 0;
}

gboolean geezer_service_playlists_with_membership(GeezerService *service, const gchar *account_id,
                                                  GeezerListing *out, gboolean *membership_known, GError **error)
{
    g_return_val_if_fail(membership_known != NULL, FALSE);
    *membership_known = FALSE;
    g_return_val_if_fail(out != NULL, FALSE);
    *out = (GeezerListing){0};
    if (!begin_operation(service, error)) return FALSE;
    struct playlist_membership membership = {0};
    int result = playlist_account(service, account_id, false);
    if (!result) result = read_playlist_library(service, 0, GEEZER_PLAYLIST_EDIT_LIMIT, true, out, &membership);
    if (!result && !cancelled(service)) {
        *membership_known = membership.complete;
        return TRUE;
    }
    geezer_listing_clear(out);
    if (result == PLAYLIST_BROWSE_ONLY && !cancelled(service)) {
        service->reuse_failed = true;
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Profile is not a verified playlist snapshot");
        return FALSE;
    }
    return operation_failed(service, error);
}

/* A single page ties the owner, count and all raw song IDs to the same
 * response. Never stitch potentially changing pages or count rendered rows. */
static const cJSON *complete_playlist_songs(const cJSON *results)
{
    const cJSON *songs = single_field(results, "SONGS"), *rows = single_field(songs, "data");
    int count = cJSON_GetArraySize(rows);
    if (!cJSON_IsArray(rows) || !count || !complete_playlist_section(songs, count, true)) return NULL;
    const cJSON *header = single_field(results, "DATA");
    for (size_t i = 0; track_count_keys[i]; ++i) {
        const cJSON *value = single_field(header, track_count_keys[i]);
        if (value && !count_is(value, count)) return NULL;
    }
    return rows;
}

static const char *playlist_song_id(const cJSON *item, char buf[33])
{
    const cJSON *entity = single_field(item, "__TYPE__");
    return entity && strcmp(string(entity), "song") ? "" : record_id(item, "SNG_ID", buf);
}

static bool unique_playlist_song(const cJSON *results, const char *track_id)
{
    const cJSON *rows = complete_playlist_songs(results);
    unsigned matches = 0;
    const cJSON *item;
    cJSON_ArrayForEach(item, rows) {
        char buf[33];
        const char *id = playlist_song_id(item, buf);
        if (!*id) return false;
        if (!strcmp(id, track_id)) ++matches;
    }
    return matches == 1;
}

static const char *playlist_path_id(const char *path)
{
    const char *id = path && g_str_has_prefix(path, "/playlist/") ? path + strlen("/playlist/") : NULL;
    return geezer_canonical_id_valid(id) ? id : NULL;
}

static cJSON *playlist_write_page(GeezerService *service, const char *account_id, const char *pid,
                                  unsigned limit, bool *exact)
{
    if (playlist_account(service, account_id, true) < 0) return NULL;
    if (!strcmp(pid, service->loved_id)) {
        fail(service, "Favourites is not an editable playlist");
        return NULL;
    }
    return playlist_page(service, pid, limit, exact);
}


static int profile_flag(const cJSON *value)
{
    if (cJSON_IsBool(value)) return cJSON_IsTrue(value);
    if (cJSON_IsNumber(value) && (value->valuedouble == 0 || value->valuedouble == 1)) return (int)value->valuedouble;
    return -1;
}

/* Replace, never reuse, the prior read's permission and form token. */
static int read_profile_privacy(GeezerService *service, const char *expected, char **form)
{
    g_clear_pointer(form, g_free);
    bool exact = false, kid_exact = false;
    cJSON *doc = request_user_data(service, &exact, &kid_exact);
    const cJSON *results = single_field(doc, "results"), *user = single_field(results, "USER");
    const cJSON *global = single_field(single_field(user, "SETTING"), "global");
    int social = profile_flag(single_field(global, "social"));
    char id[33];
    int state = -1;
    if (!exact || strcmp(expected, record_id(user, "USER_ID", id)))
        fail(service, "Cannot verify the account for profile privacy");
    else if (social < 0)
        fail(service, "Profile privacy is unavailable");
    else {
        /* app-web's account route disables this control for IS_KID, default
         * true. Strings (even "0") are truthy there; unknown is not a grant. */
        const cJSON *kid = single_field(single_field(user, "MULTI_ACCOUNT"), "IS_KID");
        const char *token = string(single_field(results, "checkForm"));
        if (kid_exact && profile_flag(kid) == 0 && *token) *form = g_strdup(token);
        state = !social;
    }
    cJSON_Delete(doc);
    return state;
}

gboolean geezer_service_profile_privacy(GeezerService *service, const gchar *expected_user_id,
                                       gint requested, gboolean *is_private, gboolean *can_edit, GError **error)
{
    if (!begin_operation(service, error)) return FALSE;
    if (!geezer_canonical_id_valid(expected_user_id) || requested < -1 || requested > 1 || !is_private || !can_edit || can_edit == is_private) {
        service->reuse_failed = true;
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Invalid profile privacy request");
        return FALSE;
    }
    if (strcmp(service->expected_id, expected_user_id)) {
        fail(service, "The profile privacy account has changed");
        return operation_failed(service, error);
    }
    if ((!service->session || !*service->session) && start_session(service) < 0) {
        fail(service, "Cannot establish a signed-in session for profile privacy");
        return operation_failed(service, error);
    }
    g_autofree char *form = NULL;
    int state = read_profile_privacy(service, expected_user_id, &form);
    if (state < 0 || cancelled(service)) return operation_failed(service, error);
    if (requested >= 0 && !form) {
        fail(service, "Cannot verify permission to change profile privacy");
        return operation_failed(service, error);
    }
    if (requested >= 0 && requested != state) {
        cJSON *body = geezer_json_parse(requested ? "{\"settings\":{\"global\":{\"social\":0}}}" :
                                                   "{\"settings\":{\"global\":{\"social\":1}}}");
        if (!body) {
            fail(service, "Cannot construct the profile privacy request");
            return operation_failed(service, error);
        }
        struct write_status status = {0};
        cJSON *doc = dispatch_write(service, "user.setSettings", body, form, &status);
        bool received = status.exact && field(doc, "error") && field(doc, "results");
        cJSON_Delete(doc);
        if (received && !cancelled(service)) state = read_profile_privacy(service, expected_user_id, &form);
        if (!received || state != requested || cancelled(service)) {
            fail(service, "Profile privacy change not confirmed; refresh to check its status");
            return operation_failed(service, error);
        }
    }
    *is_private = state;
    *can_edit = form != NULL;
    return TRUE;
}

static gboolean send_playlist_edit(GeezerService *service, const char *method, cJSON *body,
                                    bool require_envelope, gint *dispatched, GError **error)
{
    if (!body) {
        fail(service, "Cannot construct the playlist request");
        return operation_failed(service, error);
    }
    struct write_status status = {.dispatched = dispatched};
    cJSON *doc = dispatch_write(service, method, body, service->api_token, &status);
    /* app-web requires error + results, checks a truthy delete result and
     * rejects false for favourite edits. Accept only the explicit true case.
     * Keep the existing track-edit compatibility for an absent error field. */
    bool ack = status.exact && (!require_envelope || field(doc, "error")) && cJSON_IsTrue(field(doc, "results"));
    if (!ack && (doc || require_envelope)) fail(service, "Deezer did not confirm the playlist edit; refresh to check its status");
    cJSON_Delete(doc);
    return ack && !cancelled(service) ? TRUE : operation_failed(service, error);
}

gboolean geezer_service_edit_playlist_track(GeezerService *service, const gchar *account_id,
                                            const gchar *playlist_path, const gchar *track_path,
                                            gboolean add, gint *dispatched, GError **error)
{
    if (dispatched) g_atomic_int_set(dispatched, FALSE);
    if (!begin_operation(service, error)) return FALSE;
    const char *pid = playlist_path_id(playlist_path);
    const char *tid = track_path && g_str_has_prefix(track_path, "/track/") ? track_path + strlen("/track/") : NULL;
    if (!pid || !geezer_canonical_id_valid(tid)) {
        fail(service, "Choose a canonical playlist and track path");
        return operation_failed(service, error);
    }
    bool exact = false;
    cJSON *doc = playlist_write_page(service, account_id, pid, add ? 1 : GEEZER_PLAYLIST_EDIT_LIMIT, &exact);
    if (!doc) return operation_failed(service, error);
    const cJSON *results = single_field(doc, "results");
    char buf[33];
    bool owned = exact && playlist_access(service, single_field(results, "DATA"), pid, false, buf).owned;
    bool safe = owned && (add || unique_playlist_song(results, tid));
    cJSON_Delete(doc);
    if (!safe) {
        if (owned) fail(service, "Removal requires one matching song in a complete playlist of at most %u tracks",
                        GEEZER_PLAYLIST_EDIT_LIMIT);
        else fail(service, "Cannot verify this playlist as an editable playlist you own");
        return operation_failed(service, error);
    }
    /* Deezer's web player pairs a positive catalogue ID with 0 (not an
     * occurrence index). refreezer sends these tuples without web context. */
    g_autofree char *text = g_strdup_printf("{\"playlist_id\":\"%s\",\"songs\":[[\"%s\",0]]%s}",
                                        pid, tid, add ? ",\"offset\":-1" : "");
    return send_playlist_edit(service, add ? "playlist.addSongs" : "playlist.deleteSongs", geezer_json_parse(text), false, dispatched, error);
}


gboolean geezer_service_manage_playlist(GeezerService *service, const gchar *account_id,
                                        const gchar *playlist_path, GeezerPlaylistAction action, GError **error)
{
    if (!begin_operation(service, error)) return FALSE;
    const char *pid = playlist_path_id(playlist_path);
    bool deleting = action == GEEZER_PLAYLIST_DELETE, following = action == GEEZER_PLAYLIST_FOLLOW;
    if (!pid || (!deleting && !following && action != GEEZER_PLAYLIST_UNFOLLOW) ||
        (!deleting && !playlist_numeric_id(pid))) {
        service->reuse_failed = true;
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Choose a valid playlist action and target ID");
        return FALSE;
    }
    bool exact = false;
    cJSON *doc = playlist_write_page(service, account_id, pid, 1, &exact);
    if (!doc) return operation_failed(service, error);
    const cJSON *data = single_field(single_field(doc, "results"), "DATA");
    char buf[33];
    struct playlist_access access = playlist_access(service, data, pid, false, buf);
    bool safe = exact && (deleting ? access.owned : access.followable);
    if (!safe) fail(service, "Cannot verify the playlist owner and type for this action");
    else if (!deleting) {
        /* The header can contradict the requested action. It never substitutes
         * for the fresh profile read, and we never invert a stale action. */
        struct playlist_membership membership = {.target = pid, .owner = access.owner,
            .type = count_is(single_field(data, "TYPE"), 5) ? 5 : 0};
        safe = playlist_favourite_agrees(data, !following);
        if (safe) {
            int result = read_playlist_library(service, 0, GEEZER_PLAYLIST_EDIT_LIMIT, true, NULL, &membership);
            safe = !result && (following ? membership.complete && !membership.present : membership.present);
        }
        if (!safe) fail(service, "Playlist membership is unknown or has changed; refresh before trying again");
    }
    cJSON_Delete(doc);
    if (!safe || cancelled(service)) return operation_failed(service, error);
    /* Context-free bodies as in refreezer lib/api/deezer.dart (2bb8009).
     * Only the two favourite methods take a JSON number; never round an ID. */
    const char *method = deleting ? "playlist.delete" : following ? "playlist.addFavorite" : "playlist.deleteFavorite";
    cJSON *body = cJSON_CreateObject();
    if (body && !(deleting ? cJSON_AddStringToObject(body, "playlist_id", pid) != NULL :
                  cJSON_AddItemToObjectCS(body, following ? "parent_playlist_id" : "playlist_id", numeric_id(pid)))) {
        cJSON_Delete(body);
        body = NULL;
    }
    return send_playlist_edit(service, method, body, true, NULL, error);
}

static bool playlist_title_valid(const char *title)
{
    if (!title || !g_utf8_validate(title, -1, NULL)) return false;
    for (const char *p = title; *p; p = g_utf8_next_char(p))
        if (!g_unichar_isspace(g_utf8_get_char(p))) return true;
    return false;
}

/* ReFreezer 2bb8009 lib/api/deezer.dart: each seed is [numeric ID, 0].
 * deezer-js 1.3.8 deezer/gw.js: PlaylistStatus is the create wire value.
 * Only validated decimal digits enter raw JSON; cJSON quotes both text fields. */
static gchar *create_playlist(GeezerService *service, const char *expected_user_id,
                              const char *title, const char *description, GeezerPlaylistVisibility visibility,
                              const char *songs, gint *dispatched, GError **error)
{
    if (!songs || !playlist_title_valid(title) || (description && !g_utf8_validate(description, -1, NULL)) ||
        (visibility != GEEZER_PLAYLIST_PUBLIC && visibility != GEEZER_PLAYLIST_PRIVATE &&
         visibility != GEEZER_PLAYLIST_COLLABORATIVE)) {
        service->reuse_failed = true;
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Invalid playlist title, description, visibility or seed track");
        return NULL;
    }
    if (playlist_account(service, expected_user_id, true) < 0 || cancelled(service)) {
        operation_failed(service, error);
        return NULL;
    }
    cJSON *body = cJSON_CreateObject();
    if (!body || !cJSON_AddStringToObject(body, "title", title) ||
        !cJSON_AddStringToObject(body, "description", description ? description : "") ||
        !cJSON_AddRawToObject(body, "songs", songs) || !cJSON_AddNumberToObject(body, "status", visibility)) {
        cJSON_Delete(body);
        fail(service, "Cannot construct the playlist request");
        operation_failed(service, error);
        return NULL;
    }
    struct write_status status = {.dispatched = dispatched};
    cJSON *doc = dispatch_write(service, "playlist.create", body, service->api_token, &status);
    char buf[33];
    const char *id = status.exact && field(doc, "error") ? decimal_id(field(doc, "results"), buf) : "";
    gchar *result = *id && strcmp(id, service->loved_id) ? g_strdup(id) : NULL;
    cJSON_Delete(doc);
    if (!result) {
        fail(service, "Deezer did not confirm playlist creation; refresh before trying again");
        operation_failed(service, error);
    }
    return result;
}

gchar *geezer_service_create_playlist(GeezerService *service, const char *expected_user_id,
                                      const char *title, const char *description, GeezerPlaylistVisibility visibility,
                                      const char *track_path, GError **error)
{
    if (!begin_operation(service, error)) return NULL;
    const char *tid = track_path && g_str_has_prefix(track_path, "/track/") ? track_path + strlen("/track/") : NULL;
    g_autofree char *songs = geezer_service_playlist_track_id_valid(tid) ? g_strdup_printf("[[%s,0]]", tid) : NULL;
    gchar *id = create_playlist(service, expected_user_id, title, description, visibility,
                                track_path ? songs : "[]", NULL, error);
    if (id && cancelled(service)) {
        g_free(id);
        operation_failed(service, error);
        return NULL;
    }
    return id;
}

static bool queue_playlist_songs(const GPtrArray *track_ids, GString *songs)
{
    if (!track_ids || !track_ids->len || track_ids->len > GEEZER_PLAYLIST_EDIT_LIMIT) return false;
    g_autoptr(GHashTable) seen = g_hash_table_new(g_str_hash, g_str_equal);
    g_string_append_c(songs, '[');
    for (guint i = 0; i < track_ids->len; ++i) {
        char *id = g_ptr_array_index(track_ids, i);
        if (!geezer_service_playlist_track_id_valid(id) || !g_hash_table_add(seen, id)) return false;
        g_string_append_printf(songs, "%s[%s,0]", i ? "," : "", id);
    }
    g_string_append_c(songs, ']');
    return true;
}

static bool queue_playlist_matches(GeezerService *service, const cJSON *results, const char *id,
                                   const char *title, const char *description, GeezerPlaylistVisibility visibility,
                                   const GPtrArray *track_ids)
{
    const cJSON *header = single_field(results, "DATA"), *status = single_field(header, "STATUS");
    const cJSON *name = single_field(header, "TITLE"), *desc = single_field(header, "DESCRIPTION");
    char buf[33];
    if (!playlist_access(service, header, id, false, buf).owned || (status && !count_is(status, visibility)) ||
        (name && strcmp(string(name), title)) || (desc && !cJSON_IsString(desc) && !cJSON_IsNull(desc)) ||
        (desc && strcmp(string(desc), description)))
        return false;
    const cJSON *rows = complete_playlist_songs(results);
    if (!rows || cJSON_GetArraySize(rows) != (int)track_ids->len) return false;
    guint i = 0;
    const cJSON *row;
    cJSON_ArrayForEach(row, rows)
        if (strcmp(playlist_song_id(row, buf), g_ptr_array_index(track_ids, i++))) return false;
    return true;
}

gchar *geezer_service_create_queue_playlist(GeezerService *service, const char *expected_user_id,
                                            const char *title, const char *description, GeezerPlaylistVisibility visibility,
                                            const GPtrArray *track_ids, gint *dispatched, gboolean *verified,
                                            GError **error)
{
    if (dispatched) g_atomic_int_set(dispatched, FALSE);
    if (verified && verified != dispatched) *verified = FALSE;
    if (!begin_operation(service, error)) return NULL;
    g_autoptr(GString) songs = g_string_new(NULL);
    if (!verified || verified == dispatched || !queue_playlist_songs(track_ids, songs)) {
        service->reuse_failed = true;
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "Invalid queue playlist tracks or verification output");
        return NULL;
    }
    if (!description) description = "";
    gchar *id = create_playlist(service, expected_user_id, title, description, visibility, songs->str, dispatched, error);
    if (!id) return NULL;

    /* Once acknowledged, even cancellation can only prevent verification. */
    bool exact = false;
    guint limit = MIN(track_ids->len + 1, GEEZER_PLAYLIST_EDIT_LIMIT);
    cJSON *page = cancelled(service) ? NULL : playlist_page(service, id, limit, &exact);
    *verified = page && exact && !cancelled(service) &&
        queue_playlist_matches(service, single_field(page, "results"), id, title, description, visibility, track_ids);
    cJSON_Delete(page);
    if (!*verified) service->reuse_failed = true;
    return id;
}

gboolean geezer_service_enrich_albums(GeezerService *service, GeezerListing *page, gboolean home,
                                     GError **error)
{
    if (!begin_operation(service, error)) return FALSE;
    if (!page || page->length > (home ? GEEZER_HOME_MAX_ITEMS : ALBUM_DATE_BATCH_SIZE) ||
        (page->length && !page->entries)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Expected one detached album page");
        return FALSE;
    }
    for (gsize i = 0; i < page->length; ++i) {
        const char *path = page->entries[i].path;
        if ((home && !page->entries[i].subtitle) || !path || !g_str_has_prefix(path, "/album/") ||
            strnlen(path + strlen("/album/"), 33) > 32 ||
            !geezer_canonical_id_valid(album_card_id(&page->entries[i]))) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Expected a saved album path");
            return FALSE;
        }
    }
    enrich_album_cards(service, page, home);
    return !cancelled(service) || operation_failed(service, error);
}

gboolean geezer_service_browse(GeezerService *service, const gchar *path,
                              gsize offset, gsize limit, GeezerListing *listing,
                              GError **error)
{
    return geezer_service_browse_ordered(service, path, offset, limit, GEEZER_RELEASE_ORDER_RANK, FALSE, listing, error);
}

gboolean geezer_service_browse_ordered(GeezerService *service, const gchar *path, gsize offset,
                                       gsize limit, GeezerReleaseOrder order, gboolean find,
                                       GeezerListing *listing, GError **error)
{
    g_return_val_if_fail(listing != NULL, FALSE);
    memset(listing, 0, sizeof *listing);
    if (!begin_operation(service, error)) return FALSE;
    if ((guint)order >= G_N_ELEMENTS(release_orders)) {
        fail(service, "Invalid discography order");
        return operation_failed(service, error);
    }
    if (service_browse(service, path, offset, limit, order, find, listing) < 0)
        return operation_failed(service, error);
    if (cancelled(service)) {
        geezer_listing_clear(listing);
        return operation_failed(service, error);
    }
    return TRUE;
}

static const char *artist_read_id(const char *path)
{
    const char *id = path && g_str_has_prefix(path, "/artist/") ? path + strlen("/artist/") : NULL;
    return geezer_canonical_id_valid(id) ? id : NULL;
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(cJSON, cJSON_Delete)

static const char *credit_label(const char *role, char label[65])
{
    static const struct { const char *key, *label; } labels[] = {
        {"main_artist", "Main artist"}, {"featuring", "Featured artist"}, {"artist", "Performer"},
        {"author", "Lyricist"}, {"composerlyricist", "Composer and lyricist"},
        {"vocalproducer", "Vocal producer"}, {"vocalengineer", "Vocal engineer"},
        {"recordingengineer", "Recording engineer"}, {"mixingengineer", "Mixing engineer"},
        {"masteringengineer", "Mastering engineer"}, {"soundengineer", "Sound engineer"}
    };
    for (size_t i = 0; i < G_N_ELEMENTS(labels); ++i)
        if (!strcmp(role, labels[i].key)) return labels[i].label;
    g_strlcpy(label, role, 65);
    *label = g_ascii_toupper(*label);
    return g_strdelimit(label, "_-", ' ');
}

gboolean geezer_service_track_credits(GeezerService *service, const gchar *path, gchar **title,
                                      gchar **text, GError **error)
{
    *title = *text = NULL;
    if (!begin_operation(service, error)) return FALSE;
    const char *id = path && g_str_has_prefix(path, "/track/") ? path + strlen("/track/") : NULL;
    if (!geezer_canonical_id_valid(id)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Expected a track path");
        return FALSE;
    }
    if (service_client_auth(service) < 0) return operation_failed(service, error);
    g_autoptr(cJSON) body = cJSON_CreateObject();
    if (!body || !cJSON_AddStringToObject(body, "SNG_ID", id)) return operation_failed(service, error);
    bool exact = false;
    g_autoptr(cJSON) doc = gateway_checked(service, "song.getData", body, &exact);
    if (!doc || cancelled(service)) return operation_failed(service, error);
    const cJSON *song = single_field(doc, "results"), *role, *name;
    char buf[33];
    if (!exact || strcmp(track_id(song, false, buf), id)) {
        fail(service, "Deezer returned credits for an invalid or different track");
        return operation_failed(service, error);
    }
    /* Contributor names have no IDs. Do not guess links from the artist roster. */
    const cJSON *credits = single_field(song, "SNG_CONTRIBUTORS");
    GString *out = g_string_new(NULL);
    guint count = 0;
    cJSON_ArrayForEach(role, credits) {
        char label[65];
        if (count == MAX_ARTIST_CREDITS) break;
        if (!cJSON_IsArray(role) || !role->string || !*role->string || strlen(role->string) >= sizeof label ||
            role->string[strspn(role->string, G_CSET_a_2_z G_CSET_A_2_Z G_CSET_DIGITS "_- ")]) continue;
        guint start = count;
        cJSON_ArrayForEach(name, role) {
            if (!credit_name_valid(string(name))) continue;
            if (count == start) g_string_append_printf(out, "%s%s: ", count ? "\n" : "", credit_label(role->string, label));
            else g_string_append(out, ", ");
            g_string_append(out, string(name));
            if (++count == MAX_ARTIST_CREDITS) break;
        }
    }
    const char *song_title = string(field(song, "SNG_TITLE"));
    if (credit_name_valid(song_title)) *title = g_strdup(song_title);
    *text = g_string_free(out, FALSE);
    return TRUE;
}

static const char *flow_field(const cJSON *item, const char *key)
{
    const cJSON *value = single_field(item, key);
    return string(value ? value : single_field(single_field(item, "data"), key));
}

static void discovery_entries(GeezerService *service, const cJSON *sections, GeezerListing *out)
{
    const char *paths[MAX_FLOW_CHOICES + GEEZER_HOME_MAX_ITEMS + 1] = {0};
    guint mixes = 0;
    const cJSON *section, *item;
    cJSON_ArrayForEach(section, sections) {
        const cJSON *items = single_field(section, "items");
        if (!cJSON_IsArray(items)) continue;
        cJSON_ArrayForEach(item, items) {
            if (cancelled(service)) return;
            const char *type = string(single_field(item, "type"));
            gboolean smart = !strcmp(type, "smarttracklist");
            if (smart ? mixes == GEEZER_HOME_MAX_ITEMS :
                strcmp(type, "flow") || out->length - mixes == MAX_FLOW_CHOICES) continue;
            const cJSON *data = single_field(item, "data");
            const char *id = smart ? string(single_field(data, "SMARTTRACKLIST_ID")) : flow_field(item, "id");
            const char *title = smart ? smart_title(data) : flow_field(item, "title");
            if ((!smart && !g_ascii_strcasecmp(id, "default")) || !credit_name_valid(title)) continue;
            g_autofree gchar *path = g_strconcat(smart ? "/smart/" : "/flow/", id, NULL);
            if (!(smart ? geezer_smart_path_valid(path) : geezer_flow_path_valid(path)) || g_strv_contains(paths, path)) continue;
            if (!out->entries) out->entries = g_new0(GeezerEntry, G_N_ELEMENTS(paths) - 1);
            GeezerEntry *entry = &out->entries[out->length];
            paths[out->length++] = entry->path = g_steal_pointer(&path);
            entry->title = g_strdup(title);
            if (smart) {
                char detail[96];
                entry_detail(data, ITEM_PLAYLIST, detail, sizeof(detail));
                entry->kind = GEEZER_ENTITY_PLAYLIST;
                entry->play_path = g_strdup(entry->path);
                entry->subtitle = g_strdup("Deezer");
                entry->detail = g_strdup(detail);
                entry->art_uri = smart_artwork(data);
                ++mixes;
            }
            if (out->length == G_N_ELEMENTS(paths) - 1) return;
        }
    }
}

gboolean geezer_service_home_discovery(GeezerService *service, const gchar *account_id,
                                       GeezerListing *out, GError **error)
{
    g_return_val_if_fail(out != NULL, FALSE);
    *out = (GeezerListing){0};
    if (!begin_operation(service, error)) return FALSE;
    if (!geezer_canonical_id_valid(account_id) || service_client_auth(service) < 0 ||
        !geezer_service_playlist_user_matches(service, account_id)) {
        if (!*service->error) fail(service, "Cannot verify the Home account");
        return operation_failed(service, error);
    }
    g_autoptr(cJSON) body = cJSON_CreateRaw("{\"PAGE\":\"home\",\"VERSION\":\"2.5\",\"LANG\":\"en\","
                                           "\"SUPPORT\":{\"filterable-grid\":[\"flow\"],\"horizontal-grid\":[\"smarttracklist\"]}}");
    bool exact = false;
    g_autoptr(cJSON) doc = body ? gateway_checked(service, "page.get", body, &exact) : NULL;
    if (!doc) return operation_failed(service, error);
    const cJSON *sections = single_field(single_field(doc, "results"), "sections");
    if (!exact || !cJSON_IsArray(sections)) {
        fail(service, "Deezer returned an invalid Home page");
        return operation_failed(service, error);
    }
    discovery_entries(service, sections, out);
    if (cancelled(service)) {
        geezer_listing_clear(out);
        return operation_failed(service, error);
    }
    return TRUE;
}

/* Neither the GETs nor the Pipe query use the handle's account session. Reject
 * lossy wire identities (including a decoded NUL) before interpreting the tree. */
static cJSON *artist_read_json(GeezerService *service, const char *url, const cJSON *body,
                               const char *jwt, const char *language_header, long timeout_ms)
{
    bool exact = false;
    cJSON *reply = request_json_checked(service, url, body, NULL, jwt, language_header, timeout_ms, &exact, NULL, WIRE_IDS);
    if (reply && !exact) {
        cJSON_Delete(reply);
        fail(service, "Invalid artist response from Deezer");
        return NULL;
    }
    return reply;
}

static cJSON *artist_query(GeezerService *service, const cJSON *body, const char *language, gint64 deadline)
{
    if (!body) { fail(service, "out of memory"); return NULL; }
    g_autoptr(cJSON) auth = artist_read_json(service, ANONYMOUS_AUTH_URL, NULL, NULL, NULL, 30000L);
    if (!auth) return NULL;
    const char *jwt = string(single_field(auth, "jwt"));
    long remaining = catalogue_remaining_ms(service, deadline);
    if (!remaining || !anonymous_jwt_valid(jwt)) {
        fail(service, "Anonymous catalogue login failed");
        return NULL;
    }
    return artist_read_json(service, CATALOGUE_URL, body, jwt, language, remaining);
}

gboolean geezer_service_artist_featured(GeezerService *service, const gchar *artist_path, GeezerReleaseOrder order,
                                       const gchar *cursor, GeezerListing *out, GError **error)
{
    g_return_val_if_fail(out != NULL, FALSE);
    *out = (GeezerListing){0};
    if (!begin_operation(service, error)) return FALSE;
    const char *id = artist_read_id(artist_path);
    /* The last field is opaque and may contain colons. Unlike the main view,
     * this connection has no section transitions or filtered edges. */
    g_auto(GStrv) parts = cursor && strnlen(cursor, 4201) <= 4200 ? g_strsplit(cursor, ":", 5) : NULL;
    guint64 raw = 0;
    if (!id || (guint)order >= G_N_ELEMENTS(release_orders) || (cursor && (!parts || g_strv_length(parts) != 5 ||
        strcmp(parts[0], "featured1") || strcmp(parts[1], id) || strcmp(parts[2], release_orders[order]) ||
        !g_ascii_string_to_unsigned(parts[3], 10, 1, GEEZER_ARTIST_RELEASE_LIMIT - 1, &raw, NULL) ||
        !wire_cursor_valid(parts[4])))) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Invalid featured artist page request");
        return FALSE;
    }
    const char *after = parts ? parts[4] : NULL;
    gsize first = MIN(GEEZER_ARTIST_RELEASE_PAGE_SIZE, GEEZER_ARTIST_RELEASE_LIMIT - raw);
    gint64 deadline = g_get_monotonic_time() + 30 * G_TIME_SPAN_SECOND;
    g_autoptr(cJSON) body = release_request(id, order, NULL, after, first);
    g_autoptr(cJSON) reply = artist_query(service, body, NULL, deadline);
    if (!reply) return operation_failed(service, error);
    struct release_position pos = {.raw = (gsize)raw, .after = g_strdup(after)};
    int result = read_release_connection(service, reply, id, NULL, &pos, first, out);
    g_autofree char *next = pos.after;
    if (!result && !catalogue_remaining_ms(service, deadline)) result = fail(service, "Discography request did not complete");
    if (result < 0) {
        geezer_listing_clear(out);
        return operation_failed(service, error);
    }
    out->release_order = order;
    if (next && pos.raw == GEEZER_ARTIST_RELEASE_LIMIT) out->notice = g_strdup(GEEZER_ARTIST_RELEASE_LIMIT_NOTICE);
    else if (next) {
        out->has_more = TRUE;
        out->release_cursor = g_strdup_printf("featured1:%s:%s:%zu:%s", id, release_orders[order], pos.raw, next);
    }
    return TRUE;
}

/* GLib's message-language preference includes POSIX codesets and modifiers.
 * Send one language tag, never an arbitrary environment string or a locale change. */
static gchar *bio_language_header(void)
{
    for (const gchar *const *names = g_get_language_names(); *names; ++names) {
        size_t len = strcspn(*names, ".@");
        if (len < 2 || len > 63) continue;
        char tag[64];
        memcpy(tag, *names, len);
        tag[len] = '\0';
        if (!g_ascii_strcasecmp(tag, "POSIX")) continue;
        g_strdelimit(tag, "_", '-');
        size_t primary = strspn(tag, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ");
        if (primary < 2 || primary > 8) continue;
        size_t end = primary;
        while (tag[end] == '-') {
            size_t n = 0;
            while (g_ascii_isalnum(tag[end + 1 + n])) ++n;
            if (!n || n > 8) break;
            end += 1 + n;
        }
        if (!tag[end]) return g_strconcat("Accept-Language: ", tag, NULL);
    }
    return NULL;
}

/* A pending separator spans inline nodes; emit it only between visible characters. */
enum bio_gap { BIO_JOIN, BIO_SPACE, BIO_LINE, BIO_PARAGRAPH };

static void bio_characters(const char *p, GString *out, enum bio_gap *gap)
{
    for (; *p; p = g_utf8_next_char(p)) {
        gunichar ch = g_utf8_get_char(p);
        if (ch == '\r' && p[1] == '\n') ++p;
        if (ch == '\n' || ch == '\r' || ch == 0x2028) *gap = *gap >= BIO_LINE ? BIO_PARAGRAPH : BIO_LINE;
        else if (ch == 0x2029) *gap = BIO_PARAGRAPH;
        else if (g_unichar_isspace(ch)) *gap = MAX(*gap, BIO_SPACE);
        else if (!g_unichar_iscntrl(ch) && !(ch >= 0x202a && ch <= 0x202e) && !(ch >= 0x2066 && ch <= 0x2069)) {
            if (out->len && *gap) g_string_append(out, *gap == BIO_PARAGRAPH ? "\n\n" : *gap == BIO_LINE ? "\n" : " ");
            g_string_append_unichar(out, ch);
            *gap = BIO_JOIN;
        }
    }
}

static bool bio_nodes(const xmlNode *node, GString *out, enum bio_gap *gap, unsigned depth)
{
    if (depth > 128) return false;
    for (; node; node = node->next) {
        if (node->type == XML_TEXT_NODE) bio_characters((const char *)node->content, out, gap);
        if (node->type != XML_ELEMENT_NODE) continue;
        const char *tag = (const char *)node->name;
        if (!strcmp(tag, "head") || !strcmp(tag, "script") || !strcmp(tag, "style") || !strcmp(tag, "template")) continue;
        if (!strcmp(tag, "br")) *gap = *gap >= BIO_LINE ? BIO_PARAGRAPH : BIO_LINE;
        bool block = !strcmp(tag, "p") || !strcmp(tag, "div") || !strcmp(tag, "li");
        if (block) *gap = BIO_PARAGRAPH;
        if (node->children && !bio_nodes(node->children, out, gap, depth + 1)) return false;
        if (block) *gap = BIO_PARAGRAPH;
    }
    return out->len <= MAX_BIO_BYTES;
}

static bool bio_plain_text(const char *p, gchar **text)
{
    size_t length = strnlen(p, MAX_BIO_BYTES + 1);
    if (length > MAX_BIO_BYTES || !g_utf8_validate(p, (gssize)length, NULL)) return false;
    if (!length) return true;
    /* HTML's in-memory reader decodes built-in entities but doesn't load DTDs
     * or linked resources. No XML fallback, XInclude pass or global settings. */
    xmlDoc *doc = htmlReadMemory(p, (int)length, NULL, "UTF-8",
        HTML_PARSE_NONET | HTML_PARSE_NODEFDTD | HTML_PARSE_NOERROR | HTML_PARSE_NOWARNING);
    if (!doc) return false;
    g_autoptr(GString) out = g_string_new(NULL);
    enum bio_gap gap = BIO_JOIN;
    bool ok = bio_nodes(xmlDocGetRootElement(doc), out, &gap, 0);
    xmlFreeDoc(doc);
    if (ok && out->len) *text = g_string_free(g_steal_pointer(&out), FALSE);
    return ok;
}

static bool bio_not_provided(const char *message)
{
    return !g_ascii_strcasecmp(message, "Not provided") || !g_ascii_strcasecmp(message, "Not provided.");
}

/* A field-level 'not provided' is absence, not permission to discard other
 * GraphQL errors (including partial data or a failure to identify the artist). */
static bool bio_errors_clear(const cJSON *errors, bool absent)
{
    if (!errors) return true;
    if (!cJSON_IsArray(errors)) return false;
    const cJSON *item;
    cJSON_ArrayForEach(item, errors) {
        const cJSON *path = single_field(item, "path");
        int n = cJSON_GetArraySize(path);
        const char *msg = string(single_field(item, "message"));
        if (!absent || !cJSON_IsArray(path) || (n != 2 && n != 3) ||
            strcmp(string(cJSON_GetArrayItem(path, 0)), "artist") || strcmp(string(cJSON_GetArrayItem(path, 1)), "bio") ||
            (n == 3 && strcmp(string(cJSON_GetArrayItem(path, 2)), "full")) ||
            (!bio_not_provided(msg) &&
             strcmp(string(single_field(single_field(item, "extensions"), "code")), "NOT_PROVIDED"))) return false;
    }
    return true;
}

gboolean geezer_service_artist_bio(GeezerService *service, const gchar *artist_path,
                                   gchar **text, GError **error)
{
    g_return_val_if_fail(text != NULL, FALSE);
    *text = NULL;
    if (!begin_operation(service, error)) return FALSE;
    const char *id = artist_read_id(artist_path);
    if (!id) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Expected a canonical artist path");
        return FALSE;
    }
    gint64 deadline = g_get_monotonic_time() + 30 * G_TIME_SPAN_SECOND;
    g_autoptr(cJSON) body = cJSON_CreateObject();
    cJSON *vars = cJSON_AddObjectToObject(body, "variables");
    if (!vars || !cJSON_AddStringToObject(vars, "id", id) || !cJSON_AddStringToObject(body, "query",
        "query GeezerArtistBio($id:String!){artist(artistId:$id){id bio{full}}}")) {
        fail(service, "out of memory");
        return operation_failed(service, error);
    }
    g_autofree gchar *language = bio_language_header();
    g_autoptr(cJSON) reply = artist_query(service, body, language, deadline);
    if (!reply) return operation_failed(service, error);
    const cJSON *artist = single_field(single_field(reply, "data"), "artist");
    const cJSON *bio = single_field(artist, "bio"), *full = single_field(bio, "full");
    char buf[33];
    g_autofree gchar *plain = NULL;
    if (strcmp(entity_id(single_field(artist, "id"), buf), id) || (bio && !cJSON_IsNull(bio) && !cJSON_IsObject(bio)) ||
        (full && !cJSON_IsNull(full) && (!cJSON_IsString(full) || !bio_plain_text(string(full), &plain))) ||
        !bio_errors_clear(single_field(reply, "errors"), !plain || bio_not_provided(plain))) {
        fail(service, "Invalid artist biography response from Deezer");
        return operation_failed(service, error);
    }
    if (cancelled(service)) return operation_failed(service, error);
    if (plain && !bio_not_provided(plain)) *text = g_steal_pointer(&plain);
    return TRUE;
}

static int related_artists(GeezerService *service, const char *artist_id, gsize offset, gsize limit, GeezerListing *page)
{
    if (!geezer_canonical_id_valid(artist_id)) return fail(service, "Invalid artist ID");
    g_autofree gchar *url = g_strdup_printf("https://api.deezer.com/artist/%s/related?index=%zu&limit=%zu", artist_id, offset, limit);
    g_autoptr(cJSON) reply = artist_read_json(service, url, NULL, NULL, NULL, 30000L);
    if (!reply) return -1;
    const cJSON *data = single_field(reply, "data"), *total = single_field(reply, "total"), *next = single_field(reply, "next");
    gsize count = (gsize)cJSON_GetArraySize(data);
    gint64 size = integer(total), end = (gint64)(offset + count);
    bool next_page = *string(next) != '\0';
    if (field(reply, "error") || !cJSON_IsArray(data) || count > limit ||
        (next && !cJSON_IsNull(next) && !next_page) ||
        (total && (size < 0 || !count_is(total, size) || (count && size < end) || (next_page && size <= end))) ||
        (!count && (next_page || size > end))) return fail(service, "Invalid similar artists page from Deezer");
    const cJSON *artist;
    cJSON_ArrayForEach(artist, data) {
        char buf[33];
        const char *id = entity_id(single_field(artist, "id"), buf), *name = string(single_field(artist, "name"));
        const cJSON *type = single_field(artist, "type");
        if (!geezer_canonical_id_valid(id) || !credit_name_valid(name) || (type && strcmp(string(type), "artist")))
            return fail(service, "Invalid related artist from Deezer");
        g_autofree gchar *path = g_strconcat("/artist/", id, NULL);
        g_autofree char *art = entry_artwork(artist, ITEM_ARTIST);
        if (!art) return fail(service, "out of memory");
        char detail[96];
        entry_detail(artist, ITEM_ARTIST, detail, sizeof detail);
        if (add_entry(service, page, path, name, "Artist", detail, &art) < 0) return -1;
        GeezerEntry *entry = &page->entries[page->length - 1];
        entry->kind = GEEZER_ENTITY_ARTIST;
        entry->play_path = g_strconcat(path, "/top", NULL);
    }
    page->has_more = end <= MAX_TRACKS && (next_page || size > end);
    return 0;
}

gboolean geezer_service_similar_artists(GeezerService *service, const gchar *artist_path,
                                        gsize offset, gsize limit, GeezerListing *page, GError **error)
{
    g_return_val_if_fail(page != NULL, FALSE);
    memset(page, 0, sizeof *page);
    if (!begin_operation(service, error)) return FALSE;
    const char *id = artist_read_id(artist_path);
    if (!id || !limit || limit > PAGE_SIZE || offset > MAX_TRACKS) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Expected a canonical artist path and bounded page");
        return FALSE;
    }
    if (related_artists(service, id, offset, limit, page) < 0 || cancelled(service)) {
        geezer_listing_clear(page);
        return operation_failed(service, error);
    }
    return TRUE;
}

gboolean geezer_service_artist_releases(GeezerService *service, const gchar *artist_path,
                                        gsize offset, gsize limit, GeezerReleaseOrder order,
                                        const gchar *cursor, GeezerListing *page, GError **error)
{
    g_return_val_if_fail(page != NULL, FALSE);
    memset(page, 0, sizeof *page);
    if (!begin_operation(service, error)) return FALSE;
    struct route route;
    if (parse_route(service, artist_path, &route) < 0) return operation_failed(service, error);
    if (strcmp(route.kind, "artist") || !digits(route.id) || *route.action) {
        free(route.query);
        fail(service, "expected an artist landing path");
        return operation_failed(service, error);
    }
    if (artist_release_page(service, route.id, offset, limit, order, cursor, page) < 0)
        return operation_failed(service, error);
    if (cancelled(service)) {
        geezer_listing_clear(page);
        return operation_failed(service, error);
    }
    return TRUE;
}

GPtrArray *geezer_service_collect(GeezerService *service, const gchar *path,
                                 GError **error)
{
    if (!begin_operation(service, error)) return NULL;
    g_autoptr(GPtrArray) tracks = g_ptr_array_new_with_free_func((GDestroyNotify)geezer_track_free);
    if (service_collect(service, path, tracks) < 0 || cancelled(service)) {
        operation_failed(service, error);
        return NULL;
    }
    return g_steal_pointer(&tracks);
}

GPtrArray *geezer_service_collect_tracks(GeezerService *service, const gchar *const *ids,
                                        guint count, GError **error)
{
    if (!begin_operation(service, error)) return NULL;
    g_autoptr(cJSON) doc = NULL;
    g_autoptr(GPtrArray) tracks = NULL;
    g_autoptr(GHashTable) rows = g_hash_table_new(g_str_hash, g_str_equal);
    g_autoptr(GString) list = g_string_new(NULL);
    if (!ids || !count || count > GEEZER_TRACK_BATCH_SIZE) goto invalid;
    for (guint i = 0; i < count; ++i) {
        if (!geezer_canonical_id_valid(ids[i])) goto invalid;
        if (!g_hash_table_insert(rows, (gpointer)ids[i], NULL)) continue;
        if (list->len) g_string_append_c(list, ',');
        g_string_append(list, ids[i]);
    }
    if (service_client_auth(service) < 0) goto failed;
    bool exact = false;
    doc = track_list(service, list->str, &exact);
    if (!doc) goto failed;
    const cJSON *data = single_field(single_field(doc, "results"), "data");
    if (!exact || !cJSON_IsArray(data) || (guint)cJSON_GetArraySize(data) != g_hash_table_size(rows)) goto invalid;
    /* Keys borrow the caller's IDs, values borrow the response. Never rely on
     * the service to preserve request order or repeat duplicate records. */
    cJSON *row;
    cJSON_ArrayForEach(row, data) {
        char buf[33];
        gpointer key, previous;
        if (!g_hash_table_lookup_extended(rows, record_id(row, "SNG_ID", buf), &key, &previous) || previous) goto invalid;
        g_hash_table_insert(rows, key, row);
    }
    tracks = g_ptr_array_new_full(count, (GDestroyNotify)geezer_track_free);
    for (guint i = 0; i < count; ++i) {
        if (cancelled(service)) goto failed;
        row = g_hash_table_lookup(rows, ids[i]);
        GeezerTrack *track = g_new0(GeezerTrack, 1);
        g_ptr_array_add(tracks, track);
        if (track_from_json(service, row, false, track) < 0) goto failed;
        track->unavailable = track_unavailable(row, NULL, i);
    }
    return g_steal_pointer(&tracks);
invalid:
    fail(service, "Deezer returned incomplete or inconsistent track metadata");
failed:
    operation_failed(service, error);
    return NULL;
}

GeezerTrack *geezer_service_public_recording(GeezerService *service, const gchar *id, GError **error)
{
    if (!geezer_canonical_id_valid(id) || !begin_operation(service, error)) return NULL;
    g_autofree gchar *url = g_strdup_printf("https://api.deezer.com/track/%s", id);
    bool exact = false;
    g_autoptr(cJSON) reply = request_json_checked(service, url, NULL, NULL, NULL, NULL, 5000,
                                                   &exact, NULL, WIRE_IDS);
    if (!reply) {
        operation_failed(service, error);
        return NULL;
    }
    char buf[33];
    if (!exact || !gateway_error_clear(reply) || strcmp(id, track_id(reply, true, buf))) return NULL;
    GeezerTrack *track = g_new0(GeezerTrack, 1);
    if (track_from_json(service, reply, true, track) < 0) {
        geezer_track_free(track);
        return NULL;
    }

    return track;
}

gboolean geezer_service_resolve(GeezerService *service, GeezerTrack *track,
                               gchar **decryption_key, GError **error)
{
    if (decryption_key) *decryption_key = NULL;
    if (!begin_operation(service, error)) return FALSE;
    if (!track || !track->id || !digits(track->id)) {
        service->reuse_failed = true;
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "A valid track ID is required for playback");
        return FALSE;
    }
    GeezerTrack resolved = {0};
    if (service_resolve(service, track->id, &resolved) < 0)
        return operation_failed(service, error);
    if (service_client_ensure_key(service) < 0 || cancelled(service)) {
        geezer_track_clear(&resolved);
        return operation_failed(service, error);
    }
    /* A fresh name without an ID must not inherit another artist's link. */
    if (!resolved.artist_path && !*resolved.artist) resolved.artist_path = g_strdup(track->artist_path);
    if (!resolved.album_path) resolved.album_path = g_strdup(track->album_path);
    geezer_track_clear(track);
    *track = resolved;
    if (decryption_key) *decryption_key = g_strdup(service->cbc);
    return TRUE;
}
