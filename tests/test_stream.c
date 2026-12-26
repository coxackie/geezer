#define _POSIX_C_SOURCE 200809L
#undef NDEBUG /* Standalone checks must execute even in a release build. */
#include "audio_fixture.h"
#include "stream.h"

#include <assert.h>
#include <curl/curl.h>
#include <errno.h>
#include <inttypes.h>

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define TEST_WINDOW (GEEZER_STRIPE_GROUP * 64u)
#define FIXTURE_LENGTH (TEST_WINDOW * 2u + 317u)

struct server {
    int socket;
    unsigned char *ciphertext;
    atomic_bool stop, ignore_range;
    atomic_bool bad_status;
    atomic_size_t length;
    atomic_uint requests;
};


static void *serve(void *userdata)
{
    struct server *server = userdata;
    int socket = server->socket;
    while (!atomic_load(&server->stop)) {
        char request[8192] = {0};
        size_t used = 0;
        while (!strstr(request, "\r\n\r\n") && used < sizeof(request) - 1) {
            ssize_t got = recv(socket, request + used, sizeof(request) - 1 - used, 0);
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) return NULL;
            used += (size_t)got;
            request[used] = '\0';
        }
        if (!strstr(request, "\r\n\r\n")) return NULL;
        atomic_fetch_add(&server->requests, 1);
        size_t total = atomic_load(&server->length);
        char *range = strstr(request, "Range: bytes=");
        uint64_t start = 0, end = total - 1;
        assert(range && sscanf(range, "Range: bytes=%" SCNu64 "-%" SCNu64, &start, &end) == 2);
        if (end >= total) end = total - 1;
        bool ignore = atomic_load(&server->ignore_range);
        char header[512];
        int size;
        if (ignore || atomic_load(&server->bad_status)) {
            start = 0; end = ignore ? total - 1 : 4095;
            size = snprintf(header, sizeof(header), "HTTP/1.1 200 OK\r\nContent-Length: %" PRIu64 "\r\nConnection: keep-alive\r\n\r\n", end + 1);
        } else if (start >= total) {
            size = snprintf(header, sizeof(header), "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */%zu\r\nContent-Length: 0\r\nConnection: keep-alive\r\n\r\n", total);
        } else {
            size = snprintf(header, sizeof(header), "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes %" PRIu64 "-%" PRIu64 "/%zu\r\nContent-Length: %" PRIu64 "\r\nConnection: keep-alive\r\n\r\n", start, end, total, end - start + 1);
        }
        if (audio_send_all(socket, header, (size_t)size)) {
            /* Deliberately fragment network writes at non-cipher boundaries. */
            while (start <= end) {
                size_t chunk = (start % 3 == 0) ? 101 : 128;
                if (chunk > end - start + 1) chunk = (size_t)(end - start + 1);
                if (!audio_send_all(socket, server->ciphertext + start, chunk)) break;
                start += chunk;
            }
        }
    }
    return NULL;
}


static void put_be32(unsigned char *data, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i)
        data[i] = (unsigned char)(value >> (24 - i * 8));
}

static uint16_t fixture_crc(const unsigned char *data, size_t length)
{
    unsigned crc = 0;
    for (size_t i = 0; i < length; ++i)
        for (unsigned bit = 0; bit < 8; ++bit) {
            unsigned carry = (crc ^ (data[i] >> bit)) & 1u;
            crc >>= 1;
            if (carry) crc ^= 0xa001u;
        }
    return (uint16_t)crc;
}

static void fixture_tag_checksum(unsigned char *data)
{
    uint16_t crc = fixture_crc(data, 190);
    data[190] = (unsigned char)(crc >> 8);
    data[191] = (unsigned char)crc;
}

/* Structural byte fixture, not recorded audio. The next-header and CBR size
 * relationships are real; native decoding has its own generated MP3 test. */
