#include "listening.h"

#include <string.h>

/* Listening history follows measured playback; it never drives the player.
 * The main context owns the occurrence and FIFO. A task owns each dispatched
 * job, and keeps this reporter alive until its completion callback. Shutdown
 * cancels the account and drops waiting jobs; it does not retry an uncertain
 * remote write or wait for network work on the main thread. */

/* Owned by the main-context reporter and the jobs using this account. The
 * service is used only by the single admitted worker, including across jobs.
 * Account replacement never changes credentials underneath a dispatched job. */
typedef struct {
    gatomicrefcount references;
    GeezerConfig config;
    GCancellable *cancel;
    GeezerService *service;
#ifdef GEEZER_TESTING
    GeezerTestTransport transport;
    gpointer transport_data;
#endif
} ListenAccount;

typedef struct {
    ListenAccount *account;
    GeezerListenReport report;
    gboolean announce;
} ListenJob;

typedef struct {
    gchar *id, *format, *uuid;
    guint64 generation;
    gboolean in_mix, shuffled, announced;
    GeezerListeningSnapshot snapshot;
} ListenOccurrence;

struct _GeezerListening {
    GObject parent_instance;
    ListenAccount *account;
    ListenOccurrence occurrence;
    GQueue jobs;
    ListenJob *active; /* Borrowed from the running task. */
    gboolean closed;
    guint64 revision;
    gint64 last_warning;
#ifdef GEEZER_TESTING
    GeezerTestTransport transport;
    gpointer transport_data;
#endif
};

G_DEFINE_TYPE(GeezerListening, geezer_listening, G_TYPE_OBJECT)
enum { CHANGED, WARNING, N_SIGNALS };
static guint signals[N_SIGNALS];
static void dispatch(GeezerListening *self);

static ListenAccount *account_new(const GeezerConfig *config, const gchar *id)
{
    ListenAccount *account = g_new0(ListenAccount, 1);
    g_atomic_ref_count_init(&account->references);
    g_strlcpy(account->config.active_id, id, sizeof account->config.active_id);
    account->config.arl = g_strdup(config->arl);
    account->config.quality = g_strdup(config->quality);
    account->cancel = g_cancellable_new();
    return account;
}

static ListenAccount *account_ref(ListenAccount *account)
{
    g_atomic_ref_count_inc(&account->references);
    return account;
}

static void account_unref(ListenAccount *account)
{
    if (!account || !g_atomic_ref_count_dec(&account->references)) return;
    geezer_service_free(account->service);
    geezer_config_clear(&account->config);
    g_object_unref(account->cancel);
    g_free(account);
}

static void occurrence_clear(ListenOccurrence *occurrence)
{
    g_free(occurrence->id);
    g_free(occurrence->format);
    g_free(occurrence->uuid);
    memset(occurrence, 0, sizeof *occurrence);
}

static void job_free(gpointer data)
{
    ListenJob *job = data;
    account_unref(job->account);
    g_free((gchar *)job->report.track_id);
    g_free((gchar *)job->report.format);
    g_free((gchar *)job->report.stream_id);
    g_free(job);
}

static void warning(GeezerListening *self, const gchar *message)
{
    gint64 now = g_get_monotonic_time();
    if (self->closed || (self->last_warning && now - self->last_warning < G_TIME_SPAN_MINUTE)) return;
    self->last_warning = now;
    g_signal_emit(self, signals[WARNING], 0, message);
}

static gchar *stream_uuid(void)
{
    gchar *uuid = g_uuid_string_random();
    guint64 milliseconds = (guint64)(g_get_real_time() / 1000);
    gchar prefix[15];
    g_snprintf(prefix, sizeof prefix, "%08x-%04x-",
        (guint)((milliseconds >> 16) & 0xffffffffu), (guint)(milliseconds & 0xffffu));
    memcpy(uuid, prefix, 14);
    uuid[14] = '7';
    return uuid;
}

static void run_job(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
    (void)source;
    ListenJob *job = data;
    ListenAccount *account = job->account;
    GError *error = NULL;
    if (g_cancellable_set_error_if_cancelled(cancellable, &error)) {
        g_task_return_error(task, error);
        return;
    }
    if (!account->service) {
        account->service = geezer_service_new(account->config.arl, account->config.quality,
                                              account->config.active_id, cancellable);
#ifdef GEEZER_TESTING
        if (account->service && account->transport)
            geezer_service_test_set_transport(account->service,
                                              account->transport, account->transport_data);
#endif
    }
    gboolean ok = job->announce ?
        geezer_service_announce_listen(account->service, job->report.track_id, &error) :
        geezer_service_report_listen(account->service, &job->report, &error);
    if (ok) g_task_return_boolean(task, TRUE);
    else {
        /* A later distinct event can establish a fresh session. The failed
         * event itself is consumed, even when its remote outcome is uncertain. */
        geezer_service_free(account->service);
        account->service = NULL;
        if (!error) error = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_FAILED,
                                                "Listening history request failed");
        g_task_return_error(task, error);
    }
}

