#include "navigation.h"

#include <string.h>

/* History stores small descriptions of pages, never their loaded content.
 * Navigation can therefore restore a page without retaining its images,
 * widgets or service responses. All calls belong to the owning main context. */
struct _GeezerNavigation {
    GPtrArray *entries;
    guint current;
};

GeezerPageState *geezer_page_state_new(const gchar *path)
{
    GeezerPageState *state = g_new0(GeezerPageState, 1);
    state->path = g_strdup(path && *path ? path : "/");
    return state;
}

GeezerPageState *geezer_page_state_copy(const GeezerPageState *state)
{
    if (!state) return NULL;
    GeezerPageState *copy = g_new(GeezerPageState, 1);
    *copy = *state;
    copy->path = g_strdup(state->path);
    copy->search_text = g_strdup(state->search_text);
    copy->selected_path = g_strdup(state->selected_path);
    return copy;
}

void geezer_page_state_clear(GeezerPageState *state)
{
    if (!state) return;
    g_free(state->path);
    g_free(state->search_text);
    g_free(state->selected_path);
    memset(state, 0, sizeof *state);
}

void geezer_page_state_free(GeezerPageState *state)
{
    if (!state) return;
    geezer_page_state_clear(state);
    g_free(state);
}

GeezerNavigation *geezer_navigation_new(const gchar *initial_path)
{
    GeezerNavigation *navigation = g_new0(GeezerNavigation, 1);
    navigation->entries = g_ptr_array_new_with_free_func((GDestroyNotify)geezer_page_state_free);
    g_ptr_array_add(navigation->entries, geezer_page_state_new(initial_path));
    return navigation;
}

GeezerNavigation *geezer_navigation_copy(const GeezerNavigation *navigation)
{
    if (!navigation) return NULL;
    GeezerNavigation *copy = g_new0(GeezerNavigation, 1);
    copy->entries = g_ptr_array_new_with_free_func((GDestroyNotify)geezer_page_state_free);
    for (guint i = 0; i < navigation->entries->len; ++i)
        g_ptr_array_add(copy->entries, geezer_page_state_copy(g_ptr_array_index(navigation->entries, i)));
    copy->current = navigation->current;
    return copy;
}

void geezer_navigation_free(GeezerNavigation *navigation)
{
    if (!navigation) return;
    g_ptr_array_unref(navigation->entries);
    g_free(navigation);
}

void geezer_navigation_reset(GeezerNavigation *navigation, const gchar *path)
{
    if (!navigation) return;
    /* path can be borrowed from an entry that clearing the array destroys. */
    GeezerPageState *state = geezer_page_state_new(path);
    g_ptr_array_set_size(navigation->entries, 0);
    g_ptr_array_add(navigation->entries, state);
    navigation->current = 0;
}

const GeezerPageState *geezer_navigation_current(const GeezerNavigation *navigation)
{
    return navigation ? g_ptr_array_index(navigation->entries, navigation->current) : NULL;
}

guint geezer_navigation_length(const GeezerNavigation *navigation)
{
    return navigation ? navigation->entries->len : 0;
}

gboolean geezer_navigation_update_current(GeezerNavigation *navigation,
                                         const GeezerPageState *state)
{
    const GeezerPageState *current = geezer_navigation_current(navigation);
    if (!current || !state || g_strcmp0(current->path, state->path)) return FALSE;
    /* Copy first, including when the caller passes the borrowed current entry. */
    GeezerPageState *copy = geezer_page_state_copy(state);
    geezer_page_state_free(g_ptr_array_index(navigation->entries, navigation->current));
    g_ptr_array_index(navigation->entries, navigation->current) = copy;
    return TRUE;
}

gboolean geezer_navigation_visit(GeezerNavigation *navigation, const gchar *path)
{
    const GeezerPageState *current = geezer_navigation_current(navigation);
    if (!current || !path || !*path || !g_strcmp0(current->path, path)) return FALSE;
    /* The destination may itself be borrowed from a forward entry. */
    GeezerPageState *state = geezer_page_state_new(path);
    g_ptr_array_set_size(navigation->entries, navigation->current + 1);
    g_ptr_array_add(navigation->entries, state);
    if (navigation->entries->len > GEEZER_NAVIGATION_LIMIT)
        g_ptr_array_remove_index(navigation->entries, 0);
    navigation->current = navigation->entries->len - 1;
    return TRUE;
}

gboolean geezer_navigation_can_back(const GeezerNavigation *navigation)
{
    return navigation && navigation->current > 0;
}

