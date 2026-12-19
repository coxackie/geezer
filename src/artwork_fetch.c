#include "artwork_fetch.h"
#include "artwork_limits.h"
#include "identity.h"

#include <curl/curl.h>
#include <string.h>

#define MAX_HEADER_LINE 8192u
#define MAX_HEADER_BYTES (64u * 1024u)

/* A successful download can still be unsuitable for reuse. Keep the HTTP
 * policy separate from image decoding so restrictive or malformed cache
 * headers never turn a usable image into a permanent cache entry. */
typedef struct {
    gsize total;
    gboolean overflow;
    gboolean invalid;
    gboolean have_status;
    gboolean complete;
    gboolean prohibited;
    gboolean have_max_age, have_age, have_date, have_expires;
    gint64 max_age, age, date, expires;
    guint status;
} Headers;

static gboolean token_char(gchar ch)
{
    return g_ascii_isalnum(ch) || strchr("!#$%&'*+-.^_`|~", ch) != NULL;
}

static gboolean is_name(const gchar *value, gsize length, const gchar *name)
{
    return strlen(name) == length && !g_ascii_strncasecmp(value, name, length);
}

static gboolean decimal(const gchar *value, gsize length, gint64 *number)
{
    if (!length) return FALSE;
    gint64 result = 0;
    for (gsize i = 0; i < length; ++i) {
        if (!g_ascii_isdigit(value[i])) return FALSE;
        guint digit = (guint)(value[i] - '0');
        if (result > (G_MAXINT64 - digit) / 10) return FALSE;
        result = result * 10 + digit;
    }
    *number = result;
    return TRUE;
}

/* Cache only unambiguous IMF-fixdate timestamps. Unsupported legacy date
 * spellings leave the image displayable but not reusable. Validate calendar
 * fields rather than accepting a permissive date parser's normalization. */
static gboolean http_date(const gchar *value, gint64 *result)
{
    static const gchar *months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    static const gchar *days[] = {"Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"};
    if (strlen(value) != 29 || value[3] != ',' || value[4] != ' ' ||
        value[7] != ' ' || value[11] != ' ' || value[16] != ' ' ||
        value[19] != ':' || value[22] != ':' || value[25] != ' ' ||
        g_ascii_strcasecmp(value + 26, "GMT")) return FALSE;
    gint month = 0, weekday = 0;
    for (guint i = 0; i < G_N_ELEMENTS(months); ++i)
        if (!g_ascii_strncasecmp(value + 8, months[i], 3)) month = (gint)i + 1;
    for (guint i = 0; i < G_N_ELEMENTS(days); ++i)
        if (!g_ascii_strncasecmp(value, days[i], 3)) weekday = (gint)i + 1;
    gint64 day, year, hour, minute, second;
    if (!month || !weekday || !decimal(value + 5, 2, &day) ||
        !decimal(value + 12, 4, &year) || !decimal(value + 17, 2, &hour) ||
        !decimal(value + 20, 2, &minute) || !decimal(value + 23, 2, &second) ||
        year < 1970 || year > 9999 || day < 1 || day > 31 ||
        hour > 23 || minute > 59 || second > 59) return FALSE;
    GDateTime *date = g_date_time_new_utc((gint)year, month, (gint)day,
        (gint)hour, (gint)minute, (gdouble)second);
    if (!date) return FALSE;
    gboolean valid = g_date_time_get_day_of_week(date) == weekday;
    if (valid) *result = g_date_time_to_unix(date);
    g_date_time_unref(date);
    return valid;
}

static const gchar *skip_ows(const gchar *text)
{
    while (*text == ' ' || *text == '\t') ++text;
    return text;
}

static void cache_control(Headers *headers, const gchar *value)
{
    const gchar *cursor = value;
    while (*(cursor = skip_ows(cursor))) {
        /* Empty list members are permitted in HTTP field lists. */
        if (*cursor == ',') { ++cursor; continue; }
        const gchar *name = cursor;
        while (*cursor && token_char(*cursor)) ++cursor;
        gsize name_length = cursor - name;
        if (!name_length) { headers->invalid = TRUE; return; }
        cursor = skip_ows(cursor);
        const gchar *argument = NULL;
        gsize argument_length = 0;
        gboolean escaped = FALSE;
        if (*cursor == '=') {
            cursor = skip_ows(cursor + 1);
            if (*cursor == '"') {
                argument = ++cursor;
                while (*cursor && *cursor != '"') {
                    if (*cursor == '\\') {
                        escaped = TRUE;
                        if (!cursor[1]) { headers->invalid = TRUE; return; }
                        ++cursor;
                    }
                    ++cursor;
                }
                if (*cursor != '"') { headers->invalid = TRUE; return; }
                argument_length = cursor - argument;
                ++cursor;
            } else {
                argument = cursor;
                while (*cursor && token_char(*cursor)) ++cursor;
                argument_length = cursor - argument;
                if (!argument_length) { headers->invalid = TRUE; return; }
            }
            cursor = skip_ows(cursor);
        }
        if (*cursor && *cursor != ',') { headers->invalid = TRUE; return; }
        if (is_name(name, name_length, "no-store") ||
            is_name(name, name_length, "no-cache") ||
            is_name(name, name_length, "private")) {
            /* Private responses are excluded by Geezer's public-artwork
             * policy, not because HTTP forbids private caches to store them. */
            headers->prohibited = TRUE;
        } else if (is_name(name, name_length, "max-age")) {
            if (headers->have_max_age || !argument || escaped ||
                !decimal(argument, argument_length, &headers->max_age))
                headers->invalid = TRUE;
            headers->have_max_age = TRUE;
        }
        if (*cursor) ++cursor;
    }
}

