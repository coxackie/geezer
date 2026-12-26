#ifndef GEEZER_SERVICE_PRIVATE_H
#define GEEZER_SERVICE_PRIVATE_H

#include "service.h"

#define GEEZER_ARTIST_RELEASE_PAGE_SIZE 50u
#define GEEZER_ARTIST_RELEASE_LIMIT 10000u
#define GEEZER_ARTIST_RELEASE_LIMIT_NOTICE "Discography limited to 10,000 catalogue entries."

/* The order applies only to artist discographies. The public browse entry
 * point uses RANK; both share the same landing and restoration path.
 * Find reads profile metadata without enriching saved album dates. */
gboolean geezer_service_browse_ordered(GeezerService *service, const gchar *path,
                                      gsize offset, gsize limit, GeezerReleaseOrder order, gboolean find,
                                      GeezerListing *listing, GError **error);

/* Worker read for an artist landing path. offset counts published rows, not
 * wire edges. Start with zero/NULL; pass the previous release_cursor intact
 * on continuation (including after a zero-row page). At most 50 raw edges
 * per call, 10,000 raw edges per traversal (including the Other pass). A
 * truncated page is terminal with GEEZER_ARTIST_RELEASE_LIMIT_NOTICE. Move
 * its notice to the artist listing. The caller owns the page and cursor;
 * failure leaves both empty and does not consume the input cursor. */
gboolean geezer_service_artist_releases(GeezerService *service, const gchar *artist_path,
                                        gsize offset, gsize limit, GeezerReleaseOrder order,
                                        const gchar *cursor, GeezerListing *page, GError **error);

/* One metadata request for a run of canonical IDs. Return an independently
 * owned track per input occurrence in caller order, as in geezer_service_collect. */
#define GEEZER_TRACK_BATCH_SIZE 50u
GPtrArray *geezer_service_collect_tracks(GeezerService *service, const gchar *const *ids,
                                        guint count, GError **error);

#define GEEZER_LISTENER_MISMATCH "The credential belongs to a different Deezer account."


/* Only fixture builds can replace HTTPS transport. No production override. */
#ifdef GEEZER_TESTING
#include <curl/curl.h>
#include <stddef.h>
/* Observe the actual option/value pair, returning FALSE to fail setup before dispatch. */
typedef gboolean (*GeezerTestWriteOption)(gpointer userdata, CURLoption option, long value);
void geezer_service_test_write_options(GeezerService *service, GeezerTestWriteOption observe);
typedef int (*GeezerTestTransport)(void *userdata, const char *url,
    const char *json, const char *cookie, unsigned char **out, size_t *length,
    char *error, size_t error_size);
void geezer_service_test_set_transport(GeezerService *service,
                                      GeezerTestTransport transport,
                                      gpointer userdata);
#endif

#endif
