#ifndef GEEZER_CONTROLLER_H
#define GEEZER_CONTROLLER_H

#include <gio/gio.h>
#include "catalogue.h"
#include "config.h"
#include "model.h"
#include "navigation.h"
#include "player.h"
#include "session.h"
#include "service.h"

typedef enum { GEEZER_REPEAT_NONE, GEEZER_REPEAT_TRACK, GEEZER_REPEAT_ALL } GeezerRepeat;
typedef enum { GEEZER_QUEUE_APPEND, GEEZER_QUEUE_NEXT } GeezerQueueInsert;
typedef enum {
    GEEZER_FAVOURITE_UNKNOWN, GEEZER_FAVOURITE_NO, GEEZER_FAVOURITE_YES
} GeezerFavouriteState;
/* Includes the active write. Indeterminate writes retain a slot until their
 * membership is verified, bounding unknown identities as well. A refresh is
 * coalesced into one extra request; only one favourites worker runs at a time. */
#define GEEZER_FAVOURITES_MAX_PENDING_WRITES 64u
#define GEEZER_BROWSE_LIMIT 10000u
/* Bounds include the active request where relevant. A batch commits in full
 * or leaves the queue unchanged; one Undo snapshot retains at most one queue. */
#define GEEZER_QUEUE_MAX_TRACKS 100000u
#define GEEZER_QUEUE_MAX_BATCH_PATHS 10000u
#define GEEZER_QUEUE_MAX_PENDING_BATCHES 128u
#define GEEZER_QUEUE_MAX_PENDING_PATHS 10000u
#define GEEZER_QUEUE_MAX_PATH_BYTES 4096u

static_assert(GEEZER_QUEUE_MAX_TRACKS == GEEZER_SESSION_MAX_ITEMS);
static_assert(GEEZER_REPEAT_NONE == 0 && GEEZER_REPEAT_TRACK == 1 && GEEZER_REPEAT_ALL == 2);

typedef struct {
    guint64 serial;
    GeezerTrack *track;
    /* Controller-owned provenance survives stream fallback, shuffle and
     * removal. Positions/occurrences refer to the original collection. */
    gchar *source_path, *source_title, *source_track_id;
    guint source_position, source_occurrence;
} GeezerQueueItem;

#define GEEZER_TYPE_CONTROLLER (geezer_controller_get_type())
G_DECLARE_FINAL_TYPE(GeezerController, geezer_controller, GEEZER, CONTROLLER, GObject)

/* Use the controller from its creating main context. Getters lend the current
 * records; a signal or later action can replace them. UI callbacks should keep
 * stable serials/paths or their own copies instead of retaining array entries. */
GeezerController *geezer_controller_new(const GeezerConfig *config, gboolean silent,
                                       GError **error);
const GeezerConfig *geezer_controller_config(GeezerController *self);
/* Update the saved preference without starting a new account/playback session. */
void geezer_controller_equaliser_saved(GeezerController *self, const GeezerEqualiser *eq);
void geezer_controller_set_normalise_volume(GeezerController *self, gboolean enabled);
void geezer_controller_set_color_style(GeezerController *self, GeezerColorStyle style);
void geezer_controller_set_accent_color(GeezerController *self, guint value);
void geezer_controller_set_quit_on_close(GeezerController *self, gboolean quit);
/* Disable immediately; enable only after the preference is saved. */
void geezer_controller_set_send_listening_history(GeezerController *self, gboolean send);
void geezer_controller_set_show_lyrics(GeezerController *self, gboolean show);
/* Remote, not a config preference. UNKNOWN requests a fresh read; only a
 * confirmed editable state accepts an explicit change. Observe profile-privacy-changed. */
typedef enum { GEEZER_PROFILE_UNKNOWN, GEEZER_PROFILE_BUSY, GEEZER_PROFILE_PUBLIC,
               GEEZER_PROFILE_PRIVATE, GEEZER_PROFILE_UNAVAILABLE } GeezerProfilePrivacy;
