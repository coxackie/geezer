#include "navigation.h"

#include <string.h>

static void assert_path(GeezerNavigation *navigation, const gchar *path)
{
    const GeezerPageState *state = geezer_navigation_current(navigation);
    g_assert_nonnull(state);
    g_assert_cmpstr(state->path, ==, path);
}

static void test_history_branches(void)
{
    GeezerNavigation *navigation = geezer_navigation_new(NULL);
    assert_path(navigation, "/");
    g_assert_cmpuint(geezer_navigation_length(navigation), ==, 1);
    g_assert_null(geezer_navigation_back(navigation));
    g_assert_null(geezer_navigation_forward(navigation));
    g_assert_true(geezer_navigation_visit(navigation, "/artist/10"));
    g_assert_true(geezer_navigation_visit(navigation, "/album/11"));
    g_assert_true(geezer_navigation_visit(navigation, "/album/12"));
    g_assert_cmpstr(geezer_navigation_back(navigation)->path, ==, "/album/11");
    g_assert_false(geezer_navigation_visit(navigation, "/album/11"));
    g_assert_false(geezer_navigation_visit(navigation, NULL));
    g_assert_false(geezer_navigation_visit(navigation, ""));
    g_assert_true(geezer_navigation_can_forward(navigation));
    g_assert_cmpstr(geezer_navigation_forward(navigation)->path, ==, "/album/12");
    g_assert_nonnull(geezer_navigation_back(navigation));
    g_assert_true(geezer_navigation_visit(navigation, "/playlist/20"));
    g_assert_false(geezer_navigation_can_forward(navigation));
    g_assert_cmpuint(geezer_navigation_length(navigation), ==, 4);
    g_assert_cmpstr(geezer_navigation_back(navigation)->path, ==, "/album/11");
    g_assert_cmpstr(geezer_navigation_back(navigation)->path, ==, "/artist/10");
    g_assert_cmpstr(geezer_navigation_back(navigation)->path, ==, "/");
    g_assert_null(geezer_navigation_back(navigation));
    g_assert_true(geezer_navigation_can_forward(navigation));
    geezer_navigation_free(navigation);
}

static void test_state_ownership(void)
{
    GeezerNavigation *navigation = geezer_navigation_new("/search/track?q=caf%C3%A9");
    GeezerPageState state = {
        .path = g_strdup("/search/track?q=caf%C3%A9"),
        .search_text = g_strdup("café"),
        .selected_path = g_strdup("/track/14"),
        .selected_occurrence = 2,
        .scroll = 412.5,
        .loaded_count = 150,
        .releases_count = 62,
        .search_filter = GEEZER_SEARCH_TRACK,
        .top_tracks_expanded = TRUE
    };
    g_assert_true(geezer_navigation_update_current(navigation, &state));
    memset(state.search_text, 'x', strlen(state.search_text));
    geezer_page_state_clear(&state);
    g_assert_null(state.path);
    g_assert_cmpuint(state.loaded_count, ==, 0);
    const GeezerPageState *stored = geezer_navigation_current(navigation);
    g_assert_cmpstr(stored->search_text, ==, "café");
    g_assert_cmpstr(stored->selected_path, ==, "/track/14");
    g_assert_cmpuint(stored->selected_occurrence, ==, 2);
    g_assert_cmpfloat(stored->scroll, ==, 412.5);
    g_assert_cmpuint(stored->loaded_count, ==, 150);
    g_assert_cmpuint(stored->releases_count, ==, 62);
    g_assert_cmpuint(stored->search_filter, ==, GEEZER_SEARCH_TRACK);
    g_assert_true(stored->top_tracks_expanded);
    g_assert_true(geezer_navigation_update_current(navigation, stored));
    stored = geezer_navigation_current(navigation);
    GeezerPageState *copy = geezer_page_state_copy(stored);
    g_assert_true(copy != stored);
    g_assert_true(copy->path != stored->path);
    g_assert_true(copy->search_text != stored->search_text);
    g_assert_true(copy->selected_path != stored->selected_path);
    g_free(copy->path);
    copy->path = g_strdup("/album/99");
    g_assert_false(geezer_navigation_update_current(navigation, copy));
    g_assert_false(geezer_navigation_update_current(navigation, NULL));
    g_assert_true(geezer_navigation_visit(navigation, "/album/99"));
    stored = geezer_navigation_back(navigation);
    g_assert_cmpstr(stored->search_text, ==, "café");
    g_assert_cmpfloat(stored->scroll, ==, 412.5);
    geezer_navigation_free(navigation);
    g_assert_cmpstr(copy->selected_path, ==, "/track/14");
    geezer_page_state_free(copy);
}