static void status_line(Headers *headers, const gchar *line)
{
    gsize total = headers->total;
    gboolean overflow = headers->overflow;
    *headers = (Headers){.total = total, .overflow = overflow};
    const gchar *cursor = line + 5;
    if (!g_ascii_isdigit(*cursor)) { headers->invalid = TRUE; return; }
    ++cursor;
    if (*cursor == '.') {
        ++cursor;
        if (!g_ascii_isdigit(*cursor)) { headers->invalid = TRUE; return; }
        ++cursor;
    }
    if (*cursor != ' ') { headers->invalid = TRUE; return; }
    cursor = skip_ows(cursor);
    gsize remaining = strlen(cursor);
    gint64 code = 0;
    if (remaining < 3 || !decimal(cursor, 3, &code) || code < 100 || code > 599 ||
        (remaining > 3 && cursor[3] != ' ' && cursor[3] != '\t')) {
        headers->invalid = TRUE;
        return;
    }
    headers->have_status = TRUE;
    headers->status = (guint)code;
}

static void header_line(Headers *headers, const gchar *data, gsize size)
{
    /* A large/unsupported header disables caching, not an otherwise useful
     * artwork download. No header-sized heap allocation is retained. */
    if (headers->overflow) return;
    if (size > MAX_HEADER_BYTES - headers->total || size > MAX_HEADER_LINE) {
        headers->overflow = TRUE;
        return;
    }
    headers->total += size;
    if (memchr(data, '\0', size) || !size || data[size - 1] != '\n') {
        headers->invalid = TRUE;
        return;
    }
    --size;
    if (size && data[size - 1] == '\r') --size;
    gchar line[MAX_HEADER_LINE + 1];
    memcpy(line, data, size);
    line[size] = '\0';
    if (size >= 5 && !g_ascii_strncasecmp(line, "HTTP/", 5)) {
        status_line(headers, line);
        return;
    }
    if (!size) {
        headers->complete = TRUE;
        return;
    }
    /* Trailers cannot introduce a reusable policy after the body. This first
     * implementation conservatively bypasses any response with trailers. */
    if (!headers->have_status || headers->complete || line[0] == ' ' || line[0] == '\t') {
        headers->invalid = TRUE;
        return;
    }
    for (gsize i = 0; i < size; ++i)
        if (((guchar)line[i] < 32 && line[i] != '\t') || line[i] == 127) {
            headers->invalid = TRUE;
            return;
        }
    gchar *colon = strchr(line, ':');
    if (!colon || colon == line) { headers->invalid = TRUE; return; }
    for (const gchar *p = line; p < colon; ++p)
        if (!token_char(*p)) { headers->invalid = TRUE; return; }
    gsize name_length = colon - line;
    const gchar *value = skip_ows(colon + 1);
    gchar *end = line + size;
    while (end > value && (end[-1] == ' ' || end[-1] == '\t')) --end;
    *end = '\0';
    if (is_name(line, name_length, "cache-control")) {
        cache_control(headers, value);
    } else if (is_name(line, name_length, "age")) {
        if (headers->have_age || !decimal(value, strlen(value), &headers->age))
            headers->invalid = TRUE;
        headers->have_age = TRUE;
    } else if (is_name(line, name_length, "date")) {
        if (headers->have_date || !http_date(value, &headers->date)) headers->invalid = TRUE;
        headers->have_date = TRUE;
    } else if (is_name(line, name_length, "expires")) {
        if (headers->have_expires || !http_date(value, &headers->expires)) headers->invalid = TRUE;
        headers->have_expires = TRUE;
    } else if (is_name(line, name_length, "vary")) {
        /* No request-header variants are part of the first cache key. */
        if (*value) headers->prohibited = TRUE;
    } else if (is_name(line, name_length, "pragma")) {
        /* Responses need not use Pragma for caching semantics; honoring this
         * conservative legacy hint also permits an explicit cache bypass. */
        if (*value) headers->prohibited = TRUE;
    }
}

