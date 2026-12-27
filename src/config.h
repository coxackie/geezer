#ifndef GEEZER_CONFIG_H
#define GEEZER_CONFIG_H

#include <glib.h>
#include <limits.h>

typedef enum {
    GEEZER_COLOR_SYSTEM = 0,
    GEEZER_COLOR_LIGHT,
    GEEZER_COLOR_DARK
} GeezerColorStyle;

extern const gchar *const geezer_accent_names[11];

/* Enum positions also identify bits in a verified account's restriction mask. */
typedef enum {
    GEEZER_QUALITY_128 = 0,
    GEEZER_QUALITY_320,
    GEEZER_QUALITY_FLAC,
    GEEZER_QUALITY_COUNT
} GeezerQuality;
static_assert(GEEZER_QUALITY_COUNT <= UINT_WIDTH);

const gchar *geezer_quality_name(GeezerQuality quality);
GeezerQuality geezer_quality_from_name(const gchar *name); /* COUNT if unknown. */

#define GEEZER_EQ_BANDS 10
#define GEEZER_EQ_MAX_NAMED 16
#define GEEZER_EQ_NAME_BYTES 96
typedef enum {
    GEEZER_EQ_FLAT, GEEZER_EQ_WARM, GEEZER_EQ_BRIGHT, GEEZER_EQ_VOCAL,
    GEEZER_EQ_DEEP_WARM, GEEZER_EQ_CUSTOM, GEEZER_EQ_COUNT
} GeezerEqPreset;
typedef struct {
    gchar name[GEEZER_EQ_NAME_BYTES + 1];
    gdouble bands[GEEZER_EQ_BANDS], preamp_db;
} GeezerNamedPreset;
typedef struct {
    gboolean enabled;
    guint preset; /* Absolute index; named presets start at GEEZER_EQ_COUNT. */
    gdouble custom[GEEZER_EQ_BANDS]; /* dB, lowest frequency first */
    gdouble custom_preamp_db; /* −12 to 0 dB; zero is unity gain. */
    GArray *named; /* Owned reference, NULL when empty; immutable once shared. */
} GeezerEqualiser;

extern const gchar *const geezer_eq_preset_labels[GEEZER_EQ_COUNT + 1];

static inline guint geezer_equaliser_count(const GeezerEqualiser *eq)
{ return GEEZER_EQ_COUNT + (eq->named ? eq->named->len : 0); }

/* Borrowed while eq owns its array. Built-in and out-of-range indices return NULL. */
static inline const GeezerNamedPreset *geezer_equaliser_named(const GeezerEqualiser *eq, guint index)
{
    return index >= GEEZER_EQ_COUNT && index < geezer_equaliser_count(eq) ?
        &g_array_index(eq->named, GeezerNamedPreset, index - GEEZER_EQ_COUNT) : NULL;
}
static inline gdouble geezer_equaliser_preamp(const GeezerEqualiser *eq)
{
    const GeezerNamedPreset *named = geezer_equaliser_named(eq, eq->preset);
    return named ? named->preamp_db : eq->preset == GEEZER_EQ_CUSTOM ? eq->custom_preamp_db : 0;
}
gint geezer_equaliser_find_name(const GeezerEqualiser *eq, const gchar *name);
gboolean geezer_equaliser_name_valid(const gchar *name);
/* dest must be zero-initialized or own its current reference. */
static inline void geezer_equaliser_assign(GeezerEqualiser *dest, const GeezerEqualiser *src)
{
    if (dest == src) return;
    if (src->named) g_array_ref(src->named);
    g_clear_pointer(&dest->named, g_array_unref);
    *dest = *src;
}

typedef enum {
    GEEZER_PREF_STYLE,
    GEEZER_PREF_QUALITY,
    GEEZER_PREF_QUIT_ON_CLOSE,
    GEEZER_PREF_SEND_LISTENING_HISTORY,
    GEEZER_PREF_QUEUE_CONTINUATION,
    GEEZER_PREF_EQUALISER,
    GEEZER_PREF_NORMALISE_VOLUME,
    GEEZER_PREF_ACCENT,
    GEEZER_PREF_SHOW_LYRICS,
    GEEZER_PREF_COUNT
} GeezerPreference;
static_assert(GEEZER_PREF_COUNT <= UINT_WIDTH);

typedef struct {
    gchar *id, *name, *art_uri;
    /* Session only: keep failed privacy changes off across switches. */
    gboolean history_save_failed, lyrics_save_failed;
} GeezerProfile;

typedef struct {
    gchar active_id[33]; /* Empty when no listener is selected. */
    gchar *arl;
    gchar *quality;
    GeezerColorStyle color_style;
    guint accent_color; /* Index in geezer_accent_names; zero follows the system. */
    gboolean quit_on_close;
    gboolean disable_listening_history; /* Opt-out bit: zero preserves reporting by default. */
    gboolean show_lyrics;
    gboolean queue_continuation;
    GeezerEqualiser equaliser;
    gboolean normalise_volume;
} GeezerConfig;

/* Initialize once before loading, then clear when finished. Global load
 * starts with account defaults; merge a profile explicitly. Missing globals
 * restore defaults. Serialize read-modify-write operations with other writers. */
void geezer_config_init(GeezerConfig *config);
void geezer_config_clear(GeezerConfig *config);
gchar *geezer_config_path(GError **error);
gboolean geezer_config_load(GeezerConfig *config, GError **error);
gboolean geezer_config_save(const GeezerConfig *config, GError **error);
/* NULL clears the selection. For selection and profile changes, a directory
 * sync failure after publication is logged, not reported as a failed change. */
gboolean geezer_config_select(const gchar *id, GError **error);

/* The array owns its entries. Unreadable profiles still have an ID and
 * fallback name. Loading a profile replaces only the account fields. */
void geezer_profile_free(GeezerProfile *profile);
GPtrArray *geezer_profiles_load(GError **error);
gchar *geezer_profile_path(const gchar *id, GError **error);
gboolean geezer_profile_load(const gchar *id, GeezerConfig *config, GError **error);
/* Create exclusively, or replace only an existing profile when renewing. */
[[nodiscard]] gboolean geezer_profile_save(const GeezerProfile *profile, const GeezerConfig *config,
                                           gboolean renew, GError **error);
gboolean geezer_profile_remove(const gchar *id, GError **error);

gboolean geezer_preference_is_account(GeezerPreference key);
/* Account preferences require an existing profile ID; other keys ignore it.
 * Values are GeezerColorStyle, an accent index, GeezerQuality or FALSE/TRUE.
 * TRUE means send history. EQUALISER uses eq instead of value. */
[[nodiscard]] gboolean geezer_config_save_preference(const gchar *id, GeezerPreference key, guint value,
                                                     const GeezerEqualiser *eq, GError **error);
gboolean geezer_config_valid_arl(const gchar *arl);

#endif
