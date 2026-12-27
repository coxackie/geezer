#include "artwork_fetch.h"

#include <curl/curl.h>
#include <string.h>

#define NOW G_GINT64_CONSTANT(1796459626)
#define DATE "Date: Sat, 05 Dec 2026 08:33:46 GMT\r\n"

static GeezerArtworkFreshness policy_at(const gchar *headers,
    gint64 requested, gint64 received)
{
    GeezerArtworkFreshness result = {TRUE, -1, -1};
    geezer_artwork_fetch_test_policy(headers, strlen(headers), requested, received, &result);
    return result;
}

static GeezerArtworkFreshness policy(const gchar *headers)
{
    return policy_at(headers, NOW - 2, NOW);
}

static void assert_fresh(GeezerArtworkFreshness result, gint64 remaining)
{
    g_assert_true(result.reusable);
    g_assert_cmpint(result.stored_at, ==, NOW);
    g_assert_cmpint(result.fresh_until, ==, NOW + remaining);
}

static void assert_bypass(GeezerArtworkFreshness result)
{
    g_assert_false(result.reusable);
    g_assert_cmpint(result.stored_at, ==, 0);
    g_assert_cmpint(result.fresh_until, ==, 0);
}

static void test_sample_age(void)
{
    /* Public CDN policy sampled during the initial design research; this
     * fixture has no account information or remote network dependency. */
    const gchar *headers = "HTTP/2 200 \r\n" DATE
        "content-type: image/jpeg\r\n"
        "cache-control: public, max-age=12960000\r\n"
        "age: 193726\r\n\r\n";
    assert_fresh(policy(headers), 12960000 - 193728);
}

static void test_date_age(void)
{
    assert_fresh(policy("HTTP/1.1 200 OK\r\n"
        "Date: Sat, 05 Dec 2026 08:32:46 GMT\r\n"
        "Cache-Control: max-age=3600\r\nAge: 10\r\n\r\n"), 3540);
    assert_fresh(policy("HTTP/2 200\r\n"
        "Date: Sat, 05 Dec 2026 08:34:46 GMT\r\n"
        "Cache-Control: max-age=3600\r\n\r\n"), 3598);
    assert_fresh(policy("HTTP/2 200\r\n"
        "Cache-Control: max-age=120\r\n\r\n"), 118);
}

static void test_expires(void)
{
    assert_fresh(policy("HTTP/2 200\r\n" DATE
        "Expires: Sat, 05 Dec 2026 09:33:46 GMT\r\n"
        "Age: 120\r\n\r\n"), 3478);
    assert_fresh(policy("HTTP/2 200\r\n"
        "Expires: Sat, 05 Dec 2026 09:33:46 GMT\r\n\r\n"), 3598);
    assert_fresh(policy("HTTP/2 200\r\n" DATE
        "Cache-Control: max-age=600\r\n"
        "Expires: Sat, 05 Dec 2026 08:32:46 GMT\r\n\r\n"), 598);
}

static void test_case_quotes_extensions(void)
{
    assert_fresh(policy("HTTP/2 200\r\n"
        "dAtE: sat, 05 dec 2026 08:33:46 gmt\r\n"
        "CaChE-CoNtRoL:\t PUBLIC , , MaX-AgE = \"120\", "
        "unknown=\"comma, quoted\\\" value\", must-revalidate, immutable\t\r\n\r\n"), 118);
    /* Multiple Cache-Control fields are a valid combined directive list. */
    assert_fresh(policy("HTTP/2 200\r\n" DATE
        "Cache-Control: public\r\n"
        "Cache-Control: max-age=120, s-maxage=1\r\n\r\n"), 118);
}

static void test_response_blocks(void)
{
    assert_fresh(policy("HTTP/1.1 200 Connection established\r\n"
        "Cache-Control: no-store\r\nDate: invalid proxy date\r\n\r\n"
        "HTTP/1.1 103 Early Hints\r\nCache-Control: no-cache\r\n\r\n"
        "HTTP/2 200\r\n" DATE "Cache-Control: max-age=120\r\n\r\n"), 118);
    assert_bypass(policy("HTTP/1.1 200 Connection established\r\n"
        "Cache-Control: max-age=3600\r\n\r\n"
        "HTTP/2 200\r\n" DATE "\r\n"));
}

