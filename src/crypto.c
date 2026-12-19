#include "crypto.h"

#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
#include <openssl/provider.h>
#endif

/* Each stream owns its cipher state and derived key. Private OpenSSL provider
 * state is released with that stream, so enabling the required legacy cipher
 * does not change the providers used by curl or GStreamer elsewhere. The
 * declaration parser below only reads text; it never executes remote code. */
struct geezer_crypto {
    EVP_CIPHER_CTX *context;
    unsigned char key[16];
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
    OSSL_LIB_CTX *library;
    OSSL_PROVIDER *legacy;
    EVP_CIPHER *cipher;
#else
    const EVP_CIPHER *cipher;
#endif
};

int geezer_derive_track_key(const char *track_id, const char *cbc,
                         unsigned char key[16])
{
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int length = 0;
    char hexadecimal[33];
    if (!track_id || !*track_id || !cbc || strlen(cbc) != 16)
        return -1;
    for (const char *p = track_id; *p; ++p)
        if (!isdigit((unsigned char)*p))
            return -1;
    if (EVP_Digest(track_id, strlen(track_id), digest, &length,
                   EVP_md5(), NULL) != 1 || length != 16)
        return -1;
    for (size_t i = 0; i < 16; ++i)
        snprintf(hexadecimal + i * 2, 3, "%02x", digest[i]);
    for (size_t i = 0; i < 16; ++i)
        key[i] = (unsigned char)cbc[i] ^
                 (unsigned char)hexadecimal[i] ^
                 (unsigned char)hexadecimal[i + 16];
    OPENSSL_cleanse(digest, sizeof(digest));
    OPENSSL_cleanse(hexadecimal, sizeof(hexadecimal));
    return 0;
}

geezer_crypto *geezer_crypto_new(const char *track_id, const char *cbc,
                           char *error, size_t error_size)
{
    geezer_crypto *crypto = calloc(1, sizeof(*crypto));
    if (!crypto)
        goto fail;
    if (geezer_derive_track_key(track_id, cbc, crypto->key) < 0) {
        if (error && error_size)
            snprintf(error, error_size, "invalid track ID/CBC key, or MD5 unavailable");
        geezer_crypto_free(crypto);
        return NULL;
    }
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
    /* A private library context avoids changing GStreamer/curl's providers. */
    crypto->library = OSSL_LIB_CTX_new();
    if (!crypto->library)
        goto fail;
    crypto->legacy = OSSL_PROVIDER_load(crypto->library, "legacy");
    if (!crypto->legacy)
        goto fail;
    crypto->cipher = EVP_CIPHER_fetch(crypto->library, "BF-CBC", NULL);
#else
    crypto->cipher = EVP_bf_cbc();
#endif
    crypto->context = EVP_CIPHER_CTX_new();
    if (!crypto->cipher || !crypto->context)
        goto fail;
    return crypto;
fail:
    if (error && error_size)
        snprintf(error, error_size,
                 "cannot initialise Blowfish (OpenSSL legacy provider required)");
    geezer_crypto_free(crypto);
    return NULL;
}

void geezer_crypto_free(geezer_crypto *crypto)
{
    if (!crypto)
        return;
    EVP_CIPHER_CTX_free(crypto->context);
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
    EVP_CIPHER_free(crypto->cipher);
    if (crypto->legacy) OSSL_PROVIDER_unload(crypto->legacy);
    OSSL_LIB_CTX_free(crypto->library);
#endif
    OPENSSL_cleanse(crypto->key, sizeof(crypto->key));
    free(crypto);
}

int geezer_crypto_decrypt(geezer_crypto *crypto, unsigned char *data, size_t length,
                       uint64_t absolute_offset)
{
    static const unsigned char iv[8] = {0, 1, 2, 3, 4, 5, 6, 7};
    unsigned char plain[GEEZER_STRIPE_SIZE + EVP_MAX_BLOCK_LENGTH];
    if (!crypto || (!data && length) || absolute_offset % GEEZER_STRIPE_GROUP)
        return -1;
    for (size_t offset = 0; offset + GEEZER_STRIPE_SIZE <= length;
         offset += GEEZER_STRIPE_GROUP) {
        int produced = 0, final = 0;
        if (EVP_DecryptInit_ex(crypto->context, crypto->cipher, NULL,
                              crypto->key, iv) != 1 ||
            EVP_CIPHER_CTX_set_padding(crypto->context, 0) != 1 ||
            EVP_DecryptUpdate(crypto->context, plain, &produced,
                              data + offset, GEEZER_STRIPE_SIZE) != 1 ||
            EVP_DecryptFinal_ex(crypto->context, plain + produced, &final) != 1 ||
            produced + final != (int)GEEZER_STRIPE_SIZE)
            return -1;
        memcpy(data + offset, plain, GEEZER_STRIPE_SIZE);
    }
    OPENSSL_cleanse(plain, sizeof(plain));
    return 0;
}

