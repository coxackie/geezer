#include "controller.h"
#include "service-private.h"
#include "controller-private.h"
#include "navigation.h"
#include "listening.h"
#include <openssl/crypto.h>
#include <stdlib.h>
#include <string.h>

/* The controller owns user-visible state on one main context. Workers receive
 * self-contained Jobs and return owned results; they never mutate the queue
 * or catalogue directly. Generation checks reject obsolete replies, while
 * admission limits keep cancellation from growing a backlog of live tasks. */
typedef struct _FavouriteJob FavouriteJob;
typedef struct _PlaylistJob PlaylistJob;
typedef struct _Job Job;
typedef struct {
    guint admitted; /* Running plus finished work awaiting main-context delivery. */
    Job *pending; /* Latest only; no GTask or controller reference until admitted. */
    GeezerService *idle; /* Exclusive; page/suggestion lanes only, at most one. */
} ReadLane;
typedef struct {
    ReadLane lane;
    GCancellable *cancel; /* Identifies the current request, even across visits to the same artist. */
    gboolean failed, finding;
} ArtistPaneRead;
enum { READ_ACCOUNT, READ_PAGE, READ_SUGGEST, READ_PLAYBACK, READ_COLLECTION, READ_PLAYLISTS, PROFILE_LANE,
       READ_HOME_ALBUMS, READ_CREDITS, READ_LANES };

/* Initial test-release preparation policy, not a provider URL lifetime. The
 * existing player samples provide this deadline; no extra timer is needed. */
#define PREPARE_LEAD_US (30 * G_TIME_SPAN_SECOND)
#define RADIO_BATCH 10u
#define RADIO_RECENT 25u
#define RADIO_ARTISTS 5u
#define RADIO_HEARD_US (5 * G_TIME_SPAN_SECOND)

/* Explicit work can defer a natural end or interrupt an already dispatched refill.
 * Only the former may start Artist Radio when the work finishes. */
typedef enum { EOS_NONE, EOS_NATURAL, EOS_NO_REFILL } PendingEos;
typedef enum { REPLACE_NONE, REPLACE_EXPLICIT, REPLACE_FLOW_NEXT, REPLACE_FLOW_EOS } Replacement;

struct _GeezerController {
    GObject parent_instance;
    GeezerConfig config;
    GeezerPlayer *player;
    GeezerListening *listening;
    GPtrArray *queue;
    GPtrArray *undo_queue;
    guint cursor;
    /* A delayed disk read may restore only a pristine controller. A restored
     * offset belongs to one occurrence, not to a row number or a track ID. */
    gboolean restore_blocked, session_committed, activating;
    gboolean shuffle_edited, repeat_edited; /* Mode edits do not replace a pending queue. */
    guint session_mutating;
    guint64 loaded_serial, loaded_generation; /* Queue row and listen at load or native promotion. */
    guint64 resume_serial;
    gint64 resume_position;
    guint preload_timeout; /* Nonzero from speculative resolve until Play or discard. */
    GeezerTrack *preloaded; /* Do not publish a fallback recording until Play. */
    guint64 serial, account_generation, auth_generation, browse_generation, queue_generation, resolve_generation, queue_revision;
    guint64 suggestion_generation, favourite_generation, batch_serial, listing_generation, continuation_generation;
    guint64 next_counter, next_token, next_parent, next_serial, next_from_serial;
    GeezerTrack *next_track; /* Resolved metadata only; player owns media ticket. */
    GCancellable *next_cancel;
    gboolean next_resolving, next_failed, changing_next, transitioning;
    guint64 library_epoch[3];

    Job *reading_page; /* Most recently admitted browse, borrowed until finish_job. */

    guint64 undo_current;
    gsize pending_paths;
    GCancellable *account_cancel, *browse_cancel, *continuation_cancel, *collect_cancel, *resolve_cancel, *suggestion_cancel;
    GQueue pending_appends;
    ReadLane reads[READ_LANES];
    GHashTable *known_titles;
    GQueue title_order;
    GQueue favourite_writes;
    GHashTable *favourites, *favourite_pending, *favourite_unknown;
    GCancellable *favourite_cancel;
    GCancellable *playlist_write_cancel; /* Occupied until delivery returns, even after cancellation. */
    PlaylistJob *playlist_edit; /* Track edits only; borrowed until finish_playlist_job. */
    guint playlist_write_signal, playlists_signal; /* Nonzero during the respective account-bound emission. */
    GCancellable *playlists_cancel, *profile_cancel, *home_albums_cancel, *credits_cancel;
    GeezerProfilePrivacy profile_privacy;
    gboolean profile_editable, profile_writing;
    GeezerListing *playlists, *playlist_view; /* Shared snapshot; a superseded visible prefix lives until navigation commits. */
    GHashTable *playlist_members; /* Borrowed path -> entry in a fresh snapshot; NULL after a failed refresh. */
    GHashTable *search_playlists; /* Current catalogue search only: borrowed path -> unique followable row (boolean). */
    gboolean playlist_membership_known; /* Complete identities are required to prove absence. */
    gsize playlist_page_size; /* Page budget requested from an in-flight account read. */
    guint8 *playlist_visible; /* By provider index, for constant-time card membership checks. */
    GeezerPlaylistGroup playlist_filter;
    GeezerCatalogueSort playlist_sort;
    FavouriteJob *favourite_active; /* Borrowed from the running GTask. */
    gchar *favourites_error;
    gboolean favourites_ready, favourite_refresh_pending;
    ArtistPaneRead artist_reads[GEEZER_ARTIST_FEATURED + 1];
    GeezerListing similar_artists, featured;
    /* Exists only after a successful Featured read. Borrowed canonical album
     * paths from this visit: NULL value for main credit, non-NULL for Featured. */
    GHashTable *featured_paths;
    gsize similar_target;
    gboolean similar_loaded;
    gchar *artist_bio;
    GeezerListing listing, suggestions, home_discovery;
    gsize artist_notice_length; /* Landing notice before any release-only suffix. */
    guint find_pages; /* Includes the current page; zero for ordinary browsing. */
    gchar *path, *listing_title, *account_name, *account_id, *account_art_uri;
    gchar *suggestion_query, *suggestion_error;
    GeezerSearchFilter suggestion_filter;
    guint quality_limits; /* Current verified profile only, never inferred from a track. */
    gboolean authenticated, browsing, resolving, active, paused, shuffled, shutting_down;
    gboolean collecting, suggesting;
    Replacement replacing;
    PendingEos waiting_next;
    GeezerPlayerState replacement_state; /* Intent; the committed queue can still be playing. */
    gchar *flow_path, *undo_flow_path; /* Queue refill source, independent of any appended tracks. */
    gboolean undo_suppressed;
    gboolean refilling, tail_suppressed;
    gchar *radio_artist, *undo_artist; /* Album hint or frozen seed; never derived from generated rows. */
    GQueue heard_artists, recent_ids; /* Newest first, owned strings. */
    guint64 hearing_generation;
    gint64 hearing_from_us; /* If enabled mid-track, exclude audio heard before opt-in. */
    GeezerRepeat repeat;
#ifdef GEEZER_TESTING
    GeezerTestWriteOption test_favourite_options;
    GeezerTestTransport test_transport;
    gpointer test_data;
#endif
};
G_DEFINE_TYPE(GeezerController, geezer_controller, G_TYPE_OBJECT)

enum { CHANGED, LISTING_CHANGED, ACCOUNT_CHANGED, RELEASES_CHANGED, SUGGESTIONS_CHANGED,
    FAVOURITES_CHANGED, FAVOURITES_REFRESHED, CONFIG_CHANGED, PLAYLISTS_CHANGED, PROFILE_PRIVACY_CHANGED, ARTIST_PANE_CHANGED,
    HOME_DISCOVERY_CHANGED, HOME_ALBUMS_CHANGED, QUEUE_EDITED, QUEUE_BATCH_FINISHED, ERROR_SIGNAL, SEEKED, LISTENING_WARNING,
    PLAYLISTS_ERROR, PLAYLIST_TRACK_EDITED, PLAYLIST_MANAGED, PLAYLIST_ERROR, TRACK_CREDITS, N_SIGNALS };
static guint signals[N_SIGNALS];
typedef enum { JOB_AUTH, JOB_BROWSE, JOB_RELEASES, JOB_COLLECT, JOB_RESOLVE, JOB_PREPARE, JOB_SUGGEST,
               JOB_PLAYLISTS, JOB_PROFILE, JOB_ARTIST_PANE, JOB_HOME_DISCOVERY, JOB_HOME_ALBUMS, JOB_CREDITS } JobKind;
typedef struct { guint position, occurrence; } SourceRow;
struct _Job {
    JobKind kind;
    guint64 generation, account_generation, serial, batch_id, library_epoch;
    guint64 mix_generation; /* Captured when play_listing copies the displayed batch. */
    GeezerConfig config;
    GCancellable *cancel;
    GeezerService *service; /* Transferred, never shared with another worker. */
    gchar *path, *name, *account_id, *account_art_uri, *key, *source_title;
    gsize offset, limit;
    GeezerArtistPane pane;
    guint pane_pages_left; /* Bounds automatic continuations even if the provider returns tiny pages. */
    gchar *text; /* Artist biography or track credits, owned until delivery. */
    gsize restore_entries, restore_releases, first_page_length, artist_notice_length;
    GeezerReleaseOrder release_order;
    gchar *release_cursor; /* Owned request input, distinct from the result's next cursor. */
    guint selected_index, quality_limits;
    GeezerProfilePrivacy privacy;
    gboolean profile_editable;
    GeezerSearchFilter suggestion_filter;
    gboolean append, restore, saved_album_page, playlist_membership_known, album_source, find_entries;
    gboolean repeating; /* A foreground resolve after EOS retains the same MPRIS track path. */
    gboolean playlist_edited, playlist_header_stale; /* Main context only: intervening track edit or delete. */
    GeezerQueueInsert insert;
    gchar *album_artist;
    GHashTable *excluded; /* Only automatic radio: worker-owned set of heard and accepted IDs. */
    GeezerListing listing;
    GeezerTrack *track;
    SourceRow *rows; /* Parallel to paths for a selection captured from a track context. */
    GPtrArray *tracks, *selection_prefix, *paths, *titles, *items;
#ifdef GEEZER_TESTING
    GeezerTestTransport test_transport;
    gpointer test_data;
#endif
};

struct _FavouriteJob {
    guint64 account_generation, generation;
    GeezerConfig config;
    gchar *path; /* NULL denotes a complete membership refresh. */
    gboolean favourite, dispatched;
    GHashTable *snapshot;
#ifdef GEEZER_TESTING
    GeezerTestWriteOption test_favourite_options;
    GeezerTestTransport test_transport;
    gpointer test_data;
#endif
};

static gint library_kind(const gchar *path);
static gboolean playlist_edit_dispatched(GeezerController *self, const gchar *path);
static void select_index(GeezerController *self, guint index, gboolean active,
                         gboolean paused);
static void select_index_at(GeezerController *self, guint index, gboolean active,
                            gboolean paused, gint64 position, gboolean repeating);
static gint64 pending_position(GeezerController *self);
static gint by_serial(gconstpointer a, gconstpointer b);
static void replace_path(GeezerController *self, const gchar *path,
                         Replacement reason, gboolean active, gboolean paused);
static void start_collect(GeezerController *self, Job *job);
static void continue_collections(GeezerController *self, guint64 epoch);
static void job_free(gpointer data);
static gboolean dynamic_collection(const gchar *path);
static gboolean collect_paths(GeezerService *service, Job *job,
                               GCancellable *cancellable, GError **error);
static void invalidate_undo(GeezerController *self);
static void changed(GeezerController *self);
static void reset_favourites(GeezerController *self);
static void start_favourite_job(GeezerController *self);
static void start_pending_read(GeezerController *self, ReadLane *lane);
static void refresh_preparation(GeezerController *self);
static void invalidate_preparation(GeezerController *self);
static void reset_preparation(GeezerController *self);
static void stop_playback(GeezerController *self, gboolean cancel_queue_jobs);
static void sync_transition(GeezerController *self);
static Job *new_job(GeezerController *self, JobKind kind);
static void submit(GeezerController *self, Job *job, GCancellable **slot);
static void cancel_unstarted_job(GeezerController *self, Job *job);
static void cancel_continuation(GeezerController *self);
static void load_continuation(GeezerController *self, guint find_pages);
static void clear_suggestions(GeezerController *self);

static ReadLane *read_lane(GeezerController *self, const Job *job)
{
    switch (job->kind) {
    case JOB_ARTIST_PANE: return &self->artist_reads[job->pane].lane;
    case JOB_AUTH: return &self->reads[READ_ACCOUNT];
    case JOB_HOME_ALBUMS: return &self->reads[READ_HOME_ALBUMS];
    case JOB_CREDITS: return &self->reads[READ_CREDITS];
    case JOB_PROFILE: return &self->reads[PROFILE_LANE];
    case JOB_PLAYLISTS: return &self->reads[READ_PLAYLISTS];
    case JOB_BROWSE: case JOB_RELEASES: case JOB_HOME_DISCOVERY: return &self->reads[READ_PAGE];
    case JOB_SUGGEST: return &self->reads[READ_SUGGEST];
    case JOB_RESOLVE: case JOB_PREPARE: return &self->reads[READ_PLAYBACK];
    case JOB_COLLECT: return &self->reads[READ_COLLECTION];
    }
    g_assert_not_reached();
}

static void clear_pending_read(GeezerController *self, ReadLane *lane)
{
    Job *job = g_steal_pointer(&lane->pending);
    if (job) cancel_unstarted_job(self, job);
}

static void reset_read_lanes(GeezerController *self, gboolean keep_playback)
{
    for (guint i = 0; i < READ_LANES; ++i) {
        if (keep_playback && (i == READ_PLAYBACK || i == READ_COLLECTION)) continue;
        clear_pending_read(self, &self->reads[i]);
        g_clear_pointer(&self->reads[i].idle, geezer_service_free);
    }
    /* Cancellation/account changes never release admitted slots. Their
     * workers and delivery callbacks still own those resources. */
}

static void cancel(GCancellable **slot)
{
    if (*slot) g_cancellable_cancel(*slot);
    g_clear_object(slot);
}

static void cancel_resolution(GeezerController *self)
{
    ++self->resolve_generation;
    cancel(&self->resolve_cancel);
    self->resolving = FALSE;
    g_clear_handle_id(&self->preload_timeout, g_source_remove);
    g_clear_pointer(&self->preloaded, geezer_track_free);
}

/* Release the stream, not the bookmark or any intervening queue edits. */
static gboolean expire_preload(gpointer data)
{
    GeezerController *self = data;
    cancel_resolution(self);
    geezer_player_unload(self->player);
    return G_SOURCE_REMOVE;
}

static void clear_artist_read(GeezerController *self, GeezerArtistPane pane)
{
    ArtistPaneRead *read = &self->artist_reads[pane];
    cancel(&read->cancel);
    clear_pending_read(self, &read->lane);
    read->failed = read->finding = FALSE;
}

static void clear_featured(GeezerController *self)
{
    clear_artist_read(self, GEEZER_ARTIST_FEATURED);
    g_clear_pointer(&self->featured_paths, g_hash_table_unref);
    geezer_listing_clear(&self->featured);
}

static void clear_page_extras(GeezerController *self)
{
    cancel(&self->home_albums_cancel);
    clear_pending_read(self, &self->reads[READ_HOME_ALBUMS]);
    clear_featured(self);
    clear_artist_read(self, GEEZER_ARTIST_SIMILAR);
    clear_artist_read(self, GEEZER_ARTIST_BIO);
    geezer_listing_clear(&self->similar_artists);
    self->similar_loaded = FALSE;
    self->similar_target = 0;
    g_clear_pointer(&self->artist_bio, g_free);
}

static void unref_playlists(GeezerListing *listing)
{
    g_rc_box_release_full(listing, (GDestroyNotify)geezer_listing_clear);
}

static void clear_listing(GeezerController *self)
{
    g_clear_pointer(&self->search_playlists, g_hash_table_unref);
    if (self->playlist_view) {
        g_free(self->listing.playlist_order);
        g_clear_pointer(&self->playlist_visible, g_free);
        self->listing = (GeezerListing){0}; /* The snapshot owns the entries, not the page. */
        g_clear_pointer(&self->playlist_view, unref_playlists);
    } else geezer_listing_clear(&self->listing);
}

static void stop_account_signal(GeezerController *self, guint *signal)
{
    if (*signal) g_signal_stop_emission(self, *signal, 0);
    *signal = 0;
}

static gboolean invalidate_account_views(GeezerController *self)
{
    clear_suggestions(self);
    clear_page_extras(self);
    geezer_listing_clear(&self->home_discovery);
    geezer_controller_track_credits(self, NULL);
    cancel(&self->profile_cancel);
    clear_pending_read(self, &self->reads[PROFILE_LANE]);
    self->profile_privacy = GEEZER_PROFILE_UNKNOWN;
    self->profile_editable = self->profile_writing = FALSE;
    gboolean cleared_page = self->search_playlists || !g_strcmp0(self->path, "/playlists") || library_kind(self->path) >= 0;
    ++self->browse_generation;
    cancel(&self->playlists_cancel);
    clear_pending_read(self, &self->reads[READ_PLAYLISTS]);
    self->browsing = FALSE;
    self->reading_page = NULL;
    self->playlist_membership_known = FALSE;
    self->playlist_page_size = 0;
    self->playlist_filter = GEEZER_PLAYLIST_ALL;
    self->playlist_sort = GEEZER_CATALOGUE_SORT_ADDED;
    if (cleared_page) {
        clear_listing(self);
        ++self->listing_generation;
    }
    g_clear_pointer(&self->playlist_members, g_hash_table_unref);
    g_clear_pointer(&self->playlists, unref_playlists);

    g_clear_pointer(&self->listing_title, g_free);
    g_queue_clear(&self->title_order);
    g_hash_table_remove_all(self->known_titles);
    self->listing.playlist_owned = self->listing.playlist_foreign = FALSE;
    /* A picker or toast handler can switch accounts or quit synchronously.
     * Later handlers must not see that result in the new account context. */
    stop_account_signal(self, &self->playlists_signal);
    stop_account_signal(self, &self->playlist_write_signal);
    g_cancellable_cancel(self->playlist_write_cancel);
    return cleared_page;
}

static void cancelled_batch_finished(GObject *source, GAsyncResult *result, gpointer unused)
{
    (void)unused;
    const guint64 *id = g_task_get_task_data(G_TASK(result));
    g_task_propagate_boolean(G_TASK(result), NULL);
    g_signal_emit(source, signals[QUEUE_BATCH_FINISHED], 0, *id, FALSE);
}

static void cancel_unstarted_job(GeezerController *self, Job *job)
{
    if (job->cancel) g_cancellable_cancel(job->cancel);
    if (!job->batch_id) { job_free(job); return; }
    /* Accepted tracked batches must complete exactly once even if admission
     * never gave them a worker. Defer delivery until the cancelling action has
     * finished changing state, so an observer may safely submit another job. */
    GTask *task = g_task_new(self, NULL, cancelled_batch_finished, NULL);
    g_task_set_task_data(task, g_memdup2(&job->batch_id, sizeof job->batch_id), g_free);
    job_free(job);
    g_task_return_boolean(task, FALSE);
    g_object_unref(task);
}

static void cancel_pending_collections(GeezerController *self)
{
    GQueue pending = self->pending_appends;
    g_queue_init(&self->pending_appends);
    Job *job;
    while ((job = g_queue_pop_head(&pending))) cancel_unstarted_job(self, job);
}

static void cancel_collections(GeezerController *self)
{
    cancel(&self->collect_cancel);
    clear_pending_read(self, &self->reads[READ_COLLECTION]);
    self->refilling = self->collecting = FALSE;
    self->replacing = REPLACE_NONE;
    self->waiting_next = EOS_NONE;
    self->pending_paths = 0;
    ++self->queue_generation;
    cancel_pending_collections(self);
}

static void copy_config(GeezerConfig *dest, const GeezerConfig *source)
{
    *dest = *source;
    dest->arl = g_strdup(source->arl);
    dest->quality = g_strdup(source->quality);
    if (dest->equaliser.named) g_array_ref(dest->equaliser.named);
}

/* Public queue entries stay plain borrowed records. Their private wrapper
 * lets the queue and its one Undo snapshot share metadata without copying
 * tracks or losing identity when a removed entry is restored. References are
 * changed only by the owner; worker-created items transfer at task delivery. */
typedef struct {
    GeezerQueueItem item;
    guint references;
    gboolean generated;
    guint64 mix_generation; /* Zero for fetched or restored items; never serialized. */
    gchar *account_id; /* Shared verified identity at collection, not a later login. */
    gint64 measured_duration; /* Last engine sample; not a queue edit or provider metadata. */
} QueueItem;

static GeezerQueueItem *queue_item_new(void)
{
    QueueItem *owned = g_new0(QueueItem, 1);
    owned->references = 1;
    return &owned->item;
}

/* Both collection replacement and batched insertion take the worker's owned
 * track. Clearing the source slot keeps job cleanup safe without copying the
 * complete metadata a second time on the main thread. Provenance remains
 * independent of resolved track metadata and shared across each collection. */
static GeezerQueueItem *queue_item_take_track(gpointer *tracks, guint position,
    gchar *source_path, gchar *source_title, GHashTable *occurrences, gchar *account_id)
{
    GeezerTrack *track = tracks[position];
    guint occurrence = 0;
    if (occurrences) {
        occurrence = GPOINTER_TO_UINT(g_hash_table_lookup(occurrences, track->id));
        g_hash_table_insert(occurrences, track->id, GUINT_TO_POINTER(occurrence + 1));
    }
    if (track->unavailable) return NULL; /* Still counts toward later duplicates' provider identities. */
    GeezerQueueItem *item = queue_item_new();
    if (account_id) ((QueueItem *)item)->account_id = g_ref_string_acquire(account_id);
    item->track = g_steal_pointer(&tracks[position]);
    item->source_path = g_ref_string_acquire(source_path);
    item->source_title = g_ref_string_acquire(source_title);
    item->source_track_id = g_strdup(item->track->id);
    item->source_position = position;
    item->source_occurrence = occurrence;
    return item;
}

static GeezerQueueItem *queue_item_ref(GeezerQueueItem *item)
{
    ++((QueueItem *)item)->references;
    return item;
}

static void queue_item_free(gpointer data)
{
    GeezerQueueItem *item = data;
    if (!item || --((QueueItem *)item)->references) return;
    g_clear_pointer(&((QueueItem *)item)->account_id, g_ref_string_release);
    geezer_track_free(item->track);
    if (item->source_path) g_ref_string_release(item->source_path);
    if (item->source_title) g_ref_string_release(item->source_title);
    g_free(item->source_track_id);
    g_free(item);
}

static void job_free(gpointer data)
{
    Job *job = data;
    g_clear_object(&job->cancel);
    g_clear_pointer(&job->service, geezer_service_free);
    geezer_config_clear(&job->config);
    g_free(job->path);
    g_free(job->name);
    g_free(job->text);
    g_clear_pointer(&job->account_id, g_ref_string_release);
    g_free(job->account_art_uri);
    g_free(job->source_title);
    g_free(job->album_artist);
    g_clear_pointer(&job->excluded, g_hash_table_unref);
    g_free(job->release_cursor);
    g_free(job->rows);
    if (job->key) { OPENSSL_cleanse(job->key, strlen(job->key)); g_free(job->key); }
    geezer_listing_clear(&job->listing);
    geezer_track_free(job->track);
    g_clear_pointer(&job->tracks, g_ptr_array_unref);
    g_clear_pointer(&job->selection_prefix, g_ptr_array_unref);
    g_clear_pointer(&job->paths, g_ptr_array_unref);
    g_clear_pointer(&job->titles, g_ptr_array_unref);
    g_clear_pointer(&job->items, g_ptr_array_unref);
    g_free(job);
}

static void invalidate_undo(GeezerController *self)
{
    g_clear_pointer(&self->undo_queue, g_ptr_array_unref);
    self->undo_current = 0;
    g_clear_pointer(&self->undo_flow_path, g_free);
    g_clear_pointer(&self->undo_artist, g_free);
}

static void remember_undo(GeezerController *self)
{
    invalidate_undo(self);
    self->undo_queue = g_ptr_array_new_with_free_func(queue_item_free);
    for (guint i = 0; i < self->queue->len; ++i)
        g_ptr_array_add(self->undo_queue, queue_item_ref(g_ptr_array_index(self->queue, i)));
    GeezerQueueItem *current = geezer_controller_current(self);
    self->undo_current = current ? current->serial : 0;
    self->undo_flow_path = g_strdup(self->flow_path);
    self->undo_suppressed = self->tail_suppressed;
    self->undo_artist = g_strdup(self->radio_artist);
}

static void queue_edited(GeezerController *self, const gchar *description)
{
    changed(self);
    if (self->undo_queue && !self->shutting_down)
        g_signal_emit(self, signals[QUEUE_EDITED], 0, description);
}

static void changed(GeezerController *self)
{
    if (self->shutting_down || self->activating || self->transitioning || self->changing_next) return;
    refresh_preparation(self);
    if (!self->shutting_down) g_signal_emit(self, signals[CHANGED], 0);
}

static void report(GeezerController *self, const gchar *message)
{
    if (!self->shutting_down) g_signal_emit(self, signals[ERROR_SIGNAL], 0, message);
}

static gchar *artist_key(const gchar *path)
{
    return path && g_str_has_prefix(path, "/artist/") ? geezer_service_favourite_path(path) : NULL;
}

static void remember_recent(GQueue *queue, gchar *owned, guint limit)
{
    g_queue_push_head(queue, owned);
    if (queue->length > limit) g_free(g_queue_pop_tail(queue));
}

static gboolean radio_track(GeezerController *self, const GeezerQueueItem *item)
{
    return self->config.queue_continuation && self->authenticated && self->account_id && item &&
        !g_strcmp0(((const QueueItem *)item)->account_id, self->account_id);
}

static void clear_heard(GeezerController *self)
{
    self->hearing_generation = 0;
    self->hearing_from_us = 0;
    g_queue_clear_full(&self->heard_artists, g_free);
    g_queue_clear_full(&self->recent_ids, g_free);
}

static void begin_heard(GeezerController *self, const GeezerListeningSnapshot *sample, gint64 from_us)
{
    self->hearing_generation = radio_track(self, geezer_controller_current(self)) ? sample->generation : 0;
    self->hearing_from_us = from_us;
}

/* The output meter, not the reporting preference, seek position or a prepared
 * ticket, determines what was heard. Consume a generation at most once. */
static void finish_heard(GeezerController *self, const GeezerListeningSnapshot *sample)
{
    if (!self->hearing_generation || self->hearing_generation != sample->generation) return;
    self->hearing_generation = 0;
    GeezerQueueItem *item = geezer_controller_current(self);
    gint64 heard = sample->listened_us - self->hearing_from_us;
    if (!radio_track(self, item) || !sample->started || heard <= 0 ||
        (heard < RADIO_HEARD_US && (!sample->completed || sample->seeks))) return;
    remember_recent(&self->recent_ids, g_strdup(item->source_track_id), RADIO_RECENT);
    if (g_strcmp0(item->track->id, item->source_track_id))
        remember_recent(&self->recent_ids, g_strdup(item->track->id), RADIO_RECENT);
    if (!((QueueItem *)item)->generated)
        remember_recent(&self->heard_artists, artist_key(item->track->artist_path), RADIO_ARTISTS);
}

static void listening_update(GeezerController *self)
{
    if (!self->listening || !self->player || self->shutting_down) return;
    GeezerListeningSnapshot snapshot;
    geezer_player_listening_snapshot(self->player, &snapshot);
    geezer_listening_update(self->listening, &snapshot);
}

static void listening_finish(GeezerController *self, gboolean skipped)
{
    if (!self->listening || !self->player) return;
    GeezerListeningSnapshot snapshot;
    geezer_player_listening_snapshot(self->player, &snapshot);
    /* A transport command can precede delivery of the engine's queued EOS.
     * Preserve its natural end even if selection/Stop finalizes it first. */
    finish_heard(self, &snapshot);
    geezer_listening_finish(self->listening, &snapshot, skipped && !snapshot.completed);
}

