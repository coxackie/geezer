#define _GNU_SOURCE
#include "config.h"
#include "model.h"

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Device settings and each listener have separate private key files. Never
 * quote their contents in errors: even a malformed line can contain an ARL. */
#define CONFIG_LIMIT (64u * 1024u)

static const gchar *const quality_names[GEEZER_QUALITY_COUNT] = {
    [GEEZER_QUALITY_128] = "MP3_128", [GEEZER_QUALITY_320] = "MP3_320", [GEEZER_QUALITY_FLAC] = "FLAC"
};

static const gchar *const eq_presets[GEEZER_EQ_COUNT] = {
    [GEEZER_EQ_FLAT] = "flat", [GEEZER_EQ_WARM] = "warm", [GEEZER_EQ_BRIGHT] = "bright",
    [GEEZER_EQ_VOCAL] = "vocal-clarity", [GEEZER_EQ_DEEP_WARM] = "deep-warm", [GEEZER_EQ_CUSTOM] = "custom"
};

const gchar *const geezer_accent_names[11] = {
    "system", "blue", "teal", "green", "yellow", "orange", "red", "pink", "purple", "slate", NULL
};

static const gchar *const color_styles[] = {
    [GEEZER_COLOR_SYSTEM] = "system",
    [GEEZER_COLOR_LIGHT] = "light",
    [GEEZER_COLOR_DARK] = "dark"
};

static void clear_secret(gchar **secret)
{
    if (*secret) {
        explicit_bzero(*secret, strlen(*secret));
        g_clear_pointer(secret, g_free);
    }
}

static gboolean config_errno(GError **error, const gchar *operation)
{
    int saved = errno;
    g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(saved),
                "%s: %s", operation, g_strerror(saved));
    return FALSE;
}

static gboolean invalid_value(GError **error, const gchar *message)
{
    g_set_error_literal(error, G_KEY_FILE_ERROR, G_KEY_FILE_ERROR_INVALID_VALUE, message);
    return FALSE;
}

void geezer_config_init(GeezerConfig *config)
{
    g_return_if_fail(config != NULL);
    *config = (GeezerConfig){
        .arl = g_strdup(""), .quality = g_strdup(quality_names[GEEZER_QUALITY_128])
    };
}

void geezer_config_clear(GeezerConfig *config)
{
    if (!config) return;
    clear_secret(&config->arl);
    g_free(config->quality);
    g_clear_pointer(&config->equaliser.named, g_array_unref);
    *config = (GeezerConfig){0};
}

static gchar *config_path(const gchar *name, GError **error)
{
    const gchar *base = g_getenv("XDG_CONFIG_HOME");
    if (base && g_path_is_absolute(base))
        return g_build_filename(base, "geezer", name, NULL);
    const gchar *home = g_getenv("HOME");
    if (!home || !g_path_is_absolute(home)) {
        g_set_error_literal(error, G_FILE_ERROR, G_FILE_ERROR_INVAL,
                            "Configuration requires an absolute XDG_CONFIG_HOME or HOME");
        return NULL;
    }
    return g_build_filename(home, ".config", "geezer", name, NULL);
}

gchar *geezer_config_path(GError **error)
{
    return config_path("global", error);
}

gchar *geezer_profile_path(const gchar *id, GError **error)
{
    if (!geezer_canonical_id_valid(id)) {
        g_set_error_literal(error, G_FILE_ERROR, G_FILE_ERROR_INVAL, "Invalid Geezer account ID");
        return NULL;
    }
    return config_path(id, error);
}

gboolean geezer_config_valid_arl(const gchar *arl)
{
    if (!arl) return FALSE;
    gsize length = strlen(arl);
    if (length < 32 || length > 2048) return FALSE;
    for (const gchar *p = arl; *p; ++p)
        if (!g_ascii_isxdigit(*p)) return FALSE;
    return TRUE;
}

