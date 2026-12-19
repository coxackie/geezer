#define _POSIX_C_SOURCE 200809L
#include "artwork_store.h"
#include "artwork_limits.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#define HEADER_SIZE 96u
#define MAX_RECORD (GEEZER_ARTWORK_MAX_ENCODED_BYTES + HEADER_SIZE)
#define DEFAULT_BYTES (128u * 1024u * 1024u)
#define DEFAULT_ENTRIES 4096u
#define TARGET_BYTES (96u * 1024u * 1024u)
#define TARGET_ENTRIES 3072u
#define UNUSED_SECONDS (30 * 24 * 60 * 60)
#define TOUCH_SECONDS (60 * 60)
#define CANDIDATES 256u
#define CLEANUP_PASSES 16u
#define NAME_LENGTH 68u

/* Workers share this store, but each filesystem transaction holds the mutex.
 * The directory lock coordinates overlapping store instances or processes.
 * Accounting may overestimate after a replacement; it must never undercount
 * live records and let concurrent writes exceed the configured budget. */
struct _GeezerArtworkStore {
    gchar *directory;
    gchar *owner;
    GMutex mutex;
    int directory_fd;
    int lock_fd;
    struct stat directory_stamp;
    gboolean have_stamp;
    gboolean inventoried;
    guint64 bytes, entries;
    gint64 maintained_at;
    guint64 max_bytes, target_bytes;
    guint max_entries, target_entries;
#ifdef GEEZER_TESTING
    gboolean fail_next_write;
#endif
};

typedef struct {
    gchar name[NAME_LENGTH + 1];
    struct stat stat;
} Candidate;

static gboolean cancelled(GCancellable *cancel)
{
    return cancel && g_cancellable_is_cancelled(cancel);
}

static gboolean record_name(const gchar *name)
{
    if (strlen(name) != NAME_LENGTH || strcmp(name + 64, ".art")) return FALSE;
    for (guint i = 0; i < 64; ++i)
        if (!g_ascii_isdigit(name[i]) && (name[i] < 'a' || name[i] > 'f')) return FALSE;
    return TRUE;
}

static gboolean temporary_name(const gchar *name)
{
    if (!g_str_has_prefix(name, ".tmp-") || strlen(name) != 41) return FALSE;
    return g_uuid_string_is_valid(name + 5);
}

static gchar *key_name(const gchar *uri, guint8 digest[32])
{
    if (!uri || !*uri || strlen(uri) > 4096) return NULL;
    static const guint8 domain[] = "geezer-artwork-record-v1";
    GChecksum *checksum = g_checksum_new(G_CHECKSUM_SHA256);
    g_checksum_update(checksum, domain, sizeof domain);
    g_checksum_update(checksum, (const guint8 *)uri, strlen(uri));
    gchar *name = g_strconcat(g_checksum_get_string(checksum), ".art", NULL);
    if (digest) {
        gsize length = 32;
        g_checksum_get_digest(checksum, digest, &length);
    }
    g_checksum_free(checksum);
    return name;
}

/* Walk without following a symlink at any component. Newly created parent
 * directories are private; existing user directories retain their modes. */