GeezerProfilePrivacy geezer_controller_profile_privacy(GeezerController *self);
gboolean geezer_controller_profile_privacy_editable(GeezerController *self);
void geezer_controller_request_profile_privacy(GeezerController *self, GeezerProfilePrivacy request);
/* Bit (1u << quality) marks a restriction in the current verified profile.
 * Zero means no known restrictions, not a guarantee of track availability.
 * Observe account-changed for verification, failure and account reset. */
guint geezer_controller_quality_limits(GeezerController *self);
/* New resolve/prepare jobs use the stored choice, or MP3_128 if restricted.
 * This fallback never changes the stored preference. */
GeezerQuality geezer_controller_effective_quality(GeezerController *self);
/* Call after persisting the preference. No config or account notification:
 * the current source, prepared successor and existing jobs keep their format. */
void geezer_controller_set_quality(GeezerController *self, GeezerQuality quality);
/* Only natural queue exhaustion starts artist radio. Disabling withdraws its
 * pending request and generated future, never the current or explicit rows. */
void geezer_controller_set_queue_continuation(GeezerController *self, gboolean enabled);
/* Construct on the owner context; no network I/O. The caller owns the fresh
 * handle (or NULL on failure) and authenticates it on a worker. */
GeezerService *geezer_controller_account_service(GeezerController *self, const gchar *arl, GCancellable *cancel);
/* Instantaneous readiness, not a lock. Coordinate user actions and the outgoing
 * snapshot/save before committing a switch. Background reads need not drain. */
gboolean geezer_controller_can_switch(GeezerController *self);
/* Exclude queue mutations and exit snapshots during the final disk commit. */
void geezer_controller_hold_session(GeezerController *self, gboolean hold);
/* Merge just the selected listener’s settings at startup, then verify. */
void geezer_controller_connect_selected(GeezerController *self, const GeezerConfig *profile);
/* Apply an already verified and saved active_id, or an empty ID to sign out.
 * Copies the inputs. A different listener starts empty and can restore once;
 * renewing the same verified ID leaves playback and its bookmark intact. */
void geezer_controller_activate_account(GeezerController *self, const GeezerConfig *config,
                                        const gchar *name, const gchar *art_uri, guint quality_limits);
void geezer_controller_authenticate(GeezerController *self);
gboolean geezer_controller_authenticated(GeezerController *self);
const gchar *geezer_controller_account_name(GeezerController *self);
const gchar *geezer_controller_account_id(GeezerController *self); /* Borrowed; NULL until authenticated. */
const gchar *geezer_controller_account_art_uri(GeezerController *self);

/* Main-context, account-bound collection shared with /playlists. Borrowed until
 * invalidation or the next publication; NULL means not loaded, not empty.
 * ensure returns TRUE for a cache hit or a shared async read. Reads publish
 * playlists-changed() or playlists-error(safe message); read failure retains the cache.
 * A management result drops the old cache, emits playlists-changed() with the
 * getter returning NULL, then a fresh read publishes the verified list.
 * Explicit page visits refresh, serving a warm prefix without blocking navigation. */
const GeezerListing *geezer_controller_playlists(GeezerController *self);
gboolean geezer_controller_ensure_playlists(GeezerController *self);
/* Set before restoring a My Playlists card count. A local change republishes
 * an idle snapshot synchronously; the picker and fallback write policy do not change. */
void geezer_controller_set_playlist_view(GeezerController *self, GeezerPlaylistGroup group, GeezerCatalogueSort sort);
/* Published Find cards by provider index, or NULL for the ordinary prefix.
 * Only the current group can qualify; the mask is consumed synchronously. */
void geezer_controller_set_playlist_cards(GeezerController *self, const GByteArray *cards);

/* One independent write through delivery, no queue or retry. FALSE rejects
 * invalid paths, busy, unverified or shutting-down sessions. For an admitted
 * write, playlist-track-edited(playlist_path, add) or playlist-error(safe message)
 * reports the outcome only to the still-current account. Cancellation cannot
 * undo a dispatched write. Edits do not navigate or refresh either collection. */
