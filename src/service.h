#ifndef GEEZER_SERVICE_H
#define GEEZER_SERVICE_H

#include <gio/gio.h>
#include "model.h"

typedef struct _GeezerService GeezerService;

#define GEEZER_FAVOURITES_MAX_ITEMS 100000u
/* Application snapshot bound, not a claimed maximum of Deezer's endpoint. */
#define GEEZER_RECENTS_MAX_ITEMS 100u
#define GEEZER_HOME_MAX_ITEMS 8u
/* Raw profile rows or songs in one playlist edit or verification page. */
#define GEEZER_PLAYLIST_EDIT_LIMIT 1000u

/* One observed playback session. Borrowed inputs remain valid for the call.
 * listened_seconds is actual audio time, rounded down, not a seek position.
 * The resolved media identity/format can differ from the catalogue item. */
typedef struct {
    const gchar *track_id, *format, *stream_id;
    gint64 started_at; /* Unix seconds at the observed audio start. */
    gint64 listened_seconds;
    guint pauses, seeks;
    gboolean skipped, in_mix, shuffled;
} GeezerListenReport;

/* Blocking methods: use on a worker with exclusive ownership. Inputs are
 * copied, cancellable is referenced. Supply the verified canonical listener
 * for every signed-in job. NULL allows only anonymous reads and explicit
 * identity discovery via geezer_service_authenticate(), not account work. */
GeezerService *geezer_service_new(const gchar *arl, const gchar *quality,
                                 const gchar *expected_id, GCancellable *cancellable);
void geezer_service_free(GeezerService *service);
/* Between completed jobs only: keep the session/connection cache for the same
 * credential, listener and quality, and replace its cancellable. NULL detaches a
 * completed job's cancellable. Any observed cancellation or operation/transport
 * failure (even a tolerated partial failure) makes the client ineligible,
 * except independent anonymous album-card lookups for Saved Albums and Home,
 * which carry no account session and cannot invalidate it.
 * FALSE means discard it; this never retries or repairs a failed operation.
 * The caller must not access a client concurrently or reset its cancellable. */
gboolean geezer_service_rebind(GeezerService *service, const gchar *arl,
                               const gchar *quality, const gchar *expected_id, GCancellable *cancellable);
gboolean geezer_service_authenticate(GeezerService *service, gchar **display_name,
                                     GError **error);
/* Borrowed public thumbnail URI from the authenticated profile, or NULL.
 * No additional request is made; valid until the service is freed. */
const gchar *geezer_service_account_art_uri(GeezerService *service);
/* Borrowed positive decimal USER_ID, or NULL until authentication succeeds. */
const gchar *geezer_service_account_id(GeezerService *service);
/* Read (-1) or explicitly request public (0) / private (1) for this exact
 * account. Both distinct outputs are required and set only on success, from
 * the same fresh read. can_edit requires a verified non-child and form token.
 * A set requires can_edit; no write on a no-op, otherwise one attempt and a
 * matching readback. After failure or cancellation, read again to learn state. */
gboolean geezer_service_profile_privacy(GeezerService *service, const gchar *expected_user_id,
                                       gint requested, gboolean *is_private, gboolean *can_edit, GError **error);
/* Cached account denials from successful authentication; no I/O. Bits are
 * 1u << GEEZER_QUALITY_320 and 1u << GEEZER_QUALITY_FLAC (see config.h).
 * Zero means no known restriction, not a guarantee that a track will play. */
guint geezer_service_quality_limits(GeezerService *service);
/* Pure public cover conversions, no I/O. The first returns the caller's id
 * buffer, the second an owned CDN URI; either returns NULL for no cover. */
const gchar *geezer_service_cover_id(const gchar *uri, gchar id[33]);
gchar *geezer_service_cover_uri(const gchar *id);
/* Explicit listening writes, for the background reporting worker. Each call
 * makes at most one log.listen request, with no automatic retry or readback.
 * TRUE means a recognizable acknowledgement, not verified history inclusion.
 * A failure/cancellation may have an indeterminate remote outcome. Auth and
 * write requests each use a 10-second connect / 30-second total timeout. */
gboolean geezer_service_announce_listen(GeezerService *service,
                                       const gchar *track_id, GError **error);
gboolean geezer_service_report_listen(GeezerService *service,
                                     const GeezerListenReport *report,
                                     GError **error);
