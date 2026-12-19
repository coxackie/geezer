#ifndef GEEZER_LYRICS_H
#define GEEZER_LYRICS_H

#include "model.h"
#include <gio/gio.h>

typedef struct {
    gint64 at_us;
    gchar text[];
} GeezerLyric;


/* Both return owned arrays of GeezerLyric, NULL for no usable timed text.
 * Loading is blocking. Pass only the resolved token owner's public metadata. */
GPtrArray *geezer_lyrics_parse(const gchar *text, gint64 duration_us);
GPtrArray *geezer_lyrics_load(const GeezerTrack *track, GCancellable *cancel, GError **error);

#ifdef GEEZER_TESTING

extern long (*geezer_lyrics_test_request)(const gchar *, const gchar *, GString *, GCancellable *);
#endif

#endif
