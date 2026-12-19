#include "catalogue.h"

#include <string.h>

/* Sort indices rather than entries: playback and continuation keep their
 * original provider positions, including when two sort keys compare equal. */
typedef struct GeezerSortKey {
    gchar *text;
    guint64 date;
} SortKey;

typedef struct {
    SortKey *keys;
    gboolean dates, descending;
} SortContext;

GeezerReleaseGroup geezer_release_group(GeezerReleaseKind kind)
{
    switch (kind) {
    case GEEZER_RELEASE_ALBUM:       return GEEZER_RELEASE_GROUP_ALBUM;
    case GEEZER_RELEASE_EP:          return GEEZER_RELEASE_GROUP_EP;
    case GEEZER_RELEASE_SINGLE:      return GEEZER_RELEASE_GROUP_SINGLE;
    case GEEZER_RELEASE_LIVE_ALBUM:  return GEEZER_RELEASE_GROUP_LIVE_ALBUM;
    case GEEZER_RELEASE_COMPILATION: return GEEZER_RELEASE_GROUP_COMPILATION;
    case GEEZER_RELEASE_BUNDLE:
    case GEEZER_RELEASE_UNKNOWN:
    default:                         return GEEZER_RELEASE_GROUP_OTHER;
    }
}

const gchar *geezer_release_group_title(GeezerReleaseGroup group)
{
    static const gchar *const titles[GEEZER_RELEASE_GROUP_COUNT] = {
        [GEEZER_RELEASE_GROUP_ALBUM] = "Albums",
        [GEEZER_RELEASE_GROUP_EP] = "EPs",
        [GEEZER_RELEASE_GROUP_SINGLE] = "Singles",
        [GEEZER_RELEASE_GROUP_LIVE_ALBUM] = "Live Albums",
        [GEEZER_RELEASE_GROUP_COMPILATION] = "Compilations",
        [GEEZER_RELEASE_GROUP_OTHER] = "Other releases"
    };
    return (guint)group < GEEZER_RELEASE_GROUP_COUNT ? titles[group] : titles[GEEZER_RELEASE_GROUP_OTHER];
}

static gchar *text_key(const gchar *text)
{
    if (!text || !*text) return NULL;
    gchar *valid = g_utf8_make_valid(text, -1);
    gchar *folded = g_utf8_casefold(valid, -1);
    gchar *normalized = g_utf8_normalize(folded, -1, G_NORMALIZE_ALL_COMPOSE);
    gchar *key = g_utf8_collate_key(normalized, -1);
    g_free(normalized);
    g_free(folded);
    g_free(valid);
    return key;
}

static const gchar *artist_name(const GeezerEntry *entry)
{
    if (entry->kind == GEEZER_ENTITY_TRACK || entry->kind == GEEZER_ENTITY_ALBUM)
        return entry->subtitle;
    if (entry->kind == GEEZER_ENTITY_ARTIST) return entry->title;
    return NULL;
}

static gint compare_indices(gconstpointer left, gconstpointer right, gpointer data)
{
    const SortContext *context = data;
    guint a = *(const guint *)left, b = *(const guint *)right;
    const SortKey *ka = &context->keys[a], *kb = &context->keys[b];
    gboolean known_a = context->dates ? ka->date != 0 : ka->text != NULL;
    gboolean known_b = context->dates ? kb->date != 0 : kb->text != NULL;
    /* Unknown values always follow real metadata, including descending sorts. */
    if (known_a != known_b) return known_a ? -1 : 1;
    gint order = 0;
    if (known_a) {
        if (context->dates) {
            order = geezer_date_key_newest_first(ka->date, kb->date);
            if (!context->descending) order = -order;
        } else {
            gint result = strcmp(ka->text, kb->text);
            order = (result > 0) - (result < 0);
            if (context->descending) order = -order;
        }
    }
    return order ? order : (a > b) - (a < b);
}

void geezer_catalogue_order_clear(GeezerCatalogueOrder *order)
{
    if (order->keys)
        for (guint i = 0; i < order->length; ++i) g_free(order->keys[i].text);
    g_free(order->keys);
    g_free(order->indices);
    *order = (GeezerCatalogueOrder){0};
}

void geezer_catalogue_order_update(GeezerCatalogueOrder *order, const GeezerEntry *entries,
                                   guint length, GeezerCatalogueSort sort)
{
    if (sort != order->sort || length < order->length) geezer_catalogue_order_clear(order);
    guint old = order->length;
    if (length == old) return;
    order->sort = sort;
    order->length = length;
    if (sort <= GEEZER_CATALOGUE_SORT_PROVIDER || sort >= GEEZER_CATALOGUE_SORT_COUNT) {
        order->indices = g_renew(guint, order->indices, length);
        for (guint i = old; i < length; ++i) order->indices[i] = i;
        return;
    }
    gboolean release_date = sort == GEEZER_CATALOGUE_SORT_DATE_ASC || sort == GEEZER_CATALOGUE_SORT_DATE_DESC;
    gboolean profile_date = sort == GEEZER_CATALOGUE_SORT_ADDED || sort == GEEZER_CATALOGUE_SORT_PLAYLIST_UPDATED;
    SortKey *keys = order->keys = g_renew(SortKey, order->keys, length);
    GArray *page = g_array_sized_new(FALSE, FALSE, sizeof(guint), length - old);
    for (guint i = old; i < length; ++i) {
        g_array_append_val(page, i);
        keys[i] = (SortKey){0};
        if (release_date) keys[i].date = geezer_release_date_key(entries[i].release_date);
        else if (profile_date) keys[i].date = sort == GEEZER_CATALOGUE_SORT_ADDED ?
            entries[i].added_key : entries[i].playlist_updated_key;
        else keys[i].text = text_key(sort == GEEZER_CATALOGUE_SORT_ARTIST_ASC ?
                                     artist_name(&entries[i]) : entries[i].title);
    }
    SortContext context = {.keys=keys, .dates=release_date || profile_date,
        .descending=profile_date || sort == GEEZER_CATALOGUE_SORT_DATE_DESC || sort == GEEZER_CATALOGUE_SORT_TITLE_DESC};
    g_array_sort_with_data(page, compare_indices, &context);
    if (!old) {
        order->indices = (guint *)g_array_free(page, FALSE);
        return;
    }
    /* Merge backwards so the unread part of the previous order stays intact. */
    guint *indices = order->indices = g_renew(guint, order->indices, length);
    for (guint n = page->len; n;) {
        guint next = g_array_index(page, guint, n - 1);
        if (old && compare_indices(&indices[old - 1], &next, &context) > 0)
            indices[--length] = indices[--old];
        else { indices[--length] = next; --n; }
    }
    g_array_unref(page);
}

guint *geezer_catalogue_sorted_indices(const GeezerEntry *entries, gsize length,
                                      GeezerCatalogueSort sort)
{
    if (!length || !entries || length > G_MAXUINT) return NULL;

    GeezerCatalogueOrder order = {0};
    geezer_catalogue_order_update(&order, entries, length, sort);
    guint *indices = g_steal_pointer(&order.indices);
    geezer_catalogue_order_clear(&order);
    return indices;
}