static void test_history_limit_and_reset(void)
{
    GeezerNavigation *navigation = geezer_navigation_new("");
    for (guint i = 1; i <= 40; ++i) {
        gchar *path = g_strdup_printf("/album/%u", i);
        g_assert_true(geezer_navigation_visit(navigation, path));
        g_free(path);
        g_assert_cmpuint(geezer_navigation_length(navigation), <=, GEEZER_NAVIGATION_LIMIT);
    }
    g_assert_cmpuint(geezer_navigation_length(navigation), ==, 32);
    assert_path(navigation, "/album/40");
    for (guint i = 39; i >= 9; --i) {
        gchar *path = g_strdup_printf("/album/%u", i);
        g_assert_cmpstr(geezer_navigation_back(navigation)->path, ==, path);
        g_free(path);
    }
    g_assert_null(geezer_navigation_back(navigation));
    assert_path(navigation, "/album/9");
    for (guint i = 10; i <= 40; ++i) g_assert_nonnull(geezer_navigation_forward(navigation));
    g_assert_null(geezer_navigation_forward(navigation));
    geezer_navigation_reset(navigation, geezer_navigation_current(navigation)->path);
    assert_path(navigation, "/album/40");
    g_assert_cmpuint(geezer_navigation_length(navigation), ==, 1);
    g_assert_false(geezer_navigation_can_back(navigation));
    g_assert_false(geezer_navigation_can_forward(navigation));
    geezer_navigation_reset(navigation, NULL);
    assert_path(navigation, "/");
    geezer_navigation_free(navigation);
}

static void test_borrowed_destination_and_null(void)
{
    GeezerNavigation *navigation = geezer_navigation_new("/artist/1");
    g_assert_true(geezer_navigation_visit(navigation, "/album/2"));
    const gchar *destination = geezer_navigation_current(navigation)->path;
    g_assert_nonnull(geezer_navigation_back(navigation));
    g_assert_true(geezer_navigation_visit(navigation, destination));
    assert_path(navigation, "/album/2");
    g_assert_cmpuint(geezer_navigation_length(navigation), ==, 2);
    geezer_navigation_free(navigation);
    g_assert_null(geezer_navigation_current(NULL));
    g_assert_cmpuint(geezer_navigation_length(NULL), ==, 0);
    g_assert_false(geezer_navigation_can_back(NULL));
    g_assert_false(geezer_navigation_can_forward(NULL));
    g_assert_null(geezer_navigation_back(NULL));
    g_assert_null(geezer_navigation_forward(NULL));
    g_assert_false(geezer_navigation_visit(NULL, "/"));
    g_assert_false(geezer_navigation_update_current(NULL, NULL));
    geezer_navigation_reset(NULL, "/");
    geezer_navigation_free(NULL);
    g_assert_null(geezer_page_state_copy(NULL));
    geezer_page_state_clear(NULL);
    geezer_page_state_free(NULL);
}

