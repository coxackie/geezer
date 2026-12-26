#define _GNU_SOURCE
#include "session.h"

#include "json.h"
#include "model.h"
#include "navigation.h"
#include <glib/gstdio.h>
#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define WINDOW_FILE "window"
#define WINDOW_MAX_BYTES 4096u

static gboolean invalid(GError **error, const gchar *message)
{
    g_set_error_literal(error, G_FILE_ERROR, G_FILE_ERROR_INVAL, message);
    return FALSE;
}

static gboolean io_error(GError **error, const gchar *operation)
{
    int code = errno;
    g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(code),
                "%s: %s", operation, g_strerror(code));
    return FALSE;
}

static gboolean decimal_id(const gchar *s)
{
    gsize n = strnlen(s, 33);
    return n && n <= 32 && strspn(s, "0123456789") == n && strspn(s, "0") != n;
}

static gboolean bounded_text(const gchar *s, gsize limit)
{
    if (!s) return FALSE;
    gsize n = strnlen(s, limit + 1);
    return n <= limit && g_utf8_validate(s, n, NULL);
}

static gboolean entity_path(const gchar *path, const gchar *prefix)
{
    return g_str_has_prefix(path, prefix) && decimal_id(path + strlen(prefix));
}

static gboolean artist_path(const gchar *s) { return entity_path(s, "/artist/"); }
static gboolean album_path(const gchar *s) { return entity_path(s, "/album/"); }

static gboolean source_path(const gchar *s)
{
    if (geezer_flow_path_valid(s) || geezer_smart_path_valid(s) || !strcmp(s, "/loved") || !strcmp(s, "/recents") ||
        geezer_track_mix_path_valid(s) || entity_path(s, "/track/") || entity_path(s, "/playlist/") ||
        entity_path(s, "/radio/") || album_path(s) || artist_path(s)) return TRUE;
    if (g_str_has_prefix(s, "/artist/")) {
        const gchar *end = strchr(s + 8, '/');
        if (end && (!strcmp(end, "/top") || !strcmp(end, "/radio"))) {
            g_autofree gchar *base = g_strndup(s, end - s);
            return artist_path(base);
        }
    }
    if (g_str_has_prefix(s, "/search/track?q=")) {
        g_autofree gchar *query = NULL;
        return geezer_search_parse_route(s, &query, NULL) && *query;
    }
    return FALSE;
}

/* The same allowlist owns, reads, validates and writes the optional strings.
 * In particular there is no generic track serialization or extension bag. */
static const struct {
    const gchar *key;
    gsize offset;
    gboolean (*valid)(const gchar *);
} strings[] = {
#define FIELD(name, check) { #name, G_STRUCT_OFFSET(GeezerSessionItem, name), check }
    FIELD(title, NULL), FIELD(artist, NULL), FIELD(album, NULL), FIELD(source_title, NULL),
    FIELD(source_path, source_path), FIELD(artist_path, artist_path), FIELD(album_path, album_path),
    FIELD(cover_id, geezer_image_id_valid)
#undef FIELD
};

/* Root + up to ten members; per item count its object, four numbers, one
 * playback selector and every optional string. See safe_json(). */
#define TREE_LIMIT (11u + (6u + G_N_ELEMENTS(strings)) * GEEZER_SESSION_MAX_ITEMS)

/* The result borrows v or the caller-owned trimmed copy. A slash at the end
 * of a search query is query text, not a catalogue path separator. */
static const gchar *optional_field(guint j, const gchar *v, gchar **trimmed)
{
    if (!bounded_text(v, GEEZER_SESSION_MAX_TEXT)) return NULL;
    if (strings[j].valid == source_path && g_str_has_suffix(v, "/") && !strchr(v, '?')) {
        *trimmed = g_strndup(v, strlen(v) - 1);
        v = *trimmed;
    }
    return !strings[j].valid || strings[j].valid(v) ? v : NULL;
}