static int hex_digit(unsigned char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* The web player contains percent-encoded JavaScript. Inspect its limited
 * declaration/array syntax directly: never execute it or decode an entire
 * multi-megabyte bundle into another allocation. */
static int source_character(const char *cursor, const char **next)
{
    *next = cursor + (*cursor != '\0');
    if (cursor[0] == '%' && cursor[1] && cursor[2]) {
        int high = hex_digit((unsigned char)cursor[1]);
        int low = hex_digit((unsigned char)cursor[2]);
        if (high >= 0 && low >= 0) {
            *next = cursor + 3;
            int value = (high << 4) | low;
            return value ? value : -1; /* An encoded NUL is not an end token. */
        }
    }
    return (unsigned char)*cursor;
}

static bool source_space(int value)
{ return value == ' ' || (value >= '\t' && value <= '\r'); }

static void skip_source_space(const char **cursor)
{
    const char *next;
    while (source_space(source_character(*cursor, &next))) *cursor = next;
}

static int consume_character(const char **cursor, int expected)
{
    const char *next;
    if (source_character(*cursor, &next) != expected) return -1;
    *cursor = next;
    return 0;
}

static bool identifier_start(int value)
{
    return value == '_' || value == '$' ||
           (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z');
}

static bool identifier_part(int value)
{ return identifier_start(value) || (value >= '0' && value <= '9'); }

static int read_identifier(const char **cursor, char name[128])
{
    const char *next;
    int value = source_character(*cursor, &next);
    if (!identifier_start(value)) return -1;
    size_t used = 0;
    do {
        if (used == 127) return -1;
        name[used++] = (char)value;
        *cursor = next;
        value = source_character(*cursor, &next);
    } while (identifier_part(value));
    name[used] = '\0';
    return 0;
}

/* Return the exact number of values; partial, overlong, non-printable and
 * differently encoded numeric expressions are not preparation material. */
static int read_byte_array(const char **cursor, unsigned char values[16])
{
    const char *p = *cursor;
    if (consume_character(&p, '[') < 0) return -1;
    int count = 0;
    for (;;) {
        skip_source_space(&p);
        if (consume_character(&p, '0') < 0) return -1;
        const char *next;
        int value = source_character(p, &next);
        if (value != 'x' && value != 'X') return -1;
        p = next;
        int high = hex_digit((unsigned char)source_character(p, &next));
        p = next;
        int low = hex_digit((unsigned char)source_character(p, &next));
        p = next;
        if (high < 0 || low < 0) return -1;
        value = (high << 4) | low;
        if (value < 32 || value > 126) return -1;
        values[count++] = (unsigned char)value;
        skip_source_space(&p);
        if (consume_character(&p, ']') == 0) {
            *cursor = p;
            return count;
        }
        if (count == 16 || consume_character(&p, ',') < 0) return -1;
    }
}

static int read_declaration(const char **cursor, char name[128],
                            unsigned char values[16])
{
    skip_source_space(cursor);
    if (read_identifier(cursor, name) < 0) return -1;
    skip_source_space(cursor);
    if (consume_character(cursor, '=') < 0) return -1;
    skip_source_space(cursor);
    return read_byte_array(cursor, values);
}

static int read_paired_arrays(const char *cursor, unsigned char values[16])
{
    static const char *keywords[] = {"const", "let", "var"};
    const char *p = cursor;
    size_t keyword;
    for (keyword = 0; keyword < sizeof(keywords) / sizeof(keywords[0]); ++keyword) {
        p = cursor;
        const char *letter = keywords[keyword];
        while (*letter && consume_character(&p, *letter) == 0) ++letter;
        const char *next;
        if (!*letter && source_space(source_character(p, &next))) break;
    }
    if (keyword == sizeof(keywords) / sizeof(keywords[0])) return -1;
    unsigned char first[16], second[16];
    char first_name[128], second_name[128];
    if (read_declaration(&p, first_name, first) != 8) return -1;
    skip_source_space(&p);
    if (consume_character(&p, ',') < 0 ||
        read_declaration(&p, second_name, second) != 8 ||
        !strcmp(first_name, second_name)) return -1;
    skip_source_space(&p);
    const char *next;
    int following = source_character(p, &next);
    if (following != ',' && following != ';' && following != '\0') return -1;
    if (following == ',') {
        /* Three adjacent eight-byte arrays leave the intended pair unclear.
         * The observed declaration continues with a non-array expression. */
        unsigned char third[16];
        char name[128];
        if (read_declaration(&next, name, third) == 8) return -1;
    }
    memcpy(values, first, 8);
    memcpy(values + 8, second, 8);
    return 0;
}

int geezer_extract_cbc(const char *javascript, char output[17])
{
    if (!output) return -1;
    memset(output, 0, 17);
    if (!javascript) return -1;
    bool found = false;
    unsigned char selected[16] = {0}, values[16] = {0};
    int previous = 0;
    for (const char *candidate = javascript; *candidate;) {
        const char *next;
        int value = source_character(candidate, &next);
        const char *p = candidate;
        bool usable = value == '[' && read_byte_array(&p, values) == 16;
        if (!usable && !identifier_part(previous) &&
            (value == 'c' || value == 'l' || value == 'v'))
            usable = read_paired_arrays(candidate, values) == 0;
        if (usable) {
            if (found && memcmp(selected, values, sizeof selected)) {
                OPENSSL_cleanse(selected, sizeof selected);
                OPENSSL_cleanse(values, sizeof values);
                return -1;
            }
            memcpy(selected, values, sizeof selected);
            found = true;
        }
        previous = value;
        candidate = next;
    }
    if (found)
        for (size_t j = 0; j < 8; ++j) {
            output[j * 2] = (char)selected[7 - j];
            output[j * 2 + 1] = (char)selected[15 - j];
        }
    OPENSSL_cleanse(selected, sizeof selected);
    OPENSSL_cleanse(values, sizeof values);
    return found ? 0 : -1;
}
