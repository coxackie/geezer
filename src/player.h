#ifndef GEEZER_PLAYER_H
#define GEEZER_PLAYER_H

#include "config.h"
#include <gio/gio.h>
#ifdef GEEZER_TESTING
#include <gst/gst.h>
#endif

G_BEGIN_DECLS

#define GEEZER_TYPE_PLAYER (geezer_player_get_type())
G_DECLARE_FINAL_TYPE(GeezerPlayer, geezer_player, GEEZER, PLAYER, GObject)

typedef enum {
    GEEZER_PLAYER_STOPPED,
    GEEZER_PLAYER_PAUSED,
    GEEZER_PLAYER_PLAYING
} GeezerPlayerState;

typedef struct {
    /* Listening identity, distinct from queue identity. A new load or a
     * stopped/EOS restart begins a new generation; pause/resume and seek do not. */
    guint64 generation;
    gint64 started_at_us;
    gint64 listened_us;
    guint pauses, seeks;
    gboolean started;
    /* Natural EOS is retained through Stop until a new generation, even
     * before its queued main-context notification has been delivered. */
    gboolean completed;
} GeezerListeningSnapshot;

/* Immutable boundary data, valid for the duration of transition(). Preparing
 * the successor never creates a listen; current starts at its first decoded
 * output buffer. previous is the conservative, completed outgoing snapshot. */
typedef struct {
    guint64 token;
    GeezerListeningSnapshot previous, current;
} GeezerPlayerTransition;

/* All public methods and signals belong to the constructing main context.
 * State changes and streaming run off that thread. Signals: changed(),
 * end-of-stream(), error(const gchar *), and seeked(gint64 position_us).
 * Replaceable engine changed notifications share one pending delivery of the
 * latest snapshot. EOS, errors and seek completions remain distinct events.
 * A seek completion belongs only to the occurrence that received the seek.
 * silent=TRUE uses a clocked fakesink for offline C integration tests. */
GeezerPlayer *geezer_player_new(gboolean silent, GError **error);
/* Load and prepare accept HTTPS URIs; GEEZER_TESTING also accepts file:// fixtures.
 * Leave track_id and key NULL for ordinary playback, or supply both (16-byte key)
 * for the seekable encrypted reader. Load copies its inputs. A paused load
 * prerolls without ever requesting PLAYING, including at offset zero.
 * Nonpositive offsets are ordinary loads, not user seeks.
 * A positive offset is applied after paused preroll, clamped to the available
 * time range. If positioning is unsupported or fails, playback stops with an
 * error rather than playing the intro. No seeked signal is emitted for it.
 * normalise_db is the occurrence's optional attenuation (0 for unchanged),
 * used only while track normalisation is on, including for a prepared next. */
gboolean geezer_player_load_at(GeezerPlayer *player, const gchar *uri,
                               const gchar *track_id, const gchar *key,
                               gint64 position_us, gdouble normalise_db, gboolean paused, GError **error);
/* Keep one successor ready for native playbin3 handoff. token identifies the
 * controller's exact reservation, not a song ID. Inputs are copied. A repeated
 * call with the same token is a no-op. Replacing an already submitted native
 * item conservatively reloads/reseeks the current song; its listen is retained.
 * No I/O is performed by these owner-context methods. */
gboolean geezer_player_prepare_next(GeezerPlayer *player, guint64 token,
    const gchar *uri, const gchar *track_id, const gchar *key, gdouble normalise_db, GError **error);
void geezer_player_clear_next(GeezerPlayer *player);
/* Drain the single pending immutable output boundary before controller Queue
 * or transport decisions. Emits transition(const GeezerPlayerTransition *).
 * Other notifications drain it first. next-failed(uint64 token) reports a
 * speculative failure without turning it into a current-track failure. */
void geezer_player_sync_transition(GeezerPlayer *player);

void geezer_player_play(GeezerPlayer *player);
/* Resume only an existing nonstopped occurrence. The state check and command
 * are atomic; FALSE lets the controller reload without losing a final snapshot.
 * Unlike play(), this never creates a fresh listening generation. */
gboolean geezer_player_resume(GeezerPlayer *player);
void geezer_player_pause(GeezerPlayer *player);
void geezer_player_stop(GeezerPlayer *player);
/* Unlike Stop, discard the ticket instead of keeping it for replay. */
void geezer_player_unload(GeezerPlayer *player);
/* Targets the published listen. Pending lasts until owner-context delivery
 * of the latest seek's completion or rejection, or the end of that listen. */