static void listening_changed(GeezerListening *listening, GeezerController *self)
{
    (void)listening;
    changed(self);
}

static void listening_warning(GeezerListening *listening, const gchar *message,
                               GeezerController *self)
{
    (void)listening;
    if (!self->shutting_down)
        g_signal_emit(self, signals[LISTENING_WARNING], 0, message);
}

static void sync_transition(GeezerController *self)
{
    if (self->player && !self->transitioning)
        geezer_player_sync_transition(self->player);
}

static guint successor_index(GeezerController *self, GeezerRepeat repeat)
{
    if (!self->active || self->cursor >= self->queue->len) return G_MAXUINT;
    if (repeat == GEEZER_REPEAT_TRACK) return self->cursor;
    if (self->cursor + 1 < self->queue->len) return self->cursor + 1;
    if (repeat == GEEZER_REPEAT_ALL && self->queue->len) return 0;
    return G_MAXUINT;
}

static guint64 successor_serial(GeezerController *self, GeezerRepeat repeat)
{
    guint index = successor_index(self, repeat);
    return index < self->queue->len ?
        ((GeezerQueueItem *)g_ptr_array_index(self->queue, index))->serial : 0;
}

/* This only releases controller state. A successful native promotion already
 * consumed the player's ticket and must not clear the newly audible source. */
static void reset_preparation(GeezerController *self)
{
    cancel(&self->next_cancel);
    ReadLane *lane = &self->reads[READ_PLAYBACK];
    if (lane->pending && lane->pending->kind == JOB_PREPARE)
        clear_pending_read(self, lane);
    g_clear_pointer(&self->next_track, geezer_track_free);
    self->next_token = self->next_parent = self->next_serial = self->next_from_serial = 0;
    self->next_resolving = self->next_failed = FALSE;
}

static void invalidate_preparation(GeezerController *self)
{
    if (self->changing_next) return;
    self->changing_next = TRUE;
    /* Reconcile a boundary which already won the race before dropping its
     * metadata. clear_next atomically withdraws the still-pending ticket. */
    if (self->player) geezer_player_clear_next(self->player);
    reset_preparation(self);
    self->changing_next = FALSE;
}

/* Album metadata is common on singles too; only the queue occurrence grants the exemption. */
static gboolean from_album(const GeezerQueueItem *item)
{
    return item->source_path && g_str_has_prefix(item->source_path, "/album/");
}

/* Resolve the source again, not a previous playback fallback. Only its ID
 * and missing-link defaults cross to the worker, never the queue occurrence. */
static GeezerTrack *resolve_input(const GeezerQueueItem *item)
{
    GeezerTrack *input = g_new0(GeezerTrack, 1);
    input->id = g_strdup(item->source_track_id);
    input->artist_path = g_strdup(item->track->artist_path);
    input->album_path = g_strdup(item->track->album_path);
    return input;
}

/* A transient profile failure can clear the active ID. Only the verified
 * queue occurrence, never the configured selection, can authorize retry. */
static Job *new_queue_job(GeezerController *self, JobKind kind, const GeezerQueueItem *item)
{
    gchar *owner = item ? ((const QueueItem *)item)->account_id : NULL;
    if (!owner || (self->account_id && strcmp(self->account_id, owner))) return NULL;
    Job *job = new_job(self, kind);
    if (!job->account_id) job->account_id = g_ref_string_acquire(owner);
    return job;
}

static void resolve_current(GeezerController *self, GeezerQueueItem *item, gboolean repeating)
{
    Job *job = new_queue_job(self, JOB_RESOLVE, item);
    if (!job) {
        self->active = FALSE;
        self->resume_serial = 0;
        report(self, "Connect the original account to play this queue entry.");
        return;
    }
    job->repeating = repeating;
    job->generation = self->resolve_generation;
    job->serial = item->serial;
    job->track = resolve_input(item);
    self->resolving = TRUE;
    submit(self, job, &self->resolve_cancel);
}

static void refresh_preparation(GeezerController *self)
{
    if (self->changing_next || self->transitioning || !self->player) return;
    GeezerQueueItem *current = geezer_controller_current(self);
    guint index = successor_index(self, self->repeat);
    guint64 serial = index < self->queue->len ?
        ((GeezerQueueItem *)g_ptr_array_index(self->queue, index))->serial : 0;
    GeezerListeningSnapshot snapshot;
    geezer_player_listening_snapshot(self->player, &snapshot);
    gboolean eligible = !self->shutting_down && self->active && !self->paused &&
        !self->resolving && !self->waiting_next && current && serial &&
        geezer_player_get_state(self->player) != GEEZER_PLAYER_STOPPED;
    if (self->next_token) {
        if (eligible && self->next_serial == serial && self->next_from_serial == current->serial &&
            self->next_parent == snapshot.generation) return;
        invalidate_preparation(self);
        /* A native boundary may have been delivered by invalidation. Compute
         * eligibility again from the now-current occurrence and queue. */
        refresh_preparation(self);
        return;
    }
    if (!eligible || geezer_player_get_loading(self->player)) return;
    gint64 duration = geezer_player_get_duration(self->player);
    if (duration <= 0) duration = current->track->duration_us;
    gint64 position = geezer_player_get_position(self->player);
    if (duration > 0 && position >= 0 && duration - MIN(position, duration) > PREPARE_LEAD_US)
        return;

    GeezerQueueItem *item = g_ptr_array_index(self->queue, index);
    if (!++self->next_counter) ++self->next_counter;
    self->next_token = self->next_counter;
    self->next_parent = snapshot.generation;
    self->next_from_serial = current->serial;
    self->next_serial = item->serial;

    if (!self->authenticated || (((QueueItem *)item)->account_id &&
        g_strcmp0(((QueueItem *)item)->account_id, self->account_id))) {
        self->next_failed = TRUE;
        return;
    }
    Job *job = new_job(self, JOB_PREPARE);
    job->generation = self->next_token;
    job->serial = self->next_serial;
    job->album_source = from_album(item);
    job->track = resolve_input(item);
    self->next_resolving = TRUE;
    submit(self, job, &self->next_cancel);
}

static void player_next_failed(GeezerPlayer *player, guint64 token, GeezerController *self)
{
    (void)player;
    if (self->next_token != token || self->shutting_down) return;
    self->next_failed = TRUE;
    self->next_resolving = FALSE;
    cancel(&self->next_cancel);
    g_clear_pointer(&self->next_track, geezer_track_free);
    /* Failure belongs to speculative preparation. The ordinary EOS path can
     * resolve the selected successor once it is actually requested. */
}

static void player_transition(GeezerPlayer *player,
    const GeezerPlayerTransition *transition, GeezerController *self)
{
    if (self->shutting_down || !self->active) return;
    guint index = G_MAXUINT;
    for (guint i = 0; i < self->queue->len; ++i)
        if (((GeezerQueueItem *)g_ptr_array_index(self->queue, i))->serial == self->next_serial) {
            index = i;
            break;
        }
    if (transition->token != self->next_token || !self->next_track ||
        transition->previous.generation != self->next_parent || index == G_MAXUINT) {
        /* A native transition is never allowed to invent its queue identity. */
        self->resume_serial = self->loaded_serial = 0;
        geezer_player_stop(player);
        geezer_listening_finish(self->listening, &transition->previous, FALSE);
        reset_preparation(self);
        self->active = FALSE;
        report(self, "Playback stopped because the prepared queue entry changed.");
        changed(self);
        return;
    }
    guint64 account = self->account_generation, selection = self->resolve_generation;
    GeezerQueueItem *prior = geezer_controller_current(self);
    gboolean same_entry = prior && prior->serial == self->next_serial;
    GeezerQueueItem *item = queue_item_ref(g_ptr_array_index(self->queue, index));
    GeezerTrack *track = g_steal_pointer(&self->next_track);
    self->transitioning = TRUE;
    reset_preparation(self);
    finish_heard(self, &transition->previous);
    geezer_listening_finish(self->listening, &transition->previous, FALSE);
    if (self->shutting_down || !self->active || account != self->account_generation ||
        selection != self->resolve_generation) {
        self->transitioning = FALSE;
        geezer_track_free(track);
        queue_item_free(item);
        changed(self);
        return;
    }
    invalidate_undo(self);
    geezer_track_free(item->track);
    item->track = track;
    self->cursor = index;
    self->loaded_serial = item->serial;
    self->loaded_generation = transition->current.generation;
    self->resume_serial = 0;
    ++self->queue_revision;
    self->resolving = FALSE;
    self->waiting_next = EOS_NONE;
    begin_heard(self, &transition->current, 0);
    geezer_listening_begin(self->listening, item->track, transition->current.generation,
        item->source_path && dynamic_collection(item->source_path), self->shuffled);
    geezer_listening_update(self->listening, &transition->current);
    self->transitioning = FALSE;
    guint64 serial = item->serial;
    queue_item_free(item);
    changed(self);
    /* A same-entry repeat retains its MPRIS track path/metadata. Explicitly
     * announce the position discontinuity without counting a user seek. */
    GeezerQueueItem *current = geezer_controller_current(self);
    if (same_entry && !self->shutting_down && self->active && current &&
        current->serial == serial && self->account_generation == account &&
        self->resolve_generation == selection)
        g_signal_emit(self, signals[SEEKED], 0, (gint64)0);
}

static void player_changed(GeezerPlayer *player, GeezerController *self)
{
    sync_transition(self);
    GeezerQueueItem *item = geezer_controller_current(self);
    if (item && item->serial == self->loaded_serial && self->active && !self->resolving &&
        !geezer_player_get_loading(player) && geezer_player_get_state(player) != GEEZER_PLAYER_STOPPED) {
        self->resume_serial = 0;
        gint64 duration = geezer_player_get_duration(player);
        if (duration > 0) ((QueueItem *)item)->measured_duration = duration;
    }
    listening_update(self);
    changed(self);
}

static void player_error(GeezerPlayer *player, const gchar *message, GeezerController *self)
{
    /* Stop can leave a queued notification until the next player load. */
    if (self->preloaded) { expire_preload(self); return; }
    if (self->shutting_down || self->resolving || !self->loaded_serial) return;
    gboolean terminal = geezer_player_get_state(player) == GEEZER_PLAYER_STOPPED;
    GeezerListeningSnapshot final;
    if (terminal) {
        geezer_player_listening_snapshot(player, &final);
        /* A queued seek rejection may arrive after natural stop. Leave that
         * completed listen and queue advancement to the pending EOS. */
        terminal = !final.completed;
    }
    if (terminal) {
        finish_heard(self, &final);
        if (self->refilling) cancel_collections(self);
        self->resume_serial = self->loaded_serial = 0;
        self->active = self->resolving = FALSE;
    }
    /* Finishing the listen can emit changed and trigger a windowless Quit.
     * Deliver the error first; an error handler may itself replay or quit,
     * so finalize only the failed generation, not a new player's snapshot. */
    report(self, message);
    if (terminal) geezer_listening_finish(self->listening, &final, TRUE);
    changed(self);
}

static void player_seeked(GeezerPlayer *player, gint64 position, GeezerController *self)
{
    (void)player;
    if (self->shutting_down || !self->loaded_serial) return;
    g_signal_emit(self, signals[SEEKED], 0, position);
}

static gboolean can_continue(GeezerController *self)
{
    return self->active && !self->tail_suppressed && radio_track(self, geezer_controller_current(self));
}

static gboolean generated_next(GeezerController *self)
{
    guint first = self->cursor + 1; /* G_MAXUINT means the whole queue is upcoming. */
    return first < self->queue->len && ((QueueItem *)self->queue->pdata[first])->generated;
}

static gboolean start_refill(GeezerController *self)
{
    GeezerQueueItem *last = geezer_controller_current(self);
    if (!can_continue(self)) return FALSE;
    if (!self->radio_artist && self->queue->len == 1 && !((QueueItem *)last)->generated)
        self->radio_artist = artist_key(last->track->artist_path);
    if (!self->radio_artist) {
        const gchar *winner = NULL;
        guint best = 0;
        for (GList *a = self->heard_artists.head; a; a = a->next) {
            if (!a->data) continue;
            guint votes = 0;
            for (GList *b = self->heard_artists.head; b; b = b->next) votes += !g_strcmp0(a->data, b->data);
            if (votes > best) { best = votes; winner = a->data; }
        }
        self->radio_artist = g_strdup(winner);
    }
    if (!self->radio_artist) return FALSE;
    Job *job = new_job(self, JOB_COLLECT);
    job->append = TRUE;
    job->path = g_strconcat(self->radio_artist, "/radio", NULL);
    job->excluded = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    for (GList *id = self->recent_ids.head; id; id = id->next)
        g_hash_table_add(job->excluded, g_strdup(id->data));
    g_hash_table_add(job->excluded, g_strdup(last->source_track_id));
    g_hash_table_add(job->excluded, g_strdup(last->track->id));
    self->refilling = TRUE;
    self->waiting_next = EOS_NO_REFILL;
    start_collect(self, job); /* Keep active through dispatch, resolution and the next load. */
    return TRUE;
}

static void advance_after_eos(GeezerController *self, PendingEos reason)
{
    if (self->shutting_down || !self->active || self->resolving) return;
    gboolean pending = self->collecting || !g_queue_is_empty(&self->pending_appends);
    guint next = successor_index(self, self->repeat);
    if (next < self->queue->len && !(pending && next > self->cursor && generated_next(self)))
        select_index_at(self, next, TRUE, self->paused, 0, next == self->cursor);
    else if (pending) {
        self->waiting_next = reason;
        changed(self);
    }
    else if (self->flow_path) {
        self->active = FALSE; /* EOS is final if the next batch is entirely denied. */
        replace_path(self, self->flow_path, REPLACE_FLOW_EOS, TRUE, self->paused);
    } else if (reason != EOS_NATURAL || !start_refill(self)) {
        self->active = FALSE;
        geezer_player_stop(self->player);
        changed(self);
    }
}

static void player_eos(GeezerPlayer *player, GeezerController *self)
{
    (void)player;
    sync_transition(self);
    if (self->shutting_down || !self->active || self->resolving || !self->loaded_serial) return;
    guint64 generation = self->resolve_generation;
    self->resume_serial = self->loaded_serial = 0;
    invalidate_preparation(self);
    listening_finish(self, FALSE);
    if (generation != self->resolve_generation || self->shutting_down) return;
    invalidate_undo(self);
    advance_after_eos(self, EOS_NATURAL);
}

static void geezer_controller_dispose(GObject *object)
{
    GeezerController *self = GEEZER_CONTROLLER(object);
    geezer_controller_shutdown(self);
    if (self->player) g_signal_handlers_disconnect_by_data(self->player, self);
    if (self->listening) g_signal_handlers_disconnect_by_data(self->listening, self);
    g_clear_object(&self->listening);
    g_clear_object(&self->player);
    G_OBJECT_CLASS(geezer_controller_parent_class)->dispose(object);
}

static void geezer_controller_finalize(GObject *object)
{
    GeezerController *self = GEEZER_CONTROLLER(object);
    geezer_config_clear(&self->config);
    g_free(self->flow_path);
    g_free(self->radio_artist);
    clear_heard(self);
    reset_preparation(self);
    invalidate_undo(self);
    g_ptr_array_unref(self->queue);
    clear_listing(self);
    geezer_listing_clear(&self->suggestions);
    g_free(self->suggestion_query);
    g_free(self->suggestion_error);
    g_free(self->path);
    g_free(self->listing_title);
    g_queue_clear(&self->title_order);
    g_hash_table_unref(self->known_titles);
    g_hash_table_unref(self->favourites);
    g_hash_table_unref(self->favourite_pending);
    g_hash_table_unref(self->favourite_unknown);
    g_free(self->favourites_error);
    g_free(self->account_name);
    g_clear_pointer(&self->account_id, g_ref_string_release);
    g_free(self->account_art_uri);
    G_OBJECT_CLASS(geezer_controller_parent_class)->finalize(object);
}

