#define _POSIX_C_SOURCE 200809L
#include "stream.h"
#include "crypto.h"
#include "identity.h"

#include <curl/curl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#ifdef GEEZER_TESTING
#include <unistd.h>
#endif

#define WINDOW_SIZE (GEEZER_STRIPE_GROUP * 64u)

enum range_kind { RANGE_NONE, RANGE_INVALID, RANGE_PARTIAL, RANGE_UNSATISFIED };

/* One reader owns one reusable HTTP session, decryption context and 384 KiB
 * byte window. Reads/seeks run serially on the audio worker; cancellation is
 * the only operation allowed concurrently. No track-sized allocation or
 * temporary audio file is needed. */
struct geezer_stream {
    CURL *http;
    CURLM *multi;
    geezer_crypto *crypto;
    unsigned char *window;
    size_t buffered;
    int64_t window_start, position, total;
    int64_t range_start, range_end, range_total;
    enum range_kind range;
    bool overflow, window_valid;
    atomic_bool cancelled;
    char error[256];
#ifdef GEEZER_TESTING
    int test_fd;
#endif
};

static size_t write_data(char *data, size_t size, size_t count, void *userdata)
{
    geezer_stream *stream = userdata;
    if (size && count > SIZE_MAX / size)
        return 0;
    size_t length = size * count;
    if (length > WINDOW_SIZE - stream->buffered) {
        stream->overflow = true;
        return 0;
    }
    memcpy(stream->window + stream->buffered, data, length);
    stream->buffered += length;
    return length;
}

[[nodiscard]] static bool range_number(const char **cursor, const char *end, int64_t *value)
{
    const char *p = *cursor;
    int64_t n = 0;
    while (p < end && *p >= '0' && *p <= '9') {
        if (ckd_mul(&n, n, 10) || ckd_add(&n, n, *p - '0')) return false;
        ++p;
    }
    if (p == *cursor) return false;
    *cursor = p;
    *value = n;
    return true;
}

static enum range_kind content_range(geezer_stream *stream, const char *p, const char *end)
{
    /* Content-Range is a single field, not a list. Only its unit ignores case. */
    if (stream->range != RANGE_NONE) return RANGE_INVALID;
    if (p < end && end[-1] == '\n') {
        --end;
        if (p < end && end[-1] == '\r') --end;
    }
    while (p < end && (*p == ' ' || *p == '\t')) ++p;
    while (p < end && (end[-1] == ' ' || end[-1] == '\t')) --end;
    if (end - p < 6 || strncasecmp(p, "bytes ", 6)) return RANGE_INVALID;
    p += 6;
    bool unsatisfied = p < end && *p == '*';
    if (unsatisfied) ++p;
    else if (!range_number(&p, end, &stream->range_start) || p == end || *p++ != '-' ||
             !range_number(&p, end, &stream->range_end) || stream->range_end < stream->range_start)
        return RANGE_INVALID;
    if (p == end || *p++ != '/' || !range_number(&p, end, &stream->range_total) || p != end)
        return RANGE_INVALID;
    if (unsatisfied) return RANGE_UNSATISFIED;
    return stream->range_total > stream->range_end ? RANGE_PARTIAL : RANGE_INVALID;
}

static size_t read_header(char *data, size_t size, size_t count, void *userdata)
{
    geezer_stream *stream = userdata;
    size_t length;
    if (ckd_mul(&length, size, count)) return 0;
    if (length >= 5 && !strncasecmp(data, "HTTP/", 5)) {
        stream->range = RANGE_NONE;
        stream->buffered = 0;
    } else if (length >= 14 && !strncasecmp(data, "Content-Range:", 14)) {
        stream->range = content_range(stream, data + 14, data + length);
    }
    return length;
}

static int progress(void *userdata, curl_off_t down_total, curl_off_t down_now,
                    curl_off_t up_total, curl_off_t up_now)
{
    (void)down_total; (void)down_now; (void)up_total; (void)up_now;
    geezer_stream *stream = userdata;
    return atomic_load_explicit(&stream->cancelled, memory_order_relaxed) ? 1 : 0;
}

static uint32_t read_be32(const unsigned char *data)
{
    return (uint32_t)data[0] << 24 | (uint32_t)data[1] << 16 |
           (uint32_t)data[2] << 8 | data[3];
}