static void test_restrictive(void)
{
    const gchar *extra[] = {
        "Cache-Control: no-store\r\n",
        "Cache-Control: NO-CACHE\r\n",
        "Cache-Control: private\r\n",
        "Cache-Control: private=\"X-Private\"\r\n",
        "Cache-Control: no-cache=\"X-Validate\"\r\n",
        "Vary: Accept-Encoding\r\n",
        "Vary: *\r\n",
        "Pragma: no-cache\r\n"
    };
    for (guint i = 0; i < G_N_ELEMENTS(extra); ++i) {
        gchar *headers = g_strconcat("HTTP/2 200\r\n" DATE
            "Cache-Control: public, max-age=3600\r\n", extra[i], "\r\n", NULL);
        assert_bypass(policy(headers));
        g_free(headers);
    }
    assert_fresh(policy("HTTP/2 200\r\n" DATE
        "Cache-Control: max-age=120\r\nVary: \t\r\n\r\n"), 118);
}

static void test_stale_missing(void)
{
    const gchar *cases[] = {
        "HTTP/2 200\r\n" DATE "\r\n",
        "HTTP/2 200\r\n" DATE "Cache-Control: public, immutable\r\n\r\n",
        "HTTP/2 200\r\n" DATE "Cache-Control: max-age=0\r\n\r\n",
        "HTTP/2 200\r\n" DATE "Cache-Control: max-age=2\r\n\r\n",
        "HTTP/2 200\r\n" DATE "Cache-Control: max-age=120\r\nAge: 120\r\n\r\n",
        "HTTP/2 200\r\n" DATE "Expires: Sat, 05 Dec 2026 08:33:46 GMT\r\n\r\n",
        "HTTP/2 200\r\n" DATE "Expires: Sat, 05 Dec 2026 08:32:46 GMT\r\n\r\n",
        "HTTP/2 304\r\n" DATE "Cache-Control: max-age=120\r\n\r\n",
        "HTTP/2 404\r\n" DATE "Cache-Control: max-age=120\r\n\r\n"
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) assert_bypass(policy(cases[i]));
}

static void test_duplicate(void)
{
    const gchar *extra[] = {
        "Cache-Control: max-age=120\r\n",
        "Cache-Control: MAX-AGE=3600\r\n",
        DATE,
        "Age: 2\r\nAge: 2\r\n",
        "Expires: Sat, 05 Dec 2026 09:33:46 GMT\r\n"
        "Expires: Sat, 05 Dec 2026 09:33:46 GMT\r\n"
    };
    for (guint i = 0; i < G_N_ELEMENTS(extra); ++i) {
        gchar *headers = g_strconcat("HTTP/2 200\r\n" DATE
            "Cache-Control: max-age=120\r\n", extra[i], "\r\n", NULL);
        assert_bypass(policy(headers));
        g_free(headers);
    }
    assert_bypass(policy("HTTP/2 200\r\n" DATE
        "Cache-Control: max-age=120, max-age=120\r\n\r\n"));
}

static void test_malformed_numbers(void)
{
    const gchar *values[] = {"-1", "+1", "1.5", "abc", "", "\"\"",
        "\"12\\0\"", "9223372036854775808", "9999999999999999999999999999999"};
    for (guint i = 0; i < G_N_ELEMENTS(values); ++i) {
        gchar *headers = g_strdup_printf("HTTP/2 200\r\n" DATE
            "Cache-Control: max-age=%s\r\n\r\n", values[i]);
        assert_bypass(policy(headers));
        g_free(headers);
        headers = g_strdup_printf("HTTP/2 200\r\n" DATE
            "Cache-Control: max-age=3600\r\nAge: %s\r\n\r\n", values[i]);
        assert_bypass(policy(headers));
        g_free(headers);
    }
    assert_bypass(policy("HTTP/2 200\r\n" DATE
        "Cache-Control: max-age\r\n\r\n"));
    assert_bypass(policy("HTTP/2 200\r\n" DATE
        "Cache-Control: max-age=3600\r\nAge: 1, 2\r\n\r\n"));
}

