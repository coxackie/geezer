#ifndef GEEZER_CRYPTO_H
#define GEEZER_CRYPTO_H

#include <stddef.h>
#include <stdint.h>

#define GEEZER_STRIPE_SIZE 2048u
#define GEEZER_STRIPE_GROUP (GEEZER_STRIPE_SIZE * 3u)

typedef struct geezer_crypto geezer_crypto;
/* One stream owns one context. Decryption reuses its cipher state, so calls
 * on the same context must be serialized. Free clears its derived key. */
geezer_crypto *geezer_crypto_new(const char *track_id, const char *cbc,
                           char *error, size_t error_size);
void geezer_crypto_free(geezer_crypto *crypto);
/* Data starts at an absolute multiple of 6,144 bytes. Only complete encrypted
 * 2,048-byte stripes are decrypted; a partial final stripe stays unchanged. */
int geezer_crypto_decrypt(geezer_crypto *crypto, unsigned char *data, size_t length,
                       uint64_t absolute_offset);
/* Kept separate for fixture testing; this never contains a service key. */
int geezer_derive_track_key(const char *track_id, const char *cbc,
                         unsigned char key[16]);
/* Inspect plain/percent-encoded player declarations without executing them.
 * Accept adjacent declared eight-byte halves or one sixteen-byte array;
 * reject conflicting candidates. Failure clears all 17 output bytes. */
int geezer_extract_cbc(const char *javascript, char output[17]);

#endif
