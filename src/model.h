#ifndef GEEZER_MODEL_H
#define GEEZER_MODEL_H

#include <glib.h>

/* Unless a field says otherwise, strings and arrays belong to their containing
 * record. Assignment transfers ownership only when the source is then zeroed;
 * use the copy helpers when both records need to stay alive. */
typedef enum {
    GEEZER_ENTITY_NONE, GEEZER_ENTITY_TRACK, GEEZER_ENTITY_ALBUM,
    GEEZER_ENTITY_ARTIST, GEEZER_ENTITY_PLAYLIST, GEEZER_ENTITY_RADIO,
    GEEZER_ENTITY_GENRE
} GeezerEntityKind;

/* Unclassified profile rows are shown in All only. A group is not edit permission. */
typedef enum {
    GEEZER_PLAYLIST_ALL, GEEZER_PLAYLIST_PERSONAL, GEEZER_PLAYLIST_ADDED
} GeezerPlaylistGroup;

typedef enum {
    GEEZER_RELEASE_UNKNOWN, GEEZER_RELEASE_ALBUM, GEEZER_RELEASE_SINGLE,
    GEEZER_RELEASE_EP, GEEZER_RELEASE_COMPILATION, GEEZER_RELEASE_BUNDLE,
    GEEZER_RELEASE_LIVE_ALBUM
} GeezerReleaseKind;

/* Server order within an artist's release sections. Zero is the default for
 * a fresh artist page; this is independent of local library/list sorting. */
typedef enum {
    GEEZER_RELEASE_ORDER_RANK, GEEZER_RELEASE_ORDER_DATE,
    GEEZER_RELEASE_ORDER_ALPHA, GEEZER_RELEASE_ORDER_COUNT
} GeezerReleaseOrder;

/* Album-view credits only. path is a canonical /artist/<id> when known;
 * otherwise the name remains useful as plain text. Unknown numeric provider
 * roles are retained; -1 denotes an absent/unrecognized role. */
typedef struct {
    gchar *name, *path;
    gint role;
    guint order;
} GeezerArtistCredit;

typedef enum {
    GEEZER_ALBUM_ARTISTS_NONE,
    GEEZER_ALBUM_ARTISTS_WITH,
    GEEZER_ALBUM_ARTISTS_ALL
} GeezerAlbumArtistMode;

/* Account filenames and canonical service IDs never have leading zeroes.
 * Track IDs in a queue snapshot need not be canonical. */
static inline gboolean geezer_canonical_id_valid(const gchar *id)
{
    if (!id || *id < '1' || *id > '9') return FALSE;
    for (gsize i = 1; id[i]; ++i)
        if (i >= 32 || !g_ascii_isdigit(id[i])) return FALSE;
    return TRUE;
}

/* Only Flow refills itself. Track mixes and smart tracklists are finite. */
gboolean geezer_flow_path_valid(const gchar *path);
gboolean geezer_track_mix_path_valid(const gchar *path);
gboolean geezer_smart_path_valid(const gchar *path);

/* A single image ID is 32 ASCII hex digits. Playlist mosaics join four
 * such IDs with hyphens under the CDN's cover category. */
gboolean geezer_image_id_valid(const gchar *id);
gboolean geezer_playlist_mosaic_valid(const gchar *category, const gchar *id);
gboolean geezer_template_image_valid(const gchar *uri);

/* Owned strings. Public metadata never contains account credentials. */
typedef struct {
    gchar *id;
    gchar *title;
    gchar *artist;
    gchar *album;
    gchar *art_uri;
    gchar *media_uri;
    /* Resolved media service format. If absent, the one offered format is
     * retained; an explicit unsupported format remains NULL. */
    gchar *media_format;

    gchar *version; /* Optional qualifier supplied separately from the displayed title. */
    gdouble normalise_db; /* Resolved recording's attenuation in dB; zero is neutral. */
    gchar *artist_path;
    gchar *album_path;
    gint64 duration_us;
    gboolean unavailable; /* Explicit catalogue denial; unknown remains eligible. */
    gboolean media_format_reported; /* Supported format supplied by Deezer, not inferred from the request. */
    gboolean recording_verified; /* Resolved ID belongs to the playback token owner. */
} GeezerTrack;

typedef struct {
    GeezerEntityKind kind;
    GeezerReleaseKind release_kind;
    gchar *path;
    gchar *title;
    gchar *subtitle;
    /* Track album title, separate from the artist subtitle. NULL if absent. */
    gchar *album;
    gchar *detail;
    gchar *art_uri;
    gchar *play_path;
    gchar *artist_path;
    gchar *album_path;
    /* Owned ISO calendar date from provider metadata, or NULL if unknown.
     * Do not recover sorting keys from the formatted detail label. */
    gchar *release_date;
    /* Retained only for album-detail track rows, independent of canonical
     * subtitle/artist_path used by mixed lists and playback snapshots. */
    GeezerArtistCredit *artists;
    gsize n_artists;
    gboolean artists_known;
    /* Album-detail provider numbers; zero means unknown. Track numbers may
     * restart for each disk. Never infer either number from row position. */
    guint track_number, disk_number;
    gboolean unavailable;
    /* Eligible Add destination in the verified account library. Not write authority. */
    gboolean playlist_owned;
    /* Foreign follow candidate. Only a current verified profile snapshot can
     * establish membership; a search card alone cannot. */
    gboolean playlist_followable;
    GeezerPlaylistGroup playlist_group;
    /* Zero if unknown. Added is DATE_FAVORITE for saved albums/artists and
     * followed playlists, DATE_CREATE for personal playlists. */
    guint64 added_key, playlist_updated_key;
} GeezerEntry;