static void test_history_copy_transaction(void)
{
    g_assert_null(geezer_navigation_copy(NULL));
    GeezerNavigation *original = geezer_navigation_new("/");
    g_assert_true(geezer_navigation_visit(original, "/artist/10"));
    GeezerPageState state = {
        .path = g_strdup("/artist/10"),
        .search_text = g_strdup("original query"),
        .selected_path = g_strdup("/track/11"),
        .selected_occurrence = 1,
        .scroll = 120.5,
        .loaded_count = 10,
        .releases_count = 62,
        .release_order = GEEZER_RELEASE_ORDER_DATE,
        .search_filter = GEEZER_SEARCH_ARTIST,
        .top_tracks_expanded = TRUE
    };
    g_assert_true(geezer_navigation_update_current(original, &state));
    geezer_page_state_clear(&state);
    g_assert_true(geezer_navigation_visit(original, "/album/20"));
    g_assert_true(geezer_navigation_visit(original, "/playlist/30"));
    g_assert_nonnull(geezer_navigation_back(original));
    GeezerNavigation *backup = geezer_navigation_copy(original);
    assert_path(original, "/album/20");
    assert_path(backup, "/album/20");
    g_assert_cmpuint(geezer_navigation_length(backup), ==, 4);
    g_assert_true(geezer_navigation_can_back(backup));
    g_assert_true(geezer_navigation_can_forward(backup));
    g_assert_true(geezer_navigation_current(original) != geezer_navigation_current(backup));
    g_assert_true(geezer_navigation_current(original)->path != geezer_navigation_current(backup)->path);

    /* A pending destination mutates the live branch while the backup keeps
     * the pre-navigation cursor and its original Forward destination. */
    g_assert_nonnull(geezer_navigation_back(original));
    GeezerPageState *changed = geezer_page_state_copy(geezer_navigation_current(original));
    g_free(changed->search_text);
    changed->search_text = g_strdup("changed query");
    changed->scroll = 999;
    changed->release_order = GEEZER_RELEASE_ORDER_ALPHA;
    g_assert_true(geezer_navigation_update_current(original, changed));
    geezer_page_state_free(changed);
    g_assert_true(geezer_navigation_visit(original, "/album/99"));
    g_assert_false(geezer_navigation_can_forward(original));
    g_assert_cmpuint(geezer_navigation_length(original), ==, 3);
    g_assert_cmpstr(geezer_navigation_forward(backup)->path, ==, "/playlist/30");
    g_assert_cmpstr(geezer_navigation_back(backup)->path, ==, "/album/20");
    const GeezerPageState *saved = geezer_navigation_back(backup);
    g_assert_cmpstr(saved->path, ==, "/artist/10");
    g_assert_cmpstr(saved->search_text, ==, "original query");
    g_assert_cmpstr(saved->selected_path, ==, "/track/11");
    g_assert_cmpuint(saved->selected_occurrence, ==, 1);
    g_assert_cmpfloat(saved->scroll, ==, 120.5);
    g_assert_cmpuint(saved->loaded_count, ==, 10);
    g_assert_cmpuint(saved->releases_count, ==, 62);
    g_assert_cmpuint(saved->release_order, ==, GEEZER_RELEASE_ORDER_DATE);
    g_assert_cmpuint(saved->search_filter, ==, GEEZER_SEARCH_ARTIST);
    g_assert_true(saved->top_tracks_expanded);

    /* Either owner can be discarded independently, as happens on commit or
     * rollback. Resetting the backup cannot disturb the live history. */
    geezer_navigation_reset(backup, saved->path);
    assert_path(original, "/album/99");
    geezer_navigation_free(original);
    assert_path(backup, "/artist/10");
    g_assert_cmpuint(geezer_navigation_length(backup), ==, 1);
    geezer_navigation_free(backup);
}

