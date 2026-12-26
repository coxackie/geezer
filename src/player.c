#include "player.h"
#include "stream.h"

#include <gst/gst.h>
#include <gst/base/gstbasesrc.h>
#include <openssl/crypto.h>
#include <math.h>
#include <string.h>

/* Public controls update a small snapshot on the owner main context and send
 * commands to one audio thread. That thread alone changes pipeline state.
 * GStreamer also calls source/probe handlers on its streaming threads: those
 * handlers use the player mutex and send weak notifications back to the owner.
 * Never hold the mutex while changing pipeline state or joining a worker. */

/* A short, bounded native queue absorbs transient delivery stalls. This is
 * compressed/parsed input buffering, not a complete-track download. */
#define STREAM_BUFFER_BYTES (2u * 1024u * 1024u)
#define STREAM_BUFFER_TIME (5 * GST_SECOND)

/* Stream parameters belong to one immutable preparation occurrence. Mutable
 * admission flags are protected by the player's mutex; cancellation is atomic
 * because a source may still be retiring after its reservation was replaced. */
typedef struct {
    gint references, cancelled;
    guint64 id, token, generation;
    gint64 duration_us;
    gdouble normalise_db;
    gchar *media, *track, *key, *uri;
    gboolean submitted, input_finished;
#ifdef GEEZER_TESTING
    int test_fd;
#endif
} MediaTicket;

static MediaTicket *ticket_ref(MediaTicket *ticket)
{
    if (ticket) g_atomic_int_inc(&ticket->references);
    return ticket;
}
static void ticket_unref(gpointer data)
{
    MediaTicket *ticket = data;
    if (!ticket || !g_atomic_int_dec_and_test(&ticket->references)) return;
    g_free(ticket->media); g_free(ticket->track); g_free(ticket->uri);
    if (ticket->key) { OPENSSL_cleanse(ticket->key, strlen(ticket->key)); g_free(ticket->key); }
    g_free(ticket);
}

/* A private URI source presents the decrypted file as seekable bytes. Its
 * callbacks execute on GStreamer/engine threads, never the GTK thread. */
typedef struct {
    GstBaseSrc parent;
    /* state_lock protects the cancellation handle; io_lock serializes reads,
     * size queries and final close. Cancellation never waits for network I/O. */
    GMutex state_lock, io_lock;
    gchar *uri;
    geezer_stream *stream;
    MediaTicket *ticket; /* Owns the immutable URL/key until this source retires. */
    gboolean flushing;
    GeezerPlayer *owner; /* bounded by the owning pipeline's lifetime */
} GeezerSource;
typedef GstBaseSrcClass GeezerSourceClass;
static void source_uri_iface_init(gpointer iface, gpointer data);
static gboolean source_allowed(GeezerPlayer *player, guint64 generation);
G_DEFINE_TYPE_WITH_CODE(GeezerSource, geezer_source, GST_TYPE_BASE_SRC,
                       G_IMPLEMENT_INTERFACE(GST_TYPE_URI_HANDLER, source_uri_iface_init))

static void clear_secret(gchar **value)
{
    if (*value) OPENSSL_cleanse(*value, strlen(*value));
    g_clear_pointer(value, g_free);
}

static gboolean source_start(GstBaseSrc *base)
{
    GeezerSource *s = (GeezerSource *)base;
    char error[256] = {0};
    g_mutex_lock(&s->state_lock);
    /* A replacement can happen between source-setup and start. Checking the
     * owner's generation while publishing the cancellation handle closes
     * that race, even before the first network operation. */
    if (!s->ticket || !source_allowed(s->owner, s->ticket->generation) ||
        g_atomic_int_get(&s->ticket->cancelled)) {
        g_mutex_unlock(&s->state_lock);
        return FALSE;
    }
    s->flushing = FALSE;
    s->stream = geezer_stream_open(s->ticket->media, s->ticket->track,
                                   s->ticket->key, error, sizeof error);
#ifdef GEEZER_TESTING
    if (s->stream && s->ticket->test_fd >= 0)
        geezer_stream_test_connect_fd(s->stream, s->ticket->test_fd);
#endif
    gboolean ok = s->stream != NULL;
    g_mutex_unlock(&s->state_lock);
    if (!ok) GST_ELEMENT_ERROR(s, RESOURCE, OPEN_READ,
                               ("Cannot prepare the audio stream"), (NULL));
    return ok;
}

static gboolean source_unlock(GstBaseSrc *base)
{
    GeezerSource *s = (GeezerSource *)base;
    g_mutex_lock(&s->state_lock);
    s->flushing = TRUE;
    if (s->stream) geezer_stream_cancel(s->stream);
    g_mutex_unlock(&s->state_lock);
    return TRUE;
}

static gboolean source_unlock_stop(GstBaseSrc *base)
{
    GeezerSource *s = (GeezerSource *)base;
    g_mutex_lock(&s->state_lock);
    s->flushing = FALSE;
    if (s->stream) geezer_stream_resume(s->stream);
    g_mutex_unlock(&s->state_lock);
    return TRUE;
}

static gboolean source_stop(GstBaseSrc *base)
{
    GeezerSource *s = (GeezerSource *)base;
    source_unlock(base);
    g_mutex_lock(&s->io_lock);
    g_mutex_lock(&s->state_lock);
    geezer_stream *stream = s->stream;
    s->stream = NULL;
    g_mutex_unlock(&s->state_lock);
    geezer_stream_close(stream);
    g_mutex_unlock(&s->io_lock);
    return TRUE;
}

static gboolean source_size(GstBaseSrc *base, guint64 *size)
{
    GeezerSource *s = (GeezerSource *)base;
    g_mutex_lock(&s->io_lock);
    g_mutex_lock(&s->state_lock);
    geezer_stream *stream = s->stream;
    gboolean flushing = s->flushing;
    g_mutex_unlock(&s->state_lock);
    gint64 total = stream && !flushing ? geezer_stream_size(stream) : -1;
    g_mutex_unlock(&s->io_lock);
    if (total < 0) return FALSE;
    *size = (guint64)total;
    return TRUE;
}

static gboolean source_seekable(GstBaseSrc *base)
{
    (void)base;
    return TRUE;
}

static gboolean source_query(GstBaseSrc *base, GstQuery *query)
{
    gboolean ok = GST_BASE_SRC_CLASS(geezer_source_parent_class)->query(base, query);
    if (ok && GST_QUERY_TYPE(query) == GST_QUERY_SCHEDULING) {
        GstSchedulingFlags flags;
        gint minimum, maximum, alignment;
        gst_query_parse_scheduling(query, &flags, &minimum, &maximum, &alignment);
        /* The private URI scheme is not on GStreamer's HTTP scheme list.
         * Preserve seek/pull support while telling urisourcebin that reads
         * depend on network delivery and benefit from its native buffering. */
        gst_query_set_scheduling(query, flags | GST_SCHEDULING_FLAG_BANDWIDTH_LIMITED,
                                 minimum, maximum, alignment);
    }
    return ok;
}

static GstFlowReturn source_create(GstBaseSrc *base, guint64 offset, guint length,
                                   GstBuffer **out)
{
    GeezerSource *s = (GeezerSource *)base;
    *out = NULL;
    if (offset > G_MAXINT64 || (guint64)length > G_MAXINT64 - offset)
        return GST_FLOW_ERROR;
    /* Push mode normally asks for the configured 64 KiB block. Pull-mode
     * decoders may request more: honor those requests, never silently shorten
     * them. Refuse unreasonable allocations explicitly instead of reporting
     * a successful short buffer, which means EOF to many demuxers. */
    if (length > 16u * 1024u * 1024u) {
        GST_ELEMENT_ERROR(s, RESOURCE, READ,
                          ("Audio decoder requested an oversized buffer"), (NULL));
        return GST_FLOW_ERROR;
    }
    GstBuffer *buffer = gst_buffer_new_allocate(NULL, length, NULL);
    if (!buffer) return GST_FLOW_ERROR;
    GstMapInfo map;
    if (!gst_buffer_map(buffer, &map, GST_MAP_WRITE)) {
        gst_buffer_unref(buffer);
        return GST_FLOW_ERROR;
    }
    g_mutex_lock(&s->io_lock);
    g_mutex_lock(&s->state_lock);
    geezer_stream *stream = s->stream;
    gboolean flushing = s->flushing;
    g_mutex_unlock(&s->state_lock);
    gsize filled = 0;
    gboolean failed = stream == NULL;
    if (!flushing && stream && length) {
        failed = geezer_stream_seek(stream, (gint64)offset) < 0;
        while (!failed && filled < length) {
            ssize_t got = geezer_stream_read(stream, map.data + filled, length - filled);
            if (got < 0) { failed = TRUE; break; }
            if (!got) break;
            filled += (gsize)got;
        }
    }
    g_mutex_lock(&s->state_lock);
    flushing = s->flushing || (s->ticket && g_atomic_int_get(&s->ticket->cancelled));
    g_mutex_unlock(&s->state_lock);
    g_mutex_unlock(&s->io_lock);
    gst_buffer_unmap(buffer, &map);
    if (flushing || failed) {
        gst_buffer_unref(buffer);
        if (flushing) return GST_FLOW_FLUSHING;
        GST_ELEMENT_ERROR(s, RESOURCE, READ,
                          ("Cannot read the audio stream"), (NULL));
        return GST_FLOW_ERROR;
    }
    if (length && !filled) {
        gst_buffer_unref(buffer);
        return GST_FLOW_EOS;
    }
    /* stream_read may stop at its cache boundary. GstBaseSrc::create may
     * return fewer bytes only at the actual end of the complete media. */
    gst_buffer_resize(buffer, 0, filled);
    GST_BUFFER_OFFSET(buffer) = offset;
    GST_BUFFER_OFFSET_END(buffer) = offset + filled;
    *out = buffer;
    return GST_FLOW_OK;
}

static GstURIType source_uri_type(GType type)
{
    (void)type;
    return GST_URI_SRC;
}

static const gchar *const *source_protocols(GType type)
{
    (void)type;
    static const gchar *protocols[] = {"geezer-media", NULL};
    return protocols;
}

static gchar *source_get_uri(GstURIHandler *handler)
{
    GeezerSource *s = (GeezerSource *)handler;
    return g_strdup(s->uri);
}

static gboolean source_set_uri(GstURIHandler *handler, const gchar *uri,
                               GError **error)
{
    GeezerSource *s = (GeezerSource *)handler;
    if (!uri || !g_str_has_prefix(uri, "geezer-media://")) {
        g_set_error_literal(error, GST_URI_ERROR, GST_URI_ERROR_BAD_URI,
                            "Unsupported media reference");
        return FALSE;
    }
    g_free(s->uri);
    s->uri = g_strdup(uri);
    return TRUE;
}

static void source_uri_iface_init(gpointer interface, gpointer data)
{
    (void)data;
    GstURIHandlerInterface *iface = interface;
    iface->get_type = source_uri_type;
    iface->get_protocols = source_protocols;
    iface->get_uri = source_get_uri;
    iface->set_uri = source_set_uri;
}

static void source_finalize(GObject *object)
{
    GeezerSource *s = (GeezerSource *)object;
    source_stop(GST_BASE_SRC(s));
    g_free(s->uri);
    ticket_unref(s->ticket);
    g_mutex_clear(&s->state_lock); g_mutex_clear(&s->io_lock);
    G_OBJECT_CLASS(geezer_source_parent_class)->finalize(object);
}

static void geezer_source_class_init(GeezerSourceClass *klass)
{
    GObjectClass *object = G_OBJECT_CLASS(klass);
    GstBaseSrcClass *source = GST_BASE_SRC_CLASS(klass);
    GstElementClass *element = GST_ELEMENT_CLASS(klass);
    object->finalize = source_finalize;
    source->start = source_start; source->stop = source_stop;
    source->unlock = source_unlock; source->unlock_stop = source_unlock_stop;
    source->get_size = source_size; source->is_seekable = source_seekable;
    source->query = source_query;
    source->create = source_create;
    gst_element_class_set_static_metadata(element, "Geezer stream", "Source/Audio",
                                          "Seekable decrypted audio source", "Geezer contributors");
    GstCaps *caps = gst_caps_new_any();
    GstPadTemplate *pad = gst_pad_template_new("src", GST_PAD_SRC, GST_PAD_ALWAYS, caps);
    gst_element_class_add_pad_template(element, pad);
    gst_caps_unref(caps);
}