static unsigned char *mp3_info_fixture(unsigned frames, unsigned padding, size_t *length)
{
    *length = (frames + 1u) * 417u;
    unsigned char *data = malloc(*length);
    assert(data);
    for (size_t i = 0; i < *length; ++i) data[i] = (unsigned char)(i * 19 + 7);
    for (size_t offset = 0; offset < *length; offset += 417u)
        memcpy(data + offset, "\xff\xfb\x90\x40", 4);
    memset(data, 0, 417);
    memcpy(data, "\xff\xfb\x90\x00", 4);
    memcpy(data + 36, "Info", 4);
    put_be32(data + 40, 15);
    put_be32(data + 44, frames);
    put_be32(data + 48, (uint32_t)*length);
    memcpy(data + 156, "Lame3.100", 9);
    data[177] = 576 >> 4;
    data[178] = (unsigned char)(padding >> 8);
    data[179] = (unsigned char)padding;
    put_be32(data + 184, (uint32_t)*length);
    uint16_t music_crc = fixture_crc(data + 417, *length - 417);
    data[188] = (unsigned char)(music_crc >> 8);
    data[189] = (unsigned char)music_crc;
    fixture_tag_checksum(data);
    return data;
}

static geezer_stream *fixture_stream(int fd)
{
    char error[256] = {0};
    geezer_stream *stream = geezer_stream_open("http://127.0.0.1:1234/mp3",
        "123456", "0123456789abcdef", error, sizeof error);
    assert(stream);
    geezer_stream_test_connect_fd(stream, fd);
    return stream;
}

static void test_content_range(void)
{
    /* A complete group keeps even non-final 206 replies valid apart from the header. */
    static const unsigned char body[6144] = {0};
    char long_value[320];
    snprintf(long_value, sizeof long_value, "bytes 0-6143/6144%260sx", "");
    const struct { int status; const char *value; int64_t expected; } cases[] = {
        {206, "bytes 0-6143/6144", 6144},
        {206, "ByTeS 0-6143/9223372036854775807", INT64_MAX},
        {206, "\tBYTES 000-6143/6144 \t", 6144},
        {206, "bytes 0-6143/9223372036854775808", -1},
        {206, "bytes 0-6143/999999999999999999999999", -1},
        {206, "bytes 9223372036854775808-6143/6144", -1},
        {206, "bytes 0-9223372036854775808/6144", -1},
        {206, "bytes +0-6143/6144", -1},
        {206, "bytes 0-6143/-1", -1},
        {206, "bytes0-6143/6144", -1},
        {206, "bytes  0-6143/6144", -1},
        {206, "bytes 0- 6143/6144", -1},
        {206, "bytes 0:6143/6144", -1},
        {206, "bytes 0-6143/6144\r\nContent-Range: bytes 0-6143/7000", -1},
        {206, "bytes 0-6143/", -1},
        {206, "bytes 0-6143/6143", -1},
        {206, "bytes 1-6144/6145", -1},
        {206, "bytes 0-6142/6144", -1},
        {206, "bytes 0-6143/6144junk", -1},
        {206, long_value, -1},
        {206, "bytes */6144", -1},
        {416, "bYtEs */50", 50},
        {416, "bytes */0", 0},
        {416, "bytes */9223372036854775808", -1},
        {416, "bytes */+50", -1},
        {416, "bytes */50junk", -1},
        {416, "bytes 0-49/50", -1},
        {416, "items */50", -1}
    };
    unsigned failures = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        int sockets[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
        geezer_stream *stream = fixture_stream(sockets[0]);
        size_t length = cases[i].status == 206 ? sizeof body : 0;
        if (!length) assert(geezer_stream_seek(stream, TEST_WINDOW) == TEST_WINDOW);
        char header[512];
        int n = snprintf(header, sizeof header, "HTTP/1.1 %d Test\r\nContent-Range: %s\r\n"
            "Content-Length: %zu\r\nConnection: close\r\n\r\n", cases[i].status, cases[i].value, length);
        assert(n > 0 && (size_t)n < sizeof header);
        assert(audio_send_all(sockets[1], header, (size_t)n));
        assert(audio_send_all(sockets[1], body, length));
        int64_t size = geezer_stream_size(stream);
        if (size != cases[i].expected) {
            fprintf(stderr, "HTTP %d Content-Range: %s: got %" PRId64 ", expected %" PRId64 "\n",
                    cases[i].status, cases[i].value, size, cases[i].expected);
            ++failures;
        }
        geezer_stream_close(stream);
        close(sockets[0]); close(sockets[1]);
    }
    assert(!failures);
}