static void geezer_controller_class_init(GeezerControllerClass *klass)
{
    GObjectClass *object = G_OBJECT_CLASS(klass);
    object->dispose = geezer_controller_dispose;
    object->finalize = geezer_controller_finalize;
    const gchar *names[] = {"changed", "listing-changed", "account-changed", "releases-changed",
        "suggestions-changed", "favourites-changed", "favourites-refreshed", "config-changed", "playlists-changed", "profile-privacy-changed",
        "artist-pane-changed", "home-discovery-changed", "home-albums-changed"};
    for (guint i = 0; i < G_N_ELEMENTS(names); i++)
        signals[i] = g_signal_new(names[i], G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
                                 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
    signals[TRACK_CREDITS] = g_signal_new("track-credits", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 2, G_TYPE_STRING, G_TYPE_STRING);
    signals[PLAYLISTS_ERROR] = g_signal_new("playlists-error", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
    signals[PLAYLIST_TRACK_EDITED] = g_signal_new("playlist-track-edited", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 2, G_TYPE_STRING, G_TYPE_BOOLEAN);
    signals[PLAYLIST_MANAGED] = g_signal_new("playlist-managed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 2, G_TYPE_STRING, G_TYPE_INT);
    signals[PLAYLIST_ERROR] = g_signal_new("playlist-error", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
    signals[QUEUE_EDITED] = g_signal_new("queue-edited", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
                                        0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
    signals[QUEUE_BATCH_FINISHED] = g_signal_new("queue-batch-finished", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 2, G_TYPE_UINT64, G_TYPE_BOOLEAN);
    signals[ERROR_SIGNAL] = g_signal_new("error", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
                                         0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
    signals[SEEKED] = g_signal_new("seeked", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
                                  0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_INT64);
    signals[LISTENING_WARNING] = g_signal_new("listening-warning", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
                                  0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
}

static void geezer_controller_init(GeezerController *self)
{
    self->queue = g_ptr_array_new_with_free_func(queue_item_free);
    self->known_titles = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    self->favourites = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    self->favourite_pending = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    self->favourite_unknown = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    self->cursor = G_MAXUINT;
    self->playlist_sort = GEEZER_CATALOGUE_SORT_ADDED;
    self->path = g_strdup("/");
}

GeezerController *geezer_controller_new(const GeezerConfig *config, gboolean silent, GError **error)
{
    GeezerController *self = g_object_new(GEEZER_TYPE_CONTROLLER, NULL);
    copy_config(&self->config, config);
    self->player = geezer_player_new(silent, error);
    if (!self->player) { g_object_unref(self); return NULL; }
    geezer_player_set_equaliser(self->player, &config->equaliser);
    geezer_player_set_normalise_volume(self->player, config->normalise_volume);
    self->listening = geezer_listening_new();
    /* A windowless changed/error handler can release the application owner.
     * Keep the controller alive for each complete player/listening callback. */
    g_signal_connect_object(self->listening, "changed", G_CALLBACK(listening_changed), self, 0);
    g_signal_connect_object(self->listening, "warning", G_CALLBACK(listening_warning), self, 0);
    g_signal_connect_object(self->player, "changed", G_CALLBACK(player_changed), self, 0);
    g_signal_connect_object(self->player, "error", G_CALLBACK(player_error), self, 0);
    g_signal_connect_object(self->player, "seeked", G_CALLBACK(player_seeked), self, 0);
    g_signal_connect_object(self->player, "end-of-stream", G_CALLBACK(player_eos), self, 0);
    g_signal_connect_object(self->player, "transition", G_CALLBACK(player_transition), self, 0);
    g_signal_connect_object(self->player, "next-failed", G_CALLBACK(player_next_failed), self, 0);
    return self;
}

static const gchar *restore_notice_text(gboolean releases)
{
    return releases ?
        "Some discography pages could not be restored. Use Retry to continue." :
        "Some pages could not be restored. Use Retry to continue.";
}

static void append_notice(GeezerListing *listing, const gchar *message)
{
    gchar *notice = listing->notice ? g_strconcat(listing->notice, " ", message, NULL) : g_strdup(message);
    g_free(listing->notice);
    listing->notice = notice;
}

static void clear_restore_notice(GeezerListing *listing)
{
    const gchar *message = restore_notice_text(FALSE);
    if (!listing->notice || !g_str_has_suffix(listing->notice, message)) return;
    gsize length = strlen(listing->notice) - strlen(message);
    if (length && listing->notice[length - 1] == ' ') --length;
    if (length) listing->notice[length] = '\0';
    else g_clear_pointer(&listing->notice, g_free);
}

/* A release retry or new order discards its own notice, not an independent
 * failure of the artist's header or top tracks. The service owns the wording
 * of its scan-limit notice; the row count need not equal the raw scan limit. */
static void clear_release_notice(GeezerController *self)
{
    if (!self->artist_notice_length) g_clear_pointer(&self->listing.notice, g_free);
    else self->listing.notice[self->artist_notice_length] = '\0';
}

static void move_entries(GeezerEntry **entries, gsize *length, GeezerListing *page)
{
    *entries = g_realloc_n(*entries, *length + page->length, sizeof **entries);
    if (page->length)
        memcpy(*entries + *length, page->entries, page->length * sizeof **entries);
    *length += page->length;
    g_free(page->entries);
    page->entries = NULL;
    page->length = 0;
}

static void append_release_page(GeezerListing *artist, GeezerListing *page)
{
    /* Other can consume an entire wire page of already-categorized albums.
     * Advance its cursor even when there is nothing to append. */
    if (page->length) move_entries(&artist->releases, &artist->releases_length, page);
    g_free(artist->release_cursor);
    artist->release_cursor = g_steal_pointer(&page->release_cursor);
    artist->releases_has_more = page->has_more;
    artist->releases_failed = FALSE;
    if (page->notice) append_notice(artist, page->notice);
}

static gint library_kind(const gchar *path)
{
    if (!g_strcmp0(path, "/loved")) return 0;
    if (!g_strcmp0(path, "/albums")) return 1;
    if (!g_strcmp0(path, "/artists")) return 2;
    return -1;
}

static gint favourite_kind(const gchar *path)
{
    if (g_str_has_prefix(path, "/track/")) return 0;
    if (g_str_has_prefix(path, "/album/")) return 1;
    if (g_str_has_prefix(path, "/artist/")) return 2;
    return -1;
}

static void invalidate_library(GeezerController *self, gint kind)
{
    if (kind < 0) return;
    ++self->library_epoch[kind];
    if (library_kind(self->path) == kind) {
        self->listing.edited = TRUE;
        if (self->find_pages) cancel_continuation(self);
    }
}

/* Membership population is not an edit. Later reconciliation only dirties
 * the affected library, keeping ordinary /loved playback for unchanged reads
 * and edits to albums/artists. No second membership snapshot is retained. */
static void reconcile_library(GeezerController *self, GHashTable *snapshot)
{
    if (!self->favourites_ready) return;
    gboolean affected[3] = {FALSE};
    GHashTable *sets[] = {self->favourites, snapshot};
    for (guint i = 0; i < G_N_ELEMENTS(sets); ++i) {
        GHashTableIter iter;
        gpointer path;
        g_hash_table_iter_init(&iter, sets[i]);
        while (g_hash_table_iter_next(&iter, &path, NULL)) {
            gint kind = favourite_kind(path);
            if (kind >= 0 && !g_hash_table_contains(sets[1 - i], path)) affected[kind] = TRUE;
        }
    }
    for (guint i = 0; i < G_N_ELEMENTS(affected); ++i)
        if (affected[i]) invalidate_library(self, (gint)i);
}

static gsize browse_page_size(const gchar *path)
{
    /* Recents is one bounded provider snapshot, without a continuation. */
    return g_str_equal(path, "/recents") ? GEEZER_RECENTS_MAX_ITEMS : 50;
}

/* Partial profile reads use remote offsets. Reject the whole continuation if
 * it overlaps any retained page: trimming duplicates would invent an offset. */
static void append_browse_page(GeezerListing *listing, GeezerListing *page, const gchar *path, gboolean find)
{
    gboolean saved = library_kind(path) > 0;
    gsize retained = geezer_listing_retained(listing);
    /* Retain a known song total across replies that omit it. An explicit
     * continuation, unlike a speculative read after a full page, owes rows. */
    if (listing->song_extent_known) {
        gint64 total = listing->song_total, after = retained + page->page_length;
        if (!page->length || (total > 0 && (after > total ||
            (page->song_total > 0 && page->song_total != total) ||
            (page->song_extent_known && page->has_more != (after < total))))) {
            listing->has_more = FALSE;
            listing->saved_partial = TRUE;
            append_notice(listing, "Deezer returned inconsistent track pages. Refresh to reload the list.");
            return;
        }
        if (total > 0) {
            page->song_total = total;
            page->song_extent_known = TRUE;
            page->has_more = after < total;
        }
    }
    /* Compare whole consecutive responses, never an arbitrary suffix. A
     * matching start distinguishes even an identical block of occurrences. */
    gboolean search = g_str_has_prefix(path, "/search/");
    gboolean songs = !strcmp(path, "/loved") || g_str_has_prefix(path, "/playlist/");
    if (!page->page_positioned && page->length && page->length == listing->page_length &&
        page->length == page->page_length && page->length <= retained &&
        ((search && page->has_more) || (songs && page->length == browse_page_size(path)))) {
        gsize i = 0;
        while (i < page->length && !g_strcmp0(page->entries[i].path, listing->entries[retained - page->length + i].path)) ++i;
        if (i == page->length) {
            listing->has_more = FALSE;
            listing->saved_partial = TRUE;
            append_notice(listing, search ? "Deezer repeated a search page. Only earlier results are available." :
                "Deezer repeated a track page. Refresh to reload the list.");
            return;
        }
    }
    listing->saved_partial = page->saved_partial;
    if (saved && page->length) {
        g_autoptr(GHashTable) incoming = g_hash_table_new(g_str_hash, g_str_equal);
        for (gsize i = 0; i < page->length; ++i) {
            const gchar *id = strrchr(page->entries[i].path, '/') + 1;
            g_hash_table_add(incoming, (gpointer)(id + strspn(id, "0")));
        }
        for (gsize i = 0; i < retained; ++i) {
            const gchar *id = strrchr(listing->entries[i].path, '/') + 1;
            if (g_hash_table_contains(incoming, id + strspn(id, "0"))) {
                listing->saved_more = FALSE;
                listing->has_more = retained > listing->length;
                listing->saved_partial = TRUE;
                append_notice(listing, "Deezer repeated an earlier page. Refresh to reload this library.");
                return;
            }
        }
    }
    listing->page_length = page->page_length;
    listing->page_positioned = page->page_positioned;
    listing->song_total = page->song_total;
    listing->song_extent_known = page->song_extent_known;
    listing->has_more = page->has_more;
    if (saved && find) {
        listing->saved_more = page->has_more;
        move_entries(&listing->entries, &retained, page);
        if (retained > listing->length) {
            listing->saved_total = retained;
            listing->has_more = TRUE;
        }
    } else move_entries(&listing->entries, &listing->length, page);
}

static gboolean restore_remaining_pages(GeezerService *service, Job *job,
                                        GCancellable *cancellable, GError **error)
{
    /* A fresh dynamic batch has no stable continuation to reconstruct. */
    if (dynamic_collection(job->path)) return TRUE;
    job->first_page_length = job->listing.length;
    while (job->listing.has_more && job->listing.length < job->restore_entries) {
        if (g_cancellable_set_error_if_cancelled(cancellable, error)) return FALSE;
        GeezerListing page = {0};
        gsize limit = MIN((gsize)50, job->restore_entries - job->listing.length);
        if (job->listing.saved_total) {
            page.length = MIN(limit, job->listing.saved_total - job->listing.length);
            page.entries = job->listing.entries + job->listing.length; /* Worker still owns the snapshot. */
            if (!strcmp(job->path, "/albums") && !geezer_service_enrich_albums(service, &page, FALSE, error)) return FALSE;
            job->listing.length += page.length;
            job->listing.has_more = job->listing.length < job->listing.saved_total;
            continue;
        }
        gboolean ok = geezer_service_browse_ordered(service, job->path, job->listing.length,
                                                    limit, job->release_order, FALSE, &page, error);
        if (!ok || (!page.length && page.has_more) || page.length > GEEZER_BROWSE_LIMIT - job->listing.length) {
            geezer_listing_clear(&page);
            if (g_cancellable_is_cancelled(cancellable) ||
                (error && g_error_matches(*error, G_IO_ERROR, G_IO_ERROR_CANCELLED))) return FALSE;
            g_clear_error(error);
            job->listing.more_failed = TRUE;
            append_notice(&job->listing, restore_notice_text(FALSE));
            break;
        }
        append_browse_page(&job->listing, &page, job->path, FALSE);
        geezer_listing_clear(&page);
    }
    gboolean use_full_pages = FALSE;
    while (job->listing.kind == GEEZER_ENTITY_ARTIST && !job->listing.releases_failed &&
           job->listing.releases_has_more && job->listing.releases_length < job->restore_releases) {
        if (g_cancellable_set_error_if_cancelled(cancellable, error)) return FALSE;
        GeezerListing page = {0};
        gsize limit = use_full_pages ? GEEZER_ARTIST_RELEASE_PAGE_SIZE :
            MIN(GEEZER_ARTIST_RELEASE_PAGE_SIZE, job->restore_releases - job->listing.releases_length);
        if (!geezer_service_artist_releases(service, job->path, job->listing.releases_length, limit,
                                           job->release_order, job->listing.release_cursor, &page, error)) {
            if (g_cancellable_is_cancelled(cancellable) ||
                (error && g_error_matches(*error, G_IO_ERROR, G_IO_ERROR_CANCELLED))) return FALSE;
            g_clear_error(error);
            job->listing.releases_failed = TRUE;
            append_notice(&job->listing, restore_notice_text(TRUE));
            break;
        }
        /* A raw page can publish fewer rows, especially in Other. Once this
         * happens, scan full pages even for one remaining visible release. */
        if (page.length < limit) use_full_pages = TRUE;
        append_release_page(&job->listing, &page);
        geezer_listing_clear(&page);
    }
    return !g_cancellable_set_error_if_cancelled(cancellable, error);
}

static void run_job(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
    (void)source;
    Job *job = data;
    GError *error = NULL;
    GeezerService *service = g_steal_pointer(&job->service);
    if (service && !geezer_service_rebind(service, job->config.arl, job->config.quality, job->account_id, cancellable))
        g_clear_pointer(&service, geezer_service_free);
    if (!service) service = geezer_service_new(job->config.arl, job->config.quality, job->account_id, cancellable);
#ifdef GEEZER_TESTING
    if (service && job->test_transport)
        geezer_service_test_set_transport(service, job->test_transport, job->test_data);
#endif
    gboolean ok = FALSE;
    switch (job->kind) {
    case JOB_AUTH:
        ok = geezer_service_authenticate(service, &job->name, &error);
        if (ok) {
            job->account_id = g_ref_string_new(geezer_service_account_id(service));
            job->account_art_uri = g_strdup(geezer_service_account_art_uri(service));
            job->quality_limits = geezer_service_quality_limits(service);
        }
        break;
    case JOB_PROFILE: {
        gboolean is_private;
        gint request = job->privacy == GEEZER_PROFILE_UNKNOWN ? -1 : job->privacy == GEEZER_PROFILE_PRIVATE;
        ok = geezer_service_profile_privacy(service, job->account_id, request, &is_private, &job->profile_editable, &error);
        if (ok) job->privacy = is_private ? GEEZER_PROFILE_PRIVATE : GEEZER_PROFILE_PUBLIC;
        break;
    }
    case JOB_ARTIST_PANE:
        if (job->pane == GEEZER_ARTIST_FEATURED)
            ok = geezer_service_artist_featured(service, job->path, job->release_order, job->release_cursor, &job->listing, &error);
        else if (job->pane == GEEZER_ARTIST_BIO) ok = geezer_service_artist_bio(service, job->path, &job->text, &error);
        else ok = geezer_service_similar_artists(service, job->path, job->offset, job->limit, &job->listing, &error);
        break;
    case JOB_CREDITS:
        ok = geezer_service_track_credits(service, job->path, &job->name, &job->text, &error);
        break;
    case JOB_HOME_ALBUMS:
        ok = geezer_service_enrich_albums(service, &job->listing, TRUE, &error);
        break;
    case JOB_HOME_DISCOVERY:
        ok = geezer_service_home_discovery(service, job->account_id, &job->listing, &error);
        break;
    case JOB_PLAYLISTS:
        ok = geezer_service_playlists_with_membership(service, job->account_id, &job->listing,
                                                     &job->playlist_membership_known, &error);
        break;
    case JOB_BROWSE: {
        if (job->saved_album_page) {
            ok = geezer_service_enrich_albums(service, &job->listing, FALSE, &error);
            break;
        }
        gboolean playlists = !strcmp(job->path, "/playlists");
        if (playlists) {
            if (!geezer_service_authenticate(service, NULL, &error)) break;
            if (!geezer_service_playlist_user_matches(service, job->account_id)) {
                g_set_error_literal(&error, G_IO_ERROR, G_IO_ERROR_FAILED, "Cannot verify the playlist account");
                break;
            }
        }
        /* These routes already return one list. /radio/ID is a fresh mix,
         * not another directory page. */
        gboolean snapshot = g_str_has_prefix(job->path, "/album/") || geezer_smart_path_valid(job->path) ||
            !strcmp(job->path, "/radio") ||
            !strcmp(job->path, "/genre") || g_str_has_prefix(job->path, "/genre/") ||
            (g_str_has_prefix(job->path, "/artist/") && g_str_has_suffix(job->path, "/top"));
        gsize limit = snapshot || playlists ? GEEZER_BROWSE_LIMIT : browse_page_size(job->path);
        ok = geezer_service_browse_ordered(service, job->path, job->offset,
            MIN(limit, GEEZER_BROWSE_LIMIT - job->offset), job->release_order, job->find_entries, &job->listing, &error);
        if (ok && playlists) {
            /* The wide read always starts at zero. Keep its one bounded
             * allocation with this visit, never in the account picker. */
            job->listing.buffered = job->listing.length;
            job->listing.length = MIN(job->listing.length, job->restore_entries);
            job->listing.has_more = job->listing.length < job->listing.buffered;
        } else if (ok && job->listing.buffered) {
            /* A complete first song overdelivery is already a snapshot.
             * GTK owns its ordinary depth, as for an opened album. */
            job->listing.length = job->listing.buffered;
            job->listing.buffered = 0;
            job->listing.has_more = job->listing.saved_partial;
            snapshot = TRUE;
        }
        job->listing.local_snapshot = snapshot;
        if (ok && job->listing.kind == GEEZER_ENTITY_ARTIST && job->listing.notice)
            job->artist_notice_length = strlen(job->listing.notice);
        if (ok && job->restore && !playlists) ok = restore_remaining_pages(service, job, cancellable, &error);
        if (g_strcmp0(job->account_id, geezer_service_account_id(service))) {
            job->listing.playlist_owned = job->listing.playlist_foreign = FALSE;
            for (gsize i = 0; i < job->listing.length; ++i) job->listing.entries[i].playlist_followable = FALSE;
        }
        break;
    }
    case JOB_SUGGEST:
        ok = geezer_service_browse(service, job->path, 0,
            job->suggestion_filter == GEEZER_SEARCH_ALL ? 2 : 8, &job->listing, &error);
        break;
    case JOB_RELEASES:
        ok = geezer_service_artist_releases(service, job->path, job->offset,
            GEEZER_ARTIST_RELEASE_PAGE_SIZE,
            job->release_order, job->release_cursor, &job->listing, &error);
        break;
    case JOB_COLLECT:
        /* Generated mixes, Recents and edited library row playback capture the visible batch.
         * Fetching it again could change the selected occurrence mid-click. */
        ok = collect_paths(service, job, cancellable, &error);
        break;
    case JOB_RESOLVE: case JOB_PREPARE:
        ok = geezer_service_resolve(service, job->track, &job->key, &error);
        break;
    }
    if (ok && (job->kind == JOB_BROWSE || job->kind == JOB_RELEASES || job->kind == JOB_SUGGEST ||
               job->kind == JOB_HOME_DISCOVERY || job->kind == JOB_CREDITS) &&
        geezer_service_rebind(service, job->config.arl, job->config.quality, job->account_id, NULL))
        job->service = service;
    else geezer_service_free(service);
    if (ok) g_task_return_boolean(task, TRUE);
    else g_task_return_error(task, error ? error : g_error_new_literal(G_IO_ERROR, G_IO_ERROR_FAILED,
                                                                      "The service request failed."));
}

static gboolean current_job(GeezerController *self, const Job *job)
{
    if (self->shutting_down || job->account_generation != self->account_generation) return FALSE;
    switch (job->kind) {
    case JOB_AUTH: return job->generation == self->auth_generation;
    case JOB_ARTIST_PANE:
        return job->cancel == self->artist_reads[job->pane].cancel && (job->pane != GEEZER_ARTIST_FEATURED ||
            (job->release_order == self->listing.release_order && !g_strcmp0(job->release_cursor, self->featured.release_cursor)));
    case JOB_PLAYLISTS: return job->cancel == self->playlists_cancel;
    case JOB_PROFILE: return job->cancel == self->profile_cancel;
    case JOB_CREDITS: return job->cancel == self->credits_cancel;
    case JOB_HOME_ALBUMS: return job->cancel == self->home_albums_cancel && job->generation == self->browse_generation;
    case JOB_HOME_DISCOVERY: return job->generation == self->browse_generation;
    case JOB_BROWSE:
        if (job->find_entries) return job->generation == self->continuation_generation &&
            job->offset == geezer_listing_retained(&self->listing) && !g_strcmp0(job->path, self->path);
        return job->generation == self->browse_generation;
    case JOB_SUGGEST: return job->generation == self->suggestion_generation;
    case JOB_RELEASES:
        return job->generation == self->continuation_generation &&
            self->listing.kind == GEEZER_ENTITY_ARTIST &&
            g_strcmp0(job->path, self->path) == 0 &&
            job->release_order == self->listing.release_order &&
            job->offset == self->listing.releases_length &&
            g_strcmp0(job->release_cursor, self->listing.release_cursor) == 0;
    case JOB_COLLECT: return job->generation == self->queue_generation;
    case JOB_PREPARE:
        return job->generation == self->next_token && self->next_resolving &&
            job->serial == self->next_serial && self->active && !self->paused;
    case JOB_RESOLVE: {
        GeezerQueueItem *item = geezer_controller_current(self);
        return job->generation == self->resolve_generation && item && item->serial == job->serial;
    }
    }
    return FALSE;
}

static void order_future(GeezerController *self)
{
    guint first = self->cursor < self->queue->len ? self->cursor + 1 : 0;
    if (self->queue->len <= first + 1) return;
    if (!self->shuffled) {
        qsort(self->queue->pdata + first, self->queue->len - first, sizeof(gpointer), by_serial);
        return;
    }
    for (guint i = self->queue->len; i > first + 1; --i) {
        guint j = (guint)g_random_int_range((gint)first, (gint)i);
        gpointer tmp = self->queue->pdata[i - 1];
        self->queue->pdata[i - 1] = self->queue->pdata[j];
        self->queue->pdata[j] = tmp;
    }
}

static const gchar *entry_track_id(const gchar *path)
{
    if (!path || !g_str_has_prefix(path, "/track/") || !path[7]) return NULL;
    for (const gchar *p = path + 7; *p; ++p)
        if (!g_ascii_isdigit(*p)) return NULL;
    return path + 7;
}

gchar *geezer_controller_collection_path(const gchar *path)
{
    if (!path) return NULL;
    const gchar *local = NULL;
    if (g_str_has_prefix(path, "https://www.deezer.com/")) local = path + 22;
    else if (g_str_has_prefix(path, "https://deezer.com/")) local = path + 18;
    if (local && strlen(local) >= 4 && local[3] == '/' &&
        g_ascii_isalpha(local[1]) && g_ascii_isalpha(local[2])) local += 3;
    gchar *result = local ? g_strndup(local, strcspn(local, "?#")) : g_strdup(path);
    gchar *id = g_str_has_prefix(result, "/album/") ? result + 7 :
                g_str_has_prefix(result, "/playlist/") ? result + 10 : NULL;
    if (id) {
        gchar *end = id + strspn(id, "0123456789");
        if (end != id && !strcmp(end, "/")) *end = '\0';
    }
    return result;
}

static void remember_title(GeezerController *self, const gchar *path, const gchar *title)
{
    if (!path || entry_track_id(path) || !title || !*title) return;
    if (!g_hash_table_contains(self->known_titles, path)) {
        if (g_queue_get_length(&self->title_order) == 256)
            g_hash_table_remove(self->known_titles, g_queue_pop_head(&self->title_order));
        gchar *key = g_strdup(path);
        g_queue_push_tail(&self->title_order, key);
        g_hash_table_insert(self->known_titles, key, g_strdup(title));
    } else {
        /* insert preserves the existing key referenced by title_order. */
        g_hash_table_insert(self->known_titles, g_strdup(path), g_strdup(title));
    }
}

static void remember_titles(GeezerController *self, const GeezerListing *listing)
{
    /* Track pages may contain thousands of rows. Keep a small collection
     * title cache instead of retaining catalogue pages or growing forever. */
    for (gsize i = 0; i < listing->length; ++i) {
        const GeezerEntry *entry = &listing->entries[i];
        remember_title(self, entry->path, entry->title);
    }
    for (gsize i = 0; i < listing->releases_length; ++i)
        remember_title(self, listing->releases[i].path, listing->releases[i].title);
}

static gchar *source_title_hint(GeezerController *self, const gchar *path)
{
    if (g_str_equal(path, self->path) && self->listing_title)
        return g_strdup(self->listing_title);
    if (g_str_equal(path, "/recents")) return g_strdup("Recents");
    if (g_str_has_prefix(path, "/flow/") || geezer_smart_path_valid(path)) {
        for (gsize i = 0; i < self->home_discovery.length; ++i) {
            const GeezerEntry *choice = &self->home_discovery.entries[i];
            if (g_str_equal(path, choice->path)) return choice->kind == GEEZER_ENTITY_PLAYLIST ?
                g_strdup(choice->title) : g_strdup_printf("Flow — %s", choice->title);
        }
        if (!g_strcmp0(path, geezer_controller_source_path(self))) return g_strdup(geezer_controller_source_title(self));
    }
    if (g_str_has_prefix(path, "/artist/")) {
        const gchar *action = strrchr(path, '/');
        if (action > path + 7) {
            gchar *artist_path = g_strndup(path, (gsize)(action - path));
            /* A long discography can evict its artist from the small title
             * cache. The current page's owned header remains authoritative. */
            const gchar *artist = g_strcmp0(self->path, artist_path) == 0 ? self->listing_title : NULL;
            if (!artist) artist = g_hash_table_lookup(self->known_titles, artist_path);
            const gchar *section = g_str_equal(action, "/top") ? "Top tracks" :
                g_str_equal(action, "/radio") ? "Artist radio" :
                g_str_equal(action, "/related") ? "Related artists" : NULL;
            gchar *title = section ? (artist ? g_strdup_printf("%s — %s", artist, section) : g_strdup(section)) : NULL;
            g_free(artist_path);
            if (title) return title;
        }
    }
    return g_strdup(g_hash_table_lookup(self->known_titles, path));
}

/* Capture the visible album credit when Play is requested: a later browse is
 * unrelated. A track's album_path is not evidence of the album's lead artist. */
static gchar *album_artist_hint(GeezerController *self, const gchar *path)
{
    if (!g_str_has_prefix(path, "/album/")) return NULL;
    const GeezerListing *listing = &self->listing;
    const gchar *artist = NULL;
    if (listing->kind == GEEZER_ENTITY_ALBUM && !g_strcmp0(path, self->path)) {
        if (!listing->n_album_artists) artist = listing->artist_path;
        for (gsize i = 0; i < listing->n_album_artists; ++i) {
            const GeezerArtistCredit *credit = &listing->album_artists[i];
            if (credit->role == 5) continue; /* Featured, not another lead. */
            if (credit->role != 0 || artist || !credit->path) return NULL;
            artist = credit->path;
        }
    } else {
        const GeezerEntry *sections[] = {listing->entries, listing->releases};
        const gsize lengths[] = {listing->length, listing->releases_length};
        for (guint k = 0; k < G_N_ELEMENTS(sections); ++k)
            for (gsize i = 0; i < lengths[k]; ++i) {
                const GeezerEntry *entry = &sections[k][i];
                if (entry->kind == GEEZER_ENTITY_ALBUM && !g_strcmp0(path, entry->path) &&
                    entry->release_kind != GEEZER_RELEASE_COMPILATION && entry->release_kind != GEEZER_RELEASE_BUNDLE)
                    artist = entry->artist_path;
            }
    }
    /* Deezer's Various Artists credit isn't a single-artist seed. */
    gchar *key = artist_key(artist);
    if (!g_strcmp0(key, "/artist/5080")) g_clear_pointer(&key, g_free);
    return key;
}

static gchar *collection_title(const gchar *path, const gchar *hint, const GeezerTrack *first)
{
    if (hint && *hint) return g_strdup(hint);
    if (geezer_flow_path_valid(path)) return g_strdup("Flow");
    if (geezer_track_mix_path_valid(path))
        return first && first->title && *first->title ? g_strdup_printf("Track Mix — %s", first->title) : g_strdup("Track Mix");
    if (g_str_equal(path, "/loved")) return g_strdup("Favourite tracks");
    if (g_str_equal(path, "/recents")) return g_strdup("Recents");
    if (g_str_has_prefix(path, "/search/")) return g_strdup("Search results");
    if (g_str_has_prefix(path, "/album/")) {
        if (first && first->album && *first->album) return g_strdup(first->album);
        return g_strdup_printf("Album %s", path + 7);
    }
    if (g_str_has_prefix(path, "/playlist/"))
        return g_strdup_printf("Playlist %s", path + 10);
    if (entry_track_id(path))
        return g_strdup(first && first->title && *first->title ? first->title : "Selected track");
    if (g_str_has_prefix(path, "/artist/") && g_str_has_suffix(path, "/top"))
        return g_strdup("Artist top tracks");
    if (g_str_has_prefix(path, "/artist/") && g_str_has_suffix(path, "/radio"))
        return g_strdup("Artist radio");
    if (g_str_has_prefix(path, "/radio/"))
        return g_strdup_printf("Radio %s", path + 7);
    return g_strdup("Selected collection");
}

static GPtrArray *collect_group(GeezerService *service, Job *job, guint first, guint *span, GError **error)
{
    *span = 1;
    if (job->tracks) return g_steal_pointer(&job->tracks);
    if (!job->paths) return geezer_service_collect(service, job->path, error);
    const gchar *ids[GEEZER_TRACK_BATCH_SIZE];
    guint n = 0;
    while (n < G_N_ELEMENTS(ids) && first + n < job->paths->len) {
        const gchar *id = entry_track_id(job->paths->pdata[first + n]);
        if (!geezer_canonical_id_valid(id)) break;
        ids[n++] = id;
    }
    if (!n || job->paths->len == 1) return geezer_service_collect(service, job->paths->pdata[first], error);
    *span = n;
    return geezer_service_collect_tracks(service, ids, n, error);
}

static gboolean collect_paths(GeezerService *service, Job *job,
                               GCancellable *cancellable, GError **error)
{
    /* Verify the session before using its artist for an anonymous radio GET. */
    if (job->excluded && !geezer_service_authenticate(service, NULL, error)) return FALSE;
    job->items = g_ptr_array_new_with_free_func(queue_item_free);
    g_autoptr(GPtrArray) batch = NULL;
    guint first = 0, span = 0;
    for (guint p = 0; p < (job->paths ? job->paths->len : 1); ++p) {
        if (g_cancellable_set_error_if_cancelled(cancellable, error)) return FALSE;
        const gchar *path = job->paths ? g_ptr_array_index(job->paths, p) : job->path;
        if (p == first + span) {
            g_clear_pointer(&batch, g_ptr_array_unref);
            first = p;
            batch = collect_group(service, job, first, &span, error);
            if (!batch) return FALSE;
        }
        /* A multi-path fetch has exactly one owned slot per path. A single
         * collection may contain any number of tracks, including none. */
        gpointer *tracks = span > 1 ? &batch->pdata[p - first] : batch->pdata;
        guint count = span > 1 ? 1 : batch->len;

        /* Validate the clicked occurrence against the unfiltered provider prefix,
         * then map it to a queue index as eligible rows are appended. */
        if (job->selection_prefix) {
            for (guint i = 0; i < job->selection_prefix->len; ++i) {
                GeezerTrack *track = i < count ? tracks[i] : NULL;
                if (!track || g_strcmp0(track->id, g_ptr_array_index(job->selection_prefix, i))) {
                    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                        "This collection changed since it was displayed. Refresh the view and select the track again.");
                    return FALSE;
                }
                if (i + 1 == job->selection_prefix->len && track->unavailable) return TRUE;
            }
        }
        gboolean listed = job->rows && entry_track_id(path);
        if (listed && (count != 1 || g_strcmp0(((GeezerTrack *)tracks[0])->id, entry_track_id(path)))) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "A selected track changed. Refresh the view and try again.");
            return FALSE;
        }
        const gchar *hint = job->paths && !listed ? job->titles->pdata[p] : job->source_title;
        g_autoptr(GRefString) source_path = g_ref_string_new(listed ? job->path : path);
        g_autofree gchar *title = collection_title(source_path, hint, count ? tracks[0] : NULL);
        g_autoptr(GRefString) source_title = g_ref_string_new(title);
        g_autoptr(GHashTable) occurrences = count > 1 ? g_hash_table_new(g_str_hash, g_str_equal) : NULL;
        for (guint i = 0; i < count; ++i) {
            if (job->excluded && g_hash_table_contains(job->excluded, ((GeezerTrack *)tracks[i])->id)) continue;
            GeezerQueueItem *item = queue_item_take_track(tracks, i, source_path, source_title, occurrences, job->account_id);
            if (!item) continue;
            if (job->excluded) {
                g_hash_table_add(job->excluded, g_strdup(item->source_track_id));
                ((QueueItem *)item)->generated = TRUE;
            }
            if (job->selection_prefix && i + 1 == job->selection_prefix->len) job->selected_index = job->items->len;
            if (listed) {
                item->source_position = job->rows[p].position;
                item->source_occurrence = job->rows[p].occurrence;
            }
            ((QueueItem *)item)->mix_generation = job->mix_generation;
            g_ptr_array_add(job->items, item);
            if (job->excluded && job->items->len == RADIO_BATCH) break;
            if (job->items->len > GEEZER_QUEUE_MAX_TRACKS) {
                g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NO_SPACE,
                                    "This selection exceeds the 100,000-track queue limit.");
                return FALSE;
            }
        }
    }
    return !g_cancellable_set_error_if_cancelled(cancellable, error);
}

/* Generated past rows are disposable on the next refill. A user edit or
 * disable withdraws only the generated future; even interleaved explicit
 * occurrences keep their serials, order and current playback identity. */
static void prune_generated(GeezerController *self, gboolean past)
{
    for (guint i = self->queue->len; i-- > 0;) {
        if (!past && i == self->cursor) break;
        if ((past && i >= self->cursor) || !((QueueItem *)self->queue->pdata[i])->generated) continue;
        g_ptr_array_remove_index(self->queue, i);
        if (past) --self->cursor;
        ++self->queue_revision;
    }
}

static void finish_refill(GeezerController *self, Job *job, gboolean ok)
{
    self->refilling = FALSE;
    self->waiting_next = EOS_NONE;
    if (ok && job->items->len) {
        prune_generated(self, TRUE);
        guint first = self->queue->len;
        guint count = MIN(job->items->len, GEEZER_QUEUE_MAX_TRACKS - first);
        if (count) {
            g_ptr_array_set_size(job->items, count);
            for (guint i = 0; i < count; ++i)
                ((GeezerQueueItem *)job->items->pdata[i])->serial = ++self->serial;
            g_ptr_array_extend_and_steal(self->queue, g_steal_pointer(&job->items));
            if (self->shuffled) order_future(self);
            ++self->queue_revision;
            select_index(self, first, TRUE, self->paused);
            return;
        }
    }
    advance_after_eos(self, EOS_NO_REFILL); /* Empty, fully excluded or failed: no retry. */
}

static gboolean batch_has_room(GeezerController *self, guint count)
{
    guint room = GEEZER_QUEUE_MAX_TRACKS - self->queue->len;
    for (guint i = self->cursor + 1; room < count && i < self->queue->len; ++i)
        room += ((QueueItem *)self->queue->pdata[i])->generated;
    if (room >= count) return TRUE;
    report(self, "The queue has reached its 100,000-track limit.");
    return FALSE;
}

static const gchar *commit_queue_paths(GeezerController *self, Job *job)
{
    sync_transition(self);
    if (!current_job(self, job)) return NULL;
    guint count = job->items->len;
    if (!count) {
        if (!self->queue->len && job->insert == GEEZER_QUEUE_APPEND)
            self->active = self->paused = FALSE;
        report(self, "This selection has no playable tracks.");
        return NULL;
    }
    gboolean next = job->insert == GEEZER_QUEUE_NEXT;
    if (!batch_has_room(self, count)) return NULL;
    if (self->next_token && self->repeat != GEEZER_REPEAT_TRACK && (next || generated_next(self) ||
        (self->repeat == GEEZER_REPEAT_ALL && self->cursor + 1 == self->queue->len))) {
        invalidate_preparation(self);
        /* Withdrawal can deliver a native promotion and reenter the controller.
         * Its new current is no longer disposable; Stop/Clear can cancel us. */
        if (!current_job(self, job) || !batch_has_room(self, count)) return NULL;
    }
    remember_undo(self);
    prune_generated(self, FALSE);
    guint old = self->queue->len;
    guint position = next ? self->cursor + 1 : old;
    self->tail_suppressed = FALSE;
    g_clear_pointer(&self->radio_artist, g_free);
    if (!old) {
        g_queue_clear_full(&self->heard_artists, g_free);
        self->radio_artist = g_steal_pointer(&job->album_artist);
    }
    g_ptr_array_set_size(self->queue, old + count);
    memmove(self->queue->pdata + position + count, self->queue->pdata + position,
            (old - position) * sizeof(gpointer));
    for (guint i = 0; i < count; ++i) {
        GeezerQueueItem *item = g_ptr_array_index(job->items, i);
        item->serial = ++self->serial;
        self->queue->pdata[position + i] = item;
        job->items->pdata[i] = NULL;
    }
    g_ptr_array_set_size(job->items, 0);
    self->session_committed = TRUE;
    ++self->queue_revision;
    if (!old) {
        g_clear_pointer(&self->flow_path, g_free);
        if (!next) select_index(self, 0, self->active, self->paused);
        else self->cursor = G_MAXUINT;
    } else if (self->waiting_next) {
        self->waiting_next = EOS_NONE;
        select_index(self, self->cursor + 1, self->active, self->paused);
    }
    return next ? "Queued to play next" : "Added to Queue";
}


void geezer_controller_set_playlist_cards(GeezerController *self, const GByteArray *cards)
{
    const GeezerListing *page = &self->listing;
    if (!self->playlist_view || (cards && cards->len != page->length)) return;
    for (gsize i = 0; i < page->playlist_total; ++i) {
        guint index = page->playlist_order[i];
        self->playlist_visible[index] = cards ? cards->data[index] : i < page->playlist_shown;
    }
}

static void publish_playlist_prefix(GeezerController *self, gsize count, gboolean more)
{
    GeezerListing *page = &self->listing;
    if (!more) {
        g_free(page->playlist_order);
        page->playlist_order = geezer_catalogue_sorted_indices(page->entries, page->length, self->playlist_sort);
        g_free(self->playlist_visible);
        self->playlist_visible = g_new0(guint8, page->length);
        page->playlist_shown = page->playlist_total = 0;
        for (gsize i = 0; i < page->length; ++i) {
            guint index = page->playlist_order[i];
            if (!self->playlist_filter || page->entries[index].playlist_group == self->playlist_filter)
                page->playlist_order[page->playlist_total++] = index;
        }
    }
    gsize end = MIN(count, page->playlist_total);
    for (gsize i = page->playlist_shown; i < end; ++i) {
        guint index = page->playlist_order[i];
        remember_title(self, page->entries[index].path, page->entries[index].title);
    }
    page->playlist_shown = end;
    page->has_more = end < page->playlist_total;
    geezer_controller_set_playlist_cards(self, NULL);
    if (self->playlist_page_size) self->playlist_page_size = MAX(self->playlist_page_size, count);
    g_signal_emit(self, signals[LISTING_CHANGED], 0);
}

static void publish_playlist_page(GeezerController *self, gsize count, gboolean more)
{
    if (!more || self->playlist_view != self->playlists) {
        clear_listing(self);
        self->playlist_view = g_rc_box_acquire(self->playlists);
        self->listing = *self->playlists;
        more = FALSE;
        ++self->listing_generation;
        g_free(self->path);
        self->path = g_strdup("/playlists");
        g_free(self->listing_title);
        self->listing_title = g_strdup(self->listing.title);
        self->artist_notice_length = 0;
    }
    self->browsing = self->browse_cancel != NULL; /* A different destination can still be pending. */
    publish_playlist_prefix(self, count, more);
    changed(self);
}

/* A cold /playlists navigation can be using the ordinary page lane after a
 * strict read declined it. Keep its requested prefix, but never allow those
 * older rows to commit over a new snapshot or a management result. */
static void cancel_playlist_fallback(GeezerController *self)
{
    if (self->playlist_page_size && self->browse_cancel) {
        ++self->browse_generation;
        cancel(&self->browse_cancel);
        clear_pending_read(self, &self->reads[READ_PAGE]);
    }
}

/* A song edit can change counts and dates in a browse-only window. Leave
 * the published prefix alone, but require a new read before showing more. */
static void invalidate_playlist_buffer(GeezerController *self)
{
    if (self->listing.buffered) self->listing.edited = TRUE;
    if (self->reading_page && !strcmp(self->reading_page->path, "/playlists"))
        self->reading_page->playlist_edited = TRUE;
}

static void finish_playlists(GeezerController *self, Job *job, gboolean ok, gboolean browse_only)
{
    g_clear_pointer(&self->playlist_members, g_hash_table_unref);
    if (ok) {
        g_clear_pointer(&self->playlists, unref_playlists);
        self->playlists = g_rc_box_dup(sizeof job->listing, &job->listing);
        self->playlist_membership_known = job->playlist_membership_known;
        self->playlist_members = g_hash_table_new(g_str_hash, g_str_equal);
        for (gsize i = 0; i < self->playlists->length; ++i) {
            GeezerEntry *entry = &self->playlists->entries[i];
            g_hash_table_insert(self->playlist_members, entry->path, entry);
        }
        job->listing = (GeezerListing){0};
        cancel_playlist_fallback(self);
    } else {
        g_clear_object(&self->playlists_cancel); /* An explicit retry can queue behind delivery. */
    }
    guint64 navigation = self->browse_generation;
    const gchar *failure = "Your playlists could not be loaded.";
    self->playlists_signal = signals[ok ? PLAYLISTS_CHANGED : PLAYLISTS_ERROR];
    if (ok) g_signal_emit(self, self->playlists_signal, 0);
    else g_signal_emit(self, self->playlists_signal, 0, failure);
    self->playlists_signal = 0;
    /* Publication is account-wide; only the latest interested navigation gets
     * a page or browse error. Even the signal above can replace that request. */
    if (self->playlists_cancel != (ok ? job->cancel : NULL)) return;
    if (navigation == self->browse_generation && self->playlist_page_size && !self->browse_cancel) {
        gsize count = self->playlist_page_size;
        self->playlist_page_size = 0;
        if (ok) publish_playlist_page(self, count, FALSE);
        else if (browse_only && !self->playlists && self->browsing) {
            Job *page = new_job(self, JOB_BROWSE);
            page->path = g_strdup("/playlists");
            page->generation = navigation;
            self->playlist_page_size = page->restore_entries = count;
            submit(self, page, &self->browse_cancel);
        } else if (self->browsing) {
            self->browsing = FALSE;
            report(self, failure);
            changed(self);
        }
    } else if (ok && !self->playlist_view && !g_strcmp0(self->path, "/playlists")) {
        /* The old prefix was invalidated or browse-only. Repair the still
         * visible page even if an unrelated navigation might later replace it. */
        publish_playlist_page(self, MAX((gsize)50, MAX(job->restore_entries, self->listing.length)), FALSE);
    }
    /* A synchronous visit from a success handler shares this publication too. */
    if (self->playlists_cancel == job->cancel) {
        g_clear_object(&self->playlists_cancel);
        self->playlist_page_size = 0;
    }
}

static void publish_buffered_rows(GeezerController *self, gsize count)
{
    GeezerListing *listing = &self->listing;
    for (gsize i = listing->length; i < listing->length + count; ++i)
        remember_title(self, listing->entries[i].path, listing->entries[i].title);
    listing->length += count;
    listing->has_more = listing->length < MAX(listing->buffered, listing->saved_total) || listing->saved_more;
    if (listing->offset_pages && listing->length == listing->saved_total) {
        listing->saved_total = 0;
        listing->more_failed = listing->saved_retry;
        listing->saved_retry = FALSE;
    }
    g_signal_emit(self, signals[LISTING_CHANGED], 0);
}

static void index_search_playlists(GeezerController *self, gsize first)
{
    if (!self->search_playlists) {
        GeezerSearchFilter filter;
        if (!geezer_search_parse_route(self->path, NULL, &filter) ||
            (filter != GEEZER_SEARCH_PLAYLIST && filter != GEEZER_SEARCH_ALL)) return;
        self->search_playlists = g_hash_table_new(g_str_hash, g_str_equal);
    }
    for (gsize i = first; i < self->listing.length; ++i) {
        GeezerEntry *entry = &self->listing.entries[i];
        if (entry->kind != GEEZER_ENTITY_PLAYLIST) continue;
        /* A path-only action cannot distinguish duplicate search cards. */
        gboolean eligible = entry->playlist_followable && !g_hash_table_contains(self->search_playlists, entry->path);
        g_hash_table_insert(self->search_playlists, entry->path, GINT_TO_POINTER(eligible));
    }
}

#define FIND_PAGES 5u
#define SIMILAR_PAGE_SIZE 25u
#define SIMILAR_VIEW_LIMIT 250u

static gboolean optional_pane(GeezerArtistPane pane)
{
    return pane == GEEZER_ARTIST_SIMILAR || pane == GEEZER_ARTIST_BIO || pane == GEEZER_ARTIST_FEATURED;
}

const GeezerListing *geezer_controller_similar_artists(GeezerController *self)
{
    return self->similar_loaded ? &self->similar_artists : NULL;
}

const GeezerListing *geezer_controller_featured_releases(GeezerController *self)
{
    return self->featured_paths ? &self->featured : NULL;
}

const gchar *geezer_controller_artist_bio(GeezerController *self) { return self->artist_bio; }

gboolean geezer_controller_artist_pane_loading(GeezerController *self, GeezerArtistPane pane)
{
    return optional_pane(pane) && self->artist_reads[pane].cancel != NULL;
}

gboolean geezer_controller_artist_pane_failed(GeezerController *self, GeezerArtistPane pane)
{
    return optional_pane(pane) && self->artist_reads[pane].failed;
}

static void start_artist_pane(GeezerController *self, GeezerArtistPane pane, guint pages_left)
{
    Job *job = new_job(self, JOB_ARTIST_PANE);
    job->pane = pane;
    job->pane_pages_left = pages_left;
    /* The landing's /artist/ID/top identifies the artist even if the browse
     * route was a shared link with a trailing slash or query parameters. */
    g_autofree gchar *parent = g_path_get_dirname(self->listing.top_path);
    job->path = geezer_service_favourite_path(parent);
    if (pane == GEEZER_ARTIST_SIMILAR) {
        gsize target = self->artist_reads[pane].finding ? SIMILAR_VIEW_LIMIT : self->similar_target;
        job->offset = self->similar_artists.length;
        job->limit = MIN(SIMILAR_PAGE_SIZE, target - job->offset);
    } else if (pane == GEEZER_ARTIST_FEATURED) {
        job->release_order = self->listing.release_order;
        job->release_cursor = g_strdup(self->featured.release_cursor);
    }
    self->artist_reads[pane].failed = FALSE;
    submit(self, job, &self->artist_reads[pane].cancel);
}

void geezer_controller_load_artist_pane(GeezerController *self, GeezerArtistPane pane, gsize target)
{
    if (!optional_pane(pane) || self->shutting_down || self->session_mutating || !self->authenticated ||
        self->browsing || self->listing.kind != GEEZER_ENTITY_ARTIST || self->artist_reads[pane].finding) return;
    if (pane == GEEZER_ARTIST_SIMILAR) {
        target = target ? MIN(target, SIMILAR_VIEW_LIMIT) : SIMILAR_PAGE_SIZE;
        self->similar_target = MAX(self->similar_target, target);
        if (self->similar_loaded && (!self->similar_artists.has_more || self->similar_artists.length >= self->similar_target)) return;
    } else if (pane == GEEZER_ARTIST_FEATURED) {
        if (self->featured_paths && (!self->featured.has_more ||
            (!self->artist_reads[pane].failed && target <= self->featured.length))) return;
    } else if (self->artist_bio) return;
    if (self->artist_reads[pane].cancel) return;
    start_artist_pane(self, pane, SIMILAR_VIEW_LIMIT / SIMILAR_PAGE_SIZE);
    g_signal_emit(self, signals[ARTIST_PANE_CHANGED], 0);
}

void geezer_controller_set_artist_find(GeezerController *self, GeezerArtistPane pane, gboolean active)
{
    if (pane != GEEZER_ARTIST_SIMILAR && pane != GEEZER_ARTIST_FEATURED) return;
    ArtistPaneRead *read = &self->artist_reads[pane];
    if (!active) {
        if (!read->finding) return;
        clear_artist_read(self, pane);
    } else {
        if (self->shutting_down || self->session_mutating || !self->authenticated || self->browsing || read->cancel ||
            self->listing.kind != GEEZER_ENTITY_ARTIST) return;
        const GeezerListing *list = pane == GEEZER_ARTIST_SIMILAR ? &self->similar_artists : &self->featured;
        if (!list->has_more) return;
        read->finding = TRUE;
        start_artist_pane(self, pane, FIND_PAGES);
    }
    g_signal_emit(self, signals[ARTIST_PANE_CHANGED], 0);
}

/* The checkpoint tracks provider progress, not unique cards. Skipped entries
 * stay in the job for normal destruction; only accepted records move. */
static gboolean append_featured_page(GeezerController *self, Job *job)
{
    GeezerListing *out = &self->featured, *page = &job->listing;
    if (page->has_more != (page->release_cursor != NULL) || (page->has_more &&
        (!*page->release_cursor || !g_strcmp0(job->release_cursor, page->release_cursor)))) return FALSE;
    if (!self->featured_paths) {
        self->featured_paths = g_hash_table_new(g_str_hash, g_str_equal);
        for (gsize i = 0; i < self->listing.releases_length; ++i)
            g_hash_table_insert(self->featured_paths, self->listing.releases[i].path, NULL);
    }
    out->entries = g_renew(GeezerEntry, out->entries, out->length + page->length);
    for (gsize i = 0; i < page->length; ++i) {
        GeezerEntry *entry = &page->entries[i];
        if (g_hash_table_contains(self->featured_paths, entry->path)) continue;
        g_hash_table_insert(self->featured_paths, entry->path, GINT_TO_POINTER(1));
        remember_title(self, entry->path, entry->title);
        out->entries[out->length++] = *entry;
        *entry = (GeezerEntry){0};
    }
    g_free(out->release_cursor);
    out->release_cursor = g_steal_pointer(&page->release_cursor);
    out->release_order = job->release_order;
    out->has_more = page->has_more;
    g_free(out->notice);
    out->notice = g_steal_pointer(&page->notice);
    return TRUE;
}

/* Main has display priority whichever lane delivers first. Transfer the
 * index keys to the incoming main rows before freeing displaced cards. */
static gboolean prefer_main_releases(GeezerController *self, const GeezerListing *page)
{
    if (!self->featured_paths) return FALSE;
    gsize overlaps = 0;
    for (gsize i = 0; i < page->length; ++i) {
        gchar *path = page->entries[i].path;
        overlaps += g_hash_table_lookup(self->featured_paths, path) != NULL;
        g_hash_table_replace(self->featured_paths, path, NULL);
    }
    if (!overlaps) return FALSE;
    GeezerListing removed = {.entries = g_new(GeezerEntry, overlaps)};
    GeezerListing *out = &self->featured;
    gsize kept = 0;
    for (gsize i = 0; i < out->length; ++i) {
        GeezerEntry entry = out->entries[i];
        if (g_hash_table_lookup(self->featured_paths, entry.path)) out->entries[kept++] = entry;
        else removed.entries[removed.length++] = entry;
    }
    out->length = kept;
    geezer_listing_clear(&removed);
    return TRUE;
}

static void finish_artist_pane(GeezerController *self, Job *job, gboolean ok)
{
    ArtistPaneRead *read = &self->artist_reads[job->pane];
    g_clear_object(&read->cancel);
    gboolean more = FALSE;
    if (job->pane == GEEZER_ARTIST_BIO) {
        if (ok) self->artist_bio = job->text ? g_steal_pointer(&job->text) : g_strdup("");
    } else if (job->pane == GEEZER_ARTIST_FEATURED) {
        if (ok) ok = append_featured_page(self, job);
        more = read->finding && self->featured.has_more;
    } else if (ok) {
        GeezerListing *page = &job->listing, *similar = &self->similar_artists;
        /* Do not loop on a non-advancing offset or append an oversized page. */
        ok = page->length <= job->limit && (page->length || !page->has_more);
        if (ok) {
            move_entries(&similar->entries, &similar->length, page);
            self->similar_loaded = TRUE;
            similar->has_more = page->has_more && similar->length < SIMILAR_VIEW_LIMIT;
            if (page->has_more && !similar->has_more)
                similar->notice = g_strdup_printf("This view is limited to %u similar artists.", SIMILAR_VIEW_LIMIT);
            more = similar->has_more && (read->finding || similar->length < self->similar_target);
            if (!more || job->pane_pages_left == 1) self->similar_target = similar->length;
        }
    }
    read->failed = !ok;
    if (ok && more && job->pane_pages_left > 1) start_artist_pane(self, job->pane, job->pane_pages_left - 1);
    else read->finding = FALSE;
    g_signal_emit(self, signals[ARTIST_PANE_CHANGED], 0);
}

/* Takes ownership of the ref-string ID and both display strings. */
static void take_identity(GeezerController *self, gchar *id, gchar *name, gchar *art_uri, guint limits)
{
    g_clear_pointer(&self->account_id, g_ref_string_release);
    g_free(self->account_name);
    g_free(self->account_art_uri);
    self->account_id = id;
    self->account_name = name;
    self->account_art_uri = art_uri;
    self->authenticated = id != NULL;
    self->quality_limits = id ? limits : 0;
}

static void announce_account(GeezerController *self)
{
    guint64 generation = self->auth_generation, navigation = self->browse_generation;
    g_signal_emit(self, signals[ACCOUNT_CHANGED], 0);
    if (!self->authenticated || self->shutting_down || generation != self->auth_generation) return;
    /* A deferred artist link may already have selected the initial page. */
    if (navigation == self->browse_generation) geezer_controller_browse(self, "/", FALSE);
    if (generation == self->auth_generation) geezer_controller_refresh_favourites(self);
}

static void publish_track(GeezerController *self, GeezerQueueItem *item, GeezerTrack *track)
{
    self->queue_revision++;
    geezer_track_free(item->track);
    item->track = track;
}

static void begin_current(GeezerController *self, GeezerQueueItem *item)
{
    GeezerListeningSnapshot snapshot;
    geezer_player_listening_snapshot(self->player, &snapshot);
    self->loaded_serial = item->serial;
    self->loaded_generation = snapshot.generation;
    begin_heard(self, &snapshot, 0);
    geezer_listening_begin(self->listening, item->track, snapshot.generation,
        item->source_path && dynamic_collection(item->source_path), self->shuffled);
    listening_update(self);
}

/* Keep the history cards usable while the anonymous catalogue batch runs.
 * The worker owns only the fields needed to fill gaps in this visit. */
static void enrich_home(GeezerController *self)
{
    Job *job = NULL;
    for (gsize i = 0; i < self->listing.length; ++i) {
        const GeezerEntry *card = &self->listing.entries[i];
        if (*card->subtitle && card->release_date) continue;
        if (!job) {
            job = new_job(self, JOB_HOME_ALBUMS);
            job->generation = self->browse_generation;
            job->listing.entries = g_new0(GeezerEntry, self->listing.length);
        }
        GeezerEntry *copy = &job->listing.entries[job->listing.length++];
        copy->path = g_strdup(card->path);
        copy->subtitle = g_strdup(card->subtitle);
        copy->artist_path = g_strdup(card->artist_path);
        copy->release_date = g_strdup(card->release_date);
    }
    if (job) submit(self, job, &self->home_albums_cancel);
}

static void apply_job_result(GObject *source, GAsyncResult *result, gpointer unused)
{
    (void)unused;
    GeezerController *self = GEEZER_CONTROLLER(source);
    GTask *task = G_TASK(result);
    Job *job = g_task_get_task_data(task);
    if (job->kind == JOB_AUTH || job->kind == JOB_BROWSE || job->kind == JOB_SUGGEST ||
        job->kind == JOB_COLLECT || job->kind == JOB_RESOLVE || job->kind == JOB_PREPARE)
        sync_transition(self);
    GError *error = NULL;
    const gchar *edit_description = NULL;
    gboolean ok = g_task_propagate_boolean(task, &error);
    if (!current_job(self, job)) {
        g_clear_error(&error);
        if (job->batch_id) g_signal_emit(self, signals[QUEUE_BATCH_FINISHED], 0, job->batch_id, FALSE);
        return;
    }
    if (job->kind == JOB_CREDITS) {
        g_clear_object(&self->credits_cancel);
        g_clear_error(&error);
        g_signal_emit(self, signals[TRACK_CREDITS], 0, job->name, ok ? job->text : NULL);
        return;
    }
    if (job->kind == JOB_HOME_ALBUMS) {
        g_clear_object(&self->home_albums_cancel);
        g_clear_error(&error);
        if (!ok) return;
        gboolean updated = FALSE;
        for (gsize i = 0, j = 0; i < self->listing.length && j < job->listing.length; ++i) {
            GeezerEntry *card = &self->listing.entries[i], *extra = &job->listing.entries[j];
            if (strcmp(card->path, extra->path)) continue;
            ++j;
            updated |= g_set_str(&card->subtitle, extra->subtitle);
            updated |= g_set_str(&card->artist_path, extra->artist_path);
            if (extra->detail) {
                updated |= g_set_str(&card->release_date, extra->release_date);
                updated |= g_set_str(&card->detail, extra->detail);
            }
        }
        if (updated) g_signal_emit(self, signals[HOME_ALBUMS_CHANGED], 0);
        return;
    }
    if (job->kind == JOB_HOME_DISCOVERY) {
        g_clear_object(&self->browse_cancel);
        g_clear_error(&error); /* Optional: the ordinary Flow action is always available. */
        if (ok && job->listing.length) {
            self->home_discovery = job->listing;
            job->listing = (GeezerListing){0};
            g_signal_emit(self, signals[HOME_DISCOVERY_CHANGED], 0);
        }
        return;
    }
    if (job->kind == JOB_ARTIST_PANE) {
        g_clear_error(&error);
        finish_artist_pane(self, job, ok);
        return;
    }
    if (job->kind == JOB_PROFILE) {
        g_clear_error(&error);
        g_clear_object(&self->profile_cancel);
        self->profile_writing = FALSE;
        self->profile_editable = ok && job->profile_editable;
        self->profile_privacy = ok ? job->privacy : GEEZER_PROFILE_UNAVAILABLE;
        g_signal_emit(self, signals[PROFILE_PRIVACY_CHANGED], 0);
        return;
    }
    if (job->kind == JOB_PLAYLISTS) {
        gboolean browse_only = g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
        g_clear_error(&error);
        finish_playlists(self, job, ok, browse_only);
        return;
    }
    if (job->kind == JOB_PREPARE) {
        self->next_resolving = FALSE;
        g_clear_object(&self->next_cancel);
        if (ok) {
            guint64 token = self->next_token;
            self->next_track = g_steal_pointer(&job->track);
            gchar *media = g_steal_pointer(&self->next_track->media_uri);
            gboolean prepared = geezer_player_prepare_next(self->player, token,
                media, self->next_track->id, job->key, job->album_source ? 0.0 : self->next_track->normalise_db, &error);
            g_free(media);
            /* prepare_next may synchronously reconcile a native boundary. */
            if (self->next_token == token && !prepared) {
                self->next_failed = TRUE;
                g_clear_pointer(&self->next_track, geezer_track_free);
            }
        } else self->next_failed = TRUE;
        /* Speculation must not surface as a failure of the current song.
         * Keep the attempted token until eligibility changes; ordinary
         * progress notifications must not retry a failed service request. */
        g_clear_error(&error);
        return;
    }
    if (job->kind == JOB_SUGGEST) {
        self->suggesting = FALSE;
        g_clear_object(&self->suggestion_cancel);
        if (ok) {
            geezer_listing_clear(&self->suggestions);
            self->suggestions = job->listing;
            memset(&job->listing, 0, sizeof job->listing);
        } else if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
            g_free(self->suggestion_error);
            self->suggestion_error = g_strdup("Suggestions could not be loaded. Press Enter to search.");
        }
        g_clear_error(&error);
        g_signal_emit(self, signals[SUGGESTIONS_CHANGED], 0);
        return;
    }
    if (job->kind == JOB_AUTH) {
        g_clear_object(&self->account_cancel);
        if (ok && *self->config.active_id && g_strcmp0(self->config.active_id, job->account_id)) {
            ok = FALSE;
            g_set_error_literal(&error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                                "The saved credential belongs to a different Deezer account.");
        }
        gboolean cleared_page = FALSE;
        const QueueItem *current = (const QueueItem *)geezer_controller_current(self);
        /* Even with no active ID, a retry for the retained queue may already
         * be collecting or resolving when a different listener verifies. */
        gboolean wrong_owner = ok && current && g_strcmp0(current->account_id, job->account_id);
        if (self->account_id ? !ok || strcmp(self->account_id, job->account_id) : wrong_owner) {
            if (wrong_owner || self->replacing == REPLACE_FLOW_EOS) {
                stop_playback(self, TRUE);
                if (!current_job(self, job)) { g_clear_error(&error); return; }
            } else {
                if (self->waiting_next || (self->collecting && !self->queue->len))
                    self->active = self->paused = FALSE;
                cancel_collections(self); /* Even an explicit job may carry the old album seed. */
            }
            clear_heard(self);
            g_clear_pointer(&self->radio_artist, g_free);
            g_clear_pointer(&self->undo_artist, g_free);
            cancel(&self->browse_cancel);
            cancel_continuation(self);
            clear_pending_read(self, &self->reads[READ_PAGE]);
            cleared_page = invalidate_account_views(self);
            reset_favourites(self);
        }
        take_identity(self, ok ? g_steal_pointer(&job->account_id) : NULL,
            ok ? g_steal_pointer(&job->name) : NULL, ok ? g_steal_pointer(&job->account_art_uri) : NULL,
            job->quality_limits);
        geezer_listening_set_account(self->listening, &self->config, self->account_id);
        if (!current_job(self, job)) { g_clear_error(&error); return; }
        /* Listing observers must see the new identity even if Home is delayed. */
        if (cleared_page) {
            g_signal_emit(self, signals[LISTING_CHANGED], 0);
            if (!current_job(self, job)) { g_clear_error(&error); return; }
        }
    }
    if (job->kind == JOB_BROWSE) {
        /* A page can already reflect a change whose reply is still in flight. */
        if (playlist_edit_dispatched(self, job->path)) job->playlist_edited = TRUE;
        if (job->playlist_edited && (job->append || job->find_entries))
            self->listing.edited = self->listing.has_more = TRUE;
        /* An empty page advertising more cannot advance an offset. */
        gboolean failed = !ok || (!job->listing.length && job->listing.has_more);
        if (job->append) self->listing.more_failed = failed;
        if (job->find_entries) {
            guint pages = self->find_pages;
            self->find_pages = 0;
            g_clear_object(&self->continuation_cancel);
            /* Ordinary scrolling can still publish the successfully fetched tail. */
            if (self->listing.saved_total) self->listing.saved_retry = failed;
            else self->listing.more_failed = failed;
            if (!failed && !job->playlist_edited) {
                clear_restore_notice(&self->listing);
                remember_titles(self, &job->listing);
                append_browse_page(&self->listing, &job->listing, job->path, TRUE);
                index_search_playlists(self, job->offset);
                if (pages > 1) load_continuation(self, pages - 1);
            }
            g_clear_error(&error); /* Find offers Retry in place, without a playback error toast. */
            g_signal_emit(self, signals[LISTING_CHANGED], 0);
            return;
        }
        self->playlist_page_size = 0;
        self->browsing = FALSE;
        g_clear_object(&self->browse_cancel);
    }
    if (job->kind == JOB_RELEASES) {
        guint find_pages = self->find_pages;
        self->find_pages = 0;
        g_clear_object(&self->continuation_cancel);
        gboolean pruned = ok && prefer_main_releases(self, &job->listing);
        if (ok) {
            clear_release_notice(self);
            remember_titles(self, &job->listing);
            append_release_page(&self->listing, &job->listing);
        } else {
            self->listing.releases_failed = TRUE;
            if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) report(self, error->message);
            g_clear_error(&error);
            /* An error handler may already have retried, navigated or quit. */
            if (!current_job(self, job)) return;
        }
        guint64 visit = self->browse_generation;
        /* A cursor-only page still spends one continuation. Starting the next
         * page also announces the newly committed results to observers. */
        if (ok && find_pages > 1 && self->listing.releases_has_more)
            load_continuation(self, find_pages - 1);
        else g_signal_emit(self, signals[RELEASES_CHANGED], 0);
        if (pruned && !self->shutting_down && self->browse_generation == visit && self->listing.release_order == job->release_order)
            g_signal_emit(self, signals[ARTIST_PANE_CHANGED], 0);
        return;
    }
    if (job->kind == JOB_RESOLVE) {
        self->resolving = FALSE;
        g_clear_object(&self->resolve_cancel);
        if (!ok && self->preload_timeout) {
            cancel_resolution(self);
            g_clear_error(&error);
            return;
        }
    }
    if (job->kind == JOB_COLLECT) {
        /* Keep explicit work pending through native reconciliation and the
         * atomic edit; an EOS or another submission can reenter either. */
        if (ok && job->paths) edit_description = commit_queue_paths(self, job);
        if (job->cancel == self->collect_cancel) {
            self->collecting = FALSE;
            self->replacing = REPLACE_NONE;
            g_clear_object(&self->collect_cancel);
            if (job->paths) self->pending_paths -= MIN(self->pending_paths, job->paths->len);
        }
        if (job->excluded) {
            finish_refill(self, job, ok);
            if (!ok && current_job(self, job) && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
                report(self, "Could not load Artist Radio to continue playback.");
            g_clear_error(&error);
            return;
        }
    }
    if (!ok) {
        if (job->kind == JOB_AUTH) {
            g_signal_emit(self, signals[FAVOURITES_CHANGED], 0);
            if (!current_job(self, job)) { g_clear_error(&error); return; }
        }

        /* Resolution never loaded media: a restored bookmark is still valid
         * for an explicit retry. A terminal player/positioning error clears it. */
        if (job->kind == JOB_COLLECT && !job->append && !geezer_track_mix_path_valid(job->path))
            stop_playback(self, FALSE);
        if (job->kind == JOB_RESOLVE) self->active = FALSE;
        if (job->kind == JOB_COLLECT && job->paths && job->insert == GEEZER_QUEUE_APPEND && !self->queue->len)
            self->active = FALSE;
        if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) report(self, error->message);
        g_clear_error(&error);
        if (job->kind == JOB_AUTH) {
            if (!current_job(self, job)) return; /* An error handler may have replaced the account. */
            g_signal_emit(self, signals[ACCOUNT_CHANGED], 0);
        }

        changed(self);
        if (job->batch_id) g_signal_emit(self, signals[QUEUE_BATCH_FINISHED], 0, job->batch_id, FALSE);
        if (job->kind == JOB_COLLECT) continue_collections(self, job->generation);
        return;
    }
    switch (job->kind) {
    case JOB_ARTIST_PANE: case JOB_SUGGEST: case JOB_PREPARE: case JOB_RELEASES: case JOB_PLAYLISTS:
    case JOB_PROFILE: case JOB_HOME_DISCOVERY: case JOB_HOME_ALBUMS: case JOB_CREDITS:
        g_assert_not_reached(); break;
    case JOB_AUTH:
        announce_account(self);
        if (!current_job(self, job)) return;
        break;
    case JOB_BROWSE: {
        if (job->saved_album_page) {
            if (!self->listing.edited) {
                for (gsize i = 0; i < job->listing.length; ++i) {
                    GeezerEntry *src = &job->listing.entries[i], *dest = &self->listing.entries[job->offset + i];
                    if (!src->release_date) continue; /* Optional enrichment failed: keep the profile date. */
                    g_free(dest->release_date); dest->release_date = g_steal_pointer(&src->release_date);
                    g_free(dest->detail); dest->detail = g_steal_pointer(&src->detail);
                }
                publish_buffered_rows(self, job->listing.length);
            } else g_signal_emit(self, signals[LISTING_CHANGED], 0);
            break;
        }
        if (job->playlist_header_stale) job->listing.playlist_owned = job->listing.playlist_foreign = FALSE;
        gint kind = library_kind(job->path);
        gboolean edited = job->playlist_edited || (kind >= 0 && job->library_epoch != self->library_epoch[kind]);
        if (edited && job->restore && job->listing.offset_pages && job->listing.length > job->first_page_length) {
            /* A single restore can span the edit. Only the first response is
             * independent of offsets calculated from the previous pages. */
            GeezerListing old = {.entries = job->listing.entries, .length = job->listing.length};
            gsize bytes = job->first_page_length * sizeof *old.entries;
            job->listing.entries = g_memdup2(old.entries, bytes);
            job->listing.length = job->first_page_length;
            memset(old.entries, 0, bytes); /* The published prefix owns these fields now. */
            geezer_listing_clear(&old);
        }
        if (job->append && self->listing.edited && self->listing.offset_pages) {
            /* This offset was chosen before the edit. Keep the prefix and its
             * continuation available instead of publishing a mixed page. */
            g_signal_emit(self, signals[LISTING_CHANGED], 0);
            break;
        }

        if (!job->append && job->listing.title) {
            g_free(job->source_title);
            job->source_title = g_strdup(job->listing.title);
        }
        if (!job->append && !job->listing.title) {
            job->listing.title = g_strdup(job->source_title);
            if (!job->listing.title && job->listing.kind == GEEZER_ENTITY_ALBUM)
                job->listing.title = g_strdup_printf("Album %s", job->path + strlen("/album/"));
            else if (!job->listing.title && job->listing.kind == GEEZER_ENTITY_PLAYLIST)
                job->listing.title = g_strdup_printf("Playlist %s", job->path + strlen("/playlist/"));
            else if (!job->listing.title && job->listing.kind == GEEZER_ENTITY_ARTIST)
                job->listing.title = g_strdup_printf("Artist %s", job->path + strlen("/artist/"));
        }
        remember_titles(self, &job->listing);
        if (!job->append) remember_title(self, job->path, job->source_title);
        if (job->append) {
            clear_restore_notice(&self->listing);
            append_browse_page(&self->listing, &job->listing, job->path, FALSE);
            geezer_listing_clear(&job->listing);
        } else {
            clear_listing(self);
            self->listing = job->listing;
            self->artist_notice_length = job->artist_notice_length;
            ++self->listing_generation;
            memset(&job->listing, 0, sizeof job->listing);
            g_free(self->path);
            self->path = g_strdup(job->path);
            g_free(self->listing_title);
            self->listing_title = g_strdup(job->source_title);
        }
        if (!strcmp(job->path, "/")) enrich_home(self);
        index_search_playlists(self, job->append ? job->offset : 0);
        /* An intervening edit can invalidate even a previous end marker. */
        if (edited) self->listing.edited = self->listing.has_more = TRUE;
        g_signal_emit(self, signals[LISTING_CHANGED], 0);
        break;
    }
    case JOB_COLLECT: {
        if (job->paths) break;
        if (!job->items->len) {
            report(self, "This selection has no playable tracks.");
            break;
        }
        GeezerPlayerState intent = self->replacement_state;
        if (self->next_token) invalidate_preparation(self); /* Before releasing the outgoing occurrences. */
        if (!current_job(self, job)) break;
        self->resume_serial = 0;
        self->session_committed = TRUE;
        self->queue_revision++;
        self->tail_suppressed = FALSE;
        GeezerListeningSnapshot previous;
        geezer_player_listening_snapshot(self->player, &previous);
        finish_heard(self, &previous); /* Keep duplicate exclusions across explicit selections. */
        self->hearing_generation = 0;
        g_queue_clear_full(&self->heard_artists, g_free);
        g_free(self->radio_artist);
        self->radio_artist = g_steal_pointer(&job->album_artist);
        g_ptr_array_set_size(self->queue, 0);
        g_ptr_array_extend_and_steal(self->queue, g_steal_pointer(&job->items));
        for (guint i = 0; i < self->queue->len; ++i)
            ((GeezerQueueItem *)self->queue->pdata[i])->serial = ++self->serial;
        g_set_str(&self->flow_path, geezer_flow_path_valid(job->path) ? job->path : NULL);
        self->cursor = job->selected_index;
        if (self->shuffled) order_future(self);
        select_index(self, self->cursor, intent != GEEZER_PLAYER_STOPPED, intent == GEEZER_PLAYER_PAUSED);
        break;
    }
    case JOB_RESOLVE: {
        GeezerQueueItem *item = queue_item_ref(geezer_controller_current(self));
        GeezerTrack *track = g_steal_pointer(&job->track);
        gboolean preload = self->preload_timeout != 0;
        if (preload) self->preloaded = track;
        else publish_track(self, item, track);
        /* The player copies its load arguments. Remote replay resolves again;
         * Queue needs public metadata/format, not an expired signed URL. */
        gchar *media_uri = g_steal_pointer(&track->media_uri);
        gboolean loaded = geezer_player_load_at(self->player, media_uri, track->id,
            job->key, pending_position(self), from_album(item) ? 0.0 : track->normalise_db,
            preload || self->paused, &error);
        g_free(media_uri);
        /* load() emits changed synchronously; an observer can replace the
         * account or selection. Keep the item alive and reject that result. */
        if (!current_job(self, job)) {
            g_clear_error(&error);
            queue_item_free(item);
            break;
        }
        if (!loaded) {
            if (preload) cancel_resolution(self);
            else {
                self->active = FALSE;
                self->resume_serial = 0;
                report(self, error->message);
            }
            g_clear_error(&error);
        } else if (!preload) {
            begin_current(self, item);
            if (job->repeating && current_job(self, job) && self->loaded_serial == job->serial)
                g_signal_emit(self, signals[SEEKED], 0, (gint64)0);
        }
        queue_item_free(item);
        break;
    }
    }
    changed(self);
    if (edit_description && self->undo_queue && !self->shutting_down)
        g_signal_emit(self, signals[QUEUE_EDITED], 0, edit_description);
    if (job->batch_id)
        g_signal_emit(self, signals[QUEUE_BATCH_FINISHED], 0, job->batch_id, edit_description != NULL);
    if (job->kind == JOB_COLLECT) continue_collections(self, job->generation);
}

static void finish_job(GObject *source, GAsyncResult *result, gpointer unused)
{
    GeezerController *self = GEEZER_CONTROLLER(source);
    GTask *task = G_TASK(result);
    Job *job = g_task_get_task_data(task);
    ReadLane *lane = read_lane(self, job);
    apply_job_result(source, result, unused);
    if (self->reading_page == job) self->reading_page = NULL;
    /* Signals above can submit replacements, change accounts or Quit. Keep
     * the slot occupied throughout that delivery and recheck before reuse. */
    if (!self->shutting_down && job->account_generation == self->account_generation &&
        !g_cancellable_is_cancelled(job->cancel) &&
        !g_strcmp0(job->account_id, self->account_id) && !g_strcmp0(job->config.arl, self->config.arl) && !lane->idle)
        lane->idle = g_steal_pointer(&job->service);
    /* Run job_free now, before admitting the next worker. */
    g_task_set_task_data(task, NULL, NULL);
    g_assert(lane->admitted > 0);
    --lane->admitted;
    start_pending_read(self, lane);
}

static Job *new_job(GeezerController *self, JobKind kind)
{
    Job *job = g_new0(Job, 1);
    job->kind = kind;
    job->account_generation = self->account_generation;
    if (kind != JOB_ARTIST_PANE && kind != JOB_HOME_ALBUMS) {
        job->config.arl = g_strdup(self->config.arl);
        /* Authentication discovers an identity; every other signed-in job
         * must use the listener selected when it was submitted. */
        if (kind != JOB_AUTH && self->account_id) job->account_id = g_ref_string_acquire(self->account_id);
    }
    /* Capture the format even if playback must wait for a lane slot. Other
     * reads use the service default so a quality edit cannot spoil idle reuse. */
    if (kind == JOB_RESOLVE || kind == JOB_PREPARE)
        job->config.quality = g_strdup(geezer_quality_name(geezer_controller_effective_quality(self)));
#ifdef GEEZER_TESTING
    job->test_transport = self->test_transport;
    job->test_data = self->test_data;
#endif
    return job;
}

static void start_job(GeezerController *self, Job *job)
{
    GTask *task = g_task_new(self, job->cancel, finish_job, NULL);
    g_task_set_task_data(task, job, job_free);
    g_task_run_in_thread(task, run_job);
    g_object_unref(task);
}

static void start_pending_read(GeezerController *self, ReadLane *lane)
{
    /* Collections get the same two-slot allowance as browsing: a replacement
     * can progress while one cancelled request is still leaving its transport.
     * Further replacements share one pending slot. Explicit Append/Play Next
     * batches stay in pending_appends and enter here in accepted order. */
    guint limit = (lane == &self->reads[READ_PLAYBACK] || lane == &self->reads[READ_PLAYLISTS] ||
                   lane == &self->reads[PROFILE_LANE] || lane == &self->reads[READ_HOME_ALBUMS] ||
                   lane == &self->reads[READ_CREDITS]) ? 1 : 2;
    if (!lane->pending || lane->admitted >= limit) return;
    /* Home publishes first. Wait for delivery to return its authenticated handle. */
    if (lane->pending->kind == JOB_HOME_DISCOVERY && self->reading_page) return;
    Job *job = g_steal_pointer(&lane->pending);
    if (!current_job(self, job) || g_cancellable_is_cancelled(job->cancel)) {
        cancel_unstarted_job(self, job);
        return;
    }
    ++lane->admitted;
    job->service = g_steal_pointer(&lane->idle);
    if (job->kind == JOB_BROWSE) self->reading_page = job;
    start_job(self, job);
}

static void submit(GeezerController *self, Job *job, GCancellable **slot)
{
    cancel(slot);
    *slot = g_cancellable_new();
    job->cancel = g_object_ref(*slot);
    ReadLane *lane = read_lane(self, job);
    clear_pending_read(self, lane);
    lane->pending = job;
    start_pending_read(self, lane);
}

void geezer_controller_track_credits(GeezerController *self, const gchar *path)
{
    if (!path) {
        cancel(&self->credits_cancel);
        clear_pending_read(self, &self->reads[READ_CREDITS]);
        return;
    }
    if (!self->authenticated || self->shutting_down) return;
    Job *job = new_job(self, JOB_CREDITS);
    job->path = g_strdup(path);
    submit(self, job, &self->credits_cancel);
}

const GeezerListing *geezer_controller_ensure_home_discovery(GeezerController *self)
{
    if (!self->home_discovery.length && !self->browse_cancel && !self->browsing && !self->shutting_down &&
        self->authenticated && !g_strcmp0(self->path, "/") && self->listing.title) {
        Job *job = new_job(self, JOB_HOME_DISCOVERY);
        job->generation = self->browse_generation;
        submit(self, job, &self->browse_cancel);
    }
    return &self->home_discovery;
}

GeezerProfilePrivacy geezer_controller_profile_privacy(GeezerController *self) { return self->profile_privacy; }
gboolean geezer_controller_profile_privacy_editable(GeezerController *self) { return self->profile_editable; }

void geezer_controller_request_profile_privacy(GeezerController *self, GeezerProfilePrivacy request)
{
    if (self->shutting_down || self->session_mutating || !self->authenticated || !self->account_id || self->profile_cancel) return;
    if (request != GEEZER_PROFILE_UNKNOWN && (!self->profile_editable || request == self->profile_privacy ||
        (request != GEEZER_PROFILE_PRIVATE && request != GEEZER_PROFILE_PUBLIC))) return;
    Job *job = new_job(self, JOB_PROFILE);
    job->privacy = request;
    self->profile_writing = request != GEEZER_PROFILE_UNKNOWN;
    self->profile_privacy = GEEZER_PROFILE_BUSY;
    self->profile_editable = FALSE;
    submit(self, job, &self->profile_cancel);
    g_signal_emit(self, signals[PROFILE_PRIVACY_CHANGED], 0);
}

static void request_playlists(GeezerController *self)
{
    if (!self->playlists_cancel)
        submit(self, new_job(self, JOB_PLAYLISTS), &self->playlists_cancel);
}

const GeezerListing *geezer_controller_playlists(GeezerController *self)
{
    return self->playlists;
}

void geezer_controller_set_playlist_view(GeezerController *self, GeezerPlaylistGroup group, GeezerCatalogueSort sort)
{
    if (sort != GEEZER_CATALOGUE_SORT_TITLE_ASC &&
        !(sort == GEEZER_CATALOGUE_SORT_PLAYLIST_UPDATED && group == GEEZER_PLAYLIST_PERSONAL))
        sort = GEEZER_CATALOGUE_SORT_ADDED;
    if (self->shutting_down || self->session_mutating || (guint)group > GEEZER_PLAYLIST_ADDED ||
        (group == self->playlist_filter && sort == self->playlist_sort)) return;
    self->playlist_filter = group;
    self->playlist_sort = sort;
    if (self->authenticated && !self->browsing && self->playlist_view)
        publish_playlist_prefix(self, MAX((gsize)50, self->listing.playlist_shown), FALSE);
}

gboolean geezer_controller_ensure_playlists(GeezerController *self)
{
    if (self->shutting_down || self->session_mutating || !self->authenticated || !self->account_id) return FALSE;
    if (!self->playlists) request_playlists(self);
    return TRUE;
}

/* Unlike replaceable reads or FIFO batches there is no pending playlist write.
 * The task owns its inputs and result; only its main-context callback releases
 * admission. Cancellation cannot retract a write already sent to Deezer. */
struct _PlaylistJob {
    GeezerConfig config;
    guint64 account_generation;
    gchar *account_id, *track_path, *playlist_path;
    GeezerPlaylistAction action;
    gint dispatched; /* Atomic; the worker otherwise owns its results until delivery. */
    gchar *title, *description; /* Create only; track_path may also supply its initial track. */
    GPtrArray *queue_ids; /* Immutable; held independently of the creation dialog. */
    GeezerPlaylistVisibility visibility;
#ifdef GEEZER_TESTING
    GeezerTestTransport transport;
    gpointer transport_data;
#endif
};

static gboolean playlist_edit_dispatched(GeezerController *self, const gchar *path)
{
    PlaylistJob *job = self->playlist_edit;
    return job && job->account_generation == self->account_generation && !g_cancellable_is_cancelled(self->playlist_write_cancel) &&
        !strcmp(job->playlist_path, path) && g_atomic_int_get(&job->dispatched);
}

static void playlist_job_free(gpointer data)
{
    PlaylistJob *job = data;
    geezer_config_clear(&job->config);
    g_ref_string_release(job->account_id);
    g_free(job->track_path);
    g_free(job->playlist_path);
    g_clear_pointer(&job->queue_ids, g_ptr_array_unref);
    g_free(job->title);
    g_free(job->description);
    g_free(job);
}

static void run_playlist_job(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
    (void)source;
    PlaylistJob *job = data;
    if (g_task_return_error_if_cancelled(task)) return;
    GeezerService *service = geezer_service_new(job->config.arl, NULL, job->account_id, cancellable);
#ifdef GEEZER_TESTING
    if (service && job->transport) geezer_service_test_set_transport(service, job->transport, job->transport_data);
#endif
    GError *error = NULL;
    gboolean ok;
    if (job->action == GEEZER_PLAYLIST_CREATE) {
        g_autofree gchar *id = NULL;
        if (job->queue_ids) {
            id = geezer_service_create_queue_playlist(service, job->account_id, job->title, job->description,
                job->visibility, job->queue_ids, &job->dispatched, &ok, &error);
        } else {
            id = geezer_service_create_playlist(service, job->account_id, job->title,
                job->description, job->visibility, job->track_path, &error);
            ok = id != NULL;
        }
        if (id) job->playlist_path = g_strconcat("/playlist/", id, NULL);
    } else if (job->action == GEEZER_PLAYLIST_ADD_TRACK || job->action == GEEZER_PLAYLIST_REMOVE_TRACK) {
        ok = geezer_service_edit_playlist_track(service, job->account_id, job->playlist_path,
            job->track_path, job->action == GEEZER_PLAYLIST_ADD_TRACK, &job->dispatched, &error);
    } else ok = geezer_service_manage_playlist(service, job->account_id, job->playlist_path, job->action, &error);
    geezer_service_free(service);
    if (error) g_task_return_error(task, error);
    else g_task_return_boolean(task, ok);
}

/* Translate known diagnostics for presentation only. Never expose transport
 * text or infer dispatch from it, even if it resembles a preflight refusal. */
static const gchar *playlist_failure(const PlaylistJob *job, const GError *error)
{
    if (job->queue_ids) {
        if (job->playlist_path) return "Playlist created, but Geezer couldn’t verify its contents. Check My Playlists.";
        if (!job->dispatched) return "No change was sent. Check your account and playlist details.";
    } else if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_FAILED)) {
        const gchar *reason = error->message;
        if (job->dispatched) {
            if (!strcmp(reason, "Deezer rejected the playlist.addSongs request") || !strcmp(reason, "Deezer rejected the playlist.deleteSongs request"))
                return "Deezer rejected the playlist change; refresh the playlist to check.";
            return "The playlist change could not be confirmed. Refresh the playlist to check.";
        }
        if (!strcmp(reason, GEEZER_LISTENER_MISMATCH))
            return "No change was sent. " GEEZER_LISTENER_MISMATCH " Reconnect your account before trying again.";
        if (!strcmp(reason, "Cannot verify the playlist account") || !strcmp(reason, "The playlist account has changed"))
            return "The playlist account could not be verified. Reconnect your account before trying again.";
        if (!strcmp(reason, "Cannot verify this playlist as an editable playlist you own"))
            return "No change was sent. Geezer could not verify that you own this playlist.";
        if (!strcmp(reason, "Cannot verify the playlist owner and type for this action"))
            return "No change was sent. Refresh the playlist to check its owner.";
        if (!strcmp(reason, "Playlist membership is unknown or has changed; refresh before trying again"))
            return "No change was sent. Refresh My Playlists to check whether you follow this playlist.";
        if (job->action == GEEZER_PLAYLIST_REMOVE_TRACK && !strcmp(reason, "Removal requires one matching song in a complete playlist of at most 1000 tracks"))
            return "Nothing was removed. The track must appear exactly once in a complete playlist of at most 1,000 tracks.";
    }
    if (job->action == GEEZER_PLAYLIST_CREATE)
        return "Playlist creation could not be confirmed. Check My Playlists before trying again.";
    return "The playlist change could not be confirmed. Refresh the playlist to check.";
}