gboolean geezer_navigation_can_forward(const GeezerNavigation *navigation)
{
    return navigation && navigation->current + 1 < navigation->entries->len;
}

const GeezerPageState *geezer_navigation_back(GeezerNavigation *navigation)
{
    if (!geezer_navigation_can_back(navigation)) return NULL;
    --navigation->current;
    return geezer_navigation_current(navigation);
}

const GeezerPageState *geezer_navigation_forward(GeezerNavigation *navigation)
{
    if (!geezer_navigation_can_forward(navigation)) return NULL;
    ++navigation->current;
    return geezer_navigation_current(navigation);
}

gchar *geezer_search_query_normalize(const gchar *query)
{
    if (!query || !g_utf8_validate(query, -1, NULL)) return NULL;
    for (const gchar *p = query; *p; p = g_utf8_next_char(p))
        if (g_unichar_iscntrl(g_utf8_get_char(p))) return NULL;

    const gchar *start = query;
    while (*start && g_unichar_isspace(g_utf8_get_char(start)))
        start = g_utf8_next_char(start);
    const gchar *end = query + strlen(query);
    while (end > start) {
        const gchar *previous = g_utf8_find_prev_char(start, end);
        if (!previous || !g_unichar_isspace(g_utf8_get_char(previous))) break;
        end = previous;
    }
    if (g_utf8_strlen(start, end - start) > GEEZER_SEARCH_MAX_CHARS) return NULL;
    return g_strndup(start, end - start);
}

static const gchar *const search_names[] = {"all", "track", "artist", "album", "playlist"};
G_STATIC_ASSERT(G_N_ELEMENTS(search_names) == GEEZER_SEARCH_COUNT);

gchar *geezer_search_build_route(const gchar *query, GeezerSearchFilter filter)
{
    if (filter < GEEZER_SEARCH_ALL || filter >= GEEZER_SEARCH_COUNT) return NULL;
    gchar *normalized = geezer_search_query_normalize(query);
    if (!normalized) return NULL;
    gchar *escaped = g_uri_escape_string(normalized, NULL, FALSE);
    gchar *route = g_strdup_printf("/search/%s?q=%s", search_names[filter], escaped);
    g_free(escaped);
    g_free(normalized);
    return route;
}

gboolean geezer_search_parse_route(const gchar *path, gchar **query_out,
                                  GeezerSearchFilter *filter_out)
{
    if (!path || !g_str_has_prefix(path, "/search/")) return FALSE;
    const gchar *type = path + strlen("/search/");
    const gchar *separator = strchr(type, '?');
    if (!separator || strncmp(separator + 1, "q=", 2)) return FALSE;
    GeezerSearchFilter filter = GEEZER_SEARCH_COUNT;
    for (guint i = 0; i < G_N_ELEMENTS(search_names); ++i)
        if ((gsize)(separator - type) == strlen(search_names[i]) &&
            !strncmp(type, search_names[i], separator - type)) {
            filter = (GeezerSearchFilter)i;
            break;
        }
    if (filter == GEEZER_SEARCH_COUNT) return FALSE;

    const gchar *encoded = separator + 3;
    gsize length = strlen(encoded);
    /* A 256-character UTF-8 query needs at most 4 bytes per character and
     * three encoded ASCII bytes per original byte. Bound temporary storage. */
    if (length > GEEZER_SEARCH_MAX_CHARS * 4u * 3u) return FALSE;
    gchar *decoded = g_malloc(length + 1);
    gchar *target = decoded;
    for (gsize i = 0; i < length; ++i) {
        if (encoded[i] == '&' || encoded[i] == '#') { g_free(decoded); return FALSE; }
        if (encoded[i] == '%') {
            if (i + 2 >= length) { g_free(decoded); return FALSE; }
            gint high = g_ascii_xdigit_value(encoded[i + 1]);
            gint low = g_ascii_xdigit_value(encoded[i + 2]);
            if (high < 0 || low < 0 || !(high || low)) { g_free(decoded); return FALSE; }
            *target++ = (gchar)((high << 4) | low);
            i += 2;
        } else *target++ = encoded[i] == '+' ? ' ' : encoded[i];
    }
    *target = '\0';
    gchar *query = geezer_search_query_normalize(decoded);
    g_free(decoded);
    if (!query) return FALSE;
    if (query_out) *query_out = query;
    else g_free(query);
    if (filter_out) *filter_out = filter;
    return TRUE;
}