const gchar *geezer_quality_name(GeezerQuality quality)
{
    return (guint)quality < GEEZER_QUALITY_COUNT ? quality_names[quality] : NULL;
}

GeezerQuality geezer_quality_from_name(const gchar *name)
{
    for (guint i = 0; i < G_N_ELEMENTS(quality_names); ++i)
        if (g_strcmp0(name, quality_names[i]) == 0) return i;
    return GEEZER_QUALITY_COUNT;
}

const gchar *const geezer_eq_preset_labels[GEEZER_EQ_COUNT + 1] = {
    [GEEZER_EQ_FLAT] = "Flat", [GEEZER_EQ_WARM] = "Warm", [GEEZER_EQ_BRIGHT] = "Bright",
    [GEEZER_EQ_VOCAL] = "Vocal clarity", [GEEZER_EQ_DEEP_WARM] = "Deep Warm", [GEEZER_EQ_CUSTOM] = "Custom"
};

gint geezer_equaliser_find_name(const GeezerEqualiser *eq, const gchar *name)
{
    if (!name || !g_utf8_validate(name, -1, NULL)) return -1;
    g_autofree gchar *folded = g_utf8_casefold(name, -1);
    for (guint i = GEEZER_EQ_COUNT; i < geezer_equaliser_count(eq); ++i) {
        g_autofree gchar *other = g_utf8_casefold(geezer_equaliser_named(eq, i)->name, -1);
        if (strcmp(folded, other) == 0) return (gint)i;
    }
    return -1;
}

gboolean geezer_equaliser_name_valid(const gchar *name)
{
    if (!name || !*name || strnlen(name, GEEZER_EQ_NAME_BYTES + 1) > GEEZER_EQ_NAME_BYTES ||
        !g_utf8_validate(name, -1, NULL)) return FALSE;
    for (const gchar *p = name; *p; p = g_utf8_next_char(p)) {
        gunichar ch = g_utf8_get_char(p);
        if (g_unichar_iscntrl(ch) || (g_unichar_isspace(ch) && (p == name || !*g_utf8_next_char(p))))
            return FALSE;
    }
    /* Reserve the display names, not their hyphenated storage keys. */
    g_autofree gchar *folded = g_utf8_casefold(name, -1);
    for (guint i = 0; i < GEEZER_EQ_COUNT; ++i)
        if (!g_ascii_strcasecmp(folded, geezer_eq_preset_labels[i])) return FALSE;
    return TRUE;
}


static gboolean valid_gains(const gdouble *gains)
{
    for (guint i = 0; i < GEEZER_EQ_BANDS; ++i)
        if (!isfinite(gains[i]) || fabs(gains[i]) > 9.0) return FALSE;
    return TRUE;
}

static gboolean valid_preamp(gdouble db)
{
    return isfinite(db) && db >= -12.0 && db <= 0.0;
}

static gboolean load_bands(GKeyFile *key, const gchar *group, const gchar *field, gdouble *bands)
{
    gsize count = 0;
    g_autofree gdouble *gains = g_key_file_get_double_list(key, group, field, &count, NULL);
    if (!gains || count != GEEZER_EQ_BANDS || !valid_gains(gains)) return FALSE;
    memcpy(bands, gains, sizeof(*bands) * GEEZER_EQ_BANDS);
    return TRUE;
}

static gchar *load_name(GKeyFile *key, const gchar *group, const gchar *field)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *name = g_key_file_get_string(key, group, field, &error);
    return !error && geezer_equaliser_name_valid(name) ? g_steal_pointer(&name) : NULL;
}

static gchar *named_group(guint slot)
{
    return g_strdup_printf("equaliser-preset-%u", slot + 1);
}