/* Management can change library membership even when the reply is lost. Drop
 * both the snapshot and any visible prefix before notifying observers. Restart
 * only the read, retaining the user's requested prefix, never the mutation. */
static void refresh_managed_playlists(GeezerController *self, const PlaylistJob *job)
{
    Job *refresh = new_job(self, JOB_PLAYLISTS);
    gboolean library = !g_strcmp0(self->path, "/playlists");
    gboolean deleted_header = job->action == GEEZER_PLAYLIST_DELETE && !g_strcmp0(self->path, job->playlist_path);
    cancel_playlist_fallback(self);
    if (job->action == GEEZER_PLAYLIST_DELETE && self->reading_page && !strcmp(self->reading_page->path, job->playlist_path))
        self->reading_page->playlist_header_stale = TRUE;
    if (library) {
        refresh->restore_entries = MAX(geezer_listing_loaded_count(&self->listing), (gsize)50);
        if (!self->browsing && !self->playlist_page_size) self->playlist_page_size = refresh->restore_entries;
        clear_listing(self);
        ++self->listing_generation;
    }
    if (deleted_header) self->listing.playlist_owned = self->listing.playlist_foreign = FALSE;
    if (self->playlist_page_size) self->browsing = TRUE;
    g_clear_pointer(&self->playlist_members, g_hash_table_unref);
    g_clear_pointer(&self->playlists, unref_playlists);
    submit(self, refresh, &self->playlists_cancel);
    self->playlists_signal = signals[PLAYLISTS_CHANGED];
    g_signal_emit(self, self->playlists_signal, 0);
    self->playlists_signal = 0;
    if ((library || deleted_header) && !g_cancellable_is_cancelled(self->playlist_write_cancel))
        g_signal_emit(self, signals[LISTING_CHANGED], 0);
}

