#ifndef GEEZER_LISTENING_H
#define GEEZER_LISTENING_H

#include "config.h"
#include "player.h"
#include "service.h"

#define GEEZER_TYPE_LISTENING (geezer_listening_get_type())
G_DECLARE_FINAL_TYPE(GeezerListening, geezer_listening, GEEZER, LISTENING, GObject)

/* One active worker plus a small FIFO, with no persisted retry queue. */
#define GEEZER_LISTENING_MAX_PENDING 64u

/* Owner-main-context API. Signals: changed() for pending work, warning(string)
 * for a rate-limited, credential-safe sync failure. Neither controls audio. */
GeezerListening *geezer_listening_new(void);
/* Supply the verified listener, not a pending selection. Opting out or losing
 * the listener forgets the occurrence, drops queued reports and requests
 * cancellation of the active write. Opting back in applies at the next begin. */
void geezer_listening_set_account(GeezerListening *self, const GeezerConfig *config, const gchar *id);
/* Call after successful player_load, with its fresh measurement generation.
 * A track without a Deezer ID never creates a service event. */
void geezer_listening_begin(GeezerListening *self, const GeezerTrack *track,
    guint64 player_generation, gboolean in_mix, gboolean shuffled);
void geezer_listening_update(GeezerListening *self, const GeezerListeningSnapshot *snapshot);
/* Ends exactly one occurrence. Natural EOS has skipped=FALSE. Manual stop,
 * replacement, skip and playback error have skipped=TRUE. Repeated calls are
 * harmless. A subsecond listen has a start but no fabricated whole second. */
void geezer_listening_finish(GeezerListening *self,
    const GeezerListeningSnapshot *snapshot, gboolean skipped);
guint geezer_listening_pending(GeezerListening *self);
/* Drops waiting jobs and requests cancellation of the active worker. An
 * already sent request cannot be undone; completion still releases its job. */
void geezer_listening_shutdown(GeezerListening *self);

#ifdef GEEZER_TESTING
#include "service-private.h"
/* Set before dispatching work; production has no transport override. */
void geezer_listening_test_set_transport(GeezerListening *self,
    GeezerTestTransport transport, gpointer data);
#endif
#endif