static void load_named(GKeyFile *key, GeezerEqualiser *eq)
{
    for (guint i = 0; i < GEEZER_EQ_MAX_NAMED; ++i) {
        g_autofree gchar *group = named_group(i);
        if (!g_key_file_has_group(key, group)) continue;
        g_autofree gchar *name = load_name(key, group, "name");
        if (!name || geezer_equaliser_find_name(eq, name) >= 0) continue;
        g_autoptr(GError) error = NULL;
        GeezerNamedPreset entry = { .preamp_db = g_key_file_get_double(key, group, "preamp-db", &error) };
        if (error || !valid_preamp(entry.preamp_db) || !load_bands(key, group, "bands", entry.bands)) continue;
        g_strlcpy(entry.name, name, sizeof entry.name);
        if (!eq->named) eq->named = g_array_new(FALSE, FALSE, sizeof entry);
        g_array_append_val(eq->named, entry);
    }
}

static GeezerEqualiser load_equaliser(GKeyFile *key)
{
    GeezerEqualiser eq = {0};
    g_autofree gchar *enabled = g_key_file_get_value(key, "equaliser", "enabled", NULL);
    eq.enabled = g_strcmp0(enabled, "true") == 0;
    g_autofree gchar *preset = g_key_file_get_value(key, "equaliser", "preset", NULL);
    for (guint i = 0; i < GEEZER_EQ_COUNT; ++i)
        if (g_strcmp0(preset, eq_presets[i]) == 0) { eq.preset = i; break; }
    load_bands(key, "equaliser", "custom", eq.custom);
    gdouble preamp = g_key_file_get_double(key, "equaliser", "preamp-db", NULL);
    if (valid_preamp(preamp)) eq.custom_preamp_db = preamp;
    load_named(key, &eq);
    if (g_strcmp0(preset, "named") == 0) {
        g_autofree gchar *name = load_name(key, "equaliser", "preset-name");
        gint selected = geezer_equaliser_find_name(&eq, name);
        if (selected >= 0) eq.preset = selected;
    }
    return eq;
}

static gboolean valid_named(const GeezerEqualiser *eq)
{
    if (eq->named && (eq->named->len > GEEZER_EQ_MAX_NAMED ||
                      g_array_get_element_size(eq->named) != sizeof(GeezerNamedPreset))) return FALSE;
    for (guint i = GEEZER_EQ_COUNT; i < geezer_equaliser_count(eq); ++i) {
        const GeezerNamedPreset *p = geezer_equaliser_named(eq, i);
        if (!geezer_equaliser_name_valid(p->name) || !valid_gains(p->bands) ||
            !valid_preamp(p->preamp_db) || geezer_equaliser_find_name(eq, p->name) != (gint)i) return FALSE;
    }
    return TRUE;
}

static gboolean read_key(const gchar *path, GKeyFile *key, gboolean optional, GError **error)
{
    /* Nonblocking open lets the regular-file check reject a FIFO without
     * waiting indefinitely for an unrelated writer. Regular files are
     * unaffected by O_NONBLOCK. */
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        if (optional && errno == ENOENT) return TRUE;
        return config_errno(error, "Cannot open Geezer configuration");
    }
    struct stat info;
    if (fstat(fd, &info) < 0) {
        config_errno(error, "Cannot inspect Geezer configuration");
        close(fd);
        return FALSE;
    }
    if (!S_ISREG(info.st_mode) || info.st_size < 0 || info.st_size > CONFIG_LIMIT) {
        g_set_error_literal(error, G_FILE_ERROR, G_FILE_ERROR_INVAL,
                            "Geezer configuration must be a regular file of at most 64 KiB");
        close(fd);
        return FALSE;
    }
    gchar *contents = g_malloc(CONFIG_LIMIT + 1);
    gsize length = 0;
    gboolean ok = TRUE;
    while (length < CONFIG_LIMIT + 1) {
        ssize_t n = read(fd, contents + length, CONFIG_LIMIT + 1 - length);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { ok = config_errno(error, "Cannot read Geezer configuration"); break; }
        if (!n) break;
        length += (gsize)n;
    }
    close(fd);
    if (ok && (length > CONFIG_LIMIT || memchr(contents, '\0', length))) {
        g_set_error_literal(error, G_FILE_ERROR, G_FILE_ERROR_INVAL,
                            "Geezer configuration is too large or contains a NUL byte");
        ok = FALSE;
    }
    if (ok && !g_key_file_load_from_data(key, contents, length, G_KEY_FILE_NONE, NULL)) {
        /* GLib parse errors can quote the offending line, including a token. */
        g_set_error_literal(error, G_KEY_FILE_ERROR, G_KEY_FILE_ERROR_PARSE,
                            "Cannot parse Geezer configuration; expected key file format");
        ok = FALSE;
    }
    explicit_bzero(contents, length);
    g_free(contents);
    return ok;
}