static void check_mp3_info(const char *name, unsigned char *plain, size_t length,
                           bool normalized, bool deep)
{
    unsigned char *cipher = malloc(length), *expected = malloc(length);
    unsigned char *received = malloc(length);
    assert(cipher && expected && received);
    memcpy(cipher, plain, length);
    memcpy(expected, plain, length);
    if (normalized) {
        memcpy(expected + 157, "AME", 3);
        fixture_tag_checksum(expected);
        for (size_t i = 0; i < length; ++i)
            if (plain[i] != expected[i])
                assert((i >= 157 && i <= 159) || i == 190 || i == 191);
    }
    audio_encrypt(cipher, length);
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    struct server server = {.socket = sockets[1], .ciphertext = cipher};
    atomic_init(&server.stop, false);
    atomic_init(&server.ignore_range, false);
    atomic_init(&server.bad_status, false);
    atomic_init(&server.length, length);
    atomic_init(&server.requests, 0);
    pthread_t thread;
    assert(pthread_create(&thread, NULL, serve, &server) == 0);
    geezer_stream *stream = fixture_stream(sockets[0]);
    if (deep) {
        /* First access is inside the label, before a size query. All header
         * pieces must already agree, despite one-byte and reverse reads. */
        const unsigned offsets[] = {157, 191, 158, 0, 159, 190, 156, 177, 417};
        for (size_t i = 0; i < sizeof offsets / sizeof offsets[0]; ++i) {
            unsigned char value = 0;
            assert(geezer_stream_seek(stream, offsets[i]) == offsets[i]);
            assert(geezer_stream_read(stream, &value, 1) == 1);
            assert(value == expected[offsets[i]]);
        }
        assert(atomic_load(&server.requests) == 1);
        assert(geezer_stream_size(stream) == (int64_t)length);
        for (size_t i = 0; i < 417; ++i) {
            assert(geezer_stream_seek(stream, (int64_t)i) == (int64_t)i);
            assert(geezer_stream_read(stream, received + i, 1) == 1);
        }
        assert(!memcmp(received, expected, 417));
        assert(atomic_load(&server.requests) == 1); /* No compatibility I/O. */
    }
    assert(geezer_stream_seek(stream, 0) == 0);
    size_t used = 0;
    while (used < length) {
        size_t request = length - used < 4097 ? length - used : 4097;
        ssize_t got = geezer_stream_read(stream, received + used, request);
        assert(got > 0);
        used += (size_t)got;
    }
    assert(!memcmp(received, expected, length));
    assert(geezer_stream_read(stream, received, 1) == 0);
    if (deep) {
        assert(atomic_load(&server.requests) == 3);
        assert(geezer_stream_seek(stream, 0) == 0); /* Evicted header reread. */
        assert(geezer_stream_read(stream, received, 192) == 192);
        assert(!memcmp(received, expected, 192));
        assert(atomic_load(&server.requests) == 4);
        geezer_stream_cancel(stream);
        received[0] = 0xa5;
        assert(geezer_stream_read(stream, received, 1) < 0 && received[0] == 0xa5);
        geezer_stream_resume(stream);
        assert(geezer_stream_read(stream, received, 1) == 1);
        assert(received[0] == expected[192]);
        geezer_stream_close(stream);
        stream = fixture_stream(sockets[0]);
        /* A fresh source may probe the middle before returning to the header. */
        assert(geezer_stream_seek(stream, TEST_WINDOW + 17) == TEST_WINDOW + 17);
        assert(geezer_stream_read(stream, received, 31) == 31);
        assert(!memcmp(received, expected + TEST_WINDOW + 17, 31));
        assert(geezer_stream_seek(stream, 0) == 0);
        assert(geezer_stream_read(stream, received, 192) == 192);
        assert(!memcmp(received, expected, 192));
        geezer_stream_close(stream);
        stream = fixture_stream(sockets[0]);
        atomic_store(&server.bad_status, true);
        memset(received, 0xa5, 192);
        assert(geezer_stream_read(stream, received, 192) < 0);
        for (size_t i = 0; i < 192; ++i) assert(received[i] == 0xa5);
        unsigned requests = atomic_load(&server.requests);
        atomic_store(&server.bad_status, false);
        assert(geezer_stream_read(stream, received, 192) == 192);
        assert(!memcmp(received, expected, 192));
        assert(atomic_load(&server.requests) == requests + 1);
    }
    geezer_stream_close(stream);
    atomic_store(&server.stop, true);
    shutdown(sockets[0], SHUT_RDWR);
    shutdown(sockets[1], SHUT_RDWR);
    pthread_join(thread, NULL);
    close(sockets[0]); close(sockets[1]);
    free(cipher); free(expected); free(received); free(plain);
    printf("MP3 Info compatibility: %s: passed\n", name);
}

