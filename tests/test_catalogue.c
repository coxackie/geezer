#include "catalogue.h"

#include <locale.h>
#include <string.h>

static void assert_indices(const guint *indices, gsize length, const guint *expected)
{
    g_assert_nonnull(indices);
    g_assert_nonnull(expected);
    for (gsize i = 0; i < length; ++i) {
        g_assert_cmpuint(indices[i], <, length);
        g_assert_cmpuint(indices[i], ==, expected[i]);
    }
}

static void assert_order(const GeezerEntry *entries, gsize length,
                         GeezerCatalogueSort sort, const guint *expected)
{
    g_autofree GeezerEntry *snapshot = g_memdup2(entries, length * sizeof *entries);
    g_autofree guint *indices = geezer_catalogue_sorted_indices(entries, length, sort);
    assert_indices(indices, length, expected);
    g_assert_cmpmem(entries, length * sizeof *entries, snapshot, length * sizeof *entries);
}

static void test_provider_and_invalid_input(void)
{
    GeezerEntry entries[] = {{.title="Zulu"}, {.title="Alpha"}, {.title="Middle"}};
    const guint order[] = {0, 1, 2};
    assert_order(entries, G_N_ELEMENTS(entries), GEEZER_CATALOGUE_SORT_PROVIDER, order);
    assert_order(entries, G_N_ELEMENTS(entries), (GeezerCatalogueSort)-1, order);
    assert_order(entries, G_N_ELEMENTS(entries), GEEZER_CATALOGUE_SORT_COUNT, order);
    g_assert_null(geezer_catalogue_sorted_indices(NULL, 0, GEEZER_CATALOGUE_SORT_TITLE_ASC));
    g_assert_null(geezer_catalogue_sorted_indices(entries, 0, GEEZER_CATALOGUE_SORT_TITLE_ASC));
    g_assert_null(geezer_catalogue_sorted_indices(NULL, 3, GEEZER_CATALOGUE_SORT_PROVIDER));
    if (sizeof(gsize) > sizeof(guint))
        g_assert_null(geezer_catalogue_sorted_indices(entries, (gsize)G_MAXUINT + 1,
                                                     GEEZER_CATALOGUE_SORT_TITLE_ASC));
}

static void test_titles(void)
{
    GeezerEntry entries[] = {
        {.title="Zulu"}, {.title="alpha"}, {.title="ALPHA"}, {.title="Beta"},
        {.title="beta"}, {.title=NULL}, {.title=""}
    };
    const guint ascending[] = {1, 2, 3, 4, 0, 5, 6};
    const guint descending[] = {0, 3, 4, 1, 2, 5, 6};
    assert_order(entries, G_N_ELEMENTS(entries), GEEZER_CATALOGUE_SORT_TITLE_ASC, ascending);
    assert_order(entries, G_N_ELEMENTS(entries), GEEZER_CATALOGUE_SORT_TITLE_DESC, descending);
}

static void test_unicode_titles(void)
{
    /* Canonical forms, non-ASCII case and casefold expansions must compare
     * equal, retaining provider order even when the direction is reversed. */
    GeezerEntry cafe[] = {{.title="CAFÉ"}, {.title="cafe\314\201"}, {.title="café"}};
    GeezerEntry street[] = {{.title="Straße"}, {.title="STRASSE"}, {.title="strasse"}};
    GeezerEntry angstrom[] = {{.title="Ångström"}, {.title="A\314\212NGSTRÖM"}, {.title="ångström"}};
    const guint stable[] = {0, 1, 2};
    for (guint sort = GEEZER_CATALOGUE_SORT_TITLE_ASC; sort <= GEEZER_CATALOGUE_SORT_TITLE_DESC; ++sort) {
        assert_order(cafe, G_N_ELEMENTS(cafe), sort, stable);
        assert_order(street, G_N_ELEMENTS(street), sort, stable);
        assert_order(angstrom, G_N_ELEMENTS(angstrom), sort, stable);
    }
    GeezerEntry malformed[] = {{.title="\xff" "A"}, {.title="A"}, {.title=NULL}, {.title=""}};
    const guint repaired[] = {1, 0, 2, 3};
    assert_order(malformed, G_N_ELEMENTS(malformed), GEEZER_CATALOGUE_SORT_TITLE_ASC, repaired);
}

