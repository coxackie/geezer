#define _POSIX_C_SOURCE 200809L
#include "artwork_export.h"
#include "artwork_limits.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>


/* Desktop media controls need an ordinary image file, not a GTK texture.
 * Keep only the current and previous complete export. The atomic generation
 * lets the main thread invalidate old work without waiting for disk I/O. */
struct _GeezerArtworkExport {
    gchar *directory, *current, *previous;
    GMutex mutex;
    gint generation;
#ifdef GEEZER_TESTING
    void (*test_hook)(gboolean published, gpointer data);
    gpointer test_data;
#endif
};

static gboolean live(GeezerArtworkExport *self, guint generation,
                     GCancellable *cancel, GError **error)
{
    if (cancel && g_cancellable_set_error_if_cancelled(cancel, error)) return FALSE;
    if ((guint)g_atomic_int_get(&self->generation) == generation) return TRUE;
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                        "Artwork export was superseded");
    return FALSE;
}

static void io_error(GError **error)
{
    if (!error || !*error)
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                            "Artwork export storage is unavailable");
}

static gboolean regular_owned(const struct stat *st)
{
    return S_ISREG(st->st_mode) && st->st_nlink == 1 && st->st_uid == geteuid();
}

/* Resolve every component with NOFOLLOW, as the artwork record store does.
 * File descriptors are operation-local, so free never performs cleanup I/O. */
static int open_directory(GeezerArtworkExport *self, guint generation,
                          gboolean create, GCancellable *cancel, GError **error)
{
    if (!self->directory || !live(self, generation, cancel, error)) {
        io_error(error);
        return -1;
    }
    int fd = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) { io_error(error); return -1; }
    gchar **parts = g_strsplit(self->directory, "/", -1);
    gboolean okay = TRUE;
    for (guint i = 0; parts[i]; ++i) {
        if (!*parts[i] || !strcmp(parts[i], ".")) continue;
        if (!strcmp(parts[i], "..") || !live(self, generation, cancel, error)) {
            okay = FALSE; break;
        }
        int next = openat(fd, parts[i], O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (next < 0 && errno == ENOENT && create) {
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
    if (okay && !live(self, generation, cancel, error)) okay = FALSE;
    if (okay) return fd;
    close(fd);
    io_error(error);
    return -1;
}

static gboolean image_name(const gchar *name)
{
    if (strlen(name) != 68 || (strcmp(name + 64, ".jpg") && strcmp(name + 64, ".png")))
        return FALSE;
    for (guint i = 0; i < 64; ++i)
        if (!g_ascii_isdigit(name[i]) && (name[i] < 'a' || name[i] > 'f')) return FALSE;
    return TRUE;
}

static gboolean temporary_name(const gchar *name)
{
    return g_str_has_prefix(name, ".tmp-") && strlen(name) == 41 &&
           g_uuid_string_is_valid(name + 5);
}

static gboolean remove_same(int fd, const gchar *name, const struct stat *expected)
{
    struct stat st;
    if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW)) return errno == ENOENT;
    if (!regular_owned(&st) || st.st_dev != expected->st_dev || st.st_ino != expected->st_ino)
        return FALSE;
    return !unlinkat(fd, name, 0) || errno == ENOENT;
}

static gboolean cleanup(GeezerArtworkExport *self, guint generation, int fd,
    const gchar *keep, const gchar *also_keep, GCancellable *cancel, GError **error)
{
    int scan = openat(fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (scan < 0) { io_error(error); return FALSE; }
    DIR *directory = fdopendir(scan);
    if (!directory) { close(scan); io_error(error); return FALSE; }
    gboolean okay = TRUE;
    for (;;) {
        if (!live(self, generation, cancel, error)) { okay = FALSE; break; }
        errno = 0;
        struct dirent *entry = readdir(directory);
        if (!entry) { if (errno) okay = FALSE; break; }
        const gchar *name = entry->d_name;
        if ((!image_name(name) && !temporary_name(name)) ||
            !g_strcmp0(name, keep) || !g_strcmp0(name, also_keep)) continue;
        struct stat st;
        if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW)) {
            if (errno != ENOENT) { okay = FALSE; break; }
            continue;
        }
        /* Unexpected files are not our managed exports. Do not follow or
         * remove symlinks, directories, devices, or somebody's hard links. */
        if (!regular_owned(&st)) continue;
        if (!live(self, generation, cancel, error) || !remove_same(fd, name, &st)) {
            okay = FALSE; break;
        }
    }
    closedir(directory);
    if (!okay) io_error(error);
    return okay;
}