static void item_free(gpointer data)
{
    GeezerSessionItem *item = data;
    if (!item) return;
    g_free(item->id);
    for (guint i = 0; i < G_N_ELEMENTS(strings); ++i)
        g_free(G_STRUCT_MEMBER(gchar *, item, strings[i].offset));
    g_free(item);
}

GeezerSession *geezer_session_new(void)
{
    GeezerSession *s = g_new0(GeezerSession, 1);
    s->items = g_ptr_array_new_with_free_func(item_free);
    s->cursor = G_MAXUINT;

    return s;
}

void geezer_session_free(GeezerSession *s)
{
    if (!s) return;
    g_ptr_array_unref(s->items);
    g_free(s->account_id);
    g_free(s->flow_path);
    g_free(s);
}

static int compare_serial(const void *a, const void *b)
{
    guint64 x = *(const guint64 *)a, y = *(const guint64 *)b;
    return (x > y) - (x < y);
}

gboolean geezer_session_valid(const GeezerSession *s)
{
    if (!s || !s->items || s->items->len > GEEZER_SESSION_MAX_ITEMS || s->position_us < 0 ||
        (s->cursor != G_MAXUINT && s->cursor >= s->items->len) ||
        (s->resumable ? s->cursor == G_MAXUINT : s->position_us != 0) ||
        (s->flow_path && (!s->flow || !geezer_flow_path_valid(s->flow_path))) ||
        s->repeat > 2 || !geezer_canonical_id_valid(s->account_id))
        return FALSE;

    /* Sorting avoids hash collision chains from untrusted 64-bit serials. */
    g_autofree guint64 *serials = g_new(guint64, s->items->len);
    for (guint i = 0; i < s->items->len; ++i) {
        GeezerSessionItem *item = g_ptr_array_index(s->items, i);
        if (!item || !item->serial || item->duration_us < 0 ||
            !item->id || !decimal_id(item->id)) return FALSE;
        serials[i] = item->serial;
    }
    if (s->items->len > 1) qsort(serials, s->items->len, sizeof *serials, compare_serial);
    for (guint i = 1; i < s->items->len; ++i)
        if (serials[i] == serials[i - 1]) return FALSE;
    return TRUE;
}

/* cJSON represents numbers as doubles. Decimal strings keep all 64 bits of
 * occurrence identity and microsecond counts, independent of the reader. */