static gboolean regular_or_missing(const gchar *path, GError **error)
{
    struct stat info;
    if (lstat(path, &info) < 0)
        return errno == ENOENT || config_errno(error, "Cannot inspect Geezer configuration");
    if (S_ISREG(info.st_mode)) return TRUE;
    g_set_error_literal(error, G_FILE_ERROR, G_FILE_ERROR_INVAL,
                        "Refusing to modify nonregular Geezer configuration");
    return FALSE;
}

typedef enum { SAVE_SETTINGS, CHANGE_ACCOUNT } SaveKind;

static gboolean sync_directory(const gchar *directory, SaveKind kind, GError **error)
{
    g_autofd int fd = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0 && fsync(fd) == 0) return TRUE;
    const gchar *reason = fd < 0 ? "Cannot open Geezer configuration directory" :
                                   "Cannot sync Geezer configuration directory";
    if (kind == SAVE_SETTINGS) return config_errno(error, reason);
    /* The rename or unlink is already visible to the next launch. Reporting
     * failure here would keep the old listener or delete a newly selected profile. */
    g_message("Account change applied but may not survive a crash. %s: %s", reason, g_strerror(errno));
    return TRUE;
}

static gboolean write_key(const gchar *path, GKeyFile *key, guint flags, SaveKind kind, GError **error)
{
    g_autofree gchar *directory = g_path_get_dirname(path);
    if (flags != RENAME_EXCHANGE && g_mkdir_with_parents(directory, 0700) < 0)
        return config_errno(error, "Cannot create Geezer configuration directory");
    if (!regular_or_missing(path, error)) return FALSE;
    gsize length = 0;
    g_autofree gchar *contents = g_key_file_to_data(key, &length, error);
    if (!contents) return FALSE;
    if (length > CONFIG_LIMIT) {
        explicit_bzero(contents, length);
        g_set_error_literal(error, G_FILE_ERROR, G_FILE_ERROR_INVAL, "Geezer configuration exceeds 64 KiB");
        return FALSE;
    }
    g_autofree gchar *temporary = g_build_filename(directory, ".config.XXXXXX", NULL);
    int fd = g_mkstemp_full(temporary, O_RDWR | O_CLOEXEC, 0600);
    gboolean ok = fd >= 0;
    if (!ok) config_errno(error, "Cannot create temporary Geezer configuration");
    for (gsize written = 0; ok && written < length; ) {
        ssize_t n = write(fd, contents + written, length - written);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { ok = config_errno(error, "Cannot save Geezer configuration"); break; }
        written += (gsize)n;
    }
    explicit_bzero(contents, length);
    if (ok && fsync(fd) < 0) ok = config_errno(error, "Cannot sync Geezer configuration");
    if (fd >= 0 && close(fd) < 0 && ok) ok = config_errno(error, "Cannot close Geezer configuration");
    /* An account can disappear after it was read. Exchange requires both
     * names to exist at commit time; the old file then occupies temporary. */
    if (ok && renameat2(AT_FDCWD, temporary, AT_FDCWD, path, flags) < 0)
        ok = config_errno(error, "Cannot replace Geezer configuration");
    if (!ok) {
        if (fd >= 0) g_unlink(temporary);
        return FALSE;
    }
    if (flags == RENAME_EXCHANGE && g_unlink(temporary) < 0)
        return config_errno(error, "Cannot remove old Geezer configuration");
    return sync_directory(directory, kind, error);
}

