#ifndef GEEZER_AUDIO_FIXTURE_H
#define GEEZER_AUDIO_FIXTURE_H

#include "crypto.h"
#include <errno.h>
#include <glib.h>
#include <inttypes.h>
#include <openssl/evp.h>
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
#include <openssl/provider.h>
#endif
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

typedef struct {
    int socket;
    guint8 *data;
    gsize length;
    guint64 fail_at, stall_at; /* Optional immutable offsets for late I/O tests. */
    atomic_bool stop;
    atomic_uint requests;
} AudioPeer;

static gboolean audio_send_all(int socket, const void *data, gsize length)
{
    const guint8 *bytes = data;
    while (length) {
        ssize_t n = send(socket, bytes, length, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return FALSE;
        bytes += n; length -= (gsize)n;
    }
    return TRUE;
}

static inline gpointer audio_peer_run(gpointer data)
{
    AudioPeer *peer = data;
    while (!atomic_load(&peer->stop)) {
        gchar request[8192] = {0};
        gsize used = 0;
        while (!strstr(request, "\r\n\r\n") && used < sizeof(request) - 1) {
            ssize_t n = recv(peer->socket, request + used, sizeof(request) - 1 - used, 0);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return NULL;
            used += (gsize)n;
        }
        gchar *range = strstr(request, "Range: bytes=");
        guint64 start, end;
        g_assert_nonnull(range);
        g_assert_cmpint(sscanf(range, "Range: bytes=%" SCNu64 "-%" SCNu64, &start, &end), ==, 2);
        atomic_fetch_add(&peer->requests, 1);
        if (peer->stall_at && start >= peer->stall_at) {
            while (!atomic_load(&peer->stop)) g_usleep(1000);
            return NULL;
        }
        if (peer->fail_at && start >= peer->fail_at) {
            static const char failure[] = "HTTP/1.1 503 Service Unavailable\r\n"
                "Content-Length: 0\r\nConnection: keep-alive\r\n\r\n";
            if (!audio_send_all(peer->socket, failure, sizeof failure - 1)) break;
            continue;
        }
        end = MIN(end, peer->length - 1);
        gchar header[512];
        if (start >= peer->length) {
            g_snprintf(header, sizeof(header), "HTTP/1.1 416 Range Not Satisfiable\r\n"
                "Content-Range: bytes */%zu\r\nContent-Length: 0\r\nConnection: keep-alive\r\n\r\n", peer->length);
        } else {
            g_snprintf(header, sizeof(header), "HTTP/1.1 206 Partial Content\r\n"
                "Content-Range: bytes %" G_GUINT64_FORMAT "-%" G_GUINT64_FORMAT "/%zu\r\n"
                "Content-Length: %" G_GUINT64_FORMAT "\r\nConnection: keep-alive\r\n\r\n",
                start, end, peer->length, end - start + 1);
        }
        if (!audio_send_all(peer->socket, header, strlen(header))) break;
        while (start <= end) {
            gsize part = MIN((guint64)997, end - start + 1);
            if (!audio_send_all(peer->socket, peer->data + start, part)) return NULL;
            start += part;
        }
    }
    return NULL;
}

static void audio_encrypt(guint8 *data, gsize length)
{
    guint8 key[16];
    g_assert_cmpint(geezer_derive_track_key("123456", "0123456789abcdef", key), ==, 0);
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
    OSSL_LIB_CTX *library = OSSL_LIB_CTX_new();
    g_assert_nonnull(library);
    OSSL_PROVIDER *legacy = OSSL_PROVIDER_load(library, "legacy");
    g_assert_nonnull(legacy);
    EVP_CIPHER *cipher = EVP_CIPHER_fetch(library, "BF-CBC", NULL);
#else
    const EVP_CIPHER *cipher = EVP_bf_cbc();
#endif
    g_assert_nonnull(cipher);
    EVP_CIPHER_CTX *context = EVP_CIPHER_CTX_new();
    g_assert_nonnull(context);
    const guint8 iv[] = {0, 1, 2, 3, 4, 5, 6, 7};
    guint8 output[GEEZER_STRIPE_SIZE + EVP_MAX_BLOCK_LENGTH];
    for (gsize offset = 0; offset + GEEZER_STRIPE_SIZE <= length; offset += GEEZER_STRIPE_GROUP) {
        int written, final;
        g_assert_cmpint(EVP_EncryptInit_ex(context, cipher, NULL, key, iv), ==, 1);
        g_assert_cmpint(EVP_CIPHER_CTX_set_padding(context, 0), ==, 1);
        g_assert_cmpint(EVP_EncryptUpdate(context, output, &written, data + offset, GEEZER_STRIPE_SIZE), ==, 1);
        g_assert_cmpint(EVP_EncryptFinal_ex(context, output + written, &final), ==, 1);
        g_assert_cmpint(written + final, ==, GEEZER_STRIPE_SIZE);
        memcpy(data + offset, output, GEEZER_STRIPE_SIZE);
    }
    EVP_CIPHER_CTX_free(context);
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
    EVP_CIPHER_free(cipher); OSSL_PROVIDER_unload(legacy); OSSL_LIB_CTX_free(library);
#endif
}

#endif
