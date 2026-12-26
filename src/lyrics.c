#include "lyrics.h"
#include "identity.h"
#include "json.h"
#include "service.h"
#include <curl/curl.h>
#include <math.h>
#include <string.h>

#define MAX_LRC (128u * 1024u)
#define CLIENT "Geezer/" GEEZER_VERSION " (https://github.com/coxackie/geezer)"

G_DEFINE_AUTOPTR_CLEANUP_FUNC(cJSON, cJSON_Delete)
G_DEFINE_AUTOPTR_CLEANUP_FUNC(GeezerTrack, geezer_track_free)

/* Enhanced LRC uses [mm:ss.xx] for lines and <mm:ss.xx> for individual words. */
static const gchar *timestamp(const gchar *s, gchar end, gint64 *us)
{
    gsize n = strspn(s, G_CSET_DIGITS);
    if (!n || n > 3 || s[n] != ':') return NULL;
    gint64 seconds = g_ascii_strtoll(s, NULL, 10) * 60;
    s += n + 1;
    if (*s < '0' || *s > '5' || !g_ascii_isdigit(s[1])) return NULL;
    seconds += 10 * (s[0] - '0') + s[1] - '0';
    s += 2;
    gint64 time = seconds * G_USEC_PER_SEC;
    if (*s == '.') {
        if (!g_ascii_isdigit(*++s)) return NULL;
        for (gint scale = 100000; scale && g_ascii_isdigit(*s); scale /= 10)
            time += (*s++ - '0') * scale;
    }
    if (*s != end) return NULL;
    if (us) *us = time;
    return s + 1;
}

GPtrArray *geezer_lyrics_parse(const gchar *text, gint64 duration_us)
{
    if (!text || strlen(text) > MAX_LRC || !g_utf8_validate(text, -1, NULL)) return NULL;
    g_autoptr(GPtrArray) lines = g_ptr_array_new_with_free_func(g_free);
    g_auto(GStrv) rows = g_strsplit(text, "\n", -1);
    gint64 previous = -1;
    gboolean words = FALSE;
    for (gchar **row = rows; *row; ++row) {
        const gchar *s = g_strstrip(*row);
        gint64 time;
        if (g_str_has_prefix(s, "[length:")) {
            if (!timestamp(s + 8, ']', &time) ||
                (duration_us > 0 && ABS(time - duration_us) > 5 * G_USEC_PER_SEC)) return NULL;
            continue;
        }
        if (*s != '[' || !g_ascii_isdigit(s[1])) continue;
        s = timestamp(s + 1, ']', &time);
        if (!s || time < previous || (duration_us > 0 && time - duration_us > 2 * G_USEC_PER_SEC) ||
            lines->len >= 512 || strlen(s) > 4096) return NULL;
        previous = time;
        GeezerLyric *line = g_malloc(sizeof *line + strlen(s) + 1);
        line->at_us = time;
        gchar *out = line->text;
        while (*s) {
            const gchar *next = *s == '<' ? timestamp(s + 1, '>', NULL) : NULL;
            if (next) s = next;
            else *out++ = *s++;
        }
        *out = '\0';
        g_strstrip(line->text);
        words |= *line->text != '\0';
        g_ptr_array_add(lines, line); /* Empty cues end the previous highlight. */
    }
    return words ? g_steal_pointer(&lines) : NULL;
}

static size_t receive(char *data, size_t size, size_t count, void *user)
{
    GString *body = user;
    /* LRCLIB also includes plain text and a word-timing document. */
    if (!size || count > (4 * MAX_LRC - body->len) / size) return 0;
    g_string_append_len(body, data, size * count);
    return size * count;
}

static int progress(void *cancel, curl_off_t dt, curl_off_t dn, curl_off_t ut, curl_off_t un)
{
    (void)dt; (void)dn; (void)ut; (void)un;
    return g_cancellable_is_cancelled(cancel);
}

#ifdef GEEZER_TESTING

long (*geezer_lyrics_test_request)(const gchar *, const gchar *, GString *, GCancellable *);
#endif