static gboolean explicit_true(GKeyFile *key, const gchar *group, const gchar *field)
{
    g_autofree gchar *value = g_key_file_get_value(key, group, field, NULL);
    return g_strcmp0(value, "true") == 0;
}

gboolean geezer_config_load(GeezerConfig *config, GError **error)
{
    g_return_val_if_fail(config != NULL, FALSE);
    g_autofree gchar *path = geezer_config_path(error);
    g_autoptr(GKeyFile) key = g_key_file_new();
    if (!path || !read_key(path, key, TRUE, error)) return FALSE;
    GeezerConfig next;
    geezer_config_init(&next);
    g_autofree gchar *id = g_key_file_get_value(key, "account", "active-id", NULL);
    if (geezer_canonical_id_valid(id)) g_strlcpy(next.active_id, id, sizeof next.active_id);
    next.queue_continuation = explicit_true(key, "playback", "queue-continuation");
    next.normalise_volume = explicit_true(key, "playback", "normalise-volume");
    next.quit_on_close = explicit_true(key, "window", "quit-on-close");
    g_autofree gchar *style = g_key_file_get_value(key, "appearance", "color-style", NULL);
    if (g_strcmp0(style, "light") == 0) next.color_style = GEEZER_COLOR_LIGHT;
    else if (g_strcmp0(style, "dark") == 0) next.color_style = GEEZER_COLOR_DARK;
    g_autofree gchar *accent = g_key_file_get_value(key, "appearance", "accent-color", NULL);
    for (guint i = 1; geezer_accent_names[i]; ++i)
        if (g_strcmp0(accent, geezer_accent_names[i]) == 0) { next.accent_color = i; break; }
    next.equaliser = load_equaliser(key);
    geezer_config_clear(config);
    *config = next;
    return TRUE;
}

/* Keep slider steps readable without rounding away finer values on a save. */
static const gchar *db_text(gchar *text, gdouble value)
{
    g_ascii_formatd(text, G_ASCII_DTOSTR_BUF_SIZE, "%.15g", value == 0 ? 0 : value);
    return g_ascii_strtod(text, NULL) == value ? text : g_ascii_dtostr(text, G_ASCII_DTOSTR_BUF_SIZE, value);
}

static void save_curve(GKeyFile *key, const gchar *group, const gchar *field, const gdouble *bands, gdouble preamp)
{
    gchar text[GEEZER_EQ_BANDS][G_ASCII_DTOSTR_BUF_SIZE];
    const gchar *list[GEEZER_EQ_BANDS];
    for (guint i = 0; i < GEEZER_EQ_BANDS; ++i) list[i] = db_text(text[i], bands[i]);
    g_key_file_set_string_list(key, group, field, list, GEEZER_EQ_BANDS);
    g_key_file_set_value(key, group, "preamp-db", db_text(text[0], preamp));
}