static void job_done(GObject *source, GAsyncResult *result, gpointer data)
{
    (void)data;
    GeezerListening *self = GEEZER_LISTENING(source);
    GTask *task = G_TASK(result);
    ListenJob *job = g_task_get_task_data(task);
    GError *error = NULL;
    gboolean ok = g_task_propagate_boolean(task, &error);
    self->active = NULL;
    if (!ok && !self->closed && self->account == job->account &&
        !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        /* Listening service errors contain only bounded, application-owned
         * explanations, never raw responses or credential-bearing URLs.
         * Retain each attempted event's cause even when its notice coalesces. */
        const gchar *reason = error && error->domain == G_IO_ERROR && *error->message ?
            error->message : "The service request failed";
        g_message("Geezer listening history: %s: %.511s",
            job->announce ? "start-announcement" : "final-duration-report", reason);
        warning(self, "Listening-history update could not be confirmed. Playback can continue.");
    }
    g_clear_error(&error);
    dispatch(self);
    g_signal_emit(self, signals[CHANGED], 0);
}

static void dispatch(GeezerListening *self)
{
    if (self->active || self->closed) return;
    ListenJob *job = g_queue_pop_head(&self->jobs);
    if (!job) return;
    self->active = job;
    GTask *task = g_task_new(self, job->account->cancel, job_done, NULL);
    g_task_set_task_data(task, job, job_free);
    /* Keep the admitted slot until worker completion is delivered, including
     * on cancellation. Never run two requests against one cached session. */
    g_task_set_return_on_cancel(task, FALSE);
    g_task_run_in_thread(task, run_job);
    g_object_unref(task);
}

guint geezer_listening_pending(GeezerListening *self)
{
    return g_queue_get_length(&self->jobs) + (self->active ? 1u : 0u);
}

static void enqueue(GeezerListening *self, const ListenOccurrence *occurrence,
                    gboolean announce, gboolean skipped)
{
    if (self->closed || !self->account) return;
    if (geezer_listening_pending(self) >= GEEZER_LISTENING_MAX_PENDING) {
        warning(self, "Listening history updates are delayed; some could not be sent.");
        return;
    }
    ListenJob *job = g_new0(ListenJob, 1);
    job->account = account_ref(self->account);
    job->announce = announce;
    job->report = (GeezerListenReport){
        .track_id = g_strdup(occurrence->id),
        .format = announce ? NULL : g_strdup(occurrence->format),
        .stream_id = announce ? NULL : g_strdup(occurrence->uuid),
        .started_at = occurrence->snapshot.started_at_us / G_USEC_PER_SEC,
        .listened_seconds = occurrence->snapshot.listened_us / G_USEC_PER_SEC,
        .pauses = occurrence->snapshot.pauses,
        .seeks = occurrence->snapshot.seeks,
        .skipped = skipped, .in_mix = occurrence->in_mix, .shuffled = occurrence->shuffled
    };
    g_queue_push_tail(&self->jobs, job);
    dispatch(self);
    g_signal_emit(self, signals[CHANGED], 0);
}

void geezer_listening_begin(GeezerListening *self, const GeezerTrack *track,
    guint64 player_generation, gboolean in_mix, gboolean shuffled)
{
    if (self->closed) return;
    guint64 revision = ++self->revision;
    if (self->occurrence.id)
        geezer_listening_finish(self, &self->occurrence.snapshot, TRUE);
    if (self->closed || revision != self->revision || !track || !track->id || !*track->id || !self->account ||
        !geezer_config_valid_arl(self->account->config.arl)) return;
    g_autofree gchar *path = g_strdup_printf("/track/%s", track->id);
    g_autofree gchar *canonical = geezer_service_favourite_path(path);
    if (!canonical || !player_generation) return;
    const gchar *format = track->media_format;
    if (!format || (strcmp(format, "MP3_128") && strcmp(format, "MP3_320") && strcmp(format, "FLAC"))) {
        warning(self, "Listening history is unavailable for this audio format.");
        return;
    }
    self->occurrence = (ListenOccurrence){
        .id = g_strdup(canonical + strlen("/track/")),
        .format = g_strdup(format), .uuid = stream_uuid(), .generation = player_generation,
        .in_mix = in_mix, .shuffled = shuffled,
        .snapshot = {.generation = player_generation}
    };
}