gboolean geezer_controller_edit_playlist_track(GeezerController *self, const gchar *playlist_path,
                                               const gchar *track_path, gboolean add);

/* Library presence, not follow eligibility: a complete snapshot may contain
 * owned or otherwise ineligible rows. Without proof of completion only a fresh
 * qualified foreign row proves presence. No I/O. */
GeezerFavouriteState geezer_controller_playlist_membership(GeezerController *self, const gchar *path);
/* Same evidence, restricted to the current foreign detail or a visible eligible
 * profile/search card. UNKNOWN authorizes neither action. A caller retaining a
 * target across UI events must also check its captured account/listing revision. */
GeezerFavouriteState geezer_controller_playlist_follow_state(GeezerController *self, const gchar *path);
/* Borrowed confirmation title from a verified owned detail header or visible
 * entry in the current My Playlists snapshot. Browse-only rows cannot qualify. */
const gchar *geezer_controller_deletable_playlist(GeezerController *self, const gchar *path);
/* Uses the same write slot as track edits. DELETE accepts either verified
 * source above; FOLLOW/UNFOLLOW require follow_state NO/YES respectively.
 * TRUE means admitted. Observe playlist-managed(path, int action) for an ack,
 * playlist-error(safe message) otherwise. Neither result navigates. */
gboolean geezer_controller_manage_playlist(GeezerController *self, const gchar *path, GeezerPlaylistAction action);
/* Same write slot, refresh and signals. The CREATE acknowledgement identifies
 * the new playlist, not whether its optional seed track is already visible. */
gboolean geezer_controller_create_playlist(GeezerController *self, const gchar *title, const gchar *description,
                                          GeezerPlaylistVisibility visibility, const gchar *track_path);

/* Freeze current and upcoming source IDs for this login. The caller owns the
 * snapshot; saving borrows it and shares its immutable IDs with the writer.
 * Only verified contents produce playlist-managed; check playlist-error otherwise. */
typedef struct _GeezerQueuePlaylist GeezerQueuePlaylist;
GeezerQueuePlaylist *geezer_controller_queue_playlist(GeezerController *self, guint *count, guint *repeats, GError **error);
void geezer_queue_playlist_free(GeezerQueuePlaylist *snapshot);
G_DEFINE_AUTOPTR_CLEANUP_FUNC(GeezerQueuePlaylist, geezer_queue_playlist_free)
gboolean geezer_controller_save_queue_playlist(GeezerController *self, const GeezerQueuePlaylist *snapshot,
                                               const gchar *title, const gchar *description, GeezerPlaylistVisibility visibility);

/* Per-account, in-memory membership for exact /track/id, /album/id and
 * /artist/id paths. Unsupported/local paths, initial loading and uncertain
 * failed writes return UNKNOWN, never a falsely unsaved state. Queries do
 * not perform network requests; pending identifies an accepted write. */
GeezerFavouriteState geezer_controller_favourite_state(GeezerController *self,
                                                       const gchar *path);
gboolean geezer_controller_favourite_pending(GeezerController *self, const gchar *path);
/* TRUE means accepted, not remotely committed. favourites-changed() exposes
 * updated pending/membership state; failures leave membership unknown until a
 * coalesced refresh verifies it. No write is retried automatically. Changing
 * accounts cancels local work but cannot undo an already dispatched write. */
gboolean geezer_controller_set_favourite(GeezerController *self, const gchar *path,
                                        gboolean favourite);
void geezer_controller_refresh_favourites(GeezerController *self);
gboolean geezer_controller_refreshing_favourites(GeezerController *self);
/* Borrowed last refresh error, or NULL. A failed refresh retains previously
 * confirmed membership; an initial failure keeps all states unknown. */
const gchar *geezer_controller_favourites_error(GeezerController *self);

