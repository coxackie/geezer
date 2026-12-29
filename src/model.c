#include "model.h"

#include <langinfo.h>
#include <string.h>

static gboolean mix_path(const gchar *path, const gchar *prefix)
{
    if (!path || !g_str_has_prefix(path, prefix)) return FALSE;
    const gchar *id = path + strlen(prefix);
    for (gsize i = 0; id[i]; ++i)
        if (i >= 128 || (!g_ascii_isalnum(id[i]) && id[i] != '_' && id[i] != '-')) return FALSE;
    return *id != '\0';
}

gboolean geezer_flow_path_valid(const gchar *path)
{ return !g_strcmp0(path, "/flow") || mix_path(path, "/flow/"); }

gboolean geezer_track_mix_path_valid(const gchar *path)
{ return path && g_str_has_prefix(path, "/mix/") && geezer_canonical_id_valid(path + strlen("/mix/")); }

gboolean geezer_smart_path_valid(const gchar *path)
{ return mix_path(path, "/smart/"); }

static gboolean image_ids_valid(const gchar *id, guint count)
{
    if (!id) return FALSE;
    for (guint part = 0; part < count; ++part) {
        if (part && *id++ != '-') return FALSE;
        for (guint i = 0; i < 32; ++i)
            if (!g_ascii_isxdigit(id[i])) return FALSE;
        id += 32;
    }
    return *id == '\0';
}

gboolean geezer_image_id_valid(const gchar *id)
{ return image_ids_valid(id, 1); }

gboolean geezer_playlist_mosaic_valid(const gchar *category, const gchar *id)
{ return !g_strcmp0(category, "cover") && image_ids_valid(id, 4); }

/* Unlike public covers, mix templates are fetched verbatim. Validate the raw
 * path before any URI parser can resolve dot segments or decode escapes. */
gboolean geezer_template_image_valid(const gchar *uri)
{
    static const gchar prefix[] = "https://cdn-images.dzcdn.net/images/template/";
    static const gchar token[] = G_CSET_A_2_Z G_CSET_a_2_z G_CSET_DIGITS "_";
    if (!uri || !g_str_has_prefix(uri, prefix) || strlen(uri) > 4096) return FALSE;
    const gchar *layout = uri + strlen(prefix);
    gsize n = strspn(layout, token);
    if (!n || n > 64 || !g_str_has_prefix(layout + n, "/340/")) return FALSE;
    const gchar *image = layout + n + strlen("/340/");
    n = strspn(image, token);
    if (!n || n > 1024 || !g_str_has_prefix(image + n, ".jpg?hdnea=")) return FALSE;
    const gchar *signature = image + n + strlen(".jpg?hdnea=");
    n = strspn(signature, G_CSET_A_2_Z G_CSET_a_2_z G_CSET_DIGITS "_-.~=/+%*:,");
    return n && !signature[n];
}

/* Plain owned records cross the worker/main-context boundary. Copy functions
 * duplicate strings and nested credits; clear functions release every owned
 * field and zero the record so a moved or cleared result is safe to clear again.
 * Keep these operations in step whenever a model field is added. */
GeezerArtistCredit *geezer_artist_credits_copy(const GeezerArtistCredit *artists,
                                              gsize count)
{
    if (!artists || !count) return NULL;
    GeezerArtistCredit *copy = g_new0(GeezerArtistCredit, count);
    for (gsize i = 0; i < count; ++i) {
        copy[i] = artists[i];
        copy[i].name = g_strdup(artists[i].name);
        copy[i].path = g_strdup(artists[i].path);
    }
    return copy;
}

void geezer_artist_credits_free(GeezerArtistCredit *artists, gsize count)
{
    for (gsize i = 0; artists && i < count; ++i) {
        g_free(artists[i].name);
        g_free(artists[i].path);
    }
    g_free(artists);
}

void geezer_track_clear(GeezerTrack *track)
{
    if (!track) return;
    g_free(track->id);
    g_free(track->title);
    g_free(track->artist);
    g_free(track->album);
    g_free(track->art_uri);
    g_free(track->media_uri);
    g_free(track->media_format);

    g_free(track->version);
    g_free(track->artist_path);
    g_free(track->album_path);
    memset(track, 0, sizeof *track);
}

void geezer_track_free(GeezerTrack *track)
{
    geezer_track_clear(track);
    g_free(track);
}