static void test_page_sort_independence(void)
{
    GeezerNavigation *navigation = geezer_navigation_new("/albums");
    g_assert_cmpuint(geezer_navigation_current(navigation)->catalogue_sort, ==, 0);
    GeezerPageState albums = {.path="/albums", .catalogue_sort=4,
        .selected_path="/album/91", .selected_occurrence=1, .loaded_count=100};
    g_assert_true(geezer_navigation_update_current(navigation, &albums));
    g_assert_true(geezer_navigation_visit(navigation, "/artists"));
    g_assert_cmpuint(geezer_navigation_current(navigation)->catalogue_sort, ==, 0);
    GeezerPageState artists = {.path="/artists", .catalogue_sort=3, .loaded_count=50};
    g_assert_true(geezer_navigation_update_current(navigation, &artists));
    g_assert_true(geezer_navigation_visit(navigation, "/search/track?q=duplicate"));
    GeezerPageState tracks = {.path="/search/track?q=duplicate", .catalogue_sort=2,
        .selected_path="/track/55", .selected_occurrence=2, .loaded_count=75};
    g_assert_true(geezer_navigation_update_current(navigation, &tracks));

    /* Each Back/Forward destination retains its own sort, and a checkpoint
     * must preserve the Forward branch's choices as well as its cursor. */
    const GeezerPageState *state = geezer_navigation_back(navigation);
    g_assert_cmpstr(state->path, ==, "/artists");
    g_assert_cmpuint(state->catalogue_sort, ==, 3);
    GeezerNavigation *checkpoint = geezer_navigation_copy(navigation);
    GeezerPageState *edited = geezer_page_state_copy(state);
    edited->catalogue_sort = 1;
    g_assert_cmpuint(geezer_navigation_current(navigation)->catalogue_sort, ==, 3);
    g_assert_true(geezer_navigation_update_current(navigation, edited));
    edited->catalogue_sort = 5;
    g_assert_cmpuint(geezer_navigation_current(navigation)->catalogue_sort, ==, 1);
    geezer_page_state_free(edited);
    state = geezer_navigation_back(navigation);
    g_assert_cmpuint(state->catalogue_sort, ==, 4);
    g_assert_cmpstr(state->selected_path, ==, "/album/91");
    g_assert_cmpuint(state->selected_occurrence, ==, 1);
    g_assert_cmpuint(state->loaded_count, ==, 100);
    state = geezer_navigation_forward(navigation);
    g_assert_cmpuint(state->catalogue_sort, ==, 1);
    state = geezer_navigation_forward(navigation);
    g_assert_cmpuint(state->catalogue_sort, ==, 2);
    g_assert_cmpstr(state->selected_path, ==, "/track/55");
    /* This is the provider occurrence even when a different display sort
     * puts that occurrence before the other copies of the same path. */
    g_assert_cmpuint(state->selected_occurrence, ==, 2);

    g_assert_nonnull(geezer_navigation_back(navigation));
    g_assert_true(geezer_navigation_visit(navigation, "/playlist/99"));
    g_assert_cmpuint(geezer_navigation_current(navigation)->catalogue_sort, ==, 0);
    g_assert_false(geezer_navigation_can_forward(navigation));
    geezer_navigation_free(navigation);

    /* Discarding a changed live history leaves every saved sort intact. */
    g_assert_cmpuint(geezer_navigation_current(checkpoint)->catalogue_sort, ==, 3);
    state = geezer_navigation_back(checkpoint);
    g_assert_cmpuint(state->catalogue_sort, ==, 4);
    g_assert_cmpuint(state->selected_occurrence, ==, 1);
    state = geezer_navigation_forward(checkpoint);
    g_assert_cmpuint(state->catalogue_sort, ==, 3);
    state = geezer_navigation_forward(checkpoint);
    g_assert_cmpstr(state->path, ==, "/search/track?q=duplicate");
    g_assert_cmpuint(state->catalogue_sort, ==, 2);
    g_assert_cmpuint(state->selected_occurrence, ==, 2);
    geezer_navigation_reset(checkpoint, state->path);
    g_assert_cmpuint(geezer_navigation_current(checkpoint)->catalogue_sort, ==, 0);
    geezer_navigation_free(checkpoint);
}

static void test_search_roundtrip(void)
{
    const gchar *query = "café & 東京+music #1?";
    const gchar *names[] = {"all", "track", "artist", "album", "playlist"};
    for (guint i = 0; i < GEEZER_SEARCH_COUNT; ++i) {
        gchar *route = geezer_search_build_route("  café & 東京+music #1?  ", i);
        gchar *expected = g_strdup_printf("/search/%s?q=caf%%C3%%A9%%20%%26%%20%%E6%%9D%%B1%%E4%%BA%%AC%%2Bmusic%%20%%231%%3F", names[i]);
        g_assert_cmpstr(route, ==, expected);
        gchar *decoded = NULL;
        GeezerSearchFilter filter = GEEZER_SEARCH_COUNT;
        g_assert_true(geezer_search_parse_route(route, &decoded, &filter));
        g_assert_cmpstr(decoded, ==, query);
        g_assert_cmpuint(filter, ==, i);
        g_assert_true(geezer_search_parse_route(route, NULL, NULL));
        g_free(decoded);
        g_free(expected);
        g_free(route);
    }
    gchar *decoded = NULL;
    GeezerSearchFilter filter = GEEZER_SEARCH_COUNT;
    g_assert_true(geezer_search_parse_route("/search/artist?q=Bj%C3%B6rk+%2B+friends", &decoded, &filter));
    g_assert_cmpstr(decoded, ==, "Björk + friends");
    g_assert_cmpuint(filter, ==, GEEZER_SEARCH_ARTIST);
    g_free(decoded);
    gchar *normalized = geezer_search_query_normalize("\u2003\u00a0Björk\u00a0\u2003");
    g_assert_cmpstr(normalized, ==, "Björk");
    g_free(normalized);
    gchar *route = geezer_search_build_route("   ", GEEZER_SEARCH_ALL);
    g_assert_cmpstr(route, ==, "/search/all?q=");
    g_assert_true(geezer_search_parse_route(route, &decoded, &filter));
    g_assert_cmpstr(decoded, ==, "");
    g_free(decoded);
    g_free(route);
}