static void finish_playlist_job(GObject *source, GAsyncResult *result, gpointer unused)
{
    (void)unused;
    GeezerController *self = GEEZER_CONTROLLER(source);
    GTask *task = G_TASK(result);
    PlaylistJob *job = g_task_get_task_data(task);
    g_autoptr(GError) error = NULL;
    gboolean ok = g_task_propagate_boolean(task, &error);
    g_assert(self->playlist_write_cancel == g_task_get_cancellable(task));
    self->playlist_edit = NULL;
    if (!self->shutting_down && self->authenticated && !g_cancellable_is_cancelled(self->playlist_write_cancel) &&
        job->account_generation == self->account_generation && !g_strcmp0(job->account_id, self->account_id)) {
        gboolean managed = job->action != GEEZER_PLAYLIST_ADD_TRACK && job->action != GEEZER_PLAYLIST_REMOVE_TRACK;
        if (managed && (!job->queue_ids || job->dispatched)) refresh_managed_playlists(self, job);
        else if (job->dispatched) {
            invalidate_playlist_buffer(self);
            /* A lost reply can shift the same offsets as a confirmed edit. */
            if (!g_strcmp0(job->playlist_path, self->path)) {
                self->listing.edited = self->listing.has_more = TRUE;
                if (self->find_pages) cancel_continuation(self);
            }
            if (self->reading_page && !strcmp(job->playlist_path, self->reading_page->path))
                self->reading_page->playlist_edited = TRUE;
        }
        /* Invalidating a visible menu can synchronously replace the account. */
        if (g_cancellable_is_cancelled(self->playlist_write_cancel)) goto done;
        self->playlist_write_signal = signals[!ok ? PLAYLIST_ERROR : managed ? PLAYLIST_MANAGED : PLAYLIST_TRACK_EDITED];
        if (!ok) g_signal_emit(self, self->playlist_write_signal, 0, playlist_failure(job, error));
        else if (managed) g_signal_emit(self, self->playlist_write_signal, 0, job->playlist_path, (gint)job->action);
        else g_signal_emit(self, self->playlist_write_signal, 0, job->playlist_path, job->action == GEEZER_PLAYLIST_ADD_TRACK);
        self->playlist_write_signal = 0;
    }
done:
    g_clear_object(&self->playlist_write_cancel);
}

static gboolean playlist_entity_path(const gchar *path, const gchar *prefix)
{
    if (!path || !g_str_has_prefix(path, prefix)) return FALSE;
    const gchar *id = path + strlen(prefix);
    gsize digits = strspn(id, "0123456789");
    return digits && digits <= 32 && *id != '0' && !id[digits];
}

GeezerFavouriteState geezer_controller_playlist_membership(GeezerController *self, const gchar *path)
{
    if (!self->playlist_members || !playlist_entity_path(path, "/playlist/")) return GEEZER_FAVOURITE_UNKNOWN;
    const GeezerEntry *member = g_hash_table_lookup(self->playlist_members, path);
    if (member) return self->playlist_membership_known || member->playlist_followable ? GEEZER_FAVOURITE_YES : GEEZER_FAVOURITE_UNKNOWN;
    return self->playlist_membership_known ? GEEZER_FAVOURITE_NO : GEEZER_FAVOURITE_UNKNOWN;
}

GeezerFavouriteState geezer_controller_playlist_follow_state(GeezerController *self, const gchar *path)
{
    if (self->browsing || !self->playlist_members || !playlist_entity_path(path, "/playlist/")) return GEEZER_FAVOURITE_UNKNOWN;
    const GeezerEntry *entry = g_hash_table_lookup(self->playlist_members, path);
    /* A complete list proves presence, but a search card or header cannot
     * turn an ineligible member (e.g. IS_FAVORITE false) into an Unfollow. */
    if (entry && !entry->playlist_followable) return GEEZER_FAVOURITE_UNKNOWN;
    if (self->playlist_view) {
        if (self->playlist_view == self->playlists && entry && self->playlist_visible[entry - self->listing.entries])
            return GEEZER_FAVOURITE_YES;
    } else if ((self->listing.kind == GEEZER_ENTITY_PLAYLIST && self->listing.playlist_foreign && !g_strcmp0(self->path, path)) ||
               (self->search_playlists && g_hash_table_lookup(self->search_playlists, path))) {
        if (entry) return GEEZER_FAVOURITE_YES;
        if (self->playlist_membership_known) return GEEZER_FAVOURITE_NO;
    }
    return GEEZER_FAVOURITE_UNKNOWN;
}

static PlaylistJob *new_playlist_write(GeezerController *self, const gchar *playlist_path, const gchar *track_path,
                                       GeezerPlaylistAction action)
{
    if (self->playlist_write_cancel || self->shutting_down || self->session_mutating || !self->authenticated ||
        !self->account_id || (action != GEEZER_PLAYLIST_CREATE && !playlist_entity_path(playlist_path, "/playlist/")) ||
        (track_path && !playlist_entity_path(track_path, "/track/"))) return NULL;
    PlaylistJob *job = g_new0(PlaylistJob, 1);
    job->account_generation = self->account_generation;
    job->account_id = g_ref_string_acquire(self->account_id);
    job->config.arl = g_strdup(self->config.arl);
    job->track_path = g_strdup(track_path);
    job->playlist_path = g_strdup(playlist_path);
    job->action = action;
#ifdef GEEZER_TESTING
    job->transport = self->test_transport;
    job->transport_data = self->test_data;
#endif
    return job;
}

static gboolean start_playlist_write(GeezerController *self, PlaylistJob *job)
{
    if (!job) return FALSE;
    self->playlist_write_cancel = g_cancellable_new();
    if (job->action == GEEZER_PLAYLIST_ADD_TRACK || job->action == GEEZER_PLAYLIST_REMOVE_TRACK)
        self->playlist_edit = job;
    GTask *task = g_task_new(self, self->playlist_write_cancel, finish_playlist_job, NULL);
    g_task_set_task_data(task, job, playlist_job_free);
    g_task_run_in_thread(task, run_playlist_job);
    g_object_unref(task);
    return TRUE;
}

gboolean geezer_controller_edit_playlist_track(GeezerController *self, const gchar *playlist_path,
                                               const gchar *track_path, gboolean add)
{
    return track_path && start_playlist_write(self, new_playlist_write(self, playlist_path, track_path,
        add ? GEEZER_PLAYLIST_ADD_TRACK : GEEZER_PLAYLIST_REMOVE_TRACK));
}