static void test_malformed_dates(void)
{
    const gchar *values[] = {"not a date", "0", "Sat, 05 Dec 2026 08:33:46 UTC",
        "Sat, 05 Dec 2026 08:33:46 GMT extra", "Fri, 05 Dec 2026 08:33:46 GMT",
        "Sat, 30 Feb 2026 08:33:46 GMT", "Sat, 05 Dec 2026 24:33:46 GMT",
        "Sat, 05 Dec 2026 08:60:46 GMT", "Sat, 05 Dec 2026 08:33:60 GMT"};
    for (guint i = 0; i < G_N_ELEMENTS(values); ++i) {
        gchar *headers = g_strdup_printf("HTTP/2 200\r\n"
            "Date: %s\r\nCache-Control: max-age=3600\r\n\r\n", values[i]);
        assert_bypass(policy(headers));
        g_free(headers);
        headers = g_strdup_printf("HTTP/2 200\r\n" DATE "Expires: %s\r\n\r\n", values[i]);
        assert_bypass(policy(headers));
        g_free(headers);
    }
}

static void test_malformed_structure(void)
{
    const gchar *cases[] = {
        "Cache-Control: max-age=3600\r\n\r\n",
        "HTTP/2 2000\r\nCache-Control: max-age=3600\r\n\r\n",
        "HTTP/x 200\r\nCache-Control: max-age=3600\r\n\r\n",
        "HTTP/2 200\r\nCache-Control: max-age=3600\r\n",
        "HTTP/2 200\r\nCache-Control: max-age=3600",
        "HTTP/2 200\r\nCache-Control : max-age=3600\r\n\r\n",
        "HTTP/2 200\r\nCache-Control: max-age=3600\r\n continued\r\n\r\n",
        "HTTP/2 200\r\nCache-Control: max-age=3600; public\r\n\r\n",
        "HTTP/2 200\r\nCache-Control: max-age=\"3600\r\n\r\n",
        "HTTP/2 200\r\nCache-Control: max-age=3600\r\nX-Other: bad\001value\r\n\r\n"
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) assert_bypass(policy(cases[i]));
    const gchar nul[] = "HTTP/2 200\r\nCache-Control: max-age=3600\0, no-store\r\n\r\n";
    GeezerArtworkFreshness result;
    geezer_artwork_fetch_test_policy(nul, sizeof nul - 1, NOW - 2, NOW, &result);
    assert_bypass(result);
}

static void test_header_bounds(void)
{
    GString *headers = g_string_new("HTTP/2 200\r\n" DATE "Cache-Control: max-age=3600\r\nX-Large: ");
    for (guint i = 0; i < 8192; ++i) g_string_append_c(headers, 'x');
    g_string_append(headers, "\r\n\r\n");
    assert_bypass(policy(headers->str));
    g_string_assign(headers, "HTTP/2 200\r\n" DATE "Cache-Control: max-age=3600\r\n");
    for (guint i = 0; i < 7000; ++i) g_string_append(headers, "X-Fill: x\r\n");
    g_string_append(headers, "\r\nHTTP/2 200\r\nCache-Control: max-age=3600\r\n\r\n");
    assert_bypass(policy(headers->str));
    g_string_free(headers, TRUE);
}