static gboolean save_global(const GeezerConfig *config, SaveKind kind, GError **error)
{
    g_return_val_if_fail(config != NULL, FALSE);
    if (*config->active_id && !geezer_canonical_id_valid(config->active_id))
        return invalid_value(error, "Invalid active account ID");
    if ((guint)config->color_style >= G_N_ELEMENTS(color_styles))
        return invalid_value(error, "Color style must be system, light or dark");
    if (config->accent_color >= G_N_ELEMENTS(geezer_accent_names) - 1)
        return invalid_value(error, "Unknown accent color");
    GeezerEqualiser eq = config->equaliser; /* Borrowed for serialization, including named. */
    if (!valid_preamp(eq.custom_preamp_db))
        return invalid_value(error, "Equaliser preamp must be between −12 and 0 dB");
    if ((eq.enabled != TRUE && eq.enabled != FALSE) || !valid_named(&eq) ||
        eq.preset >= geezer_equaliser_count(&eq) || !valid_gains(eq.custom))
        return invalid_value(error, "Invalid equaliser switch, preset selection, curve or named preset");
    g_autofree gchar *path = geezer_config_path(error);
    if (!path) return FALSE;
    g_autoptr(GKeyFile) key = g_key_file_new();
    g_key_file_set_string(key, "account", "active-id", config->active_id);
    g_key_file_set_boolean(key, "playback", "queue-continuation", config->queue_continuation);
    g_key_file_set_boolean(key, "playback", "normalise-volume", config->normalise_volume);
    g_key_file_set_string(key, "appearance", "color-style", color_styles[config->color_style]);
    g_key_file_set_string(key, "appearance", "accent-color", geezer_accent_names[config->accent_color]);
    g_key_file_set_boolean(key, "window", "quit-on-close", config->quit_on_close);
    g_key_file_set_boolean(key, "equaliser", "enabled", eq.enabled);
    const GeezerNamedPreset *selected = geezer_equaliser_named(&eq, eq.preset);
    g_key_file_set_string(key, "equaliser", "preset", selected ? "named" : eq_presets[eq.preset]);
    if (selected) g_key_file_set_string(key, "equaliser", "preset-name", selected->name);
    save_curve(key, "equaliser", "custom", eq.custom, eq.custom_preamp_db);
    for (guint i = GEEZER_EQ_COUNT; i < geezer_equaliser_count(&eq); ++i) {
        g_autofree gchar *group = named_group(i - GEEZER_EQ_COUNT);
        const GeezerNamedPreset *p = geezer_equaliser_named(&eq, i);
        g_key_file_set_string(key, group, "name", p->name);
        save_curve(key, group, "bands", p->bands, p->preamp_db);
    }
    return write_key(path, key, 0, kind, error);
}

gboolean geezer_config_save(const GeezerConfig *config, GError **error)
{
    return save_global(config, SAVE_SETTINGS, error);
}

gboolean geezer_config_select(const gchar *id, GError **error)
{
    if (id && !geezer_canonical_id_valid(id)) return invalid_value(error, "Invalid active account ID");
    GeezerConfig config = {0};
    if (!geezer_config_load(&config, error)) return FALSE;
    g_strlcpy(config.active_id, id ? id : "", sizeof config.active_id);
    gboolean ok = save_global(&config, CHANGE_ACCOUNT, error);
    geezer_config_clear(&config);
    return ok;
}

void geezer_profile_free(GeezerProfile *profile)
{
    if (!profile) return;
    g_free(profile->id);
    g_free(profile->name);
    g_free(profile->art_uri);
    g_free(profile);
}

static gchar *read_string(GKeyFile *key, const gchar *group, const gchar *field)
{
    g_autoptr(GError) error = NULL;
    gchar *value = g_key_file_get_string(key, group, field, &error);
    if (error) clear_secret(&value); /* Invalid escapes can return a partial string. */
    return value;
}

static gboolean public_label(const gchar *value, const gchar *arl, gboolean avatar)
{
    if (!value || !*value || !g_utf8_validate(value, -1, NULL) ||
        (arl && *arl && strstr(value, arl))) return FALSE;
    for (const gchar *p = value; *p; p = g_utf8_next_char(p))
        if (g_unichar_iscntrl(g_utf8_get_char(p))) return FALSE;
    if (!avatar) return TRUE;
    g_autoptr(GUri) uri = g_uri_parse(value, G_URI_FLAGS_NONE, NULL);
    return uri && !g_ascii_strcasecmp(g_uri_get_scheme(uri), "https") &&
           g_uri_get_host(uri) && *g_uri_get_host(uri) && !g_uri_get_userinfo(uri) &&
           !g_uri_get_query(uri) && !g_uri_get_fragment(uri);
}