static void test_mp3_info_compatibility(void)
{
    assert(fixture_crc((const unsigned char *)"123456789", 9) == 0xbb3d);
    size_t length;
    unsigned char *data = mp3_info_fixture(2000, 1368, &length);
    check_mp3_info("encrypted fragments, rereads and failures", data, length, true, true);
    data = mp3_info_fixture(20, 864, &length);
    check_mp3_info("second padding value", data, length, true, false);
    const char *names[] = {"canonical", "other encoder", "other version", "bad CRC",
        "declared size", "music size", "zero frames", "implausible frames",
        "other delay", "short padding", "tag revision", "unknown Info flags",
        "Xing layout", "audio side info", "missing next sync", "different next bitrate",
        "mono", "MPEG-2", "MPEG CRC protection", "reserved sample rate",
        "reserved emphasis", "ID3 prefix", "incomplete tag", "incomplete next header"};
    for (unsigned i = 0; i < sizeof names / sizeof names[0]; ++i) {
        data = mp3_info_fixture(20, 1368, &length);
        switch (i) {
        case 0: memcpy(data + 156, "LAME3.100", 9); break;
        case 1: memcpy(data + 156, "Lavf3.100", 9); break;
        case 2: memcpy(data + 156, "Lame3.99r", 9); break;
        case 3: data[190] ^= 1; break;
        case 4: put_be32(data + 48, (uint32_t)length + 1); break;
        case 5: put_be32(data + 184, (uint32_t)length + 1); break;
        case 6: put_be32(data + 44, 0); break;
        case 7: put_be32(data + 44, 1000000); break;
        case 8: data[177] = 35; break;
        case 9: data[178] = 2; data[179] = 16; break;
        case 10: data[165] = 0x10; break;
        case 11: put_be32(data + 40, 31); break;
        case 12: memcpy(data + 36, "Xing", 4); break;
        case 13: data[5] = 1; break;
        case 14: data[417] = 0; break;
        case 15: data[419] = 0xa0; break;
        case 16: data[3] = 0xc0; break;
        case 17: data[1] = 0xf3; break;
        case 18: data[1] = 0xfa; break;
        case 19: data[2] |= 12; break;
        case 20: data[3] |= 2; break;
        case 21: memcpy(data, "ID3", 3); break;
        case 22: length = 191; break;
        case 23: length = 420; break;
        }
        if (i != 3) fixture_tag_checksum(data);
        check_mp3_info(names[i], data, length, false, false);
    }
    data = mp3_info_fixture(1, 1368, &length);
    check_mp3_info("padding exceeds audio", data, length, false, false);
}

struct blocked_read { geezer_stream *stream; ssize_t result; };
static void *read_blocked(void *data)
{
    struct blocked_read *read = data;
    unsigned char buffer[128];
    read->result = geezer_stream_read(read->stream, buffer, sizeof buffer);
    return NULL;
}

static void test_cancellation(void)
{
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    struct timeval timeout = {.tv_sec = 2};
    assert(setsockopt(sockets[1], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) == 0);
    char error[256] = {0};
    geezer_stream *stream = geezer_stream_open("http://127.0.0.1:1234/blocked",
        "123456", "0123456789abcdef", error, sizeof error);
    assert(stream);
    geezer_stream_test_connect_fd(stream, sockets[0]);
    struct blocked_read read = {.stream = stream, .result = 0};
    pthread_t reader;
    assert(pthread_create(&reader, NULL, read_blocked, &read) == 0);
    char request[8192];
    assert(recv(sockets[1], request, sizeof request, 0) > 0);
    /* The peer sends no reply. Cancellation must wake a stalled network read,
     * rather than waiting for the 30-second transfer timeout. */
    struct timespec before, after;
    clock_gettime(CLOCK_MONOTONIC, &before);
    geezer_stream_cancel(stream);
    pthread_join(reader, NULL);
    clock_gettime(CLOCK_MONOTONIC, &after);
    double elapsed = after.tv_sec - before.tv_sec + (after.tv_nsec - before.tv_nsec) / 1e9;
    assert(read.result < 0);
    assert(elapsed < 0.75);
    geezer_stream_close(stream);
    close(sockets[0]); close(sockets[1]);
}