typedef struct {
    GeezerEntry *entries;
    gsize length;
    gboolean playable;
    gboolean local_snapshot; /* One response; length includes rows not yet displayed. */
    gboolean has_more;
    gboolean edited, more_failed; /* Shifted offsets need Refresh; a failed continuation needs Retry. */
    gboolean offset_pages; /* The provider accepts offsets, not a local slice or a fresh mix. */
    /* Whole last provider page, not a suffix of the accumulated rows. Only a
     * checked start can disambiguate an intentional repeated block. */
    gsize page_length;
    gboolean page_positioned;
    gint64 song_total; /* Positive known playlist.getSongs total across pages. */
    gboolean song_extent_known; /* Explicit end/continuation, not the size heuristic. */
    /* Local response, including unpublished entries. Not a picker, a remote
     * offset or part of the current Find/selection projection. */
    gsize buffered;
    /* Saved Albums/Artists publish [0, length) of saved_total owned entries.
     * A local snapshot is pre-sorted. Remote Find pages stay in provider order;
     * saved_more records whether another offset follows the buffered tail. */
    gsize saved_total;
    gboolean saved_more, saved_retry; /* Remote continuation after the buffered tail. */
    gboolean saved_partial; /* No complete view, even after exhausting a local buffer. */
    /* Controller-owned My Playlists projection only: entries remain in provider
     * order. Find searches the whole sorted group, not just the browse prefix. */
    guint *playlist_order;
    gsize playlist_total, playlist_shown;
    /* Bounded mixed search overview. Tracks come first in provider order and
     * use play_path as their full typed-search playback context. Pagination
     * belongs to the typed search routes; the overview is not playable. */
    gboolean search_all;

    /* Header metadata and the main track section's playable context. The
     * browser path can differ, e.g. /artist/ID with /artist/ID/top tracks. */
    GeezerEntityKind kind;
    gchar *title, *subtitle, *detail, *art_uri, *artist_path, *play_path;
    gchar *notice;
    /* Initial album header and full-response presentation decision. Ordinary
     * continuation keeps these first-page values while moving new entries. */
    GeezerArtistCredit *album_artists;
    gsize n_album_artists;
    GeezerAlbumArtistMode album_artist_mode;
    /* Full initial album response contains an explicit disk number above 1.
     * Retained through local pagination; missing disk numbers stay unknown. */
    gboolean album_multiple_disks;
    /* Matching verified header: owned regular playlist or foreign regular/chart.
     * Loved, other special types and uncertain identities qualify for neither. */
    gboolean playlist_owned, playlist_foreign;
    /* Artist pages keep published rows separate from progress through Deezer's
     * section connections. Retry a failure with the same order and cursor. */
    GeezerReleaseOrder release_order;
    gchar *release_cursor; /* Owned opaque continuation; never a visible index. */
    GeezerEntry *releases;
    gsize releases_length;
    gboolean releases_has_more, releases_failed;
    gchar *top_path, *related_path, *radio_path;
} GeezerListing;

static inline gsize geezer_listing_retained(const GeezerListing *listing)
{
    return MAX(listing->length, listing->saved_total);
}

static inline gboolean geezer_listing_find_more(const GeezerListing *listing)
{
    return listing->offset_pages && !listing->edited &&
        (listing->saved_total ? listing->saved_more : listing->has_more);
}

static inline gsize geezer_listing_loaded_count(const GeezerListing *listing)
{
    return listing->playlist_order ? listing->playlist_shown : listing->length;
}

void geezer_track_clear(GeezerTrack *track);
void geezer_track_free(GeezerTrack *track);
void geezer_listing_clear(GeezerListing *listing);
GeezerArtistCredit *geezer_artist_credits_copy(const GeezerArtistCredit *artists,
                                              gsize count);
void geezer_artist_credits_free(GeezerArtistCredit *artists, gsize count);
/* Strict YYYY-MM-DD calendar value as YYYYMMDD, or zero for an unknown,
 * incomplete or invalid date. This is independent of the current locale. */
guint32 geezer_release_date_key(const gchar *date);
/* Strict profile YYYY-MM-DD HH:MM:SS as YYYYMMDDHHMMSS, or zero if invalid.
 * Compare the provider's calendar values without a local timezone conversion. */
guint64 geezer_profile_timestamp_key(const gchar *stamp);
/* Valid profile and release date keys are positive; zero sorts last here. */
static inline gint geezer_date_key_newest_first(guint64 a, guint64 b)
{
    return (b > a) - (b < a);
}
/* Newly allocated LC_TIME date with the four-digit ISO year; NULL if invalid. */
gchar *geezer_release_date_label(const gchar *iso);

#endif