GPtrArray *geezer_profiles_load(GError **error)
{
    g_autofree gchar *directory = config_path(NULL, error);
    if (!directory) return NULL;
    g_autoptr(GError) local = NULL;
    g_autoptr(GDir) dir = g_dir_open(directory, 0, &local);
    if (!dir && !g_error_matches(local, G_FILE_ERROR, G_FILE_ERROR_NOENT)) {
        g_propagate_error(error, g_steal_pointer(&local));
        return NULL;
    }
    GPtrArray *profiles = g_ptr_array_new_with_free_func((GDestroyNotify)geezer_profile_free);
    const gchar *id;
    while (dir && (id = g_dir_read_name(dir))) {
        if (!geezer_canonical_id_valid(id)) continue;
        g_autofree gchar *path = g_build_filename(directory, id, NULL);
        struct stat info;
        if (lstat(path, &info) < 0 || !S_ISREG(info.st_mode)) continue;
        GeezerProfile *profile = g_new0(GeezerProfile, 1);
        profile->id = g_strdup(id);
        /* File identity alone is enough for offline removal. Never turn a
         * credential or a diagnostic into a display label. */
        g_autoptr(GKeyFile) key = g_key_file_new();
        if (read_key(path, key, FALSE, NULL)) {
            gchar *arl = read_string(key, "account", "arl");
            if (arl) g_strstrip(arl);
            g_autofree gchar *name = read_string(key, "account", "name");
            g_autofree gchar *art = read_string(key, "account", "art-uri");
            if (public_label(name, arl, FALSE)) profile->name = g_steal_pointer(&name);
            if (public_label(art, arl, TRUE)) profile->art_uri = g_steal_pointer(&art);
            clear_secret(&arl);
        }
        if (!profile->name) profile->name = g_strdup(id);
        g_ptr_array_add(profiles, profile);
    }
    return profiles;
}

static gboolean valid_account(const gchar *arl, const gchar *quality, GError **error)
{
    if (!geezer_config_valid_arl(arl))
        return invalid_value(error, "The ARL must be a hexadecimal token (32–2048 characters)");
    if (geezer_quality_from_name(quality) == GEEZER_QUALITY_COUNT)
        return invalid_value(error, "Quality must be MP3_128, MP3_320 or FLAC");
    return TRUE;
}

static gboolean load_account(GKeyFile *key, GeezerConfig *config, GError **error)
{
    gchar *arl = read_string(key, "account", "arl");
    if (arl) g_strstrip(arl);
    g_autofree gchar *quality = g_key_file_has_key(key, "playback", "quality", NULL) ?
        read_string(key, "playback", "quality") : g_strdup(quality_names[GEEZER_QUALITY_128]);
    gboolean ok = valid_account(arl, quality, error);
    if (!ok || !config) {
        clear_secret(&arl);
        return ok;
    }
    clear_secret(&config->arl);
    g_free(config->quality);
    config->arl = arl;
    config->quality = g_steal_pointer(&quality);
    config->disable_listening_history = g_key_file_has_key(key, "privacy", "send-listening-history", NULL) &&
                                        !explicit_true(key, "privacy", "send-listening-history");
    config->show_lyrics = explicit_true(key, "privacy", "show-lyrics");
    return TRUE;
}

gboolean geezer_profile_load(const gchar *id, GeezerConfig *config, GError **error)
{
    g_return_val_if_fail(config != NULL, FALSE);
    g_autofree gchar *path = geezer_profile_path(id, error);
    g_autoptr(GKeyFile) key = g_key_file_new();
    return path && read_key(path, key, FALSE, error) && load_account(key, config, error);
}