/* Synthetic values only. The public player's relevant structure is two
 * adjacent eight-byte declarations inside percent-encoded JavaScript. */
#define FIRST_HALF "[0x30,0x31,0x32,0x33,0x34,0x35,0x36,0x37]"
#define SECOND_HALF "[0x38,0x39,0x61,0x62,0x63,0x64,0x65,0x66]"
#define ENCODED_FIRST "%5B0x30%2C0x31%2C0x32%2C0x33%2C0x34%2C0x35%2C0x36%2C0x37%5D"
#define ENCODED_SECOND "%5B0x38%2C0x39%2C0x61%2C0x62%2C0x63%2C0x64%2C0x65%2C0x66%5D"
#define PAIRED_ARRAYS "const%20_left%3D" ENCODED_FIRST "%2C_right%3D" ENCODED_SECOND "%3B"
#define FULL_ARRAY "[0x30,0x31,0x32,0x33,0x34,0x35,0x36,0x37,0x38,0x39,0x61,0x62,0x63,0x64,0x65,0x66]"

static void extraction_succeeds(const char *source)
{
    char output[17];
    memset(output, 'x', sizeof output);
    assert(geezer_extract_cbc(source, output) == 0);
    assert(!strcmp(output, "7f6e5d4c3b2a1908"));
}

static void extraction_fails(const char *source)
{
    char output[17];
    memset(output, 'x', sizeof output);
    assert(geezer_extract_cbc(source, output) < 0);
    for (size_t i = 0; i < sizeof output; ++i) assert(output[i] == 0);
}

static void test_preparation_extraction(void)
{
    extraction_succeeds(PAIRED_ARRAYS);
    extraction_succeeds("eval(decodeURIComponent('const%20_a%3D" ENCODED_FIRST
        "%2C_b%3D" ENCODED_SECOND "%2C_marker%3DSymbol(%27fixture%27)%3B'))");
    extraction_succeeds("var left = " FIRST_HALF ", right = " SECOND_HALF ";");
    extraction_succeeds("let\nleft = [ 0X30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37 ],"
        "\tright = " SECOND_HALF ";");
    extraction_succeeds("const%09left%3d" ENCODED_FIRST "%2cright%3d" SECOND_HALF ";");
    extraction_succeeds(FULL_ARRAY);
    extraction_succeeds("noise %5B0x30%2C0x31%2C0x32%2C0x33%2C0x34%2C0x35%2C0x36%2C0x37%2C0x38%2C0x39%2C0x61%2C0x62%2C0x63%2C0x64%2C0x65%2C0x66%5D tail");
    /* An unrelated half must not be combined with material from elsewhere;
     * repeated identical complete representations are not ambiguous. */
    extraction_succeeds("const unrelated=" SECOND_HALF ";" PAIRED_ARRAYS FULL_ARRAY);
    extraction_fails("const left=" FIRST_HALF "; const right=" SECOND_HALF ";");
    extraction_fails("[" FIRST_HALF "," SECOND_HALF "]");
    extraction_fails("const left=" FIRST_HALF ",noise=1,right=" SECOND_HALF ";");
    extraction_fails("myconst left=" FIRST_HALF ",right=" SECOND_HALF ";");
    extraction_fails("const same=" FIRST_HALF ",same=" SECOND_HALF ";");
    extraction_fails("const left=" FIRST_HALF ",right=" SECOND_HALF ",third=" FIRST_HALF ";");
    extraction_fails("const left=[0x30,0x31,0x32,0x33,0x34,0x35,0x36],right=" SECOND_HALF ";");
    extraction_fails("const left=" FIRST_HALF ",right=[0x38,0x39,0x61,0x62,0x63,0x64,0x65];");
    extraction_fails("const left=[0x30,0x31,0x32,0x33,0x34,0x35,0x36,0x37,0x38],right=" SECOND_HALF ";");
    extraction_fails("const left=[0x00,0x31,0x32,0x33,0x34,0x35,0x36,0x37],right=" SECOND_HALF ";");
    extraction_fails("const left=[0x300,0x31,0x32,0x33,0x34,0x35,0x36,0x37],right=" SECOND_HALF ";");
    extraction_fails("const left=" FIRST_HALF ",right=[0xGG,0x39,0x61,0x62,0x63,0x64,0x65,0x66];");
    extraction_fails("const left=" FIRST_HALF ",right=" SECOND_HALF "%00");
    /* Both complete candidates are syntactically plausible but disagree.
     * Do not silently choose whichever occurs first in the bundle. */
    extraction_fails(PAIRED_ARRAYS "const other=" SECOND_HALF ",half=" FIRST_HALF ";");
    extraction_fails(FULL_ARRAY "const other=" SECOND_HALF ",half=" FIRST_HALF ";");
    char truncated[sizeof PAIRED_ARRAYS];
    for (size_t length = 0; length < strlen(PAIRED_ARRAYS) - 3; ++length) {
        memcpy(truncated, PAIRED_ARRAYS, length);
        truncated[length] = '\0';
        extraction_fails(truncated);
    }
    extraction_fails("%5B0x00%2Cbroken");
    extraction_fails(NULL);
    assert(geezer_extract_cbc(PAIRED_ARRAYS, NULL) < 0);
}