const gchar *geezer_controller_deletable_playlist(GeezerController *self, const gchar *path)
{
    if (self->browsing || !playlist_entity_path(path, "/playlist/")) return NULL;
    if (self->listing.kind == GEEZER_ENTITY_PLAYLIST && self->listing.playlist_owned && !g_strcmp0(path, self->path))
        return self->listing.title ? self->listing.title : path;
    if (g_strcmp0(self->path, "/playlists") || !self->playlist_view || self->playlist_view != self->playlists) return NULL;
    for (gsize i = 0; i < self->listing.length; ++i) {
        const GeezerEntry *entry = &self->listing.entries[i];
        if (self->playlist_visible[i] && entry->playlist_owned && !g_strcmp0(entry->path, path)) return entry->title;
    }
    return NULL;
}

gboolean geezer_controller_manage_playlist(GeezerController *self, const gchar *path, GeezerPlaylistAction action)
{
    switch (action) {
    case GEEZER_PLAYLIST_DELETE:
        if (!geezer_controller_deletable_playlist(self, path)) return FALSE;
        break;
    case GEEZER_PLAYLIST_FOLLOW: case GEEZER_PLAYLIST_UNFOLLOW:
        if (geezer_controller_playlist_follow_state(self, path) !=
            (action == GEEZER_PLAYLIST_FOLLOW ? GEEZER_FAVOURITE_NO : GEEZER_FAVOURITE_YES)) return FALSE;
        break;
    default: return FALSE;
    }
    return start_playlist_write(self, new_playlist_write(self, path, NULL, action));
}

static gboolean start_playlist_creation(GeezerController *self, const gchar *title, const gchar *description,
                                        GeezerPlaylistVisibility visibility, const gchar *track_path, GPtrArray *queue_ids)
{
    PlaylistJob *job = new_playlist_write(self, NULL, track_path, GEEZER_PLAYLIST_CREATE);
    if (job) {
        job->title = g_strdup(title);
        job->description = g_strdup(description);
        job->visibility = visibility;
        if (queue_ids) job->queue_ids = g_ptr_array_ref(queue_ids);
    }
    return start_playlist_write(self, job);
}

gboolean geezer_controller_create_playlist(GeezerController *self, const gchar *title, const gchar *description,
                                          GeezerPlaylistVisibility visibility, const gchar *track_path)
{
    return start_playlist_creation(self, title, description, visibility, track_path, NULL);
}

struct _GeezerQueuePlaylist {
    GPtrArray *ids;
    gchar *account_id;
    guint64 auth_generation;
};

void geezer_queue_playlist_free(GeezerQueuePlaylist *snapshot)
{
    g_ptr_array_unref(snapshot->ids);
    g_ref_string_release(snapshot->account_id);
    g_free(snapshot);
}

GeezerQueuePlaylist *geezer_controller_queue_playlist(GeezerController *self, guint *count, guint *repeats, GError **error)
{
    guint64 generation = self->auth_generation;
    sync_transition(self);
    if (self->shutting_down || self->session_mutating || self->transitioning || self->changing_next ||
        self->account_cancel || generation != self->auth_generation || !self->authenticated ||
        !self->queue->len || self->playlist_write_cancel) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "The queue is not available to save right now.");
        return NULL;
    }
    guint first = self->cursor < self->queue->len ? self->cursor : 0;
    g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GHashTable) seen = g_hash_table_new(g_str_hash, g_str_equal);
    for (guint i = first; i < self->queue->len; ++i) {
        const QueueItem *item = g_ptr_array_index(self->queue, i);
        gchar *id = item->item.source_track_id;
        if (g_strcmp0(item->account_id, self->account_id) || !geezer_service_playlist_track_id_valid(id)) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Some tracks couldn’t be verified for this account.");
            return NULL;
        }
        if (!g_hash_table_add(seen, id)) continue;
        if (ids->len == GEEZER_PLAYLIST_EDIT_LIMIT) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Geezer can save up to 1,000 distinct tracks at once.");
            return NULL;
        }
        g_ptr_array_add(ids, g_strdup(id));
    }
    *count = ids->len;
    *repeats = self->queue->len - first - ids->len;
    GeezerQueuePlaylist *snapshot = g_new(GeezerQueuePlaylist, 1);
    snapshot->ids = g_steal_pointer(&ids);
    snapshot->account_id = g_ref_string_acquire(self->account_id);
    snapshot->auth_generation = generation;
    return snapshot;
}

gboolean geezer_controller_save_queue_playlist(GeezerController *self, const GeezerQueuePlaylist *snapshot,
                                               const gchar *title, const gchar *description, GeezerPlaylistVisibility visibility)
{
    if (!snapshot || snapshot->auth_generation != self->auth_generation ||
        g_strcmp0(snapshot->account_id, self->account_id)) return FALSE;
    return start_playlist_creation(self, title, description, visibility, NULL, snapshot->ids);
}

static void favourite_job_free(gpointer data)
{
    FavouriteJob *job = data;
    geezer_config_clear(&job->config);
    g_free(job->path);
    g_clear_pointer(&job->snapshot, g_hash_table_unref);
    g_free(job);
}

static FavouriteJob *new_favourite_job(GeezerController *self)
{
    FavouriteJob *job = g_new0(FavouriteJob, 1);
    job->account_generation = self->account_generation;
    job->generation = self->favourite_generation;
    job->config.arl = g_strdup(self->config.arl);
    g_strlcpy(job->config.active_id, self->account_id, sizeof job->config.active_id);
#ifdef GEEZER_TESTING
    job->test_favourite_options = self->test_favourite_options;
    job->test_transport = self->test_transport;
    job->test_data = self->test_data;
#endif
    return job;
}

static void reset_favourites(GeezerController *self)
{
    ++self->favourite_generation;
    cancel(&self->favourite_cancel);
    g_queue_clear_full(&self->favourite_writes, favourite_job_free);
    g_hash_table_remove_all(self->favourites);
    g_hash_table_remove_all(self->favourite_pending);
    g_hash_table_remove_all(self->favourite_unknown);
    g_clear_pointer(&self->favourites_error, g_free);
    self->favourites_ready = self->favourite_refresh_pending = FALSE;
    /* Keep the active slot until completion delivery, even after account
     * cancellation. A dispatched write cannot be rolled back locally, and
     * repeated account changes must not accumulate overlapping workers. */
}

static gboolean current_favourite_job(GeezerController *self, const FavouriteJob *job)
{
    return !self->shutting_down && self->authenticated &&
        job->account_generation == self->account_generation &&
        job->generation == self->favourite_generation;
}

static void run_favourite_job(GTask *task, gpointer source, gpointer data,
                              GCancellable *cancellable)
{
    (void)source;
    FavouriteJob *job = data;
    GError *error = NULL;
    GeezerService *service = geezer_service_new(job->config.arl, NULL, job->config.active_id, cancellable);
#ifdef GEEZER_TESTING
    if (service) geezer_service_test_write_options(service, job->test_favourite_options);
    if (service && job->test_transport)
        geezer_service_test_set_transport(service, job->test_transport, job->test_data);
#endif
    gboolean ok;
    if (job->path) {
        ok = geezer_service_set_favourite(service, job->path, job->favourite, &job->dispatched, &error);
    } else {
        job->snapshot = geezer_service_favourites(service, &error);
        ok = job->snapshot != NULL;
    }
    geezer_service_free(service);
    if (ok) g_task_return_boolean(task, TRUE);
    else g_task_return_error(task, error ? error : g_error_new_literal(G_IO_ERROR, G_IO_ERROR_FAILED,
        "Deezer favourites could not be confirmed."));
}

static void finish_favourite_job(GObject *source, GAsyncResult *result, gpointer unused)
{
    (void)unused;
    GeezerController *self = GEEZER_CONTROLLER(source);
    GTask *task = G_TASK(result);
    FavouriteJob *job = g_task_get_task_data(task);
    GError *error = NULL;
    gboolean ok = g_task_propagate_boolean(task, &error);
    g_assert_true(self->favourite_active == job);
    self->favourite_active = NULL;
    g_clear_object(&self->favourite_cancel);
    gboolean current = current_favourite_job(self, job);
    gchar *notice = NULL;
    if (current && job->path) {
        g_hash_table_remove(self->favourite_pending, job->path);
        /* Even an unconfirmed dispatched write may have shifted offsets. */
        if (job->dispatched) invalidate_library(self, favourite_kind(job->path));
        if (ok) {
            if (job->favourite) g_hash_table_add(self->favourites, g_strdup(job->path));
            else g_hash_table_remove(self->favourites, job->path);
            g_hash_table_remove(self->favourite_unknown, job->path);
        } else if (!job->dispatched) {
            notice = g_strdup(error ? error->message : "The favourite change was not sent.");
        } else {
            /* The server may have applied a write before its response was
             * lost. Do not present the old value as an authoritative rollback. */
            g_hash_table_add(self->favourite_unknown, g_strdup(job->path));
            self->favourite_refresh_pending = TRUE;
            notice = g_strdup_printf("%s The change may already have reached Deezer; refreshing favourites to check.",
                error ? error->message : "The favourite change could not be confirmed.");
        }
    } else if (current) {
        g_clear_pointer(&self->favourites_error, g_free);
        if (ok) {
            reconcile_library(self, job->snapshot);
            g_hash_table_unref(self->favourites);
            self->favourites = g_steal_pointer(&job->snapshot);
            g_hash_table_remove_all(self->favourite_unknown);
            self->favourites_ready = TRUE;
        } else {
            self->favourites_error = g_strdup(error ? error->message : "Favourites could not be loaded.");
            notice = g_strdup(self->favourites_error);
        }
    }
    g_clear_error(&error);
    /* Advance before emitting signals. Reentrant user actions join the same
     * bounded lane rather than bypassing older accepted writes. */
    start_favourite_job(self);
    if (current && current_favourite_job(self, job)) {
        g_signal_emit(self, signals[FAVOURITES_CHANGED], 0);
        if (notice && current_favourite_job(self, job)) report(self, notice);
        if (ok && !job->path && current_favourite_job(self, job))
            g_signal_emit(self, signals[FAVOURITES_REFRESHED], 0);
    }
    g_free(notice);
}

static void start_favourite_job(GeezerController *self)
{
    if (self->shutting_down || !self->authenticated || self->favourite_active) return;
    FavouriteJob *job = g_queue_pop_head(&self->favourite_writes);
    if (!job && self->favourite_refresh_pending) {
        job = new_favourite_job(self);
        self->favourite_refresh_pending = FALSE;
    }
    if (!job) return;
    self->favourite_active = job;
    self->favourite_cancel = g_cancellable_new();
    GTask *task = g_task_new(self, self->favourite_cancel, finish_favourite_job, NULL);
    g_task_set_task_data(task, job, favourite_job_free);
    /* A refresh ahead of this accepted write may have increased membership
     * since admission. Recheck before dispatch rather than exceed the cache
     * bound or discard an already confirmed remote change. */
    if (job->path && job->favourite && !g_hash_table_contains(self->favourites, job->path) &&
        g_hash_table_size(self->favourites) >= GEEZER_FAVOURITES_MAX_ITEMS) {
        g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_NO_SPACE,
            "Favourites reached the %u-entry limit while refreshing. This change was not sent to Deezer.",
            GEEZER_FAVOURITES_MAX_ITEMS);
    } else g_task_run_in_thread(task, run_favourite_job);
    g_object_unref(task);
}

static GeezerFavouriteState favourite_state(GeezerController *self, const gchar *canonical)
{
    if (!canonical || !self->authenticated || !self->favourites_ready ||
        g_hash_table_contains(self->favourite_unknown, canonical)) return GEEZER_FAVOURITE_UNKNOWN;
    return g_hash_table_contains(self->favourites, canonical) ? GEEZER_FAVOURITE_YES : GEEZER_FAVOURITE_NO;
}

GeezerFavouriteState geezer_controller_favourite_state(GeezerController *self, const gchar *path)
{
    gchar *canonical = geezer_service_favourite_path(path);
    GeezerFavouriteState state = favourite_state(self, canonical);
    g_free(canonical);
    return state;
}

gboolean geezer_controller_favourite_pending(GeezerController *self, const gchar *path)
{
    gchar *canonical = geezer_service_favourite_path(path);
    gboolean pending = canonical && g_hash_table_contains(self->favourite_pending, canonical);
    g_free(canonical);
    return pending;
}

gboolean geezer_controller_set_favourite(GeezerController *self, const gchar *path, gboolean favourite)
{
    if (self->shutting_down || self->session_mutating) return FALSE;
    gchar *canonical = geezer_service_favourite_path(path);
    GeezerFavouriteState state = favourite_state(self, canonical);
    if (!canonical || state == GEEZER_FAVOURITE_UNKNOWN) {
        report(self, !canonical ? "Only Deezer tracks, albums and artists can be favourites." :
            "Refresh favourites after connecting your account before making this change.");
        g_free(canonical);
        return FALSE;
    }
    favourite = !!favourite;
    if (g_hash_table_contains(self->favourite_pending, canonical) ||
        (state == GEEZER_FAVOURITE_YES) == favourite) {
        g_free(canonical);
        return FALSE;
    }
    guint pending = g_hash_table_size(self->favourite_pending), additions = 0;
    GHashTableIter iter;
    gpointer value;
    g_hash_table_iter_init(&iter, self->favourite_pending);
    while (g_hash_table_iter_next(&iter, NULL, &value))
        if (GPOINTER_TO_INT(value) == 2) ++additions;
    if (pending + g_hash_table_size(self->favourite_unknown) >= GEEZER_FAVOURITES_MAX_PENDING_WRITES ||
        (favourite && g_hash_table_size(self->favourites) + additions >= GEEZER_FAVOURITES_MAX_ITEMS)) {
        report(self, "The favourites operation limit has been reached. Wait for pending changes or refresh and try again.");
        g_free(canonical);
        return FALSE;
    }
    FavouriteJob *job = new_favourite_job(self);
    job->path = canonical;
    job->favourite = favourite;
    g_hash_table_insert(self->favourite_pending, g_strdup(canonical), GINT_TO_POINTER(favourite ? 2 : 1));
    g_queue_push_tail(&self->favourite_writes, job);
    start_favourite_job(self);
    g_signal_emit(self, signals[FAVOURITES_CHANGED], 0);
    return TRUE;
}

void geezer_controller_refresh_favourites(GeezerController *self)
{
    if (self->shutting_down || !self->authenticated || self->favourite_refresh_pending ||
        (self->favourite_active && !self->favourite_active->path &&
         current_favourite_job(self, self->favourite_active))) return;
    self->favourite_refresh_pending = TRUE;
    g_clear_pointer(&self->favourites_error, g_free);
    start_favourite_job(self);
    g_signal_emit(self, signals[FAVOURITES_CHANGED], 0);
}

gboolean geezer_controller_refreshing_favourites(GeezerController *self)
{
    return self->favourite_refresh_pending || (self->favourite_active &&
        !self->favourite_active->path && current_favourite_job(self, self->favourite_active));
}

const gchar *geezer_controller_favourites_error(GeezerController *self)
{ return self->favourites_error; }

const GeezerConfig *geezer_controller_config(GeezerController *s) { return &s->config; }
void geezer_controller_equaliser_saved(GeezerController *s, const GeezerEqualiser *eq) { geezer_equaliser_assign(&s->config.equaliser, eq); }
void geezer_controller_set_normalise_volume(GeezerController *s, gboolean enabled)
{
    s->config.normalise_volume = !!enabled;
    geezer_player_set_normalise_volume(s->player, enabled);
}
void geezer_controller_set_color_style(GeezerController *s, GeezerColorStyle style) { s->config.color_style = style; }
void geezer_controller_set_accent_color(GeezerController *s, guint value)
{
    g_return_if_fail(value < G_N_ELEMENTS(geezer_accent_names) - 1);
    s->config.accent_color = value;
}
void geezer_controller_set_quit_on_close(GeezerController *s, gboolean quit) { s->config.quit_on_close = quit; }
void geezer_controller_set_show_lyrics(GeezerController *s, gboolean show)
{
    if (s->config.show_lyrics == show) return;
    s->config.show_lyrics = show;
    g_signal_emit(s, signals[CONFIG_CHANGED], 0);
}

void geezer_controller_set_send_listening_history(GeezerController *s, gboolean send)
{
    /* Adopt any already-playing successor while reporting is still off. */
    if (send && s->config.disable_listening_history) {
        guint64 account = s->account_generation;
        sync_transition(s);
        if (s->shutting_down || account != s->account_generation) return;
    }
    s->config.disable_listening_history = !send;
    geezer_listening_set_account(s->listening, &s->config, s->account_id);
}
void geezer_controller_set_queue_continuation(GeezerController *s, gboolean enabled)
{
    if (s->shutting_down || s->config.queue_continuation == !!enabled) return;
    s->config.queue_continuation = !!enabled;
    if (!enabled) clear_heard(s);
    sync_transition(s);
    if (s->shutting_down || s->config.queue_continuation != !!enabled) return;
    if (!enabled) {
        if (s->refilling) stop_playback(s, TRUE);
        if (!s->config.queue_continuation && s->next_token && s->repeat != GEEZER_REPEAT_TRACK && generated_next(s))
            invalidate_preparation(s);
        if (!s->config.queue_continuation) prune_generated(s, FALSE);
    } else if (s->loaded_serial) {
        GeezerListeningSnapshot now;
        geezer_player_listening_snapshot(s->player, &now);
        begin_heard(s, &now, now.listened_us);
    }
    changed(s);
}

void geezer_controller_set_quality(GeezerController *s, GeezerQuality quality)
{
    g_return_if_fail((guint)quality < GEEZER_QUALITY_COUNT);
    g_free(s->config.quality);
    s->config.quality = g_strdup(geezer_quality_name(quality));
}
guint geezer_controller_quality_limits(GeezerController *s) { return s->quality_limits; }
GeezerQuality geezer_controller_effective_quality(GeezerController *s)
{
    GeezerQuality stored = geezer_quality_from_name(s->config.quality);
    if ((guint)stored >= GEEZER_QUALITY_COUNT || (s->quality_limits & (1u << stored)))
        return GEEZER_QUALITY_128;
    return stored;
}
gboolean geezer_controller_authenticated(GeezerController *s) { return s->authenticated; }
const gchar *geezer_controller_account_id(GeezerController *s) { return s->account_id; }
const gchar *geezer_controller_account_name(GeezerController *s) { return s->account_name; }
const gchar *geezer_controller_account_art_uri(GeezerController *s) { return s->account_art_uri; }
const GeezerListing *geezer_controller_listing(GeezerController *s) { return &s->listing; }
guint64 geezer_controller_listing_generation(GeezerController *s) { return s->listing_generation; }
const gchar *geezer_controller_path(GeezerController *s) { return s->path; }
gboolean geezer_controller_browsing(GeezerController *s) { return s->browsing; }
const GeezerListing *geezer_controller_suggestions(GeezerController *s) { return &s->suggestions; }
const gchar *geezer_controller_suggestion_query(GeezerController *s) { return s->suggestion_query; }
GeezerSearchFilter geezer_controller_suggestion_filter(GeezerController *s) { return s->suggestion_filter; }
const gchar *geezer_controller_suggestion_error(GeezerController *s) { return s->suggestion_error; }
gboolean geezer_controller_suggesting(GeezerController *s) { return s->suggesting; }
gboolean geezer_controller_loading_continuation(GeezerController *s) { return s->continuation_cancel != NULL; }
gboolean geezer_controller_finding_page(GeezerController *s) { return s->find_pages != 0; }
GPtrArray *geezer_controller_queue(GeezerController *s) { return s->queue; }
guint geezer_controller_current_index(GeezerController *s) { return s->cursor; }
GeezerPlayer *geezer_controller_player(GeezerController *s) { return s->player; }
GeezerPlayerState geezer_controller_state(GeezerController *s)
{
    if (!s->active && s->replacing) return s->replacement_state;
    if (!s->active) return s->resume_serial ? GEEZER_PLAYER_PAUSED : GEEZER_PLAYER_STOPPED;
    if (s->paused) return GEEZER_PLAYER_PAUSED;
    return GEEZER_PLAYER_PLAYING;
}
guint64 geezer_controller_queue_revision(GeezerController *s) { return s->queue_revision; }
gboolean geezer_controller_active(GeezerController *s)
{ return s->active || (s->replacing && s->replacement_state != GEEZER_PLAYER_STOPPED); }
gboolean geezer_controller_loading(GeezerController *s)
{ return s->collecting || geezer_controller_current_loading(s); }
gboolean geezer_controller_current_loading(GeezerController *s)
{ return !s->preload_timeout && (s->resolving || geezer_player_get_loading(s->player)); }
GeezerQueueItem *geezer_controller_current(GeezerController *s)
{ return s->cursor < s->queue->len ? g_ptr_array_index(s->queue, s->cursor) : NULL; }
const gchar *geezer_controller_source_path(GeezerController *s)
{
    GeezerQueueItem *item = geezer_controller_current(s);
    return item ? item->source_path : NULL;
}
const gchar *geezer_controller_source_title(GeezerController *s)
{
    GeezerQueueItem *item = geezer_controller_current(s);
    return item ? item->source_title : NULL;
}

GeezerPlayerState geezer_controller_source_state(GeezerController *s)
{
    const GeezerQueueItem *item = geezer_controller_current(s);
    if (!item || s->shutting_down || s->session_mutating || s->waiting_next) return GEEZER_PLAYER_STOPPED;
    if (!s->active) return item->serial == s->resume_serial ? GEEZER_PLAYER_PAUSED : GEEZER_PLAYER_STOPPED;
    return !s->resolving && item->serial == s->loaded_serial ? geezer_player_get_state(s->player) : GEEZER_PLAYER_STOPPED;
}

static gint64 pending_position(GeezerController *s)
{
    GeezerQueueItem *item = geezer_controller_current(s);
    return item && item->serial == s->resume_serial ? s->resume_position : 0;
}

static gint64 item_duration(GeezerQueueItem *item)
{
    gint64 measured = ((QueueItem *)item)->measured_duration;
    return measured > 0 ? measured : item->track->duration_us;
}

/* The committed queue can outlive, or precede, a player load. In particular
 * an in-flight replacement's Play intent doesn't belong to the old cursor.
 * Player getters retain the outgoing sample until sync_transition promotes B. */
static gboolean session_progress(GeezerController *s, gboolean for_snapshot, gint64 *position, gint64 *duration)
{
    GeezerQueueItem *item = geezer_controller_current(s);
    *position = 0;
    *duration = item ? item_duration(item) : 0;
    if (!item || s->waiting_next) return FALSE;
    if (!s->active || s->resolving) {
        *position = pending_position(s);
        return s->resolving || s->resume_serial == item->serial;
    }
    if (geezer_player_get_state(s->player) == GEEZER_PLAYER_STOPPED) return FALSE;
    if (s->loaded_serial != item->serial ||
        (s->resume_serial == item->serial && geezer_player_get_loading(s->player))) {
        *position = pending_position(s);
    } else {
        *position = for_snapshot ? geezer_player_get_resume_position(s->player) :
            MAX((gint64)0, geezer_player_get_position(s->player));
        gint64 measured = geezer_player_get_duration(s->player);
        if (measured > 0) *duration = measured;
    }
    return TRUE;
}

gint64 geezer_controller_position(GeezerController *s)
{
    gint64 position, duration;
    session_progress(s, FALSE, &position, &duration);
    return position;
}

gint64 geezer_controller_duration(GeezerController *s)
{
    gint64 position, duration;
    session_progress(s, FALSE, &position, &duration);
    return duration;
}

/* Source captions can be shared by every row of a large collection. Bound
 * bytes before duplicating them into the independently owned snapshot. An
 * oversized optional field is omitted; a missing identity fails validation. */
static gboolean snapshot_text(gchar **out, const gchar *text, gsize limit, gsize *remaining)
{
    if (!text) return TRUE;
    gsize n = 0;
    while (n <= limit && text[n]) ++n;
    if (n > limit) return TRUE;
    if (n + 1 > *remaining) return FALSE;
    *remaining -= n + 1;
    *out = g_memdup2(text, n + 1);
    return TRUE;
}

gboolean geezer_controller_has_session(GeezerController *s)
{
    return s->session_committed;
}

GeezerSession *geezer_controller_snapshot(GeezerController *s)
{
    sync_transition(s);
    if (s->session_mutating || s->shutting_down || s->transitioning || s->changing_next ||
        (!s->account_id && !s->queue->len)) return NULL;

    GeezerSession *session = geezer_session_new();
    session->cursor = G_MAXUINT;
    gint64 duration;
    session->resumable = session_progress(s, TRUE, &session->position_us, &duration);
    session->shuffle = s->shuffled;
    session->flow = s->flow_path != NULL;
    if (s->flow_path && strcmp(s->flow_path, "/flow")) session->flow_path = g_strdup(s->flow_path);
    session->repeat = s->repeat;
    gsize remaining = GEEZER_SESSION_MAX_BYTES;
    /* After a transient verification failure, only previously verified rows
     * can still establish the owner. Never infer one from a configured ID. */
    const gchar *owner = s->account_id;
    for (guint i = 0; i < s->queue->len; ++i) {
        GeezerQueueItem *q = g_ptr_array_index(s->queue, i);
        /* Do not turn a disposable radio tail into explicit user entries on
         * restore. The current bookmark and every explicit occurrence survive. */
        if (i == s->cursor) session->cursor = session->items->len;
        else if (((QueueItem *)q)->generated) continue;
        const GeezerTrack *t = q->track;
        const gchar *collected_as = ((QueueItem *)q)->account_id;
        if (!collected_as || (owner && strcmp(owner, collected_as))) goto unsafe;
        owner = collected_as;
        GeezerSessionItem *item = g_new0(GeezerSessionItem, 1);
        g_ptr_array_add(session->items, item);
        gchar cover_id[33];
        if (!snapshot_text(&item->cover_id, geezer_service_cover_id(t->art_uri, cover_id), 32, &remaining) ||
            !snapshot_text(&item->id, q->source_track_id, 32, &remaining) ||
            !snapshot_text(&item->title, t->title, GEEZER_SESSION_MAX_TEXT, &remaining) ||
            !snapshot_text(&item->artist, t->artist, GEEZER_SESSION_MAX_TEXT, &remaining) ||
            !snapshot_text(&item->album, t->album, GEEZER_SESSION_MAX_TEXT, &remaining) ||
            !snapshot_text(&item->artist_path, t->artist_path, GEEZER_SESSION_MAX_TEXT, &remaining) ||
            !snapshot_text(&item->album_path, t->album_path, GEEZER_SESSION_MAX_TEXT, &remaining) ||
            !snapshot_text(&item->source_path, q->source_path, GEEZER_SESSION_MAX_TEXT, &remaining) ||
            !snapshot_text(&item->source_title, q->source_title, GEEZER_SESSION_MAX_TEXT, &remaining)) goto too_large;
        item->serial = q->serial;
        item->source_position = q->source_position;
        item->source_occurrence = q->source_occurrence;
        item->duration_us = i == s->cursor ? duration : item_duration(q);
    }
    if (!snapshot_text(&session->account_id, owner, 32, &remaining)) goto too_large;
    if (!geezer_session_valid(session)) goto unsafe;
    return session;
too_large:
    g_message("Geezer could not capture playback: queue text exceeds the session size limit.");
unsafe:
    geezer_session_free(session);
    return NULL;
}