/* Return 1 for exact existing contents, 0 for a missing/corrupt ordinary file,
 * and -1 for cancellation or an unsuitable target. Never trust a hash filename. */
static int matching_file(GeezerArtworkExport *self, guint generation, int directory,
    const gchar *name, const guint8 *data, gsize length, GCancellable *cancel, GError **error)
{
    int fd = openat(directory, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        if (errno == ENOENT) return 0;
        io_error(error); return -1;
    }
    struct stat st;
    if (fstat(fd, &st) || !regular_owned(&st) ||
        ((st.st_mode & 077) && fchmod(fd, 0600))) {
        close(fd); io_error(error); return -1;
    }
    int match = st.st_size == (off_t)length;
    guint8 buffer[32768];
    for (gsize offset = 0; match && offset < length;) {
        if (!live(self, generation, cancel, error)) { match = -1; break; }
        ssize_t got = read(fd, buffer, MIN(length - offset, sizeof buffer));
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) { match = 0; break; }
        if (memcmp(buffer, data + offset, (gsize)got)) { match = 0; break; }
        offset += (gsize)got;
    }
    if (match == 1) {
        ssize_t got;
        do { got = read(fd, buffer, 1); } while (got < 0 && errno == EINTR);
        match = got == 0;
    }
    close(fd);
    return match;
}

static gboolean publish(GeezerArtworkExport *self, guint generation, int directory,
    const gchar *name, const guint8 *data, gsize length, GCancellable *cancel,
    struct stat *published, GError **error)
{
    gchar *uuid = g_uuid_string_random();
    gchar *temporary = g_strconcat(".tmp-", uuid, NULL);
    g_free(uuid);
    int fd = openat(directory, temporary,
        O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    gboolean okay = fd >= 0;
    for (gsize offset = 0; okay && offset < length;) {
        if (!live(self, generation, cancel, error)) { okay = FALSE; break; }
        ssize_t written = write(fd, data + offset, MIN(length - offset, 32768u));
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) { okay = FALSE; break; }
        offset += (gsize)written;
    }
    if (okay && fstat(fd, published)) okay = FALSE;
    if (fd >= 0 && close(fd)) okay = FALSE;
#ifdef GEEZER_TESTING
    if (okay && self->test_hook) self->test_hook(FALSE, self->test_data);
#endif
    struct stat existing;
    if (okay && !fstatat(directory, name, &existing, AT_SYMLINK_NOFOLLOW)) {
        if (!regular_owned(&existing)) okay = FALSE;
    } else if (okay && errno != ENOENT) okay = FALSE;
    if (okay && !live(self, generation, cancel, error)) okay = FALSE;
    if (okay && renameat(directory, temporary, directory, name)) okay = FALSE;
#ifdef GEEZER_TESTING
    if (okay && self->test_hook) self->test_hook(TRUE, self->test_data);
#endif
    if (!okay) {
        /* The temporary name is generated solely by this serialized writer. */
        if (fd >= 0) (void)unlinkat(directory, temporary, 0);
        io_error(error);
    }
    g_free(temporary);
    return okay;
}

GeezerArtworkExport *geezer_artwork_export_new(const gchar *directory)
{
    GeezerArtworkExport *self = g_new0(GeezerArtworkExport, 1);
    if (directory && g_path_is_absolute(directory)) {
        self->directory = g_canonicalize_filename(directory, NULL);
        if (!strcmp(self->directory, "/")) g_clear_pointer(&self->directory, g_free);
    }
    g_mutex_init(&self->mutex);
    return self;
}

void geezer_artwork_export_free(GeezerArtworkExport *self)
{
    if (!self) return;
    g_free(self->directory);
    g_free(self->current);
    g_free(self->previous);
    g_mutex_clear(&self->mutex);
    g_free(self);
}

guint geezer_artwork_export_begin(GeezerArtworkExport *self)
{
    g_return_val_if_fail(self, 0);
    return (guint)g_atomic_int_add(&self->generation, 1) + 1u;
}