int main(void)
{
    assert(curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
    test_content_range();
    test_cancellation();
    test_preparation_extraction();
    test_mp3_info_compatibility();
    unsigned char key[16];
    static const unsigned char expected_key[] = {
        0x37, 0x65, 0x37, 0x64, 0x35, 0x66, 0x30, 0x39,
        0x6a, 0x32, 0x33, 0x65, 0x6e, 0x65, 0x37, 0x61
    };
    assert(geezer_derive_track_key("123456", "0123456789abcdef", key) == 0);
    assert(!memcmp(key, expected_key, sizeof(key)));
    unsigned char *plain = malloc(FIXTURE_LENGTH);
    unsigned char *encrypted = malloc(FIXTURE_LENGTH);
    unsigned char *decoded = malloc(FIXTURE_LENGTH);
    assert(plain && encrypted && decoded);
    for (size_t i = 0; i < FIXTURE_LENGTH; ++i) plain[i] = (unsigned char)(i * 13 + i / 271);
    memcpy(encrypted, plain, FIXTURE_LENGTH);
    audio_encrypt(encrypted, FIXTURE_LENGTH);
    memcpy(decoded, encrypted, FIXTURE_LENGTH);
    char error[256] = {0};
    geezer_crypto *crypto = geezer_crypto_new("123456", "0123456789abcdef", error, sizeof(error));
    assert(crypto);
    assert(geezer_crypto_decrypt(crypto, decoded, FIXTURE_LENGTH, 0) == 0);
    assert(!memcmp(decoded, plain, FIXTURE_LENGTH));
    assert(geezer_crypto_decrypt(crypto, decoded, GEEZER_STRIPE_SIZE, 1) < 0);
    geezer_crypto_free(crypto);

    /* Anonymous HTTP peer: exercises curl's real HTTP parser and fragmented
     * reads, without binding a network port or requiring sandbox exceptions. */
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    struct server server = {.socket = sockets[1], .ciphertext = encrypted};
    atomic_init(&server.stop, false);
    atomic_init(&server.ignore_range, false);
    atomic_init(&server.bad_status, false);
    atomic_init(&server.length, FIXTURE_LENGTH);
    atomic_init(&server.requests, 0);
    pthread_t thread;
    assert(pthread_create(&thread, NULL, serve, &server) == 0);
    const char *url = "http://127.0.0.1:1234/audio";
    geezer_stream *stream = geezer_stream_open(url, "123456", "0123456789abcdef", error, sizeof(error));
    assert(stream);
    geezer_stream_test_connect_fd(stream, sockets[0]);
    assert(geezer_stream_size(stream) == FIXTURE_LENGTH);
    size_t got = 0;
    while (got < FIXTURE_LENGTH) {
        ssize_t n = geezer_stream_read(stream, decoded + got, FIXTURE_LENGTH - got);
        assert(n > 0);
        got += (size_t)n;
    }
    assert(!memcmp(decoded, plain, FIXTURE_LENGTH));
    assert(geezer_stream_read(stream, decoded, 1) == 0);
    assert(geezer_stream_seek(stream, 4095) == 4095);
    assert(geezer_stream_read(stream, decoded, 4097) == 4097);
    assert(!memcmp(decoded, plain + 4095, 4097));
    assert(geezer_stream_seek(stream, TEST_WINDOW + 21) == TEST_WINDOW + 21);
    assert(geezer_stream_read(stream, decoded, 2000) == 2000);
    assert(!memcmp(decoded, plain + TEST_WINDOW + 21, 2000));
    assert(geezer_stream_seek(stream, -1) < 0);
    assert(geezer_stream_seek(stream, FIXTURE_LENGTH + 1) < 0);
    geezer_stream_cancel(stream);
    assert(geezer_stream_read(stream, decoded, 1) < 0);
    geezer_stream_close(stream);

    /* A failed first fetch must never expose unvalidated/encrypted cached
     * data on a subsequent read. The second call must make a new request. */
    atomic_store(&server.bad_status, true);
    stream = geezer_stream_open(url, "123456", "0123456789abcdef", error, sizeof(error));
    assert(stream);
    geezer_stream_test_connect_fd(stream, sockets[0]);
    assert(geezer_stream_size(stream) < 0);
    unsigned requests = atomic_load(&server.requests);
    atomic_store(&server.bad_status, false);
    assert(geezer_stream_read(stream, decoded, 128) == 128);
    assert(!memcmp(decoded, plain, 128));
    assert(atomic_load(&server.requests) == requests + 1);
    geezer_stream_close(stream);

    /* Once a full length is established, a later 416 claiming that the
     * media became shorter is an error, not a clean end of the track. */
    stream = geezer_stream_open(url, "123456", "0123456789abcdef", error, sizeof(error));
    assert(stream);
    geezer_stream_test_connect_fd(stream, sockets[0]);
    assert(geezer_stream_size(stream) == FIXTURE_LENGTH);
    assert(geezer_stream_seek(stream, TEST_WINDOW) == TEST_WINDOW);
    atomic_store(&server.length, 50);
    assert(geezer_stream_read(stream, decoded, 128) < 0);
    assert(!strcmp(geezer_stream_error(stream), "media size changed during playback"));
    assert(geezer_stream_size(stream) == FIXTURE_LENGTH);
    atomic_store(&server.length, FIXTURE_LENGTH);
    assert(geezer_stream_read(stream, decoded, 128) == 128);
    assert(!memcmp(decoded, plain + TEST_WINDOW, 128));
    geezer_stream_close(stream);

    /* Seeking before the total length is known can land past EOF within the
     * final stripe group. It must return EOF, not underflow a buffer offset. */
    atomic_store(&server.length, 50);
    stream = geezer_stream_open(url, "123456", "0123456789abcdef", error, sizeof(error));
    assert(stream);
    geezer_stream_test_connect_fd(stream, sockets[0]);
    assert(geezer_stream_seek(stream, 100) == 100);
    assert(geezer_stream_read(stream, decoded, 128) == 0);
    assert(geezer_stream_size(stream) == 50);
    geezer_stream_close(stream);
    stream = geezer_stream_open(url, "123456", "0123456789abcdef", error, sizeof(error));
    assert(stream);
    geezer_stream_test_connect_fd(stream, sockets[0]);
    assert(geezer_stream_seek(stream, GEEZER_STRIPE_GROUP) == GEEZER_STRIPE_GROUP);
    assert(geezer_stream_read(stream, decoded, 128) == 0); /* valid HTTP 416 */
    assert(geezer_stream_size(stream) == 50);
    geezer_stream_close(stream);

    atomic_store(&server.length, FIXTURE_LENGTH);
    atomic_store(&server.ignore_range, true);
    stream = geezer_stream_open(url, "123456", "0123456789abcdef", error, sizeof(error));
    assert(stream);
    geezer_stream_test_connect_fd(stream, sockets[0]);
    assert(geezer_stream_size(stream) < 0);
    geezer_stream_close(stream);
    atomic_store(&server.stop, true);
    shutdown(sockets[0], SHUT_RDWR);
    close(sockets[0]);
    shutdown(server.socket, SHUT_RDWR);
    close(server.socket);
    pthread_join(thread, NULL);
    free(plain); free(encrypted); free(decoded);
    curl_global_cleanup();
    puts("crypto and fragmented HTTP range stream: passed");
    return 0;
}