static void geezer_source_init(GeezerSource *s)
{
    g_mutex_init(&s->state_lock); g_mutex_init(&s->io_lock);
    gst_base_src_set_format(GST_BASE_SRC(s), GST_FORMAT_BYTES);
    gst_base_src_set_blocksize(GST_BASE_SRC(s), 64u * 1024u);
}

typedef enum { CMD_LOAD, CMD_PLAY, CMD_PAUSE, CMD_STOP, CMD_SEEK, CMD_VOLUME,
               CMD_QUIT, CMD_ARM_NEXT, CMD_RECONCILE, CMD_EQUALISER } CommandKind;
typedef struct {
    CommandKind kind;
    guint64 generation, seek_id, seek_generation;
    gchar *uri, *track, *key;
    gint64 position;
    gdouble volume, normalise_db;
    gboolean allow_restart, fresh_restart;
#ifdef GEEZER_TESTING
    int test_fd;
#endif
} Command;

struct _GeezerPlayer {
    GObject parent;
    GMutex mutex;
    GCond arms_idle;
    guint native_arms;
    GMainContext *context;
    GSource *changed_source;
    guint64 changed_generation;
    GAsyncQueue *commands;
    GThread *thread;
    GstElement *pipeline, *preamp, *equaliser;
    GeezerEqualiser eq; /* Owner context, including inaudible edits. */
    gdouble eq_gains[GEEZER_EQ_BANDS], preamp_db; /* Effective settings, under mutex. */
    gboolean eq_pending, normalise_volume;
    gint eq_rate;
    gdouble applied_db; /* Only accessed on the preamp's serialised buffer path. */
    gulong gain_probe;
#ifdef GEEZER_TESTING
    GstElement *test_audio_sink;
#endif
    GstPad *meter_pad;
    gulong meter_probe;
    GstBus *bus;
    GeezerSource *source, *next_source;
    MediaTicket *current_ticket, *next_ticket, *input_ticket;
    guint64 ticket_serial;
    GeezerPlayerTransition *transition;
    GeezerPlayerState transition_state;
    gint64 transition_position, transition_duration;
    gboolean transition_loading, transition_seekable;
    gboolean resetting, reconcile_pending, arm_command_pending;
    guint output_group, observed_group;
    GstSegment next_segment;
    gboolean next_segment_valid;
    guint64 generation;
    guint64 source_generation;
    GeezerPlayerState state;
    gboolean loading, seekable, disposed;
    gint64 position, duration;
    gint64 resume_confirmed, pending_seek_us; /* -1 means no pending target; zero is a seek. */
    guint64 seek_id; /* Monotonic across loads, including stopped replays. */
    gboolean seek_pending; /* Through owner delivery, not just engine clock confirmation. */
    gdouble volume;
    GeezerListeningSnapshot listening;
    guint64 meter_generation;
    GstSegment meter_segment;
    gboolean meter_segment_valid, meter_flushing, meter_coverage_valid;
    gboolean actual_playing, listen_buffering, listen_seeking, listen_frozen;
    gboolean listen_sample_valid;
    gint64 meter_begin, meter_end, listen_position, listen_monotonic;
#ifdef GEEZER_TESTING
    int test_fd;
    void (*test_before_buffering)(gpointer);
    gpointer test_before_buffering_data;
    guint test_changed_sources;
    gint test_seek_notifications;
#endif
};
G_DEFINE_TYPE(GeezerPlayer, geezer_player, G_TYPE_OBJECT)

enum { SIGNAL_CHANGED, SIGNAL_EOS, SIGNAL_ERROR, SIGNAL_SEEKED,
       SIGNAL_TRANSITION, SIGNAL_NEXT_FAILED, SIGNAL_EQUALISER_CHANGED, N_SIGNALS };
static guint signals[N_SIGNALS];
static void notify_player(GeezerPlayer *p, guint64 generation, guint signal,
                          const gchar *error, gint64 position);
static void arm_next(GeezerPlayer *p);
static void queue_arm(GeezerPlayer *p);
static void post_command(GeezerPlayer *p, Command *command);
static void listening_sample_locked(GeezerPlayer *p, gint64 position, gboolean valid,
                                    gint64 monotonic, gint64 real);

/* Caller holds mutex. */
static void replace_ticket(MediaTicket **slot, MediaTicket *value)
{
    MediaTicket *old = *slot;
    *slot = ticket_ref(value);
    ticket_unref(old);
}

static MediaTicket *ticket_new_locked(GeezerPlayer *p, guint64 token,
    const gchar *uri, const gchar *track, const gchar *key, gdouble normalise_db)
{
    MediaTicket *ticket = g_new0(MediaTicket, 1);
    ticket->references = 1; ticket->id = ++p->ticket_serial; ticket->duration_us = -1;
    ticket->generation = p->generation; ticket->token = token;
    ticket->normalise_db = isfinite(normalise_db) ? MIN(0., normalise_db) : 0.;
    ticket->media = g_strdup(uri); ticket->track = g_strdup(track); ticket->key = g_strdup(key);
    ticket->uri = track ? g_strdup_printf("geezer-media://%" G_GUINT64_FORMAT, ticket->id) : g_strdup(uri);
#ifdef GEEZER_TESTING
    ticket->test_fd = p->test_fd;
#endif
    return ticket;
}


/* All listening fields are protected by mutex. The passive final-output probe
 * observes timestamps and caps: it never changes, retains or synchronizes buffers.
 * GstBaseSink's position query may extrapolate while starved, so position is
 * capped at audio actually delivered toward the sink before being counted. */
static void listening_coverage_clear_locked(GeezerPlayer *p)
{
    p->meter_coverage_valid = FALSE;
    p->listen_sample_valid = FALSE;
}

static void listening_reset_locked(GeezerPlayer *p)
{
    guint64 next = p->listening.generation + 1;
    memset(&p->listening, 0, sizeof p->listening);
    p->listening.generation = next;
    p->resume_confirmed = 0;
    p->pending_seek_us = -1;
    p->seek_pending = FALSE;
    p->actual_playing = p->listen_buffering = p->listen_seeking = FALSE;
    p->listen_frozen = FALSE;
    p->meter_segment_valid = p->meter_flushing = FALSE;
    listening_coverage_clear_locked(p);
}

static void meter_buffer_locked(GeezerPlayer *p, GstBuffer *buffer)
{
    if (!p->meter_segment_valid || p->meter_flushing ||
        !GST_BUFFER_PTS_IS_VALID(buffer) || !GST_BUFFER_DURATION_IS_VALID(buffer) ||
        GST_BUFFER_DURATION(buffer) > GST_CLOCK_TIME_NONE - GST_BUFFER_PTS(buffer) - 1)
        return;
    guint64 begin, end;
    if (!gst_segment_clip(&p->meter_segment, GST_FORMAT_TIME, GST_BUFFER_PTS(buffer),
                          GST_BUFFER_PTS(buffer) + GST_BUFFER_DURATION(buffer), &begin, &end))
        return;
    begin = gst_segment_to_stream_time(&p->meter_segment, GST_FORMAT_TIME, begin);
    end = gst_segment_to_stream_time(&p->meter_segment, GST_FORMAT_TIME, end);
    if (!GST_CLOCK_TIME_IS_VALID(begin) || !GST_CLOCK_TIME_IS_VALID(end) || end <= begin)
        return;
    gint64 first = (gint64)(begin / GST_USECOND), last = (gint64)(end / GST_USECOND);
    /* A discontinuous interval cannot make the intervening gap listenable.
     * Prefer a conservative new baseline over retaining unbounded intervals. */
    if (!p->meter_coverage_valid || first > p->meter_end + 1000 || last < p->meter_begin) {
        listening_coverage_clear_locked(p);
        p->meter_begin = first;
        p->meter_end = last;
        p->meter_coverage_valid = TRUE;
    } else {
        p->meter_begin = MIN(p->meter_begin, first);
        p->meter_end = MAX(p->meter_end, last);
    }
}

/* Native STREAM_START identifies a new output stream; promotion waits for
 * its first decoded buffer. The outgoing meter is retained across B's early
 * STREAM_START/SEGMENT, so source preroll cannot create a phantom listen. */
static gboolean promote_next_locked(GeezerPlayer *p)
{
    MediaTicket *next = p->next_ticket;
    if (!next || !next->submitted || g_atomic_int_get(&next->cancelled) ||
        p->transition || !p->next_segment_valid) return FALSE;
    listening_sample_locked(p, p->meter_end, p->meter_coverage_valid,
                            g_get_monotonic_time(), g_get_real_time());
    GeezerPlayerTransition *transition = g_new0(GeezerPlayerTransition, 1);
    transition->token = next->token;
    transition->previous = p->listening;
    transition->previous.completed = TRUE;
    p->transition_state = p->state;
    p->transition_position = p->position;
    p->transition_duration = p->duration;
    p->transition_loading = p->loading;
    p->transition_seekable = p->seekable;
    gboolean playing = p->actual_playing;
    listening_reset_locked(p);
    p->actual_playing = playing;
    p->loading = FALSE; p->position = 0; p->duration = next->duration_us;
    p->meter_generation = p->listening.generation;
    p->meter_segment = p->next_segment;
    p->meter_segment_valid = p->next_segment_valid;
    p->output_group = p->observed_group;
    transition->current = p->listening;
    p->transition = transition;
    if (p->current_ticket) g_atomic_int_set(&p->current_ticket->cancelled, TRUE);
    replace_ticket(&p->current_ticket, next);
    replace_ticket(&p->next_ticket, NULL);
    g_clear_object(&p->source);
    p->source = g_steal_pointer(&p->next_source);
    return TRUE;
}

/* STREAM_START has passed the downstream meter before the first buffer of that
 * group reaches this pad. Preparing a ticket alone must not change the gain. */
static GstPadProbeReturn preamp_buffer(GstPad *pad G_GNUC_UNUSED, GstPadProbeInfo *info G_GNUC_UNUSED, gpointer data)
{
    GeezerPlayer *p = data;
    g_mutex_lock(&p->mutex);
    MediaTicket *ticket = p->observed_group == p->output_group ? p->current_ticket : p->next_ticket;
    gdouble db = p->preamp_db + (p->normalise_volume && ticket ? ticket->normalise_db : 0.);
    g_mutex_unlock(&p->mutex);
    if (db != p->applied_db) {
        g_object_set(p->preamp, "amplification", pow(10., db / 20.), NULL);
        p->applied_db = db;
    }
    return GST_PAD_PROBE_OK;
}

