#ifndef GEEZER_ARTWORK_EXPORT_H
#define GEEZER_ARTWORK_EXPORT_H

#include <gio/gio.h>

G_BEGIN_DECLS

typedef struct _GeezerArtworkExport GeezerArtworkExport;

/* Construction copies an absolute directory (NULL disables export). Neither
 * construction nor free performs filesystem work. The owner must outlive all
 * operations. Call begin on the owning main context to invalidate older work;
 * it only changes an atomic generation and never waits for filesystem work. */
GeezerArtworkExport *geezer_artwork_export_new(const gchar *directory);
void geezer_artwork_export_free(GeezerArtworkExport *self);
guint geezer_artwork_export_begin(GeezerArtworkExport *self);

/* Worker-only operations, serialized internally. Input must already have
 * passed the artwork decoder and reuse-policy checks. Returns an owned file
 * URI only after complete publication; errors never contain paths or URLs.
 * Content identity is stable. Keep at most the current and previous managed
 * image, cleaning recognized orphan/temporary files during worker activity.
 * Cancellation or an obsolete generation never publishes a successful result.
 * The caller must also check its generation before advertising the returned URI. */
gchar *geezer_artwork_export_write(GeezerArtworkExport *self, guint generation,
    GBytes *validated_encoded, GCancellable *cancel, GError **error);
gchar *geezer_artwork_export_current(GeezerArtworkExport *self, guint generation, GCancellable *cancel);
void geezer_artwork_export_clear(GeezerArtworkExport *self, guint generation,
    GCancellable *cancel);

#ifdef GEEZER_TESTING
/* Install only while no operation is running. Called on the worker immediately
 * before/after publication, for deterministic cancellation and failure tests. */
void geezer_artwork_export_test_hook(GeezerArtworkExport *self,
    void (*hook)(gboolean published, gpointer data), gpointer data);
#endif

G_END_DECLS
#endif
