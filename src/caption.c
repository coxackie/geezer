#include "caption.h"

#include <string.h>

/* A reusable native label keeps its own validated catalogue targets. It can
 * display metadata without holding the provider page or a browser row alive. */
typedef struct {
    gchar *artist_path, *album_path;
    GPtrArray *artist_paths;
    gboolean has_links;
} Caption;

static void caption_free(gpointer data)
{
    Caption *caption = data;
    g_free(caption->artist_path);
    g_free(caption->album_path);
    g_clear_pointer(&caption->artist_paths, g_ptr_array_unref);
    g_free(caption);
}

static gboolean valid_path(const gchar *path, const gchar *prefix)
{
    if (!path || !g_str_has_prefix(path, prefix)) return FALSE;
    const gchar *id = path + strlen(prefix);
    gsize length = strlen(id);
    if (!length || length > 32) return FALSE;
    for (const gchar *p = id; *p; ++p)
        if (!g_ascii_isdigit(*p)) return FALSE;
    /* Match catalogue identities without narrowing their decimal strings to
     * machine integers. The service accepts up to 32 digits. */
    return strspn(id, "0") < length;
}

static gboolean activate_link(GtkLabel *label, const gchar *uri, gpointer data)
{
    Caption *caption = data;
    static const gchar base[] = "https://www.deezer.com";
    if (caption->has_links && uri && g_str_has_prefix(uri, base)) {
        const gchar *path = uri + strlen(base);
        if ((caption->artist_path && !strcmp(path, caption->artist_path)) ||
            (caption->album_path && !strcmp(path, caption->album_path)))
            gtk_widget_activate_action(GTK_WIDGET(label), "app.browse", "s", path);
        else if (caption->artist_paths) {
            for (guint i = 0; i < caption->artist_paths->len; ++i)
                if (!strcmp(path, caption->artist_paths->pdata[i])) {
                    gtk_widget_activate_action(GTK_WIDGET(label), "app.browse", "s", path);
                    break;
                }
        }
    }
    /* The label must never pass a stale or malformed target to a browser or
     * file launcher. Its native Copy Link action uses the public catalogue URL. */
    return TRUE;
}

GtkLabel *geezer_caption_new(const gchar *name, guint max_width_chars)
{
    GtkLabel *label = GTK_LABEL(gtk_label_new(""));
    gtk_label_set_xalign(label, 0);
    gtk_label_set_ellipsize(label, PANGO_ELLIPSIZE_END);
    gtk_label_set_single_line_mode(label, TRUE);
    gtk_label_set_max_width_chars(label, (gint)max_width_chars);
    gtk_widget_add_css_class(GTK_WIDGET(label), "metadata-caption");
    if (name) gtk_widget_set_name(GTK_WIDGET(label), name);
    Caption *caption = g_new0(Caption, 1);
    g_object_set_data_full(G_OBJECT(label), "geezer-caption", caption, caption_free);
    g_signal_connect(label, "activate-link", G_CALLBACK(activate_link), caption);
    return label;
}

static void replace_path(gchar **stored, const gchar *path)
{
    if (!g_strcmp0(*stored, path)) return;
    g_free(*stored);
    *stored = g_strdup(path);
}

static void append_part(GString *markup, const gchar *text, const gchar *path,
                        const gchar *separator)
{
    if (!text || !*text) return;
    gchar *valid = g_utf8_make_valid(text, -1);
    gchar *escaped = g_markup_escape_text(valid, -1);
    if (markup->len) g_string_append(markup, separator);
    if (path) {
        /* GtkLabel decodes the title attribute, then parses it again as tooltip markup. */
        g_autofree gchar *title = g_markup_escape_text(escaped, -1);
        g_string_append_printf(markup, "<a href=\"https://www.deezer.com%s\" title=\"Open %s\">%s</a>",
                               path, title, escaped);
    } else g_string_append(markup, escaped);
    g_free(escaped);
    g_free(valid);
}