/* Pure validation/normalization. Returns an owned canonical /track/<id>,
 * /album/<id> or /artist/<id>, or NULL. IDs are positive ASCII decimals of
 * at most 32 input digits; leading zeroes are removed. No URLs or subroutes. */
gchar *geezer_service_favourite_path(const gchar *path);
/* A complete account snapshot, retaining only canonical paths in an owned
 * g_str_hash/g_str_equal set (g_hash_table_unref). Paginated raw entries are
 * bounded by GEEZER_FAVOURITES_MAX_ITEMS across all three kinds. A failed,
 * cancelled or incomplete read returns NULL, never a partial/empty fallback. */
GHashTable *geezer_service_favourites(GeezerService *service, GError **error);
/* Set one account favourite. Only explicit acknowledgement or a complete
 * category readback confirming the requested state succeeds. Never retries
 * a write. Failure/cancellation may leave the remote outcome indeterminate;
 * callers should refresh membership before treating the old state as known.
 * Optional dispatched reports the mutation only, not verification or readback. */
gboolean geezer_service_set_favourite(GeezerService *service, const gchar *path,
                                      gboolean favourite, gint *dispatched, GError **error);
/* One signed-in profile playlists tab in provider order, excluding Loved by verified ID or type.
 * Requires unambiguous USER_ID (matching account_id) and LOVEDTRACKS_ID.
 * Missing per-row ownership evidence does not prevent browsing. Only strict
 * picker destinations carry entry.playlist_owned. No detail requests or scan.
 * At most 1000 raw rows. Reject explicit truncation; at the bound require a
 * matching total or explicit end marker. Below it, a shorter response without
 * pagination metadata is accepted for the picker but does not prove absence.
 * G_IO_ERROR_NOT_SUPPORTED means a verified user may try ordinary browse, not
 * that any destinations are safe. Other failures must not trigger a fallback.
 * out must be empty; release it with geezer_listing_clear(). membership_known is
 * required. Failure leaves out empty and sets *membership_known to FALSE.
 * In a current successful snapshot, a matching playlist_followable row proves
 * membership even without an end marker. A missing path proves absence only
 * when *membership_known is TRUE (exact identities and explicit end/total).
 * A browse fallback, search card or stale snapshot proves neither. */
gboolean geezer_service_playlists_with_membership(GeezerService *service, const gchar *account_id,
                                                  GeezerListing *out, gboolean *membership_known, GError **error);
/* Pure account check for a browse-only page; does not establish edit rights. */
gboolean geezer_service_playlist_user_matches(GeezerService *service, const gchar *account_id);
/* Fresh account and playlist checks; removal also requires a single complete
 * bounded snapshot with exactly one match. A write is never retried; a lost
 * or unrecognized acknowledgement leaves the remote outcome unknown. Once
 * dispatched, old offsets are unsafe even before the reply. Initialise the
 * optional flag to zero and read it atomically while the call is pending. */
gboolean geezer_service_edit_playlist_track(GeezerService *service, const gchar *account_id,
                                            const gchar *playlist_path, const gchar *track_path,
                                            gboolean add, gint *dispatched, GError **error);
typedef enum GeezerPlaylistAction {
    GEEZER_PLAYLIST_DELETE, GEEZER_PLAYLIST_FOLLOW, GEEZER_PLAYLIST_UNFOLLOW, GEEZER_PLAYLIST_CREATE,
    GEEZER_PLAYLIST_ADD_TRACK, GEEZER_PLAYLIST_REMOVE_TRACK
} GeezerPlaylistAction;
/* Delete requires a verified regular owned header (confirm the named playlist
 * in the UI). Follow/unfollow require a fresh foreign regular/chart header and
 * signed-in profile. Unfollow needs a consistent target row; only explicit
 * completion proves absence for Follow. Their numeric wire
 * IDs must be <= 2^53-1; Delete uses a decimal string. Only an explicit true
 * result in an error-free gateway envelope succeeds, without readback or retry.
 * Cancellation or an unrecognized reply after dispatch cannot undo a write. */
gboolean geezer_service_manage_playlist(GeezerService *service, const gchar *account_id,
                                        const gchar *playlist_path, GeezerPlaylistAction action, GError **error);