/* Owned browse/queue path, suitable for navigation history (free with g_free).
 * Recognized Deezer HTTPS links become local paths; /album/id/ and /playlist/id/
 * lose one trailing slash for decimal IDs. Local search queries are unchanged. */
gchar *geezer_controller_collection_path(const gchar *path);
/* /recents loads a fresh bounded account-history snapshot (up to 100 rows)
 * on each ordinary browse/refresh. It has no continuation or polling.
 * Albums, All Top Tracks and genre/radio directories retain the returned
 * metadata up to GEEZER_BROWSE_LIMIT; display depth belongs to the view. */
void geezer_controller_browse(GeezerController *self, const gchar *path, gboolean more);
/* Abandon a pending page load without replacing the displayed listing. */
void geezer_controller_cancel_browse(GeezerController *self);
/* Reload a history destination without retaining old catalogue pages. Saved
 * item counts are bounded to 10,000 each; dynamic mixes refresh one batch.
 * Artist restores follow fresh cursors in the saved order. A filtered final
 * page may restore extra rows; the scan bound may yield fewer than requested.
 * A later-page failure keeps valid loaded rows and a notice, with continuation
 * available for retry. A first-page failure leaves the current listing alone. */
void geezer_controller_restore_ordered(GeezerController *self, const gchar *path,
                                       gsize entries, gsize releases, GeezerReleaseOrder order);

/* NULL cancels. Only the latest request emits track-credits(title, text);
 * empty text means unavailable, NULL means the request failed. */
void geezer_controller_track_credits(GeezerController *self, const gchar *path);
/* Home history is immediately actionable; home-albums-changed() fills missing
 * credits and dates in place without changing the listing generation.
 * Load discovery once per listener. Borrowed until account invalidation;
 * home-discovery-changed() publishes Flow and Made for You together. */
const GeezerListing *geezer_controller_ensure_home_discovery(GeezerController *self);
const GeezerListing *geezer_controller_listing(GeezerController *self);
/* Advances only when the listing is replaced or cleared, including account
 * reset. Ordinary entry/release continuation keeps the existing generation.
 * Use with provider indices to reuse owned UI rows; never borrow entry arrays. */
guint64 geezer_controller_listing_generation(GeezerController *self);
const gchar *geezer_controller_path(GeezerController *self);
gboolean geezer_controller_browsing(GeezerController *self);
/* Independent, bounded live-result suggestions for the selected category.
 * All requests two items per kind; a typed filter requests up to eight.
 * Query and filter together identify cached/pending results. The query is
 * raw UTF-8; short/invalid input or filter clears suggestions. These operations
 * never change catalogue listing, browsing path, playback or queue. UI callers
 * debounce. */
void geezer_controller_suggest(GeezerController *self, const gchar *query,
                               GeezerSearchFilter filter);
void geezer_controller_cancel_suggestions(GeezerController *self);
const GeezerListing *geezer_controller_suggestions(GeezerController *self);
const gchar *geezer_controller_suggestion_query(GeezerController *self);
GeezerSearchFilter geezer_controller_suggestion_filter(GeezerController *self);
const gchar *geezer_controller_suggestion_error(GeezerController *self);
gboolean geezer_controller_suggesting(GeezerController *self);
/* Restart just the current artist's discography in server order. Ignored for
 * other views, during navigation, or when the requested order is unchanged. */
void geezer_controller_set_release_order(GeezerController *self, GeezerReleaseOrder order);
/* Read one page in the active server order. A filtered page may advance the
 * cursor without adding a row. A failure keeps the prefix and cursor intact.
 * Loading/results/errors emit releases-changed(), leaving top-track row
 * identities and the ordinary listing revision unchanged. */
void geezer_controller_load_more_releases(GeezerController *self);
gboolean geezer_controller_loading_continuation(GeezerController *self);
/* Find requests up to five pages of main releases or offset-based entries.
 * Continuations reuse the current route, never the local query, and preserve
 * listing identity. Stop never cancels an ordinary browse request. */
