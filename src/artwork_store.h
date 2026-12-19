#ifndef GEEZER_ARTWORK_STORE_H
#define GEEZER_ARTWORK_STORE_H

#include <gio/gio.h>

G_BEGIN_DECLS

typedef struct _GeezerArtworkStore GeezerArtworkStore;

/* Construction only copies an absolute directory name; NULL disables storage.
 * Every other operation except free() performs synchronous filesystem work and
 * belongs on an admitted artwork worker, never on the GTK thread. Operations
 * on one store are serialized. The owner must outlive all operations. */
GeezerArtworkStore *geezer_artwork_store_new(const gchar *directory);
void geezer_artwork_store_free(GeezerArtworkStore *store);

/* A miss, unusable record, unavailable directory or cancellation returns NULL.
 * The caller checks cancellation before considering a network fallback. Times
 * are UTC Unix seconds; a backward clock invalidates a future-dated record.
 * The returned bytes have bounded size but still require image validation. */
GBytes *geezer_artwork_store_read(GeezerArtworkStore *store, const gchar *uri,
    gint64 now, gint64 *stored_at, gint64 *fresh_until, GCancellable *cancel);

/* Only call after successful image decoding. Persistence is best effort and
 * failure must not prevent an otherwise valid image from being displayed. */
gboolean geezer_artwork_store_write(GeezerArtworkStore *store, const gchar *uri,
    GBytes *bytes, gint64 stored_at, gint64 fresh_until, gint64 now,
    GCancellable *cancel);
void geezer_artwork_store_remove(GeezerArtworkStore *store, const gchar *uri,
    GCancellable *cancel);

#ifdef GEEZER_TESTING
/* Set before any operation, to exercise quota transitions with small fixtures. */
void geezer_artwork_store_test_limits(GeezerArtworkStore *store,
    guint64 max_bytes, guint max_entries, guint64 target_bytes,
    guint target_entries);
gchar *geezer_artwork_store_test_name(const gchar *uri);
void geezer_artwork_store_test_fail_next_write(GeezerArtworkStore *store);
#endif

G_END_DECLS
#endif
