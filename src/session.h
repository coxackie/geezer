#ifndef GEEZER_SESSION_H
#define GEEZER_SESSION_H

#include <glib.h>

/* Match the controller's queue cap without pulling UI/player headers into the
 * codec. The serialized byte budget is independent of the occurrence count. */
#define GEEZER_SESSION_MAX_ITEMS 100000u
#define GEEZER_SESSION_MAX_BYTES (32u * 1024u * 1024u)
#define GEEZER_SESSION_MAX_TEXT 4096u

/* Allocate items with g_new0, assign owned strings, then transfer the item to
 * session->items. Every item requires its original positive decimal Deezer
 * track ID (1..32 digits), not the resolved fallback.
 * Display fields are literal UTF-8, never playback inputs. Supply only public
 * metadata, not credentials, service responses, artwork URLs/bytes or resolved
 * media. Invalid/oversized optional text and unrecognized catalogue paths are
 * omitted on save/load. Optional strings, including cover_id, may be absent
 * or null; a different JSON type rejects the snapshot. External provenance
 * URLs are not persisted. An invalid playback identity rejects the snapshot. */
typedef struct {
    guint64 serial; /* Nonzero, unique within this queue, even for duplicate songs. */
    gchar *id, *title, *artist, *album;
    gchar *source_path, *source_title, *artist_path, *album_path;
    guint source_position, source_occurrence;
    gint64 duration_us; /* Zero if unknown. */
    gchar *cover_id; /* Owned, nullable artwork ID: exactly 32 ASCII hex digits. */
} GeezerSessionItem;

/* Shared by all accounts. Widths are fractional logical sp in [0, G_MAXINT];
 * zero requests the default width. The queue defaults closed. */
typedef struct {
    gdouble navigation_width, queue_width;
    gboolean queue_open;
    gdouble volume; /* Master volume, 0..1; defaults to 1. */
    gboolean background_notice_sent;
} GeezerSessionLayout;

typedef struct {
    GPtrArray *items; /* Owns GeezerSessionItem records, in playback order. */
    gchar *account_id; /* Owned verified Deezer user ID, required even for an empty queue. */
    guint cursor; /* G_MAXUINT means no current occurrence. Stop may retain a cursor. */
    gboolean resumable; /* TRUE for active playback, even at zero; FALSE for stopped/no item. */
    gint64 position_us; /* Nonnegative; must be zero unless resumable with a current item. */
    gboolean shuffle, flow;
    guint repeat; /* 0 = off, 1 = track, 2 = queue. */
    gchar *flow_path; /* Owned refill override, only when flow is TRUE. NULL uses /flow. */
} GeezerSession;

GeezerSession *geezer_session_new(void);
void geezer_session_free(GeezerSession *session);
/* Checks queue limits, playback state and item identities without modifying the
 * snapshot. Optional metadata is not required; save checks the encoded size. */
gboolean geezer_session_valid(const GeezerSession *session);

/* Blocking filesystem operations under the private XDG state directory.
 * Account IDs are 1..32 ASCII decimal digits with no leading zero. Save uses
 * account_id for the filename; load rejects any mismatch. A saved empty queue
 * loads as a newly owned session. Only confirmed absence returns a new empty
 * session when requested, otherwise NULL. Reads never create or repair files.
 * V1 ignores unknown JSON members and does not re-emit them. Invalid data,
 * unsupported versions and I/O failures return NULL/FALSE with an error.
 * The reader bounds nesting to 16, root/item members to 64, JSON number tokens
 * to 64 bytes, and tree slots to 11 + 14 per maximum queue item (1,400,011).
 * Saves exceeding the file or item budget fail; the queue is never truncated. */
GeezerSession *geezer_session_load(const gchar *id, gboolean empty_if_missing, GError **error);
[[nodiscard]] gboolean geezer_session_save(const GeezerSession *session, GError **error);
/* Publish atomically only if the name is still free. A competing save wins. */
[[nodiscard]] gboolean geezer_session_save_if_absent(const GeezerSession *session, GError **error);

typedef enum {
    GEEZER_SESSION_UNCHANGED, /* Original file untouched or restored. */
    GEEZER_SESSION_ABSENT,    /* Nothing to stage; an exit save must not replace. */
    GEEZER_SESSION_ROLLBACK_FAILED /* Leave the destination alone. */
} GeezerSessionRollback;

/* Call remove_profile synchronously after staging any saved queue. A missing
 * queue does not prevent removal. On failure report the queue rollback outcome. */
[[nodiscard]] gboolean geezer_session_remove(const gchar *id,
                                             gboolean (*remove_profile)(const gchar *, GError **),
                                             GeezerSessionRollback *rollback, GError **error);

/* A missing window file succeeds with default widths, closed Queue and volume
 * 1.0. Pane fields default independently if missing or invalid; volume must be
 * valid. On failure load returns FALSE and leaves the same safe defaults. */
gboolean geezer_window_load(GeezerSessionLayout *layout, GError **error);
gboolean geezer_window_save(const GeezerSessionLayout *layout, GError **error);

#endif