void geezer_controller_set_page_find(GeezerController *self, gboolean active);
gboolean geezer_controller_finding_page(GeezerController *self);
/* Optional panes of the displayed artist; Music is a no-op. Similar loads up
 * to the desired total (zero defaults to 25), in pages of at most 25, capped
 * at 250 per visit. After ten short pages a further explicit call may be
 * needed to reach the target. A failed page keeps its prefix for Retry.
 * Featured is a Music disclosure, not a tab. Zero ensures the first page;
 * a target above its published length requests ONE more service page, even
 * for a larger restore target. After a failure, any target retries the same
 * page: presentation refreshes should check pane_failed and wait for Retry.
 * A page can advance the cursor without adding cards. The borrowed listing
 * uses entries/length/has_more; late main credits can remove Featured rows.
 * Collapsing retains the result. A new release order invalidates Featured
 * and emits artist-pane-changed(), but does not request it again.
 * artist-pane-changed() announces busy, page delivery and failure. Navigation
 * clears all optional reads. Results are borrowed; NULL means not loaded, while an
 * empty listing or empty string is a successful read with no content. */
void geezer_controller_load_artist_pane(GeezerController *self, GeezerArtistPane pane, gsize target);
/* Continue a loaded Similar or Featured pane for one Find batch. Stopping
 * preserves its last successful page and never cancels ordinary browsing. */
void geezer_controller_set_artist_find(GeezerController *self, GeezerArtistPane pane, gboolean active);
const GeezerListing *geezer_controller_similar_artists(GeezerController *self);
const GeezerListing *geezer_controller_featured_releases(GeezerController *self);
const gchar *geezer_controller_artist_bio(GeezerController *self);
gboolean geezer_controller_artist_pane_loading(GeezerController *self, GeezerArtistPane pane);
gboolean geezer_controller_artist_pane_failed(GeezerController *self, GeezerArtistPane pane);
void geezer_controller_play_path(GeezerController *self, const gchar *path, gboolean append);
/* Copy paths immediately, collect each complete path in caller order, and
 * commit one ordered batch. APPEND preserves empty-queue autoplay; NEXT only
 * queues, including when empty/stopped. NEXT inserts after the current entry
 * at completion; a later NEXT batch becomes the nearer block. Explicit edits
 * retain the displayed order even with Shuffle enabled. TRUE means accepted,
 * not completed; asynchronous failures use error(). */
gboolean geezer_controller_queue_paths(GeezerController *self,
    const gchar *const *paths, gsize count, GeezerQueueInsert mode);
/* As above, with one completion signal: queue-batch-finished(id, success).
 * A non-NULL request_id is set to a unique nonzero ID before submission can
 * emit signals, or zero on synchronous rejection (which emits no completion).
 * The out parameter may be cleared by the caller's reentrant signal handler;
 * this function never overwrites it after submission. Success means actual
 * atomic queue insertion, not successful audio playback. Failure/cancellation
 * reports FALSE; a later obsolete worker delivery never reports success.
 * IDs are not reused across account resets within this controller. */
gboolean geezer_controller_queue_paths_tracked(GeezerController *self,
    const gchar *const *paths, gsize count, GeezerQueueInsert mode, guint64 *request_id);
/* Same admission/completion contract, using indices in the current listing in
 * caller order. Capture provider provenance before navigation; omit explicitly
 * unavailable track rows. An all-denied visible selection is rejected immediately. */
gboolean geezer_controller_queue_listing_tracked(GeezerController *self,
    const guint *positions, gsize count, GeezerQueueInsert mode, guint64 *request_id);
/* Play the visible track in its full collection. Recents and generated mixes
 * use the displayed snapshot so a fresh response cannot move a duplicate's
 * position mid-click. Ordinary collection Play/Append fetches a fresh snapshot.
 * The current occurrence resumes without replacing its queue or resolving
 * its media again. */
void geezer_controller_play_listing(GeezerController *self, guint position);
/* Silently recognise direct Deezer HTTPS links only, never local routes.
 * Returns an owned track, album, artist or playlist path, or NULL. */
