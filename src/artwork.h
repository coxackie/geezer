#ifndef GEEZER_ARTWORK_H
#define GEEZER_ARTWORK_H

#include <gtk/gtk.h>

G_BEGIN_DECLS

#define GEEZER_TYPE_ARTWORK (geezer_artwork_get_type())
G_DECLARE_FINAL_TYPE(GeezerArtwork, geezer_artwork, GEEZER, ARTWORK, GObject)

/* Create, request, finish and release on the GTK main thread. Disk caching,
 * fetching and bounded JPEG/PNG decoding run on at most two workers. A dispatched request
 * keeps its slot until its originating main-context callback is delivered;
 * waiting requests hold no decoded pixels. curl_global_init()
 * must have completed before creating the cache. No account cookies are used. */
GeezerArtwork *geezer_artwork_new(void);
/* Compare normalized image identities without filesystem/network work.
 * Public rendition aliases and refreshed template signatures match. */
gboolean geezer_artwork_same_image(const gchar *first, const gchar *second);
void geezer_artwork_load_async(GeezerArtwork *self, const gchar *uri,
                               GCancellable *cancellable,
                               GAsyncReadyCallback callback, gpointer user_data);
/* Returns an owned texture reference, or NULL on error/cancellation. */
GdkTexture *geezer_artwork_load_finish(GeezerArtwork *self, GAsyncResult *result,
                                      GError **error);

/* Prepare one ordinary local cover for MPRIS through the same bounded worker
 * scheduler. A new export supersedes earlier exports, not widget requests.
 * Reuses fresh encoded disk data when present; RAM textures are not encoded
 * files. Restrictive response policy/storage failure leaves callers free to
 * use their remote fallback. finish() returns an owned complete file URI.
 * Only the current and at most one previous cover are retained. */
void geezer_artwork_export_async(GeezerArtwork *self, const gchar *uri,
                                 GCancellable *cancellable,
                                 GAsyncReadyCallback callback, gpointer user_data);
/* Check the current export without decoding or fetching. The same finish()
 * returns NULL without an error when the file needs to be recreated. */
void geezer_artwork_check_export_async(GeezerArtwork *self, GCancellable *cancel,
                                       GAsyncReadyCallback callback, gpointer data);
gchar *geezer_artwork_export_finish(GeezerArtwork *self, GAsyncResult *result,
                                   GError **error);
/* Invalidate immediately and queue worker cleanup without waiting on GTK.
 * Shutdown cleanup is best effort; next use also removes stale owned files. */
void geezer_artwork_clear_export(GeezerArtwork *self);

#ifdef GEEZER_TESTING
#include "artwork_fetch.h"
typedef GBytes *(*GeezerArtworkTestFetch)(const gchar *uri,
    GCancellable *cancellable, gpointer user_data,
    GeezerArtworkFreshness *freshness, GError **error);
void geezer_artwork_test_set_fetch(GeezerArtwork *self,
    GeezerArtworkTestFetch fetch, gpointer user_data);
/* Test construction disables persistent storage by default. Configure an
 * isolated directory/time only while no requests are admitted or queued. */
void geezer_artwork_test_set_directory(GeezerArtwork *self, const gchar *directory);
void geezer_artwork_test_set_export_directory(GeezerArtwork *self, const gchar *directory);
void geezer_artwork_test_set_time(GeezerArtwork *self, gint64 now);
guint geezer_artwork_test_decode_count(GeezerArtwork *self);
gsize geezer_artwork_test_cache_bytes(GeezerArtwork *self);
guint geezer_artwork_test_cache_count(GeezerArtwork *self);
#endif

G_END_DECLS
#endif