static void apply_markup(GtkLabel *label, Caption *caption, GString *markup,
                         gboolean small, gboolean links_enabled, gboolean has_targets)
{
    caption->has_links = links_enabled && has_targets;
    if (caption->has_links) gtk_widget_remove_css_class(GTK_WIDGET(label), "dim-label");
    else gtk_widget_add_css_class(GTK_WIDGET(label), "dim-label");
    /* Do not rebuild GTK's text layout, accessible links or visited state on
     * progress/state updates which leave the caption unchanged. */
    if (g_strcmp0(gtk_label_get_label(label), markup->str)) {
        gtk_label_set_markup(label, markup->str);
        gtk_widget_set_tooltip_text(GTK_WIDGET(label), gtk_label_get_text(label));
    }
    if (small) gtk_widget_add_css_class(GTK_WIDGET(label), "caption");
    else gtk_widget_remove_css_class(GTK_WIDGET(label), "caption");
    gtk_widget_set_visible(GTK_WIDGET(label), markup->len != 0);
    gtk_widget_set_can_target(GTK_WIDGET(label), links_enabled && markup->len != 0);
    gtk_widget_set_focusable(GTK_WIDGET(label), caption->has_links);
    g_string_free(markup, TRUE);
}

void geezer_caption_set(GtkLabel *label, const gchar *artist, const gchar *artist_path,
                        const gchar *album, const gchar *album_path,
                        gboolean small, gboolean links_enabled)
{
    Caption *caption = g_object_get_data(G_OBJECT(label), "geezer-caption");
    g_return_if_fail(caption != NULL);
    const gchar *artist_target = artist && *artist && valid_path(artist_path, "/artist/") ? artist_path : NULL;
    const gchar *album_target = album && *album && valid_path(album_path, "/album/") ? album_path : NULL;
    replace_path(&caption->artist_path, artist_target);
    replace_path(&caption->album_path, album_target);
    g_clear_pointer(&caption->artist_paths, g_ptr_array_unref);
    GString *markup = g_string_new(NULL);
    append_part(markup, artist, links_enabled ? artist_target : NULL, " · ");
    append_part(markup, album, links_enabled ? album_target : NULL, " · ");
    apply_markup(label, caption, markup, small, links_enabled, artist_target || album_target);
}

void geezer_caption_set_artists(GtkLabel *label, const GeezerArtistCredit *artists,
                                gsize n_artists, const gchar *exclude_path,
                                gboolean small, gboolean links_enabled)
{
    Caption *caption = g_object_get_data(G_OBJECT(label), "geezer-caption");
    g_return_if_fail(caption != NULL);
    g_return_if_fail(artists != NULL || n_artists == 0);
    replace_path(&caption->artist_path, NULL);
    replace_path(&caption->album_path, NULL);
    const gchar *exclude = valid_path(exclude_path, "/artist/") ? exclude_path : NULL;
    guint targets = 0;
    GString *markup = g_string_new(NULL);
    for (gsize i = 0; i < n_artists; ++i) {
        const GeezerArtistCredit *artist = &artists[i];
        if (!artist->name || !*artist->name) continue;
        const gchar *path = valid_path(artist->path, "/artist/") ? artist->path : NULL;
        if (exclude && path && !strcmp(path, exclude)) continue;
        append_part(markup, artist->name, links_enabled ? path : NULL, ", ");
        if (!path) continue;
        if (!caption->artist_paths)
            caption->artist_paths = g_ptr_array_new_with_free_func(g_free);
        if (targets < caption->artist_paths->len) {
            if (g_strcmp0(caption->artist_paths->pdata[targets], path)) {
                g_free(caption->artist_paths->pdata[targets]);
                caption->artist_paths->pdata[targets] = g_strdup(path);
            }
        } else g_ptr_array_add(caption->artist_paths, g_strdup(path));
        ++targets;
    }
    if (!targets) g_clear_pointer(&caption->artist_paths, g_ptr_array_unref);
    else if (caption->artist_paths->len > targets)
        g_ptr_array_set_size(caption->artist_paths, targets);
    apply_markup(label, caption, markup, small, links_enabled, targets != 0);
}

gboolean geezer_caption_has_links(GtkLabel *label)
{
    Caption *caption = g_object_get_data(G_OBJECT(label), "geezer-caption");
    return caption && caption->has_links;
}