static GstPadProbeReturn meter_probe(GstPad *pad, GstPadProbeInfo *info, gpointer data)
{
    (void)pad;
    GeezerPlayer *p = data;
    gboolean promoted = FALSE, drop = FALSE;
    guint64 generation;
    g_mutex_lock(&p->mutex);
    generation = p->generation;
    if (!p->disposed && p->source_generation == p->generation &&
        p->meter_generation == p->listening.generation && !p->listen_frozen) {
        if (GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM) {
            GstEvent *event = GST_PAD_PROBE_INFO_EVENT(info);
            switch (GST_EVENT_TYPE(event)) {
            case GST_EVENT_CAPS: {
                /* Only audioconvert separates the EQ from this meter; it cannot resample. */
                GstCaps *caps;
                gst_event_parse_caps(event, &caps);
                gst_structure_get_int(gst_caps_get_structure(caps, 0), "rate", &p->eq_rate);
                break;
            }
            case GST_EVENT_STREAM_START: {
                guint group = 0;
                if (!gst_event_parse_group_id(event, &group)) group = gst_event_get_seqnum(event);
                p->observed_group = group;
                if (!p->output_group) p->output_group = group;
                if (group == p->output_group) {
                    p->meter_segment_valid = FALSE;
                    listening_coverage_clear_locked(p);
                } else p->next_segment_valid = FALSE;
                break;
            }
            case GST_EVENT_FLUSH_START:
                p->meter_flushing = TRUE;
                listening_coverage_clear_locked(p);
                break;
            case GST_EVENT_FLUSH_STOP:
                p->meter_flushing = FALSE;
                listening_coverage_clear_locked(p);
                break;
            case GST_EVENT_SEGMENT: {
                const GstSegment *segment = NULL;
                gst_event_parse_segment(event, &segment);
                gboolean valid = segment && segment->format == GST_FORMAT_TIME &&
                    segment->rate == 1.0 && segment->applied_rate == 1.0;
                if (p->observed_group == p->output_group) {
                    p->meter_segment_valid = valid;
                    if (valid) p->meter_segment = *segment;
                    listening_coverage_clear_locked(p);
                } else {
                    p->next_segment_valid = valid;
                    if (valid) p->next_segment = *segment;
                }
                break;
            }
            default: break;
            }
        } else if (GST_PAD_PROBE_INFO_TYPE(info) &
                   (GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_BUFFER_LIST)) {
            if (p->observed_group != p->output_group) {
                promoted = promote_next_locked(p);
                drop = !promoted;
            }
            if (!drop) {
                if (GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_BUFFER)
                    meter_buffer_locked(p, GST_PAD_PROBE_INFO_BUFFER(info));
                else {
                    GstBufferList *buffers = GST_PAD_PROBE_INFO_BUFFER_LIST(info);
                    for (guint i = 0; i < gst_buffer_list_length(buffers); ++i)
                        meter_buffer_locked(p, gst_buffer_list_get(buffers, i));
                }
            }
        }
    } else if (GST_PAD_PROBE_INFO_TYPE(info) &
               (GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_BUFFER_LIST)) {
        /* A newer transport or Stop can revoke output before asynchronous
         * engine teardown reaches this pad. Never pass its stale audio on. */
        drop = TRUE;
    }
    g_mutex_unlock(&p->mutex);
    if (promoted) notify_player(p, generation, SIGNAL_TRANSITION, NULL, 0);
    return drop ? GST_PAD_PROBE_DROP : GST_PAD_PROBE_OK;
}

static void listening_sample_locked(GeezerPlayer *p, gint64 position, gboolean valid,
                                    gint64 monotonic, gint64 real)
{
    if (!valid || p->listen_frozen || p->state != GEEZER_PLAYER_PLAYING ||
        !p->actual_playing || p->loading || p->listen_buffering || p->listen_seeking ||
        p->meter_flushing || !p->meter_coverage_valid) {
        p->listen_sample_valid = FALSE;
        return;
    }
    position = CLAMP(position, p->meter_begin, p->meter_end);
    gint64 delta = 0;
    if (p->listen_sample_valid) {
        if (position > p->listen_position && monotonic > p->listen_monotonic)
            delta = MIN(position - p->listen_position, monotonic - p->listen_monotonic);
    } else if (!p->listening.started && position > p->meter_begin) {
        /* The first PLAYING observation can be just after the first buffer's
         * presentation. Retain that small initial interval, never a seek jump. */
        delta = MIN(position - p->meter_begin, 250 * G_TIME_SPAN_MILLISECOND);
    }
    if (delta > 0) {
        if (!p->listening.started) {
            p->listening.started = TRUE;
            p->listening.started_at_us = real - delta;
        }
        p->listening.listened_us += MIN(delta, G_MAXINT64 - p->listening.listened_us);
    }
    p->listen_sample_valid = TRUE;
    p->listen_position = position;
    p->listen_monotonic = monotonic;
}

typedef struct {
    GWeakRef player;
    guint64 generation, seek_id;
    guint signal;
    gint64 position;
    gchar *error;
} Notification;

static gboolean notification_current_locked(GeezerPlayer *p, guint signal, guint64 generation)
{
    /* Gapless successors share a load, but never a seek destination. */
    return !p->disposed && generation == (signal == SIGNAL_SEEKED ? p->listening.generation : p->generation);
}

static gboolean deliver(gpointer data)
{
    Notification *n = data;
    GeezerPlayer *p = g_weak_ref_get(&n->player);
    if (!p) return G_SOURCE_REMOVE;
    g_mutex_lock(&p->mutex);
    GSource *changed = NULL;
    guint64 generation = n->generation;
    if (n->signal == SIGNAL_CHANGED) {
        /* Samples already update the shared snapshot on the engine thread.
         * Deliver only its newest valid generation. Release this slot before
         * emitting so a new/reentrant sample can queue one later delivery. */
        changed = p->changed_source;
        p->changed_source = NULL;
        generation = p->changed_generation;
    }
    gboolean current = notification_current_locked(p, n->signal, generation);
    g_mutex_unlock(&p->mutex);
    if (changed) g_source_unref(changed);
    if (current) {
        geezer_player_sync_transition(p);
        /* A transition callback may synchronously load/Stop another item. */
        g_mutex_lock(&p->mutex);
        current = notification_current_locked(p, n->signal, generation);
        /* Older completions still emit in order, but cannot settle a newer seek. */
        if (current && n->seek_id && n->seek_id == p->seek_id) p->seek_pending = FALSE;
        g_mutex_unlock(&p->mutex);
    }
    if (current && n->signal != SIGNAL_TRANSITION) {
        if (n->signal == SIGNAL_NEXT_FAILED)
            g_signal_emit(p, signals[n->signal], 0, (guint64)n->position);
        else if (n->signal == SIGNAL_ERROR)
            g_signal_emit(p, signals[n->signal], 0, n->error);
        else if (n->signal == SIGNAL_SEEKED)
            g_signal_emit(p, signals[n->signal], 0, n->position);
        else g_signal_emit(p, signals[n->signal], 0);
    }
    g_object_unref(p);
    return G_SOURCE_REMOVE;
}

static void notification_free(gpointer data)
{
    Notification *n = data;
    g_weak_ref_clear(&n->player);
    g_free(n->error); g_free(n);
}

/* Caller holds mutex. A stale producer must not overwrite the generation of
 * a newer pending sample. Distinct transport events never use this slot. */
static gboolean changed_already_pending(GeezerPlayer *p, guint64 generation)
{
    if (p->disposed || generation != p->generation) return TRUE;
    p->changed_generation = generation;
    return p->changed_source != NULL;
}

static void queue_notification(GeezerPlayer *p, guint64 generation, guint signal,
                               const gchar *error, gint64 position, guint64 seek_id)
{
    if (signal == SIGNAL_CHANGED) {
        g_mutex_lock(&p->mutex);
        gboolean pending = changed_already_pending(p, generation);
        g_mutex_unlock(&p->mutex);
        if (pending) return;
    }
    Notification *n = g_new0(Notification, 1);
    g_weak_ref_init(&n->player, p);
    n->generation = generation; n->signal = signal; n->seek_id = seek_id;
    n->error = g_strdup(error); n->position = position;
    /* An idle source always marshals to the owner; invoke() can run directly
     * if a worker happens to acquire an otherwise idle main context. */
    GSource *idle = g_idle_source_new();
    if (signal == SIGNAL_TRANSITION) g_source_set_priority(idle, G_PRIORITY_DEFAULT);
    g_source_set_callback(idle, deliver, n, notification_free);
    if (signal == SIGNAL_CHANGED) {
        /* Build weak ownership outside the state lock, then recheck against
         * disposal, a replacement generation or another producer. The player
         * owns one source reference, not a strong reference back to itself. */
        g_mutex_lock(&p->mutex);
        gboolean pending = changed_already_pending(p, generation);
        if (!pending) {
            p->changed_source = idle;
#ifdef GEEZER_TESTING
            ++p->test_changed_sources;
#endif
            g_source_attach(idle, p->context);
        }
        g_mutex_unlock(&p->mutex);
        if (pending) g_source_unref(idle);
    } else {
        g_source_attach(idle, p->context);
#ifdef GEEZER_TESTING
        if (seek_id) g_atomic_int_inc(&p->test_seek_notifications);
#endif
        g_source_unref(idle);
    }
}

static void notify_player(GeezerPlayer *p, guint64 generation, guint signal,
                          const gchar *error, gint64 position)
{
    queue_notification(p, generation, signal, error, position, 0);
}

static void command_free(Command *c)
{
    if (!c) return;
    g_free(c->uri); g_free(c->track); clear_secret(&c->key); g_free(c);
}

static void cancel_source(GeezerPlayer *p)
{
    g_mutex_lock(&p->mutex);
    GeezerSource *source = p->source ? g_object_ref(p->source) : NULL;
    GeezerSource *next = p->next_source ? g_object_ref(p->next_source) : NULL;
    g_mutex_unlock(&p->mutex);
    if (source) { source_unlock(GST_BASE_SRC(source)); g_object_unref(source); }
    if (next) { source_unlock(GST_BASE_SRC(next)); g_object_unref(next); }
}

static void post_command(GeezerPlayer *p, Command *command)
{
    g_async_queue_push(p->commands, command);
    gst_bus_post(p->bus, gst_message_new_application(GST_OBJECT(p->pipeline),
                  gst_structure_new_empty("geezer-command")));
}

static void queue_arm(GeezerPlayer *p)
{
    g_mutex_lock(&p->mutex);
    gboolean post = !p->arm_command_pending && !p->disposed;
    if (post) p->arm_command_pending = TRUE;
    guint64 generation = p->generation;
    g_mutex_unlock(&p->mutex);
    if (post) {
        Command *command = g_new0(Command, 1);
        command->kind = CMD_ARM_NEXT; command->generation = generation;
        post_command(p, command);
    }
}

static void source_setup(GstElement *pipeline, GstElement *source, gpointer data)
{
    (void)pipeline;
    GeezerPlayer *p = data;
    g_mutex_lock(&p->mutex);
    MediaTicket *ticket = ticket_ref(p->input_ticket);
    if (G_TYPE_CHECK_INSTANCE_TYPE(source, geezer_source_get_type())) {
        const gchar *uri = ((GeezerSource *)source)->uri;
        if (uri && (!ticket || g_strcmp0(uri, ticket->uri))) {
            ticket_unref(ticket); ticket = NULL;
            if (p->current_ticket && !g_strcmp0(uri, p->current_ticket->uri))
                ticket = ticket_ref(p->current_ticket);
            else if (p->next_ticket && !g_strcmp0(uri, p->next_ticket->uri))
                ticket = ticket_ref(p->next_ticket);
        }
    }
    gboolean current = ticket && ticket == p->current_ticket;
    if (ticket && G_TYPE_CHECK_INSTANCE_TYPE(source, geezer_source_get_type())) {
        GeezerSource *s = (GeezerSource *)source;
        /* The source can outlive its queue reservation. Its ticket reference
         * keeps the exact media and key alive without making another copy. */
        ticket_unref(s->ticket); s->ticket = ticket_ref(ticket);
        s->owner = p;
        if (current) g_set_object(&p->source, s);
        else if (ticket == p->next_ticket) g_set_object(&p->next_source, s);
    }
    g_mutex_unlock(&p->mutex);
    if (!ticket) return;
    /* Buffering messages come from the enclosing urisourcebin. Tag this
     * exact source ancestry, never the shared decoder or output pipeline. */
    g_object_set_data_full(G_OBJECT(source), "geezer-media-ticket", ticket_ref(ticket), ticket_unref);
    GstObject *ancestor = gst_object_get_parent(GST_OBJECT(source));
    while (ancestor && ancestor != GST_OBJECT(p->pipeline)) {
        GstElementFactory *factory = GST_IS_ELEMENT(ancestor) ?
            gst_element_get_factory(GST_ELEMENT(ancestor)) : NULL;
        if (factory && !g_strcmp0(gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory)), "urisourcebin")) {
            g_object_set_data_full(G_OBJECT(ancestor), "geezer-media-ticket", ticket_ref(ticket), ticket_unref);
            gst_object_unref(ancestor); ancestor = NULL; break;
        }
        GstObject *parent = gst_object_get_parent(ancestor);
        gst_object_unref(ancestor); ancestor = parent;
    }
    if (ancestor) gst_object_unref(ancestor);
    ticket_unref(ticket);
}