void geezer_player_seek(GeezerPlayer *player, gint64 position_us);
gboolean geezer_player_get_seek_pending(GeezerPlayer *player);
void geezer_player_set_volume(GeezerPlayer *player, gdouble volume);
gboolean geezer_player_has_preamp(GeezerPlayer *player);
void geezer_player_set_normalise_volume(GeezerPlayer *player, gboolean enabled);

/* The getter borrows the immutable named library until the next edit or player
 * destruction. Use geezer_equaliser_assign() to retain it. Starts disabled and Flat. Setting
 * an unavailable EQ is a no-op. Custom gains are clamped to ±9 dB (nonfinite
 * becomes zero); an unknown preset selects Flat. Off retains all edits. */
gboolean geezer_player_has_equaliser(GeezerPlayer *player);
/* Negotiated filter rate in Hz, or zero until an active stream has caps. */
gint geezer_player_get_equaliser_rate(GeezerPlayer *player);
GeezerEqualiser geezer_player_get_equaliser(GeezerPlayer *player);
void geezer_player_set_equaliser(GeezerPlayer *player, const GeezerEqualiser *eq);
/* Borrowed selected curve regardless of enabled; valid while the snapshot is valid. */
const gdouble *geezer_equaliser_bands(const GeezerEqualiser *eq);

GeezerPlayerState geezer_player_get_state(GeezerPlayer *player);
gboolean geezer_player_get_loading(GeezerPlayer *player);
gboolean geezer_player_get_seekable(GeezerPlayer *player);
gint64 geezer_player_get_position(GeezerPlayer *player);
/* For session capture only: the latest pending user seek (already clamped),
 * otherwise the confirmed position of this occurrence, in microseconds. */
gint64 geezer_player_get_resume_position(GeezerPlayer *player);
gint64 geezer_player_get_duration(GeezerPlayer *player);
gdouble geezer_player_get_volume(GeezerPlayer *player);
/* Atomic, nonblocking with respect to the engine: no GStreamer query or I/O.
 * Progress is sampled at up to 250 ms intervals, bounded by decoded audio
 * coverage and monotonic elapsed time. Loading, pause, buffering and seeks
 * cannot add time. A final stop can conservatively omit the last sample tail;
 * this is playback accounting, not proof that a hardware speaker was audible.
 * Stop/EOS/error preserve the final values until a new playback generation. */
void geezer_player_listening_snapshot(GeezerPlayer *player,
                                      GeezerListeningSnapshot *snapshot);

#ifdef GEEZER_TESTING
/* Anonymous HTTP peer for real pipeline integration tests; production builds
 * have no transport override. The caller keeps fd alive through playback. */
void geezer_player_test_connect_fd(GeezerPlayer *player, int fd);
gboolean geezer_player_test_next_submitted(GeezerPlayer *player);
gint geezer_player_test_queued_commands(GeezerPlayer *player);
/* Cumulative engine seek outcomes posted, including those awaiting delivery. */
gint geezer_player_test_seek_notifications(GeezerPlayer *player);
/* Isolated custom source with synthetic stream parameters, and a referenced
 * null sink for observing decoded output. These are absent from production. */
GstElement *geezer_player_test_source_new(int fd);
GstElement *geezer_player_test_audio_sink_ref(GeezerPlayer *player);
/* One-shot engine gate after the outer generation check. The test owns data
 * until its callback returns; absent from production builds. */
void geezer_player_test_before_buffering(GeezerPlayer *player,
                                        void (*hook)(gpointer), gpointer data);
/* Notification transport fixtures use a bare g_object_new player with no
 * engine. Drive its snapshot and the actual dispatcher without clock/network
 * timing. The source counter counts allocations, not only emitted signals. */
void geezer_player_test_notification_state(GeezerPlayer *player,
    guint64 generation, gint64 position);
void geezer_player_test_notify(GeezerPlayer *player, guint64 generation,
    const gchar *signal, const gchar *message, gint64 position);
guint geezer_player_test_changed_sources(GeezerPlayer *player, gboolean *pending);
#endif

G_END_DECLS
#endif