static void test_artist_metadata(void)
{
    GeezerEntry entries[] = {
        {.kind=GEEZER_ENTITY_TRACK, .title="First", .subtitle="Zulu"},
        {.kind=GEEZER_ENTITY_ALBUM, .title="Second", .subtitle="alpha"},
        {.kind=GEEZER_ENTITY_ARTIST, .title="Beta", .subtitle="Artist"},
        {.kind=GEEZER_ENTITY_PLAYLIST, .title="Playlist", .subtitle="Aardvark curator"},
        {.kind=GEEZER_ENTITY_RADIO, .title="Radio", .subtitle="Aardvark mix"},
        {.kind=GEEZER_ENTITY_TRACK, .title="Unknown", .subtitle=NULL},
        {.kind=GEEZER_ENTITY_ALBUM, .title="A tie", .subtitle="ALPHA"}
    };
    const guint order[] = {1, 6, 2, 0, 3, 4, 5};
    assert_order(entries, G_N_ELEMENTS(entries), GEEZER_CATALOGUE_SORT_ARTIST_ASC, order);
}

static void test_date_validation(void)
{
    const struct { const gchar *date; guint32 key; } cases[] = {
        {NULL, 0}, {"", 0}, {"0000-00-00", 0}, {"0000-01-01", 0},
        {"0001-01-01", 10101}, {"9999-12-31", 99991231},
        {"2024-02-29", 20240229}, {"2000-02-29", 20000229},
        {"2023-02-29", 0}, {"1900-02-29", 0}, {"2024-04-31", 0},
        {"2024-00-01", 0}, {"2024-13-01", 0}, {"2024-01-00", 0}, {"2024-01-32", 0},
        {"2024", 0}, {"2024-02", 0}, {"2024-2-29", 0}, {"2024/02/29", 0},
        {"2024-02-29T00:00:00Z", 0}, {" 2024-02-29", 0}, {"2024-02-29 ", 0},
        {"date-02-29", 0}, {"2024-02-\xff" "9", 0}
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i)
        g_assert_cmpuint(geezer_release_date_key(cases[i].date), ==, cases[i].key);
}

static void test_release_date_labels(void)
{
    const struct { const gchar *locale, *iso, *label; } cases[] = {
        {"C", "2007-07-07", "07/07/2007"},
        {"C", "0066-05-16", "05/16/0066"},
        {"C", "2025-02-29", NULL},
        {"en_GB.UTF-8", "1966-05-16", "16/05/1966"},
        {"en_US.UTF-8", "1966-05-16", "05/16/1966"}
    };
    gchar *original = g_strdup(setlocale(LC_TIME, NULL));
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        if (!setlocale(LC_TIME, cases[i].locale)) {
            g_test_message("Locale not installed: %s", cases[i].locale);
            continue;
        }
        gchar *label = geezer_release_date_label(cases[i].iso);
        g_assert_cmpstr(label, ==, cases[i].label);
        g_free(label);
    }
    g_assert_nonnull(setlocale(LC_TIME, original));
    g_free(original);
}

static void test_dates(void)
{
    GeezerEntry entries[] = {
        {.release_date="2024-03-01"}, {.release_date="2024-02-29"},
        {.release_date="2023-12-31"}, {.release_date=NULL}, {.release_date=""},
        {.release_date="0000-00-00"}, {.release_date="2023-02-29"},
        {.release_date="2024-13-01"}, {.release_date="2024-02-29"},
        {.release_date="9999-12-31"}, {.release_date="0001-01-01"}
    };
    const guint ascending[] = {10, 2, 1, 8, 0, 9, 3, 4, 5, 6, 7};
    const guint descending[] = {9, 0, 1, 8, 2, 10, 3, 4, 5, 6, 7};
    assert_order(entries, G_N_ELEMENTS(entries), GEEZER_CATALOGUE_SORT_DATE_ASC, ascending);
    assert_order(entries, G_N_ELEMENTS(entries), GEEZER_CATALOGUE_SORT_DATE_DESC, descending);
}