/* Use a fresh handle, never a Deezer session or a redirect. */
static long request(const gchar *url, GString *body, GCancellable *cancel, curl_off_t *after)
{
#ifdef GEEZER_TESTING
    if (geezer_lyrics_test_request) return geezer_lyrics_test_request(url, CLIENT, body, cancel);
#endif
    CURL *http = curl_easy_init();
    if (!http) return 0;
    long status = 0;
    curl_easy_setopt(http, CURLOPT_URL, url);
    curl_easy_setopt(http, CURLOPT_USERAGENT, CLIENT);
    curl_easy_setopt(http, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(http, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(http, CURLOPT_TIMEOUT, 4L);
    curl_easy_setopt(http, CURLOPT_WRITEFUNCTION, receive);
    curl_easy_setopt(http, CURLOPT_WRITEDATA, body);
    curl_easy_setopt(http, CURLOPT_XFERINFOFUNCTION, progress);
    curl_easy_setopt(http, CURLOPT_XFERINFODATA, cancel);
    curl_easy_setopt(http, CURLOPT_NOPROGRESS, 0L);
    CURLcode result = curl_easy_perform(http);
    curl_easy_getinfo(http, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_getinfo(http, CURLINFO_RETRY_AFTER, after);
    curl_easy_cleanup(http);
    return result == CURLE_OK ? status : 0;
}

static gboolean fetch(const gchar *url, GString *body, GCancellable *cancel)
{
    /* Respect Retry-After across track changes without sleeping on the worker. */
    static gint until;
    if (g_cancellable_is_cancelled(cancel) ||
        g_get_monotonic_time() / G_USEC_PER_SEC < g_atomic_int_get(&until)) return FALSE;
    curl_off_t after = 0;
    long status = request(url, body, cancel, &after);
    if (status == 429 || status == 503) {
        gint64 now = g_get_monotonic_time() / G_USEC_PER_SEC;
        g_atomic_int_set(&until, now + CLAMP(after, 1, G_MAXINT - now - 1) + 1);
    }
    if (status == 404) g_string_truncate(body, 0);
    return status == 200 || status == 404;
}

static const gchar *text_field(const cJSON *row, const gchar *key)
{
    return cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(row, key));
}

/* Ignore punctuation and case, not version words, their order or numbers. */
static gboolean matches(const gchar *value, const gchar *expected)
{
    if (!value) return FALSE;
    g_auto(GStrv) a = g_str_tokenize_and_fold(expected, NULL, NULL);
    g_auto(GStrv) b = g_str_tokenize_and_fold(value, NULL, NULL);
    return *a && g_strv_equal((const gchar *const *)a, (const gchar *const *)b);
}

static gboolean matches_title(const gchar *name, const gchar *title, const gchar *album)
{
    if (matches(name, title)) return TRUE;
    /* Some uploads append [album, YYYY]. Never strip arbitrary version tags. */
    const gchar *tag = name ? g_strrstr(name, " [") : NULL;
    const gchar *year = tag ? g_strrstr(tag + 2, ", ") : NULL;
    if (!year || strspn(year + 2, G_CSET_DIGITS) != 4 || strcmp(year + 6, "]")) return FALSE;
    g_autofree gchar *base = g_strndup(name, tag - name);
    g_autofree gchar *extra = g_strndup(tag + 2, year - (tag + 2));
    return matches(base, title) && matches(extra, album);
}

static gboolean has_metadata(const GeezerTrack *t)
{
    return t && t->title && *t->title && t->artist && *t->artist && t->album && *t->album;
}

GPtrArray *geezer_lyrics_load(const GeezerTrack *t, GCancellable *cancel, GError **error)
{
    if (!t->recording_verified || g_cancellable_set_error_if_cancelled(cancel, error)) return NULL;
    gint64 duration = t->duration_us;
    if (duration < G_USEC_PER_SEC || duration > G_TIME_SPAN_HOUR) return NULL;
    g_autoptr(GeezerTrack) info = NULL;
    if (!has_metadata(t)) {
        GeezerService *public = geezer_service_new(NULL, NULL, NULL, cancel);
        info = geezer_service_public_recording(public, t->id, error);
        geezer_service_free(public);
        if (!has_metadata(info)) return NULL;
        t = info;
    }
    g_autofree gchar *versioned = t->version ? g_strconcat(t->title, " ", t->version, NULL) : NULL;
    const gchar *title = versioned ? versioned : t->title;
    g_autofree gchar *song = g_uri_escape_string(title, NULL, FALSE);
    g_autofree gchar *artist = g_uri_escape_string(t->artist, NULL, FALSE);
    g_autofree gchar *album = g_uri_escape_string(t->album, NULL, FALSE);
    g_autofree gchar *query = g_strdup_printf("artist_name=%s&track_name=%s&album_name=%s", artist, song, album);
    for (guint search = 0; search < 2; ++search) {
        if (search) {
            /* Space LRCLIB requests, but let a track change interrupt the wait. */
            GPollFD fd;
            if (g_cancellable_make_pollfd(cancel, &fd)) {
                g_poll(&fd, 1, 200);
                g_cancellable_release_fd(cancel);
            }
        }
        g_autofree gchar *url = search ? g_strconcat("https://lrclib.net/api/search?", query, NULL) :
            g_strdup_printf("https://lrclib.net/api/get?%s&duration=%d", query, (gint)round(duration / 1e6));
        g_autoptr(GString) body = g_string_new(NULL);
        gboolean ok = fetch(url, body, cancel);
        if (g_cancellable_set_error_if_cancelled(cancel, error)) return NULL;
        if (!ok) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Could not load lyrics.");
            return NULL;
        }
        if (!body->len || !g_utf8_validate(body->str, body->len, NULL) || strstr(body->str, "\\u0000")) continue;
        g_autoptr(cJSON) reply = geezer_json_parse_document(body->str, body->len + 1);
        if (!reply || (search && !cJSON_IsArray(reply))) continue;
        for (const cJSON *row = search ? reply->child : reply; row; row = row->next) {
            double seconds = cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(row, "duration"));
            if (!isfinite(seconds) || fabs(seconds * G_USEC_PER_SEC - duration) > 2 * G_USEC_PER_SEC ||
                !cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(row, "instrumental")) ||
                !matches(text_field(row, "artistName"), t->artist) || !matches(text_field(row, "albumName"), t->album) ||
                !matches_title(text_field(row, "trackName"), title, t->album)) continue;
            GPtrArray *lines = geezer_lyrics_parse(text_field(row, "syncedLyrics"), duration);
            if (lines) return lines;
        }
    }
    return NULL;
}