static gboolean open_directory(GeezerArtworkStore *store, GCancellable *cancel)
{
    if (store->directory_fd >= 0) return !cancelled(cancel);
    if (!store->directory || cancelled(cancel)) return FALSE;
    int fd = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return FALSE;
    gchar **parts = g_strsplit(store->directory, "/", -1);
    gboolean okay = TRUE;
    for (guint i = 0; parts[i]; ++i) {
        if (!*parts[i] || !strcmp(parts[i], ".")) continue;
        if (!strcmp(parts[i], "..") || cancelled(cancel)) { okay = FALSE; break; }
        int next = openat(fd, parts[i], O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (next < 0 && errno == ENOENT) {
            if (mkdirat(fd, parts[i], 0700) && errno != EEXIST) { okay = FALSE; break; }
            next = openat(fd, parts[i], O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        }
        if (next < 0) { okay = FALSE; break; }
        close(fd);
        fd = next;
    }
    g_strfreev(parts);
    struct stat st;
    if (okay && (fstat(fd, &st) || !S_ISDIR(st.st_mode) || st.st_uid != geteuid())) okay = FALSE;
    if (okay && (st.st_mode & 077) && fchmod(fd, 0700)) okay = FALSE;
    if (okay && !cancelled(cancel)) store->directory_fd = fd;
    else { close(fd); okay = FALSE; }
    return okay;
}

/* One application normally owns the directory, but a new artwork object or
 * another process may overlap it. A nonblocking advisory lock keeps their
 * publication/accounting transactions separate without a shutdown wait. */
static gboolean lock_directory(GeezerArtworkStore *store, GCancellable *cancel)
{
    if (!open_directory(store, cancel)) return FALSE;
    if (store->lock_fd < 0) {
        int fd = openat(store->directory_fd, ".lock",
            O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600);
        if (fd < 0) return FALSE;
        struct stat st;
        if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1 ||
            st.st_uid != geteuid() || ((st.st_mode & 077) && fchmod(fd, 0600))) {
            close(fd); return FALSE;
        }
        store->lock_fd = fd;
    }
    if (cancelled(cancel) || flock(store->lock_fd, LOCK_EX | LOCK_NB)) return FALSE;
    gchar owner[36];
    ssize_t got;
    do { got = pread(store->lock_fd, owner, sizeof owner, 0); } while (got < 0 && errno == EINTR);
    if (got != sizeof owner || memcmp(owner, store->owner, sizeof owner)) {
        store->inventoried = FALSE;
        ssize_t written;
        do { written = pwrite(store->lock_fd, store->owner, sizeof owner, 0); }
        while (written < 0 && errno == EINTR);
        if (written != sizeof owner || ftruncate(store->lock_fd, sizeof owner)) {
            (void)flock(store->lock_fd, LOCK_UN);
            return FALSE;
        }
    }
    struct stat st;
    if (fstat(store->directory_fd, &st)) {
        (void)flock(store->lock_fd, LOCK_UN);
        return FALSE;
    }
    if (!store->have_stamp || st.st_mtim.tv_sec != store->directory_stamp.st_mtim.tv_sec ||
        st.st_mtim.tv_nsec != store->directory_stamp.st_mtim.tv_nsec ||
        st.st_ctim.tv_sec != store->directory_stamp.st_ctim.tv_sec ||
        st.st_ctim.tv_nsec != store->directory_stamp.st_ctim.tv_nsec)
        store->inventoried = FALSE;
    return TRUE;
}

static void unlock_directory(GeezerArtworkStore *store)
{
    store->have_stamp = !fstat(store->directory_fd, &store->directory_stamp);
    if (!store->have_stamp) store->inventoried = FALSE;
    (void)flock(store->lock_fd, LOCK_UN);
}

static gboolean same_file(const struct stat *a, const struct stat *b)
{
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino;
}

static gboolean remove_same(GeezerArtworkStore *store, const gchar *name,
                            const struct stat *expected)
{
    struct stat current;
    return !fstatat(store->directory_fd, name, &current, AT_SYMLINK_NOFOLLOW) &&
        S_ISREG(current.st_mode) && current.st_nlink == 1 &&
        same_file(&current, expected) && !unlinkat(store->directory_fd, name, 0);
}

static guint64 saturated_add(guint64 a, guint64 b)
{
    return b > G_MAXUINT64 - a ? G_MAXUINT64 : a + b;
}

static void keep_oldest(Candidate *candidates, guint *count,
                        const gchar *name, const struct stat *st)
{
    guint position = *count;
    if (position == CANDIDATES) {
        if (st->st_mtime >= candidates[position - 1].stat.st_mtime) return;
        --position;
    } else ++*count;
    while (position && st->st_mtime < candidates[position - 1].stat.st_mtime) {
        candidates[position] = candidates[position - 1];
        --position;
    }
    g_strlcpy(candidates[position].name, name, sizeof candidates[position].name);
    candidates[position].stat = *st;
}

/* Inventory is metadata-only and keeps just one bounded oldest-entry batch.
 * No directory-sized index survives this call. It also removes old abandoned
 * temporary files; newer ones count towards quotas until their next cleanup. */
static gboolean inventory(GeezerArtworkStore *store, gint64 now,
    Candidate *candidates, guint *candidate_count, GCancellable *cancel)
{
    *candidate_count = 0;
    int fd = openat(store->directory_fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) { store->inventoried = FALSE; return FALSE; }
    DIR *directory = fdopendir(fd);
    if (!directory) { close(fd); store->inventoried = FALSE; return FALSE; }
    guint64 bytes = 0, entries = 0;
    gboolean okay = TRUE;
    for (;;) {
        if (cancelled(cancel)) { okay = FALSE; break; }
        errno = 0;
        struct dirent *entry = readdir(directory);
        if (!entry) { if (errno) okay = FALSE; break; }
        gboolean record = record_name(entry->d_name);
        gboolean temporary = !record && temporary_name(entry->d_name);
        if (!record && !temporary) continue;
        struct stat st;
        if (fstatat(store->directory_fd, entry->d_name, &st, AT_SYMLINK_NOFOLLOW)) {
            if (errno == ENOENT) continue;
            okay = FALSE; break;
        }
        if (!S_ISREG(st.st_mode)) continue;
        gboolean old = st.st_mtime <= now &&
            (guint64)now - (guint64)st.st_mtime >= (temporary ? TOUCH_SECONDS : UNUSED_SECONDS);
        gboolean invalid_size = record && (st.st_size < HEADER_SIZE || st.st_size > MAX_RECORD);
        if ((old || invalid_size) && remove_same(store, entry->d_name, &st)) continue;
        bytes = saturated_add(bytes, (guint64)MAX((off_t)0, st.st_size));
        entries = saturated_add(entries, 1);
        if (record && st.st_nlink == 1)
            keep_oldest(candidates, candidate_count, entry->d_name, &st);
    }
    closedir(directory);
    store->inventoried = okay;
    if (okay) {
        store->bytes = bytes;
        store->entries = entries;
        store->maintained_at = now;
    }
    return okay;
}

static gboolean capacity(GeezerArtworkStore *store, guint64 needed)
{
    return needed <= store->max_bytes && store->bytes <= store->max_bytes - needed &&
           store->entries < store->max_entries;
}

static gboolean maintain(GeezerArtworkStore *store, gint64 now,
                         guint64 needed, GCancellable *cancel)
{
    gboolean due = !store->inventoried || now < store->maintained_at ||
        now - store->maintained_at >= TOUCH_SECONDS;
    gboolean pressure = needed && !capacity(store, needed);
    if (!due && !pressure) return TRUE;
    Candidate *candidates = g_new0(Candidate, CANDIDATES);
    gboolean okay = FALSE;
    for (guint pass = 0; pass < CLEANUP_PASSES; ++pass) {
        guint count = 0;
        if (!inventory(store, now, candidates, &count, cancel)) break;
        pressure = pressure || store->bytes > store->max_bytes ||
            store->entries > store->max_entries || (needed && !capacity(store, needed));
        if (!pressure || (store->bytes <= store->target_bytes &&
            store->entries <= store->target_entries && (!needed || capacity(store, needed)))) {
            okay = TRUE; break;
        }
        gboolean removed = FALSE;
        for (guint i = 0; i < count && !cancelled(cancel); ++i) {
            if (store->bytes <= store->target_bytes && store->entries <= store->target_entries &&
                (!needed || capacity(store, needed))) break;
            if (remove_same(store, candidates[i].name, &candidates[i].stat)) {
                store->bytes -= MIN(store->bytes, (guint64)candidates[i].stat.st_size);
                if (store->entries) --store->entries;
                removed = TRUE;
            }
        }
        if (cancelled(cancel)) { store->inventoried = FALSE; break; }
        if (store->bytes <= store->target_bytes && store->entries <= store->target_entries &&
            (!needed || capacity(store, needed))) { okay = TRUE; break; }
        if (!removed) break;
    }
    g_free(candidates);
    return okay;
}

static void put32(guint8 *out, guint32 value)
{
    for (guint i = 0; i < 4; ++i) out[i] = (guint8)(value >> (24 - i * 8));
}

static void put64(guint8 *out, guint64 value)
{
    for (guint i = 0; i < 8; ++i) out[i] = (guint8)(value >> (56 - i * 8));
}

static guint32 get32(const guint8 *data)
{
    guint32 value = 0;
    for (guint i = 0; i < 4; ++i) value = (value << 8) | data[i];
    return value;
}

static guint64 get64(const guint8 *data)
{
    guint64 value = 0;
    for (guint i = 0; i < 8; ++i) value = (value << 8) | data[i];
    return value;
}

static void record_digest(const guint8 header[HEADER_SIZE], const guint8 *data,
                           gsize length, guint8 digest[32])
{
    GChecksum *checksum = g_checksum_new(G_CHECKSUM_SHA256);
    g_checksum_update(checksum, header, 64);
    g_checksum_update(checksum, data, length);
    gsize digest_length = 32;
    g_checksum_get_digest(checksum, digest, &digest_length);
    g_checksum_free(checksum);
}

static gboolean read_all(int fd, guint8 *data, gsize length, GCancellable *cancel)
{
    for (gsize offset = 0; offset < length;) {
        if (cancelled(cancel)) return FALSE;
        ssize_t got = read(fd, data + offset, MIN(length - offset, 32768u));
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return FALSE;
        offset += (gsize)got;
    }
    return !cancelled(cancel);
}

static gboolean write_all(int fd, const guint8 *data, gsize length, GCancellable *cancel)
{
    for (gsize offset = 0; offset < length;) {
        if (cancelled(cancel)) return FALSE;
        ssize_t done = write(fd, data + offset, MIN(length - offset, 32768u));
        if (done < 0 && errno == EINTR) continue;
        if (done <= 0) return FALSE;
        offset += (gsize)done;
    }
    return !cancelled(cancel);
}

static void touch(int fd, gint64 now)
{
    struct timespec times[2] = {{.tv_nsec = UTIME_OMIT}, {.tv_sec = (time_t)now}};
    (void)futimens(fd, times);
}

GeezerArtworkStore *geezer_artwork_store_new(const gchar *directory)
{
    GeezerArtworkStore *store = g_new0(GeezerArtworkStore, 1);
    if (directory && g_path_is_absolute(directory)) {
        store->directory = g_canonicalize_filename(directory, NULL);
        if (!strcmp(store->directory, "/")) g_clear_pointer(&store->directory, g_free);
    }
    store->directory_fd = -1;
    store->lock_fd = -1;
    store->owner = g_uuid_string_random();
    store->max_bytes = DEFAULT_BYTES;
    store->max_entries = DEFAULT_ENTRIES;
    store->target_bytes = TARGET_BYTES;
    store->target_entries = TARGET_ENTRIES;
    g_mutex_init(&store->mutex);
    return store;
}

void geezer_artwork_store_free(GeezerArtworkStore *store)
{
    if (!store) return;
    if (store->lock_fd >= 0) close(store->lock_fd);
    if (store->directory_fd >= 0) close(store->directory_fd);
    g_mutex_clear(&store->mutex);
    g_free(store->directory);
    g_free(store->owner);
    g_free(store);
}

GBytes *geezer_artwork_store_read(GeezerArtworkStore *store, const gchar *uri,
    gint64 now, gint64 *stored_at, gint64 *fresh_until, GCancellable *cancel)
{
    if (stored_at) *stored_at = 0;
    if (fresh_until) *fresh_until = 0;
    if (!store || now < 0 || cancelled(cancel)) return NULL;
    guint8 key[32];
    gchar *name = key_name(uri, key);
    if (!name) return NULL;
    GBytes *result = NULL;
    gboolean locked = FALSE;
    g_mutex_lock(&store->mutex);
    if (!lock_directory(store, cancel)) goto done;
    locked = TRUE;
    (void)maintain(store, now, 0, cancel);
    if (cancelled(cancel)) goto done;
    int fd = openat(store->directory_fd, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) goto done;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1) { close(fd); goto done; }
    guint8 header[HEADER_SIZE], digest[32], extra;
    guint8 *data = NULL;
    gboolean valid = st.st_size >= HEADER_SIZE && st.st_size <= MAX_RECORD &&
        read_all(fd, header, sizeof header, cancel);
    guint32 length = valid ? get32(header + 12) : 0;
    guint64 saved = valid ? get64(header + 16) : 0;
    guint64 fresh = valid ? get64(header + 24) : 0;
    valid = valid && !memcmp(header, "GZART01\0", 8) && get32(header + 8) == 1 &&
        length && length <= GEEZER_ARTWORK_MAX_ENCODED_BYTES &&
        st.st_size == (off_t)(HEADER_SIZE + length) &&
        !memcmp(header + 32, key, 32) && saved <= G_MAXINT64 && fresh <= G_MAXINT64 &&
        saved <= (guint64)now && fresh > (guint64)now && fresh > saved;
    if (valid) {
        data = g_malloc(length);
        valid = read_all(fd, data, length, cancel);
        if (valid) {
            ssize_t tail;
            do { tail = read(fd, &extra, 1); } while (tail < 0 && errno == EINTR && !cancelled(cancel));
            valid = tail == 0;
        }
        if (valid) {
            record_digest(header, data, length, digest);
            valid = !memcmp(digest, header + 64, sizeof digest);
        }
    }
    if (valid && !cancelled(cancel)) {
        if (st.st_mtime <= now && (guint64)now - (guint64)st.st_mtime >= TOUCH_SECONDS) touch(fd, now);
        if (stored_at) *stored_at = (gint64)saved;
        if (fresh_until) *fresh_until = (gint64)fresh;
        result = g_bytes_new_take(data, length);
        data = NULL;
    } else if (!cancelled(cancel)) {
        (void)remove_same(store, name, &st);
        /* A stale overestimate is safe; pressure or the hourly pass recounts. */
    }
    g_free(data);
    close(fd);
done:
    if (locked) unlock_directory(store);
    g_mutex_unlock(&store->mutex);
    g_free(name);
    return result;
}