static MediaTicket *message_ticket(GstMessage *message)
{
    GstObject *source = gst_object_ref(GST_MESSAGE_SRC(message));
    MediaTicket *ticket = NULL;
    while (source) {
        ticket = g_object_get_data(G_OBJECT(source), "geezer-media-ticket");
        if (ticket) { ticket_ref(ticket); gst_object_unref(source); break; }
        GstObject *parent = gst_object_get_parent(source);
        gst_object_unref(source); source = parent;
    }
    return ticket;
}

static void arm_next(GeezerPlayer *p)
{
    g_mutex_lock(&p->mutex);
    MediaTicket *current = ticket_ref(p->current_ticket);
    gboolean query = current && p->input_ticket == current && p->next_ticket &&
        !p->next_ticket->submitted && !p->resetting && !p->native_arms;
    g_mutex_unlock(&p->mutex);
    gint64 duration = -1;
    if (query) gst_element_query_duration(p->pipeline, GST_FORMAT_TIME, &duration);
    g_mutex_lock(&p->mutex);
    if (query && duration >= 0 && current == p->current_ticket && p->input_ticket == current) {
        current->duration_us = duration / GST_USECOND;
        p->duration = current->duration_us;
    }
    ticket_unref(current);
    MediaTicket *next = p->next_ticket;
    gboolean arm = !p->disposed && !p->resetting && !p->transition && !p->native_arms &&
        p->state != GEEZER_PLAYER_STOPPED && p->current_ticket &&
        p->current_ticket->generation == p->generation &&
        p->input_ticket == p->current_ticket && p->current_ticket->input_finished &&
        next && !next->submitted && !g_atomic_int_get(&next->cancelled);
    if (arm) {
        ticket_ref(next); next->submitted = TRUE;
        ++p->native_arms;
        replace_ticket(&p->input_ticket, next);
    }
    g_mutex_unlock(&p->mutex);
    if (arm) {
        /* Native about-to-finish must be supplied synchronously. source-setup
         * may re-enter here, so never hold the player mutex across set(). */
        g_object_set(p->pipeline, "uri", next->uri, NULL);
        g_mutex_lock(&p->mutex);
        --p->native_arms;
        g_cond_broadcast(&p->arms_idle);
        gboolean another = p->next_ticket && !p->next_ticket->submitted &&
            !p->disposed && p->state != GEEZER_PLAYER_STOPPED;
        g_mutex_unlock(&p->mutex);
        ticket_unref(next);
        if (another) queue_arm(p);
    }
}

static void about_to_finish(GstElement *pipeline, gpointer data)
{
    GeezerPlayer *p = data;
    g_mutex_lock(&p->mutex);
    MediaTicket *input = ticket_ref(p->input_ticket);
    gboolean current = input && input == p->current_ticket && !p->native_arms;
    g_mutex_unlock(&p->mutex);
    gint64 duration = -1;
    /* Query before publishing the next URI, when native duration still
     * belongs to this input. Some short sources finish before the engine's
     * first ordinary state sample. This is never a listening-time estimate. */
    if (current) gst_element_query_duration(pipeline, GST_FORMAT_TIME, &duration);
    g_mutex_lock(&p->mutex);
    if (input && input == p->input_ticket) {
        input->input_finished = TRUE;
        if (duration >= 0 && input == p->current_ticket) {
            input->duration_us = duration / GST_USECOND;
            p->duration = input->duration_us;
        }
    }
    g_mutex_unlock(&p->mutex);
    ticket_unref(input);
    arm_next(p);
}

static void element_setup(GstElement *pipeline, GstElement *element, gpointer data)
{
    (void)pipeline; (void)data;
    GstElementFactory *factory = gst_element_get_factory(element);
    if (!factory) return;
    const gchar *name = gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory));
    if (!g_strcmp0(name, "flacdec")) {
        /* GStreamer 1.28.9's reused FLAC decoder can receive a late zero
         * timestamp from the next stream's headers, after already outputting
         * several frames. Its native decoder smoothing keeps sample-derived
         * timestamps continuous. FLUSH/seek still starts a new segment. */
        g_object_set(element, "tolerance", (gint64)GST_SECOND, NULL);
        return;
    }
    if (g_strcmp0(name, "multiqueue")) return;
    gboolean buffering = FALSE;
    g_object_get(element, "use-buffering", &buffering, NULL);
    if (buffering) {
        /* urisourcebin's parsed-stream path uses multiqueue and disables its
         * byte limit, unlike queue2 which honors playbin's buffer-size. Set
         * the same byte ceiling for that path; leave decoder queues alone. */
        g_object_set(element, "max-size-bytes", STREAM_BUFFER_BYTES, NULL);
    }
}

static gboolean source_allowed(GeezerPlayer *p, guint64 generation)
{
    if (!p) return FALSE;
    g_mutex_lock(&p->mutex);
    gboolean allowed = !p->disposed && p->generation == generation &&
                       p->state != GEEZER_PLAYER_STOPPED;
    g_mutex_unlock(&p->mutex);
    return allowed;
}

static gboolean is_current(GeezerPlayer *p, guint64 generation)
{
    g_mutex_lock(&p->mutex);
    gboolean current = p->generation == generation && !p->disposed;
    g_mutex_unlock(&p->mutex);
    return current;
}

typedef enum { POSITION_UNKNOWN, POSITION_CACHED, POSITION_MEASURED } PositionSource;

static gint64 output_position(GeezerPlayer *p, PositionSource *source)
{
    gint64 position = 0;
    gboolean valid = gst_element_query_position(p->pipeline, GST_FORMAT_TIME, &position) && position >= 0;
    g_mutex_lock(&p->mutex);
    gboolean ahead = p->input_ticket && p->current_ticket &&
        p->input_ticket != p->current_ticket && p->meter_segment_valid;
    GstSegment segment = p->meter_segment;
    gboolean playing = p->actual_playing;
    gint64 saved = p->position;
    g_mutex_unlock(&p->mutex);
    if (ahead) {
        *source = POSITION_CACHED;
        if (!playing) return saved;
        GstClock *clock = gst_element_get_clock(p->pipeline);
        GstClockTime base = gst_element_get_base_time(p->pipeline);
        GstClockTime now = clock ? gst_clock_get_time(clock) : GST_CLOCK_TIME_NONE;
        if (clock) gst_object_unref(clock);
        if (GST_CLOCK_TIME_IS_VALID(now) && GST_CLOCK_TIME_IS_VALID(base) && now >= base) {
            GstClockTime at = gst_segment_position_from_running_time(&segment, GST_FORMAT_TIME, now - base);
            GstClockTime stream = gst_segment_to_stream_time(&segment, GST_FORMAT_TIME, at);
            if (GST_CLOCK_TIME_IS_VALID(stream)) { *source = POSITION_MEASURED; return (gint64)(stream / GST_USECOND); }
        }
        return saved;
    }
    *source = valid ? POSITION_MEASURED : POSITION_UNKNOWN;
    return valid ? position / GST_USECOND : 0;
}

static void query_state(GeezerPlayer *p, guint64 generation, gboolean ready, guint64 issued_seek)
{
    g_mutex_lock(&p->mutex);
    gboolean active = p->generation == generation && p->state != GEEZER_PLAYER_STOPPED;
    gboolean own_input = p->input_ticket == p->current_ticket;
    guint64 occurrence = p->current_ticket ? p->current_ticket->id : 0;
    guint64 listen = p->listening.generation;
    gboolean confirm = p->pending_seek_us >= 0 && p->seek_id == issued_seek && !p->resetting;
    g_mutex_unlock(&p->mutex);
    if (!active) return;
    /* A bus wakeup (even ASYNC_DONE) may predate the latest flushing seek.
     * Query its clock only as confirmation once that seek was dispatched and
     * the pipeline has actually finished preroll. Never wait on this check. */
    if (confirm) confirm = gst_element_get_state(p->pipeline, NULL, NULL, 0) == GST_STATE_CHANGE_SUCCESS;
    PositionSource source;
    gint64 position = output_position(p, &source), duration = -1;
    gboolean position_valid = source != POSITION_UNKNOWN;
    gboolean seekable = FALSE;
    if (own_input) {
        gst_element_query_duration(p->pipeline, GST_FORMAT_TIME, &duration);
        GstQuery *query = gst_query_new_seeking(GST_FORMAT_TIME);
        if (gst_element_query(p->pipeline, query))
            gst_query_parse_seeking(query, NULL, &seekable, NULL, NULL);
        gst_query_unref(query);
    }
    g_mutex_lock(&p->mutex);
    if (p->generation == generation && p->current_ticket && p->current_ticket->id == occurrence) {
        /* A rebuilt source prerolls at zero before its restoration seek. Keep
         * the displayed (and save-on-Quit) position until a valid sample of
         * the restored timeline is available. */
        if (!p->resetting && position_valid) {
            p->position = position;
            /* Reusing the displayed clock while native input is ahead is not
             * evidence that the seek has landed on the current output. */
            if (source == POSITION_MEASURED && p->state != GEEZER_PLAYER_STOPPED &&
                p->listening.generation == listen && p->meter_generation == listen) {
                p->resume_confirmed = position;
                if (confirm && p->seek_id == issued_seek) p->pending_seek_us = -1;
            }
        }
        if (own_input && p->input_ticket == p->current_ticket) {
            if (duration >= 0) {
                p->duration = duration / GST_USECOND;
                p->current_ticket->duration_us = p->duration;
            }
            p->seekable = seekable;
        }
        if (ready && !p->resetting) p->loading = FALSE;
        listening_sample_locked(p, position, position_valid,
                                g_get_monotonic_time(), g_get_real_time());
    }
    g_mutex_unlock(&p->mutex);
    notify_player(p, generation, SIGNAL_CHANGED, NULL, 0);
}

/* Engine-only recovery for a withdrawn native input or a seek after input
 * advanced. Keep the audible occurrence/listen, rebuild its source, preroll
 * paused, then internally seek before restoring the requested state. */
static void settle_native_arms(GeezerPlayer *p)
{
    /* Engine thread only. Prevent publication after teardown without holding
     * the state lock across set_state(), which can join streaming callbacks. */
    g_mutex_lock(&p->mutex);
    p->resetting = TRUE;
    while (p->native_arms) g_cond_wait(&p->arms_idle, &p->mutex);
    g_mutex_unlock(&p->mutex);
}

static gboolean restart_current(GeezerPlayer *p, guint64 generation)
{
    g_mutex_lock(&p->mutex);
    gboolean active = !p->disposed && p->generation == generation &&
        p->state != GEEZER_PLAYER_STOPPED && p->current_ticket;
    if (active) p->resetting = TRUE;
    g_mutex_unlock(&p->mutex);
    if (!active) return FALSE;
    settle_native_arms(p);
    cancel_source(p);
    gst_element_set_state(p->pipeline, GST_STATE_NULL);
    gst_bus_set_flushing(p->bus, TRUE);
    gst_bus_set_flushing(p->bus, FALSE);
    g_mutex_lock(&p->mutex);
    if (p->disposed || p->generation != generation || p->state == GEEZER_PLAYER_STOPPED) {
        p->resetting = FALSE;
        g_mutex_unlock(&p->mutex); return FALSE;
    }
    MediaTicket *old = p->current_ticket;
    MediaTicket *ticket = ticket_new_locked(p, old->token, old->media, old->track, old->key, old->normalise_db);
    ticket->duration_us = old->duration_us;
#ifdef GEEZER_TESTING
    ticket->test_fd = old->test_fd;
#endif
    g_atomic_int_set(&old->cancelled, TRUE);
    replace_ticket(&p->current_ticket, ticket);
    replace_ticket(&p->input_ticket, ticket);
    g_clear_object(&p->source); g_clear_object(&p->next_source);
    p->output_group = p->observed_group = 0;
    p->next_segment_valid = p->meter_segment_valid = FALSE;
    p->meter_flushing = FALSE;
    p->actual_playing = FALSE; p->loading = TRUE;
    p->listen_seeking = TRUE; p->listen_buffering = FALSE;
    listening_coverage_clear_locked(p);
    g_mutex_unlock(&p->mutex);
    g_object_set(p->pipeline, "uri", ticket->uri, NULL);
    ticket_unref(ticket);
    return gst_element_set_state(p->pipeline, GST_STATE_PAUSED) != GST_STATE_CHANGE_FAILURE;
}

