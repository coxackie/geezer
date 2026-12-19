#ifndef GEEZER_TEST_HELPERS_H
#define GEEZER_TEST_HELPERS_H

#include <glib.h>
#include <glib/gstdio.h>

static inline void pump(guint milliseconds)
{
    gint64 until = g_get_monotonic_time() + milliseconds * G_TIME_SPAN_MILLISECOND;
    do {
        while (g_main_context_iteration(NULL, FALSE)) {}
        g_usleep(1000);
    } while (g_get_monotonic_time() < until);
}

/* Fixture trees can contain symlinks. Remove the link, never its target. */
static inline void remove_tree(const gchar *path)
{
    if (!g_file_test(path, G_FILE_TEST_IS_SYMLINK) && g_file_test(path, G_FILE_TEST_IS_DIR)) {
        GDir *dir = g_dir_open(path, 0, NULL);
        g_assert_nonnull(dir);
        const gchar *name;
        while ((name = g_dir_read_name(dir))) {
            g_autofree gchar *child = g_build_filename(path, name, NULL);
            remove_tree(child);
        }
        g_dir_close(dir);
    }
    g_assert_cmpint(g_remove(path), ==, 0);
}

#endif
