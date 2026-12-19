#ifndef GEEZER_CAPTION_H
#define GEEZER_CAPTION_H

#include <gtk/gtk.h>
#include "model.h"

/* One native label, including independently focusable artist/album links.
 * The widget owns its markup and validated targets; callers keep no binding
 * state and may reuse it for another row. Unknown targets remain plain text. */
GtkLabel *geezer_caption_new(const gchar *name, guint max_width_chars);
void geezer_caption_set(GtkLabel *label, const gchar *artist, const gchar *artist_path,
                        const gchar *album, const gchar *album_path,
                        gboolean small, gboolean links_enabled);
/* Ordered album-row artist credits. A verified album lead may be excluded;
 * names without a valid identity remain readable, unlinked text. */
void geezer_caption_set_artists(GtkLabel *label, const GeezerArtistCredit *artists,
                                gsize n_artists, const gchar *exclude_path,
                                gboolean small, gboolean links_enabled);
gboolean geezer_caption_has_links(GtkLabel *label);

#endif