gchar *geezer_controller_link_path(const gchar *uri);
/* Explicit Open also accepts shorthand paths and reports invalid input.
 * Only the UI can navigate to an artist. Returns an owned path or NULL. */
gchar *geezer_controller_parse_open_uri(GeezerController *self, const gchar *uri, gboolean allow_artist);
/* TRUE identifies a supported Deezer track, album or playlist link/path, not
 * successful playback. Unsupported inputs emit error() without starting work,
 * changing playback or blocking a deferred restore. */
gboolean geezer_controller_open_uri(GeezerController *self, const gchar *uri);
void geezer_controller_play_index(GeezerController *self, guint index);
/* Stable entry identities are safe to retain in UI callbacks. */
void geezer_controller_play_serial(GeezerController *self, guint64 serial);
void geezer_controller_remove_serial(GeezerController *self, guint64 serial);
/* Resolve a hovered upcoming entry to a move destination using the current
 * queue order. Both identities must be upcoming; self/stale/no-op placements
 * return FALSE. On success, optional before_serial receives the next entry
 * for an after placement, the target for a before placement, or zero at end.
 * This query leaves queue, revision and Undo unchanged; failure leaves the
 * output unchanged. Resolve again when committing a drag, then move_serial. */
gboolean geezer_controller_queue_move_target(GeezerController *self,
    guint64 source_serial, guint64 target_serial, gboolean after,
    guint64 *before_serial);
/* Move one upcoming entry before another upcoming serial, or to the end when
 * before_serial is zero. Current/played/stale/no-op targets return FALSE. */
gboolean geezer_controller_move_serial(GeezerController *self, guint64 serial,
                                      guint64 before_serial);
/* A batch ignores duplicate/stale serials. Removing the current entry keeps
 * the existing next-or-previous selection rule and cannot be undone. Other
 * edits preserve the current media position. Clear also cancels pending queue
 * additions and disables automatic Flow continuation after the current item. */
void geezer_controller_remove_serials(GeezerController *self,
                                     const guint64 *serials, gsize count);
/* Includes pending work and an active radio tail that Clear can suppress
 * before the terminal track ends, even with no upcoming rows yet. */
gboolean geezer_controller_can_clear_upcoming(GeezerController *self);
void geezer_controller_clear_upcoming(GeezerController *self);
/* One completed edit can be undone while the current selection is unchanged.
 * Pending collection work temporarily disables Undo. Selecting another entry,
 * EOS/repeat playback, Stop, replacement, account change and Shuffle changes
 * invalidate it. Pause/resume/seek and Repeat setting changes preserve it.
 * queue-edited(description) supplies the UI's current edit description. */
gboolean geezer_controller_can_undo(GeezerController *self);
void geezer_controller_undo(GeezerController *self);
/* Borrowed queue and entries; mutate only through controller operations. */
GPtrArray *geezer_controller_queue(GeezerController *self);
GeezerQueueItem *geezer_controller_current(GeezerController *self);
guint geezer_controller_current_index(GeezerController *self);
/* Borrowed strings for the current item, independent of catalogue navigation. */
const gchar *geezer_controller_source_path(GeezerController *self);
const gchar *geezer_controller_source_title(GeezerController *self);
/* State of the committed current occurrence, independent of the listing.
 * A restored bookmark is PAUSED; playback intent alone is STOPPED. */
GeezerPlayerState geezer_controller_source_state(GeezerController *s);
/* Exact zero-based provider index in the current album, playlist, Favourites
 * or displayed Flow/radio batch. FALSE leaves the optional output unchanged. Recheck on
 * listing/current/state changes, not clock ticks: duplicates need a prefix scan. */
gboolean geezer_controller_source_position(GeezerController *s, guint *position);

/* Only a committed queue can replace a bookmark. An explicit Open blocks
 * restore immediately; early mode edits are applied to the restored queue. */