static void playback_error(GeezerPlayer *p, guint64 generation, const gchar *message)
{
    settle_native_arms(p);
    cancel_source(p);
    gst_element_set_state(p->pipeline, GST_STATE_NULL);
    g_mutex_lock(&p->mutex);
    if (p->generation == generation) {
        p->state = GEEZER_PLAYER_STOPPED;
        p->pending_seek_us = -1;
        p->loading = FALSE; p->seekable = FALSE;
        p->listen_frozen = TRUE;
        p->actual_playing = FALSE;
        p->listen_sample_valid = FALSE;
    }
    g_mutex_unlock(&p->mutex);
    notify_player(p, generation, SIGNAL_CHANGED, NULL, 0);
    notify_player(p, generation, SIGNAL_ERROR, message, 0);
}

typedef enum { PREROLL_NONE, PREROLL_RESTORE, PREROLL_LOAD_AT } Preroll;

/* Pipeline messages wake the engine; neither an old ASYNC_DONE nor the first
 * PAUSED notification alone proves a flushing seek has finished. Check the
 * actual state without blocking commands, including for synchronous preroll. */
static GstStateChangeReturn position_initial_load(GstElement *pipeline, gint64 position_us,
                                                  gboolean *seek_issued)
{
    GstState state;
    GstStateChangeReturn result = gst_element_get_state(pipeline, &state, NULL, 0);
    if (result != GST_STATE_CHANGE_SUCCESS) return result;
    if (state != GST_STATE_PAUSED) return GST_STATE_CHANGE_ASYNC;
    if (*seek_issued) return GST_STATE_CHANGE_SUCCESS;

    gboolean seekable = FALSE;
    gint64 start = 0, end = -1, duration = -1;
    GstQuery *query = gst_query_new_seeking(GST_FORMAT_TIME);
    if (gst_element_query(pipeline, query))
        gst_query_parse_seeking(query, NULL, &seekable, &start, &end);
    gst_query_unref(query);
    if (!seekable) return GST_STATE_CHANGE_FAILURE;
    if (gst_element_query_duration(pipeline, GST_FORMAT_TIME, &duration) && duration >= 0)
        end = end < 0 ? duration : MIN(end, duration);
    gint64 target = MIN(position_us, G_MAXINT64 / GST_USECOND) * GST_USECOND;
    if (end >= 0) target = MIN(target, end - GST_USECOND);
    target = MAX(target, MAX(start, 0));
    if (!gst_element_seek_simple(pipeline, GST_FORMAT_TIME,
                                 GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE, target))
        return GST_STATE_CHANGE_FAILURE;
    *seek_issued = TRUE;
    return gst_element_get_state(pipeline, NULL, NULL, 0);
}