static void entries_clear(GeezerEntry *entries, gsize length)
{
    for (gsize i = 0; i < length; ++i) {
        g_free(entries[i].path);
        g_free(entries[i].title);
        g_free(entries[i].subtitle);
        g_free(entries[i].album);
        g_free(entries[i].detail);
        g_free(entries[i].art_uri);
        g_free(entries[i].play_path);
        g_free(entries[i].artist_path);
        g_free(entries[i].album_path);
        g_free(entries[i].release_date);
        geezer_artist_credits_free(entries[i].artists, entries[i].n_artists);
    }
    g_free(entries);
}

void geezer_listing_clear(GeezerListing *listing)
{
    if (!listing) return;
    entries_clear(listing->entries, MAX(listing->buffered, geezer_listing_retained(listing)));
    entries_clear(listing->releases, listing->releases_length);
    g_free(listing->release_cursor);
    g_free(listing->title); g_free(listing->subtitle);
    g_free(listing->detail); g_free(listing->art_uri);
    g_free(listing->artist_path); g_free(listing->play_path);
    g_free(listing->notice);
    geezer_artist_credits_free(listing->album_artists, listing->n_album_artists);
    g_free(listing->top_path); g_free(listing->related_path); g_free(listing->radio_path);
    memset(listing, 0, sizeof *listing);
}

guint32 geezer_release_date_key(const gchar *date)
{
    if (!date || strlen(date) != 10 || date[4] != '-' || date[7] != '-') return 0;
    for (guint i = 0; i < 10; ++i)
        if (i != 4 && i != 7 && !g_ascii_isdigit(date[i])) return 0;
    guint year = (guint)(date[0] - '0') * 1000 + (guint)(date[1] - '0') * 100 +
                 (guint)(date[2] - '0') * 10 + (guint)(date[3] - '0');
    guint month = (guint)(date[5] - '0') * 10 + (guint)(date[6] - '0');
    guint day = (guint)(date[8] - '0') * 10 + (guint)(date[9] - '0');
    if (!g_date_valid_dmy((GDateDay)day, (GDateMonth)month, (GDateYear)year)) return 0;
    return year * 10000 + month * 100 + day;
}

guint64 geezer_profile_timestamp_key(const gchar *stamp)
{
    if (!stamp || strlen(stamp) != 19 || stamp[10] != ' ' || stamp[13] != ':' || stamp[16] != ':')
        return 0;
    gchar date[11] = {0};
    memcpy(date, stamp, 10);
    guint64 key = geezer_release_date_key(date);
    if (!key) return 0;
    for (guint i = 11; i <= 17; i += 3) {
        if (!g_ascii_isdigit(stamp[i]) || !g_ascii_isdigit(stamp[i + 1])) return 0;
        guint part = (stamp[i] - '0') * 10 + (stamp[i + 1] - '0');
        if (part >= (i == 11 ? 24u : 60u)) return 0;
        key = key * 100 + part;
    }
    return key;
}

gchar *geezer_release_date_label(const gchar *iso)
{
    guint32 key = geezer_release_date_key(iso);
    if (!key) return NULL;
    gchar *pattern = g_locale_to_utf8(nl_langinfo(D_FMT), -1, NULL, NULL, NULL);
    if (!pattern) return g_strdup(iso);

    /* Expand the year in the locale's format, not in the rendered text:
     * 07/07/07 has three identical fields. Keep other directives and literals. */
    GString *format = g_string_new(NULL);
    for (const gchar *p = pattern; *p;) {
        if (*p != '%') { g_string_append_c(format, *p++); continue; }
        const gchar *start = p++;
        p += strspn(p, "-_0^#+123456789");
        if (*p == 'O' || *p == 'E') ++p;
        gchar field = *p;
        if (field) ++p;
        if (field == 'C' && (g_str_has_prefix(p, "%y") || g_str_has_prefix(p, "%Oy")))
            continue; /* Some locales spell the year as century + short year. */
        if (field == 'F') g_string_append(format, iso);
        else if (field == 'y' || field == 'Y' || field == 'D') {
            if (field == 'D') g_string_append(format, "%m/%d/");
            g_string_append_len(format, iso, 4);
        } else g_string_append_len(format, start, p - start);
    }
    GDate day;
    g_date_clear(&day, 1);
    g_date_set_dmy(&day, key % 100, key / 100 % 100, key / 10000);
    gchar date[64];
    gchar *label = g_strdup(g_date_strftime(date, sizeof date, format->str, &day) ? date : iso);
    g_string_free(format, TRUE);
    g_free(pattern);
    return label;
}