static void test_profile_timestamp_validation(void)
{
    const gchar *bad[] = {NULL, "", "0000-00-00 00:00:00", "1900-02-29 12:00:00", "2024-02-30 12:00:00",
        "2024-02-29", "2024-02-29 12:34", "2024-02-29 12:34:56Z", "2024-02-29 24:00:00", "2024-02-29 12:60:00",
        "2024-02-29 12:34:60", "2024-02-29 12:3a:00", "2024-02-29 12-34:00", "2024-02-29 12:34:56 "};
    for (guint i = 0; i < G_N_ELEMENTS(bad); ++i)
        g_assert_cmpuint(geezer_profile_timestamp_key(bad[i]), ==, 0);
    g_assert_cmpuint(geezer_profile_timestamp_key("0001-01-01 00:00:00"), ==, 10101000000);
    g_assert_cmpuint(geezer_profile_timestamp_key("2000-02-29 00:00:01"), ==, 20000229000001);
    g_assert_cmpuint(geezer_profile_timestamp_key("9999-12-31 23:59:59"), ==, 99991231235959);
}

static void test_playlist_sorts(void)
{
    GeezerEntry entries[] = {
        {.kind=GEEZER_ENTITY_PLAYLIST, .title="Echo", .release_date="9999-12-31"},
        {.kind=GEEZER_ENTITY_PLAYLIST, .title="Delta", .playlist_group=GEEZER_PLAYLIST_PERSONAL,
         .added_key=20240229235958, .playlist_updated_key=20240401000000},
        {.kind=GEEZER_ENTITY_PLAYLIST, .title="Beta", .playlist_group=GEEZER_PLAYLIST_ADDED, .added_key=20240229235959},
        {.kind=GEEZER_ENTITY_PLAYLIST, .title="Alpha", .playlist_group=GEEZER_PLAYLIST_PERSONAL,
         .added_key=20240229235959, .playlist_updated_key=20240331235959},
        {.kind=GEEZER_ENTITY_PLAYLIST, .title="echo", .playlist_group=GEEZER_PLAYLIST_PERSONAL, .playlist_updated_key=20240401000000}
    };
    const guint added[] = {2, 3, 1, 0, 4}, updated[] = {1, 4, 3, 0, 2};
    const guint az[] = {3, 2, 1, 0, 4};
    assert_order(entries, G_N_ELEMENTS(entries), GEEZER_CATALOGUE_SORT_ADDED, added);
    assert_order(entries, G_N_ELEMENTS(entries), GEEZER_CATALOGUE_SORT_PLAYLIST_UPDATED, updated);
    assert_order(entries, G_N_ELEMENTS(entries), GEEZER_CATALOGUE_SORT_TITLE_ASC, az);
}

static void test_saved_added_pages(void)
{
    GeezerEntry entries[] = {
        {.release_date="2030-01-01"}, {.added_key=20250101235958},
        {.added_key=20250101235958, .release_date="2025-01-01"},
        {.release_date="2026-01-01"}, {.added_key=20250101235959}
    };
    const guint first[] = {1, 2, 0}, all[] = {4, 1, 2, 0, 3};
    const GeezerEntityKind kinds[] = {GEEZER_ENTITY_ALBUM, GEEZER_ENTITY_ARTIST};
    for (guint k = 0; k < G_N_ELEMENTS(kinds); ++k) {
        for (guint i = 0; i < G_N_ELEMENTS(entries); ++i) entries[i].kind = kinds[k];
        assert_order(entries, 3, GEEZER_CATALOGUE_SORT_ADDED, first);
        assert_order(entries, G_N_ELEMENTS(entries), GEEZER_CATALOGUE_SORT_ADDED, all);
    }
}