static gpointer engine_main(gpointer data)
{
    GeezerPlayer *p = data;
    guint64 generation = 0, issued_seek = 0, seek_generation = 0;
    gboolean running = TRUE, have_media = FALSE, ended = FALSE, buffering = FALSE;
    GeezerPlayerState desired = GEEZER_PLAYER_STOPPED;
    Preroll preroll = PREROLL_NONE;
    gboolean seeking = FALSE, preroll_seek_issued = FALSE;
    gint64 preroll_position = 0;
    gint64 next_sample = g_get_monotonic_time() + 250 * G_TIME_SPAN_MILLISECOND;
    while (running) {
        Command *c;
        while ((c = g_async_queue_try_pop(p->commands))) {
            if (c->kind != CMD_QUIT && c->kind != CMD_VOLUME && c->kind != CMD_EQUALISER && c->kind != CMD_ARM_NEXT &&
                !is_current(p, c->generation)) { command_free(c); continue; }
            switch (c->kind) {
            case CMD_QUIT:
                running = FALSE;
                break;
            case CMD_LOAD: {
                settle_native_arms(p);
                cancel_source(p);
                gst_element_set_state(p->pipeline, GST_STATE_NULL);
                gst_bus_set_flushing(p->bus, TRUE);
                gst_bus_set_flushing(p->bus, FALSE);
                generation = c->generation;
                ended = buffering = seeking = preroll_seek_issued = FALSE;
                preroll_position = c->position;
                preroll = preroll_position > 0 ? PREROLL_LOAD_AT : PREROLL_NONE;
                g_mutex_lock(&p->mutex);
                /* Cancellation/state teardown can take long enough for the
                 * owner to accept a newer load. Do not publish old source or
                 * listening state into that new generation. */
                if (p->generation != generation || p->disposed) {
                    g_mutex_unlock(&p->mutex);
                    break;
                }
                g_clear_object(&p->source); g_clear_object(&p->next_source);
                if (p->current_ticket) g_atomic_int_set(&p->current_ticket->cancelled, TRUE);
                MediaTicket *ticket = ticket_new_locked(p, 0, c->uri, c->track, c->key, c->normalise_db);
#ifdef GEEZER_TESTING
                ticket->test_fd = c->test_fd;
#endif
                replace_ticket(&p->current_ticket, ticket);
                replace_ticket(&p->input_ticket, ticket);
                if (p->next_ticket && p->next_ticket->generation != generation) {
                    g_atomic_int_set(&p->next_ticket->cancelled, TRUE);
                    replace_ticket(&p->next_ticket, NULL);
                }
                p->output_group = p->observed_group = 0;
                p->next_segment_valid = FALSE;
                p->resetting = preroll != PREROLL_NONE;
                p->reconcile_pending = FALSE;
                p->source_generation = generation;
                p->meter_generation = p->listening.generation;
                p->actual_playing = FALSE;
                p->listen_buffering = p->listen_seeking = FALSE;
                p->listen_sample_valid = FALSE;
                desired = p->state;
                g_mutex_unlock(&p->mutex);
                g_object_set(p->pipeline, "uri", ticket->uri, NULL);
                ticket_unref(ticket);
                have_media = TRUE;
                if (desired != GEEZER_PLAYER_STOPPED &&
                    gst_element_set_state(p->pipeline, preroll || desired == GEEZER_PLAYER_PAUSED
                                                       ? GST_STATE_PAUSED : GST_STATE_PLAYING)
                        == GST_STATE_CHANGE_FAILURE &&
                    geezer_player_get_state(p) != GEEZER_PLAYER_STOPPED) {
                    desired = GEEZER_PLAYER_STOPPED;
                    playback_error(p, generation, "Cannot start audio playback. Check the required audio plugins.");
                }
                break;
            }
            case CMD_PLAY:
                g_mutex_lock(&p->mutex);
                /* An accepted resume can reach this queue after the engine
                 * has processed EOS/error. It must not replay terminal media
                 * while the main context still owes its final notification. */
                if (p->generation != c->generation ||
                    (!c->allow_restart && p->listen_frozen)) {
                    g_mutex_unlock(&p->mutex);
                    break;
                }
                /* A stopped replay has a fresh listening identity even when
                 * the already selected source URI is reused. Old buffers
                 * cannot belong to it until this command reaches the engine. */
                p->meter_generation = p->listening.generation;
                g_mutex_unlock(&p->mutex);
                desired = GEEZER_PLAYER_PLAYING;
                if (have_media && c->fresh_restart) {
                    /* Native uri may still name an unplayed successor after
                     * Stop. Rebind the selected occurrence before replaying;
                     * the public command already began its fresh listen. */
                    preroll_position = 0;
                    preroll_seek_issued = FALSE;
                    preroll = restart_current(p, generation) ? PREROLL_RESTORE : PREROLL_NONE;
                    buffering = ended = FALSE;
                    if (!preroll && geezer_player_get_state(p) != GEEZER_PLAYER_STOPPED)
                        playback_error(p, generation, "Cannot restart the selected song.");
                    break;
                }
                if (have_media && !preroll) {
                    if (ended) { gst_element_set_state(p->pipeline, GST_STATE_READY); ended = FALSE; }
                    gst_element_set_state(p->pipeline, buffering ? GST_STATE_PAUSED : GST_STATE_PLAYING);
                }
                break;
            case CMD_PAUSE:
                desired = GEEZER_PLAYER_PAUSED;
                if (have_media) gst_element_set_state(p->pipeline, GST_STATE_PAUSED);
                break;
            case CMD_STOP:
                desired = GEEZER_PLAYER_STOPPED;
                settle_native_arms(p);
                cancel_source(p);
                gst_element_set_state(p->pipeline, GST_STATE_NULL);
                gst_bus_set_flushing(p->bus, TRUE);
                gst_bus_set_flushing(p->bus, FALSE);
                preroll = PREROLL_NONE;
                seeking = buffering = ended = preroll_seek_issued = FALSE;
                g_mutex_lock(&p->mutex);
                p->actual_playing = FALSE;
                p->resetting = p->reconcile_pending = FALSE;
                p->listen_buffering = p->listen_seeking = FALSE;
                p->listen_sample_valid = FALSE;
                if (p->next_ticket) g_atomic_int_set(&p->next_ticket->cancelled, TRUE);
                replace_ticket(&p->next_ticket, NULL);
                if (!c->allow_restart) {
                    have_media = FALSE;
                    replace_ticket(&p->current_ticket, NULL);
                }
                replace_ticket(&p->input_ticket, p->current_ticket);
                p->output_group = p->observed_group = 0;
                g_clear_object(&p->source); g_clear_object(&p->next_source);
                g_mutex_unlock(&p->mutex);
                break;
            case CMD_SEEK:
                issued_seek = c->seek_id;
                seek_generation = c->seek_generation;
                if (have_media && desired != GEEZER_PLAYER_STOPPED) {
                    if (preroll && !preroll_seek_issued) {
                        preroll_position = c->position;
                        seeking = TRUE;
                        g_mutex_lock(&p->mutex);
                        if (p->generation == generation && p->listening.seeks < G_MAXUINT)
                            ++p->listening.seeks;
                        g_mutex_unlock(&p->mutex);
                        break;
                    }
                    if (preroll) preroll_position = c->position;
                    seeking = gst_element_seek_simple(p->pipeline, GST_FORMAT_TIME,
                        GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE, c->position * GST_USECOND);
                    g_mutex_lock(&p->mutex);
                    if (p->generation == generation) {
                        p->listen_seeking = seeking;
                        p->listen_sample_valid = FALSE;
                        if (seeking && p->listening.seeks < G_MAXUINT) ++p->listening.seeks;
                    }
                    g_mutex_unlock(&p->mutex);
                    if (seeking) break;
                }
                g_mutex_lock(&p->mutex);
                if (p->seek_id == c->seek_id) p->pending_seek_us = -1;
                g_mutex_unlock(&p->mutex);
                if (have_media && desired != GEEZER_PLAYER_STOPPED)
                    queue_notification(p, generation, SIGNAL_ERROR,
                                       "This stream cannot seek to that position.", 0, issued_seek);
                break;
            case CMD_VOLUME:
                g_object_set(p->pipeline, "volume", c->volume, NULL);
                break;
            case CMD_EQUALISER: {
                gdouble gain[GEEZER_EQ_BANDS];
                g_mutex_lock(&p->mutex);
                memcpy(gain, p->eq_gains, sizeof gain);

                p->eq_pending = FALSE;
                g_mutex_unlock(&p->mutex);

                g_object_set(p->equaliser, "band0", gain[0], "band1", gain[1], "band2", gain[2],
                             "band3", gain[3], "band4", gain[4], "band5", gain[5], "band6", gain[6],
                             "band7", gain[7], "band8", gain[8], "band9", gain[9], NULL);
                break;
            }
            case CMD_ARM_NEXT:
                g_mutex_lock(&p->mutex);
                p->arm_command_pending = FALSE;
                g_mutex_unlock(&p->mutex);
                arm_next(p);
                break;
            case CMD_RECONCILE: {
                g_mutex_lock(&p->mutex);
                p->reconcile_pending = FALSE;
                gboolean needed = p->resetting && p->state != GEEZER_PLAYER_STOPPED;
                g_mutex_unlock(&p->mutex);
                if (needed && !preroll) {
                    PositionSource source;
                    preroll_position = output_position(p, &source);
                    if (source == POSITION_UNKNOWN) {
                        g_mutex_lock(&p->mutex); preroll_position = MAX(p->position, 0); g_mutex_unlock(&p->mutex);
                    }
                    preroll = restart_current(p, generation) ? PREROLL_RESTORE : PREROLL_NONE;
                    preroll_seek_issued = FALSE;
                    buffering = ended = FALSE;
                    if (!preroll && geezer_player_get_state(p) != GEEZER_PLAYER_STOPPED)
                        playback_error(p, generation, "Cannot restore the current song after changing its successor.");
                }
                break;
            }
            }
            command_free(c);
        }
        if (!running) break;
        /* Bus traffic (for example repeated volume changes) must not postpone
         * the accounting/position sample indefinitely by restarting a timeout. */
        gint64 now = g_get_monotonic_time();
        GstClockTime wait = GST_CLOCK_TIME_NONE;
        if (have_media && desired == GEEZER_PLAYER_PLAYING) {
            if (now >= next_sample) {
                if (is_current(p, generation)) query_state(p, generation, FALSE, issued_seek);
                next_sample = g_get_monotonic_time() + 250 * G_TIME_SPAN_MILLISECOND;
            }
            wait = (GstClockTime)MAX(next_sample - g_get_monotonic_time(), 0) * GST_USECOND;
        } else next_sample = now + 250 * G_TIME_SPAN_MILLISECOND;
        GstMessage *message = gst_bus_timed_pop(p->bus, wait);
        if (!message) {
            if (is_current(p, generation)) query_state(p, generation, FALSE, issued_seek);
            next_sample = g_get_monotonic_time() + 250 * G_TIME_SPAN_MILLISECOND;
            continue;
        }
        if (is_current(p, generation)) switch (GST_MESSAGE_TYPE(message)) {
        case GST_MESSAGE_ERROR: {
            if (desired == GEEZER_PLAYER_STOPPED) break;
            MediaTicket *ticket = message_ticket(message);
            g_mutex_lock(&p->mutex);
            gboolean obsolete = ticket && g_atomic_int_get(&ticket->cancelled);
            gboolean future = ticket && ticket == p->next_ticket;
            guint64 token = future ? ticket->token : 0;
            if (future) {
                g_atomic_int_set(&ticket->cancelled, TRUE);
                replace_ticket(&p->next_ticket, NULL);
                p->resetting = TRUE;
            }
            g_mutex_unlock(&p->mutex);
            ticket_unref(ticket);
            if (obsolete) break;
            if (future) {
                PositionSource source;
                preroll_position = output_position(p, &source);
                if (source == POSITION_UNKNOWN) {
                    g_mutex_lock(&p->mutex); preroll_position = MAX(p->position, 0); g_mutex_unlock(&p->mutex);
                }
                preroll = restart_current(p, generation) ? PREROLL_RESTORE : PREROLL_NONE;
                preroll_seek_issued = FALSE; buffering = ended = FALSE;
                notify_player(p, generation, SIGNAL_NEXT_FAILED, NULL, (gint64)token);
                if (preroll) break;
            }
            desired = GEEZER_PLAYER_STOPPED;
            /* GStreamer diagnostic strings can contain signed media URLs.
             * Never forward raw diagnostics to the UI, journal or MPRIS. */
            playback_error(p, generation, "Audio playback failed. The source may be unavailable or unsupported.");
            break;
        }
        case GST_MESSAGE_EOS:
            ended = TRUE; desired = GEEZER_PLAYER_STOPPED;
            query_state(p, generation, TRUE, issued_seek);
            g_mutex_lock(&p->mutex);
            if (p->generation == generation) {
                p->state = GEEZER_PLAYER_STOPPED;
                p->pending_seek_us = -1;
                p->resetting = FALSE;
                p->listening.completed = TRUE;
                p->listen_frozen = TRUE;
                p->actual_playing = FALSE;
                p->listen_sample_valid = FALSE;
            }
            g_mutex_unlock(&p->mutex);
            notify_player(p, generation, SIGNAL_CHANGED, NULL, 0);
            notify_player(p, generation, SIGNAL_EOS, NULL, 0);
            break;
        case GST_MESSAGE_STATE_CHANGED: {
            if (GST_MESSAGE_SRC(message) != GST_OBJECT(p->pipeline)) break;
            GstState now;
            gst_message_parse_state_changed(message, NULL, &now, NULL);
            g_mutex_lock(&p->mutex);
            if (p->generation == generation && !p->disposed) {
                p->actual_playing = now == GST_STATE_PLAYING;
                if (!p->actual_playing) p->listen_sample_valid = FALSE;
            }
            g_mutex_unlock(&p->mutex);
            if (preroll != PREROLL_LOAD_AT || now != GST_STATE_PAUSED) {
                if (now >= GST_STATE_PAUSED) query_state(p, generation, TRUE, issued_seek);
                break;
            }
            G_GNUC_FALLTHROUGH;
        }
        case GST_MESSAGE_ASYNC_DONE:
            if (preroll == PREROLL_LOAD_AT) {
                if (GST_MESSAGE_SRC(message) != GST_OBJECT(p->pipeline) ||
                    !source_allowed(p, generation)) break;
                GstStateChangeReturn result = position_initial_load(p->pipeline, preroll_position,
                                                                    &preroll_seek_issued);
                if (result == GST_STATE_CHANGE_ASYNC) break;
                if (result != GST_STATE_CHANGE_SUCCESS) {
                    if (!source_allowed(p, generation)) break;
                    preroll = PREROLL_NONE;
                    desired = GEEZER_PLAYER_STOPPED;
                    playback_error(p, generation, "This stream cannot start at the requested position.");
                    break;
                }
            } else if (preroll && !preroll_seek_issued && preroll_position > 0) {
                preroll_seek_issued = TRUE;
                if (gst_element_seek_simple(p->pipeline, GST_FORMAT_TIME,
                        GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE,
                        preroll_position * GST_USECOND)) break;
                /* A failed restoration cannot silently restart at zero. */
                preroll = PREROLL_NONE;
                desired = GEEZER_PLAYER_STOPPED;
                playback_error(p, generation, "The current song could not be restored to its playback position.");
                break;
            }
            g_mutex_lock(&p->mutex);
            if (preroll == PREROLL_LOAD_AT && (p->disposed || p->generation != generation ||
                                               p->state == GEEZER_PLAYER_STOPPED)) {
                g_mutex_unlock(&p->mutex);
                break;
            }
            if (p->generation == generation) {
                p->listen_seeking = FALSE;
                if (preroll) {
                    p->resetting = FALSE;
                    desired = p->state;
                }
            }
            g_mutex_unlock(&p->mutex);
            if (preroll) {
                gboolean initial = preroll == PREROLL_LOAD_AT;
                gboolean play = desired == GEEZER_PLAYER_PLAYING && (!initial || !buffering);
                preroll = PREROLL_NONE;
                arm_next(p);
                if (gst_element_set_state(p->pipeline, play ? GST_STATE_PLAYING : GST_STATE_PAUSED)
                    == GST_STATE_CHANGE_FAILURE && initial && source_allowed(p, generation)) {
                    desired = GEEZER_PLAYER_STOPPED;
                    playback_error(p, generation, "Cannot resume audio playback after positioning.");
                    break;
                }
            }
            query_state(p, generation, TRUE, issued_seek);
            if (seeking) {
                seeking = FALSE;
                queue_notification(p, seek_generation, SIGNAL_SEEKED, NULL,
                                   geezer_player_get_position(p), issued_seek);
            }
            break;
        case GST_MESSAGE_DURATION_CHANGED:
            query_state(p, generation, FALSE, issued_seek);
            break;
        case GST_MESSAGE_BUFFERING: {
#ifdef GEEZER_TESTING
            /* A one-shot gate lets the C regression force a load between the
             * outer generation check and the state update below. */
            g_mutex_lock(&p->mutex);
            void (*hook)(gpointer) = p->test_before_buffering;
            gpointer hook_data = p->test_before_buffering_data;
            p->test_before_buffering = NULL;
            p->test_before_buffering_data = NULL;
            g_mutex_unlock(&p->mutex);
            if (hook) hook(hook_data);
#endif
            MediaTicket *ticket = message_ticket(message);
            g_mutex_lock(&p->mutex);
            gboolean candidate_buffering = ticket && (ticket != p->current_ticket ||
                g_atomic_int_get(&ticket->cancelled));
            g_mutex_unlock(&p->mutex);
            ticket_unref(ticket);
            if (candidate_buffering) break;
            gint percent = 100;
            gst_message_parse_buffering(message, &percent);
            g_mutex_lock(&p->mutex);
            if (p->generation != generation || p->disposed) {
                g_mutex_unlock(&p->mutex);
                break;
            }
            buffering = percent < 100;
            p->listen_buffering = buffering;
            p->listen_sample_valid = FALSE;
            g_mutex_unlock(&p->mutex);
            if (desired == GEEZER_PLAYER_PLAYING && !preroll)
                gst_element_set_state(p->pipeline, buffering ? GST_STATE_PAUSED : GST_STATE_PLAYING);
            break;
        }
        default: break;
        }
        gst_message_unref(message);
    }
    settle_native_arms(p);
    cancel_source(p);
    gst_element_set_state(p->pipeline, GST_STATE_NULL);
    return NULL;
}

static void geezer_player_dispose(GObject *object)
{
    GeezerPlayer *p = GEEZER_PLAYER(object);
    g_mutex_lock(&p->mutex);
    p->disposed = TRUE;
    GSource *changed = p->changed_source;
    p->changed_source = NULL;
    g_mutex_unlock(&p->mutex);
    if (changed) {
        g_source_destroy(changed);
        g_source_unref(changed);
    }
    if (p->thread) {
        /* The thread and native callbacks borrow p. Cancel network reads and
         * join the engine before releasing its pipeline or callback targets. */
        cancel_source(p);
        Command *c = g_new0(Command, 1); c->kind = CMD_QUIT;
        post_command(p, c);
        g_thread_join(p->thread); p->thread = NULL;
    }
    g_clear_object(&p->source); g_clear_object(&p->next_source);
    if (p->meter_pad && p->meter_probe) {
        gst_pad_remove_probe(p->meter_pad, p->meter_probe);
        p->meter_probe = 0;
    }
    g_clear_pointer(&p->meter_pad, gst_object_unref);
    if (p->gain_probe) {
        g_autoptr(GstPad) input = gst_element_get_static_pad(p->preamp, "sink");
        gst_pad_remove_probe(input, p->gain_probe);
        p->gain_probe = 0;
    }
    /* Auto-flush is disabled. After join, final state messages can still
     * reference the pipeline that owns the bus, with no engine to drain it. */
    if (p->bus) gst_bus_set_flushing(p->bus, TRUE);
    g_clear_pointer(&p->bus, gst_object_unref);
    p->preamp = p->equaliser = NULL; /* Borrowed from the output bin until engine shutdown. */
    g_clear_pointer(&p->pipeline, gst_object_unref);
#ifdef GEEZER_TESTING
    g_clear_pointer(&p->test_audio_sink, gst_object_unref);
#endif
    G_OBJECT_CLASS(geezer_player_parent_class)->dispose(object);
}

static void geezer_player_finalize(GObject *object)
{
    GeezerPlayer *p = GEEZER_PLAYER(object);
    Command *command;
    while ((command = g_async_queue_try_pop(p->commands))) command_free(command);
    g_async_queue_unref(p->commands);
    g_clear_pointer(&p->eq.named, g_array_unref);
    g_main_context_unref(p->context);
    ticket_unref(p->current_ticket); ticket_unref(p->next_ticket);
    ticket_unref(p->input_ticket);
    g_free(p->transition);
    g_cond_clear(&p->arms_idle);
    g_mutex_clear(&p->mutex);
    G_OBJECT_CLASS(geezer_player_parent_class)->finalize(object);
}

