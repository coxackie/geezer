#ifndef GEEZER_CATALOGUE_H
#define GEEZER_CATALOGUE_H

#include "model.h"

typedef enum {
    GEEZER_CATALOGUE_SORT_PROVIDER,
    GEEZER_CATALOGUE_SORT_TITLE_ASC,
    GEEZER_CATALOGUE_SORT_TITLE_DESC,
    GEEZER_CATALOGUE_SORT_ARTIST_ASC,
    GEEZER_CATALOGUE_SORT_DATE_DESC,
    GEEZER_CATALOGUE_SORT_DATE_ASC,
    GEEZER_CATALOGUE_SORT_ADDED,
    GEEZER_CATALOGUE_SORT_PLAYLIST_UPDATED,
    GEEZER_CATALOGUE_SORT_COUNT
} GeezerCatalogueSort;

/* Zero-initialised, owned order for one append-only provider snapshot. A new
 * snapshot or a change to existing metadata requires clearing it first. */
typedef struct {
    guint *indices;
    struct GeezerSortKey *keys;
    guint length;
    GeezerCatalogueSort sort;
} GeezerCatalogueOrder;

void geezer_catalogue_order_clear(GeezerCatalogueOrder *order);
void geezer_catalogue_order_update(GeezerCatalogueOrder *order, const GeezerEntry *entries,
                                   guint length, GeezerCatalogueSort sort);

/* Presentation order for release groups on the artist page. */
typedef enum {
    GEEZER_RELEASE_GROUP_ALBUM,
    GEEZER_RELEASE_GROUP_EP,
    GEEZER_RELEASE_GROUP_SINGLE,
    GEEZER_RELEASE_GROUP_LIVE_ALBUM,
    GEEZER_RELEASE_GROUP_COMPILATION,
    GEEZER_RELEASE_GROUP_OTHER,
    GEEZER_RELEASE_GROUP_COUNT
} GeezerReleaseGroup;

GeezerReleaseGroup geezer_release_group(GeezerReleaseKind kind);
const gchar *geezer_release_group_title(GeezerReleaseGroup group);

/* Return a g_free-owned permutation of [0, length), never changing entries.
 * Only the supplied, already loaded entries participate. Preserve each index
 * as the row's source position for pagination and contextual track playback.
 *
 * Text uses Unicode case folding/normalization and the current locale's GLib
 * collation. Artist names are subtitle for TRACK/ALBUM and title for ARTIST;
 * other kinds have no artist key. Missing keys/dates sort last in either
 * direction, and equal keys retain input order. Added and playlist updated
 * use only their respective profile keys, newest first.
 *
 * Empty input, NULL entries with nonzero length, or length above G_MAXUINT
 * returns NULL. An unknown sort value returns the provider permutation. */
guint *geezer_catalogue_sorted_indices(const GeezerEntry *entries, gsize length,
                                      GeezerCatalogueSort sort);

#endif