static void test_trailers(void)
{
    assert_bypass(policy("HTTP/2 200\r\n" DATE
        "Cache-Control: max-age=3600\r\n\r\nCache-Control: no-store\r\n"));
    assert_bypass(policy("HTTP/2 200\r\n" DATE
        "Cache-Control: max-age=3600\r\n\r\nX-Unknown-Trailer: value\r\n"));
    GeezerArtworkFreshness result;
    geezer_artwork_fetch_test_trailers("HTTP/2 200\r\n" DATE
        "Cache-Control: no-store\r\n\r\n",
        "HTTP/2 200\r\nCache-Control: max-age=3600\r\n\r\n",
        NOW - 2, NOW, &result);
    assert_bypass(result);
    geezer_artwork_fetch_test_trailers("HTTP/2 200\r\n" DATE
        "Cache-Control: max-age=3600\r\n\r\n", "", NOW - 2, NOW, &result);
    assert_fresh(result, 3598);
}

static void test_clock_overflow(void)
{
    const gchar *headers = "HTTP/2 200\r\nCache-Control: max-age=3600\r\n\r\n";
    assert_bypass(policy_at(headers, NOW, NOW - 1));
    assert_bypass(policy_at(headers, -1, NOW));
    assert_bypass(policy_at(headers, G_MAXINT64 - 1, G_MAXINT64));
    assert_fresh(policy("HTTP/2 200\r\n" DATE
        "Cache-Control: max-age=9223372036854775807\r\nAge: 9223372036854775800\r\n\r\n"), 5);
    assert_bypass(policy("HTTP/2 200\r\n" DATE
        "Cache-Control: max-age=9223372036854775807\r\n\r\n"));
    assert_bypass(policy("HTTP/2 200\r\n" DATE
        "Cache-Control: max-age=3600\r\nAge: 9223372036854775807\r\n\r\n"));
    /* Equal clocks are valid, with no invented request latency. */
    assert_fresh(policy_at(headers, NOW, NOW), 3600);
}

static void test_cancelled_fetch(void)
{
    GCancellable *cancel = g_cancellable_new();
    g_cancellable_cancel(cancel);
    GError *error = NULL;
    GeezerArtworkFreshness freshness = {TRUE, NOW, NOW + 3600};
    g_assert_null(geezer_artwork_fetch("https://example.invalid/", cancel, &freshness, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    assert_bypass(freshness);
    g_clear_error(&error);
    g_object_unref(cancel);
}

static void test_https_only(void)
{
    const gchar *uris[] = {"http://127.0.0.1:1/", "file:///unavailable-artwork-fixture"};
    for (guint i = 0; i < G_N_ELEMENTS(uris); ++i) {
        GError *error = NULL;
        GeezerArtworkFreshness freshness;
        g_assert_null(geezer_artwork_fetch(uris[i], NULL, &freshness, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        assert_bypass(freshness);
        g_clear_error(&error);
    }
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_assert_cmpint(curl_global_init(CURL_GLOBAL_DEFAULT), ==, CURLE_OK);
    g_test_add_func("/artwork-fetch/sample-age", test_sample_age);
    g_test_add_func("/artwork-fetch/date-age", test_date_age);
    g_test_add_func("/artwork-fetch/expires", test_expires);
    g_test_add_func("/artwork-fetch/case-quotes-extensions", test_case_quotes_extensions);
    g_test_add_func("/artwork-fetch/response-blocks", test_response_blocks);
    g_test_add_func("/artwork-fetch/restrictive", test_restrictive);
    g_test_add_func("/artwork-fetch/stale-missing", test_stale_missing);
    g_test_add_func("/artwork-fetch/duplicate", test_duplicate);
    g_test_add_func("/artwork-fetch/malformed-numbers", test_malformed_numbers);
    g_test_add_func("/artwork-fetch/malformed-dates", test_malformed_dates);
    g_test_add_func("/artwork-fetch/malformed-structure", test_malformed_structure);
    g_test_add_func("/artwork-fetch/header-bounds", test_header_bounds);
    g_test_add_func("/artwork-fetch/trailers", test_trailers);
    g_test_add_func("/artwork-fetch/clock-overflow", test_clock_overflow);
    g_test_add_func("/artwork-fetch/cancelled-fetch", test_cancelled_fetch);
    g_test_add_func("/artwork-fetch/https-only", test_https_only);
    int result = g_test_run();
    curl_global_cleanup();
    return result;
}