static void geezer_player_class_init(GeezerPlayerClass *klass)
{
    GObjectClass *object = G_OBJECT_CLASS(klass);
    object->dispose = geezer_player_dispose; object->finalize = geezer_player_finalize;
    signals[SIGNAL_CHANGED] = g_signal_new("changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 0);
    signals[SIGNAL_EOS] = g_signal_new("end-of-stream", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 0);
    signals[SIGNAL_ERROR] = g_signal_new("error", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
    signals[SIGNAL_SEEKED] = g_signal_new("seeked", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_INT64);
    signals[SIGNAL_TRANSITION] = g_signal_new("transition", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_POINTER);
    signals[SIGNAL_EQUALISER_CHANGED] = g_signal_new("equaliser-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 0);
    signals[SIGNAL_NEXT_FAILED] = g_signal_new("next-failed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_UINT64);
}

static void geezer_player_init(GeezerPlayer *p)
{
#ifdef GEEZER_TESTING
    p->test_fd = -1;
#endif
    g_mutex_init(&p->mutex);
    g_cond_init(&p->arms_idle);
    p->context = g_main_context_ref_thread_default();
    p->commands = g_async_queue_new();
    p->duration = -1; p->volume = 1.0;
    p->pending_seek_us = -1;
}

GeezerPlayer *geezer_player_new(gboolean silent, GError **error)
{
    if (!gst_init_check(NULL, NULL, error)) return NULL;
    static gsize registered;
    if (g_once_init_enter(&registered)) {
        gboolean ok = gst_element_register(NULL, "geezersrc", GST_RANK_PRIMARY + 10,
                                            geezer_source_get_type());
        g_once_init_leave(&registered, ok ? 1 : 2);
    }
    if (registered != 1) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                            "Cannot register the Geezer streaming source");
        return NULL;
    }
    GeezerPlayer *p = g_object_new(GEEZER_TYPE_PLAYER, NULL);
    p->pipeline = gst_element_factory_make("playbin3", NULL);
    if (!p->pipeline) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                            "GStreamer playbin3 is unavailable; install the playback plugins");
        g_object_unref(p); return NULL;
    }
    /* GstPlayFlags: AUDIO | SOFT_VOLUME | BUFFERING. Disabling video/text must
     * not also disable audio volume or buffering. DOWNLOAD stays disabled. */
    g_object_set(p->pipeline, "flags", (1u << 1) | (1u << 4) | (1u << 8),
                 "buffer-size", (gint)STREAM_BUFFER_BYTES,
                 "buffer-duration", (gint64)STREAM_BUFFER_TIME,
                 "auto-flush-bus", FALSE, NULL);
    GstElement *meter = gst_element_factory_make("identity", NULL);
    GstElement *sink = gst_element_factory_make(silent ? "fakesink" : "autoaudiosink", NULL);
    g_autoptr(GstElement) output = gst_bin_new("geezer-output");
    if (!meter || !sink || !output) {
        if (meter) gst_object_unref(meter);
        if (sink) gst_object_unref(sink);
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                            "GStreamer's native audio output is unavailable");
        g_object_unref(p); return NULL;
    }
    gst_object_ref_sink(output);
    /* Observe directly before the final sink, after playsink's internal queue.
     * An audio-filter probe can run over a second ahead of actual output and
     * must not identify a gapless occurrence or finalize listening. */
    g_object_set(meter, "signal-handoffs", FALSE, "silent", TRUE, "sync", FALSE, NULL);
    if (silent) g_object_set(sink, "sync", TRUE, NULL);
    gst_bin_add_many(GST_BIN(output), meter, sink, NULL);
    if (!gst_element_link(meter, sink)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                            "Cannot link the GStreamer audio output to its sink");
        g_object_unref(p); return NULL;
    }
    /* Filter already-queued audio. Playsink negotiates the EQ input; convert
     * its output for devices that require a format the EQ cannot produce. */
    /* playbin can adopt a GstStreamVolume in its sink bin as the master volume. */
    p->preamp = gst_element_factory_make("audioamplify", NULL);
    p->equaliser = p->preamp ? gst_element_factory_make("equalizer-10bands", NULL) : NULL;
    GstElement *convert = p->preamp ? gst_element_factory_make("audioconvert", NULL) : NULL;
    if (convert) {
        g_object_set(p->preamp, "amplification", 1.0, NULL); /* Unity selects passthrough. */
        gst_util_set_object_arg(G_OBJECT(p->preamp), "clipping-method", "none");
        gst_bin_add_many(GST_BIN(output), p->preamp, convert, p->equaliser, NULL);
        if (!gst_element_link(convert, meter) || !(p->equaliser ? gst_element_link_many(p->preamp, p->equaliser, convert, NULL) :
                                                                gst_element_link(p->preamp, convert))) {
            gst_bin_remove_many(GST_BIN(output), p->preamp, convert, p->equaliser, NULL);
            p->preamp = p->equaliser = NULL;
        }
    } else {
        gst_clear_object(&p->preamp);
        gst_clear_object(&p->equaliser);
    }
    g_autoptr(GstPad) input = gst_element_get_static_pad(p->preamp ? p->preamp : meter, "sink");
    g_autoptr(GstPad) ghost = input ? gst_ghost_pad_new("sink", input) : NULL;
    /* Keep our own reference whether or not the bin accepts the pad. */
    if (ghost) gst_object_ref_sink(ghost);
    if (!ghost || !gst_element_add_pad(output, ghost)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                            "Cannot attach the GStreamer audio output sink pad");
        g_object_unref(p); return NULL;
    }
    if (p->preamp) p->gain_probe = gst_pad_add_probe(input, GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_BUFFER_LIST,
                                                     preamp_buffer, p, NULL);
    p->meter_pad = gst_element_get_static_pad(meter, "src");
    p->meter_probe = gst_pad_add_probe(p->meter_pad,
        GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_BUFFER_LIST |
        GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM | GST_PAD_PROBE_TYPE_EVENT_FLUSH,
        meter_probe, p, NULL);
#ifdef GEEZER_TESTING
    p->test_audio_sink = gst_object_ref(sink);
#endif
    g_object_set(p->pipeline, "audio-sink", output, NULL);
    p->bus = gst_element_get_bus(p->pipeline);
    g_signal_connect(p->pipeline, "source-setup", G_CALLBACK(source_setup), p);
    g_signal_connect(p->pipeline, "about-to-finish", G_CALLBACK(about_to_finish), p);
    g_signal_connect(p->pipeline, "element-setup", G_CALLBACK(element_setup), p);
    p->thread = g_thread_new("geezer-audio", engine_main, p);
    return p;
}

void geezer_player_sync_transition(GeezerPlayer *p)
{
    g_return_if_fail(GEEZER_IS_PLAYER(p));
    g_mutex_lock(&p->mutex);
    GeezerPlayerTransition *transition = g_steal_pointer(&p->transition);
    gboolean valid = transition && !p->disposed;
    g_mutex_unlock(&p->mutex);
    if (valid) {
        g_object_ref(p);
        g_signal_emit(p, signals[SIGNAL_TRANSITION], 0, transition);
        g_object_unref(p);
    }
    g_free(transition);
}

void geezer_player_clear_next(GeezerPlayer *p)
{
    g_return_if_fail(GEEZER_IS_PLAYER(p));
    /* The same mutex linearizes cancellation with first-buffer promotion.
     * A boundary which won that race must be adopted before the caller edits
     * its Queue or chooses a foreground transport destination. */
    for (;;) {
        geezer_player_sync_transition(p);
        g_mutex_lock(&p->mutex);
        if (p->transition) { g_mutex_unlock(&p->mutex); continue; }
        MediaTicket *next = p->next_ticket;
        gboolean submitted = next && next->submitted;
        if (next) g_atomic_int_set(&next->cancelled, TRUE);
        replace_ticket(&p->next_ticket, NULL);
        GeezerSource *source = p->next_source ? g_object_ref(p->next_source) : NULL;
        gboolean post = submitted && !p->reconcile_pending && !p->disposed;
        if (submitted) p->resetting = TRUE;
        if (post) p->reconcile_pending = TRUE;
        guint64 generation = p->generation;
        g_mutex_unlock(&p->mutex);
        if (source) { source_unlock(GST_BASE_SRC(source)); g_object_unref(source); }
        if (post) {
            Command *command = g_new0(Command, 1);
            command->kind = CMD_RECONCILE; command->generation = generation;
            post_command(p, command);
        }
        return;
    }
}

static gboolean valid_media(const gchar *uri, const gchar *track, const gchar *key)
{
    if (!uri || (!!track != !!key) || (key && strlen(key) != 16)) return FALSE;
#ifdef GEEZER_TESTING
    if (g_str_has_prefix(uri, "file://")) return TRUE;
#endif
    return g_str_has_prefix(uri, "https://");
}

gboolean geezer_player_prepare_next(GeezerPlayer *p, guint64 token,
    const gchar *uri, const gchar *track, const gchar *key, gdouble normalise_db, GError **error)
{
    g_return_val_if_fail(GEEZER_IS_PLAYER(p), FALSE);
    if (!token || !valid_media(uri, track, key)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "A successor needs a unique reservation and valid stream parameters");
        return FALSE;
    }
    geezer_player_sync_transition(p);
    g_mutex_lock(&p->mutex);
    gboolean same = p->next_ticket && p->next_ticket->token == token;
    g_mutex_unlock(&p->mutex);
    if (same) return TRUE;
    geezer_player_clear_next(p);
    g_mutex_lock(&p->mutex);
    if (p->disposed || p->state == GEEZER_PLAYER_STOPPED) {
        g_mutex_unlock(&p->mutex);
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Playback is no longer active");
        return FALSE;
    }
    p->next_ticket = ticket_new_locked(p, token, uri, track, key, normalise_db);
    g_mutex_unlock(&p->mutex);
    queue_arm(p);
    return TRUE;
}

gboolean geezer_player_load_at(GeezerPlayer *p, const gchar *uri, const gchar *track,
                               const gchar *key, gint64 position_us, gdouble normalise_db, gboolean paused, GError **error)
{
    g_return_val_if_fail(GEEZER_IS_PLAYER(p), FALSE);
    if (!valid_media(uri, track, key)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "Audio requires a supported stream URI and valid stream parameters");
        return FALSE;
    }
    geezer_player_clear_next(p);
    Command *c = g_new0(Command, 1);
    c->position = MAX(position_us, 0); c->normalise_db = normalise_db;
    c->kind = CMD_LOAD; c->uri = g_strdup(uri); c->track = g_strdup(track); c->key = g_strdup(key);
    g_mutex_lock(&p->mutex);
    c->generation = ++p->generation;
    p->eq_rate = 0;
    p->resetting = TRUE;
    listening_reset_locked(p);
#ifdef GEEZER_TESTING
    /* A late source-setup for the previous media must not consume the
     * preconnected peer prepared by a newer resolution. Publish this
     * snapshot with the load's media and generation on the engine thread. */
    c->test_fd = p->test_fd;
#endif
    p->state = paused ? GEEZER_PLAYER_PAUSED : GEEZER_PLAYER_PLAYING;
    p->loading = TRUE; p->seekable = FALSE;
    p->position = 0; p->duration = -1;
    g_mutex_unlock(&p->mutex);
    cancel_source(p);
    post_command(p, c);
    g_signal_emit(p, signals[SIGNAL_CHANGED], 0);
    return TRUE;
}