gboolean geezer_profile_save(const GeezerProfile *profile, const GeezerConfig *config, gboolean renew, GError **error)
{
    g_return_val_if_fail(profile && config, FALSE);
    g_autofree gchar *path = geezer_profile_path(profile->id, error);
    if (!path || !valid_account(config->arl, config->quality, error)) return FALSE;
    g_autoptr(GKeyFile) key = g_key_file_new();
    if (public_label(profile->name, config->arl, FALSE))
        g_key_file_set_string(key, "account", "name", profile->name);
    if (public_label(profile->art_uri, config->arl, TRUE))
        g_key_file_set_string(key, "account", "art-uri", profile->art_uri);
    g_key_file_set_string(key, "account", "arl", config->arl);
    g_key_file_set_string(key, "playback", "quality", config->quality);
    g_key_file_set_boolean(key, "privacy", "send-listening-history", !config->disable_listening_history);
    g_key_file_set_boolean(key, "privacy", "show-lyrics", config->show_lyrics);
    return write_key(path, key, renew ? RENAME_EXCHANGE : RENAME_NOREPLACE, CHANGE_ACCOUNT, error);
}

gboolean geezer_profile_remove(const gchar *id, GError **error)
{
    g_autofree gchar *path = geezer_profile_path(id, error);
    if (!path || !regular_or_missing(path, error)) return FALSE;
    if (g_unlink(path) < 0) return errno == ENOENT || config_errno(error, "Cannot remove Geezer account");
    g_autofree gchar *directory = g_path_get_dirname(path);
    return sync_directory(directory, CHANGE_ACCOUNT, error);
}

gboolean geezer_preference_is_account(GeezerPreference key)
{
    return key == GEEZER_PREF_QUALITY || key == GEEZER_PREF_SEND_LISTENING_HISTORY || key == GEEZER_PREF_SHOW_LYRICS;
}

gboolean geezer_config_save_preference(const gchar *id, GeezerPreference key, guint value,
                                       const GeezerEqualiser *eq, GError **error)
{
    if (geezer_preference_is_account(key)) {
        g_autofree gchar *path = geezer_profile_path(id, error);
        g_autoptr(GKeyFile) file = g_key_file_new();
        if (!path || !read_key(path, file, FALSE, error) || !load_account(file, NULL, error)) return FALSE;
        if (key == GEEZER_PREF_QUALITY) {
            const gchar *quality = geezer_quality_name(value);
            if (!quality) return invalid_value(error, "Unknown streaming quality");
            g_key_file_set_string(file, "playback", "quality", quality);
        } else {
            if (value > TRUE) return invalid_value(error, "Privacy preference must be false or true");
            const gchar *name = key == GEEZER_PREF_SHOW_LYRICS ? "show-lyrics" : "send-listening-history";
            g_key_file_set_boolean(file, "privacy", name, value);
        }
        return write_key(path, file, RENAME_EXCHANGE, SAVE_SETTINGS, error);
    }

    GeezerConfig config = {0};
    if (!geezer_config_load(&config, error)) return FALSE;
    gboolean ok = TRUE;
    switch (key) {
    case GEEZER_PREF_EQUALISER:
        if (!eq) ok = invalid_value(error, "Missing equaliser settings");
        else geezer_equaliser_assign(&config.equaliser, eq);
        break;
    case GEEZER_PREF_STYLE: config.color_style = value; break;
    case GEEZER_PREF_ACCENT: config.accent_color = value; break;
    case GEEZER_PREF_NORMALISE_VOLUME:
    case GEEZER_PREF_QUEUE_CONTINUATION:
    case GEEZER_PREF_QUIT_ON_CLOSE:
        if (value > TRUE) ok = invalid_value(error, "Preference must be false or true");
        else if (key == GEEZER_PREF_NORMALISE_VOLUME) config.normalise_volume = value;
        else if (key == GEEZER_PREF_QUEUE_CONTINUATION) config.queue_continuation = value;
        else config.quit_on_close = value;
        break;
    default: ok = invalid_value(error, "Unknown Geezer preference");
    }
    if (ok) ok = geezer_config_save(&config, error);
    geezer_config_clear(&config);
    return ok;
}
