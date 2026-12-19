#ifndef GEEZER_ARTWORK_LIMITS_H
#define GEEZER_ARTWORK_LIMITS_H

/* Downloading, disk caching, decoding and desktop export must agree on the
 * largest compressed image they accept. Decoded-pixel and cache budgets are
 * separate limits in their owning modules. */
#define GEEZER_ARTWORK_MAX_ENCODED_BYTES (1024u * 1024u)

#endif