static gboolean state_command(GeezerPlayer *p, CommandKind kind,
                               GeezerPlayerState state, gboolean allow_restart)
{
    g_return_val_if_fail(GEEZER_IS_PLAYER(p), FALSE);
    geezer_player_sync_transition(p);
    if (kind == CMD_STOP) geezer_player_clear_next(p);
    Command *c = g_new0(Command, 1); c->kind = kind;
    c->allow_restart = allow_restart;
    g_mutex_lock(&p->mutex);
    /* Preserve a terminal snapshot until the controller can finalize it.
     * Checking outside this lock would race the engine's EOS/error update. */
    if (p->state == GEEZER_PLAYER_STOPPED &&
        (kind == CMD_PAUSE || (kind == CMD_PLAY && !allow_restart))) {
        g_mutex_unlock(&p->mutex);
        command_free(c);
        return FALSE;
    }
    c->generation = p->generation;
    if (kind == CMD_PLAY && p->state == GEEZER_PLAYER_STOPPED) {
        c->fresh_restart = TRUE;
        p->eq_rate = 0;
        listening_reset_locked(p);
    } else if (kind == CMD_PAUSE && p->state == GEEZER_PLAYER_PLAYING &&
             p->listening.started && p->listening.pauses < G_MAXUINT)
        ++p->listening.pauses;
    if (kind == CMD_STOP) p->listen_frozen = TRUE;
    if (kind == CMD_STOP || kind == CMD_PAUSE) p->listen_sample_valid = FALSE;
    p->state = state;
    if (kind == CMD_STOP) {
        p->loading = FALSE; p->position = 0; p->seekable = FALSE;
        p->pending_seek_us = -1; p->resume_confirmed = 0;
    }
    g_mutex_unlock(&p->mutex);
    if (kind == CMD_STOP) cancel_source(p);
    post_command(p, c);
    g_signal_emit(p, signals[SIGNAL_CHANGED], 0);
    return TRUE;
}

void geezer_player_play(GeezerPlayer *p) { state_command(p, CMD_PLAY, GEEZER_PLAYER_PLAYING, TRUE); }
gboolean geezer_player_resume(GeezerPlayer *p) { return state_command(p, CMD_PLAY, GEEZER_PLAYER_PLAYING, FALSE); }
void geezer_player_pause(GeezerPlayer *p) { state_command(p, CMD_PAUSE, GEEZER_PLAYER_PAUSED, FALSE); }
void geezer_player_stop(GeezerPlayer *p) { state_command(p, CMD_STOP, GEEZER_PLAYER_STOPPED, TRUE); }
void geezer_player_unload(GeezerPlayer *p) { state_command(p, CMD_STOP, GEEZER_PLAYER_STOPPED, FALSE); }

void geezer_player_seek(GeezerPlayer *p, gint64 position)
{
    g_return_if_fail(GEEZER_IS_PLAYER(p));
    if (position < 0 || position > G_MAXINT64 / GST_USECOND) return;
    GeezerListeningSnapshot published;
    geezer_player_listening_snapshot(p, &published);
    geezer_player_clear_next(p);
    Command *c = g_new0(Command, 1); c->kind = CMD_SEEK; c->position = position;
    g_mutex_lock(&p->mutex);
    if (published.generation != p->listening.generation) {
        g_mutex_unlock(&p->mutex);
        command_free(c);
        return;
    }
    c->generation = p->generation;
    c->seek_generation = p->listening.generation;
    if (p->duration > 0) c->position = MIN(c->position, MAX(p->duration - 1, 0));
    if (p->state != GEEZER_PLAYER_STOPPED) {
        if (p->current_ticket || p->loading) {
            c->seek_id = ++p->seek_id;
            p->seek_pending = TRUE;
            p->pending_seek_us = c->position;
        }
        p->listen_seeking = TRUE;
        p->listen_sample_valid = FALSE;
    }
    g_mutex_unlock(&p->mutex);
    post_command(p, c);
}

void geezer_player_set_volume(GeezerPlayer *p, gdouble volume)
{
    g_return_if_fail(GEEZER_IS_PLAYER(p));
    if (!(volume >= 0.0 && volume <= 1.0)) return;
    Command *c = g_new0(Command, 1); c->kind = CMD_VOLUME; c->volume = volume;
    g_mutex_lock(&p->mutex); p->volume = volume; g_mutex_unlock(&p->mutex);
    post_command(p, c);
    g_signal_emit(p, signals[SIGNAL_CHANGED], 0);
}

gboolean geezer_player_has_preamp(GeezerPlayer *p) { return p->preamp != NULL; }
void geezer_player_set_normalise_volume(GeezerPlayer *p, gboolean enabled)
{
    g_mutex_lock(&p->mutex);
    p->normalise_volume = enabled;
    g_mutex_unlock(&p->mutex);
}

gboolean geezer_player_has_equaliser(GeezerPlayer *p)
{ return p->equaliser != NULL; }

static const gdouble curves[GEEZER_EQ_CUSTOM][GEEZER_EQ_BANDS] = {
    [GEEZER_EQ_FLAT]      = { 0 },
    [GEEZER_EQ_WARM]      = { 0, 0, 0, 0, -0.5, -1, -1.5, -2, -2.5, -3 },
    [GEEZER_EQ_BRIGHT]    = { -3, -3, -2.5, -2, -1.5, -1, -0.5, 0, 0, 0 },
    [GEEZER_EQ_VOCAL]     = { -3, -2.5, -2, -1.5, -1, -0.5, 0, 0, -1.5, -2.5 },
    [GEEZER_EQ_DEEP_WARM] = { 0, 0, 0, 0, -3, -4.5, -6, -9, -9, -9 }
};

const gdouble *geezer_equaliser_bands(const GeezerEqualiser *eq)
{
    if (eq->preset < GEEZER_EQ_CUSTOM) return curves[eq->preset];
    const GeezerNamedPreset *named = geezer_equaliser_named(eq, eq->preset);
    return named ? named->bands : eq->preset == GEEZER_EQ_CUSTOM ? eq->custom : curves[GEEZER_EQ_FLAT];
}

GeezerEqualiser geezer_player_get_equaliser(GeezerPlayer *p)
{
    g_return_val_if_fail(GEEZER_IS_PLAYER(p), (GeezerEqualiser){0});
    return p->eq;
}

void geezer_player_set_equaliser(GeezerPlayer *p, const GeezerEqualiser *eq)
{
    g_return_if_fail(GEEZER_IS_PLAYER(p) && eq != NULL);
    if (!p->equaliser) return;
    geezer_equaliser_assign(&p->eq, eq);
    p->eq.enabled = !!eq->enabled;
    p->eq.custom_preamp_db = isfinite(eq->custom_preamp_db) ? CLAMP(eq->custom_preamp_db, -12.0, 0.0) : 0.0;
    if (p->eq.preset >= geezer_equaliser_count(eq)) p->eq.preset = GEEZER_EQ_FLAT;
    for (guint i = 0; i < GEEZER_EQ_BANDS; ++i)
        p->eq.custom[i] = isfinite(eq->custom[i]) ? CLAMP(eq->custom[i], -9.0, 9.0) : 0.0;
    const gdouble *gain = p->eq.enabled ? geezer_equaliser_bands(&p->eq) : curves[GEEZER_EQ_FLAT];
    gdouble preamp_db = p->eq.enabled ? geezer_equaliser_preamp(&p->eq) : 0.0;
    g_mutex_lock(&p->mutex);
    gboolean changed = memcmp(p->eq_gains, gain, sizeof p->eq_gains) != 0;
    p->preamp_db = preamp_db;
    memcpy(p->eq_gains, gain, sizeof p->eq_gains);
    gboolean post = changed && !p->eq_pending;
    if (post) p->eq_pending = TRUE;
    g_mutex_unlock(&p->mutex);
    if (post) {
        Command *c = g_new0(Command, 1); c->kind = CMD_EQUALISER;
        post_command(p, c);
    }
    g_signal_emit(p, signals[SIGNAL_EQUALISER_CHANGED], 0); /* Includes edits with no audible change. */
}

#define GETTER(name, type, expression) \
type geezer_player_get_##name(GeezerPlayer *p) { \
    g_return_val_if_fail(GEEZER_IS_PLAYER(p), (type)0); \
    g_mutex_lock(&p->mutex); type value = (expression); g_mutex_unlock(&p->mutex); return value; \
}
GETTER(state, GeezerPlayerState, p->transition ? p->transition_state : p->state)
GETTER(loading, gboolean, p->transition ? p->transition_loading : p->loading)
GETTER(seekable, gboolean, p->transition ? p->transition_seekable : p->seekable)
GETTER(seek_pending, gboolean, p->state != GEEZER_PLAYER_STOPPED && p->seek_pending)
GETTER(position, gint64, p->transition ? p->transition_position : p->position)
GETTER(resume_position, gint64, p->transition ? p->transition_position :
       p->pending_seek_us >= 0 ? p->pending_seek_us : p->resume_confirmed)
GETTER(duration, gint64, p->transition ? p->transition_duration : p->duration)
GETTER(volume, gdouble, p->volume)
GETTER(equaliser_rate, gint, p->equaliser && p->state != GEEZER_PLAYER_STOPPED ? p->eq_rate : 0)


void geezer_player_listening_snapshot(GeezerPlayer *p, GeezerListeningSnapshot *snapshot)
{
    g_return_if_fail(GEEZER_IS_PLAYER(p));
    g_return_if_fail(snapshot != NULL);
    g_mutex_lock(&p->mutex);
    *snapshot = p->transition ? p->transition->previous : p->listening;
    g_mutex_unlock(&p->mutex);
}

#ifdef GEEZER_TESTING
gint geezer_player_test_queued_commands(GeezerPlayer *p)
{
    return g_async_queue_length(p->commands);
}

gboolean geezer_player_test_next_submitted(GeezerPlayer *p)
{
    g_mutex_lock(&p->mutex);
    gboolean submitted = p->next_ticket && p->next_ticket->submitted;
    g_mutex_unlock(&p->mutex);
    return submitted;
}

void geezer_player_test_connect_fd(GeezerPlayer *p, int fd)
{
    g_mutex_lock(&p->mutex);
    p->test_fd = fd;
    g_mutex_unlock(&p->mutex);
}

GstElement *geezer_player_test_source_new(int fd)
{
    GeezerPlayer *owner = g_object_new(GEEZER_TYPE_PLAYER, NULL);
    owner->state = GEEZER_PLAYER_PAUSED;
    owner->generation = 1;
    owner->test_fd = fd;
    GeezerSource *source = g_object_new(geezer_source_get_type(), NULL);
    source->ticket = ticket_new_locked(owner, 0,
        "https://media.invalid/source-fixture", "123456", "0123456789abcdef", 0.);
    source->owner = owner;
    g_object_set_data_full(G_OBJECT(source), "fixture-owner", owner, g_object_unref);
    return GST_ELEMENT(source);
}

GstElement *geezer_player_test_audio_sink_ref(GeezerPlayer *p)
{
    return p->test_audio_sink ? gst_object_ref(p->test_audio_sink) : NULL;
}

void geezer_player_test_before_buffering(GeezerPlayer *p,
                                        void (*hook)(gpointer), gpointer data)
{
    g_mutex_lock(&p->mutex);
    p->test_before_buffering = hook;
    p->test_before_buffering_data = data;
    g_mutex_unlock(&p->mutex);
}

void geezer_player_test_notification_state(GeezerPlayer *p, guint64 generation,
                                          gint64 position)
{
    g_mutex_lock(&p->mutex);
    p->generation = p->listening.generation = generation;
    p->position = position;
    g_mutex_unlock(&p->mutex);
}

void geezer_player_test_notify(GeezerPlayer *p, guint64 generation,
    const gchar *signal, const gchar *message, gint64 position)
{
    static const gchar *names[] = {"changed", "end-of-stream", "error", "seeked"};
    for (guint i = 0; i < G_N_ELEMENTS(names); ++i)
        if (!g_strcmp0(signal, names[i])) {
            notify_player(p, generation, i, message, position);
            return;
        }
    g_assert_not_reached();
}

gint geezer_player_test_seek_notifications(GeezerPlayer *p)
{
    return g_atomic_int_get(&p->test_seek_notifications);
}

guint geezer_player_test_changed_sources(GeezerPlayer *p, gboolean *pending)
{
    g_mutex_lock(&p->mutex);
    guint count = p->test_changed_sources;
    if (pending) *pending = p->changed_source != NULL;
    g_mutex_unlock(&p->mutex);
    return count;
}
#endif