static gboolean put_u64(cJSON *obj, const gchar *key, guint64 n)
{
    gchar buf[32];
    g_snprintf(buf, sizeof buf, "%" G_GUINT64_FORMAT, n);
    return cJSON_AddStringToObject(obj, key, buf) != NULL;
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(cJSON, cJSON_Delete)

static gchar *encode(const GeezerSession *s, GError **error)
{
    if (!geezer_session_valid(s)) {
        invalid(error, s && s->items && s->items->len > GEEZER_SESSION_MAX_ITEMS ?
                "Playback session exceeds 100,000 queue items" : "Invalid playback session");
        return NULL;
    }
    /* Encode one bounded item at a time. Enforce the budget on escaped bytes,
     * without constructing a second queue-sized tree or printing oversized JSON. */
    g_autoptr(GString) out = g_string_new("{\"version\":1");
    g_string_append_printf(out, ",\"account_id\":\"%s\",\"cursor\":", s->account_id);
    if (s->cursor == G_MAXUINT) g_string_append(out, "null");
    else g_string_append_printf(out, "%u", s->cursor);
    g_string_append_printf(out, ",\"position_us\":\"%" G_GINT64_FORMAT "\",\"resumable\":%s,"
        "\"shuffle\":%s,\"flow\":%s", s->position_us,
        s->resumable ? "true" : "false", s->shuffle ? "true" : "false", s->flow ? "true" : "false");
    /* Valid Flow paths contain no characters that require JSON escaping. */
    if (s->flow_path) g_string_append_printf(out, ",\"flow_path\":\"%s\"", s->flow_path);
    g_string_append_printf(out, ",\"repeat\":%u,\"items\":[", s->repeat);
    for (guint i = 0; i < s->items->len; ++i) {
        GeezerSessionItem *item = g_ptr_array_index(s->items, i);
        g_autoptr(cJSON) obj = cJSON_CreateObject();
        if (!obj || !cJSON_AddStringToObject(obj, "id", item->id) ||
            !put_u64(obj, "serial", item->serial) || !put_u64(obj, "duration_us", item->duration_us) ||
            !cJSON_AddNumberToObject(obj, "source_position", item->source_position) ||
            !cJSON_AddNumberToObject(obj, "source_occurrence", item->source_occurrence)) goto failed;
        for (guint j = 0; j < G_N_ELEMENTS(strings); ++j) {
            g_autofree gchar *trimmed = NULL;
            const gchar *v = optional_field(j, G_STRUCT_MEMBER(gchar *, item, strings[j].offset), &trimmed);
            if (v && !cJSON_AddStringToObject(obj, strings[j].key, v)) goto failed;
        }
        gchar *record = geezer_json_print(obj);
        if (!record) goto failed;
        gsize n = strlen(record);
        gboolean fits = out->len + (i != 0) + n + 2 <= GEEZER_SESSION_MAX_BYTES;
        if (fits) {
            if (i) g_string_append_c(out, ',');
            g_string_append_len(out, record, n);
        }
        cJSON_free(record);
        if (!fits) {
            invalid(error, "Playback session exceeds 32 MiB");
            return NULL;
        }
    }
    g_string_append(out, "]}");
    return g_string_free(g_steal_pointer(&out), FALSE);
failed:
    invalid(error, "Cannot encode playback session");
    return NULL;
}

/* Preflight before allocating the JSON tree: bound recursion and node count
 * even for ignored extensions. cJSON uses C strings and tolerates some non-JSON
 * input: reject hidden NUL suffixes, malformed hex escapes and raw controls. */
static gboolean safe_json(const gchar *p, gsize length)
{
    if (!g_utf8_validate(p, length, NULL)) return FALSE; /* includes embedded NUL */
    /* A tree has a root, one first-child slot per container and one further
     * child per comma. Counting empty containers' unused slot is conservative. */
    guint depth = 0, slots = 1;
    gboolean quoted = FALSE;
    for (; *p; ++p) {
        if (*p == '"') quoted = !quoted;
        else if (quoted && *p == '\\') {
            if (!*++p) return FALSE;
            if (*p == 'u') {
                for (guint i = 0; i < 4; ++i) if (!g_ascii_isxdigit(*++p)) return FALSE;
                if (!memcmp(p - 3, "0000", 4)) return FALSE;
            }
        } else if ((guchar)*p < 0x20 && (quoted || !strchr("\t\r\n", *p))) return FALSE;
        else if (!quoted) {
            if ((*p == '{' || *p == '[') && ++depth > 16) return FALSE;
            if (*p == '}' || *p == ']') {
                if (!depth) return FALSE;
                --depth;
            }
            if ((*p == ',' || *p == '[' || *p == '{') && ++slots > TREE_LIMIT) return FALSE;
            if (*p == '-' || g_ascii_isdigit(*p)) {
                /* Leave parsing to cJSON; its strtod also accepts 01, -.1 and 1. */
                gsize n = strspn(p, "0123456789eE.+-");
                const gchar *integer = p + (*p == '-');
                const gchar *dot = memchr(p, '.', n);
                if (n > 64 || !g_ascii_isdigit(*integer) || (*integer == '0' && g_ascii_isdigit(integer[1])) ||
                    (dot && !g_ascii_isdigit(dot[1]))) return FALSE;
                p += n - 1;
            }
        }
    }
    return !quoted && !depth;
}

static gboolean distinct_members(const cJSON *obj)
{
    if (!cJSON_IsObject(obj)) return FALSE;
    guint members = 0;
    for (const cJSON *p = obj->child; p; p = p->next) {
        if (++members > 64) return FALSE;
        for (const cJSON *q = obj->child; q != p; q = q->next)
            if (!strcmp(p->string, q->string)) return FALSE;
    }
    return TRUE;
}

static const cJSON *field(const cJSON *obj, const gchar *key)
{
    return cJSON_GetObjectItemCaseSensitive(obj, key);
}

static gboolean get_string(const cJSON *node, gsize limit, gchar **out)
{
    if (!cJSON_IsString(node) || strnlen(node->valuestring, limit + 1) > limit) return FALSE;
    *out = g_strdup(node->valuestring);
    return TRUE;
}

static gboolean get_uint(const cJSON *node, guint *out)
{
    if (!cJSON_IsNumber(node) || !(node->valuedouble >= 0 && node->valuedouble <= G_MAXUINT)) return FALSE;
    *out = (guint)node->valuedouble;
    return *out == node->valuedouble;
}

static gboolean get_u64(const cJSON *node, guint64 max, guint64 *out)
{
    return cJSON_IsString(node) && strnlen(node->valuestring, 21) <= 20 &&
           g_ascii_string_to_unsigned(node->valuestring, 10, 0, max, out, NULL);
}

static cJSON *parse_document(const gchar *json, gsize length)
{
    if (!safe_json(json, length)) return NULL;
    /* cJSON calls strtod. JSON always uses '.', including on desktops
     * with a decimal comma. Never change the locale of another worker. */
    locale_t numeric = newlocale(LC_NUMERIC_MASK, "C", (locale_t)0);
    if (!numeric) return NULL;
    locale_t previous = uselocale(numeric);
    cJSON *root = NULL;
    if (previous) {
        root = geezer_json_parse_document(json, length + 1);
        uselocale(previous);
    }
    freelocale(numeric);
    return root;
}

static GeezerSession *decode(cJSON *root, const gchar *id, GError **error)
{
    GeezerSession *s = geezer_session_new();
    cJSON *items = cJSON_GetObjectItemCaseSensitive(root, "items");
    const cJSON *cursor = field(root, "cursor"), *resumable = field(root, "resumable");
    const cJSON *shuffle = field(root, "shuffle"), *flow = field(root, "flow");
    const cJSON *flow_path = field(root, "flow_path");
    guint64 us;
    if (!cJSON_IsArray(items) || !get_string(field(root, "account_id"), 32, &s->account_id) ||
        g_strcmp0(s->account_id, id) ||
        (!cJSON_IsNull(cursor) && (!get_uint(cursor, &s->cursor) || s->cursor == G_MAXUINT)) ||
        !get_u64(field(root, "position_us"), G_MAXINT64, &us) ||
        !get_uint(field(root, "repeat"), &s->repeat) ||
        (flow_path && !get_string(flow_path, GEEZER_SESSION_MAX_TEXT, &s->flow_path)) ||
        !cJSON_IsBool(resumable) || !cJSON_IsBool(shuffle) || !cJSON_IsBool(flow)) goto bad;
    s->position_us = (gint64)us;
    s->resumable = cJSON_IsTrue(resumable);

    s->shuffle = cJSON_IsTrue(shuffle);
    s->flow = cJSON_IsTrue(flow);

    /* Release each parsed record as ownership passes to the session instead
     * of retaining both complete representations until the last occurrence. */
    while (items->child) {
        g_autoptr(cJSON) obj = cJSON_DetachItemViaPointer(items, items->child);
        if (s->items->len == GEEZER_SESSION_MAX_ITEMS || !distinct_members(obj)) goto bad;
        GeezerSessionItem *item = g_new0(GeezerSessionItem, 1);
        g_ptr_array_add(s->items, item);
        if (!get_string(field(obj, "id"), 32, &item->id) ||
            !get_u64(field(obj, "serial"), G_MAXUINT64, &item->serial) ||
            !get_u64(field(obj, "duration_us"), G_MAXINT64, &us) ||
            !get_uint(field(obj, "source_position"), &item->source_position) ||
            !get_uint(field(obj, "source_occurrence"), &item->source_occurrence)) goto bad;
        item->duration_us = (gint64)us;
        for (guint j = 0; j < G_N_ELEMENTS(strings); ++j) {
            const cJSON *node = field(obj, strings[j].key);
            if (node && !cJSON_IsNull(node) && !cJSON_IsString(node)) goto bad;
            g_autofree gchar *trimmed = NULL;
            G_STRUCT_MEMBER(gchar *, item, strings[j].offset) =
                g_strdup(optional_field(j, cJSON_GetStringValue(node), &trimmed));
        }
    }
    if (geezer_session_valid(s)) return s;
bad:
    geezer_session_free(s);
    invalid(error, "Invalid playback session data");
    return NULL;
}

/* The user's base directory may itself be relocated. Pin the application
 * directory, never follow a link at either managed name, and never write in
 * an application directory that other users can modify. Without create, a
 * missing directory succeeds with *out == -1, even when errors are ignored. */
static gboolean open_directory(gboolean create, int *out, GError **error)
{
    const gchar *base = g_getenv("XDG_STATE_HOME");
    g_autofree gchar *dir = NULL;
    if (base && g_path_is_absolute(base)) dir = g_build_filename(base, "geezer", NULL);
    else {
        const gchar *home = g_getenv("HOME");
        if (!home || !g_path_is_absolute(home))
            return invalid(error, "Playback state requires an absolute XDG_STATE_HOME or HOME");
        dir = g_build_filename(home, ".local", "state", "geezer", NULL);
    }
    if (create && g_mkdir_with_parents(dir, 0700) < 0)
        return io_error(error, "Cannot create playback state directory");
    *out = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (*out < 0)
        return (!create && errno == ENOENT) || io_error(error, "Cannot open playback state directory");
    struct stat st;
    if (fstat(*out, &st) < 0) io_error(error, "Cannot inspect playback state directory");
    else if (st.st_uid == geteuid() && !(st.st_mode & 0022)) return TRUE;
    else invalid(error, "Unsafe playback state directory");
    g_clear_fd(out, NULL);
    return FALSE;
}

static gboolean regular_owned(const struct stat *st)
{
    /* An open reader can legitimately have zero links after an atomic save. */
    return S_ISREG(st->st_mode) && st->st_uid == geteuid() && st->st_nlink <= 1;
}

static gboolean read_document(int fd, gsize limit, cJSON **out, GError **error)
{
    struct stat st;
    if (fstat(fd, &st) < 0) return io_error(error, "Cannot inspect state file");
    if (!regular_owned(&st) || st.st_size <= 0 || (guint64)st.st_size > limit)
        return invalid(error, "Unsafe, empty or oversized state file");
    gsize size = (gsize)st.st_size, used = 0;
    g_autofree gchar *data = g_malloc(size + 1);
    while (used <= size) {
        ssize_t n = read(fd, data + used, size + 1 - used);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return io_error(error, "Cannot read state file");
        if (!n) break;
        used += (gsize)n;
    }
    if (used != size) return invalid(error, "State file changed while reading");
    data[used] = '\0';
    g_autoptr(cJSON) root = parse_document(data, used);
    guint version;
    if (!distinct_members(root)) return invalid(error, "Invalid state document");
    if (!get_uint(field(root, "version"), &version) || version != 1)
        return invalid(error, "Missing or unsupported state version");
    *out = g_steal_pointer(&root);
    return TRUE;
}

/* Missing is success with no document. Only the writers create directories. */
static gboolean read_state(const gchar *name, gsize limit, cJSON **out, GError **error)
{
    *out = NULL;
    int dir;
    if (!open_directory(FALSE, &dir, error)) return FALSE;
    if (dir < 0) return TRUE;
    int fd = openat(dir, name, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    gboolean ok = fd >= 0 || errno == ENOENT || io_error(error, "Cannot open state file");
    close(dir);
    if (fd < 0) return ok;
    ok = read_document(fd, limit, out, error);
    close(fd);
    return ok;
}

static gboolean publish(int dir, const gchar *name, const gchar *json, guint flags, GError **error)
{
    g_autofree gchar *uuid = g_uuid_string_random();
    g_autofree gchar *tmp = g_strconcat(".state-", uuid, NULL);
    int fd = openat(dir, tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return io_error(error, "Cannot create temporary state file");
    gboolean ok = fchmod(fd, 0600) == 0 || io_error(error, "Cannot set state file permissions");
    for (gsize left = strlen(json); ok && left; ) {
        ssize_t n = write(fd, json, left);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { ok = io_error(error, "Cannot write state file"); break; }
        left -= (gsize)n;
        json += n;
    }
    if (ok && fsync(fd) < 0) ok = io_error(error, "Cannot sync state file");
    if (close(fd) < 0 && ok) ok = io_error(error, "Cannot close state file");
    if (ok && renameat2(dir, tmp, dir, name, flags) < 0) {
        if (flags == RENAME_NOREPLACE && errno == EEXIST)
            return unlinkat(dir, tmp, 0) == 0 || io_error(error, "Cannot discard temporary state file");
        ok = io_error(error, "Cannot replace state file");
    }
    if (!ok) unlinkat(dir, tmp, 0);
    return ok;
}

/* Inspect the entry, not its contents: even a corrupt queue must be removable
 * without following a link or opening a FIFO. */
static gboolean open_for_update(const gchar *name, gboolean create, int *dir, GError **error)
{
    if (!open_directory(create, dir, error)) return FALSE;
    if (*dir < 0) return TRUE;
    struct stat st;
    if (fstatat(*dir, name, &st, AT_SYMLINK_NOFOLLOW) == 0)
        return regular_owned(&st) || invalid(error, "Refusing to modify unsafe state file");
    if (errno != ENOENT) return io_error(error, "Cannot inspect state file");
    if (!create) g_clear_fd(dir, NULL);
    return TRUE;
}

static gboolean update_state(const gchar *name, const gchar *json, guint flags, GError **error)
{
    g_autofd int dir = -1;
    if (!open_for_update(name, TRUE, &dir, error) || !publish(dir, name, json, flags, error)) return FALSE;
    return fsync(dir) == 0 || io_error(error, "Cannot sync state directory");
}

static gchar *session_filename(const gchar *id, GError **error)
{
    if (!geezer_canonical_id_valid(id)) {
        invalid(error, "Invalid playback account ID");
        return NULL;
    }
    return g_strconcat(id, ".json", NULL);
}

GeezerSession *geezer_session_load(const gchar *id, gboolean empty_if_missing, GError **error)
{
    g_autofree gchar *name = session_filename(id, error);
    g_autoptr(cJSON) root = NULL;
    if (!name || !read_state(name, GEEZER_SESSION_MAX_BYTES, &root, error)) return NULL;
    if (root) return decode(root, id, error);
    if (!empty_if_missing) return NULL;
    GeezerSession *session = geezer_session_new();
    session->account_id = g_strdup(id);
    return session;
}

static gboolean write_session(const GeezerSession *s, guint flags, GError **error)
{
    g_autofree gchar *json = encode(s, error);
    if (!json) return FALSE;
    g_autofree gchar *name = session_filename(s->account_id, error);
    return name && update_state(name, json, flags, error);
}

gboolean geezer_session_save(const GeezerSession *s, GError **error)
{ return write_session(s, 0, error); }

gboolean geezer_session_save_if_absent(const GeezerSession *s, GError **error)
{ return write_session(s, RENAME_NOREPLACE, error); }

gboolean geezer_session_remove(const gchar *id, gboolean (*remove_profile)(const gchar *, GError **),
                               GeezerSessionRollback *rollback, GError **error)
{
    if (rollback) *rollback = GEEZER_SESSION_UNCHANGED;
    g_autofree gchar *name = session_filename(id, error);
    g_autofd int dir = -1;
    if (!name || !open_for_update(name, FALSE, &dir, error)) return FALSE;
    if (dir < 0) {
        if (rollback) *rollback = GEEZER_SESSION_ABSENT;
        return remove_profile(id, error);
    }

    g_autofree gchar *uuid = g_uuid_string_random();
    g_autofree gchar *staged = g_strconcat(".", name, "-", uuid, NULL);
    if (renameat2(dir, name, dir, staged, RENAME_NOREPLACE) < 0)
        return io_error(error, "Cannot stage playback queue removal");
    gboolean ok = fsync(dir) == 0 || io_error(error, "Cannot sync state directory");
    if (ok) ok = remove_profile(id, error);

    /* Never overwrite a newer save on rollback. After profile removal,
     * cleanup failure cannot bring the listener back. */
    if (!ok && renameat2(dir, staged, dir, name, RENAME_NOREPLACE) < 0) {
        if (rollback) *rollback = GEEZER_SESSION_ROLLBACK_FAILED;
        g_prefix_error(error, "Could not restore the saved queue: %s. ", g_strerror(errno));
    }
    if (ok && unlinkat(dir, staged, 0) < 0)
        g_message("Could not discard removed playback queue: %s", g_strerror(errno));
    if (fsync(dir) < 0) g_message("Could not sync playback state directory: %s", g_strerror(errno));
    return ok;
}

static gdouble width_or_default(gdouble width)
{
    return width > 0 && width <= G_MAXINT ? width : 0;
}

static gboolean valid_volume(gdouble volume)
{
    return volume >= 0 && volume <= 1;
}

gboolean geezer_window_load(GeezerSessionLayout *layout, GError **error)
{
    if (!layout) return invalid(error, "Missing window layout");
    *layout = (GeezerSessionLayout){ .volume = 1.0 };
    g_autoptr(cJSON) root = NULL;
    if (!read_state(WINDOW_FILE, WINDOW_MAX_BYTES, &root, error)) return FALSE;
    if (!root) return TRUE;
    gdouble volume = cJSON_GetNumberValue(field(root, "volume"));
    if (!valid_volume(volume)) return invalid(error, "Invalid master volume");
    layout->navigation_width = width_or_default(cJSON_GetNumberValue(field(root, "navigation_width")));
    layout->queue_width = width_or_default(cJSON_GetNumberValue(field(root, "queue_width")));
    layout->queue_open = cJSON_IsTrue(field(root, "queue_open"));
    layout->volume = volume;
    layout->background_notice_sent = cJSON_IsTrue(field(root, "background_notice_sent"));
    return TRUE;
}

gboolean geezer_window_save(const GeezerSessionLayout *layout, GError **error)
{
    if (!layout || !valid_volume(layout->volume)) return invalid(error, "Invalid window state");
    gchar nav[G_ASCII_DTOSTR_BUF_SIZE], queue[G_ASCII_DTOSTR_BUF_SIZE], volume[G_ASCII_DTOSTR_BUF_SIZE];
    g_autofree gchar *json = g_strdup_printf("{\"version\":1,\"navigation_width\":%s,\"queue_width\":%s,"
        "\"queue_open\":%s,\"volume\":%s,\"background_notice_sent\":%s}",
        g_ascii_dtostr(nav, sizeof nav, width_or_default(layout->navigation_width)),
        g_ascii_dtostr(queue, sizeof queue, width_or_default(layout->queue_width)),
        layout->queue_open ? "true" : "false", g_ascii_dtostr(volume, sizeof volume, layout->volume),
        layout->background_notice_sent ? "true" : "false");
    return update_state(WINDOW_FILE, json, 0, error);
}