gboolean geezer_artwork_store_write(GeezerArtworkStore *store, const gchar *uri,
    GBytes *bytes, gint64 stored_at, gint64 fresh_until, gint64 now,
    GCancellable *cancel)
{
    if (!store || !bytes || stored_at < 0 || now < stored_at || fresh_until <= now ||
        cancelled(cancel)) return FALSE;
    gsize length;
    const guint8 *data = g_bytes_get_data(bytes, &length);
    if (!length || length > GEEZER_ARTWORK_MAX_ENCODED_BYTES) return FALSE;
    guint8 header[HEADER_SIZE] = {0};
    gchar *name = key_name(uri, header + 32);
    if (!name) return FALSE;
    memcpy(header, "GZART01\0", 8);
    put32(header + 8, 1);
    put32(header + 12, (guint32)length);
    put64(header + 16, (guint64)stored_at);
    put64(header + 24, (guint64)fresh_until);
    record_digest(header, data, length, header + 64);
    gboolean success = FALSE;
    gboolean locked = FALSE;
    g_mutex_lock(&store->mutex);
    guint64 needed = length + HEADER_SIZE;
    if (needed > store->max_bytes) goto done;
    if (!lock_directory(store, cancel)) goto done;
    locked = TRUE;
    if (!maintain(store, now, needed, cancel) ||
        !store->inventoried || !capacity(store, needed) || cancelled(cancel)) goto done;
    struct stat existing;
    if (!fstatat(store->directory_fd, name, &existing, AT_SYMLINK_NOFOLLOW)) {
        if (!S_ISREG(existing.st_mode) || existing.st_nlink != 1) goto done;
    } else if (errno != ENOENT) goto done;
    gchar *uuid = g_uuid_string_random();
    gchar *temporary = g_strconcat(".tmp-", uuid, NULL);
    g_free(uuid);
    int fd = openat(store->directory_fd, temporary,
        O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd >= 0) {
        gboolean complete = write_all(fd, header, sizeof header, cancel);
#ifdef GEEZER_TESTING
        if (store->fail_next_write) {
            store->fail_next_write = FALSE;
            complete = FALSE;
        }
#endif
        if (complete) complete = write_all(fd, data, length, cancel);
        if (complete) touch(fd, now);
        if (close(fd)) complete = FALSE;
        if (complete && !cancelled(cancel) &&
            !renameat(store->directory_fd, temporary, store->directory_fd, name)) {
            /* Count replacements as new until recounting. This conservative
             * ledger cannot underestimate writes by the two admitted workers. */
            store->bytes = saturated_add(store->bytes, needed);
            store->entries = saturated_add(store->entries, 1);
            success = TRUE;
        }
        if (!success && unlinkat(store->directory_fd, temporary, 0) && errno != ENOENT)
            store->inventoried = FALSE;
    }
    g_free(temporary);
done:
    if (locked) unlock_directory(store);
    g_mutex_unlock(&store->mutex);
    g_free(name);
    return success;
}