static uint16_t mp3_tag_crc(const unsigned char *data)
{
    uint16_t crc = 0;
    for (size_t i = 0; i < 190; ++i) {
        crc ^= data[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (uint16_t)((crc >> 1) ^ ((crc & 1u) ? 0xa001u : 0));
    }
    return crc;
}

/* Some streams have valid LAME padding fields but spell the encoder "Lame".
 * GStreamer's parser requires "LAME". Recognize only this checked CBR Info
 * layout; leave the padding values and compressed audio entirely to it.
 * Work in the existing decrypted cache before even a one-byte read escapes. */
static void normalize_mp3_info(unsigned char *data, size_t length, int64_t total)
{
    static const uint16_t bitrates[] =
        {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0};
    static const uint32_t rates[] = {44100, 48000, 32000};
    if (length < 192 || data[0] != 0xff || data[1] != 0xfb ||
        (data[3] >> 6) == 3 || (data[3] & 3u) == 2 ||
        memcmp(data + 36, "Info", 4) || read_be32(data + 40) != 15 ||
        memcmp(data + 156, "Lame3.100", 9) || (data[165] >> 4) != 0)
        return;
    unsigned bitrate = bitrates[data[2] >> 4], rate_index = (data[2] >> 2) & 3u;
    if (!bitrate || rate_index == 3)
        return;
    size_t base = 144000u * bitrate / rates[rate_index];
    size_t frame = base + ((data[2] >> 1) & 1u);
    if (frame < 192 || length < frame + 4)
        return;
    const unsigned char *next = data + frame;
    if (next[0] != 0xff || next[1] != 0xfb ||
        (next[2] & 0xfcu) != (data[2] & 0xfcu) ||
        (next[3] >> 6) == 3 || (next[3] & 3u) == 2)
        return;
    for (size_t i = 4; i < 36; ++i)
        if (data[i]) return; /* An Info frame must not carry audio side info. */
    uint32_t frames = read_be32(data + 44), bytes = read_be32(data + 48);
    unsigned delay = (unsigned)data[177] << 4 | data[178] >> 4;
    unsigned padding = (unsigned)(data[178] & 15u) << 8 | data[179];
    if (!frames || total <= 0 || (uint64_t)total != bytes ||
        read_be32(data + 184) != bytes || delay != 576 || padding < 529 ||
        (uint64_t)frames * 1152 <= delay + padding ||
        bytes < frame + (uint64_t)frames * base ||
        bytes > frame + (uint64_t)frames * (base + 1u) ||
        mp3_tag_crc(data) != ((unsigned)data[190] << 8 | data[191]))
        return;
    memcpy(data + 157, "AME", 3);
    uint16_t crc = mp3_tag_crc(data);
    data[190] = (unsigned char)(crc >> 8);
    data[191] = (unsigned char)crc;
}

static int fill_window(geezer_stream *stream)
{
    if (atomic_load_explicit(&stream->cancelled, memory_order_relaxed)) {
        snprintf(stream->error, sizeof(stream->error), "stream cancelled");
        return -1;
    }
    if (stream->total >= 0 && stream->position >= stream->total)
        return 0;
    int64_t start = stream->position / GEEZER_STRIPE_GROUP * GEEZER_STRIPE_GROUP;
    if (start > INT64_MAX - WINDOW_SIZE)
        return -1;
    int64_t end = start + WINDOW_SIZE - 1;
    char range[80];
    snprintf(range, sizeof(range), "%" PRId64 "-%" PRId64, start, end);
    stream->buffered = 0;
    stream->window_valid = false;
    stream->overflow = false;
    stream->range = RANGE_NONE;
    stream->error[0] = '\0';
    curl_easy_setopt(stream->http, CURLOPT_RANGE, range);
    CURLcode result = CURLE_FAILED_INIT;
    /* A short multi poll makes cancellation bounded even when the remote peer
     * sends no data. It does not need a second application event loop. */
    if (curl_multi_add_handle(stream->multi, stream->http) != CURLM_OK)
        return -1;
    int running = 1;
    while (running) {
        if (atomic_load_explicit(&stream->cancelled, memory_order_relaxed)) {
            result = CURLE_ABORTED_BY_CALLBACK;
            break;
        }
        CURLMcode mr = curl_multi_perform(stream->multi, &running);
        if (mr != CURLM_OK) break;
        if (running) curl_multi_poll(stream->multi, NULL, 0, 100, NULL);
        else {
            int remaining = 0;
            CURLMsg *message;
            while ((message = curl_multi_info_read(stream->multi, &remaining)))
                if (message->msg == CURLMSG_DONE && message->easy_handle == stream->http)
                    result = message->data.result;
        }
    }
    curl_multi_remove_handle(stream->multi, stream->http);
    long status = 0;
    curl_easy_getinfo(stream->http, CURLINFO_RESPONSE_CODE, &status);
    if (result != CURLE_OK) {
        snprintf(stream->error, sizeof(stream->error), "%s",
                 stream->overflow ? "server ignored or exceeded the byte range" :
                 curl_easy_strerror(result));
        return -1;
    }
    if (status == 416 && stream->range == RANGE_UNSATISFIED && start >= stream->range_total) {
        /* A previously established file cannot become shorter and masquerade
         * as a normal EOF. Preserve its known length on a contradictory reply. */
        if (stream->total >= 0 && stream->total != stream->range_total) {
            snprintf(stream->error, sizeof(stream->error), "media size changed during playback");
            return -1;
        }
        stream->total = stream->range_total;
        stream->buffered = 0;
        return 0;
    }
    if (status != 206 || stream->range != RANGE_PARTIAL || stream->range_start != start ||
        stream->range_end > end ||
        (uint64_t)(stream->range_end - start + 1) != stream->buffered) {
        snprintf(stream->error, sizeof(stream->error),
                 "invalid byte-range response (HTTP %ld)", status);
        return -1;
    }
    if (stream->total >= 0 && stream->total != stream->range_total) {
        snprintf(stream->error, sizeof(stream->error), "media size changed during playback");
        return -1;
    }
    /* A non-final partial group would need bytes from a further request before
     * decryption. Reject it instead of treating its tail as clear audio. */
    if (stream->range_end + 1 < stream->range_total &&
        stream->buffered % GEEZER_STRIPE_GROUP) {
        snprintf(stream->error, sizeof(stream->error), "truncated byte-range response");
        return -1;
    }
    stream->total = stream->range_total;
    stream->window_start = start;
    if (geezer_crypto_decrypt(stream->crypto, stream->window, stream->buffered,
                           (uint64_t)start) < 0) {
        snprintf(stream->error, sizeof(stream->error), "audio decryption failed");
        return -1;
    }
    if (!start)
        normalize_mp3_info(stream->window, stream->buffered, stream->total);
    stream->window_valid = true;
    return 1;
}

geezer_stream *geezer_stream_open(const char *url, const char *track_id,
                            const char *cbc, char *error, size_t error_size)
{
    geezer_stream *stream = calloc(1, sizeof(*stream));
    if (!stream)
        return NULL;
    stream->total = -1;
    stream->window_start = -1;
    atomic_init(&stream->cancelled, false);
    bool allowed_url = url && !strncmp(url, "https://", 8);
#ifdef GEEZER_TESTING
    allowed_url = allowed_url || (url && (!strncmp(url, "http://127.0.0.1:", 17) ||
                                         !strncmp(url, "http://localhost:", 17)));
#endif
    if (!allowed_url) {
        snprintf(stream->error, sizeof(stream->error), "media URL must use HTTPS");
        goto fail;
    }
    stream->window = malloc(WINDOW_SIZE);
    stream->http = curl_easy_init();
    stream->multi = curl_multi_init();
    stream->crypto = geezer_crypto_new(track_id, cbc, stream->error, sizeof(stream->error));
    if (!stream->window || !stream->http || !stream->multi || !stream->crypto)
        goto fail;
    /* libcurl copies CURLOPT_URL. Keeping our own signed URL afterward would
     * duplicate sensitive, potentially long-lived stream parameters. */
    if (curl_easy_setopt(stream->http, CURLOPT_URL, url) != CURLE_OK)
        goto fail;
    curl_easy_setopt(stream->http, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(stream->http, CURLOPT_MAXREDIRS, 5L);
#if LIBCURL_VERSION_NUM >= 0x075500
    curl_easy_setopt(stream->http, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(stream->http, CURLOPT_REDIR_PROTOCOLS_STR, "https");
#else
    curl_easy_setopt(stream->http, CURLOPT_PROTOCOLS, CURLPROTO_HTTP | CURLPROTO_HTTPS);
    curl_easy_setopt(stream->http, CURLOPT_REDIR_PROTOCOLS, CURLPROTO_HTTPS);
#endif
    curl_easy_setopt(stream->http, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(stream->http, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(stream->http, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(stream->http, CURLOPT_LOW_SPEED_TIME, 10L);
    curl_easy_setopt(stream->http, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(stream->http, CURLOPT_USERAGENT, "geezer/" GEEZER_VERSION);
    curl_easy_setopt(stream->http, CURLOPT_WRITEFUNCTION, write_data);
    curl_easy_setopt(stream->http, CURLOPT_WRITEDATA, stream);
    curl_easy_setopt(stream->http, CURLOPT_HEADERFUNCTION, read_header);
    curl_easy_setopt(stream->http, CURLOPT_HEADERDATA, stream);
    curl_easy_setopt(stream->http, CURLOPT_XFERINFOFUNCTION, progress);
    curl_easy_setopt(stream->http, CURLOPT_XFERINFODATA, stream);
    curl_easy_setopt(stream->http, CURLOPT_NOPROGRESS, 0L);
    /* Defer I/O until read/size, after the GStreamer source has published its
     * cancellation handle. Even the first network request is interruptible. */
    return stream;
fail:
    if (error && error_size)
        snprintf(error, error_size, "%s", stream->error[0] ? stream->error : "cannot allocate audio stream");
    geezer_stream_close(stream);
    return NULL;
}

ssize_t geezer_stream_read(geezer_stream *stream, void *buffer, size_t length)
{
    if (!stream || (!buffer && length))
        return -1;
    if (!length)
        return 0;
    if (atomic_load_explicit(&stream->cancelled, memory_order_relaxed))
        return -1;
    if (stream->position >= stream->total && stream->total >= 0)
        return 0;
    if (!stream->window_valid || stream->position < stream->window_start ||
        stream->position >= stream->window_start + (int64_t)stream->buffered) {
        int result = fill_window(stream);
        if (result <= 0)
            return result;
    }
    /* A seek may precede the first response establishing the media length. */
    if (stream->total >= 0 && stream->position >= stream->total)
        return 0;
    if (stream->position < stream->window_start ||
        (uint64_t)(stream->position - stream->window_start) >= stream->buffered) {
        snprintf(stream->error, sizeof(stream->error), "byte range does not contain requested position");
        return -1;
    }
    size_t offset = (size_t)(stream->position - stream->window_start);
    size_t available = stream->buffered - offset;
    if (length > available)
        length = available;
    if (length > (size_t)SSIZE_MAX)
        length = SSIZE_MAX;
    memcpy(buffer, stream->window + offset, length);
    stream->position += (int64_t)length;
    return (ssize_t)length;
}

int64_t geezer_stream_seek(geezer_stream *stream, int64_t offset)
{
    if (!stream || offset < 0 ||
        (stream->total >= 0 && offset > stream->total) ||
        atomic_load_explicit(&stream->cancelled, memory_order_relaxed))
        return -1;
    stream->position = offset;
    return offset;
}

int64_t geezer_stream_size(geezer_stream *stream)
{
    if (!stream)
        return -1;
    if (stream->total < 0 && fill_window(stream) < 0)
        return -1;
    return stream->total;
}

void geezer_stream_cancel(geezer_stream *stream)
{
    if (stream)
        atomic_store_explicit(&stream->cancelled, true, memory_order_relaxed);
}

void geezer_stream_resume(geezer_stream *stream)
{
    if (stream)
        atomic_store_explicit(&stream->cancelled, false, memory_order_relaxed);
}

const char *geezer_stream_error(const geezer_stream *stream)
{
    return stream ? stream->error : "no stream";
}

void geezer_stream_close(geezer_stream *stream)
{
    if (!stream)
        return;
    curl_easy_cleanup(stream->http);
    curl_multi_cleanup(stream->multi);
    geezer_crypto_free(stream->crypto);
    free(stream->window);
    free(stream);
}

#ifdef GEEZER_TESTING
static curl_socket_t test_open_socket(void *userdata, curlsocktype purpose,
                                      struct curl_sockaddr *address)
{
    (void)purpose; (void)address;
    geezer_stream *stream = userdata;
    return dup(stream->test_fd);
}

static int test_socket_connected(void *userdata, curl_socket_t socket,
                                 curlsocktype purpose)
{
    (void)userdata; (void)socket; (void)purpose;
    return CURL_SOCKOPT_ALREADY_CONNECTED;
}

void geezer_stream_test_connect_fd(geezer_stream *stream, int fd)
{
    stream->test_fd = fd;
    curl_easy_setopt(stream->http, CURLOPT_OPENSOCKETFUNCTION, test_open_socket);
    curl_easy_setopt(stream->http, CURLOPT_OPENSOCKETDATA, stream);
    curl_easy_setopt(stream->http, CURLOPT_SOCKOPTFUNCTION, test_socket_connected);
    curl_easy_setopt(stream->http, CURLOPT_NOPROXY, "*");
    /* Test input is a preconnected anonymous HTTP peer, without TLS or DNS. */
    curl_easy_setopt(stream->http, CURLOPT_URL, "http://127.0.0.1:1234/fixture");
}
#endif