static void assert_updated_order(GeezerCatalogueOrder *order, const GeezerEntry *entries, guint length,
                                 GeezerCatalogueSort sort, const guint *expected)
{
    g_autofree GeezerEntry *snapshot = g_memdup2(entries, length * sizeof *entries);
    geezer_catalogue_order_update(order, entries, length, sort);
    g_assert_cmpuint(order->length, ==, length);
    g_assert_cmpint(order->sort, ==, sort);
    assert_indices(order->indices, length, expected);
    g_assert_cmpmem(entries, length * sizeof *entries, snapshot, length * sizeof *entries);
}

static void test_loaded_source_indices(void)
{
    /* The UI may display a sorted prefix, then receive another raw page. The
     * permutation must still identify source rows, including duplicate paths,
     * rather than changing the provider's collection/playback order. */
    GeezerEntry entries[] = {
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/11", .title="Zulu"},
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/12", .title="Delta"},
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/13", .title="Alpha"},
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/11", .title="Charlie"},
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/14", .title="Bravo"}
    };
    const guint first_page[] = {2, 1, 0}, both_pages[] = {2, 4, 3, 1, 0};
    const guint provider[] = {0, 1, 2, 3, 4};
    GeezerCatalogueOrder order = {0};
    assert_updated_order(&order, entries, 3, GEEZER_CATALOGUE_SORT_TITLE_ASC, first_page);
    assert_updated_order(&order, entries, G_N_ELEMENTS(entries), GEEZER_CATALOGUE_SORT_TITLE_ASC, both_pages);
    const GeezerEntry *later = &entries[order.indices[2]], *earlier = &entries[order.indices[4]];
    g_assert_cmpstr(later->path, ==, "/track/11");
    g_assert_cmpstr(later->title, ==, "Charlie");
    g_assert_cmpstr(earlier->path, ==, "/track/11");
    g_assert_cmpstr(earlier->title, ==, "Zulu");
    assert_updated_order(&order, entries, G_N_ELEMENTS(entries), GEEZER_CATALOGUE_SORT_PROVIDER, provider);
    geezer_catalogue_order_clear(&order);
}

static void test_incremental_order(void)
{
    GeezerEntry entries[] = {
        {.title="Zulu", .added_key=4, .release_date="2020-03-01"},
        {.title="Alpha", .added_key=3, .release_date="2024-02-29"}, {.title=NULL},
        {.title="alpha", .added_key=4, .release_date="2019-01-01"},
        {.title="Delta", .added_key=5, .release_date="2020-03-01"},
        {.title="Zürich", .release_date="2023-02-29"},
        {.title="Bravo", .added_key=3, .release_date="2025-01-01"},
        {.title="", .added_key=1, .release_date="2018-01-01"}
    };
    GeezerCatalogueOrder order = {0};
    const GeezerCatalogueSort sorts[] = {GEEZER_CATALOGUE_SORT_TITLE_ASC, GEEZER_CATALOGUE_SORT_TITLE_DESC,
        GEEZER_CATALOGUE_SORT_PROVIDER, GEEZER_CATALOGUE_SORT_ADDED, GEEZER_CATALOGUE_SORT_DATE_ASC};
    for (guint i = 0; i < G_N_ELEMENTS(sorts); ++i) {
        for (guint n = 2; n <= G_N_ELEMENTS(entries); n += 2) {
            g_autofree guint *full = geezer_catalogue_sorted_indices(entries, n, sorts[i]);
            assert_updated_order(&order, entries, n, sorts[i], full);
            guint *same = order.indices;
            assert_updated_order(&order, entries, n, sorts[i], full);
            g_assert_true(order.indices == same);
        }
    }
    /* A sort change and a shorter snapshot must each invalidate the order on their own. */
    const guint newest[] = {6, 1, 0, 4, 3, 7, 2, 5}, shorter[] = {1, 0, 2};
    assert_updated_order(&order, entries, G_N_ELEMENTS(entries), GEEZER_CATALOGUE_SORT_DATE_DESC, newest);
    assert_updated_order(&order, entries, 3, GEEZER_CATALOGUE_SORT_DATE_DESC, shorter);
    geezer_catalogue_order_clear(&order);
    g_assert_null(order.indices);
    g_assert_null(order.keys);
}