gboolean geezer_controller_restore_session(GeezerController *s, const GeezerSession *session)
{
    if (s->restore_blocked || s->session_mutating || s->shutting_down ||
        !s->account_id || !geezer_session_valid(session) || g_strcmp0(session->account_id, s->account_id)) return FALSE;

    s->restore_blocked = s->session_committed = TRUE;
    for (guint i = 0; i < session->items->len; ++i) {
        const GeezerSessionItem *item = g_ptr_array_index(session->items, i);
        GeezerQueueItem *q = queue_item_new();
        q->serial = item->serial;
        s->serial = MAX(s->serial, item->serial);
        q->source_track_id = g_strdup(item->id);
        q->source_position = item->source_position;
        q->source_occurrence = item->source_occurrence;
        if (item->source_path) q->source_path = g_ref_string_new_intern(item->source_path);
        if (item->source_title) q->source_title = g_ref_string_new_intern(item->source_title);
        ((QueueItem *)q)->account_id = g_ref_string_acquire(s->account_id);
        GeezerTrack *t = q->track = g_new0(GeezerTrack, 1);
        t->id = g_strdup(item->id);
        t->title = g_strdup(item->title);
        t->artist = g_strdup(item->artist);
        t->album = g_strdup(item->album);
        t->art_uri = geezer_service_cover_uri(item->cover_id);
        t->artist_path = g_strdup(item->artist_path);
        t->album_path = g_strdup(item->album_path);
        t->duration_us = item->duration_us;
        g_ptr_array_add(s->queue, q);
    }
    if (s->serial > G_MAXINT64) {
        /* A valid imported uint64 may even be UINT64_MAX. Give those entries
         * headroom before exposing them; rank by OLD serial, not by shuffled
         * playback order, so unshuffle and future insertions stay correct. */
        GeezerQueueItem **ordered = g_memdup2(s->queue->pdata, s->queue->len * sizeof *ordered);
        qsort(ordered, s->queue->len, sizeof *ordered, by_serial);
        for (guint i = 0; i < s->queue->len; ++i) ordered[i]->serial = i + 1;
        g_free(ordered);
        s->serial = s->queue->len;
    }
    s->cursor = session->cursor;
    if (!s->shuffle_edited) s->shuffled = session->shuffle;
    else if (s->shuffled != session->shuffle) order_future(s);
    if (!s->repeat_edited) s->repeat = session->repeat;
    if (session->resumable && s->cursor != G_MAXUINT) {
        s->resume_serial = geezer_controller_current(s)->serial;
        s->resume_position = session->position_us;
        /* The five-minute budget is a resource limit, not a provider URL lifetime. */
        if (!g_network_monitor_get_network_metered(g_network_monitor_get_default())) {
            s->preload_timeout = g_timeout_add_seconds(5 * 60, expire_preload, s);
            resolve_current(s, geezer_controller_current(s), FALSE);
        }
    }
    if (session->flow) s->flow_path = g_strdup(session->flow_path ? session->flow_path : "/flow");
    ++s->queue_revision;
    changed(s);
    return TRUE;
}

/* A path and offset can recur before a cancelled continuation is delivered. */
static void cancel_continuation(GeezerController *self)
{
    ++self->continuation_generation;
    cancel(&self->continuation_cancel);
    self->find_pages = 0;
    ReadLane *lane = &self->reads[READ_PAGE];
    if (lane->pending && (lane->pending->kind == JOB_RELEASES || lane->pending->find_entries))
        clear_pending_read(self, lane);
}

GeezerService *geezer_controller_account_service(GeezerController *self, const gchar *arl, GCancellable *cancel)
{
    if (self->shutting_down) return NULL;
    GeezerService *service = geezer_service_new(arl, NULL, NULL, cancel);
#ifdef GEEZER_TESTING
    if (service && self->test_transport)
        geezer_service_test_set_transport(service, self->test_transport, self->test_data);
#endif
    return service;
}

gboolean geezer_controller_can_switch(GeezerController *self)
{
    if (self->shutting_down || self->session_mutating || self->transitioning || self->changing_next ||
        self->account_cancel || self->playlist_write_cancel || self->profile_writing ||
        g_hash_table_size(self->favourite_pending) || self->pending_appends.length ||
        self->waiting_next || geezer_controller_loading(self)) return FALSE;
    /* The engine may already have stopped with EOS/error awaiting delivery. */
    return !self->active || (self->loaded_serial && !geezer_player_get_seek_pending(self->player) &&
                             geezer_player_get_state(self->player) != GEEZER_PLAYER_STOPPED);
}

void geezer_controller_hold_session(GeezerController *self, gboolean hold)
{
    g_return_if_fail(self->session_mutating == (hold ? 0u : 1u));
    self->session_mutating = hold;
}

void geezer_controller_connect_selected(GeezerController *self, const GeezerConfig *profile)
{
    if (self->shutting_down || self->account_id || !*profile->active_id ||
        strcmp(self->config.active_id, profile->active_id)) return;
    g_free(self->config.arl); /* The global config starts with an empty credential. */
    self->config.arl = g_strdup(profile->arl);
    geezer_controller_set_quality(self, geezer_quality_from_name(profile->quality));
    self->config.show_lyrics = profile->show_lyrics;
    geezer_controller_set_send_listening_history(self, !profile->disable_listening_history);
    geezer_controller_authenticate(self);
}

static void install_account(GeezerController *self, const GeezerConfig *config, const gchar *id,
                            const gchar *name, const gchar *art_uri, guint quality_limits)
{
    if (self->shutting_down || self->activating) return;
    gboolean renewal = id && !g_strcmp0(id, self->account_id);
    gchar *new_name = id ? g_strdup(name) : NULL;
    gchar *new_art = id ? g_strdup(art_uri) : NULL;
    GeezerConfig replacement = {0};
    copy_config(&replacement, config);
    self->activating = TRUE;
    ++self->session_mutating;
    guint64 generation = ++self->auth_generation;
    if (!renewal) {
        ++self->account_generation;
        /* Forget the occurrence before Stop can synchronously finish it. Even
         * identical credentials must not share reports across listeners. */
        geezer_listening_set_account(self->listening, &self->config, NULL);
        self->active = FALSE;
        stop_playback(self, TRUE);
        self->restore_blocked = self->session_committed = FALSE;
        self->shuffle_edited = self->repeat_edited = FALSE;
        self->resume_position = 0;
        g_clear_pointer(&self->flow_path, g_free);
        self->shuffled = self->tail_suppressed = FALSE;
        self->repeat = GEEZER_REPEAT_NONE;
        g_clear_pointer(&self->radio_artist, g_free);
        clear_heard(self);
        g_ptr_array_set_size(self->queue, 0);
        ++self->queue_revision;
        self->cursor = G_MAXUINT;
    }
    /* Renewal keeps the same queue and playback generation, including any
     * prepared successor. All account views still need fresh credentials. */
    invalidate_account_views(self);
    cancel(&self->account_cancel);
    cancel(&self->browse_cancel);
    cancel_continuation(self);
    reset_read_lanes(self, renewal);
    reset_favourites(self);
    clear_listing(self);
    ++self->listing_generation;
    g_free(self->path);
    self->path = g_strdup("/");
    take_identity(self, id ? g_ref_string_new(id) : NULL, new_name, new_art, quality_limits);
    geezer_config_clear(&self->config);
    self->config = replacement;
    geezer_player_set_normalise_volume(self->player, replacement.normalise_volume);
    geezer_listening_set_account(self->listening, &self->config, self->account_id);
    --self->session_mutating;
    self->activating = FALSE;

    /* Observers may synchronously activate another account or quit. */
    const guint updates[] = {CONFIG_CHANGED, LISTING_CHANGED, SUGGESTIONS_CHANGED, FAVOURITES_CHANGED};
    for (guint i = 0; i < G_N_ELEMENTS(updates); ++i) {
        g_signal_emit(self, signals[updates[i]], 0);
        if (self->shutting_down || generation != self->auth_generation) return;
    }
    announce_account(self);
    if (generation == self->auth_generation) changed(self);
}

void geezer_controller_activate_account(GeezerController *self, const GeezerConfig *config,
                                        const gchar *name, const gchar *art_uri, guint quality_limits)
{
    GeezerConfig profile = *config;
    if (!*profile.active_id) profile.arl = NULL;
    install_account(self, &profile, *profile.active_id ? profile.active_id : NULL, name, art_uri, quality_limits);
}

void geezer_controller_authenticate(GeezerController *self)
{
    if (self->shutting_down) return;
    if (!geezer_config_valid_arl(self->config.arl)) {
        report(self, "Enter a valid ARL in Account to connect to Deezer.");
        return;
    }
    Job *job = new_job(self, JOB_AUTH);
    job->generation = ++self->auth_generation;
    submit(self, job, &self->account_cancel);
}

void geezer_controller_cancel_browse(GeezerController *self)
{
    if (!self->browsing && !self->playlist_page_size) return;
    self->playlist_page_size = 0;
    ++self->browse_generation;
    cancel(&self->browse_cancel);
    clear_pending_read(self, &self->reads[READ_PAGE]);
    self->browsing = FALSE;
    changed(self);
}

static void browse_page(GeezerController *self, const gchar *path, gboolean more, gboolean restore,
                        gsize entries, gsize releases, GeezerReleaseOrder order)
{
    if (self->shutting_down || self->session_mutating || !path || (guint)order >= GEEZER_RELEASE_ORDER_COUNT) return;
    if (!self->authenticated) { report(self, "Connect your account to browse Deezer."); return; }
    if (more && (!self->listing.has_more || self->browsing)) return;
    if (more && !self->listing.edited && self->listing.length >= GEEZER_BROWSE_LIMIT) {
        report(self, "This view has reached its 10,000-item limit. Narrow your search."); return;
    }
    /* A suggestion's borrowed path may be the caller's input. Copy it before
     * clearing the model; a suggestions-changed handler can also shut us down. */
    g_autofree gchar *destination = geezer_controller_collection_path(more ? self->path : path);
    guint64 navigation = ++self->browse_generation;
    self->playlist_page_size = 0;
    if (!more || self->listing.edited) geezer_controller_cancel_suggestions(self);
    if (self->shutting_down || !self->authenticated || navigation != self->browse_generation) return;
    /* Invalidate continuations when navigation starts, even if the
     * replacement page is slow or later fails. */
    if (!more) clear_page_extras(self);
    cancel_continuation(self);
    if (g_str_equal(destination, "/playlists")) {
        cancel(&self->browse_cancel);
        clear_pending_read(self, &self->reads[READ_PAGE]);
        if (more && self->listing.buffered && !self->listing.edited && !self->playlists) {
            publish_buffered_rows(self, MIN((gsize)50, self->listing.buffered - self->listing.length));
            return;
        }
        gsize count = more ? MIN(GEEZER_BROWSE_LIMIT, geezer_listing_loaded_count(&self->listing) + 50) :
            CLAMP(entries, (gsize)50, GEEZER_BROWSE_LIMIT);
        if (!more && self->listing.buffered) self->listing.edited = TRUE; /* Even if Refresh fails. */
        if (!more || !self->playlist_view) request_playlists(self);
        if (self->playlists_cancel) self->playlist_page_size = count;
        if (self->playlists) publish_playlist_page(self, count, more);
        else { self->browsing = TRUE; changed(self); }
        return;
    }
    if (more && !self->listing.edited && self->listing.saved_total && !strcmp(destination, "/artists")) {
        publish_buffered_rows(self, MIN((gsize)50, self->listing.saved_total - self->listing.length));
        return;
    }
    Job *job = new_job(self, JOB_BROWSE);
    job->generation = navigation;
    job->path = g_steal_pointer(&destination);
    job->source_title = source_title_hint(self, job->path);
    job->offset = more ? self->listing.length : 0;
    job->append = more;
    /* Refresh the same artist in the displayed order. New destinations have
     * no prior selection; history supplies its saved order explicitly. */
    job->release_order = !restore && g_str_equal(job->path, self->path) ? self->listing.release_order : order;
    job->restore = restore;
    job->restore_entries = CLAMP(entries, browse_page_size(job->path), GEEZER_BROWSE_LIMIT);
    job->restore_releases = MIN(releases, GEEZER_ARTIST_RELEASE_LIMIT);
    gint kind = library_kind(job->path);
    if (kind >= 0) job->library_epoch = self->library_epoch[kind];
    if (more && self->listing.edited) {
        /* Refresh rebuilds an edited prefix instead of trusting shifted offsets. */
        job->append = FALSE;
        job->restore = TRUE;
        job->offset = 0;
        job->restore_entries = MIN(GEEZER_BROWSE_LIMIT, self->listing.length + 50);
    }
    if (job->append && self->listing.saved_total) {
        /* The live page remains intact if the user cancels or navigates away.
         * Only the next batch's paths cross into the enrichment worker. */
        job->saved_album_page = TRUE;
        job->listing.length = MIN((gsize)50, self->listing.saved_total - job->offset);
        job->listing.entries = g_new0(GeezerEntry, job->listing.length);
        for (gsize i = 0; i < job->listing.length; ++i)
            job->listing.entries[i].path = g_strdup(self->listing.entries[job->offset + i].path);
    }
    self->browsing = TRUE;
    submit(self, job, &self->browse_cancel);
    changed(self);
}

void geezer_controller_browse(GeezerController *self, const gchar *path, gboolean more)
{
    browse_page(self, path, more, FALSE, 0, 0, GEEZER_RELEASE_ORDER_RANK);
}

void geezer_controller_restore_ordered(GeezerController *self, const gchar *path,
                                       gsize entries, gsize releases, GeezerReleaseOrder order)
{
    browse_page(self, path, FALSE, TRUE, entries, releases, order);
}

static void clear_suggestions(GeezerController *self)
{
    cancel(&self->suggestion_cancel);
    clear_pending_read(self, &self->reads[READ_SUGGEST]);
    ++self->suggestion_generation;
    self->suggesting = FALSE;
    geezer_listing_clear(&self->suggestions);
    g_clear_pointer(&self->suggestion_query, g_free);
    g_clear_pointer(&self->suggestion_error, g_free);
    self->suggestion_filter = GEEZER_SEARCH_ALL;
}

void geezer_controller_cancel_suggestions(GeezerController *self)
{
    gboolean had_state = self->suggesting || self->suggestion_query ||
        self->suggestion_error || self->suggestions.length || self->suggestions.notice;
    clear_suggestions(self);
    if (had_state && !self->shutting_down)
        g_signal_emit(self, signals[SUGGESTIONS_CHANGED], 0);
}

void geezer_controller_suggest(GeezerController *self, const gchar *query,
                               GeezerSearchFilter filter)
{
    if (self->shutting_down) return;
    gchar *normalized = geezer_search_query_normalize(query);
    if (!self->authenticated || !normalized || g_utf8_strlen(normalized, -1) < 2 ||
        filter < GEEZER_SEARCH_ALL || filter >= GEEZER_SEARCH_COUNT) {
        g_free(normalized);
        geezer_controller_cancel_suggestions(self);
        return;
    }
    if (self->suggestion_filter == filter && !g_strcmp0(self->suggestion_query, normalized) &&
        (self->suggesting || !self->suggestion_error)) { g_free(normalized); return; }
    clear_suggestions(self);
    self->suggestion_query = normalized;
    self->suggestion_filter = filter;
    self->suggesting = TRUE;
    Job *job = new_job(self, JOB_SUGGEST);
    job->generation = self->suggestion_generation;
    job->path = geezer_search_build_route(normalized, filter);
    job->suggestion_filter = filter;
    submit(self, job, &self->suggestion_cancel);
    g_signal_emit(self, signals[SUGGESTIONS_CHANGED], 0);
}

void geezer_controller_set_release_order(GeezerController *self, GeezerReleaseOrder order)
{
    GeezerListing *artist = &self->listing;
    if (self->shutting_down || !self->authenticated || self->browsing ||
        artist->kind != GEEZER_ENTITY_ARTIST || (guint)order >= GEEZER_RELEASE_ORDER_COUNT ||
        order == artist->release_order) return;
    cancel_continuation(self);
    clear_featured(self);
    GeezerListing old = {.releases = g_steal_pointer(&artist->releases), .releases_length = artist->releases_length,
                         .release_cursor = g_steal_pointer(&artist->release_cursor)};
    geezer_listing_clear(&old);
    artist->releases_length = 0;
    artist->release_order = order;
    artist->releases_has_more = TRUE;
    clear_release_notice(self);
    /* Emit the optional reset only after the new order is installed. Main
     * release observers can navigate or shut down during their own signal. */
    guint64 visit = self->browse_generation;
    geezer_controller_load_more_releases(self);
    if (!self->shutting_down && self->browse_generation == visit && artist->release_order == order)
        g_signal_emit(self, signals[ARTIST_PANE_CHANGED], 0);
}

static void load_continuation(GeezerController *self, guint find_pages)
{
    if (self->shutting_down || !self->authenticated || self->browsing || self->continuation_cancel) return;
    GeezerListing *listing = &self->listing;
    gboolean entries = find_pages && listing->offset_pages;
    if (entries) {
        if (!geezer_listing_find_more(listing) || geezer_listing_retained(listing) >= GEEZER_BROWSE_LIMIT) return;
    } else if (listing->kind != GEEZER_ENTITY_ARTIST || !listing->releases_has_more) return;
    Job *job = new_job(self, entries ? JOB_BROWSE : JOB_RELEASES);
    job->generation = ++self->continuation_generation;
    job->path = g_strdup(self->path);
    job->find_entries = entries;
    job->release_order = listing->release_order;
    job->release_cursor = g_strdup(listing->release_cursor);
    job->offset = entries ? geezer_listing_retained(listing) : listing->releases_length;
    self->find_pages = find_pages;
    if (entries) listing->more_failed = listing->saved_retry = FALSE;
    else listing->releases_failed = FALSE;
    submit(self, job, &self->continuation_cancel);
    if (!entries) g_signal_emit(self, signals[RELEASES_CHANGED], 0);
}

void geezer_controller_load_more_releases(GeezerController *self)
{
    load_continuation(self, 0);
}

void geezer_controller_set_page_find(GeezerController *self, gboolean active)
{
    if (active) load_continuation(self, FIND_PAGES);
    else if (self->find_pages) {
        cancel_continuation(self);
        if (self->listing.kind == GEEZER_ENTITY_ARTIST) g_signal_emit(self, signals[RELEASES_CHANGED], 0);
    }
}

void geezer_controller_play_path(GeezerController *self, const gchar *path, gboolean append)
{
    if (self->shutting_down || self->session_mutating || !path) return;
    self->restore_blocked = TRUE;
    if (!self->authenticated) {
        report(self, self->account_cancel ? "Connecting to Deezer. Try playing this selection again once connected." :
                                           "Connect your account to play Deezer tracks.");
        return;
    }
    if (!append) {
        replace_path(self, path, REPLACE_EXPLICIT, TRUE, FALSE);
        return;
    }
    const gchar *paths[] = {path};
    geezer_controller_queue_paths(self, paths, G_N_ELEMENTS(paths), GEEZER_QUEUE_APPEND);
}

gboolean geezer_controller_queue_paths(GeezerController *self,
    const gchar *const *paths, gsize count, GeezerQueueInsert mode)
{
    return geezer_controller_queue_paths_tracked(self, paths, count, mode, NULL);
}

static gboolean queue_batch(GeezerController *self, const gchar *const *paths, const guint *positions,
    gsize count, GeezerQueueInsert mode, guint64 *request_id)
{
    if (request_id) *request_id = 0;
    if (self->shutting_down || self->session_mutating || !count) return FALSE;
    if (!self->authenticated) {
        report(self, "Connect your account to queue Deezer tracks.");
        return FALSE;
    }
    if ((!paths && !positions) || count > GEEZER_QUEUE_MAX_BATCH_PATHS ||
        (mode != GEEZER_QUEUE_APPEND && mode != GEEZER_QUEUE_NEXT)) {
        report(self, "Choose at most 10,000 items for one queue action.");
        return FALSE;
    }
    if (self->pending_appends.length + (self->collecting ? 1u : 0u) >= GEEZER_QUEUE_MAX_PENDING_BATCHES ||
        count > GEEZER_QUEUE_MAX_PENDING_PATHS - MIN(self->pending_paths, GEEZER_QUEUE_MAX_PENDING_PATHS)) {
        report(self, "Too many queued collection requests. Wait for them to finish.");
        return FALSE;
    }
    if (!batch_has_room(self, 1)) return FALSE;
    Job *job = new_job(self, JOB_COLLECT);
    job->append = TRUE;
    job->insert = mode;
    job->paths = g_ptr_array_new_with_free_func(g_free);
    job->titles = g_ptr_array_new_with_free_func(g_free);
    g_autofree guint *ordinals = NULL;
    gsize source_length = geezer_listing_retained(&self->listing); /* Find can expose buffered entries. */
    if (positions && (self->listing.playable || self->listing.search_all)) {
        job->path = g_strdup(self->listing.play_path ? self->listing.play_path : self->path);
        job->source_title = source_title_hint(self, job->path);
        if (dynamic_collection(job->path)) job->mix_generation = self->listing_generation;
        job->rows = g_new(SourceRow, count);
        /* Display order may be sorted. Count duplicates once in provider order,
         * including hidden and denied rows, rather than scanning per selection. */
        ordinals = g_new0(guint, source_length);
        g_autoptr(GHashTable) seen = g_hash_table_new(g_str_hash, g_str_equal);
        for (gsize i = 0; i < source_length; ++i) {
            const gchar *id = entry_track_id(self->listing.entries[i].path);
            if (!id) continue;
            ordinals[i] = GPOINTER_TO_UINT(g_hash_table_lookup(seen, id));
            g_hash_table_insert(seen, (gpointer)id, GUINT_TO_POINTER(ordinals[i] + 1));
        }
    }
    for (gsize i = 0; i < count; ++i) {
        const GeezerEntry *entry = positions && positions[i] < source_length ? &self->listing.entries[positions[i]] : NULL;
        if (entry && entry->kind == GEEZER_ENTITY_TRACK && entry->unavailable) continue;
        const gchar *input = paths ? paths[i] : entry ? entry->play_path : NULL;
        gsize bytes = 0;
        if (input) while (bytes <= GEEZER_QUEUE_MAX_PATH_BYTES && input[bytes]) ++bytes;
        if (!bytes || bytes > GEEZER_QUEUE_MAX_PATH_BYTES || !g_utf8_validate(input, (gssize)bytes, NULL)) {
            job_free(job);
            report(self, "A selected item has an invalid or oversized playback path.");
            return FALSE;
        }
        if (job->rows) job->rows[job->paths->len] = (SourceRow){positions[i], ordinals[positions[i]]};
        gchar *path = geezer_controller_collection_path(input);
        g_ptr_array_add(job->paths, path);
        g_ptr_array_add(job->titles, source_title_hint(self, path));
    }
    if (!job->paths->len) {
        job_free(job);
        report(self, "This selection has no playable tracks.");
        return FALSE;
    }
    if (request_id) {
        if (!++self->batch_serial) ++self->batch_serial;
        job->batch_id = *request_id = self->batch_serial;
    }
    self->restore_blocked = TRUE;
    if (self->refilling) {
        cancel_collections(self); /* By construction no explicit batch waits behind radio. */
        self->waiting_next = EOS_NO_REFILL; /* Its EOS now waits for this explicit batch. */
    }
    if (job->paths->len == 1 && !self->queue->len) job->album_artist = album_artist_hint(self, job->paths->pdata[0]);
    self->pending_paths += job->paths->len;
    if (self->collecting || !g_queue_is_empty(&self->pending_appends)) {
        g_queue_push_tail(&self->pending_appends, job);
        changed(self);
    } else start_collect(self, job);
    return TRUE;
}

gboolean geezer_controller_queue_paths_tracked(GeezerController *self,
    const gchar *const *paths, gsize count, GeezerQueueInsert mode, guint64 *request_id)
{
    return queue_batch(self, paths, NULL, count, mode, request_id);
}

gboolean geezer_controller_queue_listing_tracked(GeezerController *self,
    const guint *positions, gsize count, GeezerQueueInsert mode, guint64 *request_id)
{
    return queue_batch(self, NULL, positions, count, mode, request_id);
}

static void replace_collection(GeezerController *self, Job *job,
                               Replacement reason, gboolean active, gboolean paused)
{
    self->restore_blocked = TRUE;
    job->album_artist = album_artist_hint(self, job->path);
    sync_transition(self);
    if (self->shutting_down || self->session_mutating || job->account_generation != self->account_generation) {
        job_free(job);
        return;
    }
    PendingEos waiting = self->waiting_next;
    cancel_collections(self);
    self->waiting_next = waiting;
    if (!self->queue->len) self->active = self->paused = FALSE; /* Superseded empty-queue append. */
    self->replacing = reason;
    self->replacement_state = !active ? GEEZER_PLAYER_STOPPED : paused ? GEEZER_PLAYER_PAUSED : GEEZER_PLAYER_PLAYING;
    start_collect(self, job);
}

static void replace_path(GeezerController *self, const gchar *path,
                         Replacement reason, gboolean active, gboolean paused)
{
    Job *job = reason == REPLACE_EXPLICIT ? new_job(self, JOB_COLLECT) :
        new_queue_job(self, JOB_COLLECT, geezer_controller_current(self));
    if (!job) {
        if (reason == REPLACE_FLOW_EOS) geezer_player_unload(self->player);
        report(self, "Connect the original account to continue Flow.");
        return;
    }
    job->path = geezer_controller_collection_path(path);
    job->source_title = source_title_hint(self, job->path);
    replace_collection(self, job, reason, active, paused);
}

static void start_collect(GeezerController *self, Job *job)
{
    if (job->paths && job->insert == GEEZER_QUEUE_APPEND && !self->queue->len) {
        self->active = TRUE;
        self->paused = FALSE;
    }
    job->generation = self->queue_generation;
    self->collecting = TRUE;
    submit(self, job, &self->collect_cancel);
    changed(self);
}

static void continue_collections(GeezerController *self, guint64 epoch)
{
    if (self->shutting_down || self->queue_generation != epoch || self->collecting) return;
    Job *job = g_queue_pop_head(&self->pending_appends);
    if (job) start_collect(self, job);
    else if (self->waiting_next) {
        PendingEos reason = self->waiting_next;
        self->waiting_next = EOS_NONE;
        advance_after_eos(self, reason);
    }
}

static gboolean dynamic_collection(const gchar *path)
{
    return geezer_flow_path_valid(path) || geezer_track_mix_path_valid(path) || g_str_has_prefix(path, "/radio/") ||
           (g_str_has_prefix(path, "/artist/") && g_str_has_suffix(path, "/radio"));
}

static guint listing_occurrence(const GeezerListing *listing, guint position, const gchar *id)
{
    guint occurrence = 0;
    for (guint i = 0; i < position; ++i)
        if (g_strcmp0(entry_track_id(listing->entries[i].path), id) == 0) ++occurrence;
    return occurrence;
}

/* Both callers supply a validated listing row, not a queue or sorted-view index. */
static gboolean matches_listing_source(GeezerController *s, const GeezerQueueItem *item,
    const gchar *context, guint position, const gchar *id)
{
    if (item->source_position != position || g_strcmp0(item->source_path, context) ||
        g_strcmp0(item->source_track_id, id)) return FALSE;
    if (dynamic_collection(context) && ((const QueueItem *)item)->mix_generation != s->listing_generation)
        return FALSE;
    return item->source_occurrence == listing_occurrence(&s->listing, position, id);
}

gboolean geezer_controller_source_position(GeezerController *s, guint *position)
{
    const GeezerListing *listing = &s->listing;
    if (!listing->playable || g_strcmp0(listing->play_path, s->path) ||
        geezer_controller_source_state(s) == GEEZER_PLAYER_STOPPED) return FALSE;
    if (listing->kind != GEEZER_ENTITY_ALBUM && listing->kind != GEEZER_ENTITY_PLAYLIST &&
        !g_str_equal(s->path, "/loved") && !dynamic_collection(s->path)) return FALSE;
    const GeezerQueueItem *item = geezer_controller_current(s);
    guint i = item->source_position;
    if (i >= listing->length || listing->entries[i].kind != GEEZER_ENTITY_TRACK) return FALSE;
    const gchar *id = entry_track_id(listing->entries[i].path);
    if (!id || !matches_listing_source(s, item, s->path, i, id)) return FALSE;
    if (position) *position = i;
    return TRUE;
}

