#ifndef GEEZER_ARTWORK_FETCH_H
#define GEEZER_ARTWORK_FETCH_H

#include <gio/gio.h>

G_BEGIN_DECLS

typedef struct {
    gboolean reusable;
    gint64 stored_at;
    gint64 fresh_until;
} GeezerArtworkFreshness;

/* Worker-only, bounded HTTPS GET. The caller validates the download URI
 * and validates the image before persisting it. Times are Unix
 * seconds. A successful response with unusable/restrictive cache headers is
 * still returned for display, with freshness zeroed to prohibit reuse. */
GBytes *geezer_artwork_fetch(const gchar *uri,
    GCancellable *cancellable, GeezerArtworkFreshness *freshness,
    GError **error);

#ifdef GEEZER_TESTING
/* Exercise the actual header callback parser and policy with controlled time;
 * headers include status lines and final blank lines, as delivered by curl. */
void geezer_artwork_fetch_test_policy(const gchar *headers, gsize length,
    gint64 request_time, gint64 response_time,
    GeezerArtworkFreshness *freshness);
void geezer_artwork_fetch_test_trailers(const gchar *headers,
    const gchar *trailers, gint64 request_time, gint64 response_time,
    GeezerArtworkFreshness *freshness);
#endif

G_END_DECLS
#endif