static void test_release_groups(void)
{
    const GeezerReleaseKind kinds[] = {GEEZER_RELEASE_ALBUM, GEEZER_RELEASE_EP,
        GEEZER_RELEASE_SINGLE, GEEZER_RELEASE_LIVE_ALBUM, GEEZER_RELEASE_COMPILATION, GEEZER_RELEASE_BUNDLE};
    const gchar *titles[] = {"Albums", "EPs", "Singles", "Live Albums", "Compilations", "Other releases"};
    G_STATIC_ASSERT(G_N_ELEMENTS(kinds) == GEEZER_RELEASE_GROUP_COUNT);
    G_STATIC_ASSERT(G_N_ELEMENTS(titles) == GEEZER_RELEASE_GROUP_COUNT);
    for (guint i = 0; i < G_N_ELEMENTS(kinds); ++i) {
        g_assert_cmpuint(geezer_release_group(kinds[i]), ==, i);
        g_assert_cmpstr(geezer_release_group_title(i), ==, titles[i]);
    }
    g_assert_cmpuint(geezer_release_group(GEEZER_RELEASE_UNKNOWN), ==, GEEZER_RELEASE_GROUP_OTHER);
    g_assert_cmpuint(geezer_release_group((GeezerReleaseKind)-1), ==, GEEZER_RELEASE_GROUP_OTHER);
}

static void test_owned_date_cleanup(void)
{
    GeezerListing listing = {.entries=g_new0(GeezerEntry, 2), .length=1, .saved_total=2,
        .releases=g_new0(GeezerEntry, 1), .releases_length=1};
    listing.entries[0].release_date = g_strdup("2024-01-02");
    listing.entries[1].title = g_strdup("Unpublished saved album");
    listing.releases[0].release_date = g_strdup("2023-12-01");
    geezer_listing_clear(&listing);
    g_assert_null(listing.entries);
    g_assert_null(listing.releases);
    g_assert_cmpuint(listing.length, ==, 0);
    g_assert_cmpuint(listing.releases_length, ==, 0);
    g_assert_cmpuint(listing.saved_total, ==, 0);
    geezer_listing_clear(&listing);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    /* Deterministic ASCII ordering; Unicode equality is independent of the
     * installed language locales, which the application is free to use. */
    g_assert_nonnull(setlocale(LC_COLLATE, "C"));
    g_test_add_func("/catalogue/provider-and-invalid-input", test_provider_and_invalid_input);
    g_test_add_func("/catalogue/titles", test_titles);
    g_test_add_func("/catalogue/unicode-titles", test_unicode_titles);
    g_test_add_func("/catalogue/artist-metadata", test_artist_metadata);
    g_test_add_func("/catalogue/date-validation", test_date_validation);
    g_test_add_func("/catalogue/release-date-labels", test_release_date_labels);
    g_test_add_func("/catalogue/dates", test_dates);
    g_test_add_func("/catalogue/profile-timestamp-validation", test_profile_timestamp_validation);
    g_test_add_func("/catalogue/saved-added-pages", test_saved_added_pages);
    g_test_add_func("/catalogue/playlist-sorts", test_playlist_sorts);
    g_test_add_func("/catalogue/loaded-source-indices", test_loaded_source_indices);
    g_test_add_func("/catalogue/incremental-order", test_incremental_order);
    g_test_add_func("/catalogue/release-groups", test_release_groups);
    g_test_add_func("/catalogue/owned-date-cleanup", test_owned_date_cleanup);
    return g_test_run();
}