static void test_search_invalid(void)
{
    const gchar *invalid[] = {
        "/album/1", "https://example.test/search/all?q=test", "/search/all",
        "/search/all?x=test", "/search/all/?q=test", "/search/radio?q=test",
        "/search/unknown?q=test", "/search/ALL?q=test", "/search/all?q=%",
        "/search/all?q=%0", "/search/all?q=%GG", "/search/all?q=%00hidden",
        "/search/all?q=%0A", "/search/all?q=%7F", "/search/all?q=%C2%85",
        "/search/all?q=%FF", "/search/all?q=%C0%AF", "/search/all?q=%ED%A0%80",
        "/search/all?q=one&q=two", "/search/all?q=one&index=2", "/search/all?q=one#two",
        "/search/all?q=one\ntwo", "/search/all?q=one\ttwo", NULL
    };
    gchar *untouched = g_strdup("unchanged");
    gchar *output = untouched;
    GeezerSearchFilter filter = GEEZER_SEARCH_ALBUM;
    for (guint i = 0; i < G_N_ELEMENTS(invalid); ++i) {
        g_assert_false(geezer_search_parse_route(invalid[i], &output, &filter));
        g_assert_true(output == untouched);
        g_assert_cmpstr(output, ==, "unchanged");
        g_assert_cmpuint(filter, ==, GEEZER_SEARCH_ALBUM);
    }
    g_free(untouched);
    g_assert_null(geezer_search_query_normalize(NULL));
    g_assert_null(geezer_search_query_normalize("bad\xff"));
    g_assert_null(geezer_search_query_normalize("\ntrimmed"));
    g_assert_null(geezer_search_query_normalize("bad\xc2\x85" "query"));
    g_assert_null(geezer_search_build_route("test", GEEZER_SEARCH_COUNT));
    g_assert_null(geezer_search_build_route("test", (GeezerSearchFilter)-1));
    g_assert_null(geezer_search_build_route(NULL, GEEZER_SEARCH_ALL));
}

static void test_search_unicode_limit(void)
{
    GString *query = g_string_new(NULL);
    for (guint i = 0; i < GEEZER_SEARCH_MAX_CHARS; ++i) g_string_append(query, "🎵");
    gchar *route = geezer_search_build_route(query->str, GEEZER_SEARCH_TRACK);
    g_assert_nonnull(route);
    gchar *decoded = NULL;
    g_assert_true(geezer_search_parse_route(route, &decoded, NULL));
    g_assert_cmpstr(decoded, ==, query->str);
    g_assert_cmpint(g_utf8_strlen(decoded, -1), ==, 256);
    g_free(decoded);
    g_free(route);
    g_string_append(query, "🎵");
    g_assert_null(geezer_search_query_normalize(query->str));
    g_assert_null(geezer_search_build_route(query->str, GEEZER_SEARCH_ALL));
    gchar *escaped = g_uri_escape_string(query->str, NULL, FALSE);
    route = g_strconcat("/search/all?q=", escaped, NULL);
    g_assert_false(geezer_search_parse_route(route, NULL, NULL));
    g_free(route);
    g_free(escaped);
    g_string_free(query, TRUE);
    gchar *ascii = g_strnfill(257, 'a');
    route = g_strconcat("/search/album?q=", ascii, NULL);
    g_assert_false(geezer_search_parse_route(route, NULL, NULL));
    g_free(route);
    g_free(ascii);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/navigation/history-branches", test_history_branches);
    g_test_add_func("/navigation/state-ownership", test_state_ownership);
    g_test_add_func("/navigation/history-limit-and-reset", test_history_limit_and_reset);
    g_test_add_func("/navigation/borrowed-destination-and-null", test_borrowed_destination_and_null);
    g_test_add_func("/navigation/history-copy-transaction", test_history_copy_transaction);
    g_test_add_func("/navigation/page-sort-independence", test_page_sort_independence);
    g_test_add_func("/navigation/search-roundtrip", test_search_roundtrip);
    g_test_add_func("/navigation/search-invalid", test_search_invalid);
    g_test_add_func("/navigation/search-unicode-limit", test_search_unicode_limit);
    return g_test_run();
}