static gchar *file_uri(GeezerArtworkExport *self, const gchar *name)
{
    g_autofree gchar *path = g_build_filename(self->directory, name, NULL);
    return g_filename_to_uri(path, NULL, NULL);
}

gchar *geezer_artwork_export_current(GeezerArtworkExport *self, guint generation, GCancellable *cancel)
{
    g_autoptr(GMutexLocker) lock = g_mutex_locker_new(&self->mutex);
    int fd = open_directory(self, generation, FALSE, cancel, NULL);
    if (fd < 0) return NULL;
    struct stat st;
    gboolean present = self->current && !fstatat(fd, self->current, &st, AT_SYMLINK_NOFOLLOW) &&
        regular_owned(&st) && (st.st_mode & S_IRUSR) && st.st_size > 0;
    close(fd);
    return present ? file_uri(self, self->current) : NULL;
}

gchar *geezer_artwork_export_write(GeezerArtworkExport *self, guint generation,
    GBytes *bytes, GCancellable *cancel, GError **error)
{
    g_return_val_if_fail(self, NULL);
    if (!live(self, generation, cancel, error)) return NULL;
    static const guint8 png[] = {137, 80, 78, 71, 13, 10, 26, 10};
    gsize length = 0;
    const guint8 *data = bytes ? g_bytes_get_data(bytes, &length) : NULL;
    const gchar *suffix = length >= sizeof png && !memcmp(data, png, sizeof png) ? ".png" :
        length >= 3 && data[0] == 0xff && data[1] == 0xd8 && data[2] == 0xff ? ".jpg" : NULL;
    if (!suffix || length > GEEZER_ARTWORK_MAX_ENCODED_BYTES) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                            "Artwork export requires a bounded JPEG or PNG image");
        return NULL;
    }
    gchar *digest = g_compute_checksum_for_data(G_CHECKSUM_SHA256, data, length);
    gchar *name = g_strconcat(digest, suffix, NULL);
    g_free(digest);
    gchar *uri = NULL;
    g_mutex_lock(&self->mutex);
    int directory = open_directory(self, generation, TRUE, cancel, error);
    if (directory < 0) goto done;
    gboolean created = FALSE;
    struct stat published;
    /* Clean leftovers even for a same-content hit. No directory-sized index
     * or polling timer is retained. Keep the currently advertised image. */
    const gchar *previous = !g_strcmp0(name, self->current) ? self->previous : self->current;
    if (!cleanup(self, generation, directory, name, previous, cancel, error)) goto close_directory;
    int match = matching_file(self, generation, directory, name, data, length, cancel, error);
    if (match < 0) goto close_directory;
    if (!match) {
        if (!publish(self, generation, directory, name, data, length, cancel, &published, error))
            goto close_directory;
        created = TRUE;
    }
    if (!live(self, generation, cancel, error)) {
        if (created && g_strcmp0(name, self->current) && g_strcmp0(name, self->previous))
            (void)remove_same(directory, name, &published);
        goto close_directory;
    }
    uri = file_uri(self, name);
    if (!uri) io_error(error);
    if (uri && g_strcmp0(name, self->current)) {
        g_free(self->previous);
        self->previous = self->current;
        self->current = g_strdup(name);
    }
close_directory:
    close(directory);
done:
    g_mutex_unlock(&self->mutex);
    g_free(name);
    return uri;
}

void geezer_artwork_export_clear(GeezerArtworkExport *self, guint generation,
                                GCancellable *cancel)
{
    if (!self || !live(self, generation, cancel, NULL)) return;
    g_mutex_lock(&self->mutex);
    int directory = open_directory(self, generation, FALSE, cancel, NULL);
    if (directory >= 0) {
        if (cleanup(self, generation, directory, NULL, NULL, cancel, NULL) &&
            live(self, generation, cancel, NULL)) {
            g_clear_pointer(&self->current, g_free);
            g_clear_pointer(&self->previous, g_free);
        }
        close(directory);
    }
    g_mutex_unlock(&self->mutex);
}

#ifdef GEEZER_TESTING
void geezer_artwork_export_test_hook(GeezerArtworkExport *self,
    void (*hook)(gboolean published, gpointer data), gpointer data)
{
    self->test_hook = hook;
    self->test_data = data;
}
#endif