void geezer_controller_play_listing(GeezerController *self, guint position)
{
    sync_transition(self);
    if (self->shutting_down || self->session_mutating || position >= self->listing.length ||
        (!self->listing.playable && !self->listing.search_all)) return;
    if (self->listing.search_all) {
        /* Mixed overview tracks are the provider-ordered prefix of their
         * explicit track-search context. Other categories must never become
         * a playable context through their mixed array position. */
        if (!self->listing.play_path || self->listing.entries[position].kind != GEEZER_ENTITY_TRACK) return;
        for (guint i = 0; i <= position; ++i)
            if (self->listing.entries[i].kind != GEEZER_ENTITY_TRACK ||
                !entry_track_id(self->listing.entries[i].path)) {
                report(self, "These search results changed. Search again before playing this track.");
                return;
            }
    }
    if (!self->authenticated) { report(self, "Connect your account to play Deezer tracks."); return; }
    const gchar *id = entry_track_id(self->listing.entries[position].path);
    if (!id || self->listing.entries[position].unavailable) { report(self, "This selection is not a playable track."); return; }
    const gchar *context = self->listing.play_path ? self->listing.play_path : self->path;
    GeezerQueueItem *current = geezer_controller_current(self);
    if (current && (self->active || current->serial == self->resume_serial) &&
        matches_listing_source(self, current, context, position, id)) {
        if (self->replacing) cancel_collections(self);
        if (self->refilling) select_index(self, self->cursor, TRUE, FALSE);
        else geezer_controller_play(self);
        return;
    }
    Job *job = new_job(self, JOB_COLLECT);
    job->path = g_strdup(context);
    job->source_title = source_title_hint(self, job->path);
    job->selection_prefix = g_ptr_array_new_with_free_func(g_free);
    for (guint i = 0; i <= position; ++i)
        g_ptr_array_add(job->selection_prefix, g_strdup(entry_track_id(self->listing.entries[i].path)));
    gboolean recents = g_str_equal(job->path, "/recents");
    gboolean edited_loved = self->listing.edited && g_str_equal(job->path, "/loved");
    gboolean mix = dynamic_collection(job->path);
    if (mix || recents || edited_loved || geezer_smart_path_valid(job->path)) {
        if (mix) job->mix_generation = self->listing_generation;
        job->tracks = g_ptr_array_new_with_free_func((GDestroyNotify)geezer_track_free);
        for (gsize i = 0; i < self->listing.length; ++i) {
            const GeezerEntry *entry = &self->listing.entries[i];
            const gchar *track_id = entry_track_id(entry->path);
            if (!track_id) {
                job_free(job);
                report(self, recents ? "Recents contains an unavailable track. Refresh the view and try again." :
                                     edited_loved ? "This library view contains an unavailable track. Refresh the view and try again." :
                                     "This mix contains an unavailable track. Refresh the view and try again.");
                return;
            }
            GeezerTrack *track = g_new0(GeezerTrack, 1);
            track->id = g_strdup(track_id);
            track->unavailable = entry->unavailable;
            track->title = g_strdup(entry->title);
            track->artist = g_strdup(entry->subtitle);
            track->album = g_strdup(entry->album);
            track->art_uri = g_strdup(entry->art_uri);
            track->artist_path = g_strdup(entry->artist_path);
            track->album_path = g_strdup(entry->album_path);
            g_ptr_array_add(job->tracks, track);
        }
    }
    replace_collection(self, job, REPLACE_EXPLICIT, TRUE, FALSE);
}

static gchar *parse_link(const gchar *uri)
{
    if (!uri) return NULL;
    g_autofree gchar *path = geezer_controller_collection_path(uri);
    path[strcspn(path, "?#")] = '\0'; /* Shorthand paths may carry the same suffixes as public links. */
    gchar *id = (g_str_has_prefix(path, "/track/") || g_str_has_prefix(path, "/album/")) ? path + 7 :
                g_str_has_prefix(path, "/artist/") ? path + 8 :
                g_str_has_prefix(path, "/playlist/") ? path + 10 : NULL;
    gsize digits = id ? strspn(id, "0123456789") : 0;
    if (!digits || digits > 32 || strspn(id, "0") == digits || (id[digits] && strcmp(id + digits, "/")))
        return NULL;
    id[digits] = '\0';
    return g_steal_pointer(&path);
}

gchar *geezer_controller_link_path(const gchar *uri)
{
    return uri && g_str_has_prefix(uri, "https://") ? parse_link(uri) : NULL;
}

gchar *geezer_controller_parse_open_uri(GeezerController *self, const gchar *uri, gboolean allow_artist)
{
    if (self->shutting_down || self->session_mutating) return NULL;
    gchar *path = parse_link(uri);
    if (path && (allow_artist || !g_str_has_prefix(path, "/artist/"))) return path;
    g_free(path);
    report(self, allow_artist ? "Open a Deezer track, album, artist or playlist link." :
                                "Open a Deezer track, album or playlist link.");
    return NULL;
}

gboolean geezer_controller_open_uri(GeezerController *self, const gchar *uri)
{
    g_autofree gchar *path = geezer_controller_parse_open_uri(self, uri, FALSE);
    if (!path) return FALSE;
    geezer_controller_play_path(self, path, FALSE);
    return TRUE;
}

void geezer_controller_play_index(GeezerController *self, guint index)
{
    sync_transition(self);
    if (self->shutting_down || self->session_mutating || index >= self->queue->len) return;
    gboolean paused = self->replacing ? self->replacement_state == GEEZER_PLAYER_PAUSED : self->paused;
    if (self->replacing) cancel_collections(self);
    if (index == self->cursor && self->preload_timeout) geezer_controller_play(self);
    else select_index_at(self, index, TRUE, paused, index == self->cursor ? pending_position(self) : 0, FALSE);
}

void geezer_controller_play_serial(GeezerController *self, guint64 serial)
{
    sync_transition(self);
    if (self->shutting_down || self->session_mutating) return;
    for (guint i = 0; i < self->queue->len; ++i) {
        const GeezerQueueItem *item = g_ptr_array_index(self->queue, i);
        if (item->serial != serial) continue;
        if (self->replacing) cancel_collections(self);
        if (i == self->cursor && !self->refilling && (self->active || serial == self->resume_serial))
            geezer_controller_play(self);
        else select_index(self, i, TRUE, FALSE);
        return;
    }
}

static void select_index(GeezerController *self, guint index, gboolean active,
                         gboolean paused)
{
    select_index_at(self, index, active, paused, 0, FALSE);
}

static void select_index_at(GeezerController *self, guint index, gboolean active,
                            gboolean paused, gint64 position, gboolean repeating)
{
    sync_transition(self);
    if (self->shutting_down || self->session_mutating || index >= self->queue->len) return;
    ++self->session_mutating;
    if (self->refilling) cancel_collections(self);
    invalidate_preparation(self);
    cancel_resolution(self);
    guint64 generation = self->resolve_generation;
    QueueItem *target = self->queue->pdata[index];
    guint64 serial = target->item.serial;
    /* A cold resume reloads the bookmark without selecting a new occurrence. */
    if (!active || serial != self->resume_serial) invalidate_undo(self);
    if (target->generated) {
        /* Stop notifies synchronously. A disable/append handler may withdraw
         * radio's future, but not the occurrence we just committed to load. */
        GeezerListeningSnapshot previous;
        geezer_player_listening_snapshot(self->player, &previous);
        finish_heard(self, &previous);
        self->cursor = index;
    }
    self->loaded_serial = 0;
    /* stop() notifies synchronously. Keep the application hold through a handoff,
     * even if the outgoing Flow track already reached EOS. */
    self->active = active;
    self->paused = active && paused;
    geezer_player_unload(self->player);
    listening_finish(self, TRUE);
    --self->session_mutating;
    /* Stop and listening changes notify synchronously. A nested selection,
     * account reset or queue edit must not apply this offset to another row. */
    if (generation != self->resolve_generation || self->shutting_down || index >= self->queue->len ||
        serial != ((GeezerQueueItem *)g_ptr_array_index(self->queue, index))->serial) return;
    self->cursor = index;
    self->resume_serial = (self->resume_serial == serial || (!active && self->resume_serial)) ? serial : 0;
    self->resume_position = position;
    self->queue_revision++;
    self->waiting_next = EOS_NONE;
    GeezerQueueItem *item = geezer_controller_current(self);
    if (!active) { changed(self); return; }
    resolve_current(self, item, repeating);
    changed(self);
}

void geezer_controller_remove_serial(GeezerController *self, guint64 serial)
{
    geezer_controller_remove_serials(self, &serial, 1);
}

gboolean geezer_controller_queue_move_target(GeezerController *self,
    guint64 source_serial, guint64 target_serial, gboolean after,
    guint64 *before_serial)
{
    sync_transition(self);
    if (self->shutting_down || !source_serial || !target_serial ||
        source_serial == target_serial) return FALSE;
    guint first = self->cursor < self->queue->len ? self->cursor + 1 : 0;
    guint from = G_MAXUINT, target = G_MAXUINT;
    for (guint i = first; i < self->queue->len; ++i) {
        const GeezerQueueItem *item = g_ptr_array_index(self->queue, i);
        if (item->serial == source_serial) from = i;
        if (item->serial == target_serial) target = i;
    }
    if (from == G_MAXUINT || target == G_MAXUINT) return FALSE;
    guint before = target + (after ? 1 : 0);
    guint to = before > from ? before - 1 : before;
    if (from == to) return FALSE;
    if (before_serial)
        *before_serial = before < self->queue->len ?
            ((GeezerQueueItem *)g_ptr_array_index(self->queue, before))->serial : 0;
    return TRUE;
}

gboolean geezer_controller_move_serial(GeezerController *self, guint64 serial,
                                      guint64 before_serial)
{
    sync_transition(self);
    if (self->shutting_down || self->session_mutating || !serial || serial == before_serial) return FALSE;
    guint first = self->cursor < self->queue->len ? self->cursor + 1 : 0;
    guint from = G_MAXUINT, before = before_serial ? G_MAXUINT : self->queue->len;
    for (guint i = first; i < self->queue->len; ++i) {
        const GeezerQueueItem *item = g_ptr_array_index(self->queue, i);
        if (item->serial == serial) from = i;
        if (before_serial && item->serial == before_serial) before = i;
    }
    if (from == G_MAXUINT || before == G_MAXUINT) return FALSE;
    guint to = before > from ? before - 1 : before;
    if (from == to) return FALSE;
    if (self->next_token && self->repeat != GEEZER_REPEAT_TRACK &&
        (from == first || to == first)) {
        invalidate_preparation(self);
        /* If B became current before withdrawal, it is no longer movable.
         * Resolve stable identities again against the reconciled cursor. */
        first = self->cursor < self->queue->len ? self->cursor + 1 : 0;
        if (from < first || before < first) return FALSE;
    }
    remember_undo(self);
    gpointer item = self->queue->pdata[from];
    if (to < from)
        memmove(self->queue->pdata + to + 1, self->queue->pdata + to, (from - to) * sizeof(gpointer));
    else
        memmove(self->queue->pdata + from, self->queue->pdata + from + 1, (to - from) * sizeof(gpointer));
    self->queue->pdata[to] = item;
    ++self->queue_revision;
    queue_edited(self, "Moved in Queue");
    return TRUE;
}

void geezer_controller_remove_serials(GeezerController *self,
                                     const guint64 *serials, gsize count)
{
    sync_transition(self);
    if (self->shutting_down || self->session_mutating || !count || !serials) return;
    if (count > GEEZER_QUEUE_MAX_TRACKS) {
        report(self, "Choose at most 100,000 queue entries for one removal.");
        return;
    }
    /* Inputs may themselves be borrowed from entries that this edit frees. */
    g_autofree guint64 *owned = g_memdup2(serials, count * sizeof *serials);
    g_autoptr(GHashTable) selected = g_hash_table_new(g_int64_hash, g_int64_equal);
    for (gsize i = 0; i < count; ++i) g_hash_table_add(selected, &owned[i]);
    GeezerQueueItem *audible = geezer_controller_current(self);
    if (self->next_token && (g_hash_table_contains(selected, &self->next_serial) ||
        (audible && g_hash_table_contains(selected, &audible->serial))))
        invalidate_preparation(self);
    guint old = self->queue->len, removed = 0, prior = 0;
    gboolean current_removed = FALSE;
    for (guint i = 0; i < old; ++i) {
        GeezerQueueItem *item = self->queue->pdata[i];
        if (!g_hash_table_contains(selected, &item->serial)) continue;
        ++removed;
        if (i < self->cursor) ++prior;
        if (i == self->cursor) current_removed = TRUE;
    }
    if (!removed) return;
    if (self->refilling) {
        cancel_collections(self);
        self->active = self->paused = FALSE;
    }
    gboolean active = self->active, paused = self->paused;
    gboolean unloaded_paused = !active && self->resume_serial;
    if (current_removed) {
        /* Stop notifies synchronously. A nested account reset or edit can
         * invalidate both the old length and the cursor we just counted. */
        guint64 revision = self->queue_revision;
        ++self->session_mutating;
        stop_playback(self, TRUE);
        changed(self);
        --self->session_mutating;
        if (self->shutting_down || revision != self->queue_revision) return;
    } else remember_undo(self);
    guint keep = 0;
    for (guint i = 0; i < old; ++i) {
        GeezerQueueItem *item = self->queue->pdata[i];
        if (g_hash_table_contains(selected, &item->serial)) queue_item_free(item);
        else self->queue->pdata[keep++] = item;
    }
    memset(self->queue->pdata + keep, 0, (old - keep) * sizeof(gpointer));
    g_ptr_array_set_size(self->queue, keep);
    ++self->queue_revision;
    if (!keep) self->cursor = G_MAXUINT;
    else if (current_removed) {
        self->cursor = MIN(self->cursor - prior, keep - 1);
        if (active) select_index(self, self->cursor, TRUE, paused);
        else if (unloaded_paused) {
            self->resume_serial = geezer_controller_current(self)->serial;
            self->resume_position = 0;
        }
    } else if (self->cursor != G_MAXUINT) self->cursor -= prior;
    if (current_removed) changed(self);
    else queue_edited(self, removed == 1 ? "Removed from Queue" : "Removed selected queue entries");
}

static gboolean clearable_tail(GeezerController *self)
{
    return self->cursor + 1 < self->queue->len || self->flow_path || can_continue(self);
}

gboolean geezer_controller_can_clear_upcoming(GeezerController *self)
{
    return !self->shutting_down && (clearable_tail(self) || geezer_controller_loading(self) ||
        !g_queue_is_empty(&self->pending_appends));
}

void geezer_controller_clear_upcoming(GeezerController *self)
{
    if (self->session_mutating) return;
    self->restore_blocked = TRUE;
    sync_transition(self);
    if (!geezer_controller_can_clear_upcoming(self)) return;
    if (self->next_token && self->repeat != GEEZER_REPEAT_TRACK && self->cursor + 1 < self->queue->len) {
        invalidate_preparation(self);
        if (!geezer_controller_can_clear_upcoming(self)) return;
    }
    guint first = self->cursor + 1;
    gboolean edited = clearable_tail(self);
    gboolean waiting = self->waiting_next != EOS_NONE;
    gboolean ended_flow = self->replacing == REPLACE_FLOW_EOS;
    if (edited) remember_undo(self);
    self->tail_suppressed = TRUE;
    /* Only an explicit replacement survives Clear. A Flow replacement from
     * natural EOS still belongs to the future being cleared. */
    if (self->replacing && !ended_flow) {
        self->pending_paths = 0;
        cancel_pending_collections(self);
    } else cancel_collections(self);
    g_clear_pointer(&self->flow_path, g_free);
    if (first < self->queue->len) g_ptr_array_set_size(self->queue, first);
    if (!self->queue->len && !self->replacing) {
        /* Cancelling an empty-queue APPEND also cancels its autoplay intent. */
        self->cursor = G_MAXUINT;
        self->active = self->paused = FALSE;
    }
    if (edited) ++self->queue_revision;
    /* EOS leaves playbin3 open for the replacement. Release it after the
     * edit is committed, without Stop's invalidation of the new Undo. */
    if (ended_flow) geezer_player_unload(self->player);
    else if (waiting) advance_after_eos(self, EOS_NO_REFILL);
    if (edited) queue_edited(self, "Cleared upcoming tracks");
    else changed(self);
}

gboolean geezer_controller_can_undo(GeezerController *self)
{
    GeezerQueueItem *current = geezer_controller_current(self);
    return !self->shutting_down && self->undo_queue && !self->collecting &&
        g_queue_is_empty(&self->pending_appends) &&
        (current ? current->serial : 0) == self->undo_current;
}

void geezer_controller_undo(GeezerController *self)
{
    sync_transition(self);
    if (self->session_mutating || !geezer_controller_can_undo(self)) return;
    guint64 restored_next = 0;
    for (guint i = 0; i < self->undo_queue->len; ++i) {
        GeezerQueueItem *item = g_ptr_array_index(self->undo_queue, i);
        if (item->serial != self->undo_current) continue;
        guint next = self->repeat == GEEZER_REPEAT_TRACK ? i :
            i + 1 < self->undo_queue->len ? i + 1 :
            self->repeat == GEEZER_REPEAT_ALL ? 0 : G_MAXUINT;
        if (next < self->undo_queue->len) {
            QueueItem *candidate = self->undo_queue->pdata[next];
            if (next <= i || self->config.queue_continuation || !candidate->generated)
                restored_next = candidate->item.serial;
        }
        break;
    }
    if (self->next_token && self->next_serial != restored_next) {
        invalidate_preparation(self);
        if (!geezer_controller_can_undo(self)) return;
    }
    guint64 current = self->undo_current;
    g_ptr_array_set_size(self->queue, 0);
    self->cursor = G_MAXUINT;
    for (guint i = 0; i < self->undo_queue->len; ++i) {
        GeezerQueueItem *item = g_ptr_array_index(self->undo_queue, i);
        g_ptr_array_add(self->queue, queue_item_ref(item));
        if (item->serial == current) self->cursor = i;
    }
    g_free(self->flow_path);
    self->flow_path = g_steal_pointer(&self->undo_flow_path);
    self->tail_suppressed = self->undo_suppressed;
    g_free(self->radio_artist);
    self->radio_artist = g_steal_pointer(&self->undo_artist);
    if (!self->config.queue_continuation) prune_generated(self, FALSE);
    invalidate_undo(self);
    ++self->queue_revision;
    changed(self);
}

void geezer_controller_play(GeezerController *s)
{
    sync_transition(s);
    if (s->shutting_down || s->session_mutating) return;
    if (s->replacing) s->replacement_state = GEEZER_PLAYER_PLAYING;
    s->paused = FALSE;
    if (!s->replacing && s->preload_timeout) {
        /* Adopt the in-flight resolve or the paused load, never request both. */
        g_clear_handle_id(&s->preload_timeout, g_source_remove);
        s->active = TRUE;
        if (s->preloaded) {
            GeezerQueueItem *item = geezer_controller_current(s);
            publish_track(s, item, g_steal_pointer(&s->preloaded));
            begin_current(s, item);
        }
    }
    if (!s->active && !s->replacing && s->queue->len) geezer_controller_play_index(s, s->cursor < s->queue->len ? s->cursor : 0);
    else if (s->active && !s->resolving && !s->waiting_next) {
        /* EOS/error may already have stopped the engine before its idle
         * notification reaches us. Atomically resume, or finalize and reload
         * through the ordinary path to give a restart its own occurrence. */
        if (!geezer_player_resume(s->player) && s->queue->len)
            select_index_at(s, s->cursor < s->queue->len ? s->cursor : 0, TRUE, FALSE, pending_position(s), FALSE);
    }
    changed(s);
}
void geezer_controller_pause(GeezerController *s)
{
    sync_transition(s);
    if (s->shutting_down || s->session_mutating) return;
    if (s->replacing && s->replacement_state != GEEZER_PLAYER_STOPPED) s->replacement_state = GEEZER_PLAYER_PAUSED;
    if (s->active) {
        s->paused = TRUE;
        geezer_player_pause(s->player);
        invalidate_preparation(s);
    }
    if (s->active || s->replacing) changed(s);
}
void geezer_controller_toggle(GeezerController *s)
{
    sync_transition(s);
    if (geezer_controller_state(s) == GEEZER_PLAYER_PLAYING) geezer_controller_pause(s); else geezer_controller_play(s);
}
static void stop_playback(GeezerController *s, gboolean cancel_queue_jobs)
{
    ++s->session_mutating;
    sync_transition(s);
    s->resume_serial = s->loaded_serial = 0;
    invalidate_preparation(s);
    invalidate_undo(s);
    cancel_resolution(s);
    if (cancel_queue_jobs) cancel_collections(s);
    if (s->player) geezer_player_unload(s->player);
    listening_finish(s, TRUE);
    s->active = s->paused = FALSE;
    s->waiting_next = EOS_NONE;
    --s->session_mutating;
}
void geezer_controller_stop(GeezerController *s)
{
    if (s->session_mutating) return;
    s->restore_blocked = TRUE;
    stop_playback(s, TRUE);
    changed(s);
}
gboolean geezer_controller_can_play(GeezerController *s)
{
    /* Play can resume a paused initial collection before any rows arrive. */
    return !s->shutting_down && (s->queue->len || geezer_controller_active(s));
}
gboolean geezer_controller_can_next(GeezerController *s)
{ return !s->shutting_down && s->queue->len && (s->cursor + 1 < s->queue->len || s->repeat == GEEZER_REPEAT_ALL || s->flow_path); }
gboolean geezer_controller_can_previous(GeezerController *s)
{ return !s->shutting_down && s->queue->len && ((s->cursor > 0 && s->cursor < s->queue->len) || s->repeat == GEEZER_REPEAT_ALL); }
void geezer_controller_next(GeezerController *s)
{
    sync_transition(s);
    if (s->session_mutating) return;
    if (s->refilling) { geezer_controller_stop(s); return; }
    if (!geezer_controller_can_next(s)) return;
    if (!(s->flow_path && s->cursor + 1 >= s->queue->len)) invalidate_preparation(s);
    if (!geezer_controller_can_next(s)) return;
    gboolean active = geezer_controller_active(s), paused = geezer_controller_state(s) == GEEZER_PLAYER_PAUSED;
    if (s->flow_path && s->cursor + 1 >= s->queue->len)
        replace_path(s, s->flow_path, REPLACE_FLOW_NEXT, active, paused);
    else {
        if (s->replacing) cancel_collections(s);
        select_index(s, s->cursor + 1 < s->queue->len ? s->cursor + 1 : 0, active, paused);
    }
}
void geezer_controller_previous(GeezerController *s)
{
    sync_transition(s);
    if (s->session_mutating || !geezer_controller_can_previous(s)) return;
    invalidate_preparation(s);
    if (!geezer_controller_can_previous(s)) return;
    gboolean active = geezer_controller_active(s), paused = geezer_controller_state(s) == GEEZER_PLAYER_PAUSED;
    if (s->replacing) cancel_collections(s);
    select_index(s, s->cursor > 0 && s->cursor < s->queue->len ? s->cursor - 1 : s->queue->len - 1, active, paused);
}
gboolean geezer_controller_can_seek(GeezerController *s)
{ return s->active && geezer_player_get_seekable(s->player); }

static gboolean seek_matches(GeezerController *s, guint64 serial, guint64 generation)
{
    return !s->shutting_down && !s->session_mutating && !s->transitioning &&
        serial && serial == s->loaded_serial && generation == s->loaded_generation &&
        geezer_controller_can_seek(s);
}

static gboolean prepare_seek(GeezerController *s, guint64 serial)
{
    /* Either reconciliation or withdrawal can publish a new listen on the
     * very same queue row. Never retarget the original intent to it. */
    guint64 generation = s->loaded_generation;
    sync_transition(s);
    if (!seek_matches(s, serial, generation)) return FALSE;
    invalidate_preparation(s);
    if (seek_matches(s, serial, generation)) return TRUE;
    changed(s); /* Withdrawal suppressed the transition's synchronous notification. */
    return FALSE;
}

gboolean geezer_controller_seek(GeezerController *s, gint64 position)
{
    GeezerQueueItem *item = geezer_controller_current(s);
    return item && geezer_controller_seek_serial(s, item->serial, position);
}
gboolean geezer_controller_seek_serial(GeezerController *s, guint64 serial, gint64 position)
{
    if (position < 0 || position > G_MAXINT64 / 1000 || !prepare_seek(s, serial)) return FALSE;
    s->resume_serial = 0;
    geezer_player_seek(s->player, position);
    changed(s);
    return TRUE;
}
void geezer_controller_seek_past_end(GeezerController *s)
{
    if (geezer_controller_can_next(s) && prepare_seek(s, s->loaded_serial))
        geezer_controller_next(s);
}
void geezer_controller_set_volume(GeezerController *s, gdouble v)
{
    geezer_player_set_volume(s->player, v);
}
void geezer_controller_set_repeat(GeezerController *s, GeezerRepeat r)
{
    sync_transition(s);
    if (!s->session_mutating && r >= GEEZER_REPEAT_NONE && r <= GEEZER_REPEAT_ALL && r != s->repeat) {
        if (s->next_token && s->next_serial != successor_serial(s, r))
            invalidate_preparation(s);
        s->repeat_edited = TRUE;
        s->repeat = r;
        if (s->refilling) {
            cancel_collections(s);
            advance_after_eos(s, EOS_NO_REFILL);
        } else changed(s);
    }
}
GeezerRepeat geezer_controller_repeat(GeezerController *s) { return s->repeat; }
gboolean geezer_controller_shuffle(GeezerController *s) { return s->shuffled; }
static gint by_serial(gconstpointer a, gconstpointer b)
{
    const GeezerQueueItem *x = *(GeezerQueueItem *const *)a, *y = *(GeezerQueueItem *const *)b;
    return (x->serial > y->serial) - (x->serial < y->serial);
}
void geezer_controller_set_shuffle(GeezerController *s, gboolean enabled)
{
    sync_transition(s);
    if (s->session_mutating || s->shuffled == enabled) return;
    if (s->next_token && s->repeat != GEEZER_REPEAT_TRACK)
        invalidate_preparation(s);
    invalidate_undo(s);
    s->shuffle_edited = TRUE;
    s->shuffled = enabled;
    s->queue_revision++;
    order_future(s);
    changed(s);
}

guint geezer_controller_listening_pending(GeezerController *s)
{ return s->listening ? geezer_listening_pending(s->listening) : 0; }

void geezer_controller_prepare_shutdown(GeezerController *s)
{
    sync_transition(s);
    if (s->shutting_down) return;
    ++s->session_mutating;
    invalidate_account_views(s);
    invalidate_preparation(s);
    cancel_resolution(s);
    if (s->player) geezer_player_unload(s->player);
    listening_finish(s, TRUE);
    s->shutting_down = TRUE;
    s->resume_serial = s->loaded_serial = 0;
    --s->session_mutating;
    s->active = s->paused = FALSE;
    reset_favourites(s);
    invalidate_undo(s);
    geezer_controller_cancel_suggestions(s);
    cancel(&s->account_cancel); cancel(&s->browse_cancel); cancel_continuation(s);
    reset_read_lanes(s, FALSE);
    cancel_collections(s);
}

void geezer_controller_shutdown(GeezerController *s)
{
    geezer_controller_prepare_shutdown(s);
    if (s->listening) geezer_listening_shutdown(s->listening);
}

#ifdef GEEZER_TESTING
void geezer_controller_set_account(GeezerController *self, const GeezerConfig *config)
{
    guint64 generation = self->auth_generation;
    install_account(self, config, NULL, NULL, NULL, 0);
    if (self->auth_generation == generation + 1 && self->config.arl && *self->config.arl)
        geezer_controller_authenticate(self);
}

void geezer_controller_test_preparation(GeezerController *self,
    guint64 *token, guint64 *serial, gboolean *resolving, gboolean *ready, gboolean *failed)
{
    if (token) *token = self->next_token;
    if (serial) *serial = self->next_serial;
    if (resolving) *resolving = self->next_resolving;
    if (ready) *ready = self->next_track != NULL;
    if (failed) *failed = self->next_failed;
}

void geezer_controller_test_expire_preload(GeezerController *self)
{
    g_assert_cmpuint(self->preload_timeout, !=, 0);
    g_source_set_ready_time(g_main_context_find_source_by_id(NULL, self->preload_timeout), 0);
}

void geezer_controller_test_read_counts(GeezerController *self,
    GeezerTestReadLane which, guint *admitted, guint *pending, guint *idle)
{
    g_return_if_fail((guint)which < READ_LANES);
    ReadLane *lane = &self->reads[which];
    if (admitted) *admitted = lane->admitted;
    if (pending) *pending = lane->pending != NULL;
    if (idle) *idle = lane->idle != NULL;
}

void geezer_controller_test_favourite_write_options(GeezerController *self, GeezerTestWriteOption observe)
{
    self->test_favourite_options = observe;
}

void geezer_controller_test_set_transport(GeezerController *self,
    GeezerTestTransport transport, gpointer userdata)
{
    self->test_transport = transport;
    self->test_data = userdata;
    if (self->listening)
        geezer_listening_test_set_transport(self->listening, transport, userdata);
}
#endif