static void freshness_policy(const Headers *headers, gint64 request_time,
    gint64 response_time, GeezerArtworkFreshness *freshness)
{
    *freshness = (GeezerArtworkFreshness){0};
    if (headers->overflow || headers->invalid || headers->prohibited ||
        !headers->have_status || !headers->complete || headers->status != 200 ||
        request_time < 0 || response_time < request_time) return;

    gint64 date = headers->have_date ? headers->date : response_time;
    gint64 lifetime;
    if (headers->have_max_age) lifetime = headers->max_age;
    else if (headers->have_expires && headers->expires > date)
        lifetime = headers->expires - date;
    else return;
    gint64 response_delay = response_time - request_time;
    if (headers->age > G_MAXINT64 - response_delay) return;
    gint64 apparent_age = response_time > date ? response_time - date : 0;
    gint64 initial_age = MAX(apparent_age, headers->age + response_delay);
    if (lifetime <= initial_age) return;
    gint64 remaining = lifetime - initial_age;
    if (remaining > G_MAXINT64 - response_time) return;
    *freshness = (GeezerArtworkFreshness){TRUE, response_time, response_time + remaining};
}

typedef struct {
    GByteArray *bytes;
    gboolean too_large;
    gboolean body_started;
    GCancellable *cancel;
    Headers headers;
} Download;

static size_t receive(char *data, size_t size, size_t count, void *userdata)
{
    Download *download = userdata;
    if (size && count > G_MAXSIZE / size) return 0;
    gsize length = size * count;
    if (length > GEEZER_ARTWORK_MAX_ENCODED_BYTES - download->bytes->len) {
        download->too_large = TRUE;
        return 0;
    }
    if (download->cancel && g_cancellable_is_cancelled(download->cancel)) return 0;
    if (length) download->body_started = TRUE;
    g_byte_array_append(download->bytes, (const guint8 *)data, (guint)length);
    return length;
}

static size_t receive_header(char *data, size_t size, size_t count, void *userdata)
{
    Download *download = userdata;
    if (size && count > G_MAXSIZE / size) return 0;
    gsize length = size * count;
    /* Never let an HTTP-looking trailer reset the final response's policy. */
    if (download->body_started) download->headers.invalid = TRUE;
    else header_line(&download->headers, data, length);
    return length;
}

static int progress(void *userdata, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d)
{
    (void)a; (void)b; (void)c; (void)d;
    Download *download = userdata;
    return download->cancel && g_cancellable_is_cancelled(download->cancel) ? 1 : 0;
}

GBytes *geezer_artwork_fetch(const gchar *uri, GCancellable *cancel,
    GeezerArtworkFreshness *freshness, GError **error)
{
    g_return_val_if_fail(uri && freshness, NULL);
    *freshness = (GeezerArtworkFreshness){0};
    if (cancel && g_cancellable_set_error_if_cancelled(cancel, error)) return NULL;
    CURL *curl = curl_easy_init();
    if (!curl) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Cannot initialize artwork download");
        return NULL;
    }
    Download download = {.bytes = g_byte_array_new(), .cancel = cancel};
    curl_easy_setopt(curl, CURLOPT_URL, uri);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 6L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 64L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 5L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "geezer/" GEEZER_VERSION);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "https");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, receive);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &download);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, receive_header);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &download);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progress);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &download);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    gint64 request_time = g_get_real_time() / G_USEC_PER_SEC;
    CURLcode status = curl_easy_perform(curl);
    gint64 response_time = g_get_real_time() / G_USEC_PER_SEC;
    long http_status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_status);
    curl_easy_cleanup(curl);
    if ((cancel && g_cancellable_set_error_if_cancelled(cancel, error)) ||
        download.too_large || status != CURLE_OK || http_status != 200) {
        if (!error || !*error)
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                download.too_large ? "Artwork exceeds the 1 MiB download limit" :
                "Artwork could not be downloaded");
        g_byte_array_unref(download.bytes);
        return NULL;
    }
    freshness_policy(&download.headers, request_time, response_time, freshness);
    return g_byte_array_free_to_bytes(download.bytes);
}

#ifdef GEEZER_TESTING
static void test_deliver_headers(Download *download, const gchar *data, gsize size)
{
    gsize offset = 0;
    while (offset < size) {
        const gchar *end = memchr(data + offset, '\n', size - offset);
        gsize length = end ? (gsize)(end - (data + offset)) + 1 : size - offset;
        receive_header((gchar *)data + offset, 1, length, download);
        offset += length;
    }
}

void geezer_artwork_fetch_test_policy(const gchar *data, gsize size,
    gint64 request_time, gint64 response_time, GeezerArtworkFreshness *freshness)
{
    Download download = {0};
    test_deliver_headers(&download, data, size);
    freshness_policy(&download.headers, request_time, response_time, freshness);
}

void geezer_artwork_fetch_test_trailers(const gchar *headers,
    const gchar *trailers, gint64 request_time, gint64 response_time,
    GeezerArtworkFreshness *freshness)
{
    Download download = {.bytes = g_byte_array_new()};
    test_deliver_headers(&download, headers, strlen(headers));
    receive("x", 1, 1, &download);
    test_deliver_headers(&download, trailers, strlen(trailers));
    freshness_policy(&download.headers, request_time, response_time, freshness);
    g_byte_array_unref(download.bytes);
}
#endif
