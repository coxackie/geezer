#ifndef GEEZER_MPRIS_H
#define GEEZER_MPRIS_H

#include <gio/gio.h>

typedef struct GeezerMpris GeezerMpris;

/* Snapshot strings are borrowed for this call. track_path identifies one
 * queue occurrence; track_id is the original source ID (positive decimal,
 * 1..32 ASCII digits), never a resolved fallback. art_uri is a public artwork
 * URL or a complete, validated local export. Never expose resolved media URLs,
 * cookies or credentials. Times are microseconds; nonpositive length is unknown. */
typedef struct {
    const char *status;                /* Stopped, Playing or Paused */
    const char *loop;                  /* None, Track or Playlist */
    gboolean shuffle;
    gboolean can_next, can_previous, can_play, can_pause, can_seek;
    gint64 position_us, length_us;
    double volume;                    /* 0.0 .. 1.0 */
    const char *track_path, *track_id, *title, *artist, *album, *art_uri;
} GeezerMprisState;

typedef struct {
    void (*snapshot)(gpointer data, GeezerMprisState *state);
    /* Next, Previous, Pause, PlayPause, Stop, Play, Quit or Raise. */
    void (*command)(gpointer data, const char *method);
    /* A relative Seek past the known end requests Next only if the sampled
     * playback is still current. SetPosition never requests advancement. */
    void (*seek)(gpointer data, gint64 absolute_us, gboolean past_end);
    /* Receives HTTPS URIs only; reject unsupported catalogue links with an error. */
    gboolean (*open_uri)(gpointer data, const char *uri, GError **error);
    void (*set_volume)(gpointer data, double volume);
    void (*set_loop)(gpointer data, const char *loop);
    void (*set_shuffle)(gpointer data, gboolean shuffle);
} GeezerMprisOps;

/* The connection is retained. All callbacks run in the registering thread's
 * main context and must return promptly. acquire_name=FALSE supports an
 * anonymous peer connection for offline protocol tests. */
GeezerMpris *geezer_mpris_new(GDBusConnection *connection,
                            const GeezerMprisOps *ops, gpointer data,
                            gboolean acquire_name, GError **error);
void geezer_mpris_free(GeezerMpris *mpris);
/* Compares snapshots and emits only changed Player properties. Position is
 * never included: call seeked when a seek actually takes effect instead. */
void geezer_mpris_changed(GeezerMpris *mpris);
void geezer_mpris_seeked(GeezerMpris *mpris, gint64 position_us);

#endif