void geezer_artwork_store_remove(GeezerArtworkStore *store, const gchar *uri,
    GCancellable *cancel)
{
    if (!store || cancelled(cancel)) return;
    gchar *name = key_name(uri, NULL);
    if (!name) return;
    g_mutex_lock(&store->mutex);
    if (lock_directory(store, cancel)) {
        struct stat st;
        if (!fstatat(store->directory_fd, name, &st, AT_SYMLINK_NOFOLLOW) && !cancelled(cancel))
            (void)remove_same(store, name, &st);
        unlock_directory(store);
    }
    g_mutex_unlock(&store->mutex);
    g_free(name);
}

#ifdef GEEZER_TESTING
void geezer_artwork_store_test_limits(GeezerArtworkStore *store,
    guint64 max_bytes, guint max_entries, guint64 target_bytes, guint target_entries)
{
    g_return_if_fail(store && !store->inventoried);
    g_return_if_fail(max_bytes > 0 && max_entries > 0);
    store->max_bytes = max_bytes;
    store->max_entries = max_entries;
    store->target_bytes = MIN(target_bytes, max_bytes);
    store->target_entries = MIN(target_entries, max_entries - 1);
}

gchar *geezer_artwork_store_test_name(const gchar *uri) { return key_name(uri, NULL); }
void geezer_artwork_store_test_fail_next_write(GeezerArtworkStore *store)
{
    store->fail_next_write = TRUE;
}
#endif