typedef enum GeezerPlaylistVisibility {
    GEEZER_PLAYLIST_PUBLIC = 0, GEEZER_PLAYLIST_PRIVATE = 1, GEEZER_PLAYLIST_COLLABORATIVE = 2
} GeezerPlaylistVisibility;
/* Canonical positive decimal track ID safe for numeric tuples (<= 2^53-1). */
gboolean geezer_service_playlist_track_id_valid(const gchar *id);
/* Single create attempt after a fresh account match. NULL description means empty;
 * NULL track_path means no seed, otherwise require canonical /track/<id> (<= 2^53-1).
 * The caller owns the returned decimal playlist ID (g_free). It confirms creation,
 * not seed membership. On a lost reply or cancellation, refresh before trying again. */
gchar *geezer_service_create_playlist(GeezerService *service, const char *expected_user_id,
                                      const char *title, const char *description, GeezerPlaylistVisibility visibility,
                                      const char *track_path, GError **error);
/* Borrow 1..GEEZER_PLAYLIST_EDIT_LIMIT distinct track ID strings in first-occurrence
 * order. One create attempt, then at most one readback. Optional dispatched is
 * atomic and covers only the write. A returned ID (g_free) confirms creation;
 * verified (required, distinct) is TRUE only for an exact snapshot. Unconfirmed
 * contents are not an error or a reason to repeat the write. */
gchar *geezer_service_create_queue_playlist(GeezerService *service, const char *expected_user_id,
                                            const char *title, const char *description, GeezerPlaylistVisibility visibility,
                                            const GPtrArray *track_ids, gint *dispatched, gboolean *verified,
                                            GError **error);
/* One explicit /track/ID read. Free both plain-text outputs with g_free;
 * title is optional and empty text means no credits were supplied. */
gboolean geezer_service_track_credits(GeezerService *service, const gchar *path, gchar **title,
                                      gchar **text, GError **error);
/* One signed-in Home read: up to 32 non-default Flow choices and
 * GEEZER_HOME_MAX_ITEMS read-only personalised playlists in provider order.
 * Supply an empty out; failure leaves it empty. Use geezer_listing_clear(). */
gboolean geezer_service_home_discovery(GeezerService *service, const gchar *account_id,
                                       GeezerListing *out, GError **error);
/* /search/all?q=… returns at most MIN(limit, 6) tracks, artists, albums and
 * playlists, with offset zero only. It is not a playable/paginated listing;
 * its initial track entries use play_path as their full typed-search context.
 * A failed category preserves successful categories and sets listing.notice;
 * all-category failure and cancellation fail the operation.
 * /albums and /artists request the supplied offset and limit. A verified complete
 * first response of at most 1000 rows, or a coherent first overdelivery, pages
 * locally: sort the first MIN(raw count, 1000) rows newest-first by DATE_FAVORITE.
 * saved_total is the retained count. saved_partial stays TRUE if the end is
 * unproven or rows were capped; never fetch another offset for this buffer.
 * Ordinary remote pages stay in provider order with individual added_key values.
 * Contradictory pagination stops without buffering or appending a suspect tail.
 * /playlist/ID and /loved validate raw song counts, offsets and end markers.
 * An explicitly complete first overdelivery retains up to 10000 songs locally
 * (buffered); length is the requested prefix. Never resume it remotely.
 * /playlists slices the profile playlist tab locally, after excluding Loved, with a
 * 10000-raw-row window. saved_partial distinguishes an unproven or capped end
 * from exhausting that window. It is never a verified picker snapshot.
 * /recents reads one account-history snapshot with nb=100 at offset zero,
 * returning up to MIN(limit, GEEZER_RECENTS_MAX_ITEMS) tracks in provider
 * order, including duplicates. It never advertises another page. A nonzero
 * offset returns an empty terminal page without authentication/history I/O.
 * / is Home: from the same bounded history read, return the first distinct
 * navigable albums in provider order, up to MIN(limit, GEEZER_HOME_MAX_ITEMS).
 * Returns history fields immediately; enrich missing artists/dates separately
 * with geezer_service_enrich_albums(). Entries open/play their album; Home itself
 * is not playable or paginated. History failure yields a notice; cancellation fails.
 * /smart/ID reads one finite Made for You tracklist and its header together.
 * /artist/ID includes top tracks and the first page of main-credit official
 * releases in Deezer's RANK order within each section. The separate anonymous
 * discography may advance without publishing rows in its final Other pass.
 * Continue while releases_has_more, using the listing's owned release_cursor;
 * releases_failed requires an explicit retry rather than automatic paging.
 * /album/ID retains bounded structured artist credits on displayed entries.
 * Its initial NONE/WITH/ALL artist presentation is derived from the existing
 * full album response and optional header. Track rows keep provider order and
 * carry unavailability flags. Only gateway-unknown rows consult embedded public
 * tracks by ID: reuse the first header, at most one optional GET on continuation.
 * listing must be empty; success transfers owned metadata into it, and a
 * failure leaves it empty. Release a previous result before calling again. */
