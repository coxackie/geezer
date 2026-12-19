#ifndef GEEZER_NAVIGATION_H
#define GEEZER_NAVIGATION_H

#include "model.h"

#define GEEZER_NAVIGATION_LIMIT 32u
#define GEEZER_SEARCH_MAX_CHARS 256u

typedef enum {
    GEEZER_SEARCH_ALL, GEEZER_SEARCH_TRACK, GEEZER_SEARCH_ARTIST,
    GEEZER_SEARCH_ALBUM, GEEZER_SEARCH_PLAYLIST, GEEZER_SEARCH_COUNT
} GeezerSearchFilter;

/* Featured is a disclosure on Music, not a fourth navigation tab. */
typedef enum { GEEZER_ARTIST_MUSIC, GEEZER_ARTIST_SIMILAR, GEEZER_ARTIST_BIO, GEEZER_ARTIST_FEATURED } GeezerArtistPane;

/* Small owned navigation state only: no catalogue, GTK or artwork objects.
 * Counts describe how much to reload; selection uses a stable path plus its
 * occurrence in original provider order, never its sorted display position. */
typedef struct {
    gchar *path;
    gchar *search_text;
    gchar *selected_path;
    guint selected_occurrence;
    gdouble scroll;
    gsize loaded_count;
    gsize releases_count; /* Ordinary browsing depth, not Find read-ahead. */
    guint search_filter;
    guint catalogue_sort; /* Opaque presentation choice; zero is provider order. */
    GeezerPlaylistGroup playlist_filter; /* /playlists only; zero shows all entries. */
    GeezerReleaseOrder release_order; /* Reopen the artist using fresh cursors in this order. */
    GeezerArtistPane artist_pane;
    gsize similar_count, featured_count;
    gboolean top_tracks_expanded, featured_expanded;
} GeezerPageState;

GeezerPageState *geezer_page_state_new(const gchar *path);
GeezerPageState *geezer_page_state_copy(const GeezerPageState *state);
void geezer_page_state_clear(GeezerPageState *state);
void geezer_page_state_free(GeezerPageState *state);

typedef struct _GeezerNavigation GeezerNavigation;

/* A NULL/empty initial or reset path means the library root. All state
 * pointers returned by this API are borrowed and can be invalidated by a
 * later update, reset, visit or free. The owning main context serializes use. */
GeezerNavigation *geezer_navigation_new(const gchar *initial_path);
/* Deep-copy all page descriptions and the cursor, for a pending-navigation
 * rollback. The copy owns its strings independently. NULL returns NULL. */
GeezerNavigation *geezer_navigation_copy(const GeezerNavigation *navigation);
void geezer_navigation_free(GeezerNavigation *navigation);
void geezer_navigation_reset(GeezerNavigation *navigation, const gchar *path);
const GeezerPageState *geezer_navigation_current(const GeezerNavigation *navigation);
guint geezer_navigation_length(const GeezerNavigation *navigation);

/* Deep-copy the state only if its path matches the current entry. */
gboolean geezer_navigation_update_current(GeezerNavigation *navigation,
                                         const GeezerPageState *state);
/* A new path discards forward history and retains at most 32 total entries.
 * The current path, NULL and an empty path are no-ops returning FALSE. */
gboolean geezer_navigation_visit(GeezerNavigation *navigation, const gchar *path);
gboolean geezer_navigation_can_back(const GeezerNavigation *navigation);
gboolean geezer_navigation_can_forward(const GeezerNavigation *navigation);
const GeezerPageState *geezer_navigation_back(GeezerNavigation *navigation);
const GeezerPageState *geezer_navigation_forward(GeezerNavigation *navigation);

/* Return owned UTF-8 text with surrounding Unicode whitespace removed.
 * Empty input is valid and yields an empty string. Invalid UTF-8, control
 * characters, NULL or more than 256 characters return NULL. */
gchar *geezer_search_query_normalize(const gchar *query);
/* Empty queries are valid routes (useful when focusing a search category).
 * Percent-encode reserved characters; invalid filter/query returns NULL. */
gchar *geezer_search_build_route(const gchar *query, GeezerSearchFilter filter);
/* Recognize the five supported /search/TYPE?q= routes. On success query_out
 * receives owned normalized text; either output may be NULL. On failure
 * outputs are untouched. Reject malformed escapes, NUL, fragments, extra
 * query parameters and invalid/oversized UTF-8. '+' decodes as a space. */
gboolean geezer_search_parse_route(const gchar *path, gchar **query_out,
                                  GeezerSearchFilter *filter_out);

#endif