gboolean geezer_controller_has_session(GeezerController *self);
/* Owner context only. Capture before switching or prepare_shutdown. Even an
 * empty verified queue has an owner. NULL means leave the previous save untouched.
 * Snapshot owns its copies of explicit rows and the current occurrence; other
 * automatic radio rows and work still being collected are session-only.
 * Its offset belongs to the committed cursor (including a pending restore),
 * or is zero if no safe position is available. Restore copies the input,
 * may preroll the current item, and will not replace intervening edits or playback.
 * The entire session must match the verified account ID exactly. A successful
 * restore emits changed() and never changes the device volume or starts audio. */
GeezerSession *geezer_controller_snapshot(GeezerController *self);
gboolean geezer_controller_restore_session(GeezerController *self, const GeezerSession *session);
/* Presentation time in microseconds, including a bookmark during preroll. */
gint64 geezer_controller_position(GeezerController *self);
gint64 geezer_controller_duration(GeezerController *self);

/* Natural continuation prepares one eligible successor with native playbin3
 * handoff. Preparation does not change current metadata or start a listen.
 * Queue/transport mutations reconcile an already committed output boundary
 * before deciding the current entry. A late change to a submitted successor
 * conservatively reloads/reseeks the current occurrence; that exceptional
 * edit path may interrupt audio briefly in the native test release. */
void geezer_controller_play(GeezerController *self);
void geezer_controller_pause(GeezerController *self);
void geezer_controller_toggle(GeezerController *self);
void geezer_controller_stop(GeezerController *self);
void geezer_controller_next(GeezerController *self);
void geezer_controller_previous(GeezerController *self);
/* TRUE means submitted for the published play of the row, not completed.
 * Reject stale seeks even on Repeat Track. An over-end MPRIS Seek advances
 * only if that play is still current. */
gboolean geezer_controller_seek(GeezerController *self, gint64 position_us);
gboolean geezer_controller_seek_serial(GeezerController *self, guint64 serial, gint64 position_us);
void geezer_controller_seek_past_end(GeezerController *self);
void geezer_controller_set_volume(GeezerController *self, gdouble volume);
void geezer_controller_set_repeat(GeezerController *self, GeezerRepeat repeat);
GeezerRepeat geezer_controller_repeat(GeezerController *self);
void geezer_controller_set_shuffle(GeezerController *self, gboolean enabled);
gboolean geezer_controller_shuffle(GeezerController *self);
gboolean geezer_controller_can_play(GeezerController *self);
gboolean geezer_controller_can_next(GeezerController *self);
gboolean geezer_controller_can_previous(GeezerController *self);
gboolean geezer_controller_can_seek(GeezerController *self);
gboolean geezer_controller_active(GeezerController *self);
gboolean geezer_controller_loading(GeezerController *self);
gboolean geezer_controller_current_loading(GeezerController *self);
GeezerPlayer *geezer_controller_player(GeezerController *self);
/* UI/MPRIS status: a restored occurrence is PAUSED even though
 * active() is FALSE. Use active(), not this status, for application holds. */
GeezerPlayerState geezer_controller_state(GeezerController *self);
guint64 geezer_controller_queue_revision(GeezerController *self);
/* Stops audio and ordinary jobs, finalizes the current listen, and lets its
 * independent reporting lane drain. The application enforces a five-second
 * asynchronous exit deadline, then calls shutdown to cancel any remainder. */
void geezer_controller_prepare_shutdown(GeezerController *self);
guint geezer_controller_listening_pending(GeezerController *self);
void geezer_controller_shutdown(GeezerController *self);

/* Explicit activation emits config-changed() before account-changed(), both
 * with the new identity installed. Startup authentication success/failure
 * emits account-changed() without config-changed(). A live change to Show
 * lyrics emits config-changed() without changing accounts.
 * Other signals: changed(), listing-changed(), releases-changed(),
 * suggestions-changed(), favourites-changed(), favourites-refreshed(),
 * queue-edited(string description),
 * error(string), seeked(int64 microseconds). All dispatched on the owning
 * main context. */

#endif