gboolean geezer_service_browse(GeezerService *service, const gchar *path,
                              gsize offset, gsize limit, GeezerListing *listing,
                              GError **error);
/* Independent anonymous reads for a canonical /artist/<positive decimal ID>.
 * Bio returns owned UTF-8 plain text (g_free; display as text, not markup),
 * or TRUE with NULL for a verified artist without a biography. A failure
 * also sets text to NULL; distinguish it by the return value and GError.
 * Reject, rather than truncate, biographies over 64 KiB (including markup).
 * Similar Artists returns one provider-ordered page (limit 1..100, offset
 * 0..100000). Continue at offset + page->length while page->has_more.
 * Supply an empty page; failure leaves it empty. Use geezer_listing_clear(). */
gboolean geezer_service_artist_bio(GeezerService *service, const gchar *artist_path,
                                   gchar **text, GError **error);
gboolean geezer_service_similar_artists(GeezerService *service, const gchar *artist_path,
                                        gsize offset, gsize limit, GeezerListing *page, GError **error);
/* Featured in: independent anonymous read for a canonical /artist/<id>. Start
 * with NULL; while has_more, pass the owned release_cursor unchanged for the
 * same artist and order. At most 50 provider-ordered album entries per call,
 * 10,000 per traversal; notice indicates truncation. Supply an empty out and
 * free it with geezer_listing_clear(). Failure leaves out empty and the input
 * cursor retryable. No main-discography, account or per-album read. */
gboolean geezer_service_artist_featured(GeezerService *service, const gchar *artist_path, GeezerReleaseOrder order,
                                       const gchar *cursor, GeezerListing *out, GError **error);
#ifdef GEEZER_TESTING
/* Observe request-scoped headers at fixture dispatch; both strings are borrowed. */
void geezer_service_test_observe_headers(GeezerService *service,
    void (*observe)(gpointer userdata, const char *bearer, const char *language_header));
/* Simulate elapsed microseconds for a collection-only album GET without sleeping. */
void geezer_service_test_album_elapsed(GeezerService *service, gint64 (*elapsed)(gpointer userdata, long timeout_ms));
#endif
/* Optional anonymous batch on detached, owned /album/<id> entries. Saved
 * Albums: up to 50 paths; only detail and release_date may be replaced.
 * Home: up to eight entries including subtitle (possibly empty), artist_path
 * and release_date; fills only missing fields. Failure keeps the original
 * metadata (TRUE); cancellation fails. */
gboolean geezer_service_enrich_albums(GeezerService *service, GeezerListing *page, gboolean home,
                                     GError **error);
/* Owned GeezerTrack pointers in a GPtrArray with geezer_track_free destroy.
 * /playlist/<id> and /loved preserve occurrences in provider order; inconsistent
 * pagination fails the whole collection rather than returning a partial queue.
 * /recents reads the same bounded snapshot, preserving order and duplicates;
 * collecting a route does not submit listening reports. Artist Radio returns one
 * anonymous metadata batch (possibly empty), with no playable media URLs.
 * /mix/<track-id> returns one signed-in batch starting with the requested track.
 * Album collection uses the same availability evidence as browsing and never removes flagged rows.
 * On one job's handle, availability-only album GETs share six seconds; after
 * exhaustion, gateway-unknown rows remain eligible. No album data is cached. */
GPtrArray *geezer_service_collect(GeezerService *service, const gchar *path,
                                 GError **error);
/* Anonymous lookup of the exact recording, including its versioned title.
 * No stream credentials; release with geezer_track_free(). */
GeezerTrack *geezer_service_public_recording(GeezerService *service, const gchar *id, GError **error);
/* Fill an existing track's media URI/metadata, including the service's actual
 * supported media_format where provided. Absent metadata uses the sole
 * requested format; an explicit unsupported format remains NULL.
 * The returned decryption key is
 * owned by the caller, stays in memory, and is never published through MPRIS. */
gboolean geezer_service_resolve(GeezerService *service, GeezerTrack *track,
                               gchar **decryption_key, GError **error);

#endif