void geezer_listening_update(GeezerListening *self, const GeezerListeningSnapshot *snapshot)
{
    ListenOccurrence *occurrence = &self->occurrence;
    if (self->closed || !occurrence->id || !snapshot ||
        snapshot->generation != occurrence->generation || !snapshot->started ||
        snapshot->started_at_us <= 0 || snapshot->listened_us <= 0) return;
    if (occurrence->snapshot.started && snapshot->listened_us < occurrence->snapshot.listened_us) return;
    occurrence->snapshot = *snapshot;
    if (!occurrence->announced) {
        /* Mark before emitting signals, including when the bounded queue is
         * full. No repeated tick or uncertain outcome retries this event. */
        occurrence->announced = TRUE;
        enqueue(self, occurrence, TRUE, FALSE);
    }
}

void geezer_listening_finish(GeezerListening *self,
    const GeezerListeningSnapshot *snapshot, gboolean skipped)
{
    if (self->closed || !self->occurrence.id ||
        (snapshot && snapshot->generation != self->occurrence.generation)) return;
    g_autofree gchar *identity = g_strdup(self->occurrence.uuid);
    geezer_listening_update(self, snapshot);
    if (self->closed || g_strcmp0(identity, self->occurrence.uuid)) return;
    /* Clear active identity before emitting queue-change callbacks. A handler
     * can stop again or begin a new track without duplicating this completion. */
    ListenOccurrence completed = self->occurrence;
    memset(&self->occurrence, 0, sizeof self->occurrence);
    if (completed.snapshot.started && completed.snapshot.listened_us >= G_USEC_PER_SEC)
        enqueue(self, &completed, FALSE, skipped);
    occurrence_clear(&completed);
}

void geezer_listening_set_account(GeezerListening *self, const GeezerConfig *config, const gchar *id)
{
    if (self->closed || !config) return;
    /* A quality change on the same account need not discard in-flight listens;
     * each occurrence already owns the actual resolved format. */
    gboolean enabled = !config->disable_listening_history && geezer_canonical_id_valid(id);
    if (!enabled) {
        if (!self->account) return;
    } else if (self->account && !strcmp(self->account->config.active_id, id) &&
               !g_strcmp0(self->account->config.arl, config->arl)) return;
    ++self->revision;
    occurrence_clear(&self->occurrence);
    if (self->account) g_cancellable_cancel(self->account->cancel);
    g_queue_clear_full(&self->jobs, job_free);
    g_clear_pointer(&self->account, account_unref);
    if (enabled) {
        self->account = account_new(config, id);
#ifdef GEEZER_TESTING
        self->account->transport = self->transport;
        self->account->transport_data = self->transport_data;
#endif
    }
    self->last_warning = 0;
    g_signal_emit(self, signals[CHANGED], 0);
}

void geezer_listening_shutdown(GeezerListening *self)
{
    if (self->closed) return;
    self->closed = TRUE;
    ++self->revision;
    occurrence_clear(&self->occurrence);
    if (self->account) g_cancellable_cancel(self->account->cancel);
    if (self->active) g_cancellable_cancel(self->active->account->cancel);
    g_queue_clear_full(&self->jobs, job_free);
    g_signal_emit(self, signals[CHANGED], 0);
}

static void listening_dispose(GObject *object)
{
    GeezerListening *self = GEEZER_LISTENING(object);
    geezer_listening_shutdown(self);
    g_clear_pointer(&self->account, account_unref);
    G_OBJECT_CLASS(geezer_listening_parent_class)->dispose(object);
}

static void geezer_listening_class_init(GeezerListeningClass *klass)
{
    G_OBJECT_CLASS(klass)->dispose = listening_dispose;
    signals[CHANGED] = g_signal_new("changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
                                    0, NULL, NULL, NULL, G_TYPE_NONE, 0);
    signals[WARNING] = g_signal_new("warning", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
                                    0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
}

static void geezer_listening_init(GeezerListening *self)
{ g_queue_init(&self->jobs); }

GeezerListening *geezer_listening_new(void)
{ return g_object_new(GEEZER_TYPE_LISTENING, NULL); }

#ifdef GEEZER_TESTING
void geezer_listening_test_set_transport(GeezerListening *self,
    GeezerTestTransport transport, gpointer data)
{
    g_return_if_fail(geezer_listening_pending(self) == 0);
    self->transport = transport;
    self->transport_data = data;
    if (self->account) {
        self->account->transport = transport;
        self->account->transport_data = data;
        geezer_service_free(self->account->service);
        self->account->service = NULL;
    }
}
#endif
