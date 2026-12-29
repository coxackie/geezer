#include "application.h"
#include "accounts.h"
#include "audio_fixture.h"
#include "catalogue.h"
#include "caption.h"
#include "config.h"
#include "controller-private.h"
#include "discography_fixture.h"
#include "identity.h"
#include "lyrics.h"
#include "navigation.h"
#include "pane_sizing.h"
#include "test_helpers.h"

#include <curl/curl.h>
#include <errno.h>
#include <glib/gstdio.h>
#include <math.h>
#include <png.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static gchar *test_home;

static GtkWidget *find_visible_label(GtkWidget *widget, const gchar *text);
static void connect_playback_account(GeezerController *controller);
static void refresh_account(GeezerController *controller);
typedef struct { AudioPeer peer; gint fd; GThread *thread; } SourceAudio;
static SourceAudio *prepare_source_audio(GeezerPlayer *player, const gchar *peer_key, guint rate);
static void start_source_audio(SourceAudio *audio)
{ audio->thread = g_thread_new("source-audio", audio_peer_run, &audio->peer); }
static void connect_source_audio_at(GeezerPlayer *player, const gchar *peer_key, guint rate)
{ start_source_audio(prepare_source_audio(player, peer_key, rate)); }
static void connect_source_audio(GeezerPlayer *player, const gchar *peer_key)
{ connect_source_audio_at(player, peer_key, 8000); }

#define FIXTURE_LINK "https://www.deezer.com/track/123456"
#define ARTIST_LINK "https://www.deezer.com/fr/artist/77/?source=fixture#section"

/* Resource validation deliberately does not initialize GTK. It is useful on
 * build servers, but is not a substitute for the display-dependent test. */
static void resource_element(GMarkupParseContext *context, const gchar *element,
                             const gchar **names, const gchar **values,
                             gpointer data, GError **error)
{
    (void)context; (void)error;
    if (strcmp(element, "object")) return;
    const gchar *id = NULL, *type = NULL;
    for (guint i = 0; names[i]; i++) {
        if (!strcmp(names[i], "id")) id = values[i];
        else if (!strcmp(names[i], "class")) type = values[i];
    }
    if (id && type) g_hash_table_insert(data, g_strdup(id), g_strdup(type));
}

static void test_resources(void)
{
    GError *error = NULL;
    GBytes *xml = g_resources_lookup_data(GEEZER_APP_PATH "/window.ui",
                                          G_RESOURCE_LOOKUP_FLAGS_NONE, &error);
    g_assert_no_error(error);
    g_assert_nonnull(xml);
    gsize length;
    const gchar *contents = g_bytes_get_data(xml, &length);
    g_assert_cmpuint(length, >, 0);
    GHashTable *objects = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    const GMarkupParser parser = {.start_element = resource_element};
    GMarkupParseContext *context = g_markup_parse_context_new(&parser,
        G_MARKUP_PREFIX_ERROR_POSITION, objects, NULL);
    g_assert_true(g_markup_parse_context_parse(context, contents, length, &error));
    g_assert_no_error(error);
    g_assert_true(g_markup_parse_context_end_parse(context, &error));
    g_assert_no_error(error);
    g_assert_cmpstr(g_hash_table_lookup(objects, "window"), ==, "AdwApplicationWindow");
    g_assert_cmpstr(g_hash_table_lookup(objects, "toasts"), ==, "AdwToastOverlay");
    g_assert_cmpstr(g_hash_table_lookup(objects, "window_toolbar"), ==, "AdwToolbarView");
    g_assert_cmpstr(g_hash_table_lookup(objects, "window_header"), ==, "AdwHeaderBar");
    g_assert_cmpstr(g_hash_table_lookup(objects, "content_breakpoints"), ==, "AdwBreakpointBin");
    g_assert_cmpstr(g_hash_table_lookup(objects, "window_title"), ==, "AdwWindowTitle");
    g_assert_cmpstr(g_hash_table_lookup(objects, "back_button"), ==, "GtkButton");
    g_assert_cmpstr(g_hash_table_lookup(objects, "forward_button"), ==, "GtkButton");
    g_assert_cmpstr(g_hash_table_lookup(objects, "body"), ==, "GtkBox");
    g_assert_cmpstr(g_hash_table_lookup(objects, "queue_split"), ==, "AdwOverlaySplitView");
    g_assert_cmpstr(g_hash_table_lookup(objects, "queue_pane"), ==, "GtkBox");
    g_assert_cmpstr(g_hash_table_lookup(objects, "queue_breakpoint"), ==, "AdwBreakpoint");
    g_assert_cmpstr(g_hash_table_lookup(objects, "player_bar"), ==, "GtkBox");
    g_markup_parse_context_free(context);
    g_hash_table_unref(objects);
    g_bytes_unref(xml);

    GBytes *css = g_resources_lookup_data(GEEZER_APP_PATH "/style.css",
                                          G_RESOURCE_LOOKUP_FLAGS_NONE, &error);
    g_assert_no_error(error);
    contents = g_bytes_get_data(css, &length);
    g_assert_cmpuint(length, >, 0);
    g_assert_true(g_utf8_validate(contents, length, NULL));
    g_bytes_unref(css);

    /* The icon pair must be embedded in the delivered executable; fallback
     * system icons cannot reliably express both favourite states. */
    const gchar *icons[] = {"geezer-heart-outline-symbolic", "geezer-heart-filled-symbolic"};
    GBytes *previous = NULL;
    for (guint i = 0; i < G_N_ELEMENTS(icons); ++i) {
        gchar *path = g_strdup_printf(GEEZER_APP_PATH "/icons/scalable/actions/%s.svg", icons[i]);
        GBytes *svg = g_resources_lookup_data(path, G_RESOURCE_LOOKUP_FLAGS_NONE, &error);
        g_free(path);
        g_assert_no_error(error);
        g_assert_nonnull(svg);
        contents = g_bytes_get_data(svg, &length);
        g_assert_nonnull(g_strstr_len(contents, length, "<svg"));
        context = g_markup_parse_context_new(&parser, G_MARKUP_PREFIX_ERROR_POSITION,
            NULL, NULL);
        g_assert_true(g_markup_parse_context_parse(context, contents, length, &error));
        g_assert_no_error(error);
        g_assert_true(g_markup_parse_context_end_parse(context, &error));
        g_assert_no_error(error);
        g_markup_parse_context_free(context);
        if (previous) g_assert_false(g_bytes_equal(previous, svg));
        g_clear_pointer(&previous, g_bytes_unref);
        previous = svg;
    }
    g_bytes_unref(previous);
}

typedef struct {
    GBytes *image, *old_image;
    GMutex mutex;
    GCond condition;
    gboolean release_first, release_last;
    gint failed_once;
    gint calls, finished;
} MprisArtworkFixture;

static GBytes *mpris_artwork_fetch(const gchar *uri, GCancellable *cancel, gpointer data,
                                  GeezerArtworkFreshness *freshness, GError **error)
{
    (void)cancel;
    MprisArtworkFixture *fixture = data;
    g_atomic_int_inc(&fixture->calls);
    g_mutex_lock(&fixture->mutex);
    if (strstr(uri, "/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa/"))
        while (!fixture->release_first) g_cond_wait(&fixture->condition, &fixture->mutex);
    if (strstr(uri, "/dddddddddddddddddddddddddddddddd/"))
        while (!fixture->release_last) g_cond_wait(&fixture->condition, &fixture->mutex);
    g_mutex_unlock(&fixture->mutex);
    /* Deliberately let the slow response finish after cancellation. The real
     * async/export path, not the fixture, must reject its stale result. */
    if (strstr(uri, "/cccccccccccccccccccccccccccccccc/") &&
        g_atomic_int_compare_and_exchange(&fixture->failed_once, FALSE, TRUE)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Fixture image unavailable");
        g_atomic_int_inc(&fixture->finished);
        return NULL;
    }
    gint64 now = g_get_real_time() / G_USEC_PER_SEC;
    *freshness = (GeezerArtworkFreshness){TRUE, now, now + 3600};
    GBytes *image = g_bytes_ref(strstr(uri, "/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa/")
                               ? fixture->old_image : fixture->image);
    g_atomic_int_inc(&fixture->finished);
    return image;
}

static void wait_artwork_counter(gint *counter, gint target)
{
    gint64 deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
    while (g_atomic_int_get(counter) < target && g_get_monotonic_time() < deadline) {
        while (g_main_context_iteration(NULL, FALSE)) {}
        g_usleep(1000);
    }
    g_assert_cmpint(g_atomic_int_get(counter), ==, target);
}

static const gchar *wait_session_artwork(GeezerApplication *application)
{
    gint64 deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
    gboolean pending = TRUE;
    const gchar *uri = NULL;
    while (pending && g_get_monotonic_time() < deadline) {
        while (g_main_context_iteration(NULL, FALSE)) {}
        uri = geezer_application_test_mpris_artwork_state(application, &pending);
        if (pending) g_usleep(1000);
    }
    g_assert_false(pending);
    return uri;
}

static GeezerPaneSizing assert_pane_sizes(const GeezerPaneSizingInput *input,
                                          gdouble navigation, gdouble centre,
                                          gdouble queue, gboolean fits)
{
    GeezerPaneSizing result;
    geezer_pane_sizing_resolve(input, &result);
    g_assert_true(result.valid);
    g_assert_cmpint(result.fits, ==, fits);
    g_assert_cmpfloat_with_epsilon(result.navigation_width, navigation, 0.001);
    g_assert_cmpfloat_with_epsilon(result.centre_width, centre, 0.001);
    g_assert_cmpfloat_with_epsilon(result.queue_width, queue, 0.001);
    if (fits)
        g_assert_cmpfloat_with_epsilon(navigation + centre + queue, input->total_width, 0.001);
    g_assert_cmpfloat(result.navigation_min, <=, result.navigation_width);
    g_assert_cmpfloat(result.navigation_width, <=, result.navigation_max);
    g_assert_cmpfloat(result.queue_min, <=, result.queue_width);
    g_assert_cmpfloat(result.queue_width, <=, result.queue_max);
    return result;
}

static void test_pane_sizing(void)
{
    /* Temporary allocation pressure must not consume a stored preference.
     * Restoring the same space restores both independently chosen widths. */
    GeezerPaneSizingInput input = {.total_width=1200, .navigation_min=155,
        .centre_min=400, .queue_min=340, .navigation_preferred=300,
        .queue_preferred=500, .navigation_visible=TRUE, .queue_docked=TRUE};
    GeezerPaneSizing result = assert_pane_sizes(&input, 300, 400, 500, TRUE);
    g_assert_cmpfloat(result.navigation_max, ==, 300);
    g_assert_cmpfloat(result.queue_max, ==, 500);
    input.total_width = 1100;
    result = assert_pane_sizes(&input, 200, 400, 500, TRUE);
    g_assert_cmpfloat(result.navigation_max, ==, 200);
    g_assert_cmpfloat(result.queue_max, ==, 500);
    g_assert_cmpfloat(input.navigation_preferred, ==, 300);
    g_assert_cmpfloat(input.queue_preferred, ==, 500);
    input.total_width = 1200;
    assert_pane_sizes(&input, 300, 400, 500, TRUE);

    /* When both requests compete, preserve Queue preference first while
     * leaving navigation and useful centre space. Neither pane may claim
     * a handle range that consumes the other pane's current allocation. */
    input.navigation_preferred = 320;
    input.queue_preferred = 560;
    input.total_width = 1100;
    result = assert_pane_sizes(&input, 155, 400, 545, TRUE);
    g_assert_cmpfloat(result.navigation_min, ==, 155);
    g_assert_cmpfloat(result.navigation_max, ==, 155);
    g_assert_cmpfloat(result.queue_max, ==, 545);
    input.total_width = 1400;
    result = assert_pane_sizes(&input, 320, 520, 560, TRUE);
    g_assert_cmpfloat(result.navigation_max, ==, 320);
    g_assert_cmpfloat(result.queue_max, ==, 560);

    input.navigation_visible = FALSE;
    input.navigation_min = NAN; /* An unallocated hidden pane is irrelevant. */
    assert_pane_sizes(&input, 0, 840, 560, TRUE);
    input.navigation_visible = TRUE;
    input.navigation_min = 155;
    input.queue_docked = FALSE;
    input.queue_min = INFINITY;
    assert_pane_sizes(&input, 320, 1080, 0, TRUE);
    input.navigation_visible = FALSE;
    input.navigation_min = -1;
    input.total_width = 680;
    assert_pane_sizes(&input, 0, 680, 0, TRUE);
    g_assert_cmpfloat(input.navigation_preferred, ==, 320);
    g_assert_cmpfloat(input.queue_preferred, ==, 560);

    /* Unset or nonfinite preferences use the original sizing defaults,
     * while measured minima still override those defaults and nominal caps. */
    input = (GeezerPaneSizingInput){.total_width=1200, .navigation_min=155,
        .centre_min=0, .queue_min=200, .navigation_preferred=NAN,
        .queue_preferred=-1, .navigation_visible=TRUE, .queue_docked=TRUE};
    assert_pane_sizes(&input, 155, 685, 360, TRUE);
    input.total_width = 2000;
    assert_pane_sizes(&input, 155, 1465, 380, TRUE);
    input = (GeezerPaneSizingInput){.total_width=1400, .navigation_min=350,
        .centre_min=450, .queue_min=600, .navigation_preferred=300,
        .queue_preferred=500, .navigation_visible=TRUE, .queue_docked=TRUE};
    result = assert_pane_sizes(&input, 350, 450, 600, TRUE);
    g_assert_cmpfloat(result.navigation_min, ==, result.navigation_max);
    g_assert_cmpfloat(result.queue_min, ==, result.queue_max);

    /* An impossible measured minimum is reported honestly, with locked
     * handles and no negative centre width, instead of corrupting intent. */
    input = (GeezerPaneSizingInput){.total_width=800, .navigation_min=155,
        .centre_min=400, .queue_min=340, .navigation_preferred=300,
        .queue_preferred=500, .navigation_visible=TRUE, .queue_docked=TRUE};
    result = assert_pane_sizes(&input, 155, 305, 340, FALSE);
    g_assert_cmpfloat(result.navigation_min, ==, result.navigation_max);
    g_assert_cmpfloat(result.queue_min, ==, result.queue_max);
    input.total_width = 400;
    assert_pane_sizes(&input, 155, 0, 340, FALSE);

    const gdouble invalid_widths[] = {0, -1, NAN, INFINITY};
    for (guint i = 0; i < G_N_ELEMENTS(invalid_widths); ++i) {
        input.total_width = invalid_widths[i];
        geezer_pane_sizing_resolve(&input, &result);
        g_assert_false(result.valid);
        g_assert_false(result.fits);
        g_assert_cmpfloat(result.navigation_width, ==, 0);
        g_assert_cmpfloat(result.centre_width, ==, 0);
        g_assert_cmpfloat(result.queue_width, ==, 0);
        g_assert_cmpfloat(result.navigation_max, ==, 0);
        g_assert_cmpfloat(result.queue_max, ==, 0);
    }
    input.total_width = 1200;
    gdouble *minima[] = {&input.navigation_min, &input.centre_min, &input.queue_min};
    for (guint i = 0; i < G_N_ELEMENTS(minima); ++i) {
        gdouble previous = *minima[i];
        *minima[i] = NAN;
        geezer_pane_sizing_resolve(&input, &result);
        g_assert_false(result.valid);
        g_assert_false(result.fits);
        *minima[i] = previous;
    }
}

static GBytes *session_artwork_bytes(guint8 red)
{
    const guint8 pixel[] = {red, 0x66, 0x99};
    png_image image = {.version=PNG_IMAGE_VERSION, .width=1, .height=1, .format=PNG_FORMAT_RGB};
    png_alloc_size_t size = 0;
    g_assert_true(png_image_write_to_memory(&image, NULL, &size, FALSE, pixel, 0, NULL));
    guint8 *bytes = g_malloc(size);
    g_assert_true(png_image_write_to_memory(&image, bytes, &size, FALSE, pixel, 0, NULL));
    return g_bytes_new_take(bytes, size);
}

/* This exercises actual export workers and application disposal without
 * starting GTK, opening a window, authenticating or registering a bus name. */
static void test_mpris_artwork_session(void)
{
    const gchar *sources[] = {
        "https://e-cdn-images.dzcdn.net/images/cover/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa/1024x1024.jpg",
        "https://e-cdn-images.dzcdn.net/images/cover/bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb/1024x1024.jpg",
        "https://e-cdn-images.dzcdn.net/images/cover/cccccccccccccccccccccccccccccccc/1024x1024.jpg",
        "https://e-cdn-images.dzcdn.net/images/cover/dddddddddddddddddddddddddddddddd/1024x1024.jpg"
    };
    const gchar *same_cover =
        "https://e-cdns-images.dzcdn.net/images/cover/bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb/256x256.jpg";
    MprisArtworkFixture fixture = {.image=session_artwork_bytes(0x33),
                                   .old_image=session_artwork_bytes(0x99)};
    g_mutex_init(&fixture.mutex);
    g_cond_init(&fixture.condition);
    GeezerArtwork *artwork = geezer_artwork_new();
    gchar *directory = g_build_filename(test_home, "mpris-session", NULL);
    g_autofree gchar *cache = g_build_filename(test_home, "mpris-covers", NULL);
    geezer_artwork_test_set_directory(artwork, cache);
    geezer_artwork_test_set_export_directory(artwork, directory);
    geezer_artwork_test_set_fetch(artwork, mpris_artwork_fetch, &fixture);
    GeezerApplication *application = geezer_application_new(TRUE);
    geezer_application_test_mpris_artwork(application, artwork, sources[0], 1);
    wait_artwork_counter(&fixture.calls, 1);
    for (guint i = 0; i < 20; ++i)
        geezer_application_test_mpris_artwork(application, artwork, sources[0], 1);
    g_assert_cmpint(g_atomic_int_get(&fixture.calls), ==, 1);

    geezer_application_test_mpris_artwork(application, artwork, sources[1], 2);
    /* A queue snapshot and its later resolved metadata can use different CDN
     * hosts/renditions of one cover, including while the export is pending. */
    geezer_application_test_mpris_artwork(application, artwork, same_cover, 3);
    const gchar *ready = wait_session_artwork(application);
    g_assert_nonnull(ready);
    g_assert_true(g_str_has_prefix(ready, "file://"));
    gchar *current_uri = g_strdup(ready);
    g_mutex_lock(&fixture.mutex);
    fixture.release_first = TRUE;
    g_cond_broadcast(&fixture.condition);
    g_mutex_unlock(&fixture.mutex);
    wait_artwork_counter(&fixture.finished, 2);
    while (g_main_context_iteration(NULL, FALSE)) {}
    g_assert_cmpstr(geezer_application_test_mpris_artwork_state(application, NULL), ==, current_uri);
    for (guint i = 0; i < 20; ++i)
        geezer_application_test_mpris_artwork(application, artwork, sources[1], 3);
    g_assert_cmpint(g_atomic_int_get(&fixture.calls), ==, 2);
    g_assert_cmpstr(geezer_application_test_mpris_artwork_state(application, NULL), ==, current_uri);

    /* A healthy export survives the next track without a refetch or decode. */
    guint decodes = geezer_artwork_test_decode_count(artwork);
    geezer_application_test_mpris_artwork(application, artwork, same_cover, 4);
    g_assert_cmpstr(geezer_application_test_mpris_artwork_state(application, NULL), ==, current_uri);
    g_assert_cmpstr(wait_session_artwork(application), ==, current_uri);
    g_assert_cmpuint(geezer_artwork_test_decode_count(artwork), ==, decodes);
    g_assert_cmpint(g_atomic_int_get(&fixture.calls), ==, 2);
    g_autofree gchar *path = g_filename_from_uri(current_uri, NULL, NULL);
    g_assert_cmpint(g_unlink(path), ==, 0);
    geezer_application_test_mpris_artwork(application, artwork, same_cover, 5);
    g_assert_cmpstr(wait_session_artwork(application), ==, current_uri);
    g_assert_true(g_file_test(path, G_FILE_TEST_IS_REGULAR));
    g_assert_cmpint(g_atomic_int_get(&fixture.calls), ==, 2); /* Repaired from disk. */

    geezer_application_test_mpris_artwork(application, artwork, NULL, 0);
    g_assert_null(geezer_application_test_mpris_artwork_state(application, NULL));
    geezer_application_test_mpris_artwork(application, artwork, sources[2], 6);
    g_assert_null(wait_session_artwork(application));
    for (guint i = 0; i < 20; ++i)
        geezer_application_test_mpris_artwork(application, artwork, sources[2], 6);
    g_assert_cmpint(g_atomic_int_get(&fixture.calls), ==, 3);
    geezer_application_test_mpris_artwork(application, artwork, sources[2], 7);
    g_assert_nonnull(wait_session_artwork(application));

    geezer_application_test_mpris_artwork(application, artwork, sources[3], 8);
    wait_artwork_counter(&fixture.calls, 5);
    GWeakRef weak_application;
    g_weak_ref_init(&weak_application, application);
    g_object_unref(application);
    /* Pending artwork must not own the session or postpone its disposal. */
    g_assert_null(g_weak_ref_get(&weak_application));
    g_weak_ref_clear(&weak_application);
    g_mutex_lock(&fixture.mutex);
    fixture.release_last = TRUE;
    g_cond_broadcast(&fixture.condition);
    g_mutex_unlock(&fixture.mutex);
    wait_artwork_counter(&fixture.finished, 5);
    GWeakRef weak_artwork;
    g_weak_ref_init(&weak_artwork, artwork);
    g_object_unref(artwork);
    gint64 deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
    for (;;) {
        while (g_main_context_iteration(NULL, FALSE)) {}
        GObject *alive = g_weak_ref_get(&weak_artwork);
        if (!alive) break;
        g_object_unref(alive);
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_usleep(1000);
    }
    g_weak_ref_clear(&weak_artwork);
    g_free(current_uri);
    g_free(directory);
    g_bytes_unref(fixture.image);
    g_bytes_unref(fixture.old_image);
    g_cond_clear(&fixture.condition);
    g_mutex_clear(&fixture.mutex);
}

static GtkWidget *find_widget(GtkWidget *root, GType type)
{
    if (g_type_is_a(G_OBJECT_TYPE(root), type)) return root;
    for (GtkWidget *child = gtk_widget_get_first_child(root); child;
         child = gtk_widget_get_next_sibling(child)) {
        GtkWidget *found = find_widget(child, type);
        if (found) return found;
    }
    return NULL;
}

static GtkWidget *find_named(GtkWidget *root, const gchar *name)
{
    if (!g_strcmp0(gtk_widget_get_name(root), name)) return root;
    for (GtkWidget *child = gtk_widget_get_first_child(root); child;
         child = gtk_widget_get_next_sibling(child)) {
        GtkWidget *found = find_named(child, name);
        if (found) return found;
    }
    return NULL;
}

static GtkWidget *find_css_class(GtkWidget *root, const gchar *name)
{
    if (gtk_widget_has_css_class(root, name)) return root;
    for (GtkWidget *child = gtk_widget_get_first_child(root); child;
         child = gtk_widget_get_next_sibling(child)) {
        GtkWidget *found = find_css_class(child, name);
        if (found) return found;
    }
    return NULL;
}

static GtkWidget *find_track_row(GtkWidget *root, const gchar *title)
{
    if (gtk_widget_has_css_class(root, "track-row")) {
        GtkLabel *label = g_object_get_data(G_OBJECT(root), "title");
        if (label && !g_strcmp0(gtk_label_get_text(label), title)) return root;
    }
    for (GtkWidget *child = gtk_widget_get_first_child(root); child;
         child = gtk_widget_get_next_sibling(child)) {
        GtkWidget *found = find_track_row(child, title);
        if (found) return found;
    }
    return NULL;
}

static GtkSelectionModel *assert_browser_models(GtkWindow *window, const gchar *active)
{
    GtkListView *list = GTK_LIST_VIEW(find_named(GTK_WIDGET(window), "browser-list"));
    GtkGridView *grid = GTK_GRID_VIEW(find_named(GTK_WIDGET(window), "browser-grid"));
    g_assert_nonnull(list);
    g_assert_nonnull(grid);
    GtkSelectionModel *models[] = {gtk_list_view_get_model(list), gtk_grid_view_get_model(grid)};
    const gchar *names[] = {"list", "grid"};
    GtkSelectionModel *selected = NULL;
    for (guint i = 0; i < G_N_ELEMENTS(models); i++) {
        if (!strcmp(active, names[i])) {
            g_assert_nonnull(models[i]);
            selected = models[i];
        } else g_assert_null(models[i]);
    }
    return selected;
}

static void assert_queue_open(GeezerApplication *application, GtkWindow *window, gboolean open)
{
    AdwOverlaySplitView *split = ADW_OVERLAY_SPLIT_VIEW(find_widget(GTK_WIDGET(window), ADW_TYPE_OVERLAY_SPLIT_VIEW));
    GtkWidget *bar = find_named(GTK_WIDGET(window), "player-bar");
    g_assert_nonnull(bar);
    GtkToggleButton *toggle = GTK_TOGGLE_BUTTON(find_named(bar, "queue-toggle"));
    g_assert_nonnull(split);
    g_assert_nonnull(toggle);
    g_assert_cmpstr(gtk_actionable_get_action_name(GTK_ACTIONABLE(toggle)), ==, "app.queue");
    g_assert_nonnull(find_widget(GTK_WIDGET(toggle), GTK_TYPE_IMAGE));
    g_assert_null(find_widget(GTK_WIDGET(toggle), GTK_TYPE_LABEL));
    g_assert_cmpint(adw_overlay_split_view_get_show_sidebar(split), ==, open);
    g_assert_cmpint(gtk_toggle_button_get_active(toggle), ==, open);
    GVariant *state = g_action_group_get_action_state(G_ACTION_GROUP(application), "queue");
    g_assert_nonnull(state);
    g_assert_cmpint(g_variant_get_boolean(state), ==, open);
    g_variant_unref(state);
    GtkListView *queue = GTK_LIST_VIEW(find_named(GTK_WIDGET(window), "queue-list"));
    if (open) g_assert_nonnull(gtk_list_view_get_model(queue));
    else g_assert_null(gtk_list_view_get_model(queue));
    gtk_test_accessible_assert_property(toggle, GTK_ACCESSIBLE_PROPERTY_LABEL, "Queue");
    /* The player bar is outside the overlay and remains visible in either mode. */
    g_assert_true(gtk_widget_get_visible(bar));
    g_assert_false(gtk_widget_is_ancestor(bar, GTK_WIDGET(split)));
}

static void assert_lyrics_available(GeezerApplication *app, GtkWindow *window, gboolean enabled)
{
    GtkWidget *toggle = find_named(GTK_WIDGET(window), "lyrics-toggle");
    g_assert_true(GTK_IS_TOGGLE_BUTTON(toggle));
    g_assert_cmpint(gtk_widget_get_visible(toggle), ==, enabled);
    g_assert_cmpint(g_action_group_get_action_enabled(G_ACTION_GROUP(app), "lyrics"), ==, enabled);
    g_auto(GStrv) keys = gtk_application_get_accels_for_action(GTK_APPLICATION(app), "app.lyrics");
    g_assert_cmpuint(g_strv_length(keys), ==, enabled ? 1 : 0);
    if (enabled) {
        guint key;
        GdkModifierType modifiers;
        g_assert_true(gtk_accelerator_parse(keys[0], &key, &modifiers));
        g_assert_cmpuint(key, ==, GDK_KEY_l);
        g_assert_cmpuint(modifiers, ==, GDK_CONTROL_MASK);
    } else {
        g_action_group_activate_action(G_ACTION_GROUP(app), "lyrics", NULL);
        g_action_group_change_action_state(G_ACTION_GROUP(app), "lyrics", g_variant_new_boolean(TRUE));
        g_assert_false(gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(toggle)));
    }
}

static void assert_window(GeezerApplication *application, GtkWindow *window)
{
    g_assert_true(ADW_IS_APPLICATION_WINDOW(window));
    g_assert_true(gtk_widget_get_visible(GTK_WIDGET(window)));
    g_assert_true(gtk_window_get_application(window) == GTK_APPLICATION(application));
    g_assert_cmpstr(gtk_window_get_title(window), ==, "Geezer");
    g_assert_cmpstr(gtk_window_get_icon_name(window), ==, GEEZER_APP_ID);
    g_assert_cmpuint(g_list_length(gtk_application_get_windows(GTK_APPLICATION(application))), ==, 1);
    const GType types[] = {ADW_TYPE_TOAST_OVERLAY, ADW_TYPE_WINDOW_TITLE, ADW_TYPE_OVERLAY_SPLIT_VIEW,
                           GTK_TYPE_SEARCH_ENTRY, GTK_TYPE_LIST_VIEW,
                           GTK_TYPE_GRID_VIEW, GTK_TYPE_SCALE, ADW_TYPE_STATUS_PAGE};
    for (guint i = 0; i < G_N_ELEMENTS(types); i++)
        g_assert_nonnull(find_widget(GTK_WIDGET(window), types[i]));
    GtkWidget *header = find_named(GTK_WIDGET(window), "window-header");
    g_assert_true(ADW_IS_HEADER_BAR(header));
    g_assert_null(find_named(header, "queue-toggle"));
    const gchar *actions[] = {"play-pause", "next", "previous", "stop", "quit",
                              "present", "back", "forward", "lyrics", "queue", "search", "account",
                              "open-link", "about", "shortcuts", "select",
                              "select-all", "select-none", "selection-next", "selection-append",
                              "queue-save", "queue-clear", "undo", "refresh-library", "refresh-recents"};
    for (guint i = 0; i < G_N_ELEMENTS(actions); i++) {
        GAction *action = g_action_map_lookup_action(G_ACTION_MAP(application), actions[i]);
        g_assert_nonnull(action);
        g_assert_null(g_action_get_parameter_type(action));
    }
    const gchar *queue_actions[] = {"queue-up", "queue-down", "queue-next-item", "queue-end", "queue-remove"};
    for (guint i = 0; i < G_N_ELEMENTS(queue_actions); ++i) {
        GAction *action = g_action_map_lookup_action(G_ACTION_MAP(application), queue_actions[i]);
        g_assert_nonnull(action);
        g_assert_true(g_variant_type_equal(g_action_get_parameter_type(action), G_VARIANT_TYPE_UINT64));
    }
    GAction *move = g_action_map_lookup_action(G_ACTION_MAP(application), "queue-move");
    g_assert_nonnull(move);
    g_assert_true(g_variant_type_equal(g_action_get_parameter_type(move), G_VARIANT_TYPE("(tt)")));
    GAction *favourite = g_action_map_lookup_action(G_ACTION_MAP(application), "favourite");
    g_assert_nonnull(favourite);
    g_assert_true(g_variant_type_equal(g_action_get_parameter_type(favourite), G_VARIANT_TYPE("(sb)")));
    gchar **accels = gtk_application_get_accels_for_action(GTK_APPLICATION(application), "app.queue");
    g_assert_nonnull(accels[0]);
    guint key;
    GdkModifierType modifiers;
    g_assert_true(gtk_accelerator_parse(accels[0], &key, &modifiers));
    g_assert_cmpuint(key, ==, GDK_KEY_j);
    g_assert_cmpuint(modifiers, ==, GDK_CONTROL_MASK);
    g_strfreev(accels);
    assert_lyrics_available(application, window, FALSE);
    accels = gtk_application_get_accels_for_action(GTK_APPLICATION(application), "app.forward");
    g_assert_nonnull(accels[0]);
    g_assert_true(gtk_accelerator_parse(accels[0], &key, &modifiers));
    g_assert_cmpuint(key, ==, GDK_KEY_Right);
    g_assert_true((modifiers & GDK_ALT_MASK) != 0);
    g_strfreev(accels);
    /* The transport action remains available to its native button and MPRIS,
     * but must not claim GTK's modified-Space list-selection shortcut. */
    accels = gtk_application_get_accels_for_action(GTK_APPLICATION(application), "app.play-pause");
    g_assert_null(accels[0]);
    g_strfreev(accels);
    accels = gtk_application_get_accels_for_action(GTK_APPLICATION(application), "app.search");
    g_assert_cmpuint(g_strv_length(accels), ==, 1);
    g_assert_true(gtk_accelerator_parse(accels[0], &key, &modifiers));
    g_assert_cmpuint(key, ==, GDK_KEY_f);
    g_assert_cmpuint(modifiers, ==, GDK_CONTROL_MASK);
    g_strfreev(accels);
    accels = gtk_application_get_accels_for_action(GTK_APPLICATION(application), "app.shortcuts");
    g_assert_cmpuint(g_strv_length(accels), ==, 1);
    g_assert_true(gtk_accelerator_parse(accels[0], &key, &modifiers));
    g_assert_cmpuint(key, ==, GDK_KEY_question);
    g_assert_cmpuint(modifiers, ==, GDK_CONTROL_MASK);
    g_strfreev(accels);
}

typedef struct {
    GeezerApplication *application;
    GWeakRef old_window;
    gint64 deadline;
    guint step, source, activations;
    GtkSelectionModel *browser_model;
    GListModel *queue_model;
    GtkAdjustment *browser_scroll;
    guint browser_changes, queue_changes, queue_baseline;
    guint64 old_selection_batch;
    gdouble scroll_position;
    gdouble pane_preferences[2];
    gboolean pane_controls_covered[2];
    gboolean shutdown;
} GuiRun;

static void model_changed(GListModel *model, guint position, guint removed, guint added, guint *count)
{
    (void)model; (void)position; (void)removed; (void)added;
    ++*count;
}

typedef struct { guint calls, position, removed, added; } RowChanges;

static void record_row_changes(GListModel *model, guint position, guint removed, guint added, RowChanges *changes)
{
    (void)model;
    ++changes->calls;
    changes->position = position;
    changes->removed = removed;
    changes->added = added;
}

static guint64 assert_row_snapshot(GObject *row, const gchar *expected_listing, const gchar *title,
                                   guint position, guint occurrence)
{
    GVariant *snapshot = geezer_application_test_row_snapshot(row);
    guint64 revision;
    guint actual_position, actual_occurrence;
    const gchar *listing_path, *path, *actual_title;
    g_variant_get(snapshot, "(t&s&suu&s)", &revision, &listing_path, &path,
        &actual_position, &actual_occurrence, &actual_title);
    g_assert_cmpstr(listing_path, ==, expected_listing);
    g_assert_true(g_str_has_prefix(path, "/track/"));
    g_assert_cmpstr(actual_title, ==, title);
    g_assert_cmpuint(actual_position, ==, position);
    g_assert_cmpuint(actual_occurrence, ==, occurrence);
    g_variant_unref(snapshot);
    return revision;
}

static void test_catalogue_row_ownership(void)
{
    /* This tests model/object lifetimes without a display. Provider storage
     * is moved between pages; neither its array nor its strings are borrowed. */
    GeezerApplication *application = geezer_application_new(TRUE);
    GeezerEntry *entries = g_new0(GeezerEntry, 4);
    const gchar *titles[] = {"Zulu", "Beta", "Alpha", "Delta", "Charlie", "Aardvark"};
    const gchar *paths[] = {"/track/91", "/track/92", "/track/91", "/track/93", "/track/94", "/track/91"};
    for (guint i = 0; i < 4; ++i) {
        entries[i].kind = GEEZER_ENTITY_TRACK;
        entries[i].path = g_strdup(paths[i]);
        entries[i].play_path = g_strdup(paths[i]);
        entries[i].title = g_strdup(titles[i]);
    }
    const gchar *search = "/search/track?q=ownership";
    GeezerListing listing = {.entries=entries, .length=4, .playable=TRUE};
    GListModel *model = geezer_application_test_project_listing(application, &listing,
        search, GEEZER_CATALOGUE_SORT_PROVIDER, 1);
    GObject *original[4];
    GWeakRef weak[4];
    for (guint i = 0; i < 4; ++i) {
        original[i] = g_list_model_get_item(model, i);
        g_weak_ref_init(&weak[i], original[i]);
        assert_row_snapshot(original[i], search, titles[i], i, i == 2 ? 1 : 0);
    }
    guint64 revision = assert_row_snapshot(original[2], search, "Alpha", 2, 1);
    geezer_application_test_project_listing(application, &listing, search,
        GEEZER_CATALOGUE_SORT_TITLE_ASC, 1);
    const guint ascending[] = {2, 1, 3, 0};
    for (guint i = 0; i < 4; ++i) {
        GObject *row = g_list_model_get_item(model, i);
        g_assert_true(row == original[ascending[i]]);
        g_object_unref(row);
    }
    g_assert_cmpuint(assert_row_snapshot(original[2], search, "Alpha", 2, 1), ==, revision);
    geezer_application_test_project_listing(application, &listing, search,
        GEEZER_CATALOGUE_SORT_PROVIDER, 1);
    GeezerEntry *expanded = g_new0(GeezerEntry, 6);
    memcpy(expanded, entries, sizeof *entries * 4);
    g_free(entries);
    listing.entries = entries = expanded;
    for (guint i = 4; i < 6; ++i) {
        entries[i].kind = GEEZER_ENTITY_TRACK;
        entries[i].path = g_strdup(paths[i]);
        entries[i].play_path = g_strdup(paths[i]);
        entries[i].title = g_strdup(titles[i]);
    }
    listing.length = 6;
    RowChanges changes = {0};
    g_signal_connect(model, "items-changed", G_CALLBACK(record_row_changes), &changes);
    geezer_application_test_project_listing(application, &listing, search,
        GEEZER_CATALOGUE_SORT_PROVIDER, 1);
    g_assert_cmpuint(changes.calls, ==, 1);
    g_assert_cmpuint(changes.position, ==, 4);
    g_assert_cmpuint(changes.removed, ==, 0);
    g_assert_cmpuint(changes.added, ==, 2);
    for (guint i = 0; i < 4; ++i) {
        GObject *row = g_list_model_get_item(model, i);
        g_assert_true(row == original[i]);
        g_object_unref(row);
    }
    geezer_application_test_project_listing(application, &listing, search,
        GEEZER_CATALOGUE_SORT_TITLE_ASC, 1);
    GObject *third_duplicate = g_list_model_get_item(model, 0);
    g_assert_cmpuint(assert_row_snapshot(third_duplicate, search, "Aardvark", 5, 2), ==, revision);
    GObject *second_duplicate = g_list_model_get_item(model, 1);
    g_assert_true(second_duplicate == original[2]);
    g_object_unref(second_duplicate);
    g_object_unref(third_duplicate);

    /* A same-path fresh replacement gets new identities even for unchanged
     * prefix entries. Edited Favourites use this same controller generation. */
    g_free(entries[0].title);
    entries[0].title = g_strdup("Fresh Zulu");
    assert_row_snapshot(original[0], search, "Zulu", 0, 0);
    geezer_application_test_project_listing(application, &listing, search,
        GEEZER_CATALOGUE_SORT_PROVIDER, 2);
    for (guint i = 0; i < 4; ++i) {
        GObject *row = g_list_model_get_item(model, i);
        g_assert_true(row != original[i]);
        g_assert_cmpuint(assert_row_snapshot(row, search, i ? titles[i] : "Fresh Zulu", i, i == 2 ? 1 : 0), !=, revision);
        g_object_unref(row);
        g_object_unref(original[i]);
        g_assert_null(g_weak_ref_get(&weak[i]));
        g_weak_ref_clear(&weak[i]);
    }
    GObject *retained = g_list_model_get_item(model, 0);
    GWeakRef current;
    g_weak_ref_init(&current, retained);
    geezer_listing_clear(&listing);
    assert_row_snapshot(retained, search, "Fresh Zulu", 0, 0);
    g_object_unref(retained);
    g_object_unref(application);
    g_assert_null(g_weak_ref_get(&current));
    g_weak_ref_clear(&current);
}

static void test_fixed_track_order(gconstpointer path)
{
    g_autoptr(GeezerApplication) application = geezer_application_new(TRUE);
    GeezerEntry tracks[] = {
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/91", .play_path="/track/91", .title="Zulu"},
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/92", .play_path="/track/92", .title="Beta"},
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/91", .play_path="/track/91", .title="Alpha"}
    };
    GeezerListing playlist = {.kind=g_str_has_prefix(path, "/playlist/") ? GEEZER_ENTITY_PLAYLIST : GEEZER_ENTITY_NONE,
        .playable=TRUE, .play_path=(gchar *)path, .entries=tracks, .length=2, .has_more=TRUE};
    /* Bypass the dropdown: a stale sort must not reach the projection, even
     * when a continuation adds a duplicate that would sort ahead of the prefix. */
    GListModel *model = geezer_application_test_project_listing(application, &playlist,
        playlist.play_path, GEEZER_CATALOGUE_SORT_TITLE_ASC, 1);
    g_autoptr(GObject) first = g_list_model_get_item(model, 0);
    assert_row_snapshot(first, playlist.play_path, "Zulu", 0, 0);
    playlist.length = G_N_ELEMENTS(tracks);
    playlist.has_more = FALSE;
    geezer_application_test_project_listing(application, &playlist, playlist.play_path,
        GEEZER_CATALOGUE_SORT_TITLE_ASC, 1);
    g_assert_cmpuint(g_list_model_get_n_items(model), ==, playlist.length);
    for (guint i = 0; i < playlist.length; ++i) {
        g_autoptr(GObject) row = g_list_model_get_item(model, i);
        if (i == 0) g_assert_true(row == first);
        assert_row_snapshot(row, playlist.play_path, tracks[i].title, i, i == 2 ? 1 : 0);
    }
}

static void test_overview_row_release(void)
{
    /* Artist, Home and Search All have their own preview widgets. They must
     * not retain a second copy of the same entries in the hidden list model. */
    GeezerApplication *application = geezer_application_new(TRUE);
    GeezerEntry entries[] = {
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/91", .play_path="/track/91", .title="Alpha"},
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/92", .play_path="/track/92", .title="Beta"}
    };
    GeezerListing listing = {.kind=GEEZER_ENTITY_PLAYLIST, .entries=entries,
        .length=G_N_ELEMENTS(entries), .playable=TRUE};
    const gchar *paths[] = {"/artist/41", "/search/all?q=music", "/"};
    GListModel *model = NULL;
    for (guint i = 0; i < G_N_ELEMENTS(paths); ++i) {
        listing.kind = GEEZER_ENTITY_PLAYLIST;
        listing.search_all = FALSE;
        model = geezer_application_test_project_listing(application, &listing,
            "/playlist/500", GEEZER_CATALOGUE_SORT_PROVIDER, i * 2 + 1);
        g_assert_cmpuint(g_list_model_get_n_items(model), ==, G_N_ELEMENTS(entries));
        GObject *row = g_list_model_get_item(model, 0);
        assert_row_snapshot(row, "/playlist/500", "Alpha", 0, 0);
        GWeakRef weak;
        g_weak_ref_init(&weak, row);
        g_object_unref(row);

        listing.kind = i == 0 ? GEEZER_ENTITY_ARTIST : GEEZER_ENTITY_NONE;
        listing.search_all = i == 1;
        geezer_application_test_project_listing(application, &listing, paths[i],
            GEEZER_CATALOGUE_SORT_PROVIDER, i * 2 + 2);
        g_assert_cmpuint(g_list_model_get_n_items(model), ==, 0);
        g_assert_null(g_weak_ref_get(&weak));
        g_weak_ref_clear(&weak);
        g_assert_cmpstr(entries[0].title, ==, "Alpha");
    }
    g_object_unref(application);
}

static void assert_row_artists(GObject *row, const GeezerArtistCredit *expected, gsize count)
{
    GVariant *snapshot = geezer_application_test_row_artists(row);
    g_assert_true(g_variant_is_of_type(snapshot, G_VARIANT_TYPE("a(ss)")));
    g_assert_cmpuint(g_variant_n_children(snapshot), ==, count);
    for (gsize i = 0; i < count; ++i) {
        const gchar *name, *path;
        g_variant_get_child(snapshot, i, "(&s&s)", &name, &path);
        g_assert_cmpstr(name, ==, expected[i].name ? expected[i].name : "");
        g_assert_cmpstr(path, ==, expected[i].path ? expected[i].path : "");
    }
    g_variant_unref(snapshot);
}

static void test_album_row_credit_ownership(void)
{
    /* Album presentation must not borrow artist arrays/strings from provider
     * pages, and ordinary continuation must keep owned rows. */
    const GeezerArtistCredit original[] = {
        {.name="Album lead", .path="/artist/41", .role=0, .order=1},
        {.name="Guest", .path="/artist/42", .role=5, .order=2}
    };
    GeezerApplication *application = geezer_application_new(TRUE);
    GeezerListing listing = {.kind=GEEZER_ENTITY_ALBUM, .playable=TRUE,
        .album_artist_mode=GEEZER_ALBUM_ARTISTS_WITH,
        .album_artists=geezer_artist_credits_copy(original, 1), .n_album_artists=1,
        .entries=g_new0(GeezerEntry, 2), .length=2};
    for (guint i = 0; i < 2; ++i) {
        GeezerEntry *entry = &listing.entries[i];
        entry->kind = GEEZER_ENTITY_TRACK;
        entry->path = g_strdup_printf("/track/%u", 91 + i);
        entry->play_path = g_strdup(entry->path);
        entry->title = g_strdup(i ? "Beta" : "Zulu");
        entry->track_number = i ? 0 : 7;
        entry->artists_known = TRUE;
        entry->n_artists = i ? 1 : 2;
        entry->artists = geezer_artist_credits_copy(original, entry->n_artists);
    }
    GListModel *model = geezer_application_test_project_listing(application, &listing,
        "/album/500", GEEZER_CATALOGUE_SORT_PROVIDER, 1);
    GObject *first = g_list_model_get_item(model, 0);
    GObject *second = g_list_model_get_item(model, 1);
    assert_row_artists(first, original, 2);
    assert_row_artists(second, original, 1);
    /* Number 7 is not this row's provider ordinal.
     * Missing provider metadata falls back to the immutable source ordinal. */
    g_assert_cmpuint(geezer_application_test_row_track_number(first), ==, 7);
    g_assert_cmpuint(geezer_application_test_row_track_number(second), ==, 2);
    geezer_application_test_project_listing(application, &listing, "/album/500",
        GEEZER_CATALOGUE_SORT_TITLE_ASC, 1);
    GObject *sorted = g_list_model_get_item(model, 0);
    g_assert_true(sorted == first);
    g_assert_cmpuint(geezer_application_test_row_track_number(sorted), ==, 7);
    g_object_unref(sorted);
    sorted = g_list_model_get_item(model, 1);
    g_assert_true(sorted == second);
    g_assert_cmpuint(geezer_application_test_row_track_number(sorted), ==, 2);
    g_object_unref(sorted);

    GeezerEntry *expanded = g_new0(GeezerEntry, 4);
    memcpy(expanded, listing.entries, sizeof *expanded * 2);
    g_free(listing.entries);
    listing.entries = expanded;
    listing.length = 4;
    const GeezerArtistCredit unknown = {.name="Unlinked artist", .role=-1};
    expanded[2] = (GeezerEntry){.kind=GEEZER_ENTITY_TRACK,
        .path=g_strdup("/track/93"), .play_path=g_strdup("/track/93"), .title=g_strdup("Alpha"),
        .artists=geezer_artist_credits_copy(&unknown, 1), .n_artists=1, .artists_known=FALSE};
    /* A later disk may restart numbering. Keep its supplied 2. */
    expanded[3] = (GeezerEntry){.kind=GEEZER_ENTITY_TRACK,
        .path=g_strdup("/track/94"), .play_path=g_strdup("/track/94"), .title=g_strdup("Aardvark"),
        .track_number=2, .artists=geezer_artist_credits_copy(original, 1),
        .n_artists=1, .artists_known=TRUE};
    geezer_application_test_project_listing(application, &listing, "/album/500",
        GEEZER_CATALOGUE_SORT_TITLE_ASC, 1);
    sorted = g_list_model_get_item(model, 0);
    g_assert_true(sorted == first);
    assert_row_artists(sorted, original, 2);
    g_assert_cmpuint(geezer_application_test_row_track_number(sorted), ==, 7);
    g_object_unref(sorted);
    sorted = g_list_model_get_item(model, 1);
    g_assert_true(sorted == second);
    g_assert_cmpuint(geezer_application_test_row_track_number(sorted), ==, 2);
    g_object_unref(sorted);
    sorted = g_list_model_get_item(model, 2);
    assert_row_artists(sorted, &unknown, 1);
    g_assert_cmpuint(geezer_application_test_row_track_number(sorted), ==, 3);
    g_object_unref(sorted);
    sorted = g_list_model_get_item(model, 3);
    g_assert_cmpuint(geezer_application_test_row_track_number(sorted), ==, 2);
    g_object_unref(sorted);

    g_free(expanded[0].artists[1].name);
    expanded[0].artists[1].name = g_strdup("Replacement guest");
    g_free(expanded[0].artists[1].path);
    expanded[0].artists[1].path = g_strdup("/artist/43");
    expanded[0].track_number = 9;
    assert_row_artists(first, original, 2);
    g_assert_cmpuint(geezer_application_test_row_track_number(first), ==, 7);
    geezer_application_test_project_listing(application, &listing, "/album/500",
        GEEZER_CATALOGUE_SORT_PROVIDER, 2);
    GObject *replacement = g_list_model_get_item(model, 0);
    g_assert_true(replacement != first);
    g_assert_cmpuint(geezer_application_test_row_track_number(replacement), ==, 9);
    GeezerArtistCredit changed[] = {original[0],
        {.name="Replacement guest", .path="/artist/43", .role=5, .order=2}};
    assert_row_artists(replacement, changed, G_N_ELEMENTS(changed));
    listing.kind = GEEZER_ENTITY_PLAYLIST;
    geezer_application_test_project_listing(application, &listing, "/playlist/500",
        GEEZER_CATALOGUE_SORT_PROVIDER, 3);
    sorted = g_list_model_get_item(model, 0);
    g_assert_cmpuint(geezer_application_test_row_track_number(sorted), ==, 0);
    g_object_unref(sorted);
    geezer_listing_clear(&listing);
    assert_row_artists(replacement, changed, G_N_ELEMENTS(changed));
    assert_row_artists(first, original, 2);
    g_assert_cmpuint(geezer_application_test_row_track_number(replacement), ==, 9);
    g_assert_cmpuint(geezer_application_test_row_track_number(first), ==, 7);
    GWeakRef weak;
    g_weak_ref_init(&weak, replacement);
    g_object_unref(first);
    g_object_unref(second);
    g_object_unref(replacement);
    g_object_unref(application);
    g_assert_null(g_weak_ref_get(&weak));
    g_weak_ref_clear(&weak);
}

static void assert_disk_section(GListModel *model, guint position, guint start, guint end)
{
    g_assert_true(GTK_IS_SECTION_MODEL(model));
    guint actual_start, actual_end;
    gtk_section_model_get_section(GTK_SECTION_MODEL(model), position, &actual_start, &actual_end);
    g_assert_cmpuint(actual_start, ==, start);
    g_assert_cmpuint(actual_end, ==, end);
}

typedef struct {
    GPtrArray *rows;
    guint changes;
} CatalogueObserver;

/* A list consumer may query every row from inside an items-changed handler.
 * Check that each notification describes the state visible at that instant,
 * rather than checking only the final state after all disk slices update. */
static GPtrArray *catalogue_snapshot(GListModel *model)
{
    GPtrArray *rows = g_ptr_array_new_with_free_func(g_object_unref);
    guint count = g_list_model_get_n_items(model);
    guint section_end = 0;
    for (guint i = 0; i < count; ++i) {
        GObject *row = g_list_model_get_item(model, i);
        g_assert_nonnull(row);
        g_ptr_array_add(rows, row);
        guint start, end;
        gtk_section_model_get_section(GTK_SECTION_MODEL(model), i, &start, &end);
        g_assert_cmpuint(start, <=, i);
        g_assert_cmpuint(end, >, i);
        g_assert_cmpuint(end, <=, count);
        if (i == section_end) {
            g_assert_cmpuint(start, ==, i);
            section_end = end;
        } else {
            g_assert_cmpuint(end, ==, section_end);
        }
    }
    g_assert_null(g_list_model_get_item(model, count));
    assert_disk_section(model, count, count, G_MAXUINT);
    return rows;
}

static void observe_catalogue_change(GListModel *model, guint position,
                                     guint removed, guint added, CatalogueObserver *observer)
{
    g_assert_cmpuint(position, <=, observer->rows->len);
    g_assert_cmpuint(removed, <=, observer->rows->len - position);
    GPtrArray *current = catalogue_snapshot(model);
    g_assert_cmpuint(current->len, ==, observer->rows->len - removed + added);
    for (guint i = 0; i < position; ++i)
        g_assert_true(current->pdata[i] == observer->rows->pdata[i]);
    for (guint i = position + removed; i < observer->rows->len; ++i)
        g_assert_true(current->pdata[i - removed + added] == observer->rows->pdata[i]);
    g_ptr_array_unref(observer->rows);
    observer->rows = current;
    ++observer->changes;
}

static void test_catalogue_notification_consistency(void)
{
    GeezerApplication *application = geezer_application_new(TRUE);
    GeezerEntry entries[80] = {{0}};
    gchar paths[80][32], titles[80][32];
    for (guint i = 0; i < G_N_ELEMENTS(entries); ++i) {
        g_snprintf(paths[i], sizeof paths[i], "/track/%u", 3000 + i);
        g_snprintf(titles[i], sizeof titles[i], "Track %02u", 80 - i);
        entries[i] = (GeezerEntry){.kind=GEEZER_ENTITY_TRACK, .path=paths[i],
            .play_path=paths[i], .title=titles[i],
            .disk_number=i < 8 ? 1 : i < 14 ? 2 : i < 24 ? 3 : 4,
            .track_number=i < 8 ? i + 1 : i < 14 ? i - 7 : i < 24 ? i - 13 : i - 23};
    }
    GeezerListing listing = {.kind=GEEZER_ENTITY_PLAYLIST, .playable=TRUE,
        .entries=entries};
    GListModel *model = geezer_application_test_project_listing(application, &listing,
        "/playlist/500", GEEZER_CATALOGUE_SORT_PROVIDER, 1);
    CatalogueObserver observer = {.rows=catalogue_snapshot(model)};
    g_signal_connect(model, "items-changed", G_CALLBACK(observe_catalogue_change), &observer);

    listing.length = G_N_ELEMENTS(entries);
    geezer_application_test_project_listing(application, &listing, "/playlist/500",
        GEEZER_CATALOGUE_SORT_PROVIDER, 1);
    /* Opening a shorter album replaces both the rows and their disk layout.
     * Later slices must not reveal new rows before their own notification. */
    listing.kind = GEEZER_ENTITY_ALBUM;
    listing.album_multiple_disks = TRUE;
    listing.length = 18;
    geezer_application_test_project_listing(application, &listing, "/album/500",
        GEEZER_CATALOGUE_SORT_PROVIDER, 2);
    assert_disk_section(model, 14, 14, 18);
    /* Ordinary continuation still updates the existing rows in place, even
     * when it both extends the last disk and introduces a new disk. */
    listing.length = 40;
    geezer_application_test_project_listing(application, &listing, "/album/500",
        GEEZER_CATALOGUE_SORT_PROVIDER, 2);
    assert_disk_section(model, 24, 24, 40);
    listing.length = 20;
    geezer_application_test_project_listing(application, &listing, "/album/500",
        GEEZER_CATALOGUE_SORT_PROVIDER, 3);
    assert_disk_section(model, 14, 14, 20);

    const gchar *search = "/search/track?q=notification";
    listing.kind = GEEZER_ENTITY_NONE;
    listing.album_multiple_disks = FALSE;
    listing.length = 4;
    geezer_application_test_project_listing(application, &listing, search,
        GEEZER_CATALOGUE_SORT_PROVIDER, 4);
    guint before_sort = observer.changes;
    geezer_application_test_project_listing(application, &listing, search,
        GEEZER_CATALOGUE_SORT_TITLE_ASC, 4);
    g_assert_cmpuint(observer.changes, >, before_sort);
    /* Also cover an album larger than the previous search result: newly created
     * ranges initially reach beyond the old backing store. */
    listing.kind = GEEZER_ENTITY_ALBUM;
    listing.album_multiple_disks = TRUE;
    listing.length = 30;
    geezer_application_test_project_listing(application, &listing, "/album/500",
        GEEZER_CATALOGUE_SORT_PROVIDER, 5);
    assert_disk_section(model, 24, 24, 30);
    listing.length = 0;
    geezer_application_test_project_listing(application, &listing, "/album/500",
        GEEZER_CATALOGUE_SORT_PROVIDER, 6);
    g_assert_cmpuint(observer.rows->len, ==, 0);
    g_assert_cmpuint(observer.changes, >, 0);
    g_signal_handlers_disconnect_by_data(model, &observer);
    g_ptr_array_unref(observer.rows);
    g_object_unref(application);
}

static void test_album_disk_sections(void)
{
    GeezerApplication *application = geezer_application_new(TRUE);
    GeezerEntry entries[55] = {{0}};
    gchar paths[55][32], titles[55][32];
    for (guint i = 0; i < G_N_ELEMENTS(entries); ++i) {
        g_snprintf(paths[i], sizeof paths[i], "/track/%u", 2000 + i);
        g_snprintf(titles[i], sizeof titles[i], "Track %02u", 55 - i);
        entries[i] = (GeezerEntry){.kind=GEEZER_ENTITY_TRACK, .path=paths[i],
            .play_path=paths[i], .title=titles[i], .subtitle="Album artist",
            .disk_number=i < 12 ? 1 : i < 50 ? 2 : 3,
            .track_number=i < 12 ? i + 1 : i < 50 ? i - 11 : i - 49};
    }
    GeezerListing listing = {.kind=GEEZER_ENTITY_ALBUM, .playable=TRUE,
        .album_multiple_disks=TRUE, .entries=entries, .length=10, .has_more=TRUE};
    GListModel *model = geezer_application_test_project_listing(application, &listing,
        "/album/500", GEEZER_CATALOGUE_SORT_TITLE_ASC, 1);
    g_assert_cmpuint(g_list_model_get_n_items(model), ==, 10);
    assert_disk_section(model, 0, 0, 10);
    assert_disk_section(model, 9, 0, 10);
    GObject *first = g_list_model_get_item(model, 0);
    GObject *first_disk = g_object_ref(G_OBJECT(gtk_flatten_list_model_get_model_for_item(GTK_FLATTEN_LIST_MODEL(model), 0)));
    GtkSingleSelection *single = gtk_single_selection_new(g_object_ref(model));
    GtkMultiSelection *multi = gtk_multi_selection_new(g_object_ref(model));
    gtk_single_selection_set_selected(single, 8);
    gtk_selection_model_select_item(GTK_SELECTION_MODEL(multi), 9, FALSE);

    listing.length = 20;
    geezer_application_test_project_listing(application, &listing, "/album/500",
        GEEZER_CATALOGUE_SORT_TITLE_DESC, 1);
    g_assert_cmpuint(g_list_model_get_n_items(model), ==, 20);
    assert_disk_section(model, 11, 0, 12);
    assert_disk_section(model, 12, 12, 20);
    assert_disk_section(G_LIST_MODEL(single), 13, 12, 20);
    assert_disk_section(G_LIST_MODEL(multi), 1, 0, 12);
    g_assert_true(first_disk == G_OBJECT(gtk_flatten_list_model_get_model_for_item(GTK_FLATTEN_LIST_MODEL(model), 0)));
    GObject *same = g_list_model_get_item(model, 0);
    g_assert_true(same == first);
    g_object_unref(same);
    g_assert_cmpuint(gtk_single_selection_get_selected(single), ==, 8);
    g_assert_true(gtk_selection_model_is_selected(GTK_SELECTION_MODEL(multi), 9));
    gtk_selection_model_select_item(GTK_SELECTION_MODEL(multi), 12, FALSE);
    GObject *second_disk = g_object_ref(G_OBJECT(gtk_flatten_list_model_get_model_for_item(GTK_FLATTEN_LIST_MODEL(model), 12)));

    listing.length = 50;
    geezer_application_test_project_listing(application, &listing, "/album/500",
        GEEZER_CATALOGUE_SORT_ARTIST_ASC, 1);
    assert_disk_section(model, 49, 12, 50);
    g_assert_true(second_disk == G_OBJECT(gtk_flatten_list_model_get_model_for_item(GTK_FLATTEN_LIST_MODEL(model), 12)));
    listing.length = G_N_ELEMENTS(entries);
    listing.has_more = FALSE;
    geezer_application_test_project_listing(application, &listing, "/album/500",
        GEEZER_CATALOGUE_SORT_DATE_DESC, 1);
    assert_disk_section(model, 49, 12, 50);
    assert_disk_section(model, 50, 50, 55);
    assert_disk_section(model, 55, 55, G_MAXUINT);
    g_assert_cmpuint(g_list_model_get_n_items(model), ==, G_N_ELEMENTS(entries));
    g_assert_cmpuint(gtk_single_selection_get_selected(single), ==, 8);
    g_assert_true(gtk_selection_model_is_selected(GTK_SELECTION_MODEL(multi), 9));
    g_assert_true(gtk_selection_model_is_selected(GTK_SELECTION_MODEL(multi), 12));
    for (guint i = 0; i < G_N_ELEMENTS(entries); ++i) {
        GObject *row = g_list_model_get_item(model, i);
        GVariant *snapshot = geezer_application_test_row_snapshot(row);
        guint64 revision;
        guint position, occurrence;
        const gchar *listing_path, *path, *title;
        g_variant_get(snapshot, "(t&s&suu&s)", &revision, &listing_path, &path, &position, &occurrence, &title);
        g_assert_cmpstr(listing_path, ==, "/album/500");
        g_assert_cmpstr(path, ==, paths[i]);
        g_assert_cmpstr(title, ==, titles[i]);
        g_assert_cmpuint(position, ==, i);
        g_assert_cmpuint(occurrence, ==, 0);
        g_assert_cmpuint(geezer_application_test_row_track_number(row), ==, entries[i].track_number);
        g_variant_unref(snapshot);
        g_object_unref(row);
    }
    /* Unknown disk metadata forms an unlabeled range; it is not guessed from
     * a track-number restart or silently assigned to the surrounding disk. */
    entries[13].disk_number = 0;
    entries[13].track_number = 1;
    geezer_application_test_project_listing(application, &listing, "/album/500",
        GEEZER_CATALOGUE_SORT_PROVIDER, 2);
    assert_disk_section(model, 13, 13, 14);
    assert_disk_section(model, 14, 14, 50);
    /* Ordinary single-disk albums and other views do not acquire disk sections. */
    listing.album_multiple_disks = FALSE;
    geezer_application_test_project_listing(application, &listing, "/album/500",
        GEEZER_CATALOGUE_SORT_DATE_ASC, 3);
    assert_disk_section(model, 13, 0, 55);
    const gchar *search = "/search/track?q=sections";
    listing.kind = GEEZER_ENTITY_NONE;
    listing.album_multiple_disks = TRUE;
    geezer_application_test_project_listing(application, &listing, search,
        GEEZER_CATALOGUE_SORT_TITLE_ASC, 4);
    assert_disk_section(model, 50, 0, 55);
    GObject *sorted = g_list_model_get_item(model, 0);
    assert_row_snapshot(sorted, search, titles[54], 54, 0);
    g_object_unref(sorted);
    listing.length = 0;
    geezer_application_test_project_listing(application, &listing, search,
        GEEZER_CATALOGUE_SORT_PROVIDER, 5);
    g_assert_cmpuint(g_list_model_get_n_items(model), ==, 0);
    assert_disk_section(model, 0, 0, G_MAXUINT);
    g_object_unref(single);
    g_object_unref(multi);
    g_object_unref(first);
    g_object_unref(first_disk);
    g_object_unref(second_disk);
    g_object_unref(application);
}

static void prepare_browser_fixture(GuiRun *run, GtkWindow *window)
{
    static GeezerEntry entries[80];
    static GeezerListing listing = {.entries=entries, .length=G_N_ELEMENTS(entries), .playable=TRUE};
    for (guint i = 0; i < G_N_ELEMENTS(entries); i++) {
        entries[i].kind = GEEZER_ENTITY_TRACK;
        entries[i].title = "Scroll fixture";
    }
    /* Use the normal rendering route: an empty page now correctly leaves
     * all common browser views detached, so it has no view model to mutate. */
    geezer_application_test_display_listing(run->application, &listing, "/loved");
    GtkListView *list = GTK_LIST_VIEW(find_named(GTK_WIDGET(window), "browser-list"));
    run->browser_model = g_object_ref(gtk_list_view_get_model(list));
    g_assert_true(assert_browser_models(window, "list") == run->browser_model);
    gtk_single_selection_set_selected(GTK_SINGLE_SELECTION(run->browser_model), 37);
    GtkWidget *search = find_named(GTK_WIDGET(window), "search-entry");
    /* Preserve the query, not an active suggestion popup. Signed-in suggestions
     * resize the viewport independently of Queue and would move its scroll anchor. */
    g_assert_true(gtk_widget_grab_focus(find_named(GTK_WIDGET(window), "queue-toggle")));
    gtk_editable_set_text(GTK_EDITABLE(search), "Keep this search");
    GtkScrolledWindow *scroll = GTK_SCROLLED_WINDOW(gtk_widget_get_ancestor(GTK_WIDGET(list), GTK_TYPE_SCROLLED_WINDOW));
    run->browser_scroll = g_object_ref(gtk_scrolled_window_get_vadjustment(scroll));
    g_signal_connect(run->browser_model, "items-changed", G_CALLBACK(model_changed), &run->browser_changes);
}

static void assert_browser_preserved(GuiRun *run, GtkWindow *window)
{
    GtkListView *list = GTK_LIST_VIEW(find_named(GTK_WIDGET(window), "browser-list"));
    g_assert_true(gtk_list_view_get_model(list) == run->browser_model);
    g_assert_true(assert_browser_models(window, "list") == run->browser_model);
    g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(run->browser_model)), ==, 80);
    g_assert_cmpuint(gtk_single_selection_get_selected(GTK_SINGLE_SELECTION(run->browser_model)), ==, 37);
    g_assert_cmpuint(run->browser_changes, ==, 0);
    GtkWidget *search = find_named(GTK_WIDGET(window), "search-entry");
    g_assert_cmpstr(gtk_editable_get_text(GTK_EDITABLE(search)), ==, "Keep this search");
    GtkAdjustment *scroll = gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(list));
    g_assert_true(scroll == run->browser_scroll);
    /* GTK may round the list's scroll anchor by one logical pixel when the
     * Queue changes the allocation. Always compare to the original position. */
    g_assert_cmpfloat(fabs(gtk_adjustment_get_value(scroll) - run->scroll_position), <=, 1.0);
    g_assert_false(g_action_group_get_action_enabled(G_ACTION_GROUP(run->application), "back"));
}

static void write_u16(guint8 *destination, guint16 value)
{ value = GUINT16_TO_LE(value); memcpy(destination, &value, sizeof value); }
static void write_u32(guint8 *destination, guint32 value)
{ value = GUINT32_TO_LE(value); memcpy(destination, &value, sizeof value); }

static guint8 *make_audio_at(gsize *length, guint rate)
{
    /* Thirty seconds of mono PCM silence, generated in C. Playback uses the
     * application's clocked test sink and never opens the user's audio device. */
    const guint32 samples = rate * 30, data_size = samples * 2;
    guint8 *wav = g_malloc0(44 + data_size);
    memcpy(wav, "RIFF", 4); write_u32(wav + 4, 36 + data_size);
    memcpy(wav + 8, "WAVEfmt ", 8); write_u32(wav + 16, 16);
    write_u16(wav + 20, 1); write_u16(wav + 22, 1);
    write_u32(wav + 24, rate); write_u32(wav + 28, rate * 2);
    write_u16(wav + 32, 2); write_u16(wav + 34, 16);
    memcpy(wav + 36, "data", 4); write_u32(wav + 40, data_size);
    *length = 44 + data_size;
    return wav;
}

static guint8 *make_audio(gsize *length) { return make_audio_at(length, 8000); }

static void play_fixture_track_at(GeezerController *controller, guint rate)
{
    connect_source_audio_at(geezer_controller_player(controller), "source-audio", rate);
    geezer_controller_open_uri(controller, FIXTURE_LINK);
    while (geezer_controller_position(controller) <= 0) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpstr(geezer_controller_current(controller)->source_track_id, ==, "123456");
}

static void play_fixture_track(GeezerController *controller) { play_fixture_track_at(controller, 8000); }

typedef struct {
    guint calls;
    gchar *name;
    GVariant *target;
} CatalogueActions;

static gboolean catalogue_action(GeezerApplication *application, const gchar *name,
                                  GVariant *target, gpointer data)
{
    (void)application;
    CatalogueActions *actions = data;
    actions->calls++;
    g_free(actions->name);
    actions->name = g_strdup(name);
    g_clear_pointer(&actions->target, g_variant_unref);
    actions->target = target ? g_variant_ref(target) : NULL;
    return TRUE; /* View-only test: never contact a service or start playback. */
}

static void assert_string_action(CatalogueActions *actions, const gchar *name, const gchar *target)
{
    g_assert_cmpstr(actions->name, ==, name);
    g_assert_true(g_variant_is_of_type(actions->target, G_VARIANT_TYPE_STRING));
    g_assert_cmpstr(g_variant_get_string(actions->target, NULL), ==, target);
}

static void activate_caption(GtkWidget *caption, const gchar *path)
{
    gchar *uri = g_strconcat("https://www.deezer.com", path, NULL);
    gboolean handled = FALSE;
    g_signal_emit_by_name(caption, "activate-link", uri, &handled);
    g_assert_true(handled);
    g_free(uri);
}

/* Borrow the root model whether the button or its explicit popover owns it. */
static GMenuModel *button_menu_model(GtkMenuButton *button)
{
    GMenuModel *model = gtk_menu_button_get_menu_model(button);
    if (model) return model;
    GtkPopover *popover = gtk_menu_button_get_popover(button);
    return GTK_IS_POPOVER_MENU(popover) ? gtk_popover_menu_get_menu_model(GTK_POPOVER_MENU(popover)) : NULL;
}

static void assert_pointer_menu(GtkPopover *popup, GtkWidget *source, float x, float y)
{
    GdkRectangle rect;
    graphene_point_t point;
    g_assert_true(gtk_popover_get_pointing_to(popup, &rect));
    g_assert_true(gtk_widget_compute_point(gtk_widget_get_parent(GTK_WIDGET(popup)), source,
        &GRAPHENE_POINT_INIT(rect.x, rect.y), &point));
    g_assert_cmpfloat_with_epsilon(point.x, x, 1.01);
    g_assert_cmpfloat_with_epsilon(point.y, y, 1.01);
    g_assert_cmpint(gtk_popover_get_position(popup), ==, GTK_POS_RIGHT);
    g_assert_false(gtk_popover_get_has_arrow(popup));
}

static void assert_button_menu(GtkPopover *popup)
{
    GdkRectangle rect;
    g_assert_false(gtk_popover_get_pointing_to(popup, &rect));
    g_assert_cmpint(gtk_popover_get_position(popup), ==, GTK_POS_BOTTOM);
    g_assert_true(gtk_popover_get_has_arrow(popup));
    g_assert_cmpint(gtk_widget_get_valign(GTK_WIDGET(popup)), ==, GTK_ALIGN_FILL);
}

static void assert_unbuilt_menu(GtkMenuButton *button)
{
    g_assert_true(GTK_IS_MENU_BUTTON(button));
    g_assert_null(gtk_menu_button_get_popover(button));
    g_assert_null(gtk_menu_button_get_menu_model(button));
}

/* Inspect the installed model, but return focus to the window for subsequent
 * interactions. An absent menu must not make a negative action check pass. */
static GMenuModel *close_row_menu(GtkMenuButton *button)
{
    GtkPopover *popup = gtk_menu_button_get_popover(button);
    g_assert_true(GTK_IS_POPOVER_MENU(popup));
    g_assert_true(gtk_widget_get_mapped(GTK_WIDGET(popup)));
    gtk_menu_button_popdown(button);
    GMenuModel *model = button_menu_model(button);
    g_assert_nonnull(model);
    return model;
}

static GMenuModel *inspect_row_menu(GtkMenuButton *button)
{
    gtk_menu_button_popup(button);
    return close_row_menu(button);
}

static GVariant *find_menu_target(GMenuModel *model, const gchar *label, const gchar *action)
{
    for (gint i = 0; i < g_menu_model_get_n_items(model); i++) {
        gchar *text = NULL;
        g_menu_model_get_item_attribute(model, i, G_MENU_ATTRIBUTE_LABEL, "s", &text);
        gboolean match = !g_strcmp0(text, label);
        g_free(text);
        if (match) {
            gchar *actual = NULL;
            g_assert_true(g_menu_model_get_item_attribute(model, i, G_MENU_ATTRIBUTE_ACTION, "s", &actual));
            g_assert_cmpstr(actual, ==, action);
            g_free(actual);
            return g_menu_model_get_item_attribute_value(model, i, G_MENU_ATTRIBUTE_TARGET, NULL);
        }
        const gchar *links[] = {G_MENU_LINK_SECTION, G_MENU_LINK_SUBMENU};
        for (guint j = 0; j < G_N_ELEMENTS(links); ++j) {
            GMenuModel *child = g_menu_model_get_item_link(model, i, links[j]);
            if (child) {
                GVariant *target = find_menu_target(child, label, action);
                g_object_unref(child);
                if (target) return target;
            }
        }
    }
    return NULL;
}

static void assert_track_mix(GMenuModel *model, const gchar *path)
{
    g_autoptr(GVariant) mix = find_menu_target(model, "Start Track Mix", "app.play-path");
    if (!path) g_assert_null(mix);
    else {
        g_assert_nonnull(mix);
        g_assert_cmpstr(g_variant_get_string(mix, NULL), ==, path);
    }
}

static void assert_copy_link(GMenuModel *model, const gchar *path)
{
    gint last = g_menu_model_get_n_items(model) - 1;
    g_autoptr(GMenuModel) section = g_menu_model_get_item_link(model, last, G_MENU_LINK_SECTION);
    g_assert_nonnull(section);
    gboolean track = g_str_has_prefix(path, "/track/");
    g_assert_cmpint(g_menu_model_get_n_items(section), ==, track ? 2 : 1);
    g_autoptr(GVariant) credits = find_menu_target(section, "Show Credits", "app.track-credits");
    if (track) {
        g_assert_nonnull(credits);
        g_assert_cmpstr(g_variant_get_string(credits, NULL), ==, path);
    } else g_assert_null(credits);
    g_autoptr(GVariant) target = find_menu_target(section, "Copy Deezer Link", "app.copy-link");
    g_assert_nonnull(target);
    g_assert_cmpstr(g_variant_get_string(target, NULL), ==, path);
}

static GMenuModel *inspect_preview_menu(GtkWidget *tracks, GVariant *listed_target)
{
    GtkMenuButton *button = GTK_MENU_BUTTON(find_named(tracks, "track-menu"));
    assert_unbuilt_menu(button);
    GMenuModel *menu = inspect_row_menu(button);
    g_autoptr(GVariant) play = find_menu_target(menu, "Play", "app.play-listed");
    g_assert_nonnull(play);
    g_assert_cmpvariant(play, listed_target);
    g_assert_null(find_menu_target(menu, "Select", "app.select-item"));
    return menu;
}

static guint widget_child_count(GtkWidget *parent)
{
    guint count = 0;
    for (GtkWidget *child = gtk_widget_get_first_child(parent); child;
         child = gtk_widget_get_next_sibling(child)) count++;
    return count;
}

static guint visible_child_count(GtkWidget *parent)
{
    guint count = 0;
    for (GtkWidget *child = gtk_widget_get_first_child(parent); child;
         child = gtk_widget_get_next_sibling(child))
        if (gtk_widget_get_visible(child)) count++;
    return count;
}

static GtkWidget *visible_sibling(GtkWidget *widget)
{
    while (widget && !gtk_widget_get_visible(widget)) widget = gtk_widget_get_next_sibling(widget);
    return widget;
}

static GtkWidget *artist_groups(GtkWindow *window, guint count)
{
    GtkWidget *groups = find_named(GTK_WIDGET(window), "artist-releases");
    g_assert_true(GTK_IS_BOX(groups));
    g_assert_cmpuint(widget_child_count(groups), ==, count);
    g_assert_cmpuint(visible_child_count(groups), ==, count);
    return groups;
}

static GtkAdjustment *discography_scroll(GtkWindow *window)
{
    GtkWidget *groups = find_named(GTK_WIDGET(window), "artist-releases");
    GtkWidget *scroll = gtk_widget_get_ancestor(groups, GTK_TYPE_SCROLLED_WINDOW);
    return gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroll));
}

static guint release_card_count(GtkWidget *groups)
{
    guint count = 0;
    for (GtkWidget *section = gtk_widget_get_first_child(groups); section; section = gtk_widget_get_next_sibling(section))
        count += widget_child_count(gtk_widget_get_last_child(section));
    return count;
}

static void scroll_release_batch(GtkWindow *window)
{
    GtkWidget *groups = find_named(GTK_WIDGET(window), "artist-releases");
    GtkAdjustment *adj = discography_scroll(window);
    guint before = release_card_count(groups);
    gint64 deadline = g_get_monotonic_time() + 2 * G_TIME_SPAN_SECOND;
    /* Page restoration can reset the adjustment before the first layout. */
    do {
        gtk_adjustment_set_value(adj, gtk_adjustment_get_upper(adj));
        gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    } while (release_card_count(groups) == before && g_get_monotonic_time() < deadline);
    g_assert_cmpuint(release_card_count(groups), >, before);
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window)); /* Lay out the new cards. */
}

static GtkFlowBox *assert_release_group(GtkWidget *groups, guint index, const gchar *title, guint count)
{
    GtkWidget *group = visible_sibling(gtk_widget_get_first_child(groups));
    for (guint i = 0; i < index && group; ++i) group = visible_sibling(gtk_widget_get_next_sibling(group));
    g_assert_true(GTK_IS_BOX(group));
    GtkWidget *child = visible_sibling(gtk_widget_get_first_child(group));
    if (index) {
        g_assert_true(GTK_IS_SEPARATOR(child));
        g_assert_cmpint(gtk_orientable_get_orientation(GTK_ORIENTABLE(child)), ==, GTK_ORIENTATION_HORIZONTAL);
        child = visible_sibling(gtk_widget_get_next_sibling(child));
    }
    g_assert_true(GTK_IS_LABEL(child));
    g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(child)), ==, title);
    child = visible_sibling(gtk_widget_get_next_sibling(child));
    g_assert_true(GTK_IS_FLOW_BOX(child));
    g_assert_cmpuint(visible_child_count(child), ==, count);
    g_assert_null(visible_sibling(gtk_widget_get_next_sibling(child)));
    return GTK_FLOW_BOX(child);
}

static GtkWidget *assert_card_path(GtkFlowBox *flow, guint index, const gchar *path)
{
    GtkFlowBoxChild *child = gtk_flow_box_get_child_at_index(flow, index);
    g_assert_true(GTK_IS_FLOW_BOX_CHILD(child));
    g_assert_true(gtk_widget_is_visible(GTK_WIDGET(child)));
    GtkWidget *card = gtk_flow_box_child_get_child(child);
    GtkWidget *open = find_named(card, "card-open-button");
    g_assert_true(GTK_IS_BUTTON(open));
    g_assert_cmpstr(gtk_actionable_get_action_name(GTK_ACTIONABLE(open)), ==, "app.browse");
    GVariant *target = gtk_actionable_get_action_target_value(GTK_ACTIONABLE(open));
    g_assert_nonnull(target);
    g_assert_cmpstr(g_variant_get_string(target, NULL), ==, path);
    return card;
}

static void assert_artist_caption(GtkWidget *artist, GtkWidget *title)
{
    g_assert_nonnull(artist);
    g_assert_nonnull(title);
    GtkWidget *label = GTK_IS_BUTTON(artist) ? gtk_button_get_child(GTK_BUTTON(artist)) : artist;
    g_assert_true(GTK_IS_LABEL(label));
    g_assert_true(gtk_widget_has_css_class(label, "caption"));
    g_assert_false(gtk_widget_has_css_class(title, "caption"));
    /* Listing/style changes above may not have reached a layout frame yet.
     * Fresh contexts use the current CSS instead of a cached label context. */
    PangoContext *artist_context = gtk_widget_create_pango_context(label);
    PangoContext *title_context = gtk_widget_create_pango_context(title);
    const PangoFontDescription *artist_font = pango_context_get_font_description(artist_context);
    const PangoFontDescription *title_font = pango_context_get_font_description(title_context);
    g_assert_nonnull(artist_font);
    g_assert_nonnull(title_font);
    g_assert_cmpint(pango_font_description_get_size(artist_font), >, 0);
    g_assert_cmpint(pango_font_description_get_size(artist_font), <, pango_font_description_get_size(title_font));
    g_object_unref(artist_context);
    g_object_unref(title_context);
    if (GTK_IS_BUTTON(artist)) {
        /* Smaller text keeps a real, focusable button with extra hit height;
         * applying the caption to both parent and child would shrink twice. */
        g_assert_false(gtk_widget_has_css_class(artist, "caption"));
        g_assert_true(gtk_widget_get_focusable(artist));
        g_assert_true(gtk_widget_get_can_target(artist));
        gint button_height, label_height;
        gtk_widget_measure(artist, GTK_ORIENTATION_VERTICAL, -1, &button_height, NULL, NULL, NULL);
        gtk_widget_measure(label, GTK_ORIENTATION_VERTICAL, -1, &label_height, NULL, NULL, NULL);
        g_assert_cmpint(button_height, >, label_height);
    }
}

static void test_catalogue_widgets(GeezerApplication *application, GtkWindow *window)
{
    /* This uses real native controls and an action sink beyond the stale-row
     * guard. If the guard is removed, the stale action below reaches the sink
     * and fails even though the controller has no authenticated account. */
    CatalogueActions actions = {0};
    geezer_application_test_set_action_sink(application, catalogue_action, &actions);
    GeezerEntry tracks[10] = {
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/91", .play_path="/track/91",
         .title="First top track", .subtitle="Fixture Artist", .album="Fixture Album", .detail="3:00",
         .artist_path="/artist/41", .album_path="/album/51"},
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/92", .play_path="/track/92",
         .title="Second top track", .subtitle="Fixture Artist", .album="Fixture Album", .detail="4:00",
         .artist_path="/artist/41", .album_path="/album/51"}
    };
    gchar extra_paths[8][32], extra_titles[8][32];
    for (guint i = 2; i < G_N_ELEMENTS(tracks); i++) {
        g_snprintf(extra_paths[i - 2], sizeof extra_paths[0], "/track/%u", 91 + i);
        g_snprintf(extra_titles[i - 2], sizeof extra_titles[0], "Top track %u", i + 1);
        tracks[i] = tracks[0];
        tracks[i].path = tracks[i].play_path = extra_paths[i - 2];
        tracks[i].title = extra_titles[i - 2];
    }
    GeezerEntry releases[] = {
        {.kind=GEEZER_ENTITY_ALBUM, .release_kind=GEEZER_RELEASE_ALBUM, .path="/album/51", .play_path="/album/51",
         .title="Fixture Album", .subtitle="Fixture Artist", .detail="17/02/2025",
         .artist_path="/artist/41"},
        {.kind=GEEZER_ENTITY_ALBUM, .release_kind=GEEZER_RELEASE_SINGLE, .path="/album/52", .play_path="/album/52",
         .title="Fixture Single", .detail="23/04/2025"}
    };
    GeezerListing artist = {.kind=GEEZER_ENTITY_ARTIST, .title="Fixture Artist",
        .subtitle="Artist", .entries=tracks, .length=10, .playable=TRUE,
        .play_path="/artist/41/top", .top_path="/artist/41/top",
        .related_path="/artist/41/related",
        .radio_path="/artist/41/radio", .releases=releases, .releases_length=1};
    geezer_application_test_display_listing(application, &artist, "/artist/41");
    assert_browser_models(window, "artist");
    GtkStack *stack = GTK_STACK(find_named(GTK_WIDGET(window), "browser-stack"));
    g_assert_cmpstr(gtk_stack_get_visible_child_name(stack), ==, "artist");
    GtkLabel *title = GTK_LABEL(find_named(GTK_WIDGET(window), "detail-title"));
    g_assert_cmpstr(gtk_label_get_text(title), ==, "Fixture Artist");
    g_assert_false(gtk_widget_has_css_class(GTK_WIDGET(title), "caption"));
    g_assert_false(gtk_widget_has_css_class(find_named(GTK_WIDGET(window), "detail-subtitle"), "caption"));
    GtkWidget *top = find_named(GTK_WIDGET(window), "artist-top-tracks");
    GtkWidget *albums = artist_groups(window, 1);
    GtkFlowBox *album_flow = assert_release_group(albums, 0, "Albums", 1);
    g_assert_cmpuint(widget_child_count(top), ==, 10);
    g_assert_cmpuint(visible_child_count(top), ==, 5);

    GtkWidget *expand = find_named(GTK_WIDGET(window), "artist-tracks-toggle");
    g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(expand)), ==, "See more");
    gtk_test_accessible_assert_state(expand, GTK_ACCESSIBLE_STATE_EXPANDED, FALSE);
    GtkWidget *first_top = gtk_widget_get_first_child(top);
    guint64 queue_revision = geezer_application_test_queue_revision(application);
    g_signal_emit_by_name(expand, "clicked");
    g_assert_cmpuint(visible_child_count(top), ==, 10);
    g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(expand)), ==, "See less");
    gtk_test_accessible_assert_state(expand, GTK_ACCESSIBLE_STATE_EXPANDED, TRUE);
    GtkWidget *sixth = GTK_WIDGET(gtk_list_box_get_row_at_index(GTK_LIST_BOX(top), 5));
    GtkWidget *sixth_play = find_named(sixth, "track-play-button");
    guint64 sixth_revision;
    guint sixth_position;
    const gchar *sixth_path, *sixth_track;
    GVariant *sixth_target = g_variant_ref(gtk_actionable_get_action_target_value(GTK_ACTIONABLE(sixth_play)));
    g_variant_get(sixth_target, "(t&s&su)", &sixth_revision, &sixth_path, &sixth_track, &sixth_position);
    g_assert_cmpuint(sixth_position, ==, 5);
    g_assert_cmpstr(sixth_track, ==, "/track/96");
    g_signal_emit_by_name(expand, "clicked");
    g_assert_cmpuint(visible_child_count(top), ==, 5);
    g_assert_true(gtk_widget_get_first_child(top) == first_top);
    g_assert_true(g_variant_equal(sixth_target, gtk_actionable_get_action_target_value(GTK_ACTIONABLE(sixth_play))));
    g_assert_cmpuint(geezer_application_test_queue_revision(application), ==, queue_revision);
    g_assert_cmpuint(actions.calls, ==, 0); /* Expansion never starts playback or navigation. */
    GtkWidget *play = find_named(GTK_WIDGET(window), "detail-play-button");
    GtkWidget *add = find_named(GTK_WIDGET(window), "detail-add-button");
    g_assert_cmpstr(gtk_button_get_icon_name(GTK_BUTTON(play)), ==, "media-playback-start-symbolic");
    g_assert_null(gtk_button_get_label(GTK_BUTTON(play)));
    gtk_test_accessible_assert_property(play, GTK_ACCESSIBLE_PROPERTY_LABEL, "Play Top Tracks");
    g_assert_cmpstr(gtk_widget_get_tooltip_text(play), ==, "Play Top Tracks");
    g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(add)), ==, "Add Top Tracks to Queue");
    g_signal_emit_by_name(play, "clicked");
    assert_string_action(&actions, "play-path", "/artist/41/top");
    g_signal_emit_by_name(add, "clicked");
    assert_string_action(&actions, "append-path", "/artist/41/top");

    GtkWidget *track_play = find_named(top, "track-play-button");
    g_assert_nonnull(track_play);
    g_assert_cmpstr(gtk_actionable_get_action_name(GTK_ACTIONABLE(track_play)), ==, "app.play-listed");
    GVariant *target = g_variant_ref(gtk_actionable_get_action_target_value(GTK_ACTIONABLE(track_play)));
    guint64 revision;
    guint position;
    const gchar *path, *track;
    g_variant_get(target, "(t&s&su)", &revision, &path, &track, &position);
    g_assert_cmpuint(revision, >, 0);
    g_assert_cmpstr(path, ==, "/artist/41");
    g_assert_cmpstr(track, ==, "/track/91");
    g_assert_cmpuint(position, ==, 0);
    g_assert_cmpuint(revision, ==, sixth_revision);
    g_assert_cmpstr(path, ==, sixth_path);
    g_signal_emit_by_name(track_play, "clicked");
    g_assert_cmpstr(actions.name, ==, "play-listed");
    g_assert_true(g_variant_equal(actions.target, target));
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    GMenuModel *preview = inspect_preview_menu(top, target);
    assert_copy_link(preview, "/track/91");
    assert_track_mix(preview, "/mix/91");
    GMenuModel *detail = button_menu_model(GTK_MENU_BUTTON(find_named(GTK_WIDGET(window), "detail-menu")));
    assert_copy_link(detail, "/artist/41");
    g_assert_null(find_menu_target(detail, "Play Artist Radio", "app.play-path")); /* Header already has Start Artist Radio. */
    assert_unbuilt_menu(GTK_MENU_BUTTON(find_named(sixth, "track-menu")));
    GVariant *album_target = find_menu_target(preview, "Open Album", "app.browse");
    g_assert_nonnull(album_target);
    g_assert_cmpstr(g_variant_get_string(album_target, NULL), ==, "/album/51");
    g_variant_unref(album_target);
    GtkWidget *artist_link = find_named(top, "track-metadata");
    g_assert_true(gtk_widget_get_visible(artist_link));
    GtkWidget *top_row = find_css_class(first_top, "track-row");
    g_assert_nonnull(top_row);
    assert_artist_caption(artist_link, g_object_get_data(G_OBJECT(top_row), "title"));
    g_assert_false(gtk_widget_has_css_class(g_object_get_data(G_OBJECT(top_row), "detail"), "caption"));
    g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(artist_link)), ==, "Fixture Artist · Fixture Album");
    activate_caption(artist_link, "/artist/41");
    assert_string_action(&actions, "browse", "/artist/41");
    activate_caption(artist_link, "/album/51");
    assert_string_action(&actions, "browse", "/album/51");

    GtkWidget *card_open = find_named(albums, "card-open-button");
    GtkWidget *card_play = find_named(albums, "card-play-button");
    g_assert_nonnull(card_open); g_assert_nonnull(card_play);
    GtkWidget *album_card = gtk_flow_box_child_get_child(gtk_flow_box_get_child_at_index(album_flow, 0));
    g_assert_nonnull(album_card);
    assert_artist_caption(find_named(album_card, "card-metadata"),
                           g_object_get_data(G_OBJECT(album_card), "title"));
    g_assert_true(card_open != card_play);
    g_assert_cmpstr(gtk_actionable_get_action_name(GTK_ACTIONABLE(card_open)), ==, "app.browse");
    g_assert_cmpstr(gtk_actionable_get_action_name(GTK_ACTIONABLE(card_play)), ==, "app.play-path");
    guint before = actions.calls;
    g_signal_emit_by_name(card_play, "clicked");
    g_assert_cmpuint(actions.calls, ==, before + 1);
    assert_string_action(&actions, "play-path", "/album/51");
    g_signal_emit_by_name(card_open, "clicked");
    g_assert_cmpuint(actions.calls, ==, before + 2);
    assert_string_action(&actions, "browse", "/album/51");

    /* Appending a release group must not rebuild the expanded top tracks or
     * invalidate their captured actions. */
    g_signal_emit_by_name(expand, "clicked");
    artist.releases_length = G_N_ELEMENTS(releases);
    geezer_application_test_refresh_releases(application, &artist);
    albums = artist_groups(window, 2);
    assert_release_group(albums, 0, "Albums", 1);
    GtkFlowBox *singles = assert_release_group(albums, 1, "Singles", 1);
    GtkWidget *single = gtk_flow_box_child_get_child(gtk_flow_box_get_child_at_index(singles, 0));
    g_assert_cmpstr(gtk_label_get_text(g_object_get_data(G_OBJECT(single), "detail")), ==, releases[1].detail);
    g_assert_true(find_named(GTK_WIDGET(window), "artist-top-tracks") == top);
    g_assert_true(gtk_widget_get_first_child(top) == first_top);
    g_assert_cmpuint(visible_child_count(top), ==, 10);
    g_assert_true(g_variant_equal(sixth_target, gtk_actionable_get_action_target_value(GTK_ACTIONABLE(sixth_play))));
    g_assert_cmpuint(geezer_application_test_queue_revision(application), ==, queue_revision);

    GeezerListing loved = {.entries=tracks, .length=2, .playable=TRUE, .has_more=TRUE};
    geezer_application_test_display_listing(application, &loved, "/loved");
    g_assert_false(gtk_widget_get_visible(find_named(GTK_WIDGET(window), "catalogue-sort")));
    g_assert_false(gtk_widget_get_visible(find_named(GTK_WIDGET(window), "catalogue-sort-scope")));
    GtkWidget *more = find_named(GTK_WIDGET(window), "browser-more");
    g_assert_false(gtk_widget_get_visible(more));
    loved.length = G_N_ELEMENTS(tracks);
    loved.has_more = FALSE;
    geezer_application_test_append_listing(application, &loved, "/loved");
    g_assert_false(gtk_widget_get_visible(more));
    GListModel *model = G_LIST_MODEL(assert_browser_models(window, "list"));
    GtkWidget *list = find_named(GTK_WIDGET(window), "browser-list");
    /* A picture owns this synthetic texture, independently of the artwork
     * cache. Switching view types must unbind that picture and release the
     * outgoing row as well; none of the inactive views may keep either. */
    GObject *old_row = g_list_model_get_item(model, 0);
    g_assert_nonnull(old_row);
    GWeakRef row_weak, texture_weak;
    g_weak_ref_init(&row_weak, old_row);
    g_object_unref(old_row);
    GtkPicture *old_picture = GTK_PICTURE(find_widget(list, GTK_TYPE_PICTURE));
    g_assert_nonnull(old_picture);
    static const guint8 pixels[16] = {255,255,255,255, 255,255,255,255,
                                     255,255,255,255, 255,255,255,255};
    GBytes *bytes = g_bytes_new_static(pixels, sizeof pixels);
    GdkTexture *texture = gdk_memory_texture_new(2, 2, GDK_MEMORY_R8G8B8A8, bytes, 8);
    g_bytes_unref(bytes);
    g_weak_ref_init(&texture_weak, texture);
    gtk_picture_set_paintable(old_picture, GDK_PAINTABLE(texture));
    g_object_unref(texture);
    GeezerListing catalogue = {.entries=releases, .length=G_N_ELEMENTS(releases)};
    geezer_application_test_display_listing(application, &catalogue, "/albums");
    assert_browser_models(window, "grid");
    g_assert_null(g_weak_ref_get(&row_weak));
    g_assert_null(g_weak_ref_get(&texture_weak));
    g_weak_ref_clear(&row_weak);
    g_weak_ref_clear(&texture_weak);
    geezer_application_test_display_listing(application, &artist, "/artist/42");
    assert_browser_models(window, "artist");
    top = find_named(GTK_WIDGET(window), "artist-top-tracks");
    g_assert_cmpuint(visible_child_count(top), ==, 5);
    albums = artist_groups(window, 2);
    assert_release_group(albums, 0, "Albums", 1);
    assert_release_group(albums, 1, "Singles", 1);
    g_variant_unref(sixth_target);

    GeezerListing album = {.kind=GEEZER_ENTITY_ALBUM, .title="Fixture Album",
        .subtitle="Fixture Artist", .detail="17/02/2025 · 2 tracks · 7:00",
        .artist_path="/artist/41", .play_path="/album/51", .entries=tracks, .length=2, .playable=TRUE};
    geezer_application_test_display_listing(application, &album, "/album/51");
    assert_browser_models(window, "list");
    g_assert_cmpstr(gtk_stack_get_visible_child_name(stack), ==, "list");
    g_assert_cmpstr(gtk_label_get_text(title), ==, "Fixture Album");
    g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(find_named(GTK_WIDGET(window), "detail-meta"))), ==, album.detail);
    gtk_test_accessible_assert_property(play, GTK_ACCESSIBLE_PROPERTY_LABEL, "Play");
    g_assert_cmpstr(gtk_widget_get_tooltip_text(play), ==, "Play");
    g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(add)), ==, "Add to Queue");
    g_signal_emit_by_name(add, "clicked");
    assert_string_action(&actions, "append-path", "/album/51");
    GtkWidget *header_artist = find_named(GTK_WIDGET(window), "detail-artist-link");
    g_assert_false(gtk_widget_has_css_class(gtk_button_get_child(GTK_BUTTON(header_artist)), "caption"));
    g_assert_false(gtk_widget_has_css_class(find_named(GTK_WIDGET(window), "detail-subtitle"), "caption"));
    g_assert_true(gtk_widget_has_css_class(header_artist, "artist-link"));
    g_assert_true(gtk_widget_get_focusable(header_artist));
    g_assert_true(gtk_widget_get_can_target(header_artist));
    g_signal_emit_by_name(header_artist, "clicked");
    assert_string_action(&actions, "browse", "/artist/41");
    before = actions.calls;
    g_action_group_activate_action(G_ACTION_GROUP(application), "play-listed", target);
    g_assert_cmpuint(actions.calls, ==, before); /* A retained old menu target is rejected. */
    g_variant_unref(target);

    GeezerListing playlist = album;
    playlist.kind = GEEZER_ENTITY_PLAYLIST;
    playlist.title = "Fixture Playlist";
    playlist.subtitle = "Fixture Owner";
    playlist.artist_path = NULL;
    playlist.play_path = "/playlist/61";
    geezer_application_test_display_listing(application, &playlist, "/playlist/61");
    g_assert_true(gtk_widget_get_visible(find_named(GTK_WIDGET(window), "catalogue-heading-row")));
    g_assert_cmpstr(gtk_label_get_text(title), ==, "Fixture Playlist");
    g_assert_false(gtk_widget_get_visible(header_artist)); /* A creator is not an invented artist link. */
    /* The reused header must restore ordinary text for playlist ownership. */
    g_assert_false(gtk_widget_has_css_class(find_named(GTK_WIDGET(window), "detail-subtitle"), "caption"));
    g_assert_false(gtk_widget_has_css_class(gtk_button_get_child(GTK_BUTTON(header_artist)), "caption"));
    g_signal_emit_by_name(play, "clicked");
    assert_string_action(&actions, "play-path", "/playlist/61");

    GeezerListing partial = artist;
    partial.entries = NULL; partial.length = 0; partial.playable = FALSE;
    partial.notice = "Top tracks could not be loaded.";
    geezer_application_test_display_listing(application, &partial, "/artist/41");
    g_assert_cmpstr(gtk_stack_get_visible_child_name(stack), ==, "artist");
    g_assert_nonnull(find_named(GTK_WIDGET(window), "artist-tracks-empty"));
    albums = artist_groups(window, 2);
    assert_release_group(albums, 0, "Albums", 1);
    assert_release_group(albums, 1, "Singles", 1);
    g_assert_true(gtk_widget_get_visible(find_named(GTK_WIDGET(window), "page-notice")));
    partial = artist;
    partial.releases = NULL; partial.releases_length = 0;
    partial.releases_failed = partial.releases_has_more = TRUE;
    partial.notice = NULL;
    geezer_application_test_display_listing(application, &partial, "/artist/41");
    g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(find_named(GTK_WIDGET(window), "artist-releases-more"))), ==, "Retry");
    g_assert_cmpuint(widget_child_count(find_named(GTK_WIDGET(window), "artist-top-tracks")), ==, 10);

    geezer_application_test_set_action_sink(application, NULL, NULL);
    geezer_application_test_display_listing(application, NULL, NULL);
    assert_browser_models(window, "empty");
    g_free(actions.name);
    g_clear_pointer(&actions.target, g_variant_unref);
}

static void assert_ordered_page_action(CatalogueActions *actions, const gchar *path,
                                       guint64 count, guint64 releases, GeezerReleaseOrder order)
{
    g_assert_cmpstr(actions->name, ==, "load-page");
    g_assert_true(g_variant_is_of_type(actions->target, G_VARIANT_TYPE("(sttu)")));
    const gchar *actual;
    guint actual_order;
    guint64 actual_count, actual_releases;
    g_variant_get(actions->target, "(&sttu)", &actual, &actual_count, &actual_releases, &actual_order);
    g_assert_cmpuint(actual_order, ==, order);
    g_assert_cmpstr(actual, ==, path);
    g_assert_cmpuint(actual_count, ==, count);
    g_assert_cmpuint(actual_releases, ==, releases);
}

static void test_search_widgets(GeezerApplication *application, GtkWindow *window)
{
    CatalogueActions actions = {0};
    geezer_application_test_set_action_sink(application, catalogue_action, &actions);
    GtkSearchEntry *search = GTK_SEARCH_ENTRY(find_named(GTK_WIDGET(window), "search-entry"));
    GtkWidget *filter_bar = find_named(GTK_WIDGET(window), "search-filters");
    GtkWidget *header = find_named(GTK_WIDGET(window), "search-header");
    GtkWidget *boundary = find_named(GTK_WIDGET(window), "search-boundary");
    GtkWidget *account = find_named(GTK_WIDGET(window), "account-button");
    g_assert_nonnull(search);
    g_assert_nonnull(filter_bar);
    g_assert_nonnull(header);
    g_assert_true(GTK_IS_SEPARATOR(boundary));
    g_assert_cmpint(gtk_orientable_get_orientation(GTK_ORIENTABLE(boundary)), ==, GTK_ORIENTATION_HORIZONTAL);
    g_assert_cmpint(gtk_orientable_get_orientation(GTK_ORIENTABLE(header)), ==, GTK_ORIENTATION_VERTICAL);
    g_assert_true(gtk_widget_get_last_child(header) == boundary);
    g_assert_true(gtk_widget_is_ancestor(GTK_WIDGET(search), header));
    g_assert_true(gtk_widget_is_ancestor(filter_bar, header));
    g_assert_true(gtk_widget_is_ancestor(account, header));
    g_assert_true(gtk_widget_get_visible(boundary));
    gtk_editable_set_text(GTK_EDITABLE(search), "");
    g_assert_false(gtk_widget_get_visible(filter_bar));
    gtk_editable_set_text(GTK_EDITABLE(search), " \u00a0\u2003 ");
    g_assert_false(gtk_widget_get_visible(filter_bar)); /* Unicode whitespace is not a query. */
    gtk_editable_set_text(GTK_EDITABLE(search), "c");
    g_assert_true(gtk_widget_get_visible(filter_bar)); /* Before Enter or a suggestion request. */
    g_assert_cmpuint(actions.calls, ==, 0);
    g_assert_true(gtk_widget_grab_focus(account));
    GtkWidget *account_focus = gtk_root_get_focus(GTK_ROOT(window));
    gtk_editable_set_text(GTK_EDITABLE(search), "");
    g_assert_false(gtk_widget_get_visible(filter_bar));
    g_assert_true(gtk_root_get_focus(GTK_ROOT(window)) == account_focus);
    gtk_editable_set_text(GTK_EDITABLE(search), "c");
    g_assert_true(gtk_widget_get_visible(filter_bar));
    g_assert_true(gtk_root_get_focus(GTK_ROOT(window)) == account_focus);
    GeezerEntry entries[] = {
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/91", .play_path="/track/91",
         .title="First search track", .subtitle="Fixture Artist",
         .artist_path="/artist/41", .album="Fixture Album", .album_path="/album/51"},
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/92", .play_path="/track/92",
         .title="Second search track", .subtitle="Fixture Artist",
         .artist_path="/artist/41", .album="Fixture Album", .album_path="/album/51"},
        {.kind=GEEZER_ENTITY_ARTIST, .path="/artist/41", .play_path="/artist/41/top",
         .title="Fixture Artist", .subtitle="Artist"},
        {.kind=GEEZER_ENTITY_ALBUM, .path="/album/51", .play_path="/album/51",
         .title="Fixture Album", .subtitle="Fixture Artist", .art_uri="fixture:album"},
        {.kind=GEEZER_ENTITY_PLAYLIST, .path="/playlist/61", .play_path="/playlist/61",
         .title="Fixture Playlist", .subtitle="Fixture Owner"}
    };
    const gchar *all_path = "/search/all?q=caf%C3%A9%20%26%20music";
    GeezerListing mixed = {.entries=entries, .length=G_N_ELEMENTS(entries), .search_all=TRUE,
        .title="Search results", .play_path="/search/track?q=caf%C3%A9%20%26%20music"};
    geezer_application_test_navigate(application, all_path);
    assert_ordered_page_action(&actions, all_path, 0, 0, GEEZER_RELEASE_ORDER_RANK);
    geezer_application_test_display_listing(application, &mixed, all_path);
    GtkStack *stack = GTK_STACK(find_named(GTK_WIDGET(window), "browser-stack"));
    GtkWidget *overview = find_named(GTK_WIDGET(window), "search-overview");
    g_assert_nonnull(overview);
    assert_browser_models(window, "search"); /* Common list/grids must stay detached. */
    g_assert_true(gtk_widget_get_visible(overview));
    g_autoptr(GCancellable) album_request = NULL;
    const gchar *sections[] = {"tracks", "artists", "albums", "playlists"};
    const gchar *routes[] = {"track", "artist", "album", "playlist"};
    for (guint i = 0; i < G_N_ELEMENTS(sections); ++i) {
        gchar *name = g_strdup_printf("search-section-%s", sections[i]);
        GtkWidget *section = find_named(overview, name);
        g_free(name);
        g_assert_nonnull(section);
        g_assert_true(gtk_widget_get_visible(section));
        GtkWidget *items = find_widget(section, i ? GTK_TYPE_FLOW_BOX : GTK_TYPE_LIST_BOX);
        g_assert_nonnull(items);
        g_assert_cmpuint(widget_child_count(items), ==, i ? 1 : 2);
        GtkWidget *row = find_css_class(items, i ? "cover-card" : "track-row");
        g_assert_nonnull(row);
        if (i) assert_unbuilt_menu(GTK_MENU_BUTTON(find_named(row, "card-menu")));
        if (i == 2) {
            GObject *picture = g_object_get_data(G_OBJECT(row), "picture");
            album_request = g_object_ref(g_object_get_data(picture, "geezer-image-cancel"));
            g_assert_false(g_cancellable_is_cancelled(album_request));
        }
        GtkWidget *subtitle = g_object_get_data(G_OBJECT(row), "subtitle");
        if (i == 0 || i == 2) {
            /* Includes an album with an artist name but no artist URI. */
            assert_artist_caption(subtitle,
                                   g_object_get_data(G_OBJECT(row), "title"));
        } else {
            g_assert_false(gtk_widget_has_css_class(subtitle, "caption"));
            g_assert_false(gtk_widget_has_css_class(g_object_get_data(G_OBJECT(row), "title"), "caption"));
        }
        if (i == 1) g_assert_false(gtk_widget_get_visible(subtitle)); /* The Artists heading supplies its type. */
        name = g_strdup_printf("search-see-all-%s", sections[i]);
        GtkWidget *all = find_named(section, name);
        g_free(name);
        g_assert_nonnull(all);
        gchar *path = g_strdup_printf("/search/%s?q=caf%%C3%%A9%%20%%26%%20music", routes[i]);
        g_signal_emit_by_name(all, "clicked");
        assert_string_action(&actions, "browse", path);
        g_free(path);
    }
    GeezerListing partial = mixed;
    partial.length = 4;
    partial.notice = "Some search categories are unavailable.";
    geezer_application_test_display_listing(application, &partial, all_path);
    g_assert_null(find_named(overview, "search-section-playlists"));
    g_assert_nonnull(find_named(overview, "search-section-artists"));
    g_assert_true(gtk_widget_get_visible(find_named(GTK_WIDGET(window), "page-notice")));
    geezer_application_test_display_listing(application, &mixed, all_path);
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_assert_true(g_cancellable_is_cancelled(album_request));
    GtkWidget *artists_section = find_named(overview, "search-section-artists");
    GMenuModel *artist_actions = inspect_row_menu(GTK_MENU_BUTTON(find_named(artists_section, "card-menu")));
    g_autoptr(GVariant) top = find_menu_target(artist_actions, "Play Top Tracks", "app.play-path");
    g_assert_nonnull(top);
    g_assert_cmpstr(g_variant_get_string(top, NULL), ==, "/artist/41/top");
    g_autoptr(GVariant) radio = find_menu_target(artist_actions, "Play Artist Radio", "app.play-path");
    g_assert_nonnull(radio);
    g_action_group_activate_action(G_ACTION_GROUP(application), "play-path", radio);
    assert_string_action(&actions, "play-path", "/artist/41/radio");
    GtkWidget *albums_section = find_named(overview, "search-section-albums");
    GtkMenuButton *album_menu = GTK_MENU_BUTTON(find_named(albums_section, "card-menu"));
    GMenuModel *album_actions = inspect_row_menu(album_menu);
    assert_copy_link(album_actions, "/album/51");
    assert_track_mix(album_actions, NULL);
    g_assert_null(find_menu_target(album_actions, "Play Artist Radio", "app.play-path"));
    GVariant *open = find_menu_target(album_actions, "Open", "app.browse");
    g_assert_nonnull(open);
    g_assert_cmpstr(g_variant_get_string(open, NULL), ==, "/album/51");
    g_variant_unref(open);
    GtkWidget *tracks = find_named(overview, "search-section-tracks");
    GtkWidget *play = find_named(tracks, "track-play-button");
    g_assert_nonnull(play);
    g_assert_cmpstr(gtk_actionable_get_action_name(GTK_ACTIONABLE(play)), ==, "app.play-listed");
    GVariant *target = gtk_actionable_get_action_target_value(GTK_ACTIONABLE(play));
    const gchar *context, *track;
    guint64 revision;
    guint position;
    g_variant_get(target, "(t&s&su)", &revision, &context, &track, &position);
    g_assert_cmpstr(context, ==, all_path);
    g_assert_cmpstr(track, ==, "/track/91");
    g_assert_cmpuint(position, ==, 0);
    guint64 queue_revision = geezer_application_test_queue_revision(application);
    g_signal_emit_by_name(play, "clicked");
    g_assert_cmpstr(actions.name, ==, "play-listed");
    g_assert_true(g_variant_equal(actions.target, target));
    g_assert_cmpuint(geezer_application_test_queue_revision(application), ==, queue_revision);
    inspect_preview_menu(tracks, target);

    g_assert_cmpstr(gtk_editable_get_text(GTK_EDITABLE(search)), ==, "café & music");
    GtkToggleButton *albums = GTK_TOGGLE_BUTTON(find_named(GTK_WIDGET(window), "search-filter-albums"));
    gtk_toggle_button_set_active(albums, TRUE);
    const gchar *album_path = "/search/album?q=caf%C3%A9%20%26%20music";
    assert_ordered_page_action(&actions, album_path, 0, 0, GEEZER_RELEASE_ORDER_RANK);
    GeezerListing album_results = {.entries=&entries[3], .length=1};
    geezer_application_test_display_listing(application, &album_results, album_path);
    assert_browser_models(window, "grid");
    g_assert_cmpstr(gtk_stack_get_visible_child_name(stack), ==, "grid");
    g_assert_true(gtk_widget_grab_focus(GTK_WIDGET(albums)));
    gtk_editable_set_text(GTK_EDITABLE(search), "");
    g_assert_false(gtk_widget_get_visible(filter_bar));
    g_assert_true(gtk_toggle_button_get_active(albums));
    GtkWidget *focus = gtk_root_get_focus(GTK_ROOT(window));
    g_assert_true(focus == GTK_WIDGET(search) || gtk_widget_is_ancestor(focus, GTK_WIDGET(search)));
    gtk_editable_set_text(GTK_EDITABLE(search), "Björk / & +");
    g_assert_true(gtk_widget_get_visible(filter_bar));
    g_assert_true(gtk_toggle_button_get_active(albums));
    g_assert_true(gtk_widget_grab_focus(account));
    g_assert_true(gtk_widget_get_visible(filter_bar)); /* Losing focus does not hide a query's filters. */
    g_assert_true(gtk_toggle_button_get_active(albums));
    g_signal_emit_by_name(search, "activate");
    const gchar *escaped = "/search/album?q=Bj%C3%B6rk%20%2F%20%26%20%2B";
    assert_ordered_page_action(&actions, escaped, 0, 0, GEEZER_RELEASE_ORDER_RANK);
    geezer_application_test_display_listing(application, &album_results, escaped);

    /* Explicit All still offers mixed suggestions. It must be a user choice,
     * not a side effect of opening the full results from a typed category. */
    gtk_editable_set_text(GTK_EDITABLE(search), "");
    gtk_editable_set_text(GTK_EDITABLE(search), "c");
    g_assert_true(gtk_widget_get_visible(filter_bar));
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(find_named(GTK_WIDGET(window), "search-filter-all")), TRUE);
    g_assert_true(gtk_widget_grab_focus(GTK_WIDGET(search)));
    gtk_editable_set_text(GTK_EDITABLE(search), "current query");
    entries[1].unavailable = TRUE;
    geezer_application_test_display_suggestions(application, &mixed, "current query", GEEZER_SEARCH_ALL, NULL);
    entries[1].unavailable = FALSE;
    GtkWidget *suggestions = find_named(GTK_WIDGET(window), "search-suggestions");
    GtkListBox *suggestion_list = GTK_LIST_BOX(find_named(GTK_WIDGET(window), "search-suggestion-list"));
    g_assert_true(gtk_widget_get_visible(suggestions));
    g_assert_cmpuint(widget_child_count(GTK_WIDGET(suggestion_list)), ==, G_N_ELEMENTS(entries));
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    GtkWidget *first_row = GTK_WIDGET(gtk_list_box_get_row_at_index(suggestion_list, 0));
    GtkMenuButton *first_menu = GTK_MENU_BUTTON(find_widget(first_row, GTK_TYPE_MENU_BUTTON));
    assert_unbuilt_menu(first_menu);
    gtk_test_accessible_assert_property(first_menu, GTK_ACCESSIBLE_PROPERTY_LABEL, "More actions for First search track");
    GMenuModel *model = inspect_row_menu(first_menu);
    g_autoptr(GtkPopover) stale_popup = g_object_ref(gtk_menu_button_get_popover(first_menu));
    g_autoptr(GVariant) next_track = find_menu_target(model, "Play Next", "app.next-path");
    g_autoptr(GVariant) append_track = find_menu_target(model, "Add to Queue", "app.append-path");
    g_assert_cmpstr(g_variant_get_string(next_track, NULL), ==, "/track/91");
    g_assert_cmpvariant(append_track, next_track);
    assert_copy_link(model, "/track/91");
    assert_track_mix(model, "/mix/91");
    GtkWidget *unavailable = GTK_WIDGET(gtk_list_box_get_row_at_index(suggestion_list, 1));
    model = inspect_row_menu(GTK_MENU_BUTTON(find_widget(unavailable, GTK_TYPE_MENU_BUTTON)));
    g_assert_null(find_menu_target(model, "Play Next", "app.next-path"));
    g_assert_null(find_menu_target(model, "Add to Queue", "app.append-path"));
    assert_copy_link(model, "/track/92");
    assert_track_mix(model, NULL);
    GtkWidget *metadata = find_named(GTK_WIDGET(suggestion_list), "track-suggestion-metadata");
    g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(metadata)), ==, "Fixture Artist · Fixture Album");
    g_assert_true(gtk_widget_has_css_class(metadata, "caption"));
    activate_caption(metadata, "/album/51");
    assert_string_action(&actions, "browse", "/album/51");
    g_assert_cmpuint(geezer_application_test_queue_revision(application), ==, queue_revision);
    /* A metadata link keeps the entered query/category and never plays its row. */
    g_assert_cmpstr(gtk_editable_get_text(GTK_EDITABLE(search)), ==, "current query");
    GtkListBoxRow *artist = gtk_list_box_get_row_at_index(suggestion_list, 2);
    g_assert_nonnull(artist);
    g_assert_null(find_widget(GTK_WIDGET(artist), GTK_TYPE_MENU_BUTTON));
    g_signal_emit_by_name(suggestion_list, "row-activated", artist);
    assert_string_action(&actions, "browse", "/artist/41");
    g_assert_cmpuint(geezer_application_test_queue_revision(application), ==, queue_revision);
    gtk_editable_set_text(GTK_EDITABLE(search), "new query");
    geezer_application_test_display_suggestions(application, &mixed, "old query", GEEZER_SEARCH_ALL, NULL);
    g_assert_false(gtk_widget_get_visible(suggestions));
    geezer_application_test_display_suggestions(application, &mixed, "new query", GEEZER_SEARCH_ALL, NULL);
    g_assert_true(gtk_widget_get_visible(suggestions));
    g_assert_false(gtk_widget_activate_action_variant(GTK_WIDGET(stale_popup), "app.next-path", next_track));
    assert_string_action(&actions, "browse", "/artist/41");
    GtkWidget *more = find_named(GTK_WIDGET(window), "search-suggestion-more");
    g_signal_emit_by_name(more, "clicked");
    assert_ordered_page_action(&actions, "/search/all?q=new%20query", 0, 0, GEEZER_RELEASE_ORDER_RANK);
    geezer_application_test_display_listing(application, &mixed, "/search/all?q=new%20query");

    const GeezerSearchFilter filters[] = {GEEZER_SEARCH_TRACK, GEEZER_SEARCH_ARTIST,
        GEEZER_SEARCH_ALBUM, GEEZER_SEARCH_PLAYLIST};
    const gchar *more_labels[] = {"See all tracks", "See all artists", "See all albums", "See all playlists"};
    const guint first[] = {0, 2, 3, 4};
    for (guint i = 0; i < G_N_ELEMENTS(filters); ++i) {
        /* Type the first character to reveal categories, choose one, then
         * keep typing. Text edits alone must not submit a full search. */
        guint calls = actions.calls;
        gtk_editable_set_text(GTK_EDITABLE(search), "");
        g_assert_false(gtk_widget_get_visible(filter_bar));
        gtk_editable_set_text(GTK_EDITABLE(search), "c");
        g_assert_true(gtk_widget_get_visible(filter_bar));
        g_assert_cmpuint(actions.calls, ==, calls);
        gchar *name = g_strdup_printf("search-filter-%s", sections[i]);
        GtkToggleButton *filter = GTK_TOGGLE_BUTTON(find_named(GTK_WIDGET(window), name));
        g_free(name);
        gtk_toggle_button_set_active(filter, TRUE);
        gtk_editable_set_text(GTK_EDITABLE(search), "café & music");
        g_assert_true(gtk_toggle_button_get_active(filter));
        /* An old All result for the same text is not a valid typed result. */
        geezer_application_test_display_suggestions(application, &mixed, "café & music", GEEZER_SEARCH_ALL, NULL);
        g_assert_false(gtk_widget_get_visible(suggestions));
        GeezerListing typed = {.entries=&entries[first[i]], .length=i ? 1 : 2,
            .playable=i == 0, .title="Filtered results"};
        geezer_application_test_display_suggestions(application, &typed, "café & music", filters[i], NULL);
        g_assert_true(gtk_widget_get_visible(suggestions));
        g_assert_cmpuint(widget_child_count(GTK_WIDGET(suggestion_list)), ==, typed.length);
        g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(more)), ==, more_labels[i]);
        for (guint row_index = 0; row_index < typed.length; ++row_index) {
            GtkListBoxRow *row = gtk_list_box_get_row_at_index(suggestion_list, row_index);
            g_assert_cmpstr(g_object_get_data(G_OBJECT(row), "suggestion-path"), ==, typed.entries[row_index].path);
        }
        if (filters[i] == GEEZER_SEARCH_TRACK) {
            g_signal_emit_by_name(suggestion_list, "row-activated", gtk_list_box_get_row_at_index(suggestion_list, 1));
            assert_string_action(&actions, "browse", "/track/92");
            g_assert_false(gtk_widget_get_visible(suggestions));
            geezer_application_test_display_suggestions(application, &typed, "café & music", filters[i], NULL);
        }
        GtkListBoxRow *stale = g_object_ref(gtk_list_box_get_row_at_index(suggestion_list, 0));
        g_signal_emit_by_name(more, "clicked");
        gchar *path = g_strdup_printf("/search/%s?q=caf%%C3%%A9%%20%%26%%20music", routes[i]);
        assert_ordered_page_action(&actions, path, 0, 0, GEEZER_RELEASE_ORDER_RANK);
        g_assert_true(gtk_toggle_button_get_active(filter));
        g_assert_false(gtk_widget_get_visible(suggestions));
        geezer_application_test_display_listing(application, &typed, path);
        g_free(path);

        /* Editing and submitting with Enter must keep that same filter. */
        gtk_editable_set_text(GTK_EDITABLE(search), "Björk / & +");
        g_signal_emit_by_name(search, "activate");
        path = g_strdup_printf("/search/%s?q=Bj%%C3%%B6rk%%20%%2F%%20%%26%%20%%2B", routes[i]);
        assert_ordered_page_action(&actions, path, 0, 0, GEEZER_RELEASE_ORDER_RANK);
        geezer_application_test_display_listing(application, &typed, path);
        g_free(path);
        g_assert_true(gtk_toggle_button_get_active(filter));

        /* Query-first category changes still work. A retained row from the
         * old category cannot navigate even when its query matches again. */
        guint next = (i + 1) % G_N_ELEMENTS(filters);
        gtk_editable_set_text(GTK_EDITABLE(search), "café & music");
        name = g_strdup_printf("search-filter-%s", sections[next]);
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(find_named(GTK_WIDGET(window), name)), TRUE);
        g_free(name);
        path = g_strdup_printf("/search/%s?q=caf%%C3%%A9%%20%%26%%20music", routes[next]);
        assert_ordered_page_action(&actions, path, 0, 0, GEEZER_RELEASE_ORDER_RANK);
        calls = actions.calls;
        g_signal_emit_by_name(suggestion_list, "row-activated", stale);
        g_assert_cmpuint(actions.calls, ==, calls);
        g_object_unref(stale);
        GeezerListing next_typed = {.entries=&entries[first[next]], .length=next ? 1 : 2,
            .playable=next == 0, .title="Filtered results"};
        geezer_application_test_display_listing(application, &next_typed, path);
        g_free(path);
        g_assert_cmpuint(geezer_application_test_queue_revision(application), ==, queue_revision);
    }

    geezer_application_test_display_listing(application, NULL, NULL);
    geezer_application_test_reset_navigation(application);
    geezer_application_test_set_action_sink(application, NULL, NULL);
    g_free(actions.name);
    g_clear_pointer(&actions.target, g_variant_unref);
}

static guint sort_option(GtkDropDown *dropdown, const gchar *label)
{
    GListModel *model = gtk_drop_down_get_model(dropdown);
    for (guint i = 0; model && i < g_list_model_get_n_items(model); ++i) {
        GtkStringObject *item = g_list_model_get_item(model, i);
        gboolean match = !g_strcmp0(gtk_string_object_get_string(item), label);
        g_object_unref(item);
        if (match) return i;
    }
    return GTK_INVALID_LIST_POSITION;
}

static void assert_result_sort(GtkWindow *window, const gchar *first, gboolean dates)
{
    GtkDropDown *sort = GTK_DROP_DOWN(find_named(GTK_WIDGET(window), "catalogue-sort"));
    GListModel *model = gtk_drop_down_get_model(sort);
    g_assert_cmpint(gtk_widget_get_visible(GTK_WIDGET(sort)), ==, first != NULL);
    g_assert_cmpuint(g_list_model_get_n_items(model), ==, first ? (dates ? 3 : 2) : 0);
    if (!first) {
        g_assert_false(gtk_widget_get_visible(find_named(GTK_WIDGET(window), "catalogue-sort-scope")));
        return;
    }
    g_assert_cmpuint(gtk_drop_down_get_selected(sort), ==, 0);
    g_assert_cmpuint(sort_option(sort, first), ==, 0);
    g_assert_cmpuint(sort_option(sort, "A-Z"), ==, 1);
    if (dates) g_assert_cmpuint(sort_option(sort, "Release date"), ==, 2);
}

static void choose_sort(GtkDropDown *dropdown, const gchar *label)
{
    guint index = sort_option(dropdown, label);
    g_assert_cmpuint(index, !=, GTK_INVALID_LIST_POSITION);
    gtk_drop_down_set_selected(dropdown, index);
}

static void test_navigation_widgets(GeezerApplication *application, GtkWindow *window)
{
    CatalogueActions actions = {0};
    geezer_application_test_set_action_sink(application, catalogue_action, &actions);
    GeezerListing empty = {0};
    geezer_application_test_display_listing(application, &empty, "/");
    GtkSearchEntry *search = GTK_SEARCH_ENTRY(find_named(GTK_WIDGET(window), "search-entry"));
    GtkWidget *filter_bar = find_named(GTK_WIDGET(window), "search-filters");
    gtk_editable_set_text(GTK_EDITABLE(search), "");
    g_assert_false(gtk_widget_get_visible(filter_bar));
    geezer_application_test_reset_navigation(application);
    GeezerEntry tracks[70];
    gchar paths[70][32];
    for (guint i = 0; i < G_N_ELEMENTS(tracks); ++i) {
        g_snprintf(paths[i], sizeof paths[i], "/track/%u", i == 51 ? 1001 : 1000 + i);
        tracks[i] = (GeezerEntry){.kind=GEEZER_ENTITY_TRACK, .path=paths[i], .play_path=paths[i],
            .title="Navigation track", .artist_path="/artist/77", .album_path="/album/51"};
    }
    const gchar *search_path = "/search/track?q=caf%C3%A9%20%26%20music";
    GeezerListing search_results = {.entries=tracks, .length=G_N_ELEMENTS(tracks), .playable=TRUE,
        .has_more=TRUE, .play_path=(gchar *)search_path};
    geezer_application_test_navigate(application, search_path);
    assert_ordered_page_action(&actions, search_path, 0, 0, GEEZER_RELEASE_ORDER_RANK);
    g_assert_true(gtk_widget_get_visible(filter_bar));
    geezer_application_test_display_listing(application, &search_results, search_path);
    /* Navigation restores both query and visibility before the destination
     * finishes loading, even though ordinary text-change callbacks are held. */
    g_action_group_activate_action(G_ACTION_GROUP(application), "back", NULL);
    assert_ordered_page_action(&actions, "/", 0, 0, GEEZER_RELEASE_ORDER_RANK);
    g_assert_cmpstr(gtk_editable_get_text(GTK_EDITABLE(search)), ==, "");
    g_assert_false(gtk_widget_get_visible(filter_bar));
    geezer_application_test_display_listing(application, &empty, "/");
    g_action_group_activate_action(G_ACTION_GROUP(application), "forward", NULL);
    assert_ordered_page_action(&actions, search_path, G_N_ELEMENTS(tracks), 0, GEEZER_RELEASE_ORDER_RANK);
    g_assert_cmpstr(gtk_editable_get_text(GTK_EDITABLE(search)), ==, "café & music");
    g_assert_true(gtk_widget_get_visible(filter_bar));
    geezer_application_test_display_listing(application, &search_results, search_path);
    GtkSelectionModel *model = assert_browser_models(window, "list");
    gtk_single_selection_set_selected(GTK_SINGLE_SELECTION(model), 51);
    gtk_editable_set_text(GTK_EDITABLE(search), "Unsubmitted draft");
    GeezerPageState *saved = geezer_application_test_page_state(application);
    g_assert_cmpstr(saved->search_text, ==, "café & music");
    g_assert_cmpuint(saved->search_filter, ==, GEEZER_SEARCH_TRACK);
    g_assert_cmpuint(saved->loaded_count, ==, 70);
    g_assert_cmpstr(saved->selected_path, ==, "/track/1001");
    g_assert_cmpuint(saved->selected_occurrence, ==, 1);
    geezer_page_state_free(saved);

    GeezerEntry releases[25];
    gchar release_paths[25][32];
    for (guint i = 0; i < G_N_ELEMENTS(releases); ++i) {
        g_snprintf(release_paths[i], sizeof release_paths[i], "/album/%u", 3000 + i);
        releases[i] = (GeezerEntry){.kind=GEEZER_ENTITY_ALBUM,
            .release_kind=i % 2 ? GEEZER_RELEASE_SINGLE : GEEZER_RELEASE_ALBUM,
            .path=release_paths[i], .play_path=release_paths[i], .title="Navigation release"};
    }
    GeezerListing artist = {.kind=GEEZER_ENTITY_ARTIST, .title="Navigation Artist",
        .entries=tracks, .length=10, .playable=TRUE, .play_path="/artist/77/top",
        .top_path="/artist/77/top",
        .releases=releases, .releases_length=G_N_ELEMENTS(releases)};
    geezer_application_test_navigate(application, "/artist/77");
    assert_ordered_page_action(&actions, "/artist/77", 0, 0, GEEZER_RELEASE_ORDER_RANK);
    geezer_application_test_display_listing(application, &artist, "/artist/77");
    g_signal_emit_by_name(find_named(GTK_WIDGET(window), "artist-tracks-toggle"), "clicked");
    GtkDropDown *sort = GTK_DROP_DOWN(find_named(GTK_WIDGET(window), "catalogue-sort"));
    artist.release_order = GEEZER_RELEASE_ORDER_ALPHA;
    geezer_application_test_refresh_releases(application, &artist);
    scroll_release_batch(window);
    GtkWidget *top = find_named(GTK_WIDGET(window), "artist-top-tracks");
    g_assert_cmpuint(visible_child_count(top), ==, 10);
    guint64 queue_revision = geezer_application_test_queue_revision(application);

    GeezerListing album = {.kind=GEEZER_ENTITY_ALBUM, .title="Navigation Album",
        .entries=tracks, .length=2, .playable=TRUE, .play_path="/album/51", .artist_path="/artist/77"};
    geezer_application_test_navigate(application, "/album/51");
    assert_ordered_page_action(&actions, "/album/51", 0, 0, GEEZER_RELEASE_ORDER_RANK);
    geezer_application_test_display_listing(application, &album, "/album/51");
    g_assert_false(gtk_widget_get_visible(find_named(GTK_WIDGET(window), "catalogue-heading-row")));
    g_action_group_activate_action(G_ACTION_GROUP(application), "back", NULL);
    assert_ordered_page_action(&actions, "/artist/77", 10, 24, GEEZER_RELEASE_ORDER_ALPHA);
    geezer_application_test_display_listing(application, &artist, "/artist/77");
    top = find_named(GTK_WIDGET(window), "artist-top-tracks");
    g_assert_cmpuint(visible_child_count(top), ==, 10);
    g_assert_cmpuint(gtk_drop_down_get_selected(sort), ==, sort_option(sort, "A-Z"));
    GtkWidget *groups = artist_groups(window, 2);
    /* A provider page can overshoot the requested 24-card browsing depth. */
    assert_release_group(groups, 0, "Albums", 12);
    assert_release_group(groups, 1, "Singles", 12);
    scroll_release_batch(window);
    assert_card_path(assert_release_group(groups, 0, "Albums", 13), 12, release_paths[24]);
    g_assert_true(g_action_group_get_action_enabled(G_ACTION_GROUP(application), "forward"));

    g_action_group_activate_action(G_ACTION_GROUP(application), "back", NULL);
    assert_ordered_page_action(&actions, search_path, 70, 0, GEEZER_RELEASE_ORDER_RANK);
    geezer_application_test_display_listing(application, &search_results, search_path);
    model = assert_browser_models(window, "list");
    g_assert_cmpuint(gtk_single_selection_get_selected(GTK_SINGLE_SELECTION(model)), ==, 51);
    g_assert_cmpstr(gtk_editable_get_text(GTK_EDITABLE(search)), ==, "café & music");
    g_assert_true(gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(find_named(GTK_WIDGET(window), "search-filter-tracks"))));
    g_action_group_activate_action(G_ACTION_GROUP(application), "forward", NULL);
    assert_ordered_page_action(&actions, "/artist/77", 10, 25, GEEZER_RELEASE_ORDER_ALPHA);
    geezer_application_test_display_listing(application, &artist, "/artist/77");
    g_assert_cmpuint(gtk_drop_down_get_selected(sort), ==, sort_option(sort, "A-Z"));
    g_action_group_activate_action(G_ACTION_GROUP(application), "forward", NULL);
    assert_ordered_page_action(&actions, "/album/51", 2, 0, GEEZER_RELEASE_ORDER_RANK);
    geezer_application_test_display_listing(application, &album, "/album/51");
    g_assert_false(g_action_group_get_action_enabled(G_ACTION_GROUP(application), "forward"));
    g_action_group_activate_action(G_ACTION_GROUP(application), "back", NULL);
    geezer_application_test_display_listing(application, &artist, "/artist/77");
    geezer_application_test_navigate(application, "/albums");
    GeezerListing library = {.entries=releases, .length=G_N_ELEMENTS(releases)};
    geezer_application_test_display_listing(application, &library, "/albums");
    g_assert_false(g_action_group_get_action_enabled(G_ACTION_GROUP(application), "forward"));
    g_assert_cmpuint(geezer_application_test_queue_revision(application), ==, queue_revision);

    /* A failed Back request must leave both the displayed page and the
     * history cursor at B, so another Back retries A instead of skipping it. */
    geezer_application_test_display_listing(application, &empty, "/");
    geezer_application_test_reset_navigation(application);
    geezer_application_test_navigate(application, search_path);
    geezer_application_test_display_listing(application, &search_results, search_path);
    model = assert_browser_models(window, "list");
    gtk_single_selection_set_selected(GTK_SINGLE_SELECTION(model), 51);
    gtk_editable_set_text(GTK_EDITABLE(search), "Album browsing draft");
    geezer_application_test_navigate(application, "/album/51");
    geezer_application_test_display_listing(application, &album, "/album/51");
    g_action_group_activate_action(G_ACTION_GROUP(application), "back", NULL);
    assert_ordered_page_action(&actions, search_path, 70, 0, GEEZER_RELEASE_ORDER_RANK);
    geezer_application_test_fail_navigation(application);
    saved = geezer_application_test_page_state(application);
    g_assert_cmpstr(saved->path, ==, "/album/51");
    g_assert_cmpstr(saved->search_text, ==, "Album browsing draft");
    g_assert_cmpuint(saved->loaded_count, ==, 2);
    geezer_page_state_free(saved);
    g_assert_cmpstr(gtk_editable_get_text(GTK_EDITABLE(search)), ==, "Album browsing draft");
    g_assert_false(g_action_group_get_action_enabled(G_ACTION_GROUP(application), "forward"));
    g_action_group_activate_action(G_ACTION_GROUP(application), "back", NULL);
    assert_ordered_page_action(&actions, search_path, 70, 0, GEEZER_RELEASE_ORDER_RANK);
    geezer_application_test_display_listing(application, &search_results, search_path);

    /* Returning to the still-visible A while B is pending can also fail.
     * Even though the paths match, clear the pending state so A remains
     * editable and future snapshots can save its new selection. */
    geezer_application_test_reset_navigation(application);
    geezer_application_test_navigate(application, "/album/51");
    assert_ordered_page_action(&actions, "/album/51", 0, 0, GEEZER_RELEASE_ORDER_RANK);
    g_action_group_activate_action(G_ACTION_GROUP(application), "back", NULL);
    assert_ordered_page_action(&actions, search_path, 70, 0, GEEZER_RELEASE_ORDER_RANK);
    geezer_application_test_fail_navigation(application);
    g_assert_false(g_action_group_get_action_enabled(G_ACTION_GROUP(application), "back"));
    g_assert_false(g_action_group_get_action_enabled(G_ACTION_GROUP(application), "forward"));
    g_assert_cmpstr(gtk_editable_get_text(GTK_EDITABLE(search)), ==, "café & music");
    model = assert_browser_models(window, "list");
    gtk_single_selection_set_selected(GTK_SINGLE_SELECTION(model), 17);
    gtk_editable_set_text(GTK_EDITABLE(search), "Another unsubmitted draft");
    saved = geezer_application_test_page_state(application);
    g_assert_cmpstr(saved->path, ==, search_path);
    g_assert_cmpstr(saved->search_text, ==, "café & music");
    g_assert_cmpuint(saved->search_filter, ==, GEEZER_SEARCH_TRACK);
    g_assert_cmpuint(saved->loaded_count, ==, 70);
    g_assert_cmpstr(saved->selected_path, ==, paths[17]);
    g_assert_cmpuint(saved->selected_occurrence, ==, 0);
    geezer_page_state_free(saved);

    /* Replacing an unfinished visit must branch from the visible A. */
    geezer_application_test_navigate(application, "/album/51");
    assert_ordered_page_action(&actions, "/album/51", 0, 0, GEEZER_RELEASE_ORDER_RANK);
    geezer_application_test_navigate(application, "/albums");
    assert_ordered_page_action(&actions, "/albums", 0, 0, GEEZER_RELEASE_ORDER_RANK);
    geezer_application_test_display_listing(application, &library, "/albums");
    g_action_group_activate_action(G_ACTION_GROUP(application), "back", NULL);
    assert_ordered_page_action(&actions, search_path, 70, 0, GEEZER_RELEASE_ORDER_RANK);
    geezer_application_test_display_listing(application, &search_results, search_path);
    model = assert_browser_models(window, "list");
    g_assert_cmpuint(gtk_single_selection_get_selected(GTK_SINGLE_SELECTION(model)), ==, 17);
    g_assert_cmpuint(geezer_application_test_queue_revision(application), ==, queue_revision);

    geezer_application_test_display_listing(application, NULL, NULL);
    geezer_application_test_reset_navigation(application);
    geezer_application_test_set_action_sink(application, NULL, NULL);
    g_free(actions.name);
    g_clear_pointer(&actions.target, g_variant_unref);
}


static void assert_listed_action(CatalogueActions *actions, const gchar *context,
                                 const gchar *track, guint source_position)
{
    g_assert_cmpstr(actions->name, ==, "play-listed");
    g_assert_true(g_variant_is_of_type(actions->target, G_VARIANT_TYPE("(tssu)")));
    const gchar *actual_context, *actual_track;
    guint64 revision;
    guint position;
    g_variant_get(actions->target, "(t&s&su)", &revision, &actual_context, &actual_track, &position);
    g_assert_cmpuint(revision, >, 0);
    g_assert_cmpstr(actual_context, ==, context);
    g_assert_cmpstr(actual_track, ==, track);
    g_assert_cmpuint(position, ==, source_position);
}

static void assert_selected_rows(GtkSelectionModel *model, const guint *positions, guint count)
{
    GtkBitset *selection = gtk_selection_model_get_selection(model);
    g_assert_cmpuint(gtk_bitset_get_size(selection), ==, count);
    for (guint i = 0; i < count; ++i) g_assert_true(gtk_bitset_contains(selection, positions[i]));
    gtk_bitset_unref(selection);
}

static void assert_batch_action(CatalogueActions *actions, const gchar *name,
                                const gchar *const *paths, guint count)
{
    g_assert_cmpstr(actions->name, ==, name);
    g_assert_true(g_variant_is_of_type(actions->target, G_VARIANT_TYPE_STRING_ARRAY));
    gsize length;
    gchar **actual = g_variant_dup_strv(actions->target, &length);
    g_assert_cmpuint(length, ==, count);
    for (guint i = 0; i < count; ++i) g_assert_cmpstr(actual[i], ==, paths[i]);
    g_strfreev(actual);
}

static gboolean selection_mode(GeezerApplication *application)
{
    GVariant *state = g_action_group_get_action_state(G_ACTION_GROUP(application), "select");
    g_assert_nonnull(state);
    gboolean enabled = g_variant_get_boolean(state);
    g_variant_unref(state);
    return enabled;
}

static guint64 submit_selection_fixture(GeezerApplication *application)
{
    static GeezerEntry entry = {.kind=GEEZER_ENTITY_TRACK, .path="/track/71",
        .play_path="/track/71", .title="Pending selection fixture"};
    static GeezerListing listing = {.entries=&entry, .length=1, .playable=TRUE};
    CatalogueActions actions = {0};
    geezer_application_test_set_action_sink(application, catalogue_action, &actions);
    geezer_application_test_display_listing(application, &listing, "/loved");
    g_action_group_activate_action(G_ACTION_GROUP(application), "select-all", NULL);
    g_action_group_activate_action(G_ACTION_GROUP(application), "selection-append", NULL);
    guint64 id = geezer_application_test_selection_batch(application);
    g_assert_cmpuint(id, !=, 0);
    geezer_application_test_set_action_sink(application, NULL, NULL);
    g_free(actions.name);
    g_clear_pointer(&actions.target, g_variant_unref);
    return id;
}

static GtkEventController *named_controller(GtkWidget *widget, const gchar *name, GType type)
{
    GListModel *controllers = gtk_widget_observe_controllers(widget);
    GtkEventController *found = NULL;
    for (guint i = 0; i < g_list_model_get_n_items(controllers); ++i) {
        GtkEventController *controller = g_list_model_get_item(controllers, i);
        if (g_type_is_a(G_OBJECT_TYPE(controller), type) &&
            !g_strcmp0(gtk_event_controller_get_name(controller), name)) {
            found = controller;
            break;
        }
        g_object_unref(controller);
    }
    g_object_unref(controllers);
    g_assert_nonnull(found);
    return found;
}

static GtkEventControllerKey *named_keys(GtkWidget *widget, const gchar *name)
{
    return GTK_EVENT_CONTROLLER_KEY(named_controller(widget, name, GTK_TYPE_EVENT_CONTROLLER_KEY));
}

static gboolean press_named_key(GtkWidget *widget, const gchar *name, guint key, GdkModifierType modifiers)
{
    /* Exercise application controller policy directly. This does not simulate
     * a native key event or prove GTK/IME propagation and consumption. */
    GtkEventControllerKey *controller = named_keys(widget, name);
    gboolean handled = FALSE;
    g_signal_emit_by_name(controller, "key-pressed", key, 0u, modifiers, &handled);
    g_object_unref(controller);
    return handled;
}

static gdouble pane_preference(GeezerApplication *application, gboolean queue)
{
    gdouble navigation_width, queue_width;
    geezer_application_test_pane_preferences(application, &navigation_width, &queue_width);
    return queue ? queue_width : navigation_width;
}

static void assert_pane_preferences(GeezerApplication *application, const gdouble expected[2])
{
    gdouble actual[2];
    geezer_application_test_pane_preferences(application, &actual[0], &actual[1]);
    for (guint i = 0; i < G_N_ELEMENTS(actual); ++i)
        g_assert_cmpfloat_with_epsilon(actual[i], expected[i], 0.001);
}

static gdouble measured_pane_minimum(GtkWidget *widget, gdouble pixels_per_sp)
{
    g_assert_nonnull(widget);
    gint minimum;
    gtk_widget_measure(widget, GTK_ORIENTATION_HORIZONTAL, -1, &minimum, NULL, NULL, NULL);
    return minimum / pixels_per_sp;
}

static GeezerPaneSizing current_pane_sizing(GeezerApplication *application, GtkWindow *window)
{
    GtkWidget *root = GTK_WIDGET(window);
    GtkWidget *layout = find_named(root, "pane-layout");
    GtkWidget *navigation = find_named(root, "library-sidebar");
    GtkWidget *centre = gtk_widget_get_parent(find_named(root, "album-breakpoints"));
    AdwOverlaySplitView *split = ADW_OVERLAY_SPLIT_VIEW(find_widget(root, ADW_TYPE_OVERLAY_SPLIT_VIEW));
    gdouble scale = adw_length_unit_to_px(ADW_LENGTH_UNIT_SP, 1, gtk_widget_get_settings(root));
    GeezerPaneSizingInput input = {.total_width=gtk_widget_get_width(layout) / scale,
        .navigation_min=measured_pane_minimum(find_css_class(root, "navigation-sidebar"), scale),
        .centre_min=measured_pane_minimum(centre, scale),
        .queue_min=measured_pane_minimum(find_named(root, "queue-pane"), scale),
        .navigation_visible=gtk_widget_get_visible(navigation),
        .queue_docked=adw_overlay_split_view_get_show_sidebar(split) &&
            !adw_overlay_split_view_get_collapsed(split)};
    geezer_application_test_pane_preferences(application,
        &input.navigation_preferred, &input.queue_preferred);
    GeezerPaneSizing sizing;
    geezer_pane_sizing_resolve(&input, &sizing);
    return sizing;
}

static gboolean set_accessible_pane_width(GtkWidget *handle, gdouble width)
{
    g_assert_true(GTK_IS_ACCESSIBLE_RANGE(handle));
    GtkAccessibleRangeInterface *iface = GTK_ACCESSIBLE_RANGE_GET_IFACE(handle);
    g_assert_nonnull(iface->set_current_value);
    return iface->set_current_value(GTK_ACCESSIBLE_RANGE(handle), width);
}

static void assert_pane_accessibility(GtkWidget *handle, gboolean queue, const GeezerPaneSizing *sizing)
{
    gtk_test_accessible_assert_role(handle, GTK_ACCESSIBLE_ROLE_SEPARATOR);
    gtk_test_accessible_assert_property(handle, GTK_ACCESSIBLE_PROPERTY_LABEL,
        queue ? "Queue width" : "Navigation width");
    gtk_test_accessible_assert_property(handle, GTK_ACCESSIBLE_PROPERTY_ORIENTATION, GTK_ORIENTATION_VERTICAL);
    gtk_test_accessible_assert_property(handle, GTK_ACCESSIBLE_PROPERTY_VALUE_MIN,
        queue ? sizing->queue_min : sizing->navigation_min);
    gtk_test_accessible_assert_property(handle, GTK_ACCESSIBLE_PROPERTY_VALUE_MAX,
        queue ? sizing->queue_max : sizing->navigation_max);
    gtk_test_accessible_assert_property(handle, GTK_ACCESSIBLE_PROPERTY_VALUE_NOW,
        queue ? sizing->queue_width : sizing->navigation_width);
}

static void assert_pane_drag_cancel(GeezerApplication *application, GtkWindow *window, gboolean queue)
{
    GtkWidget *root = GTK_WIDGET(window);
    GtkWidget *reference = find_widget(root, ADW_TYPE_OVERLAY_SPLIT_VIEW);
    GtkWidget *pane = find_named(root, queue ? "queue-container" : "library-sidebar");
    GtkWidget *handle = find_named(root, queue ? "queue-resize-handle" : "navigation-resize-handle");
    gdouble preferences[2];
    geezer_application_test_pane_preferences(application, &preferences[0], &preferences[1]);
    GeezerPaneSizing sizing = current_pane_sizing(application, window);
    gdouble minimum = queue ? sizing.queue_min : sizing.navigation_min;
    gdouble maximum = queue ? sizing.queue_max : sizing.navigation_max;
    gdouble current = queue ? sizing.queue_width : sizing.navigation_width;
    gdouble target = minimum + (maximum - minimum) / 2;
    if (fabs(target - current) < 0.001) target = minimum + (maximum - minimum) / 4;
    gdouble scale = adw_length_unit_to_px(ADW_LENGTH_UNIT_SP, 1, gtk_widget_get_settings(root));
    gboolean rtl = gtk_widget_get_direction(reference) == GTK_TEXT_DIR_RTL;
    gdouble direction = queue != rtl ? -1 : 1;
    gdouble offset = (target - gtk_widget_get_width(pane) / scale) * scale * direction;
    graphene_rect_t bounds;
    g_assert_true(gtk_widget_compute_bounds(handle, reference, &bounds));
    GListModel *controllers = gtk_widget_observe_controllers(reference);
    GPtrArray *drags = g_ptr_array_new_with_free_func(g_object_unref);
    for (guint i = 0; i < g_list_model_get_n_items(controllers); ++i) {
        GtkEventController *controller = g_list_model_get_item(controllers, i);
        if (GTK_IS_GESTURE_DRAG(controller) &&
            !g_strcmp0(gtk_event_controller_get_name(controller), "pane-resize-drag"))
            g_ptr_array_add(drags, controller);
        else g_object_unref(controller);
    }
    g_object_unref(controllers);
    g_assert_cmpuint(drags->len, >, 0);
    /* Exercise the installed handlers in their stationary-ancestor
     * coordinates. This is not a fabricated GdkEvent or a pointer-motion
     * acceptance test; physical dragging still needs desktop review. */
    for (guint i = 0; i < drags->len; ++i) {
        g_signal_emit_by_name(drags->pdata[i], "drag-begin",
            (gdouble)(bounds.origin.x + bounds.size.width / 2),
            (gdouble)(bounds.origin.y + bounds.size.height / 2));
        g_signal_emit_by_name(drags->pdata[i], "drag-update", 0., 12.);
        g_signal_emit_by_name(drags->pdata[i], "drag-end", 0., 12.);
    }
    /* Clicking, including vertical pointer jitter, must not replace default
     * or temporarily constrained intent with the current allocated width. */
    assert_pane_preferences(application, preferences);
    g_assert_false((gtk_widget_get_state_flags(handle) & GTK_STATE_FLAG_ACTIVE) != 0);
    for (guint i = 0; i < drags->len; ++i)
        g_signal_emit_by_name(drags->pdata[i], "drag-begin",
            (gdouble)(bounds.origin.x + bounds.size.width / 2),
            (gdouble)(bounds.origin.y + bounds.size.height / 2));
    g_assert_true((gtk_widget_get_state_flags(handle) & GTK_STATE_FLAG_ACTIVE) != 0);
    for (guint i = 0; i < drags->len; ++i)
        g_signal_emit_by_name(drags->pdata[i], "drag-update", offset, 0.);
    g_assert_cmpfloat_with_epsilon(pane_preference(application, queue), target, 0.001);
    gboolean selecting = selection_mode(application);
    if (selecting) {
        g_assert_false(press_named_key(root, "selection-shortcuts", GDK_KEY_Escape, 0));
        g_assert_true(selection_mode(application));
    }
    g_assert_true(press_named_key(handle, "pane-resize-keys", GDK_KEY_Escape, 0));
    assert_pane_preferences(application, preferences);
    g_assert_false((gtk_widget_get_state_flags(handle) & GTK_STATE_FLAG_ACTIVE) != 0);
    for (guint i = 0; i < drags->len; ++i) {
        g_signal_emit_by_name(drags->pdata[i], "drag-update", offset + 32, 0.);
        g_signal_emit_by_name(drags->pdata[i], "drag-end", offset + 32, 0.);
    }
    assert_pane_preferences(application, preferences);
    if (selecting) {
        g_assert_true(selection_mode(application));
        g_assert_true(press_named_key(root, "selection-shortcuts", GDK_KEY_Escape, 0));
        g_assert_false(selection_mode(application));
    }
    g_ptr_array_unref(drags);
}

static gboolean exercise_pane_control(GeezerApplication *application, GtkWindow *window, gboolean queue)
{
    GtkWidget *handle = find_named(GTK_WIDGET(window),
        queue ? "queue-resize-handle" : "navigation-resize-handle");
    g_assert_nonnull(handle);
    GeezerPaneSizing sizing = current_pane_sizing(application, window);
    g_assert_true(sizing.valid);
    assert_pane_accessibility(handle, queue, &sizing);
    gdouble previous[2];
    geezer_application_test_pane_preferences(application, &previous[0], &previous[1]);
    g_assert_false(set_accessible_pane_width(handle, NAN));
    if (!gtk_widget_get_mapped(handle) || !gtk_widget_is_sensitive(handle)) {
        g_assert_false(set_accessible_pane_width(handle, 480));
        assert_pane_preferences(application, previous);
        return FALSE;
    }
    g_assert_true(gtk_widget_grab_focus(handle));
    gdouble minimum = queue ? sizing.queue_min : sizing.navigation_min;
    gdouble maximum = queue ? sizing.queue_max : sizing.navigation_max;
    if (maximum - minimum < 1) return FALSE;
    gdouble value = minimum + (maximum - minimum) * 0.65;
    if (fabs(value - (queue ? sizing.queue_width : sizing.navigation_width)) < 0.001)
        value = minimum + (maximum - minimum) * 0.35;
    g_assert_true(set_accessible_pane_width(handle, value));
    g_assert_cmpfloat_with_epsilon(pane_preference(application, queue), value, 0.001);

    /* Arrow direction follows the physical boundary: Right expands the
     * start pane and shrinks the end pane. Read each live coupled range. */
    const guint keys[] = {GDK_KEY_Right, GDK_KEY_Left, GDK_KEY_Home, GDK_KEY_End};
    const GdkModifierType modifiers[] = {0, GDK_SHIFT_MASK, 0, 0};
    gboolean rtl = gtk_widget_get_direction(GTK_WIDGET(window)) == GTK_TEXT_DIR_RTL;
    gdouble direction = queue != rtl ? -1 : 1;
    for (guint i = 0; i < G_N_ELEMENTS(keys); ++i) {
        sizing = current_pane_sizing(application, window);
        minimum = queue ? sizing.queue_min : sizing.navigation_min;
        maximum = queue ? sizing.queue_max : sizing.navigation_max;
        if (!gtk_widget_is_sensitive(handle) || maximum - minimum < 1) return FALSE;
        value = queue ? sizing.queue_width : sizing.navigation_width;
        gdouble target = i == 0 ? value + direction * 8 :
            i == 1 ? value - direction * 32 : i == 2 ? minimum : maximum;
        target = CLAMP(target, minimum, maximum);
        g_assert_true(press_named_key(handle, "pane-resize-keys", keys[i], modifiers[i]));
        g_assert_cmpfloat_with_epsilon(pane_preference(application, queue), target, 0.001);
    }
    value = pane_preference(application, queue);
    g_assert_false(press_named_key(handle, "pane-resize-keys", GDK_KEY_Right, GDK_CONTROL_MASK));
    g_assert_false(set_accessible_pane_width(handle, INFINITY));
    g_assert_cmpfloat_with_epsilon(pane_preference(application, queue), value, 0.001);
    g_assert_true(press_named_key(handle, "pane-resize-keys", GDK_KEY_Return, 0));
    g_assert_cmpfloat(pane_preference(application, queue), ==, 0);
    g_assert_cmpfloat_with_epsilon(pane_preference(application, !queue), previous[!queue], 0.001);

    /* Leave a real nondefault preference for navigation, compact-state and
     * window-recreation checks. The other pane's intent stays independent. */
    sizing = current_pane_sizing(application, window);
    minimum = queue ? sizing.queue_min : sizing.navigation_min;
    maximum = queue ? sizing.queue_max : sizing.navigation_max;
    if (!gtk_widget_is_sensitive(handle) || maximum - minimum < 1) return FALSE;
    assert_pane_drag_cancel(application, window, queue); /* Escape preserves 0/default. */
    value = minimum + (maximum - minimum) * 0.65;
    if (fabs(value - (queue ? sizing.queue_width : sizing.navigation_width)) < 0.001)
        value = minimum + (maximum - minimum) * 0.35;
    g_assert_true(set_accessible_pane_width(handle, value));
    g_assert_cmpfloat_with_epsilon(pane_preference(application, queue), value, 0.001);
    sizing = current_pane_sizing(application, window);
    assert_pane_accessibility(handle, queue, &sizing);
    return TRUE;
}

static void test_pane_widgets(GuiRun *run, GtkWindow *window)
{
    GObject *browser_row = g_list_model_get_item(G_LIST_MODEL(run->browser_model), 0);
    GObject *queue_row = g_list_model_get_item(run->queue_model, 0);
    guint browser_changes = run->browser_changes, queue_changes = run->queue_changes;
    guint64 revision = geezer_application_test_queue_revision(run->application);
    for (guint i = 0; i < 2; ++i)
        run->pane_controls_covered[i] = exercise_pane_control(run->application, window, i);
    geezer_application_test_pane_preferences(run->application,
        &run->pane_preferences[0], &run->pane_preferences[1]);
    GObject *same = g_list_model_get_item(G_LIST_MODEL(run->browser_model), 0);
    g_assert_true(same == browser_row);
    g_object_unref(same);
    same = g_list_model_get_item(run->queue_model, 0);
    g_assert_true(same == queue_row);
    g_object_unref(same);
    g_assert_cmpuint(run->browser_changes, ==, browser_changes);
    g_assert_cmpuint(run->queue_changes, ==, queue_changes);
    g_assert_cmpuint(geezer_application_test_queue_revision(run->application), ==, revision);
    g_object_unref(browser_row);
    g_object_unref(queue_row);
    if (!run->pane_controls_covered[0] || !run->pane_controls_covered[1])
        g_test_message("Pane interaction coverage constrained: navigation %s, docked Queue %s; full native coverage requires visible handles with an adjustable range",
            run->pane_controls_covered[0] ? "covered" : "unavailable",
            run->pane_controls_covered[1] ? "covered" : "unavailable");
}

static guint menu_action_count(GMenuModel *model, const gchar *action)
{
    guint count = 0;
    for (gint i = 0; model && i < g_menu_model_get_n_items(model); ++i) {
        gchar *name = NULL;
        g_menu_model_get_item_attribute(model, i, G_MENU_ATTRIBUTE_ACTION, "s", &name);
        if (!g_strcmp0(name, action)) ++count;
        g_free(name);
        const gchar *links[] = {G_MENU_LINK_SECTION, G_MENU_LINK_SUBMENU};
        for (guint j = 0; j < G_N_ELEMENTS(links); ++j) {
            GMenuModel *child = g_menu_model_get_item_link(model, i, links[j]);
            if (child) {
                count += menu_action_count(child, action);
                g_object_unref(child);
            }
        }
    }
    return count;
}

static gboolean menu_has_action(GMenuModel *model, const gchar *action)
{ return menu_action_count(model, action) != 0; }

static void test_queue_menu_and_keys(GeezerApplication *application, GtkWindow *window)
{
    GtkMenuButton *menu = GTK_MENU_BUTTON(find_named(GTK_WIDGET(window), "queue-track-menu"));
    assert_unbuilt_menu(menu);
    GtkWidget *queue = find_named(GTK_WIDGET(window), "queue-list");
    GtkSelectionModel *selection = gtk_list_view_get_model(GTK_LIST_VIEW(queue));
    g_assert_true(GTK_IS_SINGLE_SELECTION(selection));
    g_assert_true(gtk_selection_model_select_item(selection, 0, TRUE));
    g_assert_true(gtk_widget_grab_focus(queue));
    g_assert_true(press_named_key(queue, "queue-shortcuts", GDK_KEY_F10, GDK_SHIFT_MASK));
    GMenuModel *model = close_row_menu(menu);
    GVariant *remove = find_menu_target(model, "Remove from Queue", "app.queue-remove");
    g_assert_nonnull(remove);
    g_assert_true(g_variant_is_of_type(remove, G_VARIANT_TYPE_UINT64));
    guint64 serial = g_variant_get_uint64(remove);
    g_assert_cmpuint(serial, >, 0);
    g_assert_false(menu_has_action(model, "app.queue-next-item"));
    g_assert_false(menu_has_action(model, "app.queue-up"));
    g_assert_false(menu_has_action(model, "app.queue-down"));
    g_assert_false(menu_has_action(model, "app.queue-end"));
    g_variant_unref(remove);
    GtkMenuButton *header = GTK_MENU_BUTTON(find_named(GTK_WIDGET(window), "queue-actions"));
    g_assert_nonnull(header);
    g_assert_true(menu_has_action(gtk_menu_button_get_menu_model(header), "app.undo"));
    g_assert_true(menu_has_action(gtk_menu_button_get_menu_model(header), "app.queue-clear"));

    g_assert_true(gtk_widget_grab_focus(queue));
    CatalogueActions actions = {0};
    geezer_application_test_set_action_sink(application, catalogue_action, &actions);
    guint64 revision = geezer_application_test_queue_revision(application);
    g_assert_true(press_named_key(queue, "queue-shortcuts", GDK_KEY_Delete, 0));
    g_assert_cmpstr(actions.name, ==, "queue-remove");
    g_assert_true(g_variant_is_of_type(actions.target, G_VARIANT_TYPE_UINT64));
    g_assert_cmpuint(g_variant_get_uint64(actions.target), ==, serial);
    g_assert_cmpuint(geezer_application_test_queue_revision(application), ==, revision);
    g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(selection)), ==, 1);
    geezer_application_test_set_action_sink(application, NULL, NULL);
    g_free(actions.name);
    g_clear_pointer(&actions.target, g_variant_unref);
}

static void test_queue_projection_lifetime(GeezerApplication *application, GtkWindow *window)
{
    GtkListView *queue = GTK_LIST_VIEW(find_named(GTK_WIDGET(window), "queue-list"));
    GtkSingleSelection *selection = GTK_SINGLE_SELECTION(gtk_list_view_get_model(queue));
    g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(selection)), ==, 1);
    gtk_single_selection_set_selected(selection, 0);
    GObject *row = g_list_model_get_item(G_LIST_MODEL(selection), 0);
    GWeakRef weak;
    g_weak_ref_init(&weak, row);
    g_object_unref(row);
    guint64 revision = geezer_application_test_queue_revision(application);
    g_action_group_change_action_state(G_ACTION_GROUP(application), "queue", g_variant_new_boolean(FALSE));
    assert_queue_open(application, window, FALSE);
    g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(selection)), ==, 0);
    g_assert_null(g_weak_ref_get(&weak));
    g_assert_cmpuint(geezer_application_test_queue_revision(application), ==, revision);
    g_action_group_change_action_state(G_ACTION_GROUP(application), "queue", g_variant_new_boolean(TRUE));
    assert_queue_open(application, window, TRUE);
    g_assert_true(gtk_list_view_get_model(queue) == GTK_SELECTION_MODEL(selection));
    g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(selection)), ==, 1);
    g_assert_cmpuint(gtk_single_selection_get_selected(selection), ==, 0);
    g_assert_cmpuint(geezer_application_test_queue_revision(application), ==, revision);
    g_weak_ref_clear(&weak);
}

static void assert_pointer_route(GtkWindow *window, GtkWidget *point, GtkWidget *surface, gboolean inside)
{
    graphene_rect_t bounds;
    g_assert_true(gtk_widget_get_mapped(point));
    g_assert_true(gtk_widget_compute_bounds(point, GTK_WIDGET(window), &bounds));
    g_assert_cmpfloat(bounds.size.width, >, 0);
    g_assert_cmpfloat(bounds.size.height, >, 0);
    GtkWidget *picked = gtk_widget_pick(GTK_WIDGET(window),
        bounds.origin.x + bounds.size.width / 2,
        bounds.origin.y + bounds.size.height / 2, GTK_PICK_DEFAULT);
    g_assert_nonnull(picked);
    gboolean routes_to_source = picked == surface || gtk_widget_is_ancestor(picked, surface);
    g_assert_cmpint(routes_to_source, ==, inside);
}

static void test_queue_drag_surface(GtkWindow *window, GtkWidget *surface)
{
    /* Hit testing must route the title and artwork through the source,
     * while ordinary buttons keep their own click handling. This uses
     * allocated widgets, not an end-to-end GDK drag. */
    GtkEventController *source = named_controller(surface, "queue-drag-source", GTK_TYPE_DRAG_SOURCE);
    g_assert_true(gtk_event_controller_get_widget(source) == surface);
    g_assert_true(gtk_widget_get_can_target(surface));
    g_assert_cmpint(gtk_event_controller_get_propagation_phase(source), ==, GTK_PHASE_CAPTURE);
    g_assert_cmpuint(gtk_gesture_single_get_button(GTK_GESTURE_SINGLE(source)), ==, GDK_BUTTON_PRIMARY);
    g_assert_true((gtk_drag_source_get_actions(GTK_DRAG_SOURCE(source)) & GDK_ACTION_MOVE) != 0);
    GtkWidget *title = find_widget(surface, GTK_TYPE_LABEL);
    GtkWidget *artwork = find_widget(surface, GTK_TYPE_PICTURE);
    g_assert_nonnull(title);
    g_assert_nonnull(artwork);
    assert_pointer_route(window, title, surface, TRUE);
    assert_pointer_route(window, artwork, surface, TRUE);
    assert_artist_caption(find_named(surface, "queue-track-metadata"), title);
    assert_artist_caption(find_named(GTK_WIDGET(window), "player-metadata"),
                           find_css_class(GTK_WIDGET(window), "player-title"));

    GtkWidget *row = surface;
    while (row && !gtk_widget_has_css_class(row, "queue-track")) row = gtk_widget_get_parent(row);
    g_assert_nonnull(row);
    GtkWidget *play = find_named(row, "queue-play-button");
    GtkWidget *remove = find_named(row, "queue-remove-button");
    GtkWidget *menu = find_named(row, "queue-track-menu");
    g_assert_nonnull(play);
    g_assert_nonnull(remove);
    g_assert_nonnull(menu);
    assert_pointer_route(window, play, surface, FALSE);
    assert_pointer_route(window, remove, surface, FALSE);
    assert_pointer_route(window, menu, surface, FALSE);
    GtkEventController *target = named_controller(row, "queue-drop-target", GTK_TYPE_DROP_TARGET);
    g_assert_true((gtk_drop_target_get_actions(GTK_DROP_TARGET(target)) & GDK_ACTION_MOVE) != 0);
    g_assert_true(gdk_content_formats_contain_gtype(gtk_drop_target_get_formats(GTK_DROP_TARGET(target)), G_TYPE_UINT64));

    /* A drag surface must not make the current entry movable. The real
     * prepare callback rechecks the controller's stable-serial eligibility. */
    GdkContentProvider *provider = NULL;
    g_signal_emit_by_name(source, "prepare", (gdouble)gtk_widget_get_width(surface) / 2,
                         (gdouble)gtk_widget_get_height(surface) / 2, &provider);
    g_assert_null(provider);
    g_object_unref(target);
    g_object_unref(source);
}

static void test_sorting_selection_widgets(GeezerApplication *application, GtkWindow *window)
{
    CatalogueActions actions = {0};
    geezer_application_test_set_action_sink(application, catalogue_action, &actions);
    GActionGroup *app = G_ACTION_GROUP(application);
    g_action_group_change_action_state(app, "select", g_variant_new_boolean(FALSE));
    GeezerListing empty = {0};
    geezer_application_test_display_listing(application, &empty, "/");
    geezer_application_test_reset_navigation(application);
    GeezerEntry tracks[] = {
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/91", .play_path="/track/91", .title="Zulu", .subtitle="Gamma", .release_date="2021-01-01"},
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/92", .play_path="/track/92", .title="Beta", .subtitle="Beta", .release_date="2024-01-01"},
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/91", .play_path="/track/91", .title="Alpha", .subtitle="Gamma", .release_date="2023-01-01",
         .artist_path="/artist/41", .album="Fixture Album", .album_path="/album/51"},
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/93", .play_path="/track/93", .title="Delta", .subtitle="Alpha"},
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/94", .play_path="/track/94", .title="Charlie", .subtitle="Alpha", .release_date="2025-01-01"},
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/91", .play_path="/track/91", .title="Aardvark", .subtitle="Gamma", .release_date="2026-01-01"}
    };
    const gchar *path = "/search/track?q=selection";
    GeezerListing listing = {.entries=tracks, .length=4,
        .playable=TRUE, .has_more=TRUE, .play_path=(gchar *)path};
    geezer_application_test_navigate(application, path);
    geezer_application_test_display_listing(application, &listing, path);
    GtkDropDown *sort = GTK_DROP_DOWN(find_named(GTK_WIDGET(window), "catalogue-sort"));
    g_assert_nonnull(sort);
    g_assert_true(gtk_widget_is_visible(GTK_WIDGET(sort)));
    assert_result_sort(window, "Relevance", TRUE);
    GtkLabel *scope = GTK_LABEL(find_named(GTK_WIDGET(window), "catalogue-sort-scope"));
    g_assert_cmpstr(gtk_label_get_text(scope), ==, "Loaded items");
    GtkListView *list = GTK_LIST_VIEW(find_named(GTK_WIDGET(window), "browser-list"));
    GtkSelectionModel *model = assert_browser_models(window, "list");
    g_assert_true(GTK_IS_SINGLE_SELECTION(model));
    gtk_single_selection_set_selected(GTK_SINGLE_SELECTION(model), 0);
    guint64 queue_revision = geezer_application_test_queue_revision(application);
    choose_sort(sort, "A-Z");
    model = assert_browser_models(window, "list");
    g_assert_cmpuint(gtk_single_selection_get_selected(GTK_SINGLE_SELECTION(model)), ==, 3);
    g_signal_emit_by_name(list, "activate", 0u);
    assert_listed_action(&actions, path, "/track/91", 2); /* Sorted Alpha retains source index two. */
    choose_sort(sort, "Release date");
    g_signal_emit_by_name(list, "activate", 0u);
    assert_listed_action(&actions, path, "/track/92", 1);
    g_signal_emit_by_name(list, "activate", 3u);
    assert_listed_action(&actions, path, "/track/93", 3); /* Missing date stays last. */
    choose_sort(sort, "A-Z");

    /* Select a precise occurrence through the same target used by an item
     * menu/hold, rather than seeding the previously focused row. */
    g_signal_emit_by_name(list, "activate", 0u);
    GVariant *held_target = g_variant_ref(actions.target);
    model = assert_browser_models(window, "list");
    gtk_single_selection_set_selected(GTK_SINGLE_SELECTION(model), 3);
    guint held_calls = actions.calls;
    g_action_group_activate_action(app, "select-item", held_target);
    g_assert_true(selection_mode(application));
    const guint held_selection[] = {0};
    assert_selected_rows(assert_browser_models(window, "list"), held_selection, 1);
    g_signal_emit_by_name(list, "activate", 0u);
    g_assert_cmpuint(actions.calls, ==, held_calls); /* Release cannot play the held row. */
    g_action_group_activate_action(app, "select-none", NULL);
    g_assert_true(selection_mode(application));
    g_assert_true(gtk_widget_is_visible(find_named(GTK_WIDGET(window), "catalogue-selection")));
    g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(find_named(GTK_WIDGET(window), "catalogue-select"))),
        ==, "Exit selection");
    g_action_group_change_action_state(app, "select", g_variant_new_boolean(FALSE));

    GtkWidget *held_row = find_css_class(GTK_WIDGET(list), "track-row");
    g_assert_nonnull(held_row);
    GtkListItem *held_item = g_object_get_data(G_OBJECT(held_row), "list-item");
    g_assert_true(GTK_IS_LIST_ITEM(held_item));
    guint held_position = gtk_list_item_get_position(held_item);
    GtkEventController *click = named_controller(held_row, "catalogue-click", GTK_TYPE_GESTURE_CLICK);
    GtkEventController *hold = named_controller(held_row, "catalogue-hold", GTK_TYPE_GESTURE_LONG_PRESS);
    g_assert_true(gtk_gesture_is_grouped_with(GTK_GESTURE(click), GTK_GESTURE(hold)));
    held_calls = actions.calls;
    g_signal_emit_by_name(click, "pressed", 1, 0.0, 0.0);
    g_signal_emit_by_name(hold, "pressed", 0.0, 0.0);
    g_assert_true(selection_mode(application));
    assert_selected_rows(assert_browser_models(window, "list"), &held_position, 1);
    /* A model change may recycle the held row. Its outstanding release must
     * neither act on the replacement nor undo the first selection. */
    g_signal_emit_by_name(click, "released", 1, 0.0, 0.0);
    assert_selected_rows(assert_browser_models(window, "list"), &held_position, 1);
    g_assert_cmpuint(actions.calls, ==, held_calls);
    g_object_unref(click);
    g_object_unref(hold);
    g_action_group_change_action_state(app, "select", g_variant_new_boolean(FALSE));

    /* Only Alpha has both links. Switching selection models can rebind its row. */
    gtk_test_widget_wait_for_draw(GTK_WIDGET(list));
    GtkWidget *alpha = find_track_row(GTK_WIDGET(list), "Alpha");
    g_assert_nonnull(alpha);
    GtkWidget *metadata = find_named(alpha, "track-metadata");
    g_assert_true(GTK_IS_LABEL(metadata));
    g_assert_true(geezer_caption_has_links(GTK_LABEL(metadata)));
    g_action_group_change_action_state(app, "select", g_variant_new_boolean(TRUE));
    g_assert_true(selection_mode(application));
    gtk_test_widget_wait_for_draw(GTK_WIDGET(list));
    model = assert_browser_models(window, "list");
    g_assert_true(GTK_IS_MULTI_SELECTION(model));
    alpha = find_track_row(GTK_WIDGET(list), "Alpha");
    g_assert_nonnull(alpha);
    metadata = find_named(alpha, "track-metadata");
    g_assert_true(GTK_IS_LABEL(metadata));
    g_assert_true(gtk_widget_get_mapped(metadata));
    g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(metadata)), ==, "Gamma · Fixture Album");
    g_assert_false(geezer_caption_has_links(GTK_LABEL(metadata)));
    g_assert_false(gtk_widget_get_can_target(metadata));
    g_assert_false(gtk_widget_get_focusable(metadata));
    guint caption_calls = actions.calls;
    activate_caption(metadata, tracks[2].artist_path);
    activate_caption(metadata, tracks[2].album_path);
    g_assert_cmpuint(actions.calls, ==, caption_calls);
    g_action_group_activate_action(app, "select-none", NULL);
    g_assert_true(gtk_selection_model_select_item(model, 0, FALSE)); /* Later provider occurrence of /track/91. */
    g_assert_true(gtk_selection_model_select_item(model, 1, FALSE));
    g_assert_true(gtk_widget_is_visible(find_named(GTK_WIDGET(window), "catalogue-selection")));
    GtkLabel *count = GTK_LABEL(find_named(GTK_WIDGET(window), "selection-count"));
    g_assert_true(g_str_has_prefix(gtk_label_get_text(count), "2"));
    choose_sort(sort, "Relevance");
    model = assert_browser_models(window, "list");
    const guint reversed_selection[] = {1, 2};
    assert_selected_rows(model, reversed_selection, G_N_ELEMENTS(reversed_selection));
    GtkWidget *append = find_named(GTK_WIDGET(window), "selection-append");
    g_assert_nonnull(append);
    g_signal_emit_by_name(append, "clicked");
    const gchar *reverse_paths[] = {"/track/92", "/track/91"};
    assert_batch_action(&actions, "queue-append", reverse_paths, G_N_ELEMENTS(reverse_paths));
    guint64 failed_batch = geezer_application_test_selection_batch(application);
    g_assert_cmpuint(failed_batch, !=, 0);
    g_assert_true(selection_mode(application)); /* Accepted is not yet committed. */
    g_assert_nonnull(strstr(gtk_label_get_text(count), "Queuing"));
    g_assert_false(g_action_group_get_action_enabled(app, "selection-append"));
    g_assert_false(g_action_group_get_action_enabled(app, "selection-next"));
    guint pending_calls = actions.calls;
    g_action_group_activate_action(app, "selection-next", NULL);
    g_assert_cmpuint(actions.calls, ==, pending_calls);
    geezer_application_test_selection_batch_finished(application, failed_batch + 1, TRUE);
    g_assert_cmpuint(geezer_application_test_selection_batch(application), ==, failed_batch);
    geezer_application_test_selection_batch_finished(application, failed_batch, FALSE);
    g_assert_cmpuint(geezer_application_test_selection_batch(application), ==, 0);
    g_assert_true(selection_mode(application));
    assert_selected_rows(assert_browser_models(window, "list"), reversed_selection, G_N_ELEMENTS(reversed_selection));
    g_assert_true(g_action_group_get_action_enabled(app, "selection-append"));
    g_signal_emit_by_name(append, "clicked");
    guint64 successful_batch = geezer_application_test_selection_batch(application);
    g_assert_cmpuint(successful_batch, >, failed_batch);
    /* Presentation-only sorting must not invalidate the captured operation. */
    choose_sort(sort, "A-Z");
    g_assert_cmpuint(geezer_application_test_selection_batch(application), ==, successful_batch);
    choose_sort(sort, "Release date");
    g_assert_cmpuint(geezer_application_test_selection_batch(application), ==, successful_batch);
    geezer_application_test_selection_batch_finished(application, failed_batch, TRUE);
    g_assert_true(selection_mode(application));
    g_assert_cmpuint(geezer_application_test_selection_batch(application), ==, successful_batch);
    geezer_application_test_selection_batch_finished(application, successful_batch, TRUE);
    g_assert_false(selection_mode(application));
    g_assert_cmpuint(geezer_application_test_selection_batch(application), ==, 0);

    /* Restore the same selected identities if queuing deliberately clears
     * selection mode, then simulate the next completed raw provider page. */
    g_action_group_change_action_state(app, "select", g_variant_new_boolean(TRUE));
    g_action_group_activate_action(app, "select-none", NULL);
    model = assert_browser_models(window, "list");
    gtk_selection_model_select_item(model, 0, FALSE);
    gtk_selection_model_select_item(model, 1, FALSE);
    g_action_group_activate_action(app, "selection-append", NULL);
    guint64 paged_batch = geezer_application_test_selection_batch(application);
    g_assert_cmpuint(paged_batch, !=, 0);
    listing.length = G_N_ELEMENTS(tracks);
    geezer_application_test_append_listing(application, &listing, path);
    g_assert_cmpuint(geezer_application_test_selection_batch(application), ==, paged_batch);
    model = assert_browser_models(window, "list");
    g_assert_true(GTK_IS_MULTI_SELECTION(model));
    const guint loaded_selection[] = {2, 3};
    assert_selected_rows(model, loaded_selection, G_N_ELEMENTS(loaded_selection));
    choose_sort(sort, "A-Z");
    model = assert_browser_models(window, "list");
    const guint ascending_selection[] = {1, 2};
    assert_selected_rows(model, ascending_selection, G_N_ELEMENTS(ascending_selection));
    g_assert_cmpuint(geezer_application_test_selection_batch(application), ==, paged_batch);
    geezer_application_test_selection_batch_finished(application, paged_batch, FALSE);
    g_assert_true(selection_mode(application));
    assert_selected_rows(model, ascending_selection, G_N_ELEMENTS(ascending_selection));
    GtkWidget *next = find_named(GTK_WIDGET(window), "selection-next");
    g_assert_nonnull(next);
    g_signal_emit_by_name(next, "clicked");
    const gchar *ascending_paths[] = {"/track/91", "/track/92"};
    assert_batch_action(&actions, "queue-next", ascending_paths, G_N_ELEMENTS(ascending_paths));
    guint64 edited_batch = geezer_application_test_selection_batch(application);
    g_assert_cmpuint(edited_batch, !=, 0);
    /* A user can start a different selection while the captured batch runs.
     * Its late success must not discard these newly chosen marks. */
    model = assert_browser_models(window, "list");
    gtk_selection_model_unselect_item(model, 2);
    g_assert_cmpuint(geezer_application_test_selection_batch(application), ==, 0);
    geezer_application_test_selection_batch_finished(application, edited_batch, TRUE);
    g_assert_true(selection_mode(application));
    const guint edited_selection[] = {1};
    assert_selected_rows(model, edited_selection, G_N_ELEMENTS(edited_selection));

    g_action_group_activate_action(app, "select-all", NULL);
    model = assert_browser_models(window, "list");
    g_assert_true(GTK_IS_MULTI_SELECTION(model));
    const guint all[] = {0, 1, 2, 3, 4, 5};
    assert_selected_rows(model, all, G_N_ELEMENTS(all));
    g_action_group_activate_action(app, "selection-append", NULL);
    const gchar *all_paths[] = {"/track/91", "/track/91", "/track/92", "/track/94", "/track/93", "/track/91"};
    assert_batch_action(&actions, "queue-append", all_paths, G_N_ELEMENTS(all_paths));
    guint64 exited_batch = geezer_application_test_selection_batch(application);
    g_assert_cmpuint(exited_batch, !=, 0);
    g_action_group_change_action_state(app, "select", g_variant_new_boolean(FALSE));
    g_assert_cmpuint(geezer_application_test_selection_batch(application), ==, 0);
    g_action_group_activate_action(app, "select-all", NULL);
    geezer_application_test_selection_batch_finished(application, exited_batch, TRUE);
    g_assert_true(selection_mode(application));
    assert_selected_rows(assert_browser_models(window, "list"), all, G_N_ELEMENTS(all));
    g_action_group_change_action_state(app, "select", g_variant_new_boolean(TRUE));
    g_action_group_activate_action(app, "select-none", NULL);
    model = assert_browser_models(window, "list");
    assert_selected_rows(model, NULL, 0);
    guint calls = actions.calls;
    g_action_group_activate_action(app, "selection-append", NULL);
    g_action_group_activate_action(app, "selection-next", NULL);
    g_assert_cmpuint(actions.calls, ==, calls); /* Empty batches never reach the queue. */

    g_action_group_change_action_state(app, "select", g_variant_new_boolean(FALSE));
    model = assert_browser_models(window, "list");
    gtk_single_selection_set_selected(GTK_SINGLE_SELECTION(model), 1); /* Alpha: provider occurrence one. */
    GeezerPageState *saved = geezer_application_test_page_state(application);
    g_assert_cmpuint(saved->catalogue_sort, ==, GEEZER_CATALOGUE_SORT_TITLE_ASC);
    g_assert_cmpstr(saved->selected_path, ==, "/track/91");
    g_assert_cmpuint(saved->selected_occurrence, ==, 1);
    geezer_page_state_free(saved);
    g_action_group_change_action_state(app, "select", g_variant_new_boolean(TRUE));
    g_action_group_activate_action(app, "select-none", NULL);
    model = assert_browser_models(window, "list");
    gtk_selection_model_select_item(model, 1, FALSE);
    gtk_selection_model_select_item(model, 2, FALSE);
    g_action_group_activate_action(app, "selection-append", NULL);
    guint64 old_page_batch = geezer_application_test_selection_batch(application);
    g_assert_cmpuint(old_page_batch, !=, 0);
    geezer_application_test_navigate(application, "/albums");
    g_assert_false(selection_mode(application));
    g_assert_cmpuint(geezer_application_test_selection_batch(application), ==, 0);
    GeezerEntry album_rows[] = {
        {.kind=GEEZER_ENTITY_ALBUM, .path="/album/501", .play_path="/album/501",
         .title="One album", .release_date="2020-01-01"},
        {.kind=GEEZER_ENTITY_ALBUM, .path="/album/502", .play_path="/album/502", .title="Two albums", .release_date="2022-01-01"}
    };
    GeezerListing albums = {.entries=album_rows, .length=G_N_ELEMENTS(album_rows)};
    geezer_application_test_display_listing(application, &albums, "/albums");
    const gchar *album_choices[] = {"Recently added", "A-Z (album)", "A-Z (artist)", "Release date"};
    g_assert_cmpuint(g_list_model_get_n_items(gtk_drop_down_get_model(sort)), ==, G_N_ELEMENTS(album_choices));
    for (guint i = 0; i < G_N_ELEMENTS(album_choices); ++i) g_assert_cmpuint(sort_option(sort, album_choices[i]), ==, i);
    g_assert_cmpuint(gtk_drop_down_get_selected(sort), ==, 0);
    calls = actions.calls;
    g_action_group_activate_action(app, "select-item", held_target);
    g_assert_false(selection_mode(application));
    g_assert_cmpuint(actions.calls, ==, calls); /* A retained old menu cannot select a new page. */
    g_variant_unref(held_target);
    g_action_group_activate_action(app, "select-all", NULL);
    geezer_application_test_selection_batch_finished(application, old_page_batch, TRUE);
    g_assert_true(selection_mode(application));
    const guint selected_albums[] = {0, 1};
    model = assert_browser_models(window, "grid");
    assert_selected_rows(model, selected_albums, G_N_ELEMENTS(selected_albums));
    gtk_selection_model_unselect_item(model, 1); /* Keep the older album selected through the sort. */
    choose_sort(sort, "Release date");
    g_assert_true(gtk_selection_model_is_selected(model, 1));
    g_action_group_activate_action(app, "back", NULL);
    assert_ordered_page_action(&actions, path, G_N_ELEMENTS(tracks), 0, GEEZER_RELEASE_ORDER_RANK);
    geezer_application_test_display_listing(application, &listing, path);
    model = assert_browser_models(window, "list");
    g_assert_true(GTK_IS_SINGLE_SELECTION(model));
    g_assert_cmpuint(gtk_drop_down_get_selected(sort), ==, sort_option(sort, "A-Z"));
    g_assert_cmpuint(gtk_single_selection_get_selected(GTK_SINGLE_SELECTION(model)), ==, 1);
    g_assert_false(selection_mode(application));
    saved = geezer_application_test_page_state(application);
    g_assert_cmpuint(saved->selected_occurrence, ==, 1);
    geezer_page_state_free(saved);
    g_action_group_activate_action(app, "forward", NULL);
    geezer_application_test_display_listing(application, &albums, "/albums");
    g_assert_cmpuint(gtk_drop_down_get_selected(sort), ==, sort_option(sort, "Release date"));
    g_assert_cmpuint(geezer_application_test_queue_revision(application), ==, queue_revision);


    geezer_application_test_display_listing(application, NULL, NULL);
    geezer_application_test_reset_navigation(application);
    geezer_application_test_set_action_sink(application, NULL, NULL);
    g_free(actions.name);
    g_clear_pointer(&actions.target, g_variant_unref);
}

static void assert_album_number(GtkWidget *row, guint expected)
{
    GtkWidget *slot = find_named(row, "track-leading-slot");
    GtkWidget *number = find_named(row, "album-track-number");
    GtkWidget *play = find_named(row, "track-play-button");
    g_assert_true(GTK_IS_OVERLAY(slot));
    g_assert_true(GTK_IS_LABEL(number));
    g_assert_true(gtk_overlay_get_child(GTK_OVERLAY(slot)) == play);
    gchar text[32];
    g_snprintf(text, sizeof text, "%u", expected);
    g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(number)), ==, text);
    g_assert_true(gtk_widget_get_visible(number));
    g_assert_false(gtk_widget_get_can_target(number));
    g_assert_false(gtk_widget_get_focusable(number));
}

static void assert_album_play_revealed(GtkWidget *row, gboolean revealed)
{
    GtkWidget *play = find_named(row, "track-play-button");
    GtkWidget *number = find_named(row, "album-track-number");
    g_assert_true(gtk_widget_get_visible(find_named(row, "track-leading-slot")));
    g_assert_cmpfloat(gtk_widget_get_opacity(number), ==, revealed ? 0 : 1);
    g_assert_cmpfloat(gtk_widget_get_opacity(play), ==, revealed ? 1 : 0);
    g_assert_cmpint(gtk_widget_get_can_target(play), ==, revealed);
}

static void test_album_track_widgets(GeezerApplication *application, GtkWindow *window)
{
    CatalogueActions actions = {0};
    geezer_application_test_set_action_sink(application, catalogue_action, &actions);
    GeezerArtistCredit credits[] = {
        {.name="Album lead", .path="/artist/41", .role=0, .order=1},
        {.name="First guest", .path="/artist/42", .role=0, .order=2},
        {.name="Second guest", .path="/artist/43", .role=5, .order=3}
    };
    GeezerEntry entries[] = {
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/91", .play_path="/track/91",
         .title="Zulu ordinary", .subtitle="Album lead", .artist_path="/artist/41",
         .album="Album fixture", .album_path="/album/51", .detail="3:00",
         .track_number=7,
         .art_uri="https://example.invalid/album-cover.jpg",
         .artists=credits, .n_artists=1, .artists_known=TRUE},
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/92", .play_path="/track/92",
         .title="Alpha with guests", .subtitle="Album lead", .artist_path="/artist/41",
         .album="Album fixture", .album_path="/album/51", .detail="4:00",
         .art_uri="https://example.invalid/album-cover.jpg",
         .artists=credits, .n_artists=G_N_ELEMENTS(credits), .artists_known=TRUE}
    };
    GeezerListing album = {.kind=GEEZER_ENTITY_ALBUM, .title="Album fixture",
        .subtitle="Album lead", .artist_path="/artist/41", .play_path="/album/51",
        .entries=entries, .length=G_N_ELEMENTS(entries), .playable=TRUE,
        .album_artists=credits, .n_album_artists=1, .album_artist_mode=GEEZER_ALBUM_ARTISTS_WITH};
    geezer_application_test_favourite_state(application, "/track/92", GEEZER_FAVOURITE_NO,
        FALSE, FALSE, NULL);
    geezer_application_test_display_listing(application, &album, "/album/51");
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    GtkWidget *list = find_named(GTK_WIDGET(window), "browser-list");
    g_assert_false(gtk_list_view_get_show_separators(GTK_LIST_VIEW(list)));
    GtkWidget *sort = find_named(GTK_WIDGET(window), "catalogue-sort");
    g_assert_false(gtk_widget_get_visible(sort));

    g_assert_null(gtk_list_view_get_header_factory(GTK_LIST_VIEW(list)));
    GtkWidget *ordinary = find_track_row(list, "Zulu ordinary");
    GtkWidget *guest = find_track_row(list, "Alpha with guests");
    g_assert_nonnull(ordinary);
    g_assert_nonnull(guest);
    assert_album_number(ordinary, 7);
    assert_album_number(guest, 2);
    GtkWidget *search = find_named(GTK_WIDGET(window), "search-entry");
    GtkWidget *play = find_named(guest, "track-play-button");
    gtk_test_accessible_assert_property(play, GTK_ACCESSIBLE_PROPERTY_LABEL,
        "Play track 2: Alpha with guests");
    GtkEventControllerMotion *motion = g_object_get_data(G_OBJECT(guest), "card-motion");
    g_assert_true(gtk_widget_grab_focus(search));
    if (!gtk_event_controller_motion_contains_pointer(motion))
        assert_album_play_revealed(guest, FALSE);
    g_assert_true(gtk_widget_grab_focus(play));
    assert_album_play_revealed(guest, TRUE);
    g_signal_emit_by_name(play, "clicked");
    assert_listed_action(&actions, "/album/51", "/track/92", 1);
    g_assert_true(gtk_widget_grab_focus(search));
    if (!gtk_event_controller_motion_contains_pointer(motion))
        assert_album_play_revealed(guest, FALSE);
    assert_album_number(guest, 2);
    GtkLabel *heading = GTK_LABEL(find_named(GTK_WIDGET(window), "album-artist-column"));
    g_assert_cmpstr(gtk_label_get_text(heading), ==, "With");
    GtkLabel *caption = g_object_get_data(G_OBJECT(ordinary), "subtitle");
    g_assert_cmpstr(gtk_label_get_text(caption), ==, "");
    g_assert_false(geezer_caption_has_links(caption));
    g_assert_false(gtk_widget_get_can_target(GTK_WIDGET(caption)));
    /* Wide rows reserve a blank column; narrow rows collapse the empty line. */
    if (gtk_widget_get_parent(GTK_WIDGET(caption)) == g_object_get_data(G_OBJECT(ordinary), "labels"))
        g_assert_false(gtk_widget_get_visible(GTK_WIDGET(caption)));
    GtkWidget *album_rows[] = {ordinary, guest};
    for (guint i = 0; i < G_N_ELEMENTS(album_rows); ++i) {
        GtkWidget *row = album_rows[i];
        g_assert_true(GPOINTER_TO_INT(g_object_get_data(G_OBJECT(row), "album-row")));
        GtkWidget *artwork = find_named(row, "track-artwork");
        g_assert_nonnull(artwork);
        g_assert_false(gtk_widget_get_visible(artwork));
        GtkPicture *picture = g_object_get_data(G_OBJECT(row), "picture");
        g_assert_null(gtk_picture_get_paintable(picture));
        g_assert_null(g_object_get_data(G_OBJECT(picture), "geezer-image-uri"));
        g_assert_null(g_object_get_data(G_OBJECT(picture), "geezer-image-cancel"));
        GtkWidget *favourite = find_named(row, "track-favourite-button");
        g_assert_true(gtk_widget_get_parent(favourite) == g_object_get_data(G_OBJECT(row), "tail"));
    }
    caption = g_object_get_data(G_OBJECT(guest), "subtitle");
    g_assert_cmpstr(gtk_label_get_text(caption), ==, "First guest, Second guest");
    activate_caption(GTK_WIDGET(caption), "/artist/42");
    assert_string_action(&actions, "browse", "/artist/42");
    guint calls = actions.calls;
    activate_caption(GTK_WIDGET(caption), "/artist/41");
    activate_caption(GTK_WIDGET(caption), "/album/51");
    g_assert_cmpuint(actions.calls, ==, calls);
    GtkMenuButton *menu = GTK_MENU_BUTTON(find_named(guest, "track-menu"));
    assert_unbuilt_menu(menu);
    g_assert_true(press_named_key(guest, NULL, GDK_KEY_Menu, 0));
    GVariant *target = find_menu_target(close_row_menu(menu), "Second guest", "app.browse");
    g_assert_nonnull(target); /* Full artist names are reachable through the keyboard menu. */
    g_assert_cmpstr(g_variant_get_string(target, NULL), ==, "/artist/43");
    g_variant_unref(target);

    GtkWidget *favourite = find_named(guest, "track-favourite-button");
    g_assert_true(gtk_widget_get_sensitive(favourite));
    g_assert_true(gtk_widget_get_focusable(favourite));
    g_assert_true(gtk_widget_grab_focus(favourite));
    g_assert_true(gtk_widget_get_can_target(favourite));
    g_assert_cmpfloat(gtk_widget_get_opacity(favourite), ==, 1);
    assert_album_play_revealed(guest, TRUE); /* Any row control's focus reveals Play. */
    g_signal_emit_by_name(favourite, "clicked");
    g_assert_cmpstr(actions.name, ==, "favourite");
    const gchar *favourite_path;
    gboolean save;
    g_variant_get(actions.target, "(&sb)", &favourite_path, &save);
    g_assert_cmpstr(favourite_path, ==, "/track/92");
    g_assert_true(save);
    g_assert_cmpuint(g_list_model_get_n_items(gtk_drop_down_get_model(GTK_DROP_DOWN(sort))), ==, 0);
    ordinary = find_track_row(list, "Zulu ordinary");
    guest = find_track_row(list, "Alpha with guests");
    assert_album_number(ordinary, 7);
    assert_album_number(guest, 2);
    g_signal_emit_by_name(list, "activate", 0u);
    assert_listed_action(&actions, "/album/51", "/track/91", 0);

    g_action_group_change_action_state(G_ACTION_GROUP(application), "select", g_variant_new_boolean(TRUE));
    guest = find_track_row(list, "Alpha with guests");
    g_assert_nonnull(guest);
    caption = g_object_get_data(G_OBJECT(guest), "subtitle");
    g_assert_false(geezer_caption_has_links(caption));
    g_assert_false(gtk_widget_get_can_target(GTK_WIDGET(caption)));
    calls = actions.calls;
    activate_caption(GTK_WIDGET(caption), "/artist/42");
    g_assert_cmpuint(actions.calls, ==, calls);
    g_assert_false(gtk_widget_get_visible(find_named(guest, "track-favourite-button")));
    g_assert_false(gtk_widget_get_visible(find_named(guest, "track-leading-slot")));
    g_assert_false(gtk_widget_get_can_target(find_named(guest, "track-play-button")));
    g_assert_false(gtk_widget_get_focusable(find_named(guest, "track-play-button")));
    g_signal_emit_by_name(list, "activate", 0u);
    g_assert_cmpuint(actions.calls, ==, calls);
    g_action_group_change_action_state(G_ACTION_GROUP(application), "select", g_variant_new_boolean(FALSE));
    guest = find_track_row(list, "Alpha with guests");
    assert_album_number(guest, 2);
    g_assert_true(gtk_widget_get_visible(find_named(guest, "track-leading-slot")));

    /* Joint billing must retain the song's actual performer, including an
     * artist already present in the album header. Missing rosters use the
     * canonical primary-artist fallback without an album-name suffix. */
    album.album_artist_mode = GEEZER_ALBUM_ARTISTS_ALL;
    album.n_album_artists = 2;
    entries[0].artists = credits + 1;
    entries[0].n_artists = 1;
    entries[0].subtitle = "First guest";
    entries[0].artist_path = "/artist/42";
    entries[0].track_number = 9; /* Fresh metadata may replace the old supplied 7. */
    entries[1].artists = NULL;
    entries[1].n_artists = 0;
    entries[1].artists_known = FALSE;
    entries[1].subtitle = "Fallback performer";
    entries[1].artist_path = "/artist/44";
    geezer_application_test_display_listing(application, &album, "/album/51");
    g_assert_cmpstr(gtk_label_get_text(heading), ==, "Artists");
    ordinary = find_track_row(list, "Zulu ordinary");
    guest = find_track_row(list, "Alpha with guests");
    assert_album_number(ordinary, 9);
    assert_album_number(guest, 2);
    g_assert_cmpstr(gtk_label_get_text(g_object_get_data(G_OBJECT(ordinary), "subtitle")), ==, "First guest");
    g_assert_cmpstr(gtk_label_get_text(g_object_get_data(G_OBJECT(guest), "subtitle")), ==, "Fallback performer");

    album.album_artist_mode = GEEZER_ALBUM_ARTISTS_NONE;
    album.n_album_artists = 1;
    album.length = 1;
    entries[0].artists = credits;
    entries[0].subtitle = "Album lead";
    entries[0].artist_path = "/artist/41";
    geezer_application_test_display_listing(application, &album, "/album/51");
    g_assert_false(gtk_widget_get_visible(find_named(GTK_WIDGET(window), "album-track-columns")));
    ordinary = find_track_row(list, "Zulu ordinary");
    g_assert_false(gtk_widget_get_visible(g_object_get_data(G_OBJECT(ordinary), "subtitle")));

    GeezerListing playlist = album;
    GtkWidget *previous_album_row = g_object_ref(ordinary);
    entries[0].art_uri = entries[1].art_uri = NULL;
    playlist.kind = GEEZER_ENTITY_PLAYLIST;
    playlist.play_path = "/playlist/61";
    playlist.length = 2;
    geezer_application_test_display_listing(application, &playlist, "/playlist/61");
    g_assert_false(gtk_list_view_get_show_separators(GTK_LIST_VIEW(list)));
    /* Also inspect a retained old widget: an unbound or recycled row must
     * not keep a number after the shared browser switches to a playlist. */
    GtkWidget *previous_number = find_named(previous_album_row, "album-track-number");
    g_assert_false(gtk_widget_get_visible(previous_number));
    g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(previous_number)), ==, "");
    g_object_unref(previous_album_row);
    guest = find_track_row(list, "Alpha with guests");
    caption = g_object_get_data(G_OBJECT(guest), "subtitle");
    g_assert_cmpstr(gtk_label_get_text(caption), ==, "Fallback performer · Album fixture");
    g_assert_true(gtk_widget_get_visible(find_named(guest, "track-artwork")));
    g_assert_true(GTK_IS_OVERLAY(gtk_widget_get_parent(find_named(guest, "track-favourite-button"))));
    GtkWidget *number = find_named(guest, "album-track-number");
    g_assert_false(gtk_widget_get_visible(number));
    g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(number)), ==, "");
    play = find_named(guest, "track-play-button");
    g_assert_true(gtk_widget_grab_focus(play));
    g_assert_cmpfloat(gtk_widget_get_opacity(play), ==, 1);
    g_signal_emit_by_name(play, "clicked");
    assert_listed_action(&actions, "/playlist/61", "/track/92", 1);
    activate_caption(GTK_WIDGET(caption), "/album/51");
    assert_string_action(&actions, "browse", "/album/51");
    geezer_application_test_display_listing(application, &album, "/album/51");
    g_assert_false(gtk_list_view_get_show_separators(GTK_LIST_VIEW(list)));
    assert_album_number(find_track_row(list, "Zulu ordinary"), 9);

    geezer_application_test_favourite_state(application, NULL, GEEZER_FAVOURITE_UNKNOWN,
        FALSE, FALSE, NULL);
    geezer_application_test_set_action_sink(application, NULL, NULL);
    geezer_application_test_display_listing(application, NULL, NULL);
    g_free(actions.name);
    g_clear_pointer(&actions.target, g_variant_unref);
}

static GtkWidget *find_disk_heading(GtkWidget *widget, const gchar *text)
{
    if (GTK_IS_LABEL(widget) && !g_strcmp0(gtk_widget_get_name(widget), "album-disk-heading") &&
        !g_strcmp0(gtk_label_get_text(GTK_LABEL(widget)), text)) return widget;
    for (GtkWidget *child = gtk_widget_get_first_child(widget); child; child = gtk_widget_get_next_sibling(child)) {
        GtkWidget *found = find_disk_heading(child, text);
        if (found) return found;
    }
    return NULL;
}

static void test_album_disk_widgets(GeezerApplication *application, GtkWindow *window)
{
    CatalogueActions actions = {0};
    geezer_application_test_set_action_sink(application, catalogue_action, &actions);
    geezer_application_test_reset_navigation(application);
    GeezerEntry entries[] = {
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/401", .play_path="/track/401",
         .title="Zulu", .track_number=11, .disk_number=1},
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/402", .play_path="/track/402",
         .title="Alpha", .track_number=12, .disk_number=1},
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/403", .play_path="/track/403",
         .title="Speak to Me", .track_number=1, .disk_number=2},
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/404", .play_path="/track/404",
         .title="Breathe", .track_number=2, .disk_number=2}
    };
    GeezerListing album = {.kind=GEEZER_ENTITY_ALBUM, .title="Multi-disk fixture",
        .play_path="/album/71", .playable=TRUE, .album_multiple_disks=TRUE,
        .entries=entries, .length=2, .has_more=TRUE};
    geezer_application_test_navigate(application, "/album/71");
    geezer_application_test_display_listing(application, &album, "/album/71");
    g_assert_false(gtk_widget_get_visible(find_named(GTK_WIDGET(window), "catalogue-heading-row")));
    GtkListView *list = GTK_LIST_VIEW(find_named(GTK_WIDGET(window), "browser-list"));
    GtkDropDown *sort = GTK_DROP_DOWN(find_named(GTK_WIDGET(window), "catalogue-sort"));
    g_assert_false(gtk_widget_is_visible(GTK_WIDGET(sort)));
    g_assert_false(gtk_widget_get_visible(find_named(GTK_WIDGET(window), "catalogue-sort-scope")));
    g_assert_nonnull(gtk_list_view_get_header_factory(list));
    GtkWidget *heading = find_disk_heading(GTK_WIDGET(list), "Disk 1");
    g_assert_nonnull(heading);
    g_assert_false(gtk_widget_get_can_target(heading));
    g_assert_false(gtk_widget_get_focusable(heading));
    g_assert_null(find_disk_heading(GTK_WIDGET(list), "Disk 2"));
    GtkSelectionModel *selection = gtk_list_view_get_model(list);
    g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(selection)), ==, 2);
    GObject *first = g_list_model_get_item(G_LIST_MODEL(selection), 0);
    gtk_single_selection_set_selected(GTK_SINGLE_SELECTION(selection), 1);

    album.length = G_N_ELEMENTS(entries);
    album.has_more = FALSE;
    geezer_application_test_append_listing(application, &album, "/album/71");
    g_assert_true(selection == gtk_list_view_get_model(list));
    g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(selection)), ==, 4);
    g_assert_cmpuint(gtk_single_selection_get_selected(GTK_SINGLE_SELECTION(selection)), ==, 1);
    GObject *same = g_list_model_get_item(G_LIST_MODEL(selection), 0);
    g_assert_true(same == first);
    g_object_unref(same);
    g_object_unref(first);
    heading = find_disk_heading(GTK_WIDGET(list), "Disk 2");
    g_assert_nonnull(heading);
    g_assert_false(gtk_widget_get_can_target(heading));
    assert_album_number(find_track_row(GTK_WIDGET(list), "Speak to Me"), 1);
    g_signal_emit_by_name(list, "activate", 2u);
    assert_listed_action(&actions, "/album/71", "/track/403", 2);
    g_action_group_activate_action(G_ACTION_GROUP(application), "select-all", NULL);
    selection = gtk_list_view_get_model(list);
    const guint selected[] = {0, 1, 2, 3};
    assert_selected_rows(selection, selected, G_N_ELEMENTS(selected));
    g_action_group_activate_action(G_ACTION_GROUP(application), "selection-append", NULL);
    const gchar *paths[] = {"/track/401", "/track/402", "/track/403", "/track/404"};
    assert_batch_action(&actions, "queue-append", paths, G_N_ELEMENTS(paths));
    g_action_group_change_action_state(G_ACTION_GROUP(application), "select", g_variant_new_boolean(FALSE));
    GeezerPageState *state = geezer_application_test_page_state(application);
    g_assert_cmpuint(state->catalogue_sort, ==, GEEZER_CATALOGUE_SORT_PROVIDER);
    geezer_page_state_free(state);

    GeezerListing search = {.entries=entries, .length=G_N_ELEMENTS(entries), .playable=TRUE,
        .play_path="/search/track?q=disks"};
    geezer_application_test_navigate(application, search.play_path);
    geezer_application_test_display_listing(application, &search, search.play_path);
    g_assert_null(gtk_list_view_get_header_factory(list));
    g_assert_false(gtk_list_view_get_show_separators(list));
    GObject *title_option = g_list_model_get_item(gtk_drop_down_get_model(sort), sort_option(sort, "A-Z"));
    g_assert_nonnull(title_option);
    choose_sort(sort, "A-Z");
    g_assert_true(gtk_drop_down_get_selected_item(sort) == title_option);
    g_object_unref(title_option);
    g_action_group_activate_action(G_ACTION_GROUP(application), "back", NULL);
    geezer_application_test_display_listing(application, &album, "/album/71");
    g_assert_false(gtk_widget_is_visible(GTK_WIDGET(sort)));
    g_signal_emit_by_name(list, "activate", 0u);
    assert_listed_action(&actions, "/album/71", "/track/401", 0);
    state = geezer_application_test_page_state(application);
    g_assert_cmpuint(state->catalogue_sort, ==, GEEZER_CATALOGUE_SORT_PROVIDER);
    geezer_page_state_free(state);

    entries[0].disk_number = entries[1].disk_number = 0;
    geezer_application_test_display_listing(application, &album, "/album/71");
    g_assert_null(find_disk_heading(GTK_WIDGET(list), "Disk 0"));
    g_assert_null(find_disk_heading(GTK_WIDGET(list), "Disk 1"));
    g_assert_nonnull(find_disk_heading(GTK_WIDGET(list), "Disk 2"));
    album.album_multiple_disks = FALSE;
    album.length = 2;
    geezer_application_test_display_listing(application, &album, "/album/71");
    g_assert_null(gtk_list_view_get_header_factory(list));
    g_assert_null(find_named(GTK_WIDGET(list), "album-disk-heading"));
    geezer_application_test_display_listing(application, NULL, NULL);
    geezer_application_test_reset_navigation(application);
    geezer_application_test_set_action_sink(application, NULL, NULL);
    g_free(actions.name);
    g_clear_pointer(&actions.target, g_variant_unref);
}

static void test_artist_sort_and_shortcuts(GeezerApplication *application, GtkWindow *window)
{
    CatalogueActions actions = {0};
    geezer_application_test_set_action_sink(application, catalogue_action, &actions);
    GeezerEntry tracks[] = {
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/301", .play_path="/track/301", .title="Zulu"},
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/302", .play_path="/track/302", .title="Alpha"}
    };
    GeezerEntry releases[] = {
        {.kind=GEEZER_ENTITY_ALBUM, .release_kind=GEEZER_RELEASE_ALBUM, .path="/album/301", .play_path="/album/301", .title="Zulu", .release_date="2021-01-01"},
        {.kind=GEEZER_ENTITY_ALBUM, .release_kind=GEEZER_RELEASE_SINGLE, .path="/album/304", .play_path="/album/304", .title="Aardvark", .release_date="2025-01-01"},
        {.kind=GEEZER_ENTITY_ALBUM, .release_kind=GEEZER_RELEASE_ALBUM, .path="/album/302", .play_path="/album/302", .title="Alpha", .release_date="2024-01-01"},
        {.kind=GEEZER_ENTITY_ALBUM, .release_kind=GEEZER_RELEASE_ALBUM, .path="/album/303", .play_path="/album/303", .title="Beta", .release_date="2020-01-01"}
    };
    GeezerListing artist = {.kind=GEEZER_ENTITY_ARTIST, .entries=tracks, .length=2, .playable=TRUE,
        .play_path="/artist/300/top", .releases=releases, .releases_length=G_N_ELEMENTS(releases), .releases_has_more=TRUE};
    geezer_application_test_navigate(application, "/artist/300");
    geezer_application_test_display_listing(application, &artist, "/artist/300");
    GtkDropDown *sort = GTK_DROP_DOWN(find_named(GTK_WIDGET(window), "catalogue-sort"));
    g_assert_cmpuint(gtk_drop_down_get_selected(sort), ==, sort_option(sort, "Most played"));
    GtkWidget *groups = artist_groups(window, 2);
    assert_card_path(assert_release_group(groups, 0, "Albums", 3), 0, "/album/301");
    assert_card_path(assert_release_group(groups, 1, "Singles", 1), 0, "/album/304");
    GtkListBox *top = GTK_LIST_BOX(find_named(GTK_WIDGET(window), "artist-top-tracks"));
    GtkWidget *play = find_named(GTK_WIDGET(gtk_list_box_get_row_at_index(top, 0)), "track-play-button");
    g_signal_emit_by_name(play, "clicked");
    assert_listed_action(&actions, "/artist/300", "/track/301", 0); /* Top-track rank is unchanged. */


    GeezerListing mixed = {.entries=tracks, .length=2, .search_all=TRUE, .play_path="/search/track?q=rank"};
    geezer_application_test_navigate(application, "/search/all?q=rank");
    geezer_application_test_display_listing(application, &mixed, "/search/all?q=rank");
    g_assert_false(gtk_widget_is_visible(GTK_WIDGET(sort))); /* The overview stays grouped/provider ordered. */
    GeezerListing list = {.entries=tracks, .length=2, .playable=TRUE, .play_path="/search/track?q=rank"};
    geezer_application_test_navigate(application, "/search/track?q=rank");
    geezer_application_test_display_listing(application, &list, "/search/track?q=rank");
    GtkWidget *view = find_named(GTK_WIDGET(window), "browser-list");
    g_assert_true(gtk_widget_grab_focus(view));
    g_assert_true(press_named_key(view, "catalogue-shortcuts", GDK_KEY_a, GDK_CONTROL_MASK));
    g_assert_true(selection_mode(application));
    const guint both[] = {0, 1};
    assert_selected_rows(assert_browser_models(window, "list"), both, G_N_ELEMENTS(both));
    g_assert_true(press_named_key(view, "catalogue-shortcuts", GDK_KEY_A, GDK_CONTROL_MASK | GDK_SHIFT_MASK));
    assert_selected_rows(assert_browser_models(window, "list"), NULL, 0);
    GtkEventController *exit_keys = named_controller(GTK_WIDGET(window), "selection-shortcuts", GTK_TYPE_EVENT_CONTROLLER_KEY);
    g_assert_cmpint(gtk_event_controller_get_propagation_phase(exit_keys), ==, GTK_PHASE_BUBBLE);
    g_object_unref(exit_keys);
    g_assert_true(press_named_key(GTK_WIDGET(window), "selection-shortcuts", GDK_KEY_Escape, 0));
    g_assert_false(selection_mode(application));
    GtkWidget *search = find_named(GTK_WIDGET(window), "search-entry");
    GtkWidget *append = find_named(GTK_WIDGET(window), "selection-append");
    GtkWidget *volume = find_widget(find_named(GTK_WIDGET(window), "player-bar"), GTK_TYPE_SCALE);
    GtkWidget *focus_targets[] = {append, volume};
    guint calls = actions.calls;
    for (guint i = 0; i < G_N_ELEMENTS(focus_targets); ++i) {
        g_action_group_activate_action(G_ACTION_GROUP(application), "select-all", NULL);
        g_assert_true(selection_mode(application));
        g_assert_true(gtk_widget_grab_focus(focus_targets[i]));
        g_assert_true(press_named_key(GTK_WIDGET(window), "selection-shortcuts", GDK_KEY_Escape, 0));
        g_assert_false(selection_mode(application));
        g_assert_cmpuint(actions.calls, ==, calls);
    }
    g_action_group_activate_action(G_ACTION_GROUP(application), "select-all", NULL);
    g_action_group_change_action_state(G_ACTION_GROUP(application), "queue", g_variant_new_boolean(TRUE));
    GtkWidget *queue_actions = find_named(GTK_WIDGET(window), "queue-actions");
    g_assert_true(gtk_widget_grab_focus(queue_actions));
    g_assert_true(press_named_key(GTK_WIDGET(window), "selection-shortcuts", GDK_KEY_Escape, 0));
    g_assert_false(selection_mode(application));

    /* Keep the row selection while a Queue menu owns focus. Its entries may
     * all be disabled in this empty-Queue fixture, so focus the popover itself
     * to exercise the same ancestor guard without invoking a Queue command. */
    g_action_group_activate_action(G_ACTION_GROUP(application), "select-all", NULL);
    GtkPopover *popover = gtk_menu_button_get_popover(GTK_MENU_BUTTON(queue_actions));
    g_assert_nonnull(popover);
    gboolean popover_focusable = gtk_widget_get_focusable(GTK_WIDGET(popover));
    gtk_widget_set_focusable(GTK_WIDGET(popover), TRUE);
    gtk_menu_button_popup(GTK_MENU_BUTTON(queue_actions));
    g_assert_true(gtk_widget_get_visible(GTK_WIDGET(popover)));
    g_assert_true(gtk_widget_grab_focus(GTK_WIDGET(popover)));
    g_assert_false(press_named_key(GTK_WIDGET(window), "selection-shortcuts", GDK_KEY_Escape, 0));
    g_assert_true(gtk_widget_get_visible(GTK_WIDGET(popover)));
    g_assert_true(selection_mode(application));
    assert_selected_rows(assert_browser_models(window, "list"), both, G_N_ELEMENTS(both));
    gtk_popover_popdown(popover);
    gtk_widget_set_focusable(GTK_WIDGET(popover), popover_focusable);
    g_assert_true(selection_mode(application));
    g_assert_true(gtk_widget_grab_focus(queue_actions));
    g_assert_true(press_named_key(GTK_WIDGET(window), "selection-shortcuts", GDK_KEY_Escape, 0));
    g_assert_false(selection_mode(application));
    g_action_group_change_action_state(G_ACTION_GROUP(application), "queue", g_variant_new_boolean(FALSE));

    const guint enter_keys[] = {GDK_KEY_Return, GDK_KEY_KP_Enter};
    for (guint i = 0; i < G_N_ELEMENTS(enter_keys); ++i) {
        g_action_group_activate_action(G_ACTION_GROUP(application), "select-all", NULL);
        g_assert_true(gtk_widget_grab_focus(view));
        g_assert_false(press_named_key(view, "catalogue-shortcuts", enter_keys[i], 0));
        g_assert_true(selection_mode(application));
        /* Removing the old mode-exit shortcut must not turn ordinary row
         * activation into playback while the user is choosing a batch. */
        g_signal_emit_by_name(view, "activate", 0u);
        g_assert_true(selection_mode(application));
        assert_selected_rows(assert_browser_models(window, "list"), both, G_N_ELEMENTS(both));
        g_assert_cmpuint(actions.calls, ==, calls);
    }
    g_assert_true(press_named_key(GTK_WIDGET(window), "selection-shortcuts", GDK_KEY_Escape, 0));
    g_assert_false(selection_mode(application));
    g_assert_true(gtk_widget_grab_focus(search));
    g_assert_false(press_named_key(GTK_WIDGET(window), "window-shortcuts", GDK_KEY_a, GDK_CONTROL_MASK));
    g_assert_cmpuint(actions.calls, ==, calls);
    g_assert_false(selection_mode(application));
    g_assert_false(gtk_widget_is_ancestor(search, view)); /* Catalogue Ctrl+A has no path through the editor. */

    /* Search first owns Escape; its native stop-search signal dismisses the
     * suggestions without clearing the query, category or selected batch.
     * A separate Escape after focus returns to browsing can leave selection. */
    g_action_group_activate_action(G_ACTION_GROUP(application), "select-all", NULL);
    g_assert_true(gtk_widget_grab_focus(search));
    GtkWidget *search_area = find_named(GTK_WIDGET(window), "search-area");
    GtkWidget *suggestions = find_named(GTK_WIDGET(window), "search-suggestions");
    GtkListBox *suggestion_list = GTK_LIST_BOX(find_named(GTK_WIDGET(window), "search-suggestion-list"));
    GtkToggleButton *tracks_filter = GTK_TOGGLE_BUTTON(find_named(GTK_WIDGET(window), "search-filter-tracks"));
    g_assert_cmpstr(gtk_editable_get_text(GTK_EDITABLE(search)), ==, "rank");
    g_assert_true(gtk_toggle_button_get_active(tracks_filter));
    geezer_application_test_display_suggestions(application, &list, "rank", GEEZER_SEARCH_TRACK, NULL);
    g_assert_true(gtk_widget_get_visible(suggestions));
    GtkEventController *search_keys = named_controller(search_area, "search-shortcuts", GTK_TYPE_EVENT_CONTROLLER_KEY);
    g_assert_cmpint(gtk_event_controller_get_propagation_phase(search_keys), ==, GTK_PHASE_BUBBLE);
    g_object_unref(search_keys);
    GtkEventController *search_navigation = named_controller(search_area, "search-navigation", GTK_TYPE_EVENT_CONTROLLER_KEY);
    g_assert_cmpint(gtk_event_controller_get_propagation_phase(search_navigation), ==, GTK_PHASE_CAPTURE);
    g_object_unref(search_navigation);
    g_assert_false(press_named_key(search_area, "search-navigation", GDK_KEY_Escape, 0));
    g_assert_false(press_named_key(search_area, "search-shortcuts", GDK_KEY_Escape, 0));
    g_assert_false(press_named_key(GTK_WIDGET(window), "selection-shortcuts", GDK_KEY_Escape, 0));
    g_assert_true(gtk_widget_get_visible(suggestions));
    g_assert_true(selection_mode(application));
    g_signal_emit_by_name(search, "stop-search");
    g_assert_false(gtk_widget_get_visible(suggestions));
    g_assert_cmpuint(widget_child_count(GTK_WIDGET(suggestion_list)), ==, 0);
    g_assert_cmpstr(gtk_editable_get_text(GTK_EDITABLE(search)), ==, "rank");
    g_assert_true(gtk_toggle_button_get_active(tracks_filter));
    g_assert_true(selection_mode(application));
    assert_selected_rows(assert_browser_models(window, "list"), both, G_N_ELEMENTS(both));
    GtkWidget *focus = gtk_root_get_focus(GTK_ROOT(window));
    g_assert_nonnull(focus);
    g_assert_true(focus == view || gtk_widget_is_ancestor(focus, view));
    g_assert_true(press_named_key(GTK_WIDGET(window), "selection-shortcuts", GDK_KEY_Escape, 0));
    g_assert_false(selection_mode(application));
    g_assert_cmpuint(actions.calls, ==, calls);

    /* A category control belongs to the search interaction even after the
     * suggestions close. Escape must return to browsing rather than become
     * stranded between the search entry and the window fallback. */
    g_action_group_activate_action(G_ACTION_GROUP(application), "select-all", NULL);
    g_assert_true(gtk_widget_grab_focus(GTK_WIDGET(tracks_filter)));
    g_assert_false(gtk_widget_get_visible(suggestions));
    g_assert_false(press_named_key(GTK_WIDGET(window), "selection-shortcuts", GDK_KEY_Escape, 0));
    g_assert_true(press_named_key(search_area, "search-shortcuts", GDK_KEY_Escape, 0));
    g_assert_false(gtk_widget_get_visible(suggestions));
    g_assert_cmpstr(gtk_editable_get_text(GTK_EDITABLE(search)), ==, "rank");
    g_assert_true(gtk_toggle_button_get_active(tracks_filter));
    g_assert_true(selection_mode(application));
    assert_selected_rows(assert_browser_models(window, "list"), both, G_N_ELEMENTS(both));
    focus = gtk_root_get_focus(GTK_ROOT(window));
    g_assert_nonnull(focus);
    g_assert_true(focus == view || gtk_widget_is_ancestor(focus, view));
    g_assert_true(press_named_key(GTK_WIDGET(window), "selection-shortcuts", GDK_KEY_Escape, 0));
    g_assert_false(selection_mode(application));
    g_assert_cmpuint(actions.calls, ==, calls);

    /* A suggestion row is outside the search entry. Its Escape bridge returns
     * to the entry and preserves selection; the next entry stop-search then
     * returns to the collection. Down must still reach the suggestion list. */
    g_action_group_activate_action(G_ACTION_GROUP(application), "select-all", NULL);
    g_assert_true(gtk_widget_grab_focus(search));
    geezer_application_test_display_suggestions(application, &list, "rank", GEEZER_SEARCH_TRACK, NULL);
    g_assert_true(press_named_key(search_area, "search-navigation", GDK_KEY_Down, 0));
    focus = gtk_root_get_focus(GTK_ROOT(window));
    g_assert_nonnull(focus);
    g_assert_true(gtk_widget_is_ancestor(focus, GTK_WIDGET(suggestion_list)));
    g_assert_true(press_named_key(search_area, "search-shortcuts", GDK_KEY_Escape, 0));
    g_assert_false(gtk_widget_get_visible(suggestions));
    g_assert_true(selection_mode(application));
    focus = gtk_root_get_focus(GTK_ROOT(window));
    g_assert_nonnull(focus);
    g_assert_true(focus == search || gtk_widget_is_ancestor(focus, search));
    assert_selected_rows(assert_browser_models(window, "list"), both, G_N_ELEMENTS(both));
    g_signal_emit_by_name(search, "stop-search");
    g_assert_true(selection_mode(application));
    g_assert_true(press_named_key(GTK_WIDGET(window), "selection-shortcuts", GDK_KEY_Escape, 0));
    g_assert_false(selection_mode(application));
    g_assert_cmpuint(actions.calls, ==, calls);

    /* Even a directly invoked window fallback must leave a modal dialog and
     * the selection underneath it alone. Native dialog dismissal is separate. */
    g_action_group_activate_action(G_ACTION_GROUP(application), "select-all", NULL);
    g_action_group_activate_action(G_ACTION_GROUP(application), "shortcuts", NULL);
    AdwDialog *dialog = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window));
    g_assert_nonnull(dialog);
    g_assert_cmpstr(adw_dialog_get_title(dialog), ==, "Keyboard Shortcuts");
    g_assert_nonnull(find_visible_label(GTK_WIDGET(dialog), "F10"));
    g_assert_null(find_visible_label(GTK_WIDGET(dialog), "Show or hide Lyrics"));
    g_assert_null(find_visible_label(GTK_WIDGET(dialog), "Ctrl+L"));
    g_assert_false(press_named_key(GTK_WIDGET(window), "selection-shortcuts", GDK_KEY_Escape, 0));
    g_assert_true(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) == dialog);
    g_assert_true(selection_mode(application));
    assert_selected_rows(assert_browser_models(window, "list"), both, G_N_ELEMENTS(both));
    adw_dialog_force_close(dialog);
    g_assert_true(selection_mode(application));
    g_action_group_change_action_state(G_ACTION_GROUP(application), "select", g_variant_new_boolean(FALSE));

    geezer_application_test_display_listing(application, NULL, NULL);
    geezer_application_test_reset_navigation(application);
    geezer_application_test_set_action_sink(application, NULL, NULL);
    g_free(actions.name);
    g_clear_pointer(&actions.target, g_variant_unref);
}

static void test_recents_widgets(GeezerApplication *application, GtkWindow *window)
{
    CatalogueActions actions = {0};
    geezer_application_test_set_action_sink(application, catalogue_action, &actions);
    GActionGroup *app = G_ACTION_GROUP(application);
    g_action_group_change_action_state(app, "select", g_variant_new_boolean(FALSE));
    GeezerListing library = {0};
    geezer_application_test_display_listing(application, &library, "/");
    geezer_application_test_reset_navigation(application);
    guint64 queue_revision = geezer_application_test_queue_revision(application);
    GtkWidget *refresh = find_named(GTK_WIDGET(window), "recents-refresh");
    g_assert_nonnull(refresh);
    g_assert_false(gtk_widget_get_visible(refresh));
    g_assert_false(g_action_group_get_action_enabled(app, "refresh-recents"));
    g_assert_cmpstr(gtk_actionable_get_action_name(GTK_ACTIONABLE(refresh)), ==, "app.refresh-recents");
    gtk_test_accessible_assert_property(refresh, GTK_ACCESSIBLE_PROPERTY_LABEL, "Refresh Recents");

    GtkListBox *sidebar = GTK_LIST_BOX(find_css_class(GTK_WIDGET(window), "navigation-sidebar"));
    g_assert_nonnull(sidebar);
    GtkListBoxRow *recents_row = NULL;
    for (GtkWidget *row = gtk_widget_get_first_child(GTK_WIDGET(sidebar)); row;
         row = gtk_widget_get_next_sibling(row)) {
        if (g_strcmp0(g_object_get_data(G_OBJECT(row), "path"), "/recents")) continue;
        g_assert_null(recents_row);
        recents_row = GTK_LIST_BOX_ROW(row);
    }
    g_assert_nonnull(recents_row);
    GtkLabel *sidebar_label = GTK_LABEL(find_widget(GTK_WIDGET(recents_row), GTK_TYPE_LABEL));
    g_assert_cmpstr(gtk_label_get_text(sidebar_label), ==, "Recents");
    GtkMenuButton *compact = GTK_MENU_BUTTON(find_named(GTK_WIDGET(window), "library-menu"));
    g_assert_nonnull(compact);
    GVariant *compact_target = find_menu_target(gtk_menu_button_get_menu_model(compact), "Recents", "app.browse");
    g_assert_nonnull(compact_target);
    g_assert_cmpstr(g_variant_get_string(compact_target, NULL), ==, "/recents");
    g_action_group_activate_action(app, "browse", compact_target);
    assert_string_action(&actions, "browse", "/recents");
    g_variant_unref(compact_target);

    GeezerEntry tracks[] = {
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/91", .play_path="/track/91",
         .title="Zulu recent", .subtitle="Gamma", .artist_path="/artist/77", .album_path="/album/88", .release_date="2021-01-01"},
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/92", .play_path="/track/92",
         .title="Beta recent", .subtitle="Beta", .artist_path="/artist/78", .album_path="/album/89", .release_date="2025-01-01"},
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/91", .play_path="/track/91",
         .title="Alpha duplicate", .subtitle="Gamma", .artist_path="/artist/77", .album_path="/album/88", .release_date="2021-01-01"}
    };
    GeezerListing recent = {.entries=tracks, .length=G_N_ELEMENTS(tracks), .playable=TRUE,
        .play_path="/recents", .title="Recents"};
    g_signal_emit_by_name(sidebar, "row-activated", recents_row);
    assert_ordered_page_action(&actions, "/recents", 0, 0, GEEZER_RELEASE_ORDER_RANK);
    geezer_application_test_display_listing(application, &recent, "/recents");
    g_assert_true(gtk_widget_get_visible(refresh));
    g_assert_true(gtk_widget_get_sensitive(refresh));
    g_assert_true(g_action_group_get_action_enabled(app, "refresh-recents"));
    GtkDropDown *sort = GTK_DROP_DOWN(find_named(GTK_WIDGET(window), "catalogue-sort"));
    g_assert_false(gtk_widget_get_visible(GTK_WIDGET(sort)));
    g_assert_cmpuint(g_list_model_get_n_items(gtk_drop_down_get_model(sort)), ==, 0);
    g_assert_false(gtk_widget_get_visible(find_named(GTK_WIDGET(window), "browser-more")));
    GtkLabel *notice = GTK_LABEL(find_named(GTK_WIDGET(window), "page-notice"));
    g_assert_true(gtk_widget_get_visible(GTK_WIDGET(notice)));
    g_assert_nonnull(strstr(gtk_label_get_text(notice), "Deezer listening history"));
    GtkListView *list = GTK_LIST_VIEW(find_named(GTK_WIDGET(window), "browser-list"));
    GtkSelectionModel *model = assert_browser_models(window, "list");
    g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(model)), ==, 3);
    /* The titles deliberately disagree with provider order. Both duplicate
     * occurrences must retain their original action source positions. */
    for (guint i = 0; i < G_N_ELEMENTS(tracks); ++i) {
        g_signal_emit_by_name(list, "activate", i);
        assert_listed_action(&actions, "/recents", tracks[i].path, i);
    }
    gtk_single_selection_set_selected(GTK_SINGLE_SELECTION(model), 2);
    GeezerPageState *saved = geezer_application_test_page_state(application);
    g_assert_cmpuint(saved->loaded_count, ==, 3);
    g_assert_cmpuint(saved->catalogue_sort, ==, GEEZER_CATALOGUE_SORT_PROVIDER);
    g_assert_cmpstr(saved->selected_path, ==, "/track/91");
    g_assert_cmpuint(saved->selected_occurrence, ==, 1);
    geezer_page_state_free(saved);

    GObject *previous_row = g_list_model_get_item(G_LIST_MODEL(model), 2);
    guint calls = actions.calls;
    g_signal_emit_by_name(refresh, "clicked");
    g_assert_cmpuint(actions.calls, ==, calls + 1);
    /* The view passes its saved count; the controller independently requests
     * the complete bounded100 snapshot, including after an empty result. */
    assert_ordered_page_action(&actions, "/recents", 3, 0, GEEZER_RELEASE_ORDER_RANK);
    g_assert_false(gtk_widget_get_sensitive(refresh));
    g_assert_false(g_action_group_get_action_enabled(app, "refresh-recents"));
    calls = actions.calls;
    g_action_group_activate_action(app, "refresh-recents", NULL);
    g_assert_cmpuint(actions.calls, ==, calls);
    g_signal_emit_by_name(sidebar, "row-activated", recents_row);
    g_assert_cmpuint(actions.calls, ==, calls);
    /* app.browse is intercepted by this fixture before navigation; exercise
     * its destination directly so the compact menu cannot restart this load. */
    geezer_application_test_navigate(application, "/recents");
    g_assert_cmpuint(actions.calls, ==, calls);
    g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(model)), ==, 3);
    geezer_application_test_fail_navigation(application);
    model = assert_browser_models(window, "list");
    GObject *retained_row = g_list_model_get_item(G_LIST_MODEL(model), 2);
    g_assert_true(retained_row == previous_row);
    g_object_unref(retained_row);
    g_object_unref(previous_row);
    g_assert_cmpuint(gtk_single_selection_get_selected(GTK_SINGLE_SELECTION(model)), ==, 2);
    g_assert_true(gtk_widget_get_visible(GTK_WIDGET(notice)));
    g_assert_cmpstr(gtk_label_get_text(notice), ==,
        "Could not refresh Recents. Showing the previously loaded history.");
    g_assert_true(gtk_widget_get_sensitive(refresh));
    g_assert_true(g_action_group_get_action_enabled(app, "refresh-recents"));
    g_action_group_activate_action(app, "refresh-recents", NULL);
    assert_ordered_page_action(&actions, "/recents", 3, 0, GEEZER_RELEASE_ORDER_RANK);
    geezer_application_test_display_listing(application, &recent, "/recents");
    g_assert_nonnull(strstr(gtk_label_get_text(notice), "Deezer listening history"));
    g_assert_null(strstr(gtk_label_get_text(notice), "Could not refresh"));

    g_action_group_change_action_state(app, "select", g_variant_new_boolean(TRUE));
    g_assert_true(selection_mode(application));
    g_assert_false(gtk_widget_get_sensitive(refresh));
    g_assert_false(g_action_group_get_action_enabled(app, "refresh-recents"));
    calls = actions.calls;
    g_action_group_activate_action(app, "refresh-recents", NULL);
    g_signal_emit_by_name(sidebar, "row-activated", recents_row);
    g_assert_cmpuint(actions.calls, ==, calls);
    g_assert_true(selection_mode(application));
    g_action_group_activate_action(app, "select-none", NULL);
    model = assert_browser_models(window, "list");
    g_assert_true(gtk_selection_model_select_item(model, 0, FALSE));
    g_assert_true(gtk_selection_model_select_item(model, 2, FALSE));
    g_action_group_activate_action(app, "selection-append", NULL);
    const gchar *duplicates[] = {"/track/91", "/track/91"};
    assert_batch_action(&actions, "queue-append", duplicates, G_N_ELEMENTS(duplicates));
    g_action_group_change_action_state(app, "select", g_variant_new_boolean(FALSE));
    g_assert_true(g_action_group_get_action_enabled(app, "refresh-recents"));

    GeezerListing album = {.kind=GEEZER_ENTITY_ALBUM, .entries=tracks, .length=1,
        .playable=TRUE, .play_path="/album/88", .title="Recent track album"};
    geezer_application_test_navigate(application, "/album/88");
    geezer_application_test_display_listing(application, &album, "/album/88");
    g_assert_false(gtk_widget_get_visible(refresh));
    g_assert_false(g_action_group_get_action_enabled(app, "refresh-recents"));
    g_action_group_activate_action(app, "back", NULL);
    assert_ordered_page_action(&actions, "/recents", 3, 0, GEEZER_RELEASE_ORDER_RANK);
    geezer_application_test_display_listing(application, &recent, "/recents");
    g_assert_true(g_action_group_get_action_enabled(app, "forward"));
    calls = actions.calls;
    g_signal_emit_by_name(sidebar, "row-activated", recents_row);
    g_assert_cmpuint(actions.calls, ==, calls + 1);
    assert_ordered_page_action(&actions, "/recents", 3, 0, GEEZER_RELEASE_ORDER_RANK);
    geezer_application_test_display_listing(application, &recent, "/recents");
    g_assert_true(g_action_group_get_action_enabled(app, "forward"));
    g_action_group_activate_action(app, "forward", NULL);
    assert_ordered_page_action(&actions, "/album/88", 1, 0, GEEZER_RELEASE_ORDER_RANK);
    geezer_application_test_display_listing(application, &album, "/album/88");
    g_action_group_activate_action(app, "back", NULL);
    assert_ordered_page_action(&actions, "/recents", 3, 0, GEEZER_RELEASE_ORDER_RANK);
    geezer_application_test_display_listing(application, &recent, "/recents");

    GeezerListing empty = {.playable=TRUE, .play_path="/recents", .title="Recents"};
    g_action_group_activate_action(app, "refresh-recents", NULL);
    assert_ordered_page_action(&actions, "/recents", 3, 0, GEEZER_RELEASE_ORDER_RANK);
    geezer_application_test_display_listing(application, &empty, "/recents");
    assert_browser_models(window, "empty");
    AdwStatusPage *status = ADW_STATUS_PAGE(find_named(GTK_WIDGET(window), "browser-empty"));
    g_assert_cmpstr(adw_status_page_get_title(status), ==, "No recent tracks");
    g_assert_nonnull(strstr(adw_status_page_get_description(status), "Deezer listening history"));
    g_assert_false(gtk_widget_get_visible(adw_status_page_get_child(status)));
    g_assert_true(gtk_widget_get_visible(refresh));
    g_assert_true(gtk_widget_get_sensitive(refresh));
    g_assert_true(g_action_group_get_action_enabled(app, "refresh-recents"));
    g_action_group_activate_action(app, "refresh-recents", NULL);
    assert_ordered_page_action(&actions, "/recents", 0, 0, GEEZER_RELEASE_ORDER_RANK);
    geezer_application_test_display_listing(application, &empty, "/recents");
    g_assert_cmpuint(geezer_application_test_queue_revision(application), ==, queue_revision);

    geezer_application_test_display_listing(application, NULL, NULL);
    geezer_application_test_reset_navigation(application);
    g_assert_false(gtk_widget_get_visible(refresh));
    g_assert_false(g_action_group_get_action_enabled(app, "refresh-recents"));
    geezer_application_test_set_action_sink(application, NULL, NULL);
    g_free(actions.name);
    g_clear_pointer(&actions.target, g_variant_unref);
}

static void assert_favourite_action(CatalogueActions *actions, const gchar *path, gboolean desired)
{
    g_assert_cmpstr(actions->name, ==, "favourite");
    g_assert_true(g_variant_is_of_type(actions->target, G_VARIANT_TYPE("(sb)")));
    const gchar *actual_path;
    gboolean actual_desired;
    g_variant_get(actions->target, "(&sb)", &actual_path, &actual_desired);
    g_assert_cmpstr(actual_path, ==, path);
    g_assert_cmpint(actual_desired, ==, desired);
}

static void assert_album_card(GtkWidget *card, const GeezerEntry *entry, CatalogueActions *actions)
{
    g_assert_nonnull(card);
    GtkLabel *title = g_object_get_data(G_OBJECT(card), "title");
    GtkLabel *artist = GTK_LABEL(find_named(card, "card-metadata"));
    GtkLabel *date = g_object_get_data(G_OBJECT(card), "detail");
    g_assert_true(gtk_widget_is_visible(GTK_WIDGET(title)));
    g_assert_cmpstr(gtk_label_get_text(title), ==, entry->title);
    g_assert_cmpint(gtk_widget_is_visible(GTK_WIDGET(artist)), ==, entry->subtitle != NULL);
    g_assert_cmpstr(gtk_label_get_text(artist), ==, entry->subtitle ? entry->subtitle : "");
    g_assert_cmpint(gtk_widget_is_visible(GTK_WIDGET(date)), ==, entry->detail != NULL);
    g_assert_cmpstr(gtk_label_get_text(date), ==, entry->detail ? entry->detail : "");
    g_assert_cmpint(geezer_caption_has_links(artist), ==, entry->artist_path != NULL);
    if (entry->artist_path) {
        g_autofree gchar *href = g_strdup_printf("href=\"https://www.deezer.com%s\"", entry->artist_path);
        g_assert_nonnull(strstr(gtk_label_get_label(artist), href));
        activate_caption(GTK_WIDGET(artist), entry->artist_path);
        assert_string_action(actions, "browse", entry->artist_path);
    }
    g_signal_emit_by_name(gtk_widget_get_parent(GTK_WIDGET(title)), "clicked");
    assert_string_action(actions, "browse", entry->path);
    g_signal_emit_by_name(find_named(card, "card-play-button"), "clicked");
    assert_string_action(actions, "play-path", entry->play_path);
    g_signal_emit_by_name(find_named(card, "card-open-button"), "clicked");
    assert_string_action(actions, "browse", entry->path);
}

static void test_home_and_profile_widgets(GeezerApplication *application, GtkWindow *window)
{
    CatalogueActions actions = {0};
    geezer_application_test_set_action_sink(application, catalogue_action, &actions);
    GeezerEntry recent[9];
    gchar paths[G_N_ELEMENTS(recent)][32];
    for (guint i = 0; i < G_N_ELEMENTS(recent); ++i) {
        g_snprintf(paths[i], sizeof paths[i], "/album/%u", 901 + i);
        recent[i] = (GeezerEntry){.kind=GEEZER_ENTITY_ALBUM, .path=paths[i], .play_path=paths[i],
            .title="Home recent album"};
    }
    recent[0].title = "Rich recent album";
    recent[0].subtitle = "Fixture Artist";
    recent[0].artist_path = "/artist/41";
    recent[0].detail = "17/02/2025";
    recent[0].release_date = "2025-02-17";
    GeezerListing home = {.entries=recent, .length=G_N_ELEMENTS(recent), .title="Home"};
    geezer_application_test_display_listing(application, &home, "/");
    assert_browser_models(window, "home");
    GtkStack *stack = GTK_STACK(find_named(GTK_WIDGET(window), "browser-stack"));
    g_assert_cmpstr(gtk_stack_get_visible_child_name(stack), ==, "home");
    GtkScrolledWindow *home_scroll = GTK_SCROLLED_WINDOW(gtk_stack_get_visible_child(stack));
    g_assert_false(gtk_scrolled_window_get_overlay_scrolling(home_scroll));
    GtkWidget *link = find_named(GTK_WIDGET(window), "home-recents-link");
    g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(link)), ==, "View listening history");
    GtkLabel *heading = GTK_LABEL(gtk_widget_get_first_child(gtk_widget_get_parent(link)));
    g_assert_cmpstr(gtk_label_get_text(heading), ==, "Jump Back In");
    GtkWidget *rows = find_named(GTK_WIDGET(window), "home-recent-albums");
    g_assert_true(GTK_IS_FLOW_BOX(rows));
    g_assert_cmpuint(widget_child_count(rows), ==, 8);
    for (guint i = 0; i < 8; ++i) assert_card_path(GTK_FLOW_BOX(rows), i, paths[i]);
    /* A surviving row wrapper must lose the card's focus observer when the
     * card is detached, then receive it exactly once when reused. */
    GtkWidget *wrapper = gtk_widget_get_first_child(rows);
    GtkWidget *card = gtk_flow_box_child_get_child(GTK_FLOW_BOX_CHILD(wrapper));
    g_object_ref(card);
    GtkEventController *focus = g_object_get_data(G_OBJECT(card), "card-focus");
    g_assert_true(GTK_IS_EVENT_CONTROLLER_FOCUS(focus));
    g_assert_true(gtk_event_controller_get_widget(focus) == wrapper);
    GListModel *controllers = gtk_widget_observe_controllers(wrapper);
    guint controller_count = g_list_model_get_n_items(controllers);
    g_assert_cmpuint(controller_count, >, 0);
    for (guint i = 0; i < 3; ++i) {
        gtk_flow_box_child_set_child(GTK_FLOW_BOX_CHILD(wrapper), NULL);
        g_assert_null(gtk_event_controller_get_widget(focus));
        g_assert_cmpuint(g_list_model_get_n_items(controllers), ==, controller_count - 1);
        gtk_flow_box_child_set_child(GTK_FLOW_BOX_CHILD(wrapper), card);
        g_assert_true(gtk_event_controller_get_widget(focus) == wrapper);
        g_assert_cmpuint(g_list_model_get_n_items(controllers), ==, controller_count);
    }
    g_object_unref(controllers);
    g_object_unref(card);
    g_assert_false(gtk_widget_is_visible(find_named(GTK_WIDGET(window), "catalogue-sort")));
    g_assert_false(g_action_group_get_action_enabled(G_ACTION_GROUP(application), "select"));
    guint64 revision = geezer_application_test_queue_revision(application);
    assert_album_card(assert_card_path(GTK_FLOW_BOX(rows), 1, paths[1]), &recent[1], &actions);
    assert_album_card(card, &recent[0], &actions);
    g_signal_emit_by_name(rows, "child-activated", gtk_flow_box_get_child_at_index(GTK_FLOW_BOX(rows), 1));
    assert_string_action(&actions, "browse", "/album/902");
    const gchar *controls[] = {"home-recents-link", "home-flow-play", "home-genres-link", "home-radios-link", "home-refresh"};
    const gchar *targets[] = {"/recents", "/flow", "/genre", "/radio", "/"};
    for (guint i = 0; i < G_N_ELEMENTS(controls); ++i) {
        GtkWidget *button = find_named(GTK_WIDGET(window), controls[i]);
        g_assert_nonnull(button);
        g_signal_emit_by_name(button, "clicked");
        assert_string_action(&actions, i == 1 ? "play-path" : "browse", targets[i]);
    }

    GeezerListing albums = {.length=1, .title="My albums"};
    GtkWidget *grid = find_named(GTK_WIDGET(window), "browser-grid");
    for (guint i = 0; i < 2; ++i) {
        albums.entries = &recent[i];
        geezer_application_test_display_listing(application, &albums, "/albums");
        assert_browser_models(window, "grid");
        assert_album_card(find_css_class(grid, "cover-card"), &recent[i], &actions);
    }

    /* Home owns only its current preview. Replacing it must release both the
     * outgoing rows and their images, even over repeated route changes. */
    static const guint8 pixels[16] = {255,255,255,255, 255,255,255,255,
                                    255,255,255,255, 255,255,255,255};
    for (guint i = 0; i < 12; ++i) {
        geezer_application_test_display_listing(application, &home, "/");
        assert_browser_models(window, "home");
        rows = find_named(GTK_WIDGET(window), "home-recent-albums");
        GtkWidget *row = gtk_widget_get_first_child(rows);
        GtkPicture *picture = GTK_PICTURE(find_widget(row, GTK_TYPE_PICTURE));
        g_assert_nonnull(picture);
        GWeakRef row_weak, texture_weak;
        g_weak_ref_init(&row_weak, row);
        GBytes *bytes = g_bytes_new_static(pixels, sizeof pixels);
        GdkTexture *texture = gdk_memory_texture_new(2, 2, GDK_MEMORY_R8G8B8A8, bytes, 8);
        g_bytes_unref(bytes);
        g_weak_ref_init(&texture_weak, texture);
        gtk_picture_set_paintable(picture, GDK_PAINTABLE(texture));
        g_object_unref(texture);
        geezer_application_test_display_listing(application, &albums, "/albums");
        assert_browser_models(window, "grid");
        g_assert_null(g_weak_ref_get(&row_weak));
        g_assert_null(g_weak_ref_get(&texture_weak));
        g_weak_ref_clear(&row_weak);
        g_weak_ref_clear(&texture_weak);
    }
    GeezerListing empty = {.title="Home", .notice="Listening history is unavailable."};
    geezer_application_test_display_listing(application, &empty, "/");
    assert_browser_models(window, "home");
    g_assert_true(gtk_widget_is_visible(find_named(GTK_WIDGET(window), "page-notice")));
    g_assert_nonnull(find_named(GTK_WIDGET(window), "home-flow-play"));
    g_assert_null(find_named(GTK_WIDGET(window), "home-recent-albums"));
    g_assert_nonnull(find_named(GTK_WIDGET(window), "home-recents-empty"));
    g_assert_cmpuint(geezer_application_test_queue_revision(application), ==, revision);

    GtkWidget *account = find_named(GTK_WIDGET(window), "account-button");
    AdwAvatar *avatar = ADW_AVATAR(find_named(GTK_WIDGET(window), "account-avatar"));
    GtkLabel *name = GTK_LABEL(find_named(GTK_WIDGET(window), "account-name"));
    g_assert_nonnull(account); g_assert_nonnull(avatar); g_assert_nonnull(name);
    g_assert_cmpstr(gtk_actionable_get_action_name(GTK_ACTIONABLE(account)), ==, "app.account");
    GtkWidget *search_area = find_named(GTK_WIDGET(window), "search-area");
    g_assert_nonnull(search_area);
    g_assert_false(gtk_widget_is_ancestor(account, search_area));
    geezer_application_test_profile(application, "A listener with a deliberately long display name", NULL);
    g_assert_cmpstr(gtk_label_get_text(name), ==, "A listener with a deliberately long display name");
    g_assert_cmpstr(adw_avatar_get_text(avatar), ==, gtk_label_get_text(name));
    g_assert_null(adw_avatar_get_custom_image(avatar));
    GBytes *bytes = g_bytes_new_static(pixels, sizeof pixels);
    GdkTexture *texture = gdk_memory_texture_new(2, 2, GDK_MEMORY_R8G8B8A8, bytes, 8);
    g_bytes_unref(bytes);
    GWeakRef old_avatar;
    g_weak_ref_init(&old_avatar, texture);
    adw_avatar_set_custom_image(avatar, GDK_PAINTABLE(texture));
    g_object_unref(texture);
    geezer_application_test_profile(application, "Another listener", NULL);
    g_assert_cmpstr(gtk_label_get_text(name), ==, "Another listener");
    g_assert_null(adw_avatar_get_custom_image(avatar));
    g_assert_null(g_weak_ref_get(&old_avatar));
    g_weak_ref_clear(&old_avatar);
    geezer_application_test_profile(application, NULL, NULL);
    g_assert_cmpstr(gtk_label_get_text(name), !=, "Another listener");
    geezer_application_test_display_listing(application, NULL, NULL);
    geezer_application_test_reset_navigation(application);
    geezer_application_test_set_action_sink(application, NULL, NULL);
    g_free(actions.name);
    g_clear_pointer(&actions.target, g_variant_unref);
}

static void assert_favourite_overlay(GtkWidget *button)
{
    g_assert_nonnull(button);
    GtkWidget *overlay = gtk_widget_get_parent(button);
    g_assert_true(GTK_IS_OVERLAY(overlay));
    GtkWidget *artwork = gtk_overlay_get_child(GTK_OVERLAY(overlay));
    g_assert_nonnull(find_css_class(artwork, "cover-art"));
    g_assert_false(gtk_widget_is_ancestor(button, artwork));
    g_assert_cmpint(gtk_widget_get_halign(button), ==, GTK_ALIGN_START);
    g_assert_cmpint(gtk_widget_get_valign(button), ==, GTK_ALIGN_END);
    g_assert_true(gtk_widget_has_css_class(button, "osd"));
    g_assert_true(gtk_widget_has_css_class(button, "circular"));
    g_assert_false(gtk_widget_has_css_class(button, "flat"));
    g_assert_false(gtk_overlay_get_measure_overlay(GTK_OVERLAY(overlay), button));
    g_assert_false(gtk_overlay_get_clip_overlay(GTK_OVERLAY(overlay), button));
    g_assert_null(find_widget(button, GTK_TYPE_LABEL)); /* No separate “In Favourites” label. */
}

static GtkImage *favourite_image(GtkWidget *button)
{
    GtkWidget *child = gtk_button_get_child(GTK_BUTTON(button));
    g_assert_true(GTK_IS_IMAGE(child));
    return GTK_IMAGE(child);
}

static void test_favourite_widgets(GeezerApplication *application, GtkWindow *window)
{
    CatalogueActions actions = {0};
    geezer_application_test_set_action_sink(application, catalogue_action, &actions);
    GeezerEntry entries[] = {
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/91", .play_path="/track/91", .title="Favourite track"},
        {.kind=GEEZER_ENTITY_ALBUM, .path="/album/51", .play_path="/album/51", .title="Favourite album"},
        {.kind=GEEZER_ENTITY_ARTIST, .path="/artist/41", .play_path="/artist/41/top", .title="Favourite artist"},
        {.kind=GEEZER_ENTITY_PLAYLIST, .path="/playlist/61", .play_path="/playlist/61", .title="Unchanged playlist"}
    };
    GeezerListing mixed = {.entries=entries, .length=G_N_ELEMENTS(entries), .search_all=TRUE,
        .title="Search results", .play_path="/search/track?q=favourites"};
    geezer_application_test_display_listing(application, &mixed, "/search/all?q=favourites");
    GtkWidget *overview = find_named(GTK_WIDGET(window), "search-overview");
    GtkWidget *track = find_named(find_named(overview, "search-section-tracks"), "track-favourite-button");
    GtkWidget *album = find_named(find_named(overview, "search-section-albums"), "card-favourite-button");
    GtkWidget *artist = find_named(find_named(overview, "search-section-artists"), "card-favourite-button");
    GtkWidget *playlist = find_named(find_named(overview, "search-section-playlists"), "card-favourite-button");
    g_assert_nonnull(track); g_assert_nonnull(album); g_assert_nonnull(artist); g_assert_nonnull(playlist);
    assert_favourite_overlay(track);
    assert_favourite_overlay(album);
    assert_favourite_overlay(artist);
    GtkWidget *player_favourite = find_named(GTK_WIDGET(window), "player-favourite-button");
    GtkWidget *player_artwork = find_named(GTK_WIDGET(window), "player-artwork");
    assert_favourite_overlay(player_favourite);
    g_assert_true(gtk_widget_get_parent(player_favourite) == player_artwork);
    g_assert_true(g_object_get_data(G_OBJECT(player_favourite), "card") == player_artwork);
    g_assert_true(g_object_get_data(G_OBJECT(player_artwork), "favourite") == player_favourite);
    GtkEventControllerMotion *player_motion = g_object_get_data(G_OBJECT(player_artwork), "card-motion");
    g_assert_true(GTK_IS_EVENT_CONTROLLER_MOTION(player_motion));
    g_assert_true(gtk_widget_get_visible(track));
    g_assert_false(gtk_widget_get_sensitive(track));
    g_assert_null(gtk_actionable_get_action_name(GTK_ACTIONABLE(track)));
    g_assert_cmpstr(gtk_image_get_icon_name(favourite_image(track)), ==, "dialog-question-symbolic");
    g_assert_false(gtk_widget_get_visible(playlist));
    guint64 queue_revision = geezer_application_test_queue_revision(application);

    GtkIconTheme *theme = gtk_icon_theme_get_for_display(gtk_widget_get_display(GTK_WIDGET(window)));
    g_assert_true(gtk_icon_theme_has_icon(theme, "geezer-heart-outline-symbolic"));
    g_assert_true(gtk_icon_theme_has_icon(theme, "geezer-heart-filled-symbolic"));
    GtkWidget *track_row = find_css_class(find_named(overview, "search-section-tracks"), "track-row");
    GtkWidget *track_play = find_named(track_row, "track-play-button");
    GtkWidget *search = find_named(GTK_WIDGET(window), "search-entry");
    GtkEventControllerMotion *motion = g_object_get_data(G_OBJECT(track_row), "card-motion");
    g_assert_true(gtk_widget_grab_focus(search));
    if (!gtk_event_controller_motion_contains_pointer(motion)) {
        g_assert_true(gtk_widget_get_visible(track_play));
        g_assert_cmpfloat(gtk_widget_get_opacity(track_play), ==, 0);
        g_assert_false(gtk_widget_get_can_target(track_play));
    }
    g_assert_true(gtk_widget_get_focusable(track_play));
    /* Keyboard focus must reveal the same actions as hover, without making
     * invisible pointer targets steal an ordinary click on the artwork. */
    g_assert_true(gtk_widget_grab_focus(track_play));
    g_assert_true(gtk_widget_get_mapped(track_play));
    g_assert_cmpfloat(gtk_widget_get_opacity(track_play), ==, 1);
    g_assert_true(gtk_widget_get_can_target(track_play));
    g_assert_true(gtk_widget_grab_focus(search));
    if (!gtk_event_controller_motion_contains_pointer(motion))
        g_assert_cmpfloat(gtk_widget_get_opacity(track_play), ==, 0);

    /* Bind a view-only player identity, without starting a network stream. */
    g_object_set_data_full(G_OBJECT(player_favourite), "favourite-path", g_strdup("/track/91"), g_free);
    g_object_set_data_full(G_OBJECT(player_favourite), "favourite-title", g_strdup("Favourite track"), g_free);
    geezer_application_test_favourite_state(application, "/track/91", GEEZER_FAVOURITE_NO, FALSE, FALSE, NULL);
    g_assert_true(gtk_widget_get_visible(player_favourite));
    gboolean player_hovered = gtk_event_controller_motion_contains_pointer(player_motion);
    g_assert_cmpfloat(gtk_widget_get_opacity(player_favourite), ==, player_hovered ? 1 : 0);
    g_assert_cmpint(gtk_widget_get_can_target(player_favourite), ==, player_hovered);
    const gchar *expected[] = {"app.previous", "app.play-pause", "app.next", "app.lyrics", "app.queue"};
    guint n_found = 0;
    for (GtkWidget *control = gtk_widget_get_first_child(gtk_widget_get_parent(player_artwork)); control;
         control = gtk_widget_get_next_sibling(control)) {
        const gchar *name = GTK_IS_ACTIONABLE(control) ? gtk_actionable_get_action_name(GTK_ACTIONABLE(control)) : NULL;
        if (!name) continue;
        g_assert_cmpuint(n_found, <, G_N_ELEMENTS(expected));
        g_assert_cmpstr(name, ==, expected[n_found]);
        ++n_found;
        g_assert_cmpint(gtk_widget_is_visible(control), ==, strcmp(name, "app.lyrics") != 0);
        g_assert_cmpfloat(gtk_widget_get_opacity(control), ==, 1);
        g_assert_true(gtk_widget_get_can_target(control));
    }
    g_assert_cmpuint(n_found, ==, G_N_ELEMENTS(expected));
    g_assert_true(gtk_widget_grab_focus(player_favourite));
    g_assert_cmpfloat(gtk_widget_get_opacity(player_favourite), ==, 1);
    g_assert_true(gtk_widget_get_can_target(player_favourite));
    g_signal_emit_by_name(player_favourite, "clicked");
    assert_favourite_action(&actions, "/track/91", TRUE);
    g_assert_true(gtk_widget_grab_focus(search));
    g_assert_true(gtk_widget_get_sensitive(track));
    gtk_test_accessible_assert_property(track, GTK_ACCESSIBLE_PROPERTY_LABEL, "Add Favourite track to Favourites");
    guint calls = actions.calls;
    g_signal_emit_by_name(track, "clicked");
    g_assert_cmpuint(actions.calls, ==, calls + 1);
    assert_favourite_action(&actions, "/track/91", TRUE);
    /* Dispatch alone cannot show a confirmed filled heart. */
    g_assert_cmpstr(gtk_image_get_icon_name(favourite_image(track)), ==, "geezer-heart-outline-symbolic");
    geezer_application_test_favourite_state(application, "/track/91", GEEZER_FAVOURITE_NO, TRUE, FALSE, NULL);
    g_assert_false(gtk_widget_get_sensitive(track));
    g_assert_true(ADW_IS_SPINNER_PAINTABLE(gtk_image_get_paintable(favourite_image(track))));
    g_assert_cmpfloat(gtk_widget_get_opacity(track), ==, 1); /* Progress remains visible without hover. */
    g_assert_cmpfloat(gtk_widget_get_opacity(player_favourite), ==, 1);
    g_assert_true(gtk_widget_get_can_target(player_favourite));
    g_assert_true(ADW_IS_SPINNER_PAINTABLE(gtk_image_get_paintable(favourite_image(player_favourite))));
    gtk_test_accessible_assert_state(track, GTK_ACCESSIBLE_STATE_BUSY, TRUE);
    calls = actions.calls;
    g_action_group_activate_action(G_ACTION_GROUP(application), "favourite", g_variant_new("(sb)", "/track/91", TRUE));
    g_assert_cmpuint(actions.calls, ==, calls);
    geezer_application_test_favourite_state(application, "/track/91", GEEZER_FAVOURITE_YES, FALSE, FALSE, NULL);
    g_assert_cmpstr(gtk_image_get_icon_name(favourite_image(track)), ==, "geezer-heart-filled-symbolic");
    gtk_test_accessible_assert_state(track, GTK_ACCESSIBLE_STATE_BUSY, FALSE);
    if (!gtk_event_controller_motion_contains_pointer(player_motion))
        g_assert_cmpfloat(gtk_widget_get_opacity(player_favourite), ==, 0);
    g_signal_emit_by_name(track, "clicked");
    assert_favourite_action(&actions, "/track/91", FALSE);
    g_object_set_data_full(G_OBJECT(player_favourite), "favourite-path", NULL, NULL);
    g_object_set_data_full(G_OBJECT(player_favourite), "favourite-title", NULL, NULL);
    geezer_application_test_favourite_state(application, "/track/91", GEEZER_FAVOURITE_UNKNOWN,
        FALSE, FALSE, "Could not verify Favourites");
    g_assert_false(gtk_widget_get_visible(player_favourite));
    g_assert_false(gtk_widget_get_sensitive(track));
    g_assert_nonnull(strstr(gtk_widget_get_tooltip_text(track), "Refresh Library"));
    g_assert_cmpstr(gtk_image_get_icon_name(favourite_image(track)), ==, "dialog-question-symbolic");

    geezer_application_test_favourite_state(application, "/album/51", GEEZER_FAVOURITE_NO, FALSE, FALSE, NULL);
    GtkWidget *album_open = find_named(find_named(overview, "search-section-albums"), "card-open-button");
    g_assert_false(gtk_widget_is_ancestor(album, album_open)); /* Sibling overlay, not a nested Open action. */
    g_signal_emit_by_name(album, "clicked");
    assert_favourite_action(&actions, "/album/51", TRUE);
    geezer_application_test_favourite_state(application, "/artist/41", GEEZER_FAVOURITE_YES, FALSE, FALSE, NULL);
    g_signal_emit_by_name(artist, "clicked");
    assert_favourite_action(&actions, "/artist/41", FALSE);
    g_assert_cmpuint(geezer_application_test_queue_revision(application), ==, queue_revision);

    GeezerListing detail = {.kind=GEEZER_ENTITY_ALBUM, .title="First album", .play_path="/album/51"};
    geezer_application_test_favourite_state(application, "/album/51", GEEZER_FAVOURITE_NO, FALSE, FALSE, NULL);
    geezer_application_test_display_listing(application, &detail, "/album/51");
    GtkWidget *header = find_named(GTK_WIDGET(window), "detail-favourite-button");
    assert_favourite_overlay(header);
    g_assert_true(gtk_widget_get_visible(header));
    GtkWidget *detail_artwork = find_named(GTK_WIDGET(window), "detail-artwork");
    GtkWidget *detail_play = find_named(GTK_WIDGET(window), "detail-play-button");
    g_assert_true(gtk_widget_get_parent(header) == detail_artwork);
    g_assert_true(gtk_widget_get_parent(detail_play) == detail_artwork);
    g_assert_true(g_object_get_data(G_OBJECT(header), "card") == detail_artwork);
    g_assert_true(g_object_get_data(G_OBJECT(detail_artwork), "play") == detail_play);
    g_assert_cmpint(gtk_widget_get_halign(detail_play), ==, GTK_ALIGN_END);
    g_assert_cmpint(gtk_widget_get_valign(detail_play), ==, GTK_ALIGN_END);
    g_assert_true(gtk_widget_has_css_class(detail_play, "circular"));
    g_assert_true(gtk_widget_has_css_class(detail_play, "suggested-action"));
    motion = g_object_get_data(G_OBJECT(detail_artwork), "card-motion");
    g_assert_true(GTK_IS_EVENT_CONTROLLER_MOTION(motion));
    g_assert_true(gtk_widget_grab_focus(search));
    if (!gtk_event_controller_motion_contains_pointer(motion)) {
        g_assert_cmpfloat(gtk_widget_get_opacity(header), ==, 0);
        g_assert_cmpfloat(gtk_widget_get_opacity(detail_play), ==, 0);
        g_assert_false(gtk_widget_get_can_target(header));
        g_assert_false(gtk_widget_get_can_target(detail_play));
    }
    g_assert_true(gtk_widget_grab_focus(detail_play));
    g_assert_cmpfloat(gtk_widget_get_opacity(header), ==, 1);
    g_assert_cmpfloat(gtk_widget_get_opacity(detail_play), ==, 1);
    g_assert_true(gtk_widget_get_can_target(header));
    g_assert_true(gtk_widget_get_can_target(detail_play));
    g_signal_emit_by_name(detail_play, "clicked");
    assert_string_action(&actions, "play-path", "/album/51");
    g_signal_emit_by_name(header, "clicked");
    assert_favourite_action(&actions, "/album/51", TRUE);
    g_assert_true(gtk_widget_grab_focus(search));
    geezer_application_test_favourite_state(application, "/album/51", GEEZER_FAVOURITE_NO, TRUE, FALSE, NULL);
    g_assert_cmpfloat(gtk_widget_get_opacity(header), ==, 1);
    g_assert_cmpfloat(gtk_widget_get_opacity(detail_play), ==, 1);
    g_assert_true(ADW_IS_SPINNER_PAINTABLE(gtk_image_get_paintable(favourite_image(header))));
    /* The same header is rebound; its target must follow its new identity. */
    detail.title = "Second album";
    detail.play_path = "/album/52";
    geezer_application_test_favourite_state(application, "/album/52", GEEZER_FAVOURITE_NO, FALSE, FALSE, NULL);
    geezer_application_test_display_listing(application, &detail, "/album/00052");
    g_assert_true(header == find_named(GTK_WIDGET(window), "detail-favourite-button"));
    g_assert_cmpstr(gtk_image_get_icon_name(favourite_image(header)), ==, "geezer-heart-outline-symbolic");
    g_signal_emit_by_name(header, "clicked");
    assert_favourite_action(&actions, "/album/52", TRUE);
    detail.kind = GEEZER_ENTITY_ARTIST;
    detail.title = "Favourite artist";
    detail.play_path = "/artist/41/top";
    geezer_application_test_favourite_state(application, "/artist/41", GEEZER_FAVOURITE_YES, FALSE, FALSE, NULL);
    geezer_application_test_display_listing(application, &detail, "/artist/41");
    assert_favourite_overlay(header);
    gtk_test_accessible_assert_property(header, GTK_ACCESSIBLE_PROPERTY_LABEL, "Remove Favourite artist from Favourites");
    g_signal_emit_by_name(header, "clicked");
    assert_favourite_action(&actions, "/artist/41", FALSE);
    gtk_test_accessible_assert_property(detail_play, GTK_ACCESSIBLE_PROPERTY_LABEL, "Play Top Tracks");
    g_signal_emit_by_name(detail_play, "clicked");
    assert_string_action(&actions, "play-path", "/artist/41/top");
    detail.kind = GEEZER_ENTITY_PLAYLIST;
    detail.play_path = "/playlist/61";
    geezer_application_test_display_listing(application, &detail, "/playlist/61");
    g_assert_false(gtk_widget_get_visible(header));
    g_assert_null(gtk_actionable_get_action_name(GTK_ACTIONABLE(header)));
    gtk_test_accessible_assert_property(detail_play, GTK_ACCESSIBLE_PROPERTY_LABEL, "Play");
    g_signal_emit_by_name(detail_play, "clicked");
    assert_string_action(&actions, "play-path", "/playlist/61");

    GeezerEntry albums[] = {
        {.kind=GEEZER_ENTITY_ALBUM, .path="/album/51", .title="Zulu"},
        {.kind=GEEZER_ENTITY_ALBUM, .path="/album/52", .title="Alpha"}
    };
    GeezerListing library = {.entries=albums, .length=G_N_ELEMENTS(albums)};
    geezer_application_test_favourite_state(application, "/album/52", GEEZER_FAVOURITE_YES, FALSE, FALSE, NULL);
    geezer_application_test_display_listing(application, &library, "/albums");
    choose_sort(GTK_DROP_DOWN(find_named(GTK_WIDGET(window), "catalogue-sort")), "A-Z (album)");
    GtkSelectionModel *model = assert_browser_models(window, "grid");
    gtk_single_selection_set_selected(GTK_SINGLE_SELECTION(model), 1);
    geezer_application_test_reset_navigation(application);
    GeezerPageState *before = geezer_application_test_page_state(application);
    GObject *retained_row = g_list_model_get_item(G_LIST_MODEL(model), 0);
    GtkWidget *library_heart = find_named(find_named(GTK_WIDGET(window), "browser-grid"), "card-favourite-button");
    g_assert_cmpstr(g_object_get_data(G_OBJECT(library_heart), "favourite-path"), ==, "/album/52");
    g_signal_emit_by_name(library_heart, "clicked");
    assert_favourite_action(&actions, "/album/52", FALSE);
    calls = actions.calls;
    geezer_application_test_favourite_state(application, "/album/52", GEEZER_FAVOURITE_NO, FALSE, FALSE, NULL);
    g_assert_cmpuint(actions.calls, ==, calls);
    g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(model)), ==, 2);
    g_assert_cmpstr(gtk_image_get_icon_name(favourite_image(library_heart)), ==, "geezer-heart-outline-symbolic");
    g_signal_emit_by_name(library_heart, "clicked"); /* The retained row can immediately be re-added. */
    assert_favourite_action(&actions, "/album/52", TRUE);
    calls = actions.calls;
    geezer_application_test_favourite_state(application, "/album/52", GEEZER_FAVOURITE_YES, FALSE, FALSE, NULL);
    g_assert_cmpstr(gtk_image_get_icon_name(favourite_image(library_heart)), ==, "geezer-heart-filled-symbolic");
    g_action_group_change_action_state(G_ACTION_GROUP(application), "select", g_variant_new_boolean(TRUE));
    const guint selected_album[] = {1};
    assert_selected_rows(assert_browser_models(window, "grid"), selected_album, 1);
    geezer_application_test_favourite_state(application, "/album/52", GEEZER_FAVOURITE_NO, FALSE, FALSE, NULL);
    geezer_application_test_favourites_refreshed(application);
    g_assert_cmpuint(actions.calls, ==, calls); /* Background membership reads never replace this page. */
    g_assert_true(selection_mode(application));
    assert_selected_rows(assert_browser_models(window, "grid"), selected_album, 1);
    g_action_group_change_action_state(G_ACTION_GROUP(application), "select", g_variant_new_boolean(FALSE));
    g_assert_cmpuint(actions.calls, ==, calls); /* Leaving selection does not apply an earlier unlike. */
    model = assert_browser_models(window, "grid");
    g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(model)), ==, 2);
    g_assert_cmpuint(gtk_single_selection_get_selected(GTK_SINGLE_SELECTION(model)), ==, 1);
    GObject *same_row = g_list_model_get_item(G_LIST_MODEL(model), 0);
    g_assert_true(same_row == retained_row);
    g_object_unref(same_row); g_object_unref(retained_row);

    /* An explicit refresh still waits for bulk selection to finish. */
    g_action_group_change_action_state(G_ACTION_GROUP(application), "select", g_variant_new_boolean(TRUE));
    g_action_group_activate_action(G_ACTION_GROUP(application), "refresh-library", NULL);
    g_assert_cmpstr(actions.name, ==, "refresh-library");
    g_assert_cmpuint(actions.calls, ==, calls + 1);
    calls = actions.calls;
    geezer_application_test_favourites_refreshed(application);
    g_assert_cmpuint(actions.calls, ==, calls);
    assert_selected_rows(assert_browser_models(window, "grid"), selected_album, 1);
    g_action_group_change_action_state(G_ACTION_GROUP(application), "select", g_variant_new_boolean(FALSE));
    g_assert_cmpuint(actions.calls, ==, calls + 1);
    assert_ordered_page_action(&actions, "/albums", 2, 0, GEEZER_RELEASE_ORDER_RANK);
    library.length = 1;
    geezer_application_test_display_listing(application, &library, "/albums");
    GeezerPageState *after = geezer_application_test_page_state(application);
    g_assert_cmpstr(after->path, ==, before->path);
    g_assert_cmpint(after->catalogue_sort, ==, before->catalogue_sort);
    g_assert_cmpstr(after->selected_path, ==, before->selected_path);
    g_assert_false(g_action_group_get_action_enabled(G_ACTION_GROUP(application), "back"));
    geezer_page_state_free(before); geezer_page_state_free(after);
    GtkMenuButton *library_menu = GTK_MENU_BUTTON(find_named(GTK_WIDGET(window), "library-menu"));
    g_assert_true(menu_has_action(gtk_menu_button_get_menu_model(library_menu), "app.refresh-library"));
    g_action_group_activate_action(G_ACTION_GROUP(application), "refresh-library", NULL);
    g_assert_cmpstr(actions.name, ==, "refresh-library");
    geezer_application_test_favourites_refreshed(application);
    assert_ordered_page_action(&actions, "/albums", 1, 0, GEEZER_RELEASE_ORDER_RANK);
    /* A failed refresh must clear its pending restore so Refresh can retry. */
    geezer_application_test_fail_navigation(application);
    calls = actions.calls;
    geezer_application_test_favourites_refreshed(application);
    g_assert_cmpuint(actions.calls, ==, calls); /* A background confirmation is not a retry request. */
    g_action_group_activate_action(G_ACTION_GROUP(application), "refresh-library", NULL);
    g_assert_cmpstr(actions.name, ==, "refresh-library");
    geezer_application_test_favourites_refreshed(application);
    g_assert_cmpuint(actions.calls, ==, calls + 2);
    assert_ordered_page_action(&actions, "/albums", 1, 0, GEEZER_RELEASE_ORDER_RANK);
    geezer_application_test_display_listing(application, &library, "/albums");
    geezer_application_test_navigate(application, "/artist/41");
    g_action_group_activate_action(G_ACTION_GROUP(application), "refresh-library", NULL);
    calls = actions.calls;
    geezer_application_test_favourites_refreshed(application);
    g_assert_cmpuint(actions.calls, ==, calls);
    geezer_application_test_fail_navigation(application);
    g_assert_cmpuint(actions.calls, ==, calls + 1);
    /* The explicit refresh resumes after rollback. */
    assert_ordered_page_action(&actions, "/albums", 1, 0, GEEZER_RELEASE_ORDER_RANK);
    geezer_application_test_display_listing(application, &library, "/albums");

    geezer_application_test_favourite_state(application, "/album/51", GEEZER_FAVOURITE_NO, FALSE, FALSE, NULL);
    g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(assert_browser_models(window, "grid"))), ==, 1);
    GeezerListing away = {.kind=GEEZER_ENTITY_ARTIST, .title="Another page"};
    geezer_application_test_navigate(application, "/artist/41");
    geezer_application_test_display_listing(application, &away, "/artist/41");
    geezer_application_test_navigate(application, "/albums");
    /* A new visit fetches an authoritative snapshot. */
    assert_ordered_page_action(&actions, "/albums", 0, 0, GEEZER_RELEASE_ORDER_RANK);
    library.length = 0;
    geezer_application_test_display_listing(application, &library, "/albums");
    assert_browser_models(window, "empty");
    g_assert_cmpuint(geezer_application_test_queue_revision(application), ==, queue_revision);

    geezer_application_test_favourite_state(application, NULL, GEEZER_FAVOURITE_UNKNOWN, FALSE, FALSE, NULL);
    geezer_application_test_display_listing(application, NULL, NULL);
    geezer_application_test_reset_navigation(application);
    geezer_application_test_set_action_sink(application, NULL, NULL);
    g_free(actions.name);
    g_clear_pointer(&actions.target, g_variant_unref);
}

static void prepare_compact_fixture(GeezerApplication *application, GtkWindow *window)
{
    static GeezerEntry releases[] = {
        {.kind=GEEZER_ENTITY_ALBUM, .release_kind=GEEZER_RELEASE_ALBUM,
         .path="/album/901", .play_path="/album/901", .title="Long album title for compact cards",
         .subtitle="Fixture Artist", .detail="17/02/2026"},
        {.kind=GEEZER_ENTITY_ALBUM, .release_kind=GEEZER_RELEASE_SINGLE,
         .path="/album/902", .play_path="/album/902", .title="A single", .detail="23/04/2026"},
        {.kind=GEEZER_ENTITY_ALBUM, .release_kind=GEEZER_RELEASE_EP,
         .path="/album/903", .play_path="/album/903", .title="An EP", .detail="28/06/2026"}
    };
    static GeezerListing artist = {.kind=GEEZER_ENTITY_ARTIST, .title="Artwork size fixture",
        .releases=releases, .releases_length=G_N_ELEMENTS(releases)};
    gtk_window_set_default_size(window, 1400, 900);
    geezer_application_test_display_listing(application, &artist, "/artist/900");
}

static gboolean compact_allocated(GtkWindow *window)
{
    GtkWidget *view = find_named(GTK_WIDGET(window), "artist-releases");
    GtkWidget *cover = view ? find_named(view, "discography-cover") : NULL;
    if (!cover || gtk_widget_get_width(cover) <= 0 || gtk_widget_get_height(cover) <= 0) return FALSE;
    /* Real allocation, after a frame: a wide cell must not stretch the cover.
     * Natural-size assertions alone would miss the original FlowBox defect. */
    g_assert_cmpint(gtk_widget_get_width(cover), ==, 96);
    g_assert_cmpint(gtk_widget_get_height(cover), ==, 96);
    g_assert_cmpint(gtk_widget_get_halign(cover), ==, GTK_ALIGN_START);
    GtkWidget *child = gtk_widget_get_ancestor(cover, GTK_TYPE_FLOW_BOX_CHILD);
    g_assert_true(GTK_IS_FLOW_BOX_CHILD(child));
    GtkWidget *card = gtk_flow_box_child_get_child(GTK_FLOW_BOX_CHILD(child));
    g_assert_true(GTK_IS_BOX(card));
    g_assert_true(gtk_widget_is_ancestor(cover, card));
    g_assert_cmpint(gtk_widget_get_width(card), >=, 112); /* 96px artwork plus compact padding. */
    g_assert_cmpint(gtk_widget_get_halign(card), ==, GTK_ALIGN_START);
    return TRUE;
}



static GtkWidget *account_button(GtkWidget *page, const gchar *title)
{
    GtkWidget *label = find_visible_label(page, title);
    g_assert_nonnull(label);
    GtkWidget *button = gtk_widget_get_ancestor(label, GTK_TYPE_BUTTON);
    g_assert_nonnull(button);
    return button;
}

static GtkEditable *assert_arl_form(GtkWidget *page, const gchar *action)
{
    GtkWidget *entry = find_widget(page, ADW_TYPE_PASSWORD_ENTRY_ROW);
    g_assert_nonnull(entry);
    g_assert_cmpstr(adw_preferences_row_get_title(ADW_PREFERENCES_ROW(entry)), ==, "ARL token");
    g_assert_true(gtk_widget_is_visible(entry));
    g_assert_false(*gtk_editable_get_text(GTK_EDITABLE(entry)));
    g_assert_false(gtk_text_get_visibility(GTK_TEXT(find_widget(entry, GTK_TYPE_TEXT))));
    g_assert_true(gtk_widget_is_visible(account_button(page, action)));
    return GTK_EDITABLE(entry);
}

static GtkEditable *assert_account_page(AdwDialog *dialog, gboolean connected)
{
    g_assert_true(ADW_IS_PREFERENCES_DIALOG(dialog));
    AdwPreferencesPage *page = adw_preferences_dialog_get_visible_page(ADW_PREFERENCES_DIALOG(dialog));
    g_assert_cmpstr(adw_preferences_page_get_name(page), ==, "account");
    g_assert_cmpstr(adw_preferences_page_get_title(page), ==, "Account");
    GtkWidget *root = GTK_WIDGET(page);
    g_assert_null(find_visible_label(root, "Change ARL"));
    if (!connected) {
        g_assert_null(find_visible_label(root, "Change account"));
        return assert_arl_form(root, "Save and Connect");
    }
    g_assert_true(gtk_widget_is_visible(account_button(root, "Change account")));
    g_assert_null(find_visible_label(root, "Save and Connect"));
    GtkWidget *entry = find_widget(root, ADW_TYPE_PASSWORD_ENTRY_ROW);
    if (entry) {
        g_assert_false(gtk_widget_is_visible(entry));
        g_assert_false(*gtk_editable_get_text(GTK_EDITABLE(entry)));
        g_assert_false(gtk_text_get_visibility(GTK_TEXT(find_widget(entry, GTK_TYPE_TEXT))));
    }
    return NULL;
}

/* Start signed out, then use a fake account and clocked synthetic audio for
 * the same Queue row across pause, close, and window recreation. */
static gboolean drive_window(gpointer data)
{
    GuiRun *run = data;
    GeezerApplication *application = run->application;
    GApplication *app = G_APPLICATION(application);
    GtkWindow *window = gtk_application_get_active_window(GTK_APPLICATION(application));
    if (g_get_monotonic_time() >= run->deadline) {
        g_test_message("Window lifecycle did not complete within 15 seconds (step %u)", run->step);
        g_test_fail();
        g_application_quit(app);
        run->source = 0;
        return G_SOURCE_REMOVE;
    }
    switch (run->step) {
    case 0: {
        assert_window(application, window);
        AdwDialog *dialog = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window));
        if (!dialog) return G_SOURCE_CONTINUE; /* Initial account prompt is an idle. */
        assert_account_page(dialog, FALSE);
        adw_dialog_force_close(dialog);
        run->step++;
        break;
    }
    case 1: {
        if (adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)))
            return G_SOURCE_CONTINUE;
        const gdouble defaults[] = {0, 0};
        assert_pane_preferences(application, defaults);
        assert_queue_open(application, window, FALSE);
        GtkWidget *repeat = gtk_widget_get_prev_sibling(find_named(GTK_WIDGET(window), "lyrics-toggle"));
        const gchar *labels[] = {"Repeat: Off", "Repeat: Track", "Repeat: Queue", "Repeat: Off"};
        for (guint i = 0; i < G_N_ELEMENTS(labels); ++i) {
            if (i) g_signal_emit_by_name(repeat, "clicked");
            g_assert_cmpstr(gtk_widget_get_tooltip_text(repeat), ==, labels[i]);
            gtk_test_accessible_assert_property(repeat, GTK_ACCESSIBLE_PROPERTY_LABEL, labels[i]);
        }
        test_catalogue_widgets(application, window);
        test_album_track_widgets(application, window);
        test_album_disk_widgets(application, window);
        test_search_widgets(application, window);
        test_navigation_widgets(application, window);
        test_recents_widgets(application, window);
        test_sorting_selection_widgets(application, window);
        test_artist_sort_and_shortcuts(application, window);
        test_favourite_widgets(application, window);
        test_home_and_profile_widgets(application, window);
        prepare_compact_fixture(application, window);
        run->step++;
        break;
    }
    case 2: {
        if (!compact_allocated(window)) return G_SOURCE_CONTINUE;
        connect_playback_account(geezer_application_test_controller(application));
        geezer_application_test_display_listing(application, NULL, NULL);
        prepare_browser_fixture(run, window);
        geezer_application_test_reset_navigation(application);
        g_action_group_activate_action(G_ACTION_GROUP(app), "queue", NULL);
        assert_queue_open(application, window, TRUE);
        GtkListView *queue = GTK_LIST_VIEW(find_named(GTK_WIDGET(window), "queue-list"));
        run->queue_model = g_object_ref(G_LIST_MODEL(gtk_list_view_get_model(queue)));
        g_signal_connect(run->queue_model, "items-changed", G_CALLBACK(model_changed), &run->queue_changes);
        g_assert_true(G_LIST_MODEL(run->browser_model) != run->queue_model);
        AdwStatusPage *status = ADW_STATUS_PAGE(find_named(GTK_WIDGET(window), "queue-empty"));
        g_assert_cmpstr(adw_status_page_get_title(status), ==, "Your queue is empty");
        g_assert_false(g_action_group_get_action_enabled(G_ACTION_GROUP(app), "back"));
        g_action_group_activate_action(G_ACTION_GROUP(app), "queue", NULL);
        assert_queue_open(application, window, FALSE);
        run->step++;
        break;
    }
    case 3: {
        if (gtk_adjustment_get_upper(run->browser_scroll) - gtk_adjustment_get_page_size(run->browser_scroll) < 300)
            return G_SOURCE_CONTINUE; /* Wait for the virtualized list's first allocation. */
        gtk_adjustment_set_value(run->browser_scroll, 300);
        run->scroll_position = gtk_adjustment_get_value(run->browser_scroll);
        g_action_group_activate_action(G_ACTION_GROUP(app), "queue", NULL);
        assert_queue_open(application, window, TRUE);
        assert_browser_preserved(run, window);
        connect_source_audio(geezer_controller_player(geezer_application_test_controller(application)), "source-audio");
        g_autoptr(GFile) link = g_file_new_for_uri(FIXTURE_LINK);
        run->queue_baseline = run->queue_changes + 1; /* One asynchronous insert, no progress-tick rebuild. */
        g_application_open(app, &link, 1, "");
        run->step++;
        break;
    }
    case 4: {
        GtkWidget *play = find_named(GTK_WIDGET(window), "queue-play-button");
        GtkLabel *state = GTK_LABEL(find_named(GTK_WIDGET(window), "queue-track-state"));
        GtkRange *position = GTK_RANGE(find_named(GTK_WIDGET(window), "player-position"));
        if (!play || !state || !g_str_has_prefix(gtk_label_get_text(state), "Playing"))
            return G_SOURCE_CONTINUE;
        /* Let several progress ticks pass. They must not reset either model,
         * and resuming this current entry must retain its playback position. */
        if (gtk_range_get_value(position) < 1.0) return G_SOURCE_CONTINUE;
        GtkWidget *drag_surface = find_named(GTK_WIDGET(window), "queue-drag-surface");
        g_assert_nonnull(drag_surface);
        /* Playback can advance before the virtualized row has an allocation. */
        if (!gtk_widget_get_width(drag_surface)) return G_SOURCE_CONTINUE;
        g_assert_true(gtk_widget_get_visible(find_named(GTK_WIDGET(window), "player-favourite-button")));
        g_assert_cmpuint(g_list_model_get_n_items(run->queue_model), ==, 1);
        test_queue_drag_surface(window, drag_surface);
        test_pane_widgets(run, window);
        assert_browser_preserved(run, window);
        g_assert_cmpuint(run->queue_changes, ==, run->queue_baseline);
        gtk_test_accessible_assert_property(play, GTK_ACCESSIBLE_PROPERTY_LABEL, "Pause Fixture song");
        GObject *row = g_list_model_get_item(run->queue_model, 0);
        g_signal_emit_by_name(play, "clicked");
        g_assert_true(g_str_has_prefix(gtk_label_get_text(state), "Paused"));
        gdouble paused_position = gtk_range_get_value(position);
        gtk_test_accessible_assert_property(play, GTK_ACCESSIBLE_PROPERTY_LABEL, "Play Fixture song");
        GtkListView *queue = GTK_LIST_VIEW(find_named(GTK_WIDGET(window), "queue-list"));
        g_signal_emit_by_name(queue, "activate", 0u);
        g_assert_true(g_str_has_prefix(gtk_label_get_text(state), "Playing"));
        g_assert_cmpfloat(gtk_range_get_value(position), >=, paused_position - 0.1);
        GObject *same_row = g_list_model_get_item(run->queue_model, 0);
        g_assert_true(row == same_row);
        g_assert_cmpuint(run->queue_changes, ==, run->queue_baseline);
        g_object_unref(row); g_object_unref(same_row);
        test_queue_menu_and_keys(application, window);
        GtkMenuButton *menu = GTK_MENU_BUTTON(find_named(GTK_WIDGET(window), "queue-track-menu"));
        GtkPopover *playing_menu = g_object_ref(gtk_menu_button_get_popover(menu));
        g_signal_emit_by_name(play, "clicked");
        g_assert_true(g_str_has_prefix(gtk_label_get_text(state), "Paused"));
        /* Pausing updates this row's label, not the bound occurrence or its actions. */
        g_assert_true(gtk_menu_button_get_popover(menu) == playing_menu);
        g_object_unref(playing_menu);
        test_queue_projection_lifetime(application, window);
        assert_pane_preferences(application, run->pane_preferences);
        GtkWidget *source = find_named(GTK_WIDGET(window), "queue-source-button");
        g_assert_true(gtk_widget_get_sensitive(source));
        assert_browser_preserved(run, window);
        if (run->pane_controls_covered[0]) {
            g_action_group_change_action_state(G_ACTION_GROUP(application), "select", g_variant_new_boolean(TRUE));
            g_assert_true(selection_mode(application));
            GeezerPaneSizing sizing = current_pane_sizing(application, window);
            if (sizing.fits && sizing.navigation_max - sizing.navigation_min >= 1)
                assert_pane_drag_cancel(application, window, FALSE);
            else {
                g_test_message("Selection/resize Escape coverage constrained by the visible pane range");
                g_assert_true(press_named_key(GTK_WIDGET(window), "selection-shortcuts", GDK_KEY_Escape, 0));
            }
            g_assert_false(selection_mode(application));
            assert_pane_preferences(application, run->pane_preferences);
        }
        g_action_group_activate_action(G_ACTION_GROUP(app), "search", NULL);
        g_clear_object(&run->browser_model);
        g_clear_object(&run->browser_scroll);
        g_clear_object(&run->queue_model);
        geezer_application_test_display_listing(application, NULL, NULL);
        run->old_selection_batch = submit_selection_fixture(application);
        assert_pane_preferences(application, run->pane_preferences);
        g_weak_ref_set(&run->old_window, window);
        gtk_window_close(window);
        run->step++;
        break;
    }
    case 5: {
        GtkWindow *old = g_weak_ref_get(&run->old_window);
        if (old) { g_object_unref(old); return G_SOURCE_CONTINUE; }
        g_assert_null(gtk_application_get_windows(GTK_APPLICATION(application)));
        g_assert_cmpuint(geezer_application_test_selection_batch(application), ==, 0);
        geezer_application_test_selection_batch_finished(application, run->old_selection_batch, TRUE);
        g_action_group_activate_action(G_ACTION_GROUP(app), "present", NULL);
        run->step++;
        break;
    }
    case 6: {
        assert_window(application, window);
        assert_queue_open(application, window, TRUE);
        assert_pane_preferences(application, run->pane_preferences);
        GtkLabel *state = GTK_LABEL(find_named(GTK_WIDGET(window), "queue-track-state"));
        if (!state) return G_SOURCE_CONTINUE;
        g_assert_true(g_str_has_prefix(gtk_label_get_text(state), "Paused"));
        guint64 reopened_batch = submit_selection_fixture(application);
        g_assert_cmpuint(reopened_batch, >, run->old_selection_batch);
        geezer_application_test_selection_batch_finished(application, run->old_selection_batch, TRUE);
        g_assert_true(selection_mode(application));
        g_assert_cmpuint(geezer_application_test_selection_batch(application), ==, reopened_batch);
        geezer_application_test_selection_batch_finished(application, reopened_batch, FALSE);
        g_assert_true(selection_mode(application));
        g_action_group_change_action_state(G_ACTION_GROUP(application), "select", g_variant_new_boolean(FALSE));
        geezer_application_test_display_listing(application, NULL, NULL);
        geezer_application_test_reset_navigation(application);
        /* Closing and reopening the window must not repeatedly demand an
         * account. The explicit Account action shows the connected listener. */
        AdwDialog *dialog = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window));
        g_assert_null(dialog);
        g_action_group_activate_action(G_ACTION_GROUP(app), "account", NULL);
        dialog = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window));
        assert_account_page(dialog, TRUE);
        adw_dialog_force_close(dialog);
        run->step++;
        break;
    }
    case 7: {
        if (adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)))
            return G_SOURCE_CONTINUE;
        GtkWidget *remove = find_named(GTK_WIDGET(window), "queue-remove-button");
        g_assert_nonnull(remove);
        gtk_test_accessible_assert_property(remove, GTK_ACCESSIBLE_PROPERTY_LABEL, "Remove Fixture song from Queue");
        GtkMenuButton *menu = GTK_MENU_BUTTON(find_named(GTK_WIDGET(window), "queue-track-menu"));
        GVariant *target = find_menu_target(inspect_row_menu(menu), "Remove from Queue", "app.queue-remove");
        g_assert_nonnull(target);
        g_action_group_change_action_state(G_ACTION_GROUP(app), "queue", g_variant_new_boolean(FALSE));
        assert_queue_open(application, window, FALSE);
        /* A retained serial action still edits the authoritative queue while
         * its presentation is absent. Reopening must reflect that revision. */
        g_action_group_activate_action(G_ACTION_GROUP(app), "queue-remove", target);
        g_variant_unref(target);
        g_action_group_change_action_state(G_ACTION_GROUP(app), "queue", g_variant_new_boolean(TRUE));
        GtkListView *queue = GTK_LIST_VIEW(find_named(GTK_WIDGET(window), "queue-list"));
        g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(gtk_list_view_get_model(queue))), ==, 0);
        g_assert_cmpuint(gtk_single_selection_get_selected(GTK_SINGLE_SELECTION(gtk_list_view_get_model(queue))),
            ==, GTK_INVALID_LIST_POSITION);
        GtkScrolledWindow *scroll = GTK_SCROLLED_WINDOW(gtk_widget_get_ancestor(GTK_WIDGET(queue), GTK_TYPE_SCROLLED_WINDOW));
        g_assert_cmpfloat(gtk_adjustment_get_value(gtk_scrolled_window_get_vadjustment(scroll)), ==, 0.);
        AdwStatusPage *status = ADW_STATUS_PAGE(find_named(GTK_WIDGET(window), "queue-empty"));
        g_assert_true(gtk_widget_get_child_visible(GTK_WIDGET(status)));
        assert_queue_open(application, window, TRUE);
        g_assert_false(g_action_group_get_action_enabled(G_ACTION_GROUP(app), "back"));
        /* Overlay dismissal also synchronizes the action and labelled toggle. */
        AdwOverlaySplitView *split = ADW_OVERLAY_SPLIT_VIEW(find_widget(GTK_WIDGET(window), ADW_TYPE_OVERLAY_SPLIT_VIEW));
        adw_overlay_split_view_set_show_sidebar(split, FALSE);
        assert_queue_open(application, window, FALSE);
        gtk_window_close(window);
        run->step++;
        break;
    }
    case 8:
        g_assert_null(gtk_application_get_windows(GTK_APPLICATION(application)));
        g_application_release(app);
        g_action_group_activate_action(G_ACTION_GROUP(app), "quit", NULL);
        run->step++;
        run->source = 0;
        return G_SOURCE_REMOVE;
    default:
        g_assert_not_reached();
    }
    return G_SOURCE_CONTINUE;
}

static void activated(GApplication *application, GuiRun *run)
{
    (void)application;
    if (run->activations++ == 0)
        run->source = g_timeout_add(10, drive_window, run);
}

static void shutdown_finished(GApplication *application, GuiRun *run)
{ (void)application; run->shutdown = TRUE; }

static gboolean require_gui_display(void)
{
    /* GTK may report itself initialized after a failed first init attempt.
     * Cache the actual display result across the independent GUI test cases. */
    static gboolean checked, available;
    if (!checked) {
        available = gtk_init_check();
        checked = TRUE;
    }
    if (!available) {
        const gchar *required = g_getenv("GEEZER_REQUIRE_DISPLAY");
        if (required && *required && strcmp(required, "0")) {
            g_test_message("GEEZER_REQUIRE_DISPLAY is set, but GTK cannot open a display");
            g_test_fail();
        } else g_test_skip("GTK cannot open a display; run make check-gui in a graphical session");
        return FALSE;
    }
    adw_init();
    g_object_set(gtk_settings_get_default(), "gtk-enable-animations", FALSE, NULL);
    return TRUE;
}

static GBytes *widget_artwork_fetch(const gchar *uri G_GNUC_UNUSED, GCancellable *cancel G_GNUC_UNUSED,
                                    gpointer data, GeezerArtworkFreshness *freshness, GError **error)
{
    gint *attempts = data;
    if (!g_atomic_int_add(attempts, 1)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT, "Transient artwork failure");
        return NULL;
    }
    gint64 now = g_get_real_time() / G_USEC_PER_SEC;
    *freshness = (GeezerArtworkFreshness){TRUE, now, now + 3600};
    return session_artwork_bytes(0x33);
}

static void test_widget_artwork(void)
{
    if (!require_gui_display()) return;
    const gchar *first = "https://e-cdn-images.dzcdn.net/images/user/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa/64x64.jpg";
    const gchar *alias = "https://cdns-images.dzcdn.net/images/user/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa/256x256.jpg";

    g_autoptr(GeezerArtwork) art = geezer_artwork_new();
    gint attempts = 0;
    geezer_artwork_test_set_fetch(art, widget_artwork_fetch, &attempts);
    g_autoptr(GeezerApplication) app = geezer_application_new(TRUE);
    geezer_application_test_set_artwork(app, art);
    g_autoptr(GtkWidget) avatar = g_object_ref_sink(adw_avatar_new(32, "Listener", TRUE));
    /* Deliver the failed request before rebinding an equivalent image. */
    g_autoptr(GMainContext) delivery = g_main_context_new();
    g_main_context_push_thread_default(delivery);
    geezer_application_bind_image(app, avatar, alias);
    g_main_context_pop_thread_default(delivery);
    g_main_context_iteration(delivery, TRUE);
    g_assert_cmpint(g_atomic_int_get(&attempts), ==, 1);
    g_assert_null(adw_avatar_get_custom_image(ADW_AVATAR(avatar)));
    geezer_application_bind_image(app, avatar, first);
    gint64 deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
    while (!adw_avatar_get_custom_image(ADW_AVATAR(avatar)) && g_get_monotonic_time() < deadline)
        g_main_context_iteration(NULL, FALSE);
    GdkPaintable *image = adw_avatar_get_custom_image(ADW_AVATAR(avatar));
    g_assert_cmpint(g_atomic_int_get(&attempts), ==, 2);
    g_assert_nonnull(image);
    geezer_application_bind_image(app, avatar, alias);
    g_assert_true(adw_avatar_get_custom_image(ADW_AVATAR(avatar)) == image);
    geezer_application_bind_image(app, avatar, NULL);
    g_assert_null(adw_avatar_get_custom_image(ADW_AVATAR(avatar)));

    /* A cached result is ready but cannot be delivered until we iterate. */
    g_autoptr(GtkWidget) picture = g_object_ref_sink(gtk_picture_new());
    geezer_application_bind_image(app, picture, first);
    g_autoptr(GCancellable) pending = g_object_ref(g_object_get_data(G_OBJECT(picture), "geezer-image-cancel"));
    geezer_application_bind_image(app, picture, alias);
    g_assert_false(g_cancellable_is_cancelled(pending));
    geezer_application_bind_image(app, picture, "fixture:other");
    g_assert_true(g_cancellable_is_cancelled(pending));
    while (g_main_context_iteration(NULL, FALSE)) {}
    g_assert_null(gtk_picture_get_paintable(GTK_PICTURE(picture)));

    geezer_application_bind_image(app, picture, first);
    g_autoptr(GCancellable) last = g_object_ref(g_object_get_data(G_OBJECT(picture), "geezer-image-cancel"));
    g_clear_object(&picture);
    g_assert_true(g_cancellable_is_cancelled(last));
    while (g_main_context_iteration(NULL, FALSE)) {}
}

static void caption_browse(GSimpleAction *action, GVariant *parameter, CatalogueActions *actions)
{ (void)action; catalogue_action(NULL, "browse", parameter, actions); }

static void caption_notified(GObject *object, GParamSpec *property, guint *count)
{ (void)object; (void)property; ++*count; }

static void test_metadata_caption(void)
{
    if (!require_gui_display()) return;
    GtkWidget *box = g_object_ref_sink(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0));
    GtkLabel *label = geezer_caption_new("fixture-metadata", 30);
    GtkWidget *widget = GTK_WIDGET(label);
    gtk_box_append(GTK_BOX(box), widget);
    GSimpleActionGroup *group = g_simple_action_group_new();
    GSimpleAction *browse = g_simple_action_new("browse", G_VARIANT_TYPE_STRING);
    CatalogueActions actions = {0};
    g_signal_connect(browse, "activate", G_CALLBACK(caption_browse), &actions);
    g_action_map_add_action(G_ACTION_MAP(group), G_ACTION(browse));
    gtk_widget_insert_action_group(box, "app", G_ACTION_GROUP(group));
    geezer_caption_set(label, "Björk & <Friends>", "/artist/41",
                       "The \"Red\" Album", "/album/51", TRUE, TRUE);
    g_assert_cmpstr(gtk_label_get_text(label), ==, "Björk & <Friends> · The \"Red\" Album");
    g_assert_cmpstr(gtk_widget_get_tooltip_text(widget), ==, gtk_label_get_text(label));
    g_assert_true(gtk_widget_has_css_class(widget, "caption"));
    g_assert_true(gtk_widget_get_focusable(widget));
    g_assert_true(geezer_caption_has_links(label));
    activate_caption(widget, "/artist/41");
    assert_string_action(&actions, "browse", "/artist/41");
    activate_caption(widget, "/album/51");
    assert_string_action(&actions, "browse", "/album/51");
    g_assert_cmpuint(actions.calls, ==, 2);

    guint notified = 0;
    g_signal_connect(label, "notify::label", G_CALLBACK(caption_notified), &notified);
    geezer_caption_set(label, "Björk & <Friends>", "/artist/41",
                       "The \"Red\" Album", "/album/51", TRUE, TRUE);
    g_assert_cmpuint(notified, ==, 0); /* Progress must not rebuild text/link state. */

    /* Missing metadata is omitted without a separator or a phantom link. */
    geezer_caption_set(label, "Artist only", "/artist/42", NULL, "/album/51", TRUE, TRUE);
    g_assert_cmpstr(gtk_label_get_text(label), ==, "Artist only");
    activate_caption(widget, "/artist/41");
    activate_caption(widget, "/album/51");
    g_assert_cmpuint(actions.calls, ==, 2); /* Recycling invalidates old targets. */
    activate_caption(widget, "/artist/42");
    assert_string_action(&actions, "browse", "/artist/42");

    geezer_caption_set(label, NULL, "/artist/42", "Album only", "/album/0", TRUE, TRUE);
    g_assert_cmpstr(gtk_label_get_text(label), ==, "Album only");
    g_assert_false(geezer_caption_has_links(label));
    g_assert_false(gtk_widget_get_focusable(widget));
    const gchar *bad_paths[] = {"/album/", "/album/1?x=2", "/album/1/extra", "/artist/51",
        "https://www.deezer.com/album/51", "/album/123456789012345678901234567890123"};
    for (guint i = 0; i < G_N_ELEMENTS(bad_paths); ++i) {
        geezer_caption_set(label, "Name", NULL, "Album", bad_paths[i], TRUE, TRUE);
        g_assert_false(geezer_caption_has_links(label));
        g_assert_cmpstr(gtk_label_get_text(label), ==, "Name · Album");
    }
    const gchar *wide = "/album/12345678901234567890123456789012";
    geezer_caption_set(label, "Caf\xff", NULL, "Wide identity", wide, TRUE, TRUE);
    g_assert_true(g_utf8_validate(gtk_label_get_text(label), -1, NULL));
    g_assert_true(geezer_caption_has_links(label));
    activate_caption(widget, wide);
    assert_string_action(&actions, "browse", wide);

    /* Selection mode retains the readable caption but cannot consume clicks
     * or keyboard focus, and even a retained activation cannot navigate. */
    guint calls = actions.calls;
    geezer_caption_set(label, "Artist", "/artist/41", "Album", "/album/51", TRUE, FALSE);
    g_assert_cmpstr(gtk_label_get_text(label), ==, "Artist · Album");
    g_assert_false(geezer_caption_has_links(label));
    g_assert_false(gtk_widget_get_can_target(widget));
    g_assert_false(gtk_widget_get_focusable(widget));
    activate_caption(widget, "/artist/41");
    activate_caption(widget, "/album/51");
    g_assert_cmpuint(actions.calls, ==, calls);

    geezer_caption_set(label, NULL, NULL, NULL, NULL, FALSE, FALSE);
    g_assert_cmpstr(gtk_label_get_text(label), ==, "");
    g_assert_false(gtk_widget_get_visible(widget));
    g_assert_false(gtk_widget_has_css_class(widget, "caption"));
    activate_caption(widget, "/album/51");
    g_assert_cmpuint(actions.calls, ==, calls);
    g_clear_pointer(&actions.name, g_free);
    g_clear_pointer(&actions.target, g_variant_unref);
    g_object_unref(box);
    g_object_unref(browse);
    g_object_unref(group);
}

static void test_caption_link_tooltip(void)
{
    if (!require_gui_display()) return;
    const gchar *album = "Echoes, Silence, Patience & Grace";
    GtkWindow *window = GTK_WINDOW(gtk_window_new());
    GtkLabel *label = geezer_caption_new(NULL, 50);
    geezer_caption_set(label, NULL, NULL, album, "/album/51", FALSE, TRUE);
    gtk_window_set_child(window, GTK_WIDGET(label));
    gtk_window_present(window);
    gtk_test_widget_wait_for_draw(GTK_WIDGET(label));
    g_assert_cmpstr(gtk_label_get_text(label), ==, album);

    /* Query the link itself, not the widget's plain-text fallback. GTK warnings are fatal here. */
    gtk_widget_set_tooltip_text(GTK_WIDGET(label), NULL);
    GtkTooltip *tooltip = g_object_new(GTK_TYPE_TOOLTIP, NULL);
    int x, y;
    gtk_label_get_layout_offsets(label, &x, &y);
    gboolean handled = FALSE;
    g_signal_emit_by_name(label, "query-tooltip", x + 3, y + 4, FALSE, tooltip, &handled);
    g_assert_true(handled);
    g_object_unref(tooltip);
    gtk_window_destroy(window);
}

static void test_artist_credit_caption(void)
{
    if (!require_gui_display()) return;
    GtkWidget *box = g_object_ref_sink(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0));
    GtkLabel *label = geezer_caption_new("fixture-artists", 20);
    GtkWidget *widget = GTK_WIDGET(label);
    gtk_box_append(GTK_BOX(box), widget);
    GSimpleActionGroup *group = g_simple_action_group_new();
    GSimpleAction *browse = g_simple_action_new("browse", G_VARIANT_TYPE_STRING);
    CatalogueActions actions = {0};
    g_signal_connect(browse, "activate", G_CALLBACK(caption_browse), &actions);
    g_action_map_add_action(G_ACTION_MAP(group), G_ACTION(browse));
    gtk_widget_insert_action_group(box, "app", G_ACTION_GROUP(group));

    GeezerArtistCredit artists[] = {
        {.name="Album lead", .path="/artist/41", .role=0, .order=1},
        {.name="Björk & <Friends>", .path="/artist/42", .role=0, .order=2},
        {.name="The \"Guest\"", .path="/artist/43", .role=5, .order=3},
        {.name="Unlinked guest", .path="/artist/44?bad=1", .role=-1, .order=4},
        {.name="", .path="/artist/45", .role=0, .order=5}
    };
    /* Additional performers need not have a formal Featured role. Names
     * without usable identities remain readable; excluded/empty names do
     * not leave separators or activatable targets behind. */
    geezer_caption_set_artists(label, artists, G_N_ELEMENTS(artists), "/artist/41", TRUE, TRUE);
    g_assert_cmpstr(gtk_label_get_text(label), ==, "Björk & <Friends>, The \"Guest\", Unlinked guest");
    g_assert_cmpstr(gtk_widget_get_tooltip_text(widget), ==, gtk_label_get_text(label));
    g_assert_true(gtk_widget_has_css_class(widget, "caption"));
    g_assert_true(gtk_widget_get_focusable(widget));
    g_assert_true(geezer_caption_has_links(label));
    activate_caption(widget, "/artist/41");
    activate_caption(widget, "/artist/44?bad=1");
    activate_caption(widget, "/artist/45");
    g_assert_cmpuint(actions.calls, ==, 0);
    activate_caption(widget, "/artist/42");
    assert_string_action(&actions, "browse", "/artist/42");
    activate_caption(widget, "/artist/43");
    assert_string_action(&actions, "browse", "/artist/43");
    g_assert_cmpuint(actions.calls, ==, 2);

    guint notified = 0;
    g_signal_connect(label, "notify::label", G_CALLBACK(caption_notified), &notified);
    geezer_caption_set_artists(label, artists, G_N_ELEMENTS(artists), "/artist/41", TRUE, TRUE);
    g_assert_cmpuint(notified, ==, 0);

    /* Switching either direction between an album roster and the ordinary
     * Artist · Album caption invalidates every old target. */
    geezer_caption_set(label, "Ordinary artist", "/artist/50", "Ordinary album", "/album/60", TRUE, TRUE);
    activate_caption(widget, "/artist/42");
    activate_caption(widget, "/artist/43");
    g_assert_cmpuint(actions.calls, ==, 2);
    activate_caption(widget, "/album/60");
    g_assert_cmpuint(actions.calls, ==, 3);
    geezer_caption_set_artists(label, artists, G_N_ELEMENTS(artists), NULL, TRUE, TRUE);
    activate_caption(widget, "/album/60");
    activate_caption(widget, "/artist/50");
    g_assert_cmpuint(actions.calls, ==, 3);
    activate_caption(widget, "/artist/41");
    g_assert_cmpuint(actions.calls, ==, 4);
    g_assert_true(g_str_has_prefix(gtk_label_get_text(label), "Album lead, "));

    /* The label owns its text and link targets after provider storage goes
     * away, just as recycled rows outlive an appended provider page. */
    GeezerArtistCredit temporary = {.name=g_strdup("Caf\xff"), .path=g_strdup("/artist/52")};
    geezer_caption_set_artists(label, &temporary, 1, NULL, TRUE, TRUE);
    g_free(temporary.name);
    g_free(temporary.path);
    g_assert_true(g_utf8_validate(gtk_label_get_text(label), -1, NULL));
    activate_caption(widget, "/artist/43");
    g_assert_cmpuint(actions.calls, ==, 4);
    activate_caption(widget, "/artist/52");
    assert_string_action(&actions, "browse", "/artist/52");
    g_assert_cmpuint(actions.calls, ==, 5);

    geezer_caption_set_artists(label, artists, G_N_ELEMENTS(artists), "/artist/41", TRUE, FALSE);
    g_assert_false(geezer_caption_has_links(label));
    g_assert_false(gtk_widget_get_can_target(widget));
    g_assert_false(gtk_widget_get_focusable(widget));
    activate_caption(widget, "/artist/42");
    activate_caption(widget, "/artist/43");
    g_assert_cmpuint(actions.calls, ==, 5);

    geezer_caption_set_artists(label, artists, 1, "/artist/41", FALSE, TRUE);
    g_assert_cmpstr(gtk_label_get_text(label), ==, "");
    g_assert_false(gtk_widget_get_visible(widget));
    g_assert_false(gtk_widget_has_css_class(widget, "caption"));
    g_assert_false(geezer_caption_has_links(label));
    g_assert_false(gtk_widget_get_can_target(widget));
    activate_caption(widget, "/artist/41");
    activate_caption(widget, "/artist/42");
    g_assert_cmpuint(actions.calls, ==, 5);
    geezer_caption_set_artists(label, NULL, 0, NULL, FALSE, FALSE);

    g_clear_pointer(&actions.name, g_free);
    g_clear_pointer(&actions.target, g_variant_unref);
    g_object_unref(box);
    g_object_unref(browse);
    g_object_unref(group);
}

static gboolean intercept_page_load(GeezerApplication *application, const gchar *name,
                                    GVariant *target, gpointer data)
{
    /* Let the widget's browse action update real navigation history. Only
     * substitute the provider request; deliver its listing after activation. */
    if (!strcmp(name, "browse")) return FALSE;
    g_assert_cmpstr(name, ==, "load-page");
    return catalogue_action(application, name, target, data);
}

static void assert_detail_find(GtkWindow *window)
{
    GtkWidget *add = find_named(GTK_WIDGET(window), "detail-add-button");
    GtkWidget *actions = gtk_widget_get_ancestor(add, GTK_TYPE_FLOW_BOX);
    GtkWidget *find = find_named(GTK_WIDGET(window), "local-find-button");
    g_assert_true(gtk_widget_get_mapped(find));
    g_assert_true(gtk_widget_get_next_sibling(actions) == find);
}

static void assert_playlist_track_controls(GeezerApplication *application, GtkWindow *window)
{
    assert_detail_find(window);
    GtkDropDown *sort = GTK_DROP_DOWN(find_named(GTK_WIDGET(window), "catalogue-sort"));
    g_assert_true(gtk_widget_get_visible(find_named(GTK_WIDGET(window), "catalogue-heading-row")));
    g_assert_false(gtk_widget_get_visible(GTK_WIDGET(sort)));
    g_assert_cmpuint(g_list_model_get_n_items(gtk_drop_down_get_model(sort)), ==, 0);
    g_assert_false(gtk_widget_is_visible(find_named(GTK_WIDGET(window), "catalogue-sort-scope")));
    GeezerPageState *state = geezer_application_test_page_state(application);
    g_assert_cmpuint(state->catalogue_sort, ==, GEEZER_CATALOGUE_SORT_PROVIDER);
    geezer_page_state_free(state);
}

static void check_playlist_album_link(GeezerApplication *application, GtkWindow *window)
{
    CatalogueActions actions = {0};
    geezer_application_test_set_action_sink(application, intercept_page_load, &actions);
    GeezerEntry tracks[] = {
        {.kind=GEEZER_ENTITY_TRACK, .title="Linked track", .path="/track/1", .play_path="/track/1",
         .subtitle="Fixture artist", .album="Linked album", .album_path="/album/7", .disk_number=1, .track_number=1},
        {.kind=GEEZER_ENTITY_TRACK, .title="Second track", .path="/track/2", .play_path="/track/2", .disk_number=1, .track_number=2},
        {.kind=GEEZER_ENTITY_TRACK, .title="Disk opener", .path="/track/3", .play_path="/track/3", .disk_number=2, .track_number=1},
        {.kind=GEEZER_ENTITY_TRACK, .title="Final track", .path="/track/4", .play_path="/track/4", .disk_number=2, .track_number=2}
    };
    /* The old page ends before the second disk even starts: the list must
     * handle the new section becoming populated during page replacement. */
    GeezerListing playlist = {.kind=GEEZER_ENTITY_PLAYLIST, .title="Fixture playlist",
        .play_path="/playlist/8", .playable=TRUE, .entries=tracks, .length=1, .has_more=TRUE};
    GeezerListing album = {.kind=GEEZER_ENTITY_ALBUM, .title="Linked album",
        .play_path="/album/7", .playable=TRUE, .album_multiple_disks=TRUE,
        .entries=tracks, .length=G_N_ELEMENTS(tracks)};
    GtkListView *list = GTK_LIST_VIEW(find_named(GTK_WIDGET(window), "browser-list"));
    geezer_application_test_navigate(application, playlist.play_path);
    assert_ordered_page_action(&actions, playlist.play_path, 0, 0, GEEZER_RELEASE_ORDER_RANK);
    geezer_application_test_display_listing(application, &playlist, playlist.play_path);
    for (guint visit = 0; visit < 2; ++visit) {
        gtk_test_widget_wait_for_draw(GTK_WIDGET(list));
        g_assert_true(gtk_widget_get_mapped(GTK_WIDGET(list)));
        GListModel *model = G_LIST_MODEL(assert_browser_models(window, "list"));
        g_assert_cmpuint(g_list_model_get_n_items(model), ==, playlist.length);
        assert_playlist_track_controls(application, window);
        g_assert_null(gtk_list_view_get_header_factory(list));
        g_assert_false(gtk_list_view_get_show_separators(list));
        GtkWidget *row = find_track_row(GTK_WIDGET(list), "Linked track");
        g_assert_nonnull(row);
        GtkWidget *caption = g_object_get_data(G_OBJECT(row), "subtitle");
        g_assert_true(gtk_widget_get_mapped(caption));
        g_assert_true(gtk_widget_grab_focus(caption));
        activate_caption(caption, album.play_path);
        assert_ordered_page_action(&actions, album.play_path, 0, 0, GEEZER_RELEASE_ORDER_RANK);
        geezer_application_test_display_listing(application, &album, album.play_path);
        gtk_test_widget_wait_for_draw(GTK_WIDGET(list));
        model = G_LIST_MODEL(assert_browser_models(window, "list"));
        g_assert_cmpuint(g_list_model_get_n_items(model), ==, album.length);
        assert_disk_section(model, 0, 0, 2);
        assert_disk_section(model, 2, 2, 4);
        g_assert_nonnull(find_disk_heading(GTK_WIDGET(list), "Disk 2"));
        g_action_group_activate_action(G_ACTION_GROUP(application), "back", NULL);
        assert_ordered_page_action(&actions, playlist.play_path, playlist.length, 0, GEEZER_RELEASE_ORDER_RANK);
        geezer_application_test_display_listing(application, &playlist, playlist.play_path);
    }
    gtk_window_set_default_size(window, 680, 640);
    playlist.length = G_N_ELEMENTS(tracks);
    playlist.has_more = FALSE;
    geezer_application_test_append_listing(application, &playlist, playlist.play_path);
    /* The breakpoint transition can temporarily unmap the whole action row. */
    GtkWidget *add = find_named(GTK_WIDGET(window), "detail-add-button");
    do gtk_test_widget_wait_for_draw(GTK_WIDGET(window)); while (!gtk_widget_get_mapped(add));
    assert_playlist_track_controls(application, window);
    GListModel *continued = G_LIST_MODEL(assert_browser_models(window, "list"));
    g_assert_cmpuint(g_list_model_get_n_items(continued), ==, playlist.length);
    for (guint i = 0; i < playlist.length; ++i) {
        g_autoptr(GObject) row = g_list_model_get_item(continued, i);
        assert_row_snapshot(row, playlist.play_path, tracks[i].title, i, 0);
    }
    geezer_application_test_display_listing(application, NULL, NULL);
    geezer_application_test_set_action_sink(application, NULL, NULL);
    g_clear_pointer(&actions.target, g_variant_unref);
    g_free(actions.name);
}

typedef void (*DisplayCheck)(GeezerApplication *, GtkWindow *);
typedef struct {
    DisplayCheck check;
    gboolean completed, quit_action;
} DisplayFixture;

static void drive_display_fixture(GeezerApplication *application, DisplayFixture *fixture)
{
    GtkWindow *window = gtk_application_get_active_window(GTK_APPLICATION(application));
    AdwDialog *dialog;
    /* The initial account prompt is an idle scheduled by activation. */
    while (!(dialog = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window))))
        g_main_context_iteration(NULL, TRUE);
    adw_dialog_force_close(dialog);
    g_signal_handlers_disconnect_by_data(application, fixture); /* A check may reactivate the app. */
    fixture->check(application, window);
    fixture->completed = TRUE;
    if (fixture->quit_action) {
        g_action_group_activate_action(G_ACTION_GROUP(application), "quit", NULL);
        return;
    }
    window = gtk_application_get_active_window(GTK_APPLICATION(application));
    if (window) gtk_window_close(window);
    g_application_quit(G_APPLICATION(application));
}

static gboolean display_fixture_timeout(gpointer data)
{
    (void)data;
    g_error("%s did not complete within 15 seconds", g_test_get_path());
}

static GeezerApplication *new_window_fixture(void)
{
    /* Only the playback-session subprocesses intentionally share a snapshot. */
    if (!g_test_subprocess()) {
        g_autofree gchar *state = g_build_filename(test_home, "state", "geezer", NULL);
        if (g_file_test(state, G_FILE_TEST_EXISTS | G_FILE_TEST_IS_SYMLINK)) remove_tree(state);
    }
    GeezerApplication *application = geezer_application_new(TRUE);
    g_assert_cmpstr(g_application_get_application_id(G_APPLICATION(application)), ==, "io.github.coxackie.Geezer");
    g_assert_cmpstr(g_application_get_resource_base_path(G_APPLICATION(application)), ==, GEEZER_APP_PATH);
    /* Never acquire a running user's application or MPRIS name. */
    g_application_set_application_id(G_APPLICATION(application), NULL);
    g_application_set_flags(G_APPLICATION(application), G_APPLICATION_HANDLES_OPEN | G_APPLICATION_NON_UNIQUE);
    return application;
}

static void run_display_fixture_full(DisplayCheck check, gboolean quit_action)
{
    if (!require_gui_display()) return;
    GeezerApplication *application = new_window_fixture();
    DisplayFixture fixture = {.check=check, .quit_action=quit_action};
    g_signal_connect_after(application, "activate", G_CALLBACK(drive_display_fixture), &fixture);
    guint timeout = g_timeout_add_seconds(15, display_fixture_timeout, NULL);
    char *arguments[] = {"geezer-display-test", NULL};
    g_assert_cmpint(g_application_run(G_APPLICATION(application), 1, arguments), ==, 0);
    g_source_remove(timeout);
    g_assert_false(geezer_application_failed(application));
    g_assert_true(fixture.completed);
    g_object_unref(application);
}

static void run_display_fixture(DisplayCheck check)
{ run_display_fixture_full(check, FALSE); }

static void check_about(GeezerApplication *app, GtkWindow *window)
{
    g_action_group_activate_action(G_ACTION_GROUP(app), "about", NULL);
    AdwDialog *dialog = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window));
    g_assert_true(ADW_IS_ABOUT_DIALOG(dialog));
    g_assert_cmpstr(adw_about_dialog_get_application_icon(ADW_ABOUT_DIALOG(dialog)), ==, GEEZER_APP_ID);
    g_assert_cmpint(adw_about_dialog_get_license_type(ADW_ABOUT_DIALOG(dialog)), ==, GTK_LICENSE_GPL_3_0_ONLY);
    adw_dialog_force_close(dialog);
}

static void test_about(void) { run_display_fixture(check_about); }

static void test_playlist_album_link(void)
{ run_display_fixture(check_playlist_album_link); }

static GtkEditable *open_local_find(GtkWindow *window)
{
    GtkWidget *button = find_named(GTK_WIDGET(window), "local-find-button");
    g_assert_true(GTK_IS_BUTTON(button));
    g_assert_true(gtk_widget_get_mapped(button));
    g_assert_true(gtk_widget_is_sensitive(button));
    g_signal_emit_by_name(button, "clicked");
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    GtkWidget *entry = find_named(GTK_WIDGET(window), "local-find-entry");
    g_assert_true(GTK_IS_EDITABLE(entry));
    g_assert_true(gtk_widget_get_mapped(entry));
    g_assert_cmpstr(gtk_editable_get_text(GTK_EDITABLE(entry)), ==, "");
    return GTK_EDITABLE(entry);
}

static void wait_find_rows(GtkWindow *window, guint expected)
{
    GtkListView *list = GTK_LIST_VIEW(find_named(GTK_WIDGET(window), "browser-list"));
    GtkGridView *grid = GTK_GRID_VIEW(find_named(GTK_WIDGET(window), "browser-grid"));
    /* Allow a debounced edit and GTK binding to finish. An empty view may
     * detach its model; don't retain a borrowed model across a refilter. */
    gint64 deadline = g_get_monotonic_time() + 2 * G_TIME_SPAN_SECOND;
    guint count;
    do {
        gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
        GListModel *model = G_LIST_MODEL(gtk_list_view_get_model(list));
        if (!model) model = G_LIST_MODEL(gtk_grid_view_get_model(grid));
        count = model ? g_list_model_get_n_items(model) : 0;
    } while (count != expected && g_get_monotonic_time() < deadline);
    g_assert_cmpuint(count, ==, expected);
}

static void set_local_find(GtkWindow *window, GtkEditable *entry, const gchar *query, guint expected)
{
    gtk_editable_set_text(entry, query);
    wait_find_rows(window, expected);
}

static void assert_local_find_count(GtkWindow *window, guint matches, guint loaded)
{
    GtkWidget *label = find_named(GTK_WIDGET(window), "local-find-count");
    g_assert_true(GTK_IS_LABEL(label));
    g_assert_true(gtk_widget_get_mapped(label));
    g_autofree gchar *text = g_utf8_casefold(gtk_label_get_text(GTK_LABEL(label)), -1);
    g_assert_nonnull(strstr(text, "loaded"));
    if (!matches && strstr(text, "no match")) {
        g_autofree gchar *total = g_strdup_printf("\\b%u\\b", loaded);
        g_assert_true(g_regex_match_simple(total, text, 0, 0));
        return;
    }
    g_autofree gchar *counts = g_strdup_printf("\\b%u\\b.*\\b%u\\b", matches, loaded);
    g_assert_true(g_regex_match_simple(counts, text, 0, 0));
}

static void check_local_find_scope(GeezerApplication *app, GtkWindow *window)
{
    GeezerEntry tracks[] = {
        {.kind=GEEZER_ENTITY_TRACK, .title="Intro", .path="/track/1", .play_path="/track/1"},
        {.kind=GEEZER_ENTITY_TRACK, .title="Encore", .path="/track/2", .play_path="/track/2",
         .subtitle="Blue Quartet", .album="Winter Glass"}
    };
    GeezerListing listing = {.entries=tracks, .length=G_N_ELEMENTS(tracks), .playable=TRUE};
    CatalogueActions actions = {0};
    geezer_application_test_set_action_sink(app, catalogue_action, &actions);
    const gchar *paths[] = {"/loved", "/recents"}, *queries[] = {"QUAR", "glas"};
    for (guint i = 0; i < G_N_ELEMENTS(paths); ++i) {
        geezer_application_test_navigate(app, paths[i]);
        geezer_application_test_display_listing(app, &listing, paths[i]);
        g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(assert_browser_models(window, "list"))), ==, 2);
        GtkEditable *entry = open_local_find(window);
        guint calls = actions.calls;
        set_local_find(window, entry, queries[i], 1);
        assert_local_find_count(window, 1, 2);
        g_assert_cmpuint(actions.calls, ==, calls);
        g_signal_emit_by_name(find_named(GTK_WIDGET(window), "browser-list"), "activate", 0u);
        assert_listed_action(&actions, paths[i], "/track/2", 1);
    }
    /* Neither direct navigation nor Back restores the other page's query. */
    g_action_group_activate_action(G_ACTION_GROUP(app), "back", NULL);
    assert_ordered_page_action(&actions, "/loved", 2, 0, GEEZER_RELEASE_ORDER_RANK);
    geezer_application_test_display_listing(app, &listing, "/loved");
    g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(assert_browser_models(window, "list"))), ==, 2);
    open_local_find(window);

    const struct { const gchar *path, *order; } pages[] = {
        {"/flow", NULL}, {"/flow/Chill-2", NULL}, {"/radio/7", NULL}, {"/artist/7/radio", NULL},
        {"/search/track?q=fixture", "Relevance"}, {"/artist/7/top", "Popularity"}
    };
    for (guint i = 0; i < G_N_ELEMENTS(pages); ++i) {
        geezer_application_test_navigate(app, pages[i].path);
        geezer_application_test_display_listing(app, &listing, pages[i].path);
        assert_result_sort(window, pages[i].order, TRUE); /* Neither track has a date. */
        set_local_find(window, open_local_find(window), "enc", 1);
        assert_local_find_count(window, 1, 2);
    }
    /* A new page for the same artist has its own default; Back restores the previous choice. */
    GtkDropDown *sort = GTK_DROP_DOWN(find_named(GTK_WIDGET(window), "catalogue-sort"));
    choose_sort(sort, "A-Z");
    GeezerEntry artists[] = {
        {.kind=GEEZER_ENTITY_ARTIST, .title="Zulu", .path="/artist/9"},
        {.kind=GEEZER_ENTITY_ARTIST, .title="Alpha", .path="/artist/8"}
    };
    GeezerListing related = {.entries=artists, .length=G_N_ELEMENTS(artists)};
    geezer_application_test_navigate(app, "/artist/7/related");
    geezer_application_test_display_listing(app, &related, "/artist/7/related");
    assert_result_sort(window, "Relevance", FALSE);
    choose_sort(sort, "A-Z");
    g_signal_emit_by_name(find_named(GTK_WIDGET(window), "browser-grid"), "activate", 0u);
    assert_string_action(&actions, "browse", "/artist/8");
    g_action_group_activate_action(G_ACTION_GROUP(app), "back", NULL);
    geezer_application_test_display_listing(app, &listing, "/artist/7/top");
    g_assert_cmpuint(gtk_drop_down_get_selected(sort), ==, sort_option(sort, "A-Z"));
    geezer_application_test_display_listing(app, NULL, NULL);
    geezer_application_test_set_action_sink(app, NULL, NULL);
    g_clear_pointer(&actions.target, g_variant_unref);
    g_free(actions.name);
}

static void check_local_find_grids(GeezerApplication *app, GtkWindow *window)
{
    GeezerEntry albums[] = {
        {.kind=GEEZER_ENTITY_ALBUM, .path="/album/21", .title="Dusk", .subtitle="Other Artist"},
        {.kind=GEEZER_ENTITY_ALBUM, .path="/album/22", .title="Dawn", .subtitle="Silver Quartet"}
    };
    GeezerEntry artists[] = {
        {.kind=GEEZER_ENTITY_ARTIST, .path="/artist/31", .title="Quartet"},
        {.kind=GEEZER_ENTITY_ARTIST, .path="/artist/32", .title="Silver Band"}
    };
    const struct { const gchar *path, *query; GeezerEntry *entries; } cases[] = {
        {"/albums", "quar", albums}, {"/artists", "sil", artists}
    };
    CatalogueActions actions = {0};
    geezer_application_test_set_action_sink(app, catalogue_action, &actions);
    GeezerListing listing = {.length=2};
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        listing.entries = cases[i].entries;
        geezer_application_test_display_listing(app, &listing, cases[i].path);
        GtkEditable *entry = open_local_find(window);
        set_local_find(window, entry, cases[i].query, 1);
        assert_local_find_count(window, 1, 2);
        assert_browser_models(window, "grid");
        g_signal_emit_by_name(find_named(GTK_WIDGET(window), "browser-grid"), "activate", 0u);
        assert_string_action(&actions, "browse", listing.entries[1].path);
        set_local_find(window, entry, "", 2);
    }
    geezer_application_test_display_listing(app, NULL, NULL);
    geezer_application_test_set_action_sink(app, NULL, NULL);
    g_clear_pointer(&actions.target, g_variant_unref);
    g_free(actions.name);
}

static void check_local_find_artist(GeezerApplication *app, GtkWindow *window)
{
    GeezerEntry tracks[6];
    gchar paths[G_N_ELEMENTS(tracks)][16];
    for (guint i = 0; i < G_N_ELEMENTS(tracks); ++i) {
        g_snprintf(paths[i], sizeof paths[i], "/track/%u", i + 1);
        tracks[i] = (GeezerEntry){.kind=GEEZER_ENTITY_TRACK, .path=paths[i], .play_path=paths[i],
            .title=i == 5 ? "Night train" : "Matinee"};
    }
    GeezerEntry releases[] = {
        {.kind=GEEZER_ENTITY_ALBUM, .release_kind=GEEZER_RELEASE_ALBUM, .path="/album/1", .title="Night shift"},
        {.kind=GEEZER_ENTITY_ALBUM, .release_kind=GEEZER_RELEASE_ALBUM, .path="/album/2", .title="Noon"},
        {.kind=GEEZER_ENTITY_ALBUM, .release_kind=GEEZER_RELEASE_SINGLE, .path="/album/3", .title="Night air"},
        {.kind=GEEZER_ENTITY_ALBUM, .release_kind=GEEZER_RELEASE_EP, .path="/album/4", .title="Morning"}
    };
    GeezerListing artist = {.kind=GEEZER_ENTITY_ARTIST, .title="Ensemble", .top_path="/artist/7/top",
        .playable=TRUE, .play_path="/artist/7/top", .entries=tracks, .length=G_N_ELEMENTS(tracks),
        .releases=releases, .releases_length=G_N_ELEMENTS(releases)};
    geezer_application_test_display_listing(app, &artist, "/artist/7");
    GtkEditable *entry = open_local_find(window);
    for (guint expanded = 0; expanded < 2; ++expanded) {
        GtkWidget *top = find_named(GTK_WIDGET(window), "artist-top-tracks");
        GtkWidget *toggle = find_named(GTK_WIDGET(window), "artist-tracks-toggle");
        if (expanded) g_signal_emit_by_name(toggle, "clicked");
        guint shown = expanded ? 6 : 5;
        g_assert_cmpuint(visible_child_count(top), ==, shown);
        gtk_editable_set_text(entry, "niGh");
        gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
        assert_local_find_count(window, 3, 10);
        assert_browser_models(window, "artist");
        g_assert_cmpuint(visible_child_count(top), ==, 1);
        g_assert_nonnull(find_track_row(visible_sibling(gtk_widget_get_first_child(top)), "Night train"));
        GtkWidget *groups = find_named(GTK_WIDGET(window), "artist-releases");
        g_assert_cmpuint(visible_child_count(groups), ==, 2);
        assert_card_path(assert_release_group(groups, 0, "Albums", 1), 0, "/album/1");
        assert_card_path(assert_release_group(groups, 1, "Singles", 1), 0, "/album/3");
        gtk_editable_set_text(entry, "");
        gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
        g_assert_cmpuint(visible_child_count(top), ==, shown);
        gtk_test_accessible_assert_state(toggle, GTK_ACCESSIBLE_STATE_EXPANDED, expanded != 0);
        artist_groups(window, 3);
        assert_release_group(groups, 0, "Albums", 2);
    }
    geezer_application_test_display_listing(app, NULL, NULL);
}

static void check_local_find_album(GeezerApplication *app, GtkWindow *window)
{
    GeezerArtistCredit credits[] = {{.name="Lead", .path="/artist/1"}, {.name="Élodie", .path="/artist/2"}};
    GeezerEntry tracks[] = {
        {.kind=GEEZER_ENTITY_TRACK, .title="Intro", .path="/track/1", .play_path="/track/1", .disk_number=1},
        {.kind=GEEZER_ENTITY_TRACK, .title="Zulu Night-Sky", .path="/track/2", .play_path="/track/2", .disk_number=1, .track_number=8},
        {.kind=GEEZER_ENTITY_TRACK, .title="Interlude", .path="/track/3", .play_path="/track/3", .disk_number=2},
        {.kind=GEEZER_ENTITY_TRACK, .title="Alpha Night-Sky", .path="/track/2", .play_path="/track/2", .disk_number=3, .track_number=1,
         .subtitle="Lead", .artists=credits, .n_artists=G_N_ELEMENTS(credits), .artists_known=TRUE},
        {.kind=GEEZER_ENTITY_TRACK, .title="Skyline", .path="/track/4", .play_path="/track/4", .disk_number=3}
    };
    GeezerListing album = {.kind=GEEZER_ENTITY_ALBUM, .play_path="/album/7", .title="Three disks", .playable=TRUE,
        .local_snapshot=TRUE, .album_multiple_disks=TRUE, .entries=tracks, .length=G_N_ELEMENTS(tracks)};
    CatalogueActions actions = {0};
    geezer_application_test_set_action_sink(app, catalogue_action, &actions);
    geezer_application_test_display_listing(app, &album, album.play_path);
    GtkEditable *entry = open_local_find(window);
    GtkWidget *list = find_named(GTK_WIDGET(window), "browser-list");
    set_local_find(window, entry, "sK niG", 2); /* Reversed token prefixes, not a literal substring. */
    GListModel *model = G_LIST_MODEL(assert_browser_models(window, "list"));
    assert_disk_section(model, 0, 0, 1);
    assert_disk_section(model, 1, 1, 2);
    g_assert_nonnull(find_disk_heading(list, "Disk 1"));
    g_assert_null(find_disk_heading(list, "Disk 2"));
    g_assert_nonnull(find_disk_heading(list, "Disk 3"));
    for (guint i = 0; i < 2; ++i) {
        guint source = 1 + 2 * i;
        g_autoptr(GObject) row = g_list_model_get_item(model, i);
        assert_row_snapshot(row, album.play_path, tracks[source].title, source, i);
        GtkWidget *widget = find_track_row(list, tracks[source].title);
        g_assert_nonnull(widget);
        assert_album_number(widget, tracks[source].track_number);
    }
    set_local_find(window, entry, "éLO", 1); /* Only in the second occurrence's guest credits. */
    g_signal_emit_by_name(list, "activate", 0u);
    assert_listed_action(&actions, album.play_path, "/track/2", 3);
    set_local_find(window, entry, "ight", 0); /* Inside a token, not its prefix. */
    set_local_find(window, entry, "", G_N_ELEMENTS(tracks));
    g_assert_nonnull(find_disk_heading(list, "Disk 2"));
    g_signal_emit_by_name(list, "activate", 2u);
    assert_listed_action(&actions, album.play_path, "/track/3", 2);
    geezer_application_test_display_listing(app, NULL, NULL);
    geezer_application_test_set_action_sink(app, NULL, NULL);
    g_clear_pointer(&actions.target, g_variant_unref);
    g_free(actions.name);
}

static void check_local_find_selection(GeezerApplication *app, GtkWindow *window)
{
    GeezerEntry tracks[] = {
        {.kind=GEEZER_ENTITY_TRACK, .title="Spare", .path="/track/7", .play_path="/track/7"},
        {.kind=GEEZER_ENTITY_TRACK, .title="Bright north", .path="/track/8", .play_path="/track/8"},
        {.kind=GEEZER_ENTITY_TRACK, .title="Interlude", .path="/track/9", .play_path="/track/9"},
        {.kind=GEEZER_ENTITY_TRACK, .title="Spare", .path="/track/7", .play_path="/track/7"},
        {.kind=GEEZER_ENTITY_TRACK, .title="Bright south", .path="/track/10", .play_path="/track/10"}
    };
    GeezerListing playlist = {.kind=GEEZER_ENTITY_PLAYLIST, .play_path="/playlist/7", .playable=TRUE,
        .entries=tracks, .length=G_N_ELEMENTS(tracks)};
    CatalogueActions actions = {0};
    geezer_application_test_set_action_sink(app, catalogue_action, &actions);
    geezer_application_test_display_listing(app, &playlist, playlist.play_path);
    GtkEditable *entry = open_local_find(window);
    GActionGroup *group = G_ACTION_GROUP(app);
    g_action_group_change_action_state(group, "select", g_variant_new_boolean(TRUE));
    g_action_group_activate_action(group, "select-none", NULL);
    GtkSelectionModel *model = assert_browser_models(window, "list");
    g_assert_true(gtk_selection_model_select_item(model, 3, FALSE)); /* Second copy only. */
    g_assert_true(gtk_selection_model_select_item(model, 2, FALSE));
    assert_selected_rows(model, (const guint[]){2, 3}, 2);
    set_local_find(window, entry, "bri", 2);
    GtkLabel *selected = GTK_LABEL(find_named(GTK_WIDGET(window), "selection-count"));
    g_assert_cmpstr(gtk_label_get_text(selected), ==, "2 selected · 2 hidden");
    assert_selected_rows(assert_browser_models(window, "list"), NULL, 0);
    g_action_group_activate_action(group, "select-all", NULL);
    assert_selected_rows(assert_browser_models(window, "list"), (const guint[]){0, 1}, 2);
    g_action_group_activate_action(group, "selection-append", NULL);
    const gchar *paths[] = {"/track/8", "/track/9", "/track/7", "/track/10"};
    assert_batch_action(&actions, "queue-append", paths, G_N_ELEMENTS(paths));
    guint64 batch = geezer_application_test_selection_batch(app);
    g_assert_cmpuint(batch, !=, 0);
    geezer_application_test_selection_batch_finished(app, batch, FALSE);
    set_local_find(window, entry, "", G_N_ELEMENTS(tracks));
    assert_selected_rows(assert_browser_models(window, "list"), (const guint[]){1, 2, 3, 4}, 4);
    geezer_application_test_display_listing(app, NULL, NULL);
    geezer_application_test_set_action_sink(app, NULL, NULL);
    g_clear_pointer(&actions.target, g_variant_unref);
    g_free(actions.name);
}

static void check_local_find_sorted_grid_selection(GeezerApplication *app, GtkWindow *window)
{
    GeezerEntry albums[] = {
        {.kind=GEEZER_ENTITY_ALBUM, .title="Cedar", .path="/album/1", .play_path="/album/1"},
        {.kind=GEEZER_ENTITY_ALBUM, .title="Zulu live", .path="/album/2", .play_path="/album/2"},
        {.kind=GEEZER_ENTITY_ALBUM, .title="Bravo", .path="/album/3", .play_path="/album/3"},
        {.kind=GEEZER_ENTITY_ALBUM, .title="Alpha live", .path="/album/4", .play_path="/album/4"}
    };
    GeezerListing listing = {.entries=albums, .length=G_N_ELEMENTS(albums)};
    CatalogueActions actions = {0};
    geezer_application_test_set_action_sink(app, catalogue_action, &actions);
    geezer_application_test_display_listing(app, &listing, "/albums");
    choose_sort(GTK_DROP_DOWN(find_named(GTK_WIDGET(window), "catalogue-sort")), "A-Z (album)");
    GtkEditable *entry = open_local_find(window);
    GActionGroup *group = G_ACTION_GROUP(app);
    g_action_group_activate_action(group, "select-none", NULL);
    g_assert_true(gtk_selection_model_select_item(assert_browser_models(window, "grid"), 1, FALSE)); /* Bravo */
    set_local_find(window, entry, "live", 2);
    assert_selected_rows(assert_browser_models(window, "grid"), NULL, 0);
    g_action_group_activate_action(group, "select-all", NULL);
    assert_selected_rows(assert_browser_models(window, "grid"), (const guint[]){0, 1}, 2);
    GtkLabel *count = GTK_LABEL(find_named(GTK_WIDGET(window), "selection-count"));
    g_assert_cmpstr(gtk_label_get_text(count), ==, "3 selected · 1 hidden");
    g_action_group_activate_action(group, "selection-append", NULL);
    /* The hidden Bravo is between the visible matches, not first, last, or in provider order. */
    assert_batch_action(&actions, "queue-append", (const gchar *[]){"/album/4", "/album/3", "/album/2"}, 3);
    geezer_application_test_selection_batch_finished(app, geezer_application_test_selection_batch(app), TRUE);
    geezer_application_test_display_listing(app, NULL, NULL);
    geezer_application_test_set_action_sink(app, NULL, NULL);
    g_clear_pointer(&actions.target, g_variant_unref);
    g_free(actions.name);
}

/* Native input is opt-in and confined to the named private Wayland display and
 * its own session bus. Mutter creates virtual input devices; no synthesized GTK
 * signals, physical input devices, or account are needed.
 * In the docs/TESTING.md private Mutter recipe, set GEEZER_TEST_PRIVATE_MUTTER=1
 * on the test process (e.g. test_gui -p /gui/preferences/equaliser/scroll-input). */
#define FIND_MUTTER "org.gnome.Mutter.RemoteDesktop"
static GVariant *find_mutter_call(GDBusConnection *bus, const gchar *session, const gchar *method, GVariant *args)
{
    g_autoptr(GError) error = NULL;
    GVariant *reply = g_dbus_connection_call_sync(bus, FIND_MUTTER,
        session ? session : "/org/gnome/Mutter/RemoteDesktop", session ? FIND_MUTTER ".Session" : FIND_MUTTER,
        method, args, NULL, G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(reply);
    return reply;
}

static void find_key_state(GDBusConnection *bus, const gchar *session, guint keysym, gboolean pressed)
{
    g_variant_unref(find_mutter_call(bus, session, "NotifyKeyboardKeysym", g_variant_new("(ub)", keysym, pressed)));
}

static void find_send_key(GDBusConnection *bus, const gchar *session, guint keysym)
{
    find_key_state(bus, session, keysym, TRUE);
    find_key_state(bus, session, keysym, FALSE);
}

static void aim_at_widget(GDBusConnection *bus, const gchar *session, GtkWidget *root, GtkWidget *widget)
{
    graphene_rect_t bounds;
    g_assert_true(gtk_widget_compute_bounds(widget, root, &bounds));
    g_variant_unref(find_mutter_call(bus, session, "NotifyPointerMotionRelative", g_variant_new("(dd)",
        -2.0 * gtk_widget_get_width(root), -2.0 * gtk_widget_get_height(root))));
    g_variant_unref(find_mutter_call(bus, session, "NotifyPointerMotionRelative", g_variant_new("(dd)",
        bounds.origin.x + 0.5 * bounds.size.width, bounds.origin.y + 0.5 * bounds.size.height)));
}

static void private_mutter_point_at(GDBusConnection *bus, const gchar *session, GtkWindow *window, GtkWidget *widget)
{
    /* Wayland doesn't give clients a global window origin. On our one virtual
     * monitor, fullscreen and clamping to its corner give a common origin. */
    gtk_window_fullscreen(window);
    while (!gtk_window_is_fullscreen(window)) g_main_context_iteration(NULL, TRUE);
    GtkWidget *root = GTK_WIDGET(window);
    GtkEventController *motion = gtk_event_controller_motion_new();
    gtk_widget_add_controller(widget, motion);
    gint64 deadline = g_get_monotonic_time() + 2 * G_TIME_SPAN_SECOND;
    /* Mutter can still be moving the fullscreen surface after GTK knows its
     * final allocation. Aim again on the next frame until GTK confirms the hit. */
    do {
        gtk_test_widget_wait_for_draw(root);
        aim_at_widget(bus, session, root, widget);
        gtk_test_widget_wait_for_draw(root);
    } while (!gtk_event_controller_motion_contains_pointer(GTK_EVENT_CONTROLLER_MOTION(motion)) && g_get_monotonic_time() < deadline);
    g_assert_true(gtk_event_controller_motion_contains_pointer(GTK_EVENT_CONTROLLER_MOTION(motion)));
    gtk_widget_remove_controller(widget, motion);
}

static void find_click_widget(GDBusConnection *bus, const gchar *session, GtkWindow *window, GtkWidget *widget)
{
    private_mutter_point_at(bus, session, window, widget);
    /* Mutter's button argument is an evdev code (BTN_LEFT), not GDK_BUTTON_PRIMARY. */
    g_variant_unref(find_mutter_call(bus, session, "NotifyPointerButton", g_variant_new("(ib)", 0x110, TRUE)));
    g_variant_unref(find_mutter_call(bus, session, "NotifyPointerButton", g_variant_new("(ib)", 0x110, FALSE)));
}

static void find_key_delivered(GtkEventControllerKey *controller G_GNUC_UNUSED, guint key, guint code G_GNUC_UNUSED,
                               GdkModifierType state G_GNUC_UNUSED, guint *last)
{ *last = key; }

static GtkWidget *find_sidebar_row(GtkWindow *window, const gchar *path)
{
    GtkWidget *sidebar = find_css_class(GTK_WIDGET(window), "navigation-sidebar");
    g_assert_true(GTK_IS_LIST_BOX(sidebar));
    GtkWidget *row = gtk_widget_get_first_child(sidebar);
    while (row && g_strcmp0(g_object_get_data(G_OBJECT(row), "path"), path)) row = gtk_widget_get_next_sibling(row);
    g_assert_true(GTK_IS_LIST_BOX_ROW(row));
    g_assert_true(gtk_widget_get_mapped(row));
    return row;
}

static void check_artist_card_typing(GeezerApplication *app, GtkWindow *window, GDBusConnection *bus,
                                     const gchar *session, guint *last)
{
    CatalogueActions actions = {0};
    geezer_application_test_set_action_sink(app, intercept_page_load, &actions);
    GeezerEntry card = {.kind=GEEZER_ENTITY_ARTIST, .title="Ensemble", .path="/artist/7", .play_path="/artist/7/top"};
    GeezerListing artists = {.entries=&card, .length=1};
    find_click_widget(bus, session, window, find_sidebar_row(window, "/artists"));
    while (!actions.calls) g_main_context_iteration(NULL, TRUE);
    assert_ordered_page_action(&actions, "/artists", 0, 0, GEEZER_RELEASE_ORDER_RANK);
    geezer_application_test_display_listing(app, &artists, "/artists");
    wait_find_rows(window, 1);
    GtkWidget *open = find_named(find_named(GTK_WIDGET(window), "browser-grid"), "card-open-button");
    g_assert_true(GTK_IS_BUTTON(open));
    guint calls = actions.calls;
    find_click_widget(bus, session, window, open);
    while (actions.calls == calls) g_main_context_iteration(NULL, TRUE);
    assert_ordered_page_action(&actions, card.path, 0, 0, GEEZER_RELEASE_ORDER_RANK);

    GeezerEntry tracks[] = {
        {.kind=GEEZER_ENTITY_TRACK, .title="Noon", .path="/track/71", .play_path="/track/71"},
        {.kind=GEEZER_ENTITY_TRACK, .title="Night train", .path="/track/72", .play_path="/track/72"}
    };
    GeezerEntry releases[] = {
        {.kind=GEEZER_ENTITY_ALBUM, .release_kind=GEEZER_RELEASE_ALBUM, .title="Night sky", .path="/album/73"},
        {.kind=GEEZER_ENTITY_ALBUM, .release_kind=GEEZER_RELEASE_SINGLE, .title="Matinee", .path="/album/74"}
    };
    GeezerListing detail = {.kind=GEEZER_ENTITY_ARTIST, .title=card.title, .top_path=card.play_path,
        .play_path=card.play_path, .playable=TRUE, .entries=tracks, .length=G_N_ELEMENTS(tracks),
        .releases=releases, .releases_length=G_N_ELEMENTS(releases)};
    geezer_application_test_display_listing(app, &detail, card.path);
    GtkWidget *local = find_named(GTK_WIDGET(window), "local-find-entry");
    GtkEditable *global = GTK_EDITABLE(find_named(GTK_WIDGET(window), "search-entry"));
    g_autofree gchar *before = g_strdup(gtk_editable_get_text(global));
    g_assert_false(gtk_widget_get_mapped(local));
    /* The focused card has been detached. Don't focus a replacement widget:
     * the page reached by that click must receive the very next printable key. */
    find_send_key(bus, session, GDK_KEY_n);
    find_send_key(bus, session, GDK_KEY_i);
    while (*last != GDK_KEY_i) g_main_context_iteration(NULL, TRUE);
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_assert_cmpstr(gtk_editable_get_text(global), ==, before);
    g_assert_cmpstr(gtk_editable_get_text(GTK_EDITABLE(local)), ==, "ni");
    g_assert_true(gtk_widget_get_mapped(local));
    assert_local_find_count(window, 2, 4);
    GtkWidget *top = find_named(GTK_WIDGET(window), "artist-top-tracks");
    g_assert_cmpuint(visible_child_count(top), ==, 1);
    g_assert_nonnull(find_track_row(visible_sibling(gtk_widget_get_first_child(top)), "Night train"));
    GtkWidget *groups = find_named(GTK_WIDGET(window), "artist-releases");
    g_assert_cmpuint(visible_child_count(groups), ==, 1);
    assert_card_path(assert_release_group(groups, 0, "Albums", 1), 0, "/album/73");

    find_send_key(bus, session, GDK_KEY_Escape);
    while (*last != GDK_KEY_Escape) g_main_context_iteration(NULL, TRUE);
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_assert_false(gtk_widget_get_mapped(local));
    g_assert_cmpstr(gtk_editable_get_text(GTK_EDITABLE(local)), ==, "");
    g_assert_cmpuint(visible_child_count(top), ==, 2);
    assert_card_path(assert_release_group(artist_groups(window, 2), 1, "Singles", 1), 0, "/album/74");
    g_assert_cmpuint(actions.calls, ==, calls + 1);
    geezer_application_test_display_listing(app, NULL, NULL);
    geezer_application_test_set_action_sink(app, NULL, NULL);
    g_clear_pointer(&actions.target, g_variant_unref);
    g_free(actions.name);
}

typedef enum { FIND_SIDEBAR, FIND_HOME_ALBUM, FIND_SEARCH_ARTIST, FIND_KEEP_GLOBAL } FindKeyboardCase;
static FindKeyboardCase keyboard_case; /* Each opted-in case runs in its own child. */

static gboolean find_focus_within(GtkWindow *window, GtkWidget *widget)
{
    GtkWidget *focus = gtk_window_get_focus(window);
    return focus && (focus == widget || gtk_widget_is_ancestor(focus, widget));
}

static void check_overview_card_typing(GeezerApplication *app, GtkWindow *window, GDBusConnection *bus,
                                       const gchar *session)
{
    gboolean artist = keyboard_case == FIND_SEARCH_ARTIST, keep_global = keyboard_case == FIND_KEEP_GLOBAL;
    GeezerEntry card = artist ? (GeezerEntry){.kind=GEEZER_ENTITY_ARTIST, .title="Ensemble",
        .path="/artist/7", .play_path="/artist/7/top"} : (GeezerEntry){.kind=GEEZER_ENTITY_ALBUM,
        .title="Debut", .path="/album/3", .play_path="/album/3"};
    GeezerEntry tracks[] = {
        {.kind=GEEZER_ENTITY_TRACK, .title="Noon", .path="/track/1", .play_path="/track/1"},
        {.kind=GEEZER_ENTITY_TRACK, .title="Night train", .path="/track/2", .play_path="/track/2"}
    };
    GeezerListing source = {.entries=&card, .length=1, .search_all=artist};
    GeezerListing detail = {.kind=card.kind, .title=card.title, .playable=TRUE, .play_path=card.play_path,
        .top_path=artist ? card.play_path : NULL, .entries=tracks, .length=G_N_ELEMENTS(tracks)};
    const gchar *path = artist ? "/search/all?q=fixture" : "/";
    CatalogueActions actions = {0};
    geezer_application_test_set_action_sink(app, intercept_page_load, &actions);
    geezer_application_test_navigate(app, path);
    geezer_application_test_display_listing(app, &source, path);
    GtkWidget *section = find_named(GTK_WIDGET(window), artist ? "search-section-artists" : "home-recent-albums");
    g_assert_nonnull(section);
    GtkWidget *open = find_named(section, "card-open-button");
    g_assert_true(GTK_IS_BUTTON(open));
    guint calls = actions.calls;
    find_click_widget(bus, session, window, open);
    while (actions.calls == calls) g_main_context_iteration(NULL, TRUE);
    assert_ordered_page_action(&actions, card.path, 0, 0, GEEZER_RELEASE_ORDER_RANK);
    GtkWidget *global = find_named(GTK_WIDGET(window), "search-entry");
    GtkWidget *local = find_named(GTK_WIDGET(window), "local-find-entry");
    if (keep_global) {
        find_click_widget(bus, session, window, global);
        while (!find_focus_within(window, global)) g_main_context_iteration(NULL, TRUE);
    }
    geezer_application_test_display_listing(app, &detail, card.path);
    GtkStack *stack = GTK_STACK(find_named(GTK_WIDGET(window), "browser-stack"));
    g_assert_cmpstr(gtk_stack_get_visible_child_name(stack), ==, artist ? "artist" : "list");
    g_assert_false(gtk_widget_get_mapped(local));
    /* No grab_focus or explicit Find after replacing the clicked card. */
    find_send_key(bus, session, GDK_KEY_n);
    find_send_key(bus, session, GDK_KEY_i);
    GtkEditable *recipient = GTK_EDITABLE(keep_global ? global : local);
    gint64 deadline = g_get_monotonic_time() + 2 * G_TIME_SPAN_SECOND;
    while (strcmp(gtk_editable_get_text(recipient), "ni") && g_get_monotonic_time() < deadline)
        gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_assert_cmpstr(gtk_editable_get_text(recipient), ==, "ni");
    if (keep_global) {
        g_assert_true(find_focus_within(window, global));
        g_assert_false(gtk_widget_get_mapped(local));
    } else {
        g_assert_cmpstr(gtk_editable_get_text(GTK_EDITABLE(global)), ==, artist ? "fixture" : "");
        assert_local_find_count(window, 1, 2);
    }
    g_assert_cmpuint(actions.calls, ==, calls + 1);
    geezer_application_test_display_listing(app, NULL, NULL);
    geezer_application_test_set_action_sink(app, NULL, NULL);
    g_clear_pointer(&actions.target, g_variant_unref);
    g_free(actions.name);
}

static void check_local_find_sidebar_keyboard(GeezerApplication *app, GtkWindow *window, GDBusConnection *bus,
                                             const gchar *session)
{
    /* Observe delivery, not handling: commit the delayed listing only after
     * both printable keys have actually traversed GTK on the outgoing page. */
    guint last = 0;
    GtkEventController *observer = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(observer, GTK_PHASE_CAPTURE);
    g_signal_connect(observer, "key-released", G_CALLBACK(find_key_delivered), &last);
    gtk_widget_add_controller(GTK_WIDGET(window), observer);
    CatalogueActions actions = {0};
    geezer_application_test_set_action_sink(app, catalogue_action, &actions);
    GeezerEntry tracks[] = {
        {.kind=GEEZER_ENTITY_TRACK, .title="Interlude", .path="/track/1", .play_path="/track/1"},
        {.kind=GEEZER_ENTITY_TRACK, .title="Quiet night", .path="/track/2", .play_path="/track/2"}
    };
    GeezerEntry albums[] = {
        {.kind=GEEZER_ENTITY_ALBUM, .title="Snow", .subtitle="Duo", .path="/album/3", .play_path="/album/3"},
        {.kind=GEEZER_ENTITY_ALBUM, .title="Rain", .subtitle="Trio", .path="/album/5", .play_path="/album/5"},
        {.kind=GEEZER_ENTITY_ALBUM, .title="Ice", .subtitle="Quartet", .path="/album/4", .play_path="/album/4"}
    };
    GeezerListing pages[] = {
        {.playable=TRUE, .entries=tracks, .length=G_N_ELEMENTS(tracks)},
        {.entries=albums, .length=2, .saved_total=G_N_ELEMENTS(albums), .has_more=TRUE}
    };
    const gchar *routes[] = {"/loved", "/albums"};
    for (guint i = 0; i < G_N_ELEMENTS(routes); ++i) {
        GtkWidget *row = find_sidebar_row(window, routes[i]);
        guint calls = actions.calls;
        if (!i) find_click_widget(bus, session, window, row);
        else {
            g_assert_true(gtk_widget_grab_focus(row));
            g_assert_true(gtk_window_get_focus(window) == row);
            find_send_key(bus, session, GDK_KEY_Return);
        }
        while (actions.calls == calls) g_main_context_iteration(NULL, TRUE);
        assert_ordered_page_action(&actions, routes[i], 0, 0, GEEZER_RELEASE_ORDER_RANK);
        if (!i) geezer_application_test_display_listing(app, &pages[i], routes[i]);
        last = 0;
        find_send_key(bus, session, GDK_KEY_q);
        find_send_key(bus, session, GDK_KEY_u);
        while (last != GDK_KEY_u) g_main_context_iteration(NULL, TRUE);
        if (i) geezer_application_test_display_listing(app, &pages[i], routes[i]);
        wait_find_rows(window, 1);
        GtkWidget *entry = find_named(GTK_WIDGET(window), "local-find-entry");
        g_assert_true(gtk_widget_get_mapped(entry));
        g_assert_cmpstr(gtk_editable_get_text(GTK_EDITABLE(entry)), ==, "qu");
        assert_local_find_count(window, 1, i ? G_N_ELEMENTS(albums) : G_N_ELEMENTS(tracks));
        GListModel *model = G_LIST_MODEL(assert_browser_models(window, i ? "grid" : "list"));
        g_autoptr(GObject) match = g_list_model_get_item(model, 0);
        g_autoptr(GVariant) snapshot = geezer_application_test_row_snapshot(match);
        const gchar *path;
        g_variant_get_child(snapshot, 2, "&s", &path);
        g_assert_cmpstr(path, ==, i ? albums[2].path : tracks[1].path);
        g_assert_cmpuint(actions.calls, ==, calls + 1);
        find_send_key(bus, session, GDK_KEY_Escape);
        wait_find_rows(window, 2);
        g_assert_false(gtk_widget_get_mapped(entry));
        if (i) continue;

        /* Exercise GTK's focused controls, not just the catalogue key handler. */
        g_action_group_activate_action(G_ACTION_GROUP(app), "select-all", NULL);
        gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
        GtkWidget *track = find_track_row(find_named(GTK_WIDGET(window), "browser-list"), tracks[0].title);
        g_assert_nonnull(track);
        GtkWidget *check = find_named(track, "catalogue-select-item");
        g_assert_true(GTK_IS_CHECK_BUTTON(check));
        g_assert_true(gtk_check_button_get_active(GTK_CHECK_BUTTON(check)));
        g_assert_true(gtk_widget_grab_focus(check));
        find_send_key(bus, session, GDK_KEY_space);
        while (last != GDK_KEY_space) g_main_context_iteration(NULL, TRUE);
        g_assert_true(selection_mode(app));
        assert_selected_rows(assert_browser_models(window, "list"), (const guint[]){1}, 1);
        g_assert_false(gtk_widget_get_mapped(entry));
        g_assert_cmpuint(actions.calls, ==, calls + 1);

        GtkWidget *append = find_named(GTK_WIDGET(window), "selection-append");
        g_assert_true(gtk_widget_grab_focus(append));
        calls = actions.calls;
        find_send_key(bus, session, GDK_KEY_Return);
        gint64 deadline = g_get_monotonic_time() + 2 * G_TIME_SPAN_SECOND;
        while (actions.calls == calls && g_get_monotonic_time() < deadline)
            gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
        g_assert_cmpuint(actions.calls, ==, calls + 1);
        assert_batch_action(&actions, "queue-append", (const gchar *[]){tracks[1].play_path}, 1);
        guint64 batch = geezer_application_test_selection_batch(app);
        g_assert_cmpuint(batch, !=, 0);
        g_assert_true(selection_mode(app));
        geezer_application_test_selection_batch_finished(app, batch, TRUE);
        g_assert_false(selection_mode(app));
    }
    GtkWidget *local = find_named(GTK_WIDGET(window), "local-find-entry");
    GtkWidget *grid = find_named(GTK_WIDGET(window), "browser-grid");
    GtkWidget *play = find_named(grid, "card-play-button");
    g_assert_true(GTK_IS_BUTTON(play));
    g_assert_true(gtk_widget_grab_focus(play));
    g_autoptr(GVariant) target = g_variant_ref(gtk_actionable_get_action_target_value(GTK_ACTIONABLE(play)));
    const guint keys[] = {GDK_KEY_space, GDK_KEY_Return};
    for (guint i = 0; i < G_N_ELEMENTS(keys); ++i) {
        guint calls = actions.calls;
        g_assert_true(gtk_window_get_focus(window) == play);
        find_send_key(bus, session, keys[i]);
        gint64 deadline = g_get_monotonic_time() + 2 * G_TIME_SPAN_SECOND;
        while (actions.calls == calls && g_get_monotonic_time() < deadline)
            gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
        g_assert_cmpuint(actions.calls, ==, calls + 1);
        assert_string_action(&actions, "play-path", g_variant_get_string(target, NULL));
        g_assert_false(gtk_widget_get_mapped(local));
    }

    GtkWidget *global = find_named(GTK_WIDGET(window), "search-entry");
    find_key_state(bus, session, GDK_KEY_Control_L, TRUE);
    find_send_key(bus, session, GDK_KEY_f);
    find_key_state(bus, session, GDK_KEY_Control_L, FALSE);
    find_send_key(bus, session, GDK_KEY_g);
    find_send_key(bus, session, GDK_KEY_o);
    while (last != GDK_KEY_o) g_main_context_iteration(NULL, TRUE);
    g_assert_true(find_focus_within(window, global));
    g_assert_cmpstr(gtk_editable_get_text(GTK_EDITABLE(global)), ==, "go");
    g_assert_cmpstr(gtk_editable_get_text(GTK_EDITABLE(local)), ==, "");
    g_assert_false(gtk_widget_get_mapped(local));
    wait_find_rows(window, 2);

    /* Return submits the focused search; navigation itself ends selection. */
    g_action_group_activate_action(G_ACTION_GROUP(app), "select-all", NULL);
    g_assert_true(selection_mode(app));
    g_assert_true(find_focus_within(window, global));
    guint calls = actions.calls;
    find_send_key(bus, session, GDK_KEY_Return);
    while (last != GDK_KEY_Return) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpuint(actions.calls, ==, calls + 1);
    assert_ordered_page_action(&actions, "/search/all?q=go", 0, 0, GEEZER_RELEASE_ORDER_RANK);
    GeezerListing results = {.search_all=TRUE, .entries=tracks, .length=G_N_ELEMENTS(tracks)};
    geezer_application_test_display_listing(app, &results, "/search/all?q=go");
    check_artist_card_typing(app, window, bus, session, &last);
    gtk_widget_remove_controller(GTK_WIDGET(window), observer);
    g_clear_pointer(&actions.target, g_variant_unref);
    g_free(actions.name);
}

static gchar *private_mutter_start(GtkWindow *window, GDBusConnection *bus)
{
    g_assert_cmpstr(g_getenv("GEEZER_TEST_PRIVATE_MUTTER"), ==, "1");
    g_assert_cmpstr(gdk_display_get_name(gtk_widget_get_display(GTK_WIDGET(window))), ==, "geezer-check");
    g_autoptr(GVariant) reply = find_mutter_call(bus, NULL, "CreateSession", NULL);
    gchar *session;
    g_variant_get(reply, "(o)", &session);
    g_variant_unref(find_mutter_call(bus, session, "Start", NULL));
    find_send_key(bus, session, GDK_KEY_Shift_L); /* Establish keyboard focus on a headless seat. */
    while (!gtk_window_is_active(window)) g_main_context_iteration(NULL, TRUE);
    return session;
}

static void check_find_keyboard(GeezerApplication *app, GtkWindow *window)
{
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    g_assert_nonnull(bus);
    g_autofree gchar *session = private_mutter_start(window, bus);
    if (keyboard_case == FIND_SIDEBAR) check_local_find_sidebar_keyboard(app, window, bus, session);
    else check_overview_card_typing(app, window, bus, session);
    g_variant_unref(find_mutter_call(bus, session, "Stop", NULL));
}

static void trap_gui_fixture_at(const gchar *path)
{
    const gchar *home = g_getenv("GEEZER_GUI_SESSION_FIXTURE");
    g_assert_cmpint(g_mkdir(home, 0700), ==, 0);
    g_test_trap_subprocess(path, 20 * G_USEC_PER_SEC, 0);
    remove_tree(home);
    g_test_trap_assert_passed();
}

static void trap_gui_fixture(void) { trap_gui_fixture_at(NULL); }

static void run_private_mutter_fixture(DisplayCheck check)
{
    if (g_strcmp0(g_getenv("GEEZER_TEST_PRIVATE_MUTTER"), "1")) {
        g_test_skip("Requires opt-in headless Mutter on its own session bus and geezer-check Wayland display");
        return;
    }
    if (g_test_subprocess()) {
        g_assert_true(require_gui_display()); /* An opted-in child must run, not skip. */
        run_display_fixture(check);
    } else {
        /* Stopping the virtual devices removes the headless seat's capabilities,
         * but GDK keeps the last input serial on its Wayland connection. Later
         * popovers on that connection try to grab the vanished keyboard. */
        trap_gui_fixture();
    }
}

static void assert_album_row_revealed(GtkWidget *row, guint track_number, gboolean playable)
{
    assert_album_number(row, track_number);
    GtkWidget *play = find_named(row, "track-play-button");
    g_assert_cmpint(play && gtk_widget_get_mapped(play), ==, playable);
    if (playable) assert_album_play_revealed(row, TRUE);
    else {
        GtkWidget *number = find_named(row, "album-track-number");
        g_assert_true(gtk_widget_get_mapped(number));
        g_assert_cmpfloat(gtk_widget_get_opacity(number), ==, 1);
    }
}

static void check_album_row_availability(GeezerApplication *app, GtkWindow *window)
{
    GeezerEntry tracks[] = {
        {.kind=GEEZER_ENTITY_TRACK, .title="Intro", .path="/track/1", .play_path="/track/1"},
        {.kind=GEEZER_ENTITY_TRACK, .title="Interlude", .path="/track/2", .play_path="/track/2",
         .track_number=17, .artist_path="/artist/7", .unavailable=TRUE},
        {.kind=GEEZER_ENTITY_TRACK, .title="Finale", .path="/track/3", .play_path="/track/3"}
    };
    GeezerListing album = {.kind=GEEZER_ENTITY_ALBUM, .title="Fixture album", .play_path="/album/7",
        .playable=TRUE, .entries=tracks, .length=G_N_ELEMENTS(tracks)};
    CatalogueActions actions = {0};
    geezer_application_test_set_action_sink(app, catalogue_action, &actions);
    g_autoptr(GDBusConnection) bus = NULL;
    g_autofree gchar *session = NULL;
    if (g_test_subprocess()) {
        bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
        g_assert_nonnull(bus);
        session = private_mutter_start(window, bus);
    }
    GtkWidget *list = find_named(GTK_WIDGET(window), "browser-list");
    for (guint refresh = 0; refresh < 2; ++refresh) {
        /* Refresh the same provider occurrence; only its availability changes. */
        if (refresh) tracks[1].unavailable = FALSE;
        gboolean playable = !tracks[1].unavailable;
        geezer_application_test_display_listing(app, &album, album.play_path);
        wait_find_rows(window, G_N_ELEMENTS(tracks));
        GtkWidget *row = find_track_row(list, "Interlude");
        g_assert_true(GTK_IS_BOX(row));
        if (bus) {
            /* Focus also reveals Play. Keep it outside the row throughout hover. */
            GtkWidget *search = find_named(GTK_WIDGET(window), "search-entry");
            g_assert_true(gtk_widget_grab_focus(search));
            private_mutter_point_at(bus, session, window, row);
            assert_album_row_revealed(row, 17, playable);
            private_mutter_point_at(bus, session, window, search);
            if (playable) assert_album_play_revealed(row, FALSE);
            continue;
        }
        GtkWidget *intro = find_track_row(list, "Intro");
        g_assert_nonnull(intro);
        g_assert_false(gtk_widget_has_css_class(intro, "dim-label"));
        g_assert_true(gtk_widget_grab_focus(find_named(intro, "track-play-button")));
        assert_album_row_revealed(intro, 1, TRUE);
        g_assert_cmpint(gtk_widget_has_css_class(row, "dim-label"), ==, !playable);
        g_assert_cmpint(!g_strcmp0(gtk_widget_get_tooltip_text(row), "Unavailable on Deezer"), ==, !playable);
        g_assert_true(gtk_widget_grab_focus(gtk_widget_get_parent(row)));
        assert_album_row_revealed(row, 17, playable);
        GMenuModel *menu = inspect_row_menu(GTK_MENU_BUTTON(find_named(row, "track-menu")));
        g_assert_cmpint(menu_has_action(menu, "app.play-listed"), ==, playable);
        g_assert_cmpint(menu_has_action(menu, "app.next-path"), ==, playable);
        g_assert_cmpint(menu_has_action(menu, "app.append-path"), ==, playable);
        assert_copy_link(menu, "/track/2");
        assert_track_mix(menu, playable ? "/mix/2" : NULL);

        /* The captured double-click and GtkListView's Enter activation dispatch independently. */
        graphene_rect_t title;
        g_assert_true(gtk_widget_compute_bounds(g_object_get_data(G_OBJECT(row), "title"), row, &title));
        gdouble x = title.origin.x + title.size.width / 2, y = title.origin.y + title.size.height / 2;
        g_autoptr(GtkEventController) click = named_controller(row, "catalogue-click", GTK_TYPE_GESTURE_CLICK);
        guint calls = actions.calls;
        g_signal_emit_by_name(click, "pressed", 1, x, y);
        g_signal_emit_by_name(click, "released", 1, x, y);
        assert_selected_rows(assert_browser_models(window, "list"), (const guint[]){1}, 1);
        g_assert_cmpuint(actions.calls, ==, calls);
        g_signal_emit_by_name(click, "pressed", 2, x, y);
        g_signal_emit_by_name(click, "released", 2, x, y);
        g_assert_cmpuint(actions.calls, ==, calls + playable);
        if (playable) assert_listed_action(&actions, album.play_path, tracks[1].path, 1);
        g_signal_emit_by_name(list, "activate", 1u);
        g_assert_cmpuint(actions.calls, ==, calls + 2 * playable);
        if (playable) {
            assert_listed_action(&actions, album.play_path, tracks[1].path, 1);
            break;
        }

        GtkEditable *find = open_local_find(window);
        set_local_find(window, find, "interlude", 1);
        g_assert_nonnull(find_track_row(list, "Interlude"));
        set_local_find(window, find, "", G_N_ELEMENTS(tracks));
        GActionGroup *group = G_ACTION_GROUP(app);
        g_action_group_activate_action(group, "select-all", NULL);
        assert_selected_rows(assert_browser_models(window, "list"), (const guint[]){0, 1, 2}, 3);
        const gchar *paths[] = {tracks[0].path, tracks[2].path};
        g_action_group_activate_action(group, "selection-next", NULL);
        assert_batch_action(&actions, "queue-next", paths, G_N_ELEMENTS(paths));
        geezer_application_test_selection_batch_finished(app, geezer_application_test_selection_batch(app), FALSE);
        g_action_group_activate_action(group, "selection-append", NULL);
        assert_batch_action(&actions, "queue-append", paths, G_N_ELEMENTS(paths));
        geezer_application_test_selection_batch_finished(app, geezer_application_test_selection_batch(app), TRUE);
    }
    if (bus) g_variant_unref(find_mutter_call(bus, session, "Stop", NULL));
    geezer_application_test_display_listing(app, NULL, NULL);
    geezer_application_test_set_action_sink(app, NULL, NULL);
    g_clear_pointer(&actions.target, g_variant_unref);
    g_free(actions.name);
}

static void test_album_row_availability(void) { run_display_fixture(check_album_row_availability); }
static void test_album_row_availability_hover(void) { run_private_mutter_fixture(check_album_row_availability); }

static void test_find_keyboard(gconstpointer data)
{
    keyboard_case = GPOINTER_TO_UINT(data);
    run_private_mutter_fixture(check_find_keyboard);
}

static void check_local_find_home(GeezerApplication *app, GtkWindow *window)
{
    GeezerEntry albums[] = {
        {.kind=GEEZER_ENTITY_ALBUM, .title="Daybreak", .subtitle="Silver Quartet", .path="/album/1"},
        {.kind=GEEZER_ENTITY_ALBUM, .title="Dusk", .path="/album/2"}
    };
    GeezerListing home = {.entries=albums, .length=G_N_ELEMENTS(albums)};
    geezer_application_test_display_listing(app, &home, "/");
    GtkEditable *entry = open_local_find(window);
    GtkWidget *page = find_named(GTK_WIDGET(window), "home-sections");
    GtkWidget *recent = find_named(page, "home-recent-albums");
    gtk_editable_set_text(entry, "quar");
    assert_local_find_count(window, 1, 5);
    g_assert_cmpuint(visible_child_count(page), ==, 1);
    g_assert_cmpuint(visible_child_count(recent), ==, 1);
    assert_card_path(GTK_FLOW_BOX(recent), 0, "/album/1");
    g_assert_true(gtk_widget_is_visible(find_named(page, "home-recents-link")));
    gtk_editable_set_text(entry, "mix");
    g_assert_true(gtk_widget_is_visible(find_named(page, "home-flow-play")));
    g_assert_false(gtk_widget_is_visible(recent));
    gtk_editable_set_text(entry, "rad");
    assert_local_find_count(window, 1, 5);
    g_assert_true(gtk_widget_is_visible(find_named(page, "home-radios-link")));
    g_assert_false(gtk_widget_is_visible(find_named(page, "home-genres-link")));
    gtk_editable_set_text(entry, "");
    assert_local_find_count(window, 5, 5);
    g_assert_cmpuint(visible_child_count(recent), ==, 2);
    assert_browser_models(window, "home");
    geezer_application_test_display_listing(app, NULL, NULL);
}

static void check_local_find_search_all(GeezerApplication *app, GtkWindow *window)
{
    GeezerEntry entries[] = {
        {.kind=GEEZER_ENTITY_TRACK, .title="Night train", .path="/track/1", .play_path="/track/1"},
        {.kind=GEEZER_ENTITY_ARTIST, .title="Night Quartet", .path="/artist/2"},
        {.kind=GEEZER_ENTITY_ALBUM, .title="Daybreak", .path="/album/3"},
        {.kind=GEEZER_ENTITY_PLAYLIST, .title="Set list", .subtitle="Night Curator", .path="/playlist/4"}
    };
    GeezerListing search = {.entries=entries, .length=G_N_ELEMENTS(entries), .search_all=TRUE};
    geezer_application_test_display_listing(app, &search, "/search/all?q=fixture");
    GtkEditable *entry = open_local_find(window);
    GtkWidget *page = find_named(GTK_WIDGET(window), "search-overview");
    gtk_editable_set_text(entry, "nig");
    assert_local_find_count(window, 3, 4);
    g_assert_cmpuint(visible_child_count(page), ==, 3);
    g_assert_false(gtk_widget_is_visible(find_named(page, "search-see-all-albums")));
    gtk_editable_set_text(entry, "cur");
    assert_local_find_count(window, 1, 4);
    g_assert_cmpuint(visible_child_count(page), ==, 1);
    g_assert_true(gtk_widget_is_visible(find_named(page, "search-see-all-playlists")));
    gtk_editable_set_text(entry, "absent");
    assert_local_find_count(window, 0, 4);
    g_assert_cmpuint(visible_child_count(page), ==, 0);
    gtk_editable_set_text(entry, "");
    g_assert_cmpuint(visible_child_count(page), ==, 4);
    assert_browser_models(window, "search");
    geezer_application_test_display_listing(app, NULL, NULL);
}

static void test_local_find_home(void) { run_display_fixture(check_local_find_home); }
static void test_local_find_search_all(void) { run_display_fixture(check_local_find_search_all); }
static void test_local_find_scope(void) { run_display_fixture(check_local_find_scope); }
static void test_local_find_grids(void) { run_display_fixture(check_local_find_grids); }
static void test_local_find_artist(void) { run_display_fixture(check_local_find_artist); }
static void test_local_find_album(void) { run_display_fixture(check_local_find_album); }
static void test_local_find_selection(void) { run_display_fixture(check_local_find_selection); }
static void test_local_find_sorted_grid_selection(void) { run_display_fixture(check_local_find_sorted_grid_selection); }

static GtkWidget *find_label_if(GtkWidget *widget, const gchar *text, gboolean (*shown)(GtkWidget *))
{
    if (!shown(widget)) return NULL;
    if (GTK_IS_LABEL(widget) && !g_strcmp0(gtk_label_get_text(GTK_LABEL(widget)), text)) return widget;
    for (GtkWidget *child = gtk_widget_get_first_child(widget); child; child = gtk_widget_get_next_sibling(child)) {
        GtkWidget *label = find_label_if(child, text, shown);
        if (label) return label;
    }
    return NULL;
}

static GtkWidget *find_visible_label(GtkWidget *widget, const gchar *text)
{ return find_label_if(widget, text, gtk_widget_get_visible); }

static gboolean has_menu_action(GtkWidget *widget, const gchar *action)
{
    if (GTK_IS_MENU_BUTTON(widget) && menu_has_action(button_menu_model(GTK_MENU_BUTTON(widget)), action))
        return TRUE;
    for (GtkWidget *child = gtk_widget_get_first_child(widget); child; child = gtk_widget_get_next_sibling(child))
        if (has_menu_action(child, action)) return TRUE;
    return FALSE;
}

/* Shared by the login fixtures: a synthetic session and an empty library. */
static const gchar *empty_library_reply(const char *url)
{
    if (strstr(url, "method=deezer.ping&")) return "{\"results\":{\"SESSION\":\"fixture\"}}";
    if (strstr(url, "method=page.get&")) return "{\"results\":{\"sections\":[]}}";

    if (strstr(url, "method=deezer.pageProfile&"))
        return "{\"results\":{\"TAB\":{\"albums\":{\"total\":0,\"data\":[]},\"artists\":{\"total\":0,\"data\":[]},"
               "\"playlists\":{\"total\":0,\"data\":[]}}}}";
    if (strstr(url, "method=playlist.getSongs&") || strstr(url, "method=user.getSongsHistory&"))
        return "{\"results\":{\"total\":0,\"data\":[]}}";
    return NULL;
}

/* Both link identities share the synthetic recording encrypted by audio_fixture.h.
 * The second uses Deezer's fallback record so the persisted source IDs still differ. */
#define FIXTURE_SONG_JSON "{\"SNG_ID\":123456,\"SNG_TITLE\":\"Fixture song\",\"DURATION\":30," \
    "\"ART_NAME\":\"Fixture\",\"ALB_TITLE\":\"Fixture album\",\"TRACK_TOKEN\":\"synthetic\"}"
#define EXPLICIT_SONG_JSON "{\"SNG_ID\":123457,\"SNG_TITLE\":\"Explicit song\",\"DURATION\":30," \
    "\"FALLBACK\":{\"SNG_ID\":123456,\"TRACK_TOKEN\":\"synthetic\"}}"

static const gchar *playback_reply(const char *url, const char *json)
{
    if (strstr(url, "method=song.getListData&")) {
        if (!strcmp(json, "{\"sng_ids\":[123457,123456]}"))
            return "{\"results\":{\"data\":[" FIXTURE_SONG_JSON "," EXPLICIT_SONG_JSON "]}}";
        if (!strcmp(json, "{\"sng_ids\":[123457]}"))
            return "{\"results\":{\"data\":[" EXPLICIT_SONG_JSON "]}}";
        g_assert_cmpstr(json, ==, "{\"sng_ids\":[123456]}");
        return "{\"results\":{\"data\":[" FIXTURE_SONG_JSON "]}}";
    }
    if (!strcmp(url, "https://media.deezer.com/v1/get_url"))
        return "{\"data\":[{\"media\":[{\"sources\":[{\"url\":\"https://media.example.test/fixture\"}]}]}]}";
    if (strstr(url, "/en/channels/explore")) return "<script src=\"/app-web.fixture.js\"></script>";
    if (strstr(url, "/app-web.fixture.js"))
        return "const value=[0x65,0x63,0x61,0x38,0x36,0x34,0x32,0x30,0x66,0x64,0x62,0x39,0x37,0x35,0x33,0x31];";
    return NULL;
}

typedef struct {
    gint social, kid, restrict_high, allow_write, reject_second;
    gboolean two_accounts;
} ProfileUi;

#define TWIN_NAME "Test <b>Listener</b> & Co"

static int preferences_transport(void *data, const char *url, const char *json, const char *cookie,
                                 unsigned char **out, size_t *length, char *error, size_t error_size)
{
    (void)error; (void)error_size;
    ProfileUi *ui = data;
    if (strstr(url, "method=deezer.getUserData&")) {
        gint social = ui ? g_atomic_int_get(&ui->social) : 1;
        const gchar *id = "42", *name = "Test Listener";
        gboolean restrict_high = ui && g_atomic_int_get(&ui->restrict_high);
        if (ui && ui->two_accounts) {
            /* Identity follows the submitted fixture cookie, never the selected row. */
            const gchar *arl = cookie ? strstr(cookie, "arl=") : NULL;
            g_assert_nonnull(arl);
            g_assert_true(arl[4] == 'a' || arl[4] == 'b' || arl[4] == 'c');
            id = arl[4] == 'a' ? "42" : "43";
            if (arl[4] != 'a' && g_atomic_int_get(&ui->reject_second)) id = "0";
            restrict_high = arl[4] != 'a';
            name = TWIN_NAME;
        }
        *out = (unsigned char *)g_strdup_printf("{\"error\":[],\"results\":{\"checkForm\":\"fixture\",\"USER\":{\"USER_ID\":\"%s\","
            "\"BLOG_NAME\":\"%s\",\"MULTI_ACCOUNT\":{\"IS_KID\":%d},\"SETTING\":{\"global\":{\"social\":%s}},"
            "\"LOVEDTRACKS_ID\":\"55\",\"OPTIONS\":{\"license_token\":\"fixture\",\"web_sound_quality\":{\"%s\":false}}}}}",
            id, name, ui && g_atomic_int_get(&ui->kid), social < 0 ? "null" : social ? "1" : "0",
            restrict_high ? "high" : "lossless");
    } else if (ui && strstr(url, "method=user.setSettings&")) {
        g_assert_true(g_atomic_int_compare_and_exchange(&ui->allow_write, TRUE, FALSE));
        gint social = !g_atomic_int_get(&ui->social);
        g_assert_cmpstr(json, ==, social ? "{\"settings\":{\"global\":{\"social\":1}}}" : "{\"settings\":{\"global\":{\"social\":0}}}");
        g_atomic_int_set(&ui->social, social);
        *out = (unsigned char *)g_strdup("{\"error\":[],\"results\":true}");
    } else {
        const gchar *reply = empty_library_reply(url);
        if (!reply) reply = playback_reply(url, json);
        g_assert_nonnull(reply);
        *out = (unsigned char *)g_strdup(reply);
    }
    *length = strlen((const char *)*out);
    return 0;
}

typedef enum { PLAYLIST_NO_WRITE, PLAYLIST_ADD, PLAYLIST_REMOVE, PLAYLIST_DELETE, PLAYLIST_FOLLOW, PLAYLIST_UNFOLLOW,
               PLAYLIST_CREATE, PLAYLIST_CREATE_TRACK, PLAYLIST_CREATE_QUEUE } PlaylistWrite;
typedef enum { MENU_ORIGINAL = 1, MENU_CHANGED, MENU_EMPTY, MENU_FAILURE, MENU_UNPROVEN, MENU_UNPROVEN_EMPTY, MENU_LATE_ADDED, MENU_FOREIGN_CHART, MENU_SORT_DATES } MenuReply;
typedef struct {
    gint expected_write, adds, removes, expect_read, menu_reads, foreign_headers; /* atomic worker counters/permits */
    gint management_writes, queue_created, queue_readbacks, offline;
    GAsyncQueue *menu_gate, *ack_gate;
    guint playlists_changed, invalidations, edits_confirmed, management_confirmed;
    gint confirmed_action;
    gchar *read_error;
    guint64 queue_revision;
} PlaylistUi;

static void playlist_ui_free(gpointer data)
{
    PlaylistUi *ui = data;
    g_async_queue_unref(ui->menu_gate);
    g_async_queue_unref(ui->ack_gate);
    g_free(ui->read_error);
    g_free(ui);
}

/* Use the same gateway record in My Playlists and in the detail header. All
 * have the same displayed creator, including the one with no owner ID. */
static const struct { const gchar *id, *record; } ui_playlists[] = {
    {"81", "{\"PLAYLIST_ID\":81,\"TYPE\":0,\"TITLE\":\"First owned\",\"PARENT_USER_ID\":42,\"PARENT_USERNAME\":\"Deezer listener\"}"},
    {"82", "{\"PLAYLIST_ID\":82,\"TYPE\":0,\"TITLE\":\"Foreign list\",\"PARENT_USER_ID\":43,\"PARENT_USERNAME\":\"Deezer listener\"}"},
    {"83", "{\"PLAYLIST_ID\":83,\"TYPE\":0,\"TITLE\":\"Unverified list\",\"PARENT_USERNAME\":\"Deezer listener\"}"},
    {"84", "{\"PLAYLIST_ID\":84,\"TYPE\":0,\"TITLE\":\"Second owned\",\"PARENT_USER_ID\":42,\"PARENT_USERNAME\":\"Deezer listener\"}"}
};

static const gchar foreign_chart[] = "{\"PLAYLIST_ID\":87,\"TYPE\":5,\"TITLE\":\"Foreign chart\",\"PARENT_USER_ID\":43}";

static void playlist_ui_write(PlaylistUi *ui, PlaylistWrite edit, const gchar *json)
{
    /* Arm just before the explicit UI action. A premature, wrong-method or
     * duplicate write fails here, even if it happens after the menu closes. */
    g_assert_true(g_atomic_int_compare_and_exchange(&ui->expected_write, (gint)edit, PLAYLIST_NO_WRITE));
    cJSON *actual = geezer_json_parse(json);
    static const gchar *const bodies[] = {
        [PLAYLIST_ADD] = "{\"playlist_id\":\"84\",\"songs\":[[\"92\",0]],\"offset\":-1}",
        [PLAYLIST_REMOVE] = "{\"playlist_id\":\"81\",\"songs\":[[\"92\",0]]}",
        [PLAYLIST_DELETE] = "{\"playlist_id\":\"81\"}", [PLAYLIST_FOLLOW] = "{\"parent_playlist_id\":82}",
        [PLAYLIST_UNFOLLOW] = "{\"playlist_id\":82}",
        [PLAYLIST_CREATE] = "{\"title\":\"New mix\",\"description\":\"\",\"status\":1,\"songs\":[]}",
        [PLAYLIST_CREATE_TRACK] = "{\"title\":\"New mix\",\"description\":\"For friends\",\"status\":2,\"songs\":[[92,0]]}",
        [PLAYLIST_CREATE_QUEUE] = "{\"title\":\"New mix\",\"description\":\"\",\"status\":1,\"songs\":[[92,0],[91,0],[93,0]]}"
    };
    cJSON *expected = geezer_json_parse(bodies[edit]);
    g_assert_true(cJSON_Compare(actual, expected, TRUE));
    cJSON_Delete(expected);
    cJSON_Delete(actual);
    if (edit == PLAYLIST_ADD) g_atomic_int_inc(&ui->adds);
    else if (edit == PLAYLIST_REMOVE) g_atomic_int_inc(&ui->removes);
    else {
        g_atomic_int_inc(&ui->management_writes);
        g_main_context_wakeup(g_main_context_default());
        g_assert_nonnull(g_async_queue_timeout_pop(ui->ack_gate, 10 * G_USEC_PER_SEC));
    }
}

static gint playlist_write_count(PlaylistUi *ui)
{ return g_atomic_int_get(&ui->adds) + g_atomic_int_get(&ui->removes) + g_atomic_int_get(&ui->management_writes); }


static gboolean playlist_ui_profile_read(const char *url, const char *json)
{
    if (!strstr(url, "method=deezer.pageProfile&")) return FALSE;
    cJSON *body = geezer_json_parse(json);
    const gchar *tab = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(body, "tab"));
    gboolean playlists = !g_strcmp0(tab, "playlists");
    if (playlists) {
        g_assert_cmpstr(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(body, "user_id")), ==, "42");
        g_assert_cmpfloat(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(body, "start")), ==, 0);
        g_assert_cmpfloat(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(body, "nb")), ==, 1000);
    } else g_assert_true(!g_strcmp0(tab, "albums") || !g_strcmp0(tab, "artists"));
    cJSON_Delete(body);
    return playlists;
}

static int playlist_ui_transport(void *data, const char *url, const char *json, const char *cookie,
                                 unsigned char **out, size_t *length, char *error, size_t error_size)
{
    PlaylistUi *ui = data;
    static const gchar songs[] = "{\"total\":2,\"data\":[{\"SNG_ID\":91,\"SNG_TITLE\":\"First track\"},"
        "{\"SNG_ID\":92,\"SNG_TITLE\":\"Selected track\"}]}";
    static const gchar saved_queue[] = "{\"PLAYLIST_ID\":84,\"TYPE\":0,\"PARENT_USER_ID\":42,"
        "\"TITLE\":\"New mix\",\"DESCRIPTION\":\"\",\"STATUS\":1}";
    g_autofree gchar *page = NULL;
    const gchar *reply;
    if (strstr(url, "method=deezer.getUserData&") && g_atomic_int_get(&ui->offline))
        reply = "{\"results\":{\"USER\":{\"USER_ID\":0}}}";
    else if (playlist_ui_profile_read(url, json)) {
        /* Each cold open, write preflight and refresh needs its own permit. */
        g_assert_true(g_atomic_int_compare_and_exchange(&ui->expect_read, TRUE, FALSE));
        g_atomic_int_inc(&ui->menu_reads);
        g_main_context_wakeup(g_main_context_default());
        MenuReply response = GPOINTER_TO_INT(g_async_queue_timeout_pop(ui->menu_gate, 10 * G_USEC_PER_SEC));
        g_assert_cmpint(response, >=, MENU_ORIGINAL);
        if (response == MENU_FAILURE) {
            g_strlcpy(error, "private fixture detail", error_size);
            return -1;
        }
        guint total = 0;
        GString *rows = g_string_new("{\"results\":{\"TAB\":{\"playlists\":{\"data\":[");
        if (response == MENU_CHANGED) {
            g_string_append(rows, g_atomic_int_get(&ui->queue_created) ? saved_queue :
                "{\"PLAYLIST_ID\":84,\"TYPE\":0,\"TITLE\":\"Renamed owned\",\"PARENT_USER_ID\":42}");
            ++total;
        } else if (response == MENU_SORT_DATES) {
            /* The three owned destinations are in neither date nor title order. */
            static const gchar *const dated[] = {
                "{\"PLAYLIST_ID\":81,\"TYPE\":0,\"TITLE\":\"Cedar\",\"PARENT_USER_ID\":42,"
                    "\"DATE_CREATE\":\"2025-01-04 12:00:00\",\"DATE_MOD\":\"2025-01-08 12:00:00\"}",
                "{\"PLAYLIST_ID\":82,\"TYPE\":0,\"TITLE\":\"Dune\",\"PARENT_USER_ID\":43,\"DATE_FAVORITE\":\"2025-01-02 12:00:00\"}",
                "{\"PLAYLIST_ID\":84,\"TYPE\":0,\"TITLE\":\"Birch\",\"PARENT_USER_ID\":42,"
                    "\"DATE_CREATE\":\"2025-01-01 12:00:00\",\"DATE_MOD\":\"2025-01-09 12:00:00\"}",
                "{\"PLAYLIST_ID\":86,\"TYPE\":0,\"TITLE\":\"Elm\",\"PARENT_USER_ID\":43,\"DATE_FAVORITE\":\"2025-01-05 12:00:00\"}",
                "{\"PLAYLIST_ID\":88,\"TYPE\":0,\"TITLE\":\"Ash\",\"PARENT_USER_ID\":42,"
                    "\"DATE_CREATE\":\"2025-01-03 12:00:00\",\"DATE_MOD\":\"2025-01-07 12:00:00\"}",
                "{\"PLAYLIST_ID\":83,\"TYPE\":0,\"TITLE\":\"Fog\"}"
            };
            for (; total < G_N_ELEMENTS(dated); ++total) {
                if (total) g_string_append_c(rows, ',');
                g_string_append(rows, dated[total]);
            }
        } else if (response == MENU_FOREIGN_CHART) {
            g_string_append(rows, foreign_chart);
            ++total;
        } else if (response == MENU_LATE_ADDED) {
            /* The only Added match is outside the normal 50-card page. */
            for (; total < 50; ++total)
                g_string_append_printf(rows, "{\"PLAYLIST_ID\":%u,\"TYPE\":0,\"TITLE\":\"Other\"},", 100 + total);
            g_string_append(rows, "{\"PLAYLIST_ID\":86,\"TYPE\":0,\"TITLE\":\"Later followed\",\"PARENT_USER_ID\":43},"
                                  "{\"PLAYLIST_ID\":87,\"TYPE\":0,\"TITLE\":\"Later owned\",\"PARENT_USER_ID\":42}");
            total += 2;
        } else if (response == MENU_ORIGINAL || response == MENU_UNPROVEN) {
            for (guint i = 0; i < G_N_ELEMENTS(ui_playlists); ++i) {
                if (i) g_string_append_c(rows, ',');
                g_string_append(rows, ui_playlists[i].record);
                ++total;
            }
        }
        g_string_append_c(rows, ']');
        if (response != MENU_UNPROVEN && response != MENU_UNPROVEN_EMPTY)
            g_string_append_printf(rows, ",\"total\":%u", total);
        g_string_append(rows, "}}}}");
        reply = page = g_string_free(rows, FALSE);
    } else if (strstr(url, "method=search.music&")) {
        cJSON *body = geezer_json_parse(json);
        const gchar *query = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(body, "query"));
        const gchar *output = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(body, "output"));
        g_assert_true(!g_strcmp0(query, "hearts") || !g_strcmp0(query, "tracks"));
        if (!strcmp(query, "tracks") && !g_strcmp0(output, "TRACK"))
            reply = page = g_strdup_printf("{\"results\":%s}", songs);
        else if (!strcmp(query, "hearts") && !g_strcmp0(output, "PLAYLIST"))
            reply = page = g_strdup_printf("{\"results\":{\"total\":5,\"data\":[%s,%s,%s,%s,%s]}}",
                ui_playlists[1].record, ui_playlists[0].record, ui_playlists[2].record, foreign_chart, foreign_chart);
        else reply = "{\"results\":{\"total\":0,\"data\":[]}}";
        cJSON_Delete(body);
    } else if (strstr(url, "method=deezer.pagePlaylist&") || strstr(url, "method=playlist.getSongs&")) {
        cJSON *body = geezer_json_parse(json);
        const gchar *id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(body, "playlist_id"));
        const gchar *record = NULL;
        if (!g_strcmp0(id, "82") && strstr(url, "method=deezer.pagePlaylist&")) g_atomic_int_inc(&ui->foreign_headers);
        for (guint i = 0; i < G_N_ELEMENTS(ui_playlists); ++i)
            if (!g_strcmp0(id, ui_playlists[i].id)) record = ui_playlists[i].record;
        if (!g_strcmp0(id, "87")) record = foreign_chart;
        if (!g_strcmp0(id, "85")) record = "{\"PLAYLIST_ID\":85,\"TYPE\":5,\"TITLE\":\"Chart\",\"PARENT_USER_ID\":42}";
        if (!g_strcmp0(id, "55")) reply = "{\"results\":{\"total\":0,\"data\":[]}}"; /* Loved tracks */
        else {
            g_assert_nonnull(record);
            gboolean selected = !strcmp(id, "84") ? g_atomic_int_get(&ui->adds) != 0 :
                strcmp(id, "81") || !g_atomic_int_get(&ui->removes);
            const gchar *rows = selected ? songs : "{\"total\":1,\"data\":[{\"SNG_ID\":91,\"SNG_TITLE\":\"First track\"}]}";
            if (!strcmp(id, "84") && g_atomic_int_get(&ui->queue_created)) {
                g_assert_nonnull(strstr(url, "method=deezer.pagePlaylist&"));
                g_assert_cmpfloat(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(body, "start")), ==, 0);
                double limit = cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(body, "nb"));
                g_assert_cmpfloat(limit, >=, 3);
                g_assert_cmpfloat(limit, <=, 1000);
                g_atomic_int_inc(&ui->queue_readbacks);
                record = saved_queue;
                rows = "{\"total\":3,\"data\":[{\"SNG_ID\":92},{\"SNG_ID\":91},{\"SNG_ID\":93}]}";
            }
            reply = page = strstr(url, "method=deezer.pagePlaylist&") ?
                g_strdup_printf("{\"results\":{\"DATA\":%s,\"SONGS\":%s}}", record, rows) :
                g_strdup_printf("{\"results\":%s}", rows);
        }
        cJSON_Delete(body);
    } else if (strstr(url, "method=playlist.addSongs&") || strstr(url, "method=playlist.deleteSongs&")) {
        playlist_ui_write(ui, strstr(url, "method=playlist.addSongs&") ? PLAYLIST_ADD : PLAYLIST_REMOVE, json);
        reply = "{\"results\":true}";
    } else if (strstr(url, "method=playlist.create&")) {
        PlaylistWrite edit = g_atomic_int_get(&ui->expected_write);
        g_assert_true(edit == PLAYLIST_CREATE || edit == PLAYLIST_CREATE_TRACK || edit == PLAYLIST_CREATE_QUEUE);
        playlist_ui_write(ui, edit, json);
        if (edit == PLAYLIST_CREATE_QUEUE) g_atomic_int_set(&ui->queue_created, TRUE);
        reply = "{\"results\":84,\"error\":[]}";
    } else if (strstr(url, "method=playlist.delete&") || strstr(url, "method=playlist.addFavorite&") ||
               strstr(url, "method=playlist.deleteFavorite&")) {
        playlist_ui_write(ui, strstr(url, "method=playlist.delete&") ? PLAYLIST_DELETE :
            strstr(url, "method=playlist.addFavorite&") ? PLAYLIST_FOLLOW : PLAYLIST_UNFOLLOW, json);
        reply = "{\"results\":true,\"error\":[]}";
    } else if (strstr(url, "method=song.getListByAlbum&")) reply = page = g_strdup_printf("{\"results\":%s}", songs);
    else if (!strcmp(url, "https://api.deezer.com/album/51"))
        reply = "{\"id\":51,\"title\":\"Menu fixture\",\"ORIGINAL_RELEASE_DATE\":\"2020-01-01\"}";
    else if (strstr(url, "method=song.getListData&") && !strcmp(json, "{\"sng_ids\":[123456,91]}"))
        reply = "{\"results\":{\"data\":[{\"SNG_ID\":91,\"SNG_TITLE\":\"First track\","
                "\"ART_NAME\":\"Blue Quartet\",\"ALB_TITLE\":\"Winter Glass\"}," FIXTURE_SONG_JSON "]}}";
    else if (strstr(url, "method=song.getListData&") && !strcmp(json, "{\"sng_ids\":[91]}"))
        reply = "{\"results\":{\"data\":[{\"SNG_ID\":91,\"SNG_TITLE\":\"First track\","
                "\"ART_NAME\":\"Blue Quartet\",\"ALB_TITLE\":\"Winter Glass\"}]}}";
    else if (strstr(url, "method=song.getListData&") && !strcmp(json, "{\"sng_ids\":[92]}"))
        reply = "{\"results\":{\"data\":[{\"SNG_ID\":92,\"SNG_TITLE\":\"Selected track\"}]}}";
    else return preferences_transport(NULL, url, json, cookie, out, length, error, error_size);
    *out = (unsigned char *)g_strdup(reply);
    *length = strlen(reply);
    return 0;
}

static void playlist_cache_changed(GeezerController *controller, PlaylistUi *ui)
{
    /* Count publications, not invalidations between a management ack and its refresh. */
    if (!geezer_controller_playlists(controller)) {
        g_assert_cmpint(g_atomic_int_get(&ui->management_writes), >, 0);
        ++ui->invalidations;
        return;
    }
    ++ui->playlists_changed;
}

static void playlist_read_failed(GeezerController *controller G_GNUC_UNUSED, const gchar *message, PlaylistUi *ui)
{
    g_assert_nonnull(message);
    g_assert_true(*message != '\0');
    g_assert_null(strstr(message, "private fixture detail"));
    g_assert_null(ui->read_error);
    ui->read_error = g_strdup(message);
}

static void playlist_edit_confirmed(GeezerController *controller, const gchar *playlist, gboolean add, PlaylistUi *ui)
{
    (void)controller;
    g_assert_cmpstr(playlist, ==, add ? "/playlist/84" : "/playlist/81");
    ++ui->edits_confirmed;
}

static void management_confirmed(GeezerController *controller G_GNUC_UNUSED, const gchar *path, gint action, PlaylistUi *ui)
{
    g_assert_cmpstr(path, ==, action == GEEZER_PLAYLIST_CREATE ? "/playlist/84" :
                              action == GEEZER_PLAYLIST_DELETE ? "/playlist/81" : "/playlist/82");
    ui->confirmed_action = action;
    ++ui->management_confirmed;
}

static void connect_playlist_account(GeezerController *controller)
{
    GeezerConfig config = {.active_id="42", .arl=g_strnfill(64, 'a'), .quality=g_strdup("MP3_128"), .disable_listening_history=TRUE};
    geezer_controller_set_account(controller, &config);
    geezer_config_clear(&config);
    while (!geezer_controller_authenticated(controller) || geezer_controller_browsing(controller) ||
           geezer_controller_refreshing_favourites(controller)) g_main_context_iteration(NULL, TRUE);
}

static void connect_playback_account(GeezerController *controller)
{
    geezer_controller_test_set_transport(controller, preferences_transport, NULL);
    connect_playlist_account(controller);
}

static PlaylistUi *start_empty_playlist_ui(GeezerApplication *app)
{
    /* The fixture dismissed the account prompt; wait for it to release focus. */
    GtkWindow *window = gtk_application_get_active_window(GTK_APPLICATION(app));
    while (adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window))) g_main_context_iteration(NULL, TRUE);
    GeezerController *controller = geezer_application_test_controller(app);
    PlaylistUi *ui = g_new0(PlaylistUi, 1);
    ui->menu_gate = g_async_queue_new();
    ui->ack_gate = g_async_queue_new();

    g_object_set_data_full(G_OBJECT(controller), "playlist-ui", ui, playlist_ui_free);
    geezer_controller_test_set_transport(controller, playlist_ui_transport, ui);
    g_signal_connect(controller, "playlists-changed", G_CALLBACK(playlist_cache_changed), ui);
    g_signal_connect(controller, "playlists-error", G_CALLBACK(playlist_read_failed), ui);
    g_signal_connect(controller, "playlist-track-edited", G_CALLBACK(playlist_edit_confirmed), ui);
    g_signal_connect(controller, "playlist-managed", G_CALLBACK(management_confirmed), ui);
    connect_playlist_account(controller);
    g_assert_null(geezer_controller_playlists(controller));
    return ui;
}

static PlaylistUi *start_playlist_ui(GeezerApplication *app)
{
    PlaylistUi *ui = start_empty_playlist_ui(app);
    GeezerController *controller = geezer_application_test_controller(app);
    /* The same track is already queued. NEXT on an empty queue does not play it. */
    const gchar *paths[] = {"/track/92"};
    g_assert_true(geezer_controller_queue_paths(controller, paths, 1, GEEZER_QUEUE_NEXT));
    while (!geezer_controller_queue(controller)->len) g_main_context_iteration(NULL, TRUE);
    ui->queue_revision = geezer_controller_queue_revision(controller);
    return ui;
}

static void open_playlist_ui_page(GeezerApplication *app, const gchar *path)
{
    GeezerController *controller = geezer_application_test_controller(app);
    geezer_application_test_navigate(app, path);
    while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpstr(geezer_controller_path(controller), ==, path);
}

static void assert_playlist_queue_unchanged(GeezerApplication *app, guint64 revision)
{
    GeezerController *controller = geezer_application_test_controller(app);
    g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
    GPtrArray *queue = geezer_controller_queue(controller);
    g_assert_cmpuint(queue->len, ==, 1);
    GeezerQueueItem *item = g_ptr_array_index(queue, 0);
    g_assert_cmpstr(item->track->id, ==, "92");
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_STOPPED);
}

static GtkMenuButton *playlist_track_button(GtkWindow *window, const gchar *title)
{
    GtkWidget *list = find_named(GTK_WIDGET(window), "browser-list");
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    GtkWidget *row = find_track_row(list, title);
    g_assert_nonnull(row);
    GtkWidget *menu = find_named(row, "track-menu");
    g_assert_true(GTK_IS_MENU_BUTTON(menu));
    return GTK_MENU_BUTTON(menu);
}

static GtkMenuButton *playlist_queue_button(GeezerApplication *app, GtkWindow *window)
{
    g_action_group_change_action_state(G_ACTION_GROUP(app), "queue", g_variant_new_boolean(TRUE));
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    GtkWidget *button = find_named(GTK_WIDGET(window), "queue-track-menu");
    g_assert_true(GTK_IS_MENU_BUTTON(button));
    return GTK_MENU_BUTTON(button);
}

static GMenuModel *find_add_destinations(GMenuModel *model)
{
    g_assert_nonnull(model);
    for (gint i = 0; i < g_menu_model_get_n_items(model); ++i) {
        g_autofree gchar *label = NULL;
        g_menu_model_get_item_attribute(model, i, G_MENU_ATTRIBUTE_LABEL, "s", &label);
        g_assert_cmpstr(label, !=, "Add to Playlist…");
        if (!g_strcmp0(label, "Add to Playlist")) {
            g_autoptr(GMenuModel) submenu = g_menu_model_get_item_link(model, i, G_MENU_LINK_SUBMENU);
            g_assert_nonnull(submenu);
            g_autoptr(GMenuModel) destinations = g_menu_model_get_item_link(submenu, 0, G_MENU_LINK_SECTION);
            g_autoptr(GMenuModel) create = g_menu_model_get_item_link(submenu, 1, G_MENU_LINK_SECTION);
            g_assert_nonnull(destinations);
            g_assert_nonnull(create);
            g_assert_false(menu_has_action(destinations, "playlist.create"));
            g_assert_true(menu_has_action(create, "playlist.create"));
            return g_steal_pointer(&destinations);
        }
        g_autoptr(GMenuModel) section = g_menu_model_get_item_link(model, i, G_MENU_LINK_SECTION);
        if (section) {
            GMenuModel *destinations = find_add_destinations(section);
            if (destinations) return destinations;
        }
    }
    return NULL;
}

static gboolean has_add_submenu(GMenuModel *model)
{
    g_autoptr(GMenuModel) destinations = find_add_destinations(model);
    return destinations != NULL;
}

static void wait_for_menu_read(PlaylistUi *ui, gint count)
{
    while (g_atomic_int_get(&ui->menu_reads) < count) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpint(g_atomic_int_get(&ui->menu_reads), ==, count);
}

static void deliver_menu(PlaylistUi *ui, MenuReply response)
{
    guint before = ui->playlists_changed;
    g_async_queue_push(ui->menu_gate, GINT_TO_POINTER(response));
    while (ui->playlists_changed == before && !ui->read_error) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpint(ui->read_error != NULL, ==, response == MENU_FAILURE);
    g_assert_cmpuint(ui->playlists_changed, ==, before + (response != MENU_FAILURE));
}

static GtkPopoverMenu *open_parent_menu(GtkMenuButton *button)
{
    gtk_menu_button_popup(button);
    GtkPopover *popover = gtk_menu_button_get_popover(button);
    g_assert_true(GTK_IS_POPOVER_MENU(popover));
    GtkPopoverMenu *menu = g_object_ref(GTK_POPOVER_MENU(popover));
    gtk_test_widget_wait_for_draw(GTK_WIDGET(menu));
    return menu;
}

static GtkWidget *visible_unfollow(GtkWindow *window)
{
    GtkWidget *button = find_named(GTK_WIDGET(window), "detail-playlist-unfollow");
    return button && gtk_widget_is_visible(button) ? button : NULL;
}

/* Opening a known foreign detail starts the membership read, not opening its menu. */
static void open_cold_foreign_detail(GeezerApplication *app, PlaylistUi *ui)
{
    gint reads = g_atomic_int_get(&ui->menu_reads);
    g_atomic_int_set(&ui->expect_read, TRUE);
    open_playlist_ui_page(app, "/playlist/82");
    wait_for_menu_read(ui, reads + 1);
}

static void check_parent_reuse(GtkMenuButton *button, PlaylistUi *ui)
{
    g_autoptr(GtkPopover) previous = g_object_ref(gtk_menu_button_get_popover(button));
    g_autoptr(GtkPopoverMenu) menu = open_parent_menu(button);
    g_assert_true(GTK_POPOVER(menu) == previous);
    g_assert_true(gtk_widget_get_mapped(GTK_WIDGET(menu)));
    g_assert_cmpint(g_atomic_int_get(&ui->menu_reads), ==, 0);
    gtk_popover_popdown(GTK_POPOVER(menu));
}

static void check_playlist_track_menus(GeezerApplication *app, GtkWindow *window)
{
    PlaylistUi *ui = start_playlist_ui(app);
    GeezerController *controller = geezer_application_test_controller(app);
    GeezerQueueItem *queued = g_ptr_array_index(geezer_controller_queue(controller), 0);
    guint64 remote_serial = queued->serial;
    static const struct { const gchar *path, *header; gboolean owned; } cases[] = {
        {"/playlist/81", "Your playlist", TRUE}, {"/playlist/82", "By Deezer listener", FALSE},
        {"/playlist/83", NULL, FALSE}, {"/playlist/84", "Your playlist", TRUE}, {"/album/51", NULL, FALSE}
    };
    GAction *remove = g_action_map_lookup_action(G_ACTION_MAP(app), "playlist-remove");
    g_assert_nonnull(remove);
    g_assert_true(g_variant_type_equal(g_action_get_parameter_type(remove), G_VARIANT_TYPE("(ss)")));
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        if (!strcmp(cases[i].path, "/playlist/82")) {
            open_cold_foreign_detail(app, ui);
            deliver_menu(ui, MENU_ORIGINAL);
            g_assert_nonnull(visible_unfollow(window)); /* No detail menu was opened. */
        } else open_playlist_ui_page(app, cases[i].path);
        GtkMenuButton *button = playlist_track_button(window, "First track");
        assert_unbuilt_menu(button);
        GMenuModel *menu = inspect_row_menu(button);
        g_autoptr(GVariant) select = find_menu_target(menu, "Select", "app.select-item");
        g_autoptr(GVariant) play = find_menu_target(menu, "Play", "app.play-listed");
        g_assert_nonnull(select);
        g_assert_nonnull(play);
        g_assert_cmpvariant(select, play);
        GtkWidget *header = find_named(GTK_WIDGET(window), "detail-header");
        assert_copy_link(button_menu_model(GTK_MENU_BUTTON(find_named(header, "detail-menu"))), cases[i].path);
        assert_copy_link(menu, "/track/91");
        assert_track_mix(menu, "/mix/91");
        if (cases[i].header) g_assert_nonnull(find_visible_label(header, cases[i].header));
        if (!cases[i].owned) g_assert_null(find_visible_label(header, "Your playlist"));
        g_assert_true(has_add_submenu(menu));
        if (cases[i].owned) {
            g_autoptr(GVariant) target = find_menu_target(menu, "Remove from This Playlist", "app.playlist-remove");
            g_assert_nonnull(target);
            g_assert_true(g_variant_is_of_type(target, G_VARIANT_TYPE("(ss)")));
            const gchar *playlist, *track;
            g_variant_get(target, "(&s&s)", &playlist, &track);
            g_assert_cmpstr(playlist, ==, cases[i].path);
            g_assert_cmpstr(track, ==, "/track/91");
        } else g_assert_false(menu_has_action(menu, "app.playlist-remove"));
        if (!i) {
            assert_unbuilt_menu(playlist_track_button(window, "Selected track"));
            /* Reopening a cached menu from a different point must move it too. */
            GtkWidget *track = find_track_row(find_named(GTK_WIDGET(window), "browser-list"), "First track");
            g_autoptr(GtkEventController) context = named_controller(track, NULL, GTK_TYPE_GESTURE_CLICK);
            g_signal_emit_by_name(context, "pressed", 1, 17., 9.);
            assert_pointer_menu(gtk_menu_button_get_popover(button), track, 17, 9);
            close_row_menu(button);
            check_parent_reuse(button, ui);
            assert_button_menu(gtk_menu_button_get_popover(button));
            GtkWidget *cover = find_named(header, "detail-artwork");
            GtkMenuButton *detail = GTK_MENU_BUTTON(find_named(header, "detail-menu"));
            g_autoptr(GtkEventController) art_click = named_controller(cover, NULL, GTK_TYPE_GESTURE_CLICK);
            g_signal_emit_by_name(art_click, "pressed", 1, 20., 34.);
            assert_pointer_menu(gtk_menu_button_get_popover(detail), cover, 20, 34);
            close_row_menu(detail);
            /* Inspect a bound Queue row while its catalogue counterpart has Remove. */
            g_autoptr(GtkMenuButton) queue_button = g_object_ref(playlist_queue_button(app, window));
            assert_unbuilt_menu(queue_button);
            GtkWidget *row = find_css_class(find_named(GTK_WIDGET(window), "queue-list"), "queue-track");
            g_autoptr(GtkEventController) click = named_controller(row, NULL, GTK_TYPE_GESTURE_CLICK);
            g_assert_cmpuint(gtk_gesture_single_get_button(GTK_GESTURE_SINGLE(click)), ==, GDK_BUTTON_SECONDARY);
            g_signal_emit_by_name(click, "pressed", 1, 5., 5.);
            assert_pointer_menu(gtk_menu_button_get_popover(queue_button), row, 5, 5);
            GMenuModel *queue = close_row_menu(queue_button);
            assert_copy_link(queue, "/track/92");
            assert_track_mix(queue, "/mix/92");
            g_assert_true(has_add_submenu(queue));
            g_autoptr(GVariant) remove_target = find_menu_target(queue, "Remove from Queue", "app.queue-remove");
            g_autoptr(GVariant) next_target = find_menu_target(queue, "Play Next", "app.queue-next-item");
            g_assert_nonnull(remove_target);
            g_assert_nonnull(next_target);
            g_assert_cmpuint(g_variant_get_uint64(remove_target), ==, remote_serial);
            g_assert_cmpvariant(next_target, remove_target);
            g_assert_false(menu_has_action(queue, "app.playlist-remove"));
            g_assert_false(menu_has_action(queue, "app.select-item"));
            check_parent_reuse(queue_button, ui);
            g_action_group_change_action_state(G_ACTION_GROUP(app), "queue", g_variant_new_boolean(FALSE));
            assert_unbuilt_menu(queue_button); /* The retained button lost its binding. */
        }
    }
    assert_playlist_queue_unchanged(app, ui->queue_revision);
}

static void check_queue_find(GeezerApplication *app, GtkWindow *window)
{
    start_playlist_ui(app);
    open_playlist_ui_page(app, "/playlist/81");
    GtkEditable *browser = open_local_find(window);
    set_local_find(window, browser, "selected", 1);
    GeezerController *controller = geezer_application_test_controller(app);
    const gchar *paths[] = {FIXTURE_LINK, "/track/91", FIXTURE_LINK};
    g_assert_true(geezer_controller_queue_paths(controller, paths, G_N_ELEMENTS(paths), GEEZER_QUEUE_APPEND));
    GPtrArray *queue = geezer_controller_queue(controller);
    while (queue->len < 4) g_main_context_iteration(NULL, TRUE);
    guint64 revision = geezer_controller_queue_revision(controller);
    guint64 serials[4];
    for (guint i = 0; i < 4; ++i) serials[i] = ((GeezerQueueItem *)queue->pdata[i])->serial;
    playlist_queue_button(app, window);
    GtkWidget *pane = find_named(GTK_WIDGET(window), "queue-pane");
    GtkWidget *list = find_named(pane, "queue-list");
    GtkSingleSelection *selection = GTK_SINGLE_SELECTION(gtk_list_view_get_model(GTK_LIST_VIEW(list)));
    GListModel *model = G_LIST_MODEL(selection);
    gtk_single_selection_set_selected(selection, 3);
    GtkWidget *button = find_named(pane, "queue-find-button");
    gtk_test_accessible_assert_property(button, GTK_ACCESSIBLE_PROPERTY_LABEL, "Find in Queue");
    g_signal_emit_by_name(button, "clicked");
    GtkEditable *entry = GTK_EDITABLE(find_named(pane, "queue-find-entry"));
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_assert_true(gtk_widget_get_mapped(GTK_WIDGET(entry)));
    gtk_editable_set_text(entry, "QUAR glas");
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_assert_cmpuint(g_list_model_get_n_items(model), ==, 1);
    g_assert_nonnull(find_label_if(list, "First track", gtk_widget_get_mapped));
    g_assert_nonnull(find_label_if(list, "Up Next", gtk_widget_get_mapped));
    gtk_editable_set_text(entry, "not here");
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_assert_cmpuint(g_list_model_get_n_items(model), ==, 0);
    g_assert_nonnull(find_label_if(pane, "No matching tracks", gtk_widget_get_mapped));
    gtk_editable_set_text(entry, "fixture");
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_assert_cmpuint(g_list_model_get_n_items(model), ==, 2);
    g_assert_cmpuint(gtk_single_selection_get_selected(selection), ==, 1);
    g_assert_nonnull(find_label_if(pane, "2 of 4 tracks", gtk_widget_get_mapped));
    g_assert_false(g_action_group_get_action_enabled(G_ACTION_GROUP(app), "queue-clear"));
    g_assert_false(g_action_group_get_action_enabled(G_ACTION_GROUP(app), "queue-down"));
    g_assert_false(press_named_key(list, "queue-shortcuts", GDK_KEY_Up, GDK_ALT_MASK));
    GtkWidget *surface = find_named(list, "queue-drag-surface");
    g_autoptr(GtkEventController) drag = named_controller(surface, "queue-drag-source", GTK_TYPE_DRAG_SOURCE);
    GdkContentProvider *provider = NULL;
    g_signal_emit_by_name(drag, "prepare", 1., 1., &provider);
    g_assert_null(provider);
    g_assert_cmpstr(gtk_editable_get_text(browser), ==, "selected");
    wait_find_rows(window, 1);
    g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
    g_assert_null(geezer_controller_current(controller));
    for (guint i = 0; i < 4; ++i)
        g_assert_cmpuint(((GeezerQueueItem *)queue->pdata[i])->serial, ==, serials[i]);

    /* Delete must target the second occurrence, not the second unfiltered row. */
    g_assert_true(press_named_key(list, "queue-shortcuts", GDK_KEY_Delete, 0));
    g_assert_cmpuint(queue->len, ==, 3);
    g_assert_cmpuint(((GeezerQueueItem *)queue->pdata[1])->serial, ==, serials[1]);
    g_assert_cmpuint(g_list_model_get_n_items(model), ==, 1);

    /* The same enabled Undo must yield to the editor and work outside it. */
    revision = geezer_controller_queue_revision(controller);
    g_assert_true(gtk_widget_grab_focus(GTK_WIDGET(entry)));
    g_assert_true(find_focus_within(window, GTK_WIDGET(entry)));
    g_assert_true(g_action_group_get_action_enabled(G_ACTION_GROUP(app), "undo"));
    g_assert_false(press_named_key(GTK_WIDGET(window), "window-shortcuts", GDK_KEY_z, GDK_CONTROL_MASK));
    g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
    g_assert_true(gtk_widget_grab_focus(list));
    g_assert_true(find_focus_within(window, list));
    g_assert_true(press_named_key(GTK_WIDGET(window), "window-shortcuts", GDK_KEY_z, GDK_CONTROL_MASK));
    g_assert_false(g_action_group_get_action_enabled(G_ACTION_GROUP(app), "undo"));
    g_assert_cmpuint(queue->len, ==, G_N_ELEMENTS(serials));
    g_assert_cmpuint(((GeezerQueueItem *)queue->pdata[3])->serial, ==, serials[3]);
    g_assert_cmpuint(g_list_model_get_n_items(model), ==, 2);
    g_action_group_change_action_state(G_ACTION_GROUP(app), "queue", g_variant_new_boolean(FALSE));
    g_assert_cmpuint(g_list_model_get_n_items(model), ==, 0);
    g_assert_cmpstr(gtk_editable_get_text(entry), ==, "");
    playlist_queue_button(app, window);
    g_assert_cmpuint(g_list_model_get_n_items(model), ==, 4);
    g_assert_true(g_action_group_get_action_enabled(G_ACTION_GROUP(app), "queue-clear"));
    g_assert_true(g_action_group_get_action_enabled(G_ACTION_GROUP(app), "queue-down"));
}

static void check_queue_find_keyboard(GeezerApplication *app, GtkWindow *window)
{
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    g_autofree gchar *session = private_mutter_start(window, bus);
    GeezerController *controller = geezer_application_test_controller(app);
    connect_playback_account(controller);
    play_fixture_track(controller);
    geezer_controller_pause(controller);
    const gchar *paths[] = {"/track/123457", FIXTURE_LINK};
    g_assert_true(geezer_controller_queue_paths(controller, paths, 2, GEEZER_QUEUE_APPEND));
    GPtrArray *queue = geezer_controller_queue(controller);
    while (queue->len < 3) g_main_context_iteration(NULL, TRUE);
    guint64 current = geezer_controller_current(controller)->serial;
    guint64 last = ((GeezerQueueItem *)queue->pdata[2])->serial;
    playlist_queue_button(app, window);
    GtkWidget *pane = find_named(GTK_WIDGET(window), "queue-pane");
    GtkWidget *list = find_named(pane, "queue-list");
    GListModel *model = G_LIST_MODEL(gtk_list_view_get_model(GTK_LIST_VIEW(list)));
    GtkWidget *entry = find_named(pane, "queue-find-entry");
    /* Focus the second copy without changing selection. Its menu must act
     * on that occurrence, not the selected/current one. */
    gtk_single_selection_set_selected(GTK_SINGLE_SELECTION(model), 0);
    g_assert_true(gtk_widget_grab_focus(list));
    gtk_list_view_scroll_to(GTK_LIST_VIEW(list), 2, GTK_LIST_SCROLL_FOCUS, NULL);
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_assert_cmpuint(gtk_single_selection_get_selected(GTK_SINGLE_SELECTION(model)), ==, 0);
    g_assert_true(find_focus_within(window, list));
    GtkWidget *focused = gtk_widget_get_focus_child(list);
    g_assert_nonnull(focused);
    GtkMenuButton *menu = GTK_MENU_BUTTON(find_named(focused, "queue-track-menu"));
    g_assert_nonnull(menu);

    /* Keep the press serial current until the Wayland popup has its grab.
     * Sending both releases up front can leave an active button but no popup. */
    find_key_state(bus, session, GDK_KEY_Shift_L, TRUE);
    find_key_state(bus, session, GDK_KEY_F10, TRUE);
    while (!gtk_menu_button_get_active(menu)) g_main_context_iteration(NULL, TRUE);

    GtkWidget *popup = GTK_WIDGET(gtk_menu_button_get_popover(menu));
    gtk_test_widget_wait_for_draw(popup);
    g_assert_true(gtk_widget_get_mapped(popup));
    g_assert_true(find_focus_within(window, popup));
    find_key_state(bus, session, GDK_KEY_F10, FALSE);
    find_key_state(bus, session, GDK_KEY_Shift_L, FALSE);
    GMenuModel *actions = gtk_popover_menu_get_menu_model(GTK_POPOVER_MENU(popup));
    g_autoptr(GVariant) target = find_menu_target(actions, "Remove from Queue", "app.queue-remove");
    g_assert_nonnull(target);
    g_assert_cmpuint(g_variant_get_uint64(target), ==, last);
    find_send_key(bus, session, GDK_KEY_Escape);
    while (gtk_menu_button_get_active(menu)) g_main_context_iteration(NULL, TRUE);
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));

    g_assert_true(gtk_widget_grab_focus(list));
    find_send_key(bus, session, GDK_KEY_e);
    while (!gtk_widget_get_mapped(entry)) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpstr(gtk_editable_get_text(GTK_EDITABLE(entry)), ==, "e");
    g_assert_cmpuint(g_list_model_get_n_items(model), ==, 1);
    g_assert_null(find_css_class(list, "queue-current"));
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, current);
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PAUSED);
    find_send_key(bus, session, GDK_KEY_Escape);
    while (gtk_widget_get_mapped(entry)) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpuint(g_list_model_get_n_items(model), ==, 3);
    g_assert_nonnull(find_css_class(list, "queue-current"));
    g_assert_true(gtk_widget_is_ancestor(gtk_window_get_focus(window), pane));
    find_click_widget(bus, session, window, find_named(pane, "queue-find-button"));
    while (!gtk_widget_get_mapped(entry)) g_main_context_iteration(NULL, TRUE);
    find_send_key(bus, session, GDK_KEY_f);
    while (!*gtk_editable_get_text(GTK_EDITABLE(entry))) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpuint(g_list_model_get_n_items(model), ==, 2);
    g_signal_emit_by_name(list, "activate", 1u);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, last);
    g_assert_cmpuint(g_list_model_get_n_items(model), ==, 1);
    gtk_editable_set_text(GTK_EDITABLE(entry), "");
    g_assert_cmpuint(g_list_model_get_n_items(model), ==, 1); /* No played history. */
    geezer_controller_stop(controller);
    g_variant_unref(find_mutter_call(bus, session, "Stop", NULL));
}

#define FIXTURE_LYRICS_URL "https://lrclib.net/api/get?artist_name=Fixture&track_name=Fixture%20song&album_name=Fixture%20album&duration=30"

static gint lyric_reads;
static GAsyncQueue *lyric_gate;

static long fixture_lyrics(const gchar *url, const gchar *agent, GString *body, GCancellable *cancel)
{
    gint call = g_atomic_int_add(&lyric_reads, 1);
    g_assert_cmpstr(url, ==, FIXTURE_LYRICS_URL);
    g_assert_null(strchr(agent, '@'));
    if (call == 1) return 500;
    g_string_append(body, "{\"artistName\":\"Fixture\",\"trackName\":\"Fixture song\",\"albumName\":\"Fixture album\","
                          "\"duration\":30,\"instrumental\":false,\"syncedLyrics\":\"");
    if (!call || call == 3) {
        g_assert_nonnull(g_async_queue_timeout_pop(lyric_gate, 5 * G_USEC_PER_SEC));
        g_assert_true(g_cancellable_is_cancelled(cancel));
        g_string_append(body, "[00:00]Stale result");
    } else {
        g_string_append(body, "[length:00:30]\\n[00:02.50]<00:02.50>Start <00:02.99>& <test>");
        for (gint i = 3; i < 30; ++i) g_string_append_printf(body, "\\n[00:%02d]Test line %d", i, i);
    }
    g_string_append(body, "\"}");
    return 200;
}

static void assert_lyric_seek(GeezerController *controller, GtkWidget *list, gint index)
{
    while (!geezer_controller_can_switch(controller)) g_main_context_iteration(NULL, TRUE);
    g_assert_true(geezer_controller_active(controller));
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PAUSED);
    GtkListBoxRow *row = gtk_list_box_get_row_at_index(GTK_LIST_BOX(list), index);
    g_assert_nonnull(row);
    g_assert_true(gtk_widget_has_css_class(GTK_WIDGET(row), "current"));
}

static void check_lyrics(GeezerApplication *app, GtkWindow *window)
{
    GtkWidget *root = GTK_WIDGET(window);
    GeezerController *controller = geezer_application_test_controller(app);
    connect_playback_account(controller);
    lyric_gate = g_async_queue_new();
    g_atomic_int_set(&lyric_reads, 0);
    geezer_lyrics_test_request = fixture_lyrics;
    /* Keep all 30 seconds in one read window. The socketpair cannot reconnect
     * with a fresh socket if a seek cancels an in-flight range response. */
    play_fixture_track_at(controller, 6000);
    geezer_controller_pause(controller);
    while (!geezer_controller_can_seek(controller) || geezer_controller_state(controller) != GEEZER_PLAYER_PAUSED)
        g_main_context_iteration(NULL, TRUE);
    assert_lyrics_available(app, window, FALSE);
    geezer_controller_set_show_lyrics(controller, TRUE);
    assert_lyrics_available(app, window, TRUE);
    gtk_test_widget_wait_for_draw(root);
    g_assert_cmpint(g_atomic_int_get(&lyric_reads), ==, 0);
    GtkWidget *toggle = find_named(root, "lyrics-toggle");
    gtk_test_accessible_assert_property(toggle, GTK_ACCESSIBLE_PROPERTY_LABEL, "Lyrics");
    g_assert_null(find_named(root, "lyrics-pane"));
    g_signal_emit_by_name(toggle, "clicked");
    GtkWidget *pane = find_named(root, "lyrics-pane");
    GtkWidget *button = find_named(pane, "lyrics-retry");
    while (!gtk_widget_get_mapped(pane)) g_main_context_iteration(NULL, TRUE);
    g_assert_true(gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(toggle)));
    g_assert_false(gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(find_named(root, "queue-toggle"))));
    g_assert_false(gtk_widget_get_visible(button));
    g_assert_null(find_visible_label(pane, "Show Lyrics"));
    GtkWidget *header = find_css_class(pane, "queue-header");
    GtkWidget *title = find_label_if(header, "Fixture song", gtk_widget_get_mapped);
    GtkWidget *artist = find_label_if(header, "Fixture", gtk_widget_get_mapped);
    g_assert_true(GTK_IS_LABEL(title));
    g_assert_true(GTK_IS_LABEL(artist));
    g_assert_true(gtk_widget_get_next_sibling(title) == artist);
    GdkRGBA ink, title_color, artist_color;
    gtk_widget_get_color(find_css_class(root, "player-title"), &ink);
    gtk_widget_get_color(title, &title_color);
    gtk_widget_get_color(artist, &artist_color);
    g_assert_true(gdk_rgba_equal(&title_color, &ink));
    g_assert_true(gdk_rgba_equal(&artist_color, &ink));
    g_assert_cmpint(gtk_label_get_ellipsize(GTK_LABEL(title)), ==, PANGO_ELLIPSIZE_END);
    g_assert_cmpint(gtk_label_get_ellipsize(GTK_LABEL(artist)), ==, PANGO_ELLIPSIZE_END);

    while (!g_atomic_int_get(&lyric_reads)) gtk_test_widget_wait_for_draw(root);
    g_action_group_activate_action(G_ACTION_GROUP(app), "queue", NULL);
    assert_queue_open(app, window, TRUE);
    g_assert_false(gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(toggle)));
    g_action_group_activate_action(G_ACTION_GROUP(app), "lyrics", NULL);
    g_assert_null(gtk_list_view_get_model(GTK_LIST_VIEW(find_named(root, "queue-list"))));
    g_assert_cmpint(g_atomic_int_get(&lyric_reads), ==, 1);
    g_async_queue_push(lyric_gate, GINT_TO_POINTER(1));
    while (!find_label_if(pane, "Could not load lyrics.", gtk_widget_get_mapped)) g_main_context_iteration(NULL, TRUE);
    g_assert_null(find_visible_label(pane, "Stale result"));
    g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(button)), ==, "Retry");
    g_assert_true(gtk_widget_get_mapped(button));
    g_signal_emit_by_name(button, "clicked");
    GtkWidget *list = find_css_class(pane, "lyrics-lines");
    while (!find_label_if(list, "Start & <test>", gtk_widget_get_mapped)) g_main_context_iteration(NULL, TRUE);
    gtk_test_widget_wait_for_draw(root);
    g_assert_null(find_widget(pane, GTK_TYPE_LINK_BUTTON));
    g_assert_null(find_css_class(list, "current"));
    GtkListBoxRow *row = gtk_list_box_get_row_at_index(GTK_LIST_BOX(list), 18);
    g_signal_emit_by_name(list, "row-activated", row);
    assert_lyric_seek(controller, list, 18);
    GtkScrolledWindow *scroll = GTK_SCROLLED_WINDOW(gtk_widget_get_ancestor(list, GTK_TYPE_SCROLLED_WINDOW));
    GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(scroll);
    while (gtk_adjustment_get_value(adj) < 5.) gtk_test_widget_wait_for_draw(root);
    gtk_adjustment_set_value(adj, 0.);
    GtkWidget *back = find_label_if(pane, "Back to current line", gtk_widget_get_mapped);
    g_assert_nonnull(back);
    geezer_controller_seek(controller, 23 * G_USEC_PER_SEC);
    assert_lyric_seek(controller, list, 21);
    g_assert_cmpfloat(gtk_adjustment_get_value(adj), ==, 0.);
    g_signal_emit_by_name(gtk_widget_get_ancestor(back, GTK_TYPE_BUTTON), "clicked");
    while (gtk_adjustment_get_value(adj) < 5.) gtk_test_widget_wait_for_draw(root);
    g_assert_false(gtk_widget_get_mapped(back));
    GtkWidget *pages = gtk_widget_get_parent(pane);
    GtkPicture *frame = GTK_PICTURE(gtk_widget_get_next_sibling(pages));
    g_assert_false(gtk_widget_get_can_target(GTK_WIDGET(frame)));
    gtk_test_accessible_assert_role(frame, GTK_ACCESSIBLE_ROLE_PRESENTATION);
    g_assert_null(gtk_picture_get_paintable(frame)); /* Earlier switches had animations off. */
    gboolean contrast = adw_style_manager_get_high_contrast(adw_style_manager_get_default());
    g_object_set(gtk_settings_get_default(), "gtk-enable-animations", TRUE, NULL);
    g_action_group_activate_action(G_ACTION_GROUP(app), "queue", NULL);
    assert_queue_open(app, window, TRUE);
    g_assert_cmpint(gtk_picture_get_paintable(frame) != NULL, ==, !contrast);
    g_assert_cmpfloat(gtk_widget_get_opacity(pages), ==, contrast ? 1. : 0.);
    do gtk_test_widget_wait_for_draw(root); while (gtk_picture_get_paintable(frame));
    g_assert_cmpfloat(gtk_widget_get_opacity(pages), ==, 1.);
    GtkListView *queue = GTK_LIST_VIEW(find_named(root, "queue-list"));
    GObject *row_item = g_list_model_get_item(G_LIST_MODEL(gtk_list_view_get_model(queue)), 0);
    GWeakRef weak;
    g_weak_ref_init(&weak, row_item);
    g_object_unref(row_item);
    g_action_group_activate_action(G_ACTION_GROUP(app), "lyrics", NULL);
    g_assert_null(gtk_list_view_get_model(queue));
    g_assert_null(g_weak_ref_get(&weak));
    g_weak_ref_clear(&weak);
    GdkPaintable *snapshot = gtk_picture_get_paintable(frame);
    g_assert_cmpint(snapshot != NULL, ==, !contrast);
    if (snapshot) {
        g_assert_true(gdk_paintable_get_flags(snapshot) & GDK_PAINTABLE_STATIC_CONTENTS);
        GtkSnapshot *render = gtk_snapshot_new();
        gdk_paintable_snapshot(snapshot, render, gtk_widget_get_width(pages), gtk_widget_get_height(pages));
        g_autoptr(GskRenderNode) node = gtk_snapshot_free_to_node(render);
        g_assert_nonnull(node);
    }
    do gtk_test_widget_wait_for_draw(root); while (gtk_picture_get_paintable(frame));
    g_object_set(gtk_settings_get_default(), "gtk-enable-animations", FALSE, NULL);
    g_assert_nonnull(find_label_if(list, "Test line 23", gtk_widget_get_mapped));
    geezer_controller_seek(controller, G_USEC_PER_SEC);
    while (!geezer_controller_can_switch(controller) || gtk_adjustment_get_value(adj) > 0.)
        gtk_test_widget_wait_for_draw(root);
    g_assert_true(geezer_controller_active(controller));
    g_assert_null(find_css_class(list, "current"));
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PAUSED);
    g_assert_cmpint(g_atomic_int_get(&lyric_reads), ==, 3);
    /* Revoke consent first with a loaded sheet, then with a slow read. */
    for (gint reads = 3; reads <= 4; ++reads) {
        geezer_controller_set_show_lyrics(controller, FALSE);
        assert_lyrics_available(app, window, FALSE);
        assert_queue_open(app, window, FALSE);
        g_assert_null(gtk_widget_get_first_child(list));
        g_assert_null(gtk_picture_get_paintable(frame));
        g_assert_false(gtk_widget_get_visible(artist));
        if (reads == 4) g_async_queue_push(lyric_gate, GINT_TO_POINTER(1));
        geezer_controller_set_show_lyrics(controller, TRUE);
        assert_lyrics_available(app, window, TRUE);
        gtk_test_widget_wait_for_draw(root);
        assert_queue_open(app, window, FALSE);
        g_assert_cmpint(g_atomic_int_get(&lyric_reads), ==, reads);
        g_signal_emit_by_name(toggle, "clicked");
        while (g_atomic_int_get(&lyric_reads) == reads) gtk_test_widget_wait_for_draw(root);
    }
    while (!find_label_if(list, "Start & <test>", gtk_widget_get_mapped)) g_main_context_iteration(NULL, TRUE);
    g_assert_null(find_visible_label(pane, "Stale result"));
    geezer_controller_stop(controller);
    g_assert_nonnull(geezer_controller_current(controller));
    g_assert_null(gtk_widget_get_first_child(list));
    g_assert_nonnull(find_visible_label(pane, "Play a track to see its lyrics."));
    g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(title)), ==, "Fixture song");
    const gchar *next = "/track/123457";
    g_assert_true(geezer_controller_queue_paths(controller, &next, 1, GEEZER_QUEUE_APPEND));
    while (geezer_controller_queue(controller)->len < 2) g_main_context_iteration(NULL, TRUE);
    geezer_controller_remove_serial(controller, geezer_controller_current(controller)->serial);
    g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(title)), ==, "Explicit song");
    g_assert_false(gtk_widget_get_visible(artist));
    geezer_controller_remove_serial(controller, geezer_controller_current(controller)->serial);
    g_assert_null(geezer_controller_current(controller));
    g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(title)), ==, "Lyrics");
    g_assert_false(gtk_widget_get_visible(artist));
    g_assert_cmpint(g_atomic_int_get(&lyric_reads), ==, 5);
    g_signal_emit_by_name(toggle, "clicked");
    assert_queue_open(app, window, FALSE);
    geezer_lyrics_test_request = NULL;
    g_clear_pointer(&lyric_gate, g_async_queue_unref);
    g_action_group_activate_action(G_ACTION_GROUP(app), "shortcuts", NULL);
    AdwDialog *dialog = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window));
    g_assert_nonnull(find_visible_label(GTK_WIDGET(dialog), "Show or hide Lyrics"));
    g_assert_nonnull(find_visible_label(GTK_WIDGET(dialog), "Ctrl+L"));
    adw_dialog_force_close(dialog);
}

static void test_lyrics(void) { run_display_fixture(check_lyrics); }

static long fixture_follow(const gchar *url, const gchar *agent, GString *body, GCancellable *cancel)
{
    (void)agent; (void)cancel;
    g_assert_cmpstr(url, ==, FIXTURE_LYRICS_URL);
    g_atomic_int_inc(&lyric_reads);
    g_string_append(body, "{\"artistName\":\"Fixture\",\"trackName\":\"Fixture song\",\"albumName\":\"Fixture album\","
                          "\"duration\":30,\"instrumental\":false,\"syncedLyrics\":\"");
    for (gint i = 0; i < 60; ++i) {
        g_string_append_printf(body, "[00:%02d.%d]Line %d", i / 2, i % 2 * 5, i);
        if (i % 3 == 0) g_string_append(body, " with enough words to wrap across several lines in the lyrics pane");
        g_string_append(body, "\\n");
    }
    g_string_append(body, "[00:29.90]\"}");
    return 200;
}

static int late_duration_transport(void *data, const char *url, const char *json, const char *cookie,
                                   unsigned char **out, size_t *length, char *error, size_t error_size)
{
    if (!strstr(url, "method=song.getListData&"))
        return preferences_transport(data, url, json, cookie, out, length, error, error_size);
    *out = (unsigned char *)g_strdup("{\"results\":{\"data\":[{\"SNG_ID\":123456,\"SNG_TITLE\":\"Fixture song\","
        "\"ART_NAME\":\"Fixture\",\"ALB_TITLE\":\"Fixture album\",\"TRACK_TOKEN\":\"synthetic\"}]}}");
    *length = strlen((const char *)*out);
    return 0;
}

static void check_lyrics_late_duration(GeezerApplication *app, GtkWindow *window)
{
    GeezerController *controller = geezer_application_test_controller(app);
    geezer_controller_test_set_transport(controller, late_duration_transport, NULL);
    connect_playlist_account(controller);
    geezer_controller_set_show_lyrics(controller, TRUE);
    g_atomic_int_set(&lyric_reads, 0);
    geezer_lyrics_test_request = fixture_follow;

    /* Withhold the WAV header until Lyrics sees a verified recording with no duration. */
    SourceAudio *audio = prepare_source_audio(geezer_controller_player(controller), "source-audio", 6000);
    geezer_controller_open_uri(controller, FIXTURE_LINK);
    while (geezer_controller_source_state(controller) != GEEZER_PLAYER_PLAYING) g_main_context_iteration(NULL, TRUE);
    g_assert_true(geezer_controller_current(controller)->track->recording_verified);
    guint64 serial = geezer_controller_current(controller)->serial;
    g_action_group_activate_action(G_ACTION_GROUP(app), "lyrics", NULL);
    GtkWidget *pane = find_named(GTK_WIDGET(window), "lyrics-pane");
    while (!gtk_widget_get_mapped(pane)) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpint(geezer_controller_duration(controller), ==, 0);
    g_assert_nonnull(find_visible_label(pane, "Waiting for track duration…"));
    g_assert_cmpint(g_atomic_int_get(&lyric_reads), ==, 0);

    start_source_audio(audio);
    while (geezer_controller_duration(controller) <= 0) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpint(geezer_controller_duration(controller), ==, 30 * G_USEC_PER_SEC);
    while (!find_label_if(pane, "Line 1", gtk_widget_get_mapped)) {
        g_assert_null(find_visible_label(pane, "Lyrics unavailable for this track."));
        g_main_context_iteration(NULL, TRUE);
    }
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_cmpint(g_atomic_int_get(&lyric_reads), ==, 1);
    geezer_controller_stop(controller);
    geezer_lyrics_test_request = NULL;
}

static void test_lyrics_late_duration(void) { run_display_fixture(check_lyrics_late_duration); }

static void seek_slider(GeezerController *controller, GtkWidget *slider, gdouble seconds)
{
    gboolean handled;
    gint64 target = (gint64)(seconds * G_USEC_PER_SEC);
    g_signal_emit_by_name(slider, "change-value", GTK_SCROLL_JUMP, seconds, &handled);
    gint64 until = g_get_monotonic_time() + G_TIME_SPAN_SECOND;
    while ((!geezer_controller_can_switch(controller) || geezer_controller_position(controller) != target) &&
           g_get_monotonic_time() < until) gtk_test_widget_wait_for_draw(slider);
    g_assert_cmpint(geezer_controller_position(controller), ==, target);
}

static void check_slider_handoff(GeezerApplication *app, GtkWindow *window, gboolean repeat)
{
    GeezerController *controller = geezer_application_test_controller(app);
    GeezerPlayer *player = geezer_controller_player(controller);
    GtkWidget *slider = find_named(GTK_WIDGET(window), "player-position");
    connect_playback_account(controller);
    play_fixture_track(controller);
    geezer_controller_pause(controller);
    while (!geezer_controller_can_seek(controller)) g_main_context_iteration(NULL, TRUE);
    seek_slider(controller, slider, 27.);
    guint64 serial = geezer_controller_current(controller)->serial;
    connect_source_audio(player, "next-audio");
    if (repeat) geezer_controller_set_repeat(controller, GEEZER_REPEAT_TRACK);
    else {
        geezer_controller_play_path(controller, FIXTURE_LINK, TRUE);
        while (geezer_controller_loading(controller)) g_main_context_iteration(NULL, TRUE);
    }
    geezer_controller_play(controller);
    gboolean prepared = FALSE;
    while (!prepared) {
        g_main_context_iteration(NULL, TRUE);
        geezer_controller_test_preparation(controller, NULL, NULL, NULL, &prepared, NULL);
    }
    /* Leave the first buffer of the successor unpublished until change-value. */
    GeezerListeningSnapshot prior, current;
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    do {
        geezer_player_listening_snapshot(player, &prior);
        if (prior.completed) break;
        g_usleep(5 * G_TIME_SPAN_MILLISECOND);
    } while (g_get_monotonic_time() < deadline);
    g_assert_true(prior.completed);
    g_assert_true(gtk_widget_is_sensitive(slider));
    gboolean handled;
    g_signal_emit_by_name(slider, "change-value", GTK_SCROLL_JUMP, 15., &handled);
    g_assert_true(handled);
    geezer_player_listening_snapshot(player, &current);
    g_assert_cmpuint(current.generation, ==, prior.generation + 1);
    g_assert_cmpint(geezer_controller_current(controller)->serial == serial, ==, repeat);
    g_assert_false(geezer_player_get_seek_pending(player));
    g_assert_cmpint(geezer_player_get_resume_position(player), <, G_USEC_PER_SEC);
    /* Check before the next tick can repair a stale GTK default-handler write. */
    g_assert_cmpfloat(gtk_range_get_value(GTK_RANGE(slider)), <, 1.);
    geezer_controller_pause(controller);
    seek_slider(controller, slider, 15.);
    g_assert_cmpfloat(gtk_range_get_value(GTK_RANGE(slider)), ==, 15.);
    geezer_controller_stop(controller);
}

static void check_slider_repeat(GeezerApplication *app, GtkWindow *window) { check_slider_handoff(app, window, TRUE); }
static void check_slider_next(GeezerApplication *app, GtkWindow *window) { check_slider_handoff(app, window, FALSE); }
static void test_slider_repeat(void) { run_display_fixture(check_slider_repeat); }
static void test_slider_next(void) { run_display_fixture(check_slider_next); }

static void assert_lyric_visible(GtkWidget *pane, gint index)
{
    GtkWidget *list = find_css_class(pane, "lyrics-lines");
    GtkWidget *scroll = gtk_widget_get_ancestor(list, GTK_TYPE_SCROLLED_WINDOW);
    GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroll));
    GtkWidget *row = GTK_WIDGET(gtk_list_box_get_row_at_index(GTK_LIST_BOX(list), index));
    g_assert_nonnull(row);
    gint64 until = g_get_monotonic_time() + G_TIME_SPAN_SECOND;
    graphene_rect_t bounds, content;
    gdouble center, target;
    do {
        gtk_test_widget_wait_for_draw(pane);
        g_assert_true(gtk_widget_compute_bounds(row, scroll, &bounds));
        g_assert_true(gtk_widget_compute_bounds(row, list, &content));
        center = bounds.origin.y + bounds.size.height / 2.;
        target = MIN(content.origin.y + content.size.height / 2., gtk_adjustment_get_page_size(adj) * .4);
    } while ((bounds.size.height <= 0 || fabs(center - target) > 1.) && g_get_monotonic_time() < until);
    g_assert_true(gtk_widget_has_css_class(row, "current"));
    g_assert_cmpfloat(bounds.size.height, >, 0.);
    g_assert_cmpfloat_with_epsilon(center, target, 1.1);
    g_assert_cmpfloat(bounds.origin.y, >=, -1.);
    g_assert_cmpfloat(bounds.origin.y + bounds.size.height, <=, gtk_widget_get_height(scroll) + 1.);
    g_assert_null(find_label_if(pane, "Back to current line", gtk_widget_get_mapped));
}

static void check_lyrics_follow(GeezerApplication *app, GtkWindow *window)
{
    GeezerController *controller = geezer_application_test_controller(app);
    connect_playback_account(controller);
    geezer_controller_set_show_lyrics(controller, TRUE);
    geezer_lyrics_test_request = fixture_follow;
    play_fixture_track_at(controller, 6000);
    geezer_controller_pause(controller);
    while (!geezer_controller_can_seek(controller) || geezer_controller_state(controller) != GEEZER_PLAYER_PAUSED)
        g_main_context_iteration(NULL, TRUE);
    GtkWidget *slider = find_named(GTK_WIDGET(window), "player-position");
    gtk_test_widget_wait_for_draw(slider);
    g_assert_true(gtk_widget_is_sensitive(slider));
    seek_slider(controller, slider, 27.25);
    g_object_set(gtk_settings_get_default(), "gtk-enable-animations", TRUE, NULL);
    g_action_group_activate_action(G_ACTION_GROUP(app), "lyrics", NULL);
    GtkWidget *pane = find_named(GTK_WIDGET(window), "lyrics-pane");
    while (!find_label_if(pane, "Line 59", gtk_widget_get_mapped)) g_main_context_iteration(NULL, TRUE);
    assert_lyric_visible(pane, 54);
    /* The first advance unbolds a wrapped line near the old scroll limit. */
    geezer_controller_play(controller);
    while (geezer_controller_position(controller) < 27500000) g_main_context_iteration(NULL, TRUE);
    geezer_controller_pause(controller);
    gint current = geezer_controller_position(controller) / (G_USEC_PER_SEC / 2);
    g_assert_cmpint(current, >=, 55);
    assert_lyric_visible(pane, current);
    const gint targets[] = {59, 2, 58, 13, 54, 57, 59};
    for (guint i = 0; i < G_N_ELEMENTS(targets); ++i) {
        seek_slider(controller, slider, targets[i] * .5 + .25);
        assert_lyric_visible(pane, targets[i]);
    }
    /* Reverse an animated seek before it settles. */
    seek_slider(controller, slider, 25.25);
    gtk_test_widget_wait_for_draw(pane);
    seek_slider(controller, slider, 29.75);
    assert_lyric_visible(pane, 59);
    /* Reopening on the very same cue must not leave the sheet scrolled away. */
    GtkWidget *list = find_css_class(pane, "lyrics-lines");
    GtkWidget *scroll = gtk_widget_get_ancestor(list, GTK_TYPE_SCROLLED_WINDOW);
    gtk_adjustment_set_value(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroll)), 0);
    g_assert_nonnull(find_label_if(pane, "Back to current line", gtk_widget_get_mapped));
    g_object_set(gtk_settings_get_default(), "gtk-enable-animations", FALSE, NULL);
    g_action_group_activate_action(G_ACTION_GROUP(app), "queue", NULL);
    g_action_group_activate_action(G_ACTION_GROUP(app), "lyrics", NULL);
    assert_lyric_visible(pane, 59);
    gtk_adjustment_set_value(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroll)), 0);
    g_action_group_activate_action(G_ACTION_GROUP(app), "lyrics", NULL);
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_action_group_activate_action(G_ACTION_GROUP(app), "lyrics", NULL);
    assert_lyric_visible(pane, 59);
    seek_slider(controller, slider, 3.25);
    seek_slider(controller, slider, 28.75);
    assert_lyric_visible(pane, 57);
    seek_slider(controller, slider, 29.95);
    g_assert_null(find_css_class(list, "current")); /* Explicit end cue, not a missing line. */
    geezer_controller_stop(controller);
    geezer_lyrics_test_request = NULL;
}

static void test_lyrics_follow(void) { run_display_fixture(check_lyrics_follow); }

static void test_queue_find(void) { run_display_fixture(check_queue_find); }
static void test_queue_find_keyboard(void) { run_private_mutter_fixture(check_queue_find_keyboard); }

static void check_queue_menu_promotion(GeezerApplication *app, GtkWindow *window)
{
    GeezerController *controller = geezer_application_test_controller(app);
    connect_playback_account(controller);
    const gchar *paths[] = {FIXTURE_LINK};
    g_assert_true(geezer_controller_queue_paths(controller, paths, 1, GEEZER_QUEUE_NEXT));
    GPtrArray *queue = geezer_controller_queue(controller);
    while (!queue->len) g_main_context_iteration(NULL, TRUE);
    g_assert_null(geezer_controller_current(controller));
    guint64 serial = ((GeezerQueueItem *)queue->pdata[0])->serial;
    connect_source_audio(geezer_controller_player(controller), "source-audio");

    GtkMenuButton *button = playlist_queue_button(app, window);
    g_autoptr(GtkPopoverMenu) upcoming = open_parent_menu(button);
    g_assert_true(menu_has_action(gtk_popover_menu_get_menu_model(upcoming), "app.queue-next-item"));
    geezer_controller_play_serial(controller, serial);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_false(gtk_widget_get_mapped(GTK_WIDGET(upcoming)));
    button = playlist_queue_button(app, window);
    assert_unbuilt_menu(button);
    GMenuModel *current = inspect_row_menu(button);
    assert_copy_link(current, "/track/123456");
    g_assert_false(menu_has_action(current, "app.queue-next-item"));
    g_autoptr(GVariant) remove = find_menu_target(current, "Remove from Queue", "app.queue-remove");
    g_assert_nonnull(remove);
    g_assert_cmpuint(g_variant_get_uint64(remove), ==, serial);
    geezer_controller_stop(controller);
}

/* GTK can keep several menu pages in the tree, including a back item with
 * the same title. Only activate the item the user can currently reach. */
static GtkWidget *mapped_menu_item(GtkWidget *menu, const gchar *text)
{
    GtkWidget *label = find_label_if(menu, text, gtk_widget_get_mapped);
    if (!label) return NULL;
    for (GtkWidget *item = gtk_widget_get_parent(label); item && !GTK_IS_POPOVER(item); item = gtk_widget_get_parent(item))
        if (gtk_widget_class_get_activate_signal(GTK_WIDGET_GET_CLASS(item))) return item;
    return NULL;
}

static void enter_add_submenu(GtkPopoverMenu *popover)
{
    GtkWidget *menu = GTK_WIDGET(popover);
    GtkWidget *opener = mapped_menu_item(menu, "Add to Playlist");
    g_assert_nonnull(opener);
    g_assert_true(gtk_widget_grab_focus(opener));
    g_assert_true(gtk_widget_activate(opener));
}

static GtkPopoverMenu *open_loading_submenu(GtkMenuButton *button, PlaylistUi *ui)
{
    gint before = g_atomic_int_get(&ui->menu_reads);
    GtkPopoverMenu *popover = open_parent_menu(button);
    g_assert_cmpint(g_atomic_int_get(&ui->menu_reads), ==, before);
    g_atomic_int_set(&ui->expect_read, TRUE);
    enter_add_submenu(popover);
    wait_for_menu_read(ui, before + 1);
    g_assert_null(find_label_if(GTK_WIDGET(popover), "Second owned", gtk_widget_get_mapped));
    g_assert_cmpint(playlist_write_count(ui), ==, 0);
    return popover;
}

static GtkPopoverMenu *open_browse_submenu(GeezerApplication *app, GtkWindow *window, PlaylistUi *ui)
{
    open_playlist_ui_page(app, "/album/51");
    return open_loading_submenu(playlist_track_button(window, "Selected track"), ui);
}

static GtkPopoverMenu *open_cached_submenu(GtkMenuButton *button, const gchar *choice)
{
    GtkPopoverMenu *popover = open_parent_menu(button);
    enter_add_submenu(popover);
    GtkWidget *menu = GTK_WIDGET(popover);
    while (!find_label_if(menu, choice, gtk_widget_get_mapped)) {
        g_assert_null(find_label_if(menu, "Loading playlists…", gtk_widget_get_mapped));
        g_main_context_iteration(NULL, TRUE);
    }
    g_assert_null(find_label_if(menu, "Loading playlists…", gtk_widget_get_mapped));
    return popover;
}

static GtkWidget *assert_destinations(GtkPopoverMenu *popover)
{
    GtkWidget *menu = GTK_WIDGET(popover), *second;
    while (!(second = mapped_menu_item(menu, "Second owned"))) g_main_context_iteration(NULL, TRUE);
    GtkWidget *first = mapped_menu_item(menu, "First owned");
    g_assert_nonnull(first);
    g_assert_true(gtk_widget_is_sensitive(first));
    g_assert_true(gtk_widget_is_sensitive(second));
    g_assert_null(find_label_if(menu, "Foreign list", gtk_widget_get_mapped));
    g_assert_null(find_label_if(menu, "Unverified list", gtk_widget_get_mapped));
    return second;
}

static GVariant *second_playlist_target(GtkMenuButton *button)
{
    GVariant *target = find_menu_target(button_menu_model(button), "Second owned", "playlist.add");
    g_assert_nonnull(target);
    g_assert_true(g_variant_is_of_type(target, G_VARIANT_TYPE_STRING));
    g_assert_cmpstr(g_variant_get_string(target, NULL), ==, "/playlist/84");
    return target;
}

static void check_playlist_add(GeezerApplication *app, GtkWindow *window, gboolean queue)
{
    PlaylistUi *ui = start_playlist_ui(app);
    /* Exercise the browse submenu at a compact width and Queue at the default width. */
    if (!queue) {
        gtk_window_set_default_size(window, 680, 640);
        while (gtk_widget_get_width(GTK_WIDGET(window)) > 700) g_main_context_iteration(NULL, TRUE);
    }
    /* In the Queue case the only browsed row is /track/91, not the queued /track/92. */
    open_playlist_ui_page(app, queue ? "/playlist/84" : "/album/51");
    GtkMenuButton *button = queue ? playlist_queue_button(app, window) : playlist_track_button(window, "Selected track");
    g_autoptr(GtkPopoverMenu) menu = open_loading_submenu(button, ui);
    deliver_menu(ui, MENU_ORIGINAL);
    g_autoptr(GtkWidget) second = g_object_ref(assert_destinations(menu));
    g_assert_null(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)));
    g_autoptr(GVariant) target = second_playlist_target(button);
    g_atomic_int_set(&ui->expected_write, PLAYLIST_ADD);
    g_assert_true(gtk_widget_activate(second));
    while (!ui->edits_confirmed || gtk_widget_get_mapped(second)) g_main_context_iteration(NULL, TRUE);
    /* Replay the original local action from its closed menu, not the window. */
    gtk_widget_activate_action_variant(second, "playlist.add", target);
    if (queue) g_action_group_change_action_state(G_ACTION_GROUP(app), "queue", g_variant_new_boolean(FALSE));
    open_playlist_ui_page(app, "/playlist/84");
    GtkMenuButton *again = playlist_track_button(window, "Selected track");
    g_autoptr(GtkPopoverMenu) warm = open_cached_submenu(again, "Second owned");
    g_assert_true(has_add_submenu(gtk_popover_menu_get_menu_model(warm)));
    assert_destinations(warm);
    g_assert_cmpint(g_atomic_int_get(&ui->menu_reads), ==, 1);
    g_assert_cmpint(playlist_write_count(ui), ==, 1);
    g_assert_cmpuint(ui->edits_confirmed, ==, 1);
    assert_playlist_queue_unchanged(app, ui->queue_revision);
}

static void check_browse_playlist_add(GeezerApplication *app, GtkWindow *window) { check_playlist_add(app, window, FALSE); }
static void check_queue_playlist_add(GeezerApplication *app, GtkWindow *window) { check_playlist_add(app, window, TRUE); }

static void assert_abandoned_menu(GtkPopoverMenu *menu, PlaylistUi *ui)
{
    /* A closed popover could still have accepted a stale result offscreen. */
    g_assert_false(menu_has_action(gtk_popover_menu_get_menu_model(menu), "playlist.add"));
    g_assert_cmpint(playlist_write_count(ui), ==, 0);
}

static void check_submenu_cancel(GeezerApplication *app, GtkWindow *window)
{
    PlaylistUi *ui = start_playlist_ui(app);
    g_autoptr(GtkPopoverMenu) menu = open_browse_submenu(app, window, ui);
    gtk_popover_popdown(GTK_POPOVER(menu));
    while (gtk_widget_get_mapped(GTK_WIDGET(menu))) g_main_context_iteration(NULL, TRUE);
    deliver_menu(ui, MENU_ORIGINAL);
    assert_abandoned_menu(menu, ui);
    g_assert_false(gtk_widget_get_mapped(GTK_WIDGET(menu)));
    assert_playlist_queue_unchanged(app, ui->queue_revision);
}

static void check_submenu_disconnect(GeezerApplication *app, GtkWindow *window)
{
    PlaylistUi *ui = start_playlist_ui(app);
    g_autoptr(GtkPopoverMenu) menu = open_browse_submenu(app, window, ui);
    GeezerController *controller = geezer_application_test_controller(app);
    GeezerConfig disconnected = {0};
    geezer_controller_set_account(controller, &disconnected);
    /* Even reverifying the same account must not revive the old operation. */
    connect_playlist_account(controller);
    g_assert_null(geezer_controller_playlists(controller));
    g_async_queue_push(ui->menu_gate, GINT_TO_POINTER(MENU_ORIGINAL));
    /* The reverified account's first read must reach the gateway itself: an
     * obsolete populated result must not satisfy it or refill the old menu. */
    g_atomic_int_set(&ui->expect_read, TRUE);
    g_assert_true(geezer_controller_ensure_playlists(controller));
    wait_for_menu_read(ui, 2);
    g_assert_null(geezer_controller_playlists(controller));
    deliver_menu(ui, MENU_EMPTY);
    g_assert_cmpuint(geezer_controller_playlists(controller)->length, ==, 0);
    g_assert_cmpuint(ui->playlists_changed, ==, 1);
    assert_abandoned_menu(menu, ui);
}

static void check_submenu_detach(GeezerApplication *app, GtkWindow *window)
{
    PlaylistUi *ui = start_playlist_ui(app);
    g_autoptr(GtkPopoverMenu) menu = open_browse_submenu(app, window, ui);
    g_application_hold(G_APPLICATION(app));
    gtk_window_close(window);
    g_assert_null(gtk_application_get_windows(GTK_APPLICATION(app)));
    deliver_menu(ui, MENU_ORIGINAL);
    assert_abandoned_menu(menu, ui);
    g_assert_null(gtk_application_get_windows(GTK_APPLICATION(app)));
    assert_playlist_queue_unchanged(app, ui->queue_revision);
    g_application_release(G_APPLICATION(app));
}

static void check_submenu_rebind(GeezerApplication *app, GtkWindow *window)
{
    PlaylistUi *ui = start_playlist_ui(app);
    open_playlist_ui_page(app, "/album/51");
    g_autoptr(GtkMenuButton) button = g_object_ref(playlist_track_button(window, "First track"));
    g_autoptr(GtkPopoverMenu) original = open_loading_submenu(button, ui);
    deliver_menu(ui, MENU_ORIGINAL);
    GtkWidget *second = assert_destinations(original);
    /* Retain the destination's action scope even if GTK discards its row. */
    g_autoptr(GtkWidget) stale_menu = g_object_ref(gtk_widget_get_ancestor(second, GTK_TYPE_POPOVER));
    g_autoptr(GVariant) target = second_playlist_target(button);

    /* Drop the originating row. Even with a new menu offering the very same
     * destination for another track, replaying the old choice is not a click. */
    open_playlist_ui_page(app, "/playlist/81");
    GtkMenuButton *replacement = playlist_track_button(window, "Selected track");
    assert_unbuilt_menu(button);
    assert_unbuilt_menu(replacement);
    g_autoptr(GtkPopoverMenu) current = open_cached_submenu(replacement, "Second owned");
    g_assert_true(current != original);
    GtkWidget *valid = assert_destinations(current);
    gtk_widget_activate_action_variant(stale_menu, "playlist.add", target);
    /* The real click must still be admitted. The fake accepts only /track/92,
     * not the stale row's /track/91, even if its worker arrives later. */
    g_atomic_int_set(&ui->expected_write, PLAYLIST_ADD);
    g_assert_true(gtk_widget_activate(valid));
    while (!ui->edits_confirmed) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpint(g_atomic_int_get(&ui->menu_reads), ==, 1);
    g_assert_cmpint(playlist_write_count(ui), ==, 1);
    assert_playlist_queue_unchanged(app, ui->queue_revision);
}

static void check_submenu_read_error(GeezerApplication *app, GtkWindow *window)
{
    PlaylistUi *ui = start_playlist_ui(app);
    g_autoptr(GtkPopoverMenu) menu = open_browse_submenu(app, window, ui);
    deliver_menu(ui, MENU_FAILURE);
    while (!find_label_if(GTK_WIDGET(menu), ui->read_error, gtk_widget_get_mapped)) g_main_context_iteration(NULL, TRUE);
    g_assert_null(geezer_controller_playlists(geezer_application_test_controller(app)));
    g_assert_false(menu_has_action(gtk_popover_menu_get_menu_model(menu), "playlist.add"));
    g_assert_cmpint(g_atomic_int_get(&ui->menu_reads), ==, 1);
    g_assert_cmpint(playlist_write_count(ui), ==, 0);
}

static void assert_playlist_grid(GtkWindow *window, const gchar *const *titles, guint n)
{
    GListModel *model = G_LIST_MODEL(assert_browser_models(window, "grid"));
    g_assert_cmpuint(g_list_model_get_n_items(model), ==, n);
    for (guint i = 0; i < n; ++i) {
        g_autoptr(GObject) row = g_list_model_get_item(model, i);
        g_autoptr(GVariant) snapshot = geezer_application_test_row_snapshot(row);
        const gchar *title;
        g_variant_get_child(snapshot, 5, "&s", &title);
        g_assert_cmpstr(title, ==, titles[i]);
    }
}

static void check_shared_playlist_refresh(GeezerApplication *app, GtkWindow *window)
{
    PlaylistUi *ui = start_playlist_ui(app);
    GeezerController *controller = geezer_application_test_controller(app);
    const gchar *original[] = {"First owned", "Foreign list", "Unverified list", "Second owned"};
    const gchar *renamed[] = {"Renamed owned"};

    /* Navigation joins the popup's outstanding cold read. The page includes
     * foreign/unknown owners even though they must never be Add destinations. */
    g_autoptr(GtkPopoverMenu) cold = open_browse_submenu(app, window, ui);
    gtk_popover_popdown(GTK_POPOVER(cold));
    geezer_application_test_navigate(app, "/playlists");
    deliver_menu(ui, MENU_ORIGINAL);
    while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/playlists");
    assert_playlist_grid(window, original, G_N_ELEMENTS(original));
    g_assert_cmpint(g_atomic_int_get(&ui->menu_reads), ==, 1);

    /* On re-entry the grid and a newly opened Queue menu both work before
     * the refresh can reply. Keep that exact menu open across replacement. */
    open_playlist_ui_page(app, "/album/51");
    g_atomic_int_set(&ui->expect_read, TRUE);
    geezer_application_test_navigate(app, "/playlists");
    wait_for_menu_read(ui, 2);
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/playlists");
    assert_playlist_grid(window, original, G_N_ELEMENTS(original));
    g_autoptr(GtkPopoverMenu) menu = open_cached_submenu(playlist_queue_button(app, window), "Second owned");
    assert_destinations(menu);
    deliver_menu(ui, MENU_CHANGED);
    while (!mapped_menu_item(GTK_WIDGET(menu), "Renamed owned")) g_main_context_iteration(NULL, TRUE);
    GMenuModel *choices = gtk_popover_menu_get_menu_model(menu);
    g_autoptr(GVariant) target = find_menu_target(choices, "Renamed owned", "playlist.add");
    g_assert_nonnull(target);
    g_assert_cmpstr(g_variant_get_string(target, NULL), ==, "/playlist/84");
    g_assert_null(find_menu_target(choices, "First owned", "playlist.add"));
    g_assert_null(find_menu_target(choices, "Second owned", "playlist.add"));
    assert_playlist_grid(window, renamed, G_N_ELEMENTS(renamed));
    gtk_popover_popdown(GTK_POPOVER(menu));
    while (gtk_widget_get_mapped(GTK_WIDGET(menu))) g_main_context_iteration(NULL, TRUE);

    GtkListBox *sidebar = GTK_LIST_BOX(find_css_class(GTK_WIDGET(window), "navigation-sidebar"));
    GtkListBoxRow *selected = gtk_list_box_get_selected_row(sidebar);
    g_assert_nonnull(selected);
    g_assert_cmpstr(g_object_get_data(G_OBJECT(selected), "path"), ==, "/playlists");
    g_atomic_int_set(&ui->expect_read, TRUE);
    g_signal_emit_by_name(sidebar, "row-activated", selected);
    wait_for_menu_read(ui, 3);
    assert_playlist_grid(window, renamed, G_N_ELEMENTS(renamed));
    deliver_menu(ui, MENU_EMPTY);
    g_assert_nonnull(geezer_controller_playlists(controller));
    g_assert_cmpuint(geezer_controller_playlists(controller)->length, ==, 0);
    g_assert_cmpuint(geezer_controller_listing(controller)->length, ==, 0);
    g_autoptr(GtkPopoverMenu) empty = open_cached_submenu(playlist_queue_button(app, window), "No editable playlists found.");
    g_assert_false(menu_has_action(gtk_popover_menu_get_menu_model(empty), "playlist.add"));
    g_assert_cmpint(g_atomic_int_get(&ui->menu_reads), ==, 3);
    g_assert_cmpuint(ui->playlists_changed, ==, 3);
    g_assert_cmpint(playlist_write_count(ui), ==, 0);
    assert_playlist_queue_unchanged(app, ui->queue_revision);
}

static void check_remove_completion(GeezerApplication *app, GtkWindow *window, gboolean close)
{
    PlaylistUi *ui = start_playlist_ui(app);
    open_playlist_ui_page(app, "/playlist/84");
    g_autoptr(GVariant) stale = find_menu_target(inspect_row_menu(playlist_track_button(window, "First track")),
        "Remove from This Playlist", "app.playlist-remove");
    g_assert_nonnull(stale);

    open_cold_foreign_detail(app, ui);
    gint foreign_headers = g_atomic_int_get(&ui->foreign_headers);
    g_action_group_activate_action(G_ACTION_GROUP(app), "playlist-remove", g_variant_new("(ss)", "/playlist/82", "/track/92"));

    open_playlist_ui_page(app, "/playlist/81");
    deliver_menu(ui, MENU_ORIGINAL); /* Late membership for 82 must not expose Unfollow on 81. */
    g_assert_null(visible_unfollow(window));
    g_autoptr(GVariant) target = find_menu_target(inspect_row_menu(playlist_track_button(window, "Selected track")),
        "Remove from This Playlist", "app.playlist-remove");
    g_assert_nonnull(target);
    /* Both playlists are owned and both contain /track/91. Only the opened
     * playlist may admit a removal; the valid action must work immediately. */
    g_assert_true(gtk_widget_activate_action_variant(GTK_WIDGET(window), "app.playlist-remove", stale));
    g_atomic_int_set(&ui->expected_write, PLAYLIST_REMOVE);
    g_assert_true(gtk_widget_activate_action_variant(GTK_WIDGET(window), "app.playlist-remove", target));
    if (close) {
        g_application_hold(G_APPLICATION(app));
        gtk_window_close(window);
        g_assert_null(gtk_application_get_windows(GTK_APPLICATION(app)));
        g_assert_cmpuint(ui->edits_confirmed, ==, 0);
    }
    while (!ui->edits_confirmed) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpint(playlist_write_count(ui), ==, 1);
    g_assert_cmpuint(ui->edits_confirmed, ==, 1);
    /* The open playlist refreshes in place. The removed song is still queued. */
    GeezerController *controller = geezer_application_test_controller(app);
    while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpint(g_atomic_int_get(&ui->foreign_headers), ==, foreign_headers); /* not even an edit preflight */
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/playlist/81");
    g_assert_cmpuint(geezer_controller_listing(controller)->length, ==, 1);
    if (close) {
        g_application_activate(G_APPLICATION(app));
        g_application_release(G_APPLICATION(app));
        window = gtk_application_get_active_window(GTK_APPLICATION(app));
        gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    }
    g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(assert_browser_models(window, "list"))), ==, 1);
    g_assert_true(has_add_submenu(inspect_row_menu(playlist_track_button(window, "First track"))));
    assert_playlist_queue_unchanged(app, ui->queue_revision);
}

static void test_playlist_track_menus(void) { run_display_fixture(check_playlist_track_menus); }
static void test_queue_menu_promotion(void) { run_display_fixture(check_queue_menu_promotion); }
static void test_browse_playlist_add(void) { run_display_fixture(check_browse_playlist_add); }
static void test_queue_playlist_add(void) { run_display_fixture(check_queue_playlist_add); }
static void test_submenu_cancel(void) { run_display_fixture(check_submenu_cancel); }
static void test_submenu_disconnect(void) { run_display_fixture(check_submenu_disconnect); }
static void test_submenu_detach(void) { run_display_fixture(check_submenu_detach); }
static void test_submenu_rebind(void) { run_display_fixture(check_submenu_rebind); }
static void check_playlist_remove(GeezerApplication *app, GtkWindow *window) { check_remove_completion(app, window, FALSE); }
static void check_remove_closed(GeezerApplication *app, GtkWindow *window) { check_remove_completion(app, window, TRUE); }
static void test_playlist_remove(void) { run_display_fixture(check_playlist_remove); }
static void test_remove_closed(void) { run_display_fixture(check_remove_closed); }
static void test_submenu_read_error(void) { run_display_fixture(check_submenu_read_error); }
static void test_shared_playlist_refresh(void) { run_display_fixture(check_shared_playlist_refresh); }

static const gchar *const manage_labels[] = {
    [GEEZER_PLAYLIST_DELETE] = "Delete Playlist…", [GEEZER_PLAYLIST_FOLLOW] = "Follow Playlist",
    [GEEZER_PLAYLIST_UNFOLLOW] = "Unfollow Playlist"
};

static GtkMenuButton *detail_button(GtkWindow *window)
{
    GtkWidget *button = find_named(GTK_WIDGET(window), "detail-menu");
    g_assert_true(GTK_IS_MENU_BUTTON(button));
    gtk_test_accessible_assert_property(button, GTK_ACCESSIBLE_PROPERTY_LABEL, "More collection actions");
    return GTK_MENU_BUTTON(button);
}

static void assert_no_management(GtkWindow *window)
{
    g_assert_null(visible_unfollow(window));
    g_assert_false(menu_has_action(button_menu_model(detail_button(window)), "app.playlist-manage"));
}

/* Compare the captured target with an independent row from the displayed listing,
 * not a controller generation (which need not be the display revision). */
static GVariant *management_target(GtkWindow *window, const gchar *path, GeezerPlaylistAction action)
{
    GMenuModel *menu = button_menu_model(detail_button(window));
    g_assert_nonnull(menu);
    g_autoptr(GObject) row = g_list_model_get_item(G_LIST_MODEL(assert_browser_models(window, "list")), 0);
    g_autoptr(GVariant) snapshot = geezer_application_test_row_snapshot(row);
    guint64 revision;
    g_variant_get_child(snapshot, 0, "t", &revision);
    g_autoptr(GVariant) expected = g_variant_ref_sink(g_variant_new("(tsi)", revision, path, (gint)action));
    g_assert_cmpuint(menu_action_count(menu, "app.playlist-manage"), ==, 1);
    GVariant *target = find_menu_target(menu, manage_labels[action], "app.playlist-manage");
    g_assert_nonnull(target);
    g_assert_cmpvariant(target, expected);
    return target;
}

static void activate_manage_item(GtkPopoverMenu *menu, GeezerPlaylistAction action)
{
    GtkWidget *item = mapped_menu_item(GTK_WIDGET(menu), manage_labels[action]);
    g_assert_nonnull(item);
    g_assert_true(gtk_widget_is_sensitive(item));
    g_assert_true(gtk_widget_grab_focus(item));
    g_assert_true(gtk_widget_activate(item));
}

static GtkPopoverMenu *open_cold_foreign(GeezerApplication *app, GtkWindow *window, PlaylistUi *ui)
{
    open_cold_foreign_detail(app, ui);
    assert_no_management(window);
    GtkPopoverMenu *menu = open_parent_menu(detail_button(window));
    assert_no_management(window);
    return menu;
}

static void check_manage_unverified(GeezerApplication *app, GtkWindow *window)
{
    PlaylistUi *ui = start_playlist_ui(app);
    const gchar *pages[] = {"/playlist/83", "/playlist/85", "/album/51"}; /* no owner, nonregular owner, non-playlist */
    for (guint i = 0; i < G_N_ELEMENTS(pages); ++i) {
        open_playlist_ui_page(app, pages[i]);
        GtkMenuButton *button = detail_button(window);
        if (gtk_widget_is_visible(GTK_WIDGET(button)) && gtk_widget_is_sensitive(GTK_WIDGET(button))) {
            g_autoptr(GtkPopoverMenu) menu = open_parent_menu(button);
            assert_no_management(window);
            gtk_menu_button_popdown(button);
        } else assert_no_management(window);
    }
    open_cold_foreign_detail(app, ui);
    deliver_menu(ui, MENU_FAILURE);
    assert_no_management(window);
    g_assert_null(geezer_controller_playlists(geezer_application_test_controller(app)));
    g_clear_pointer(&ui->read_error, g_free);
    open_playlist_ui_page(app, "/album/51");
    g_autoptr(GtkPopoverMenu) cold = open_cold_foreign(app, window, ui);
    deliver_menu(ui, MENU_UNPROVEN); /* The matching row proves presence without proving absence elsewhere. */
    g_autoptr(GVariant) target = management_target(window, "/playlist/82", GEEZER_PLAYLIST_UNFOLLOW);
    g_assert_nonnull(visible_unfollow(window));
    g_assert_nonnull(mapped_menu_item(GTK_WIDGET(cold), manage_labels[GEEZER_PLAYLIST_UNFOLLOW]));
    g_assert_cmpint(playlist_write_count(ui), ==, 0);
    assert_playlist_queue_unchanged(app, ui->queue_revision);
}

static void wait_management_write(PlaylistUi *ui, gint count)
{
    while (g_atomic_int_get(&ui->management_writes) < count) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpint(playlist_write_count(ui), ==, count);
}

static void release_management_ack(PlaylistUi *ui, GeezerPlaylistAction action)
{
    gint reads = g_atomic_int_get(&ui->menu_reads);
    g_atomic_int_set(&ui->expect_read, TRUE);
    g_async_queue_push(ui->ack_gate, GINT_TO_POINTER(1));
    wait_for_menu_read(ui, reads + 1); /* Cache invalidated; hold replacement until the UI is inspected. */
    g_assert_cmpuint(ui->management_confirmed, ==, g_atomic_int_get(&ui->management_writes));
    g_assert_cmpuint(ui->invalidations, ==, ui->management_confirmed);
    g_assert_cmpint(ui->confirmed_action, ==, (gint)action);
}

static void submit_foreign_action(PlaylistUi *ui, GtkWindow *window, GtkPopoverMenu *menu, GeezerPlaylistAction action)
{
    gboolean follow = action == GEEZER_PLAYLIST_FOLLOW;
    gint reads = g_atomic_int_get(&ui->menu_reads), writes = playlist_write_count(ui);
    g_atomic_int_set(&ui->expected_write, follow ? PLAYLIST_FOLLOW : PLAYLIST_UNFOLLOW);
    g_atomic_int_set(&ui->expect_read, TRUE);
    activate_manage_item(menu, action);
    wait_for_menu_read(ui, reads + 1);
    g_async_queue_push(ui->menu_gate, GINT_TO_POINTER(follow ? MENU_EMPTY : MENU_ORIGINAL)); /* write preflight */
    wait_management_write(ui, writes + 1);
    /* A click is not proof of a change: the fake hasn't even returned the ack yet. */
    GeezerPlaylistAction inverse = follow ? GEEZER_PLAYLIST_UNFOLLOW : GEEZER_PLAYLIST_FOLLOW;
    GMenuModel *pending = button_menu_model(detail_button(window));
    if (pending) g_assert_null(find_menu_target(pending, manage_labels[inverse], "app.playlist-manage"));
    release_management_ack(ui, action);
}

static void check_manage_foreign(GeezerApplication *app, GtkWindow *window)
{
    PlaylistUi *ui = start_playlist_ui(app);
    g_autoptr(GtkPopoverMenu) menu = open_cold_foreign(app, window, ui);
    deliver_menu(ui, MENU_EMPTY);
    g_assert_null(visible_unfollow(window));
    g_autoptr(GVariant) follow = management_target(window, "/playlist/82", GEEZER_PLAYLIST_FOLLOW);
    g_assert_nonnull(mapped_menu_item(GTK_WIDGET(menu), manage_labels[GEEZER_PLAYLIST_FOLLOW]));
    gtk_menu_button_popdown(detail_button(window));
    while (gtk_widget_get_mapped(GTK_WIDGET(menu))) g_main_context_iteration(NULL, TRUE);
    g_clear_object(&menu);
    menu = open_parent_menu(detail_button(window)); /* Warm open must not fetch. */
    g_assert_cmpint(g_atomic_int_get(&ui->menu_reads), ==, 1);

    for (guint i = 0; i < 2; ++i) {
        GeezerPlaylistAction action = i ? GEEZER_PLAYLIST_UNFOLLOW : GEEZER_PLAYLIST_FOLLOW;
        MenuReply after = i ? MENU_EMPTY : MENU_ORIGINAL;
        g_autoptr(GVariant) target = management_target(window, "/playlist/82", action);
        /* Replaying Follow after publication must not be interpreted as a toggle. */
        if (i) g_assert_true(gtk_widget_activate_action_variant(GTK_WIDGET(window), "app.playlist-manage", follow));
        submit_foreign_action(ui, window, menu, action);
        g_assert_cmpint(g_atomic_int_get(&ui->menu_reads), ==, 3 + 2 * i);
        g_assert_cmpstr(geezer_controller_path(geezer_application_test_controller(app)), ==, "/playlist/82");
        g_clear_object(&menu);
        menu = open_parent_menu(detail_button(window));
        assert_no_management(window);
        deliver_menu(ui, after);
        g_assert_cmpstr(geezer_controller_path(geezer_application_test_controller(app)), ==, "/playlist/82");
    }
    g_autoptr(GVariant) again = management_target(window, "/playlist/82", GEEZER_PLAYLIST_FOLLOW);
    g_assert_nonnull(mapped_menu_item(GTK_WIDGET(menu), manage_labels[GEEZER_PLAYLIST_FOLLOW]));
    g_assert_cmpint(playlist_write_count(ui), ==, 2);
    assert_playlist_queue_unchanged(app, ui->queue_revision);
}

static void check_foreign_incomplete_refresh(GeezerApplication *app, GtkWindow *window)
{
    PlaylistUi *ui = start_playlist_ui(app);
    GeezerController *controller = geezer_application_test_controller(app);
    play_fixture_track(controller);
    guint64 revision = geezer_controller_queue_revision(controller), serial = geezer_controller_current(controller)->serial;
    GeezerListeningSnapshot before, after;
    geezer_player_listening_snapshot(geezer_controller_player(controller), &before);

    g_autoptr(GtkPopoverMenu) cold = open_cold_foreign(app, window, ui);
    deliver_menu(ui, MENU_EMPTY);
    submit_foreign_action(ui, window, cold, GEEZER_PLAYLIST_FOLLOW);
    g_autoptr(GtkPopoverMenu) refresh = open_parent_menu(detail_button(window));
    assert_no_management(window);
    /* Neither the ack nor a short list missing the target proves membership. */
    deliver_menu(ui, MENU_UNPROVEN_EMPTY);
    assert_no_management(window);
    g_assert_null(mapped_menu_item(GTK_WIDGET(refresh), manage_labels[GEEZER_PLAYLIST_FOLLOW]));
    g_assert_null(mapped_menu_item(GTK_WIDGET(refresh), manage_labels[GEEZER_PLAYLIST_UNFOLLOW]));
    g_assert_cmpint(g_atomic_int_get(&ui->menu_reads), ==, 3);
    g_assert_cmpint(playlist_write_count(ui), ==, 1);
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/playlist/82");
    g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
    g_assert_nonnull(geezer_controller_current(controller));
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PLAYING);
    geezer_player_listening_snapshot(geezer_controller_player(controller), &after);
    g_assert_cmpuint(after.generation, ==, before.generation);
    g_assert_cmpuint(after.pauses, ==, before.pauses);
    g_assert_cmpuint(after.seeks, ==, before.seeks);
    geezer_controller_stop(controller);
}

static AdwAlertDialog *activate_delete_dialog(GtkWindow *window, GtkPopoverMenu *menu)
{
    activate_manage_item(menu, GEEZER_PLAYLIST_DELETE);
    AdwDialog *dialog;
    while (!(dialog = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window))))
        g_main_context_iteration(NULL, TRUE);
    g_assert_true(ADW_IS_ALERT_DIALOG(dialog));
    AdwAlertDialog *alert = ADW_ALERT_DIALOG(dialog);
    g_assert_nonnull(strstr(adw_alert_dialog_get_heading(alert), "First owned"));
    g_assert_cmpstr(adw_alert_dialog_get_default_response(alert), ==, "cancel");
    g_assert_true(adw_alert_dialog_has_response(alert, "cancel"));
    g_assert_true(adw_alert_dialog_has_response(alert, "delete"));
    g_assert_cmpint(adw_alert_dialog_get_response_appearance(alert, "delete"), ==, ADW_RESPONSE_DESTRUCTIVE);
    return g_object_ref(alert);
}

static AdwAlertDialog *open_delete_dialog(GtkWindow *window, GVariant **captured)
{
    g_autoptr(GtkPopoverMenu) menu = open_parent_menu(detail_button(window));
    g_autoptr(GVariant) target = management_target(window, "/playlist/81", GEEZER_PLAYLIST_DELETE);
    if (captured) *captured = g_variant_ref(target);
    return activate_delete_dialog(window, menu);
}

static GtkWidget *response_button(GtkWidget *widget, const gchar *label)
{
    if (GTK_IS_BUTTON(widget) && !g_strcmp0(gtk_button_get_label(GTK_BUTTON(widget)), label)) return widget;
    for (GtkWidget *child = gtk_widget_get_first_child(widget); child; child = gtk_widget_get_next_sibling(child)) {
        GtkWidget *button = response_button(child, label);
        if (button) return button;
    }
    return NULL;
}


static void activate_response(AdwAlertDialog *alert, const gchar *id)
{
    GtkWidget *button = response_button(GTK_WIDGET(alert), adw_alert_dialog_get_response_label(alert, id));
    g_assert_nonnull(button);

    /* AdwDialog is already the visible dialog before its response buttons map.
     * Activating an unrealized GtkButton can succeed without emitting clicked. */
    while (!gtk_widget_get_mapped(button)) g_main_context_iteration(NULL, TRUE);
    g_assert_true(gtk_widget_is_sensitive(button));
    g_assert_true(gtk_widget_grab_focus(button));

    g_assert_true(gtk_widget_activate(button));
}

static void click_response(GtkWindow *window, AdwAlertDialog *alert, const gchar *id)
{
    activate_response(alert, id);
    while (adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) == ADW_DIALOG(alert))
        g_main_context_iteration(NULL, TRUE);
}

static void check_manage_delete_stale(GeezerApplication *app, GtkWindow *window)
{
    PlaylistUi *ui = start_playlist_ui(app);
    open_playlist_ui_page(app, "/playlist/81");
    g_autoptr(GVariant) stale = NULL;
    g_autoptr(AdwAlertDialog) cancel = open_delete_dialog(window, &stale);
    click_response(window, cancel, "cancel");
    g_assert_cmpint(playlist_write_count(ui), ==, 0);
    g_assert_cmpstr(geezer_controller_path(geezer_application_test_controller(app)), ==, "/playlist/81");

    g_autoptr(AdwAlertDialog) pending = open_delete_dialog(window, NULL);
    open_playlist_ui_page(app, "/playlist/84");
    open_playlist_ui_page(app, "/playlist/81"); /* same path, different display revision */
    if (adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) == ADW_DIALOG(pending))
        click_response(window, pending, "delete");
    g_autoptr(GVariant) current = management_target(window, "/playlist/81", GEEZER_PLAYLIST_DELETE);
    g_assert_false(g_variant_equal(stale, current));
    g_assert_true(gtk_widget_activate_action_variant(GTK_WIDGET(window), "app.playlist-manage", stale));
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_assert_null(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)));
    g_assert_cmpint(playlist_write_count(ui), ==, 0);
    assert_playlist_queue_unchanged(app, ui->queue_revision);
}

typedef enum { DELETE_STAY, DELETE_AWAY, DELETE_REOPEN, DELETE_CLOSED } DeleteView;

static void check_delete_completion(GeezerApplication *app, GtkWindow *window, DeleteView view)
{
    PlaylistUi *ui = start_playlist_ui(app);
    open_playlist_ui_page(app, "/playlist/81");
    g_autoptr(AdwAlertDialog) alert = open_delete_dialog(window, NULL);
    g_atomic_int_set(&ui->expected_write, PLAYLIST_DELETE);
    click_response(window, alert, "delete");
    wait_management_write(ui, 1);
    GeezerController *controller = geezer_application_test_controller(app);
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/playlist/81");
    if (view == DELETE_AWAY) open_playlist_ui_page(app, "/playlist/84");
    if (view == DELETE_REOPEN || view == DELETE_CLOSED) {
        g_application_hold(G_APPLICATION(app)); /* Stand in for ongoing background playback. */
        gtk_window_close(window);
        g_assert_null(gtk_application_get_windows(GTK_APPLICATION(app)));
        if (view == DELETE_REOPEN) g_application_activate(G_APPLICATION(app));
    }
    release_management_ack(ui, GEEZER_PLAYLIST_DELETE);
    deliver_menu(ui, MENU_CHANGED);
    while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
    if (view == DELETE_REOPEN || view == DELETE_CLOSED) {
        if (view == DELETE_CLOSED) g_application_activate(G_APPLICATION(app));
        g_application_release(G_APPLICATION(app));
        window = gtk_application_get_active_window(GTK_APPLICATION(app));
        gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    }
    g_assert_cmpstr(geezer_controller_path(controller), ==, view == DELETE_AWAY ? "/playlist/84" : "/playlists");
    if (view == DELETE_AWAY) g_assert_nonnull(find_visible_label(find_named(GTK_WIDGET(window), "detail-header"), "Second owned"));
    else {
        const gchar *titles[] = {"Renamed owned"};
        assert_playlist_grid(window, titles, G_N_ELEMENTS(titles));
    }
    g_assert_cmpint(playlist_write_count(ui), ==, 1);
    assert_playlist_queue_unchanged(app, ui->queue_revision);
}

static void open_verified_playlist_grid(GtkWindow *window, GeezerController *controller, PlaylistUi *ui, MenuReply reply)
{
    /* Exercise the library action without depending on the compositor resizing
     * the window far enough to replace the sidebar with its compact menu. */
    gint reads = g_atomic_int_get(&ui->menu_reads);
    g_atomic_int_set(&ui->expect_read, TRUE);
    g_assert_true(gtk_widget_activate_action(GTK_WIDGET(window), "app.browse", "s", "/playlists"));
    wait_for_menu_read(ui, reads + 1);
    deliver_menu(ui, reply);
    g_assert_nonnull(geezer_controller_playlists(controller));
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/playlists");
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
}

static GtkToggleButton *playlist_filter(GtkWindow *window, const gchar *label)
{
    GtkWidget *heading = find_named(GTK_WIDGET(window), "catalogue-heading-row");
    g_assert_nonnull(find_label_if(heading, "Playlists", gtk_widget_get_mapped));
    GtkWidget *filters = find_named(heading, "playlist-filters");
    g_assert_nonnull(filters);
    GtkWidget *button = response_button(filters, label);
    g_assert_true(GTK_IS_TOGGLE_BUTTON(button));
    g_assert_true(gtk_widget_get_mapped(button));
    return GTK_TOGGLE_BUTTON(button);
}

static void check_local_find_playlist_intersection(GeezerApplication *app, GtkWindow *window)
{
    GeezerEntry cards[] = {
        {.kind=GEEZER_ENTITY_PLAYLIST, .title="Night drive", .path="/playlist/1", .playlist_group=GEEZER_PLAYLIST_PERSONAL},
        {.kind=GEEZER_ENTITY_PLAYLIST, .title="Night sky", .path="/playlist/2", .playlist_group=GEEZER_PLAYLIST_ADDED},
        {.kind=GEEZER_ENTITY_PLAYLIST, .title="Day trip", .path="/playlist/3", .playlist_group=GEEZER_PLAYLIST_ADDED}
    };
    GeezerListing listing = {.entries=cards, .length=G_N_ELEMENTS(cards)};
    geezer_application_test_display_listing(app, &listing, "/playlists");
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_signal_emit_by_name(playlist_filter(window, "Personal"), "clicked");
    GtkEditable *entry = open_local_find(window);
    set_local_find(window, entry, "nig", 1);
    assert_playlist_grid(window, (const gchar *[]){"Night drive"}, 1);
    g_signal_emit_by_name(playlist_filter(window, "Added"), "clicked");
    wait_find_rows(window, 1);
    g_assert_cmpstr(gtk_editable_get_text(entry), ==, "nig");
    assert_playlist_grid(window, (const gchar *[]){"Night sky"}, 1);
    set_local_find(window, entry, "", 2);
    assert_playlist_grid(window, (const gchar *[]){"Night sky", "Day trip"}, 2);
    g_action_group_change_action_state(G_ACTION_GROUP(app), "select", g_variant_new_boolean(TRUE));
    gtk_selection_model_select_item(assert_browser_models(window, "grid"), 1, TRUE);
    set_local_find(window, entry, "nig", 1);
    GtkLabel *selected = GTK_LABEL(find_named(GTK_WIDGET(window), "selection-count"));
    g_assert_cmpstr(gtk_label_get_text(selected), ==, "1 selected · 1 hidden");
    g_signal_emit_by_name(playlist_filter(window, "Personal"), "clicked");
    wait_find_rows(window, 1);
    g_assert_cmpstr(gtk_label_get_text(selected), ==, "0 selected");
    geezer_application_test_display_listing(app, NULL, NULL);
}

static void test_local_find_playlist_intersection(void) { run_display_fixture(check_local_find_playlist_intersection); }

static GtkAdjustment *browser_scroll_range(GtkWindow *window, const gchar *name)
{
    GtkWidget *view = find_named(GTK_WIDGET(window), name);
    for (guint i = 0; i < 6; ++i) gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_assert_true(gtk_widget_get_mapped(view));
    GtkAdjustment *adj = gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(view));
    g_assert_cmpfloat(gtk_adjustment_get_page_size(adj), >, 0);
    g_assert_cmpfloat(gtk_adjustment_get_upper(adj), >, gtk_adjustment_get_page_size(adj));
    return adj;
}

static void check_find_pending_page(GeezerApplication *app, GtkWindow *window)
{
    CatalogueActions actions = {0};
    geezer_application_test_set_action_sink(app, catalogue_action, &actions);
    GeezerEntry tracks[100];
    gchar paths[G_N_ELEMENTS(tracks)][24];
    for (guint i = 0; i < G_N_ELEMENTS(tracks); ++i) {
        g_snprintf(paths[i], sizeof paths[i], "/track/%u", i + 1);
        tracks[i] = (GeezerEntry){.kind=GEEZER_ENTITY_TRACK, .path=paths[i], .play_path=paths[i],
            .title=i % 50 == 2 ? "Needle" : "Track"};
    }
    GeezerListing saved = {.entries=tracks, .length=50, .playable=TRUE, .offset_pages=TRUE};
    GeezerListing playlist = {.entries=tracks + 50, .length=50, .playable=TRUE, .offset_pages=TRUE};
    geezer_application_test_navigate(app, "/loved");
    geezer_application_test_display_listing(app, &saved, "/loved");
    GtkAdjustment *adj = browser_scroll_range(window, "browser-list");
    GtkSingleSelection *selection = GTK_SINGLE_SELECTION(assert_browser_models(window, "list"));
    gtk_single_selection_set_selected(selection, 17);
    gtk_adjustment_set_value(adj, 600);
    g_assert_cmpfloat(gtk_adjustment_get_value(adj), ==, 600);

    /* Type before delivery, both on a new visit and on Back to a saved selection. */
    for (guint back = 0; back < 2; ++back) {
        if (back) g_action_group_activate_action(G_ACTION_GROUP(app), "back", NULL);
        else geezer_application_test_navigate(app, "/playlist/12");
        GtkEditable *find = open_local_find(window);
        gtk_editable_set_text(find, "Needle");
        GtkLabel *status = GTK_LABEL(find_named(GTK_WIDGET(window), "local-find-count"));
        g_assert_cmpstr(gtk_label_get_text(status), ==, "Waiting for this page…");
        geezer_application_test_display_listing(app, back ? &saved : &playlist, back ? "/loved" : "/playlist/12");
        wait_find_rows(window, 1);
        GeezerPageState *state = geezer_application_test_page_state(app);
        g_assert_cmpstr(state->selected_path, ==, back ? paths[17] : NULL);
        g_assert_cmpfloat(state->scroll, ==, back ? 600 : 0);
        geezer_page_state_free(state);
        g_signal_emit_by_name(find, "stop-search");
        adj = browser_scroll_range(window, "browser-list");
        g_assert_cmpuint(gtk_single_selection_get_selected(selection), ==, back ? 17 : GTK_INVALID_LIST_POSITION);
        g_assert_cmpfloat_with_epsilon(gtk_adjustment_get_value(adj), back ? 600 : 0, 1.0);
    }
    geezer_application_test_display_listing(app, NULL, NULL);
    geezer_application_test_set_action_sink(app, NULL, NULL);
    g_clear_pointer(&actions.target, g_variant_unref);
    g_free(actions.name);
}

static void test_find_pending_page(void) { run_display_fixture(check_find_pending_page); }

static void scroll_grid_batch(GtkWindow *window, guint expected)
{
    GtkAdjustment *adj = browser_scroll_range(window, "browser-grid");
    gtk_adjustment_set_value(adj, gtk_adjustment_get_upper(adj));
    wait_find_rows(window, expected);
}

static void check_find_playlist_snapshot(GeezerApplication *app, GtkWindow *window)
{
    PlaylistUi *ui = start_playlist_ui(app);
    GeezerController *controller = geezer_application_test_controller(app);
    open_verified_playlist_grid(window, controller, ui, MENU_LATE_ADDED);
    const GeezerListing *snapshot = geezer_controller_playlists(controller);
    GtkWidget *more = find_named(GTK_WIDGET(window), "browser-more");
    g_assert_false(gtk_widget_get_visible(more));
    g_assert_null(geezer_controller_deletable_playlist(controller, "/playlist/87"));
    g_assert_cmpint(geezer_controller_playlist_follow_state(controller, "/playlist/86"), ==, GEEZER_FAVOURITE_UNKNOWN);
    GtkEditable *find = open_local_find(window);
    set_local_find(window, find, "lat", 2);
    assert_local_find_count(window, 2, 52);
    assert_playlist_grid(window, (const gchar *[]){"Later followed", "Later owned"}, 2);
    g_assert_false(gtk_widget_get_visible(more));
    g_assert_cmpstr(geezer_controller_deletable_playlist(controller, "/playlist/87"), ==, "Later owned");
    g_assert_cmpint(geezer_controller_playlist_follow_state(controller, "/playlist/86"), ==, GEEZER_FAVOURITE_YES);
    set_local_find(window, find, "follow", 1);
    g_assert_null(geezer_controller_deletable_playlist(controller, "/playlist/87"));
    g_signal_emit_by_name(playlist_filter(window, "Personal"), "clicked");
    wait_find_rows(window, 0);
    assert_local_find_count(window, 0, 1);
    g_assert_cmpint(geezer_controller_playlist_follow_state(controller, "/playlist/86"), ==, GEEZER_FAVOURITE_UNKNOWN);
    g_signal_emit_by_name(playlist_filter(window, "All"), "clicked");
    wait_find_rows(window, 1);
    set_local_find(window, find, "", 50);
    g_assert_false(gtk_widget_get_visible(more));
    g_assert_cmpint(geezer_controller_playlist_follow_state(controller, "/playlist/86"), ==, GEEZER_FAVOURITE_UNKNOWN);
    scroll_grid_batch(window, 52);
    g_assert_cmpint(geezer_controller_playlist_follow_state(controller, "/playlist/86"), ==, GEEZER_FAVOURITE_YES);
    g_assert_cmpstr(geezer_controller_deletable_playlist(controller, "/playlist/87"), ==, "Later owned");
    g_assert_true(snapshot == geezer_controller_playlists(controller));
    g_assert_cmpint(g_atomic_int_get(&ui->menu_reads), ==, 1);
    g_assert_cmpint(playlist_write_count(ui), ==, 0);
}

static void test_find_playlist_snapshot(void) { run_display_fixture(check_find_playlist_snapshot); }

static void assert_sort_menu(GtkDropDown *sort, const gchar *const *labels, guint count, const gchar *selected)
{
    g_assert_true(gtk_widget_is_visible(GTK_WIDGET(sort)));
    g_assert_cmpuint(g_list_model_get_n_items(gtk_drop_down_get_model(sort)), ==, count);
    for (guint i = 0; i < count; ++i) g_assert_cmpuint(sort_option(sort, labels[i]), ==, i);
    g_assert_cmpuint(gtk_drop_down_get_selected(sort), ==, sort_option(sort, selected));
}

static void assert_playlist_sort(GtkDropDown *sort, gboolean personal, const gchar *selected)
{
    const gchar *common[] = {"Recently added", "A–Z"};
    const gchar *owned[] = {"Recently added", "Recently updated", "A–Z"};
    assert_sort_menu(sort, personal ? owned : common, personal ? G_N_ELEMENTS(owned) : G_N_ELEMENTS(common), selected);
}

static void check_playlist_filters(GeezerApplication *app, GtkWindow *window)
{
    PlaylistUi *ui = start_playlist_ui(app);
    GeezerController *controller = geezer_application_test_controller(app);
    open_verified_playlist_grid(window, controller, ui, MENU_SORT_DATES);
    GtkToggleButton *all = playlist_filter(window, "All"), *personal = playlist_filter(window, "Personal");
    GtkToggleButton *added = playlist_filter(window, "Added");
    GtkWidget *filters = find_named(GTK_WIDGET(window), "playlist-filters");
    g_assert_true(gtk_widget_has_css_class(filters, "linked"));
    g_assert_cmpint(gtk_widget_get_margin_start(filters), ==, 12);
    g_assert_cmpint(gtk_box_get_spacing(GTK_BOX(filters)), ==, 0);
    GtkDropDown *sort = GTK_DROP_DOWN(find_named(GTK_WIDGET(window), "catalogue-sort"));
    const gchar *by_addition[] = {"Elm", "Cedar", "Ash", "Dune", "Birch", "Fog"};
    assert_playlist_sort(sort, FALSE, "Recently added");
    assert_playlist_grid(window, by_addition, G_N_ELEMENTS(by_addition));
    g_assert_true(gtk_toggle_button_get_active(all));
    g_assert_false(gtk_toggle_button_get_active(personal));
    g_assert_false(gtk_toggle_button_get_active(added));

    /* Updated is only meaningful on Personal. Check both exits: its menu
     * index on Personal is also the index of A–Z on the other shelves. */
    GtkToggleButton *exits[] = {all, added};
    for (guint i = 0; i < G_N_ELEMENTS(exits); ++i) {
        g_signal_emit_by_name(personal, "clicked");
        g_assert_true(gtk_toggle_button_get_active(personal));
        assert_playlist_sort(sort, TRUE, "Recently added");
        assert_playlist_grid(window, (const gchar *[]){"Cedar", "Ash", "Birch"}, 3);
        choose_sort(sort, "Recently updated");
        assert_playlist_grid(window, (const gchar *[]){"Birch", "Cedar", "Ash"}, 3);
        g_signal_emit_by_name(exits[i], "clicked");
        g_assert_true(gtk_toggle_button_get_active(exits[i]));
        assert_playlist_sort(sort, FALSE, "Recently added");
        if (exits[i] == all) assert_playlist_grid(window, by_addition, G_N_ELEMENTS(by_addition));
        else assert_playlist_grid(window, (const gchar *[]){"Elm", "Dune"}, 2);
    }

    g_signal_emit_by_name(personal, "clicked");
    choose_sort(sort, "Recently updated");
    /* Select provider row 2 at display position 0. A new sort must move the
     * selection with Birch rather than leaving it on the first card. */
    g_autoptr(GObject) first = g_list_model_get_item(G_LIST_MODEL(assert_browser_models(window, "grid")), 0);
    g_autoptr(GVariant) snapshot = geezer_application_test_row_snapshot(first);
    guint64 revision;
    g_variant_get_child(snapshot, 0, "t", &revision);
    g_autoptr(GVariant) expected = g_variant_ref_sink(g_variant_new("(tssuus)", revision,
        "", "/playlist/84", 2u, 0u, "Birch"));
    g_assert_cmpvariant(snapshot, expected);
    g_action_group_activate_action(G_ACTION_GROUP(app), "select-item",
        g_variant_new("(tssu)", revision, "/playlists", "/playlist/84", 2u));
    g_assert_true(selection_mode(app));
    assert_selected_rows(assert_browser_models(window, "grid"), (const guint[]){0}, 1);
    choose_sort(sort, "A–Z");
    assert_playlist_grid(window, (const gchar *[]){"Ash", "Birch", "Cedar"}, 3);
    assert_selected_rows(assert_browser_models(window, "grid"), (const guint[]){1}, 1);
    CatalogueActions actions = {0};
    geezer_application_test_set_action_sink(app, catalogue_action, &actions);
    g_action_group_activate_action(G_ACTION_GROUP(app), "selection-next", NULL);
    assert_batch_action(&actions, "queue-next", (const gchar *[]){"/playlist/84"}, 1);
    geezer_application_test_selection_batch_finished(app, geezer_application_test_selection_batch(app), TRUE);
    geezer_application_test_set_action_sink(app, NULL, NULL);
    g_variant_unref(actions.target);
    g_free(actions.name);

    g_signal_emit_by_name(all, "clicked");
    g_assert_false(gtk_toggle_button_get_active(personal));
    assert_playlist_sort(sort, FALSE, "A–Z");
    assert_playlist_grid(window, (const gchar *[]){"Ash", "Birch", "Cedar", "Dune", "Elm", "Fog"}, 6);
    g_signal_emit_by_name(added, "clicked");
    g_assert_false(gtk_toggle_button_get_active(all));
    g_assert_true(gtk_toggle_button_get_active(added));
    assert_playlist_sort(sort, FALSE, "A–Z");
    assert_playlist_grid(window, (const gchar *[]){"Dune", "Elm"}, 2);
    /* The picker still shows all and only editable destinations, in provider order. */
    GtkMenuButton *queue = playlist_queue_button(app, window);
    g_autoptr(GtkPopoverMenu) menu = open_cached_submenu(queue, "Birch");
    g_autoptr(GMenuModel) destinations = find_add_destinations(button_menu_model(queue));
    const gchar *names[] = {"Cedar", "Birch", "Ash"}, *paths[] = {"/playlist/81", "/playlist/84", "/playlist/88"};
    g_assert_nonnull(destinations);
    g_assert_cmpint(g_menu_model_get_n_items(destinations), ==, G_N_ELEMENTS(names));
    for (guint i = 0; i < G_N_ELEMENTS(names); ++i) {
        g_autofree gchar *label = NULL;
        g_assert_true(g_menu_model_get_item_attribute(destinations, i, G_MENU_ATTRIBUTE_LABEL, "s", &label));
        g_assert_cmpstr(label, ==, names[i]);
        g_autoptr(GVariant) target = find_menu_target(destinations, label, "playlist.add");
        g_assert_nonnull(target);
        g_assert_cmpstr(g_variant_get_string(target, NULL), ==, paths[i]);
    }
    gtk_menu_button_popdown(queue);
    while (gtk_widget_get_mapped(GTK_WIDGET(menu))) g_main_context_iteration(NULL, TRUE);
    g_action_group_change_action_state(G_ACTION_GROUP(app), "queue", g_variant_new_boolean(FALSE));

    open_verified_playlist_grid(window, controller, ui, MENU_LATE_ADDED);
    g_assert_true(gtk_toggle_button_get_active(playlist_filter(window, "Added")));
    assert_playlist_grid(window, (const gchar *[]){"Later followed"}, 1);
    g_assert_cmpint(g_atomic_int_get(&ui->menu_reads), ==, 2);
    g_assert_cmpint(playlist_write_count(ui), ==, 0);
    assert_playlist_queue_unchanged(app, ui->queue_revision);
}

static void check_playlist_sort_history(GeezerApplication *app, GtkWindow *window)
{
    /* Browse-only fallback: no account snapshot, and only a prefix is loaded. */
    GeezerEntry entries[] = {
        {.kind=GEEZER_ENTITY_PLAYLIST, .title="Cedar", .path="/playlist/81", .playlist_group=GEEZER_PLAYLIST_PERSONAL,
         .added_key=20, .playlist_updated_key=30},
        {.kind=GEEZER_ENTITY_PLAYLIST, .title="Elm", .path="/playlist/82", .playlist_group=GEEZER_PLAYLIST_ADDED,
         .added_key=40},
        {.kind=GEEZER_ENTITY_PLAYLIST, .title="Ash", .path="/playlist/84", .playlist_group=GEEZER_PLAYLIST_PERSONAL,
         .added_key=10, .playlist_updated_key=50}
    };
    GeezerListing library = {.entries=entries, .length=G_N_ELEMENTS(entries), .has_more=TRUE}, home = {0};
    CatalogueActions actions = {0};
    geezer_application_test_set_action_sink(app, catalogue_action, &actions);
    geezer_application_test_display_listing(app, &home, "/");
    geezer_application_test_reset_navigation(app);
    geezer_application_test_navigate(app, "/playlists");
    assert_ordered_page_action(&actions, "/playlists", 0, 0, GEEZER_RELEASE_ORDER_RANK);
    geezer_application_test_display_listing(app, &library, "/playlists");
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    GtkWidget *scope = find_named(GTK_WIDGET(window), "catalogue-sort-scope");
    g_assert_true(gtk_widget_is_visible(scope));
    g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(scope)), ==, "Loaded items");
    assert_playlist_grid(window, (const gchar *[]){"Elm", "Cedar", "Ash"}, 3);
    g_signal_emit_by_name(playlist_filter(window, "Personal"), "clicked");
    GtkDropDown *sort = GTK_DROP_DOWN(find_named(GTK_WIDGET(window), "catalogue-sort"));
    choose_sort(sort, "Recently updated");
    assert_playlist_grid(window, (const gchar *[]){"Ash", "Cedar"}, 2);

    g_action_group_activate_action(G_ACTION_GROUP(app), "back", NULL);
    assert_ordered_page_action(&actions, "/", 0, 0, GEEZER_RELEASE_ORDER_RANK);
    geezer_application_test_display_listing(app, &home, "/");
    g_action_group_activate_action(G_ACTION_GROUP(app), "forward", NULL);
    assert_ordered_page_action(&actions, "/playlists", library.length, 0, GEEZER_RELEASE_ORDER_RANK);
    geezer_application_test_display_listing(app, &library, "/playlists");
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_assert_true(gtk_toggle_button_get_active(playlist_filter(window, "Personal")));
    assert_playlist_sort(sort, TRUE, "Recently updated");
    assert_playlist_grid(window, (const gchar *[]){"Ash", "Cedar"}, 2);
    /* A browse-only prefix may contain no matches for the selected group.
     * No grid is mapped in that case, so scrolling cannot fetch a page. */
    library.entries = entries + 1;
    library.length = 1;
    geezer_application_test_display_listing(app, &library, "/playlists");
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    GtkWidget *more = find_named(GTK_WIDGET(window), "browser-more");
    g_assert_true(gtk_widget_get_mapped(find_named(GTK_WIDGET(window), "browser-empty")));
    g_assert_true(gtk_widget_get_mapped(more));
    g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(more)), ==, "Load More");
    geezer_application_test_display_listing(app, NULL, NULL);
    geezer_application_test_set_action_sink(app, NULL, NULL);
    g_clear_pointer(&actions.target, g_variant_unref);
    g_free(actions.name);
}

typedef struct { gint requested; GAsyncQueue *gate; } GatedRead;

static void gated_read_free(gpointer data)
{
    GatedRead *flow = data;
    g_async_queue_unref(flow->gate);
    g_free(flow);
}

static int home_flow_transport(void *data, const char *url, const char *json, const char *cookie,
                               unsigned char **out, size_t *length, char *error, size_t error_size)
{
    if (!strstr(url, "method=page.get&"))
        return preferences_transport(NULL, url, json, cookie, out, length, error, error_size);
    GatedRead *flow = data;
    g_assert_true(g_atomic_int_compare_and_exchange(&flow->requested, FALSE, TRUE));
    g_main_context_wakeup(g_main_context_default());
    g_assert_nonnull(g_async_queue_timeout_pop(flow->gate, 10 * G_USEC_PER_SEC));
    static const gchar reply[] = "{\"results\":{\"sections\":[{\"items\":["
        "{\"type\":\"flow\",\"id\":\"default\",\"title\":\"Flow\"},"
        "{\"type\":\"flow\",\"id\":\"Chill-2\",\"title\":\"Calm & Quiet\"},"
        "{\"type\":\"flow\",\"id\":\"genre_12\",\"title\":\"Soul\"},"
        "{\"type\":\"flow\",\"data\":{\"id\":\"Genre_007\",\"title\":\"Jazz\"}}]},{\"items\":["
        "{\"type\":\"smarttracklist\",\"data\":{\"SMARTTRACKLIST_ID\":\"daily-2\",\"TITLE\":\"daily\",\"AUTO_GENERATED_TITLE\":\"Brass & Strings\"}},"
        "{\"type\":\"smarttracklist\",\"data\":{\"SMARTTRACKLIST_ID\":\"weekly\",\"TITLE\":\"Weekly discovery\"}}]}]}}";
    *out = (unsigned char *)g_strdup(reply);
    *length = strlen(reply);
    return 0;
}

static int home_album_transport(void *data, const char *url, const char *json, const char *cookie,
                                unsigned char **out, size_t *length, char *error, size_t error_size)
{
    GatedRead *read = data;
    if (strstr(url, "method=user.getSongsHistory&"))
        *out = (unsigned char *)g_strdup("{\"results\":{\"data\":[{\"SNG_ID\":42,\"ALB_ID\":87,\"ALB_TITLE\":\"First\"}]}}");
    else if (strstr(url, "login/anonymous")) {
        g_assert_null(cookie);
        *out = (unsigned char *)g_strdup("{\"jwt\":\"header.fixture.signature\"}");
    } else if (strstr(url, "pipe.deezer.com")) {
        g_assert_null(cookie);
        g_assert_nonnull(strstr(json, "GeezerHomeAlbums"));
        int attempt = g_atomic_int_add(&read->requested, 1);
        g_main_context_wakeup(NULL);
        g_assert_nonnull(g_async_queue_timeout_pop(read->gate, 5 * G_USEC_PER_SEC));
        *out = (unsigned char *)g_strdup_printf("{\"data\":{\"albumsByIds\":[{\"id\":\"87\",\"releaseDate\":\"2001-02-03\","
            "\"contributors\":{\"edges\":[{\"node\":{\"id\":\"53\",\"name\":\"%s\"}}]}}]}}", attempt ? "Current" : "Stale");
    } else return preferences_transport(NULL, url, json, cookie, out, length, error, error_size);
    *length = strlen((const char *)*out);
    return 0;
}

static void check_home_albums(GeezerApplication *app, GtkWindow *window)
{
    GeezerController *controller = geezer_application_test_controller(app);
    GatedRead *read = g_new0(GatedRead, 1);
    read->gate = g_async_queue_new();
    g_object_set_data_full(G_OBJECT(controller), "album-read", read, gated_read_free);
    geezer_controller_test_set_transport(controller, home_album_transport, read);
    connect_playlist_account(controller);
    while (!g_atomic_int_get(&read->requested)) g_main_context_iteration(NULL, TRUE);
    GtkWidget *root = GTK_WIDGET(window);
    GtkWidget *grid = find_named(root, "home-recent-albums");
    assert_card_path(GTK_FLOW_BOX(grid), 0, "/album/87");
    /* Revisit the identical path while the old batch is still outstanding. */
    geezer_controller_browse(controller, "/", FALSE);
    while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
    g_async_queue_push(read->gate, read);
    while (g_atomic_int_get(&read->requested) < 2) g_main_context_iteration(NULL, TRUE);
    const GeezerListing *listing = geezer_controller_listing(controller);
    g_assert_cmpstr(listing->entries[0].subtitle, ==, "");
    grid = find_named(root, "home-recent-albums");
    GtkWidget *card = assert_card_path(GTK_FLOW_BOX(grid), 0, "/album/87");
    GtkWidget *wrapper = gtk_widget_get_parent(card);
    gtk_test_widget_wait_for_draw(root);
    GtkMenuButton *menu = g_object_get_data(G_OBJECT(card), "menu");
    g_assert_null(find_menu_target(inspect_row_menu(menu), "Open Artist", "app.browse"));
    g_assert_true(gtk_widget_grab_focus(wrapper));
    GtkWidget *focus = gtk_window_get_focus(window);
    g_async_queue_push(read->gate, read);
    while (!listing->entries[0].release_date) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpstr(listing->entries[0].release_date, ==, "2001-02-03");
    g_assert_true(focus == gtk_window_get_focus(window));
    g_assert_true(card == assert_card_path(GTK_FLOW_BOX(grid), 0, "/album/87"));
    g_assert_cmpstr(gtk_label_get_text(g_object_get_data(G_OBJECT(card), "subtitle")), ==, "Current");
    g_assert_cmpstr(listing->entries[0].artist_path, ==, "/artist/53");
    gtk_menu_button_popup(menu);
    GtkPopoverMenu *popup = GTK_POPOVER_MENU(gtk_menu_button_get_popover(menu));
    g_assert_true(gtk_widget_get_mapped(GTK_WIDGET(popup)));
    g_autoptr(GVariant) artist = find_menu_target(gtk_popover_menu_get_menu_model(popup), "Open Artist", "app.browse");
    gtk_menu_button_popdown(menu);
    g_assert_nonnull(artist);
    g_assert_cmpstr(g_variant_get_string(artist, NULL), ==, "/artist/53");
    g_assert_cmpstr(gtk_label_get_text(g_object_get_data(G_OBJECT(card), "detail")), ==, listing->entries[0].detail);
    g_assert_cmpint(g_atomic_int_get(&read->requested), ==, 2);
}

static void test_home_albums(void) { run_display_fixture(check_home_albums); }

static int credits_transport(void *data, const char *url, const char *json, const char *cookie,
                             unsigned char **out, size_t *length, char *error, size_t error_size)
{
    if (!strstr(url, "method=song.getData&"))
        return preferences_transport(NULL, url, json, cookie, out, length, error, error_size);
    GatedRead *read = data;
    int n = g_atomic_int_add(&read->requested, 1);
    g_autofree gchar *expected = g_strdup_printf("{\"SNG_ID\":\"%d\"}", n + 1);
    g_assert_cmpstr(json, ==, expected);
    if (!n) {
        g_main_context_wakeup(NULL);
        g_assert_nonnull(g_async_queue_timeout_pop(read->gate, 5 * G_USEC_PER_SEC));
    }
    const char *pages[] = {
        "{\"results\":{\"SNG_ID\":1,\"SNG_TITLE\":\"Stale\",\"SNG_CONTRIBUTORS\":{\"producer\":[\"Old\"]}}}",
        "{\"results\":{\"SNG_ID\":2,\"SNG_TITLE\":\"A & <B>\",\"SNG_CONTRIBUTORS\":{\"composer\":[\"<C> & D\"]}}}",
        "{\"results\":{\"SNG_ID\":3}}", "{\"error\":{\"bad\":true}}"};
    g_assert_cmpuint(n, <, G_N_ELEMENTS(pages));
    *out = (unsigned char *)g_strdup(pages[n]);
    *length = strlen(pages[n]);
    return 0;
}

static void check_credits(GeezerApplication *app, GtkWindow *window)
{
    GeezerController *controller = geezer_application_test_controller(app);
    GatedRead *read = g_new0(GatedRead, 1);
    read->gate = g_async_queue_new();
    g_object_set_data_full(G_OBJECT(controller), "credits-read", read, gated_read_free);
    geezer_controller_test_set_transport(controller, credits_transport, read);
    connect_playlist_account(controller);
    AdwApplicationWindow *root = ADW_APPLICATION_WINDOW(window);
    while (adw_application_window_get_visible_dialog(root)) g_main_context_iteration(NULL, TRUE);
    guint64 queue = geezer_controller_queue_revision(controller);
    g_assert_cmpint(g_atomic_int_get(&read->requested), ==, 0);
    const char *messages[] = {NULL, "Composer: <C> & D", "No credits available for this track.",
                             "Could not load credits. Try again later."};
    for (guint i = 0; i < G_N_ELEMENTS(messages); ++i) {
        g_autofree gchar *path = g_strdup_printf("/track/%u", i + 1);
        g_assert_true(gtk_widget_activate_action(GTK_WIDGET(window), "app.track-credits", "s", path));
        AdwAlertDialog *dialog = ADW_ALERT_DIALOG(adw_application_window_get_visible_dialog(root));
        g_assert_cmpstr(adw_alert_dialog_get_heading(dialog), ==, "Track Credits");
        g_assert_cmpstr(adw_alert_dialog_get_body(dialog), ==, "Loading credits…");
        if (!i) {
            while (!g_atomic_int_get(&read->requested)) g_main_context_iteration(NULL, TRUE);
        } else {
            if (i == 1) g_async_queue_push(read->gate, read);
            GtkWidget *label;
            while (!(label = adw_alert_dialog_get_extra_child(dialog))) g_main_context_iteration(NULL, TRUE);
            if (i == 1) g_assert_cmpstr(adw_alert_dialog_get_body(dialog), ==, "A & <B>");
            g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(label)), ==, messages[i]);
            g_assert_true(gtk_label_get_selectable(GTK_LABEL(label)));
        }
        adw_dialog_force_close(ADW_DIALOG(dialog));
        while (adw_application_window_get_visible_dialog(root)) g_main_context_iteration(NULL, TRUE);
    }
    g_assert_cmpint(g_atomic_int_get(&read->requested), ==, 4);
    g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, queue);
}

static void test_credits(void) { run_display_fixture(check_credits); }

static void check_home_flow(GeezerApplication *app, GtkWindow *window)
{
    GeezerController *controller = geezer_application_test_controller(app);
    GatedRead *flow = g_new0(GatedRead, 1);
    flow->gate = g_async_queue_new();
    g_object_set_data_full(G_OBJECT(controller), "home-flow", flow, gated_read_free);
    geezer_controller_test_set_transport(controller, home_flow_transport, flow);
    connect_playlist_account(controller);
    while (!g_atomic_int_get(&flow->requested)) g_main_context_iteration(NULL, TRUE);

    CatalogueActions actions = {0};
    geezer_application_test_set_action_sink(app, catalogue_action, &actions);
    GtkWidget *page = find_named(GTK_WIDGET(window), "home-sections");
    GtkWidget *play = find_named(page, "home-flow-play");
    g_assert_true(GTK_IS_BUTTON(play));
    g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(play)), ==, "Play Flow");
    g_assert_cmpuint(widget_child_count(gtk_widget_get_parent(play)), ==, 1);
    g_signal_emit_by_name(play, "clicked");
    assert_string_action(&actions, "play-path", "/flow");

    /* The late reply must reapply the current query without rebuilding Jump Back In. */
    GtkWidget *jump = find_named(page, "home-recents-link");
    g_assert_nonnull(jump);
    g_assert_null(find_named(page, "home-mixes"));
    GtkEditable *find = open_local_find(window);
    gtk_editable_set_text(find, "jazz");
    assert_local_find_count(window, 0, 3);
    g_async_queue_push(flow->gate, GINT_TO_POINTER(TRUE));
    GtkWidget *genres;
    while (!(genres = find_named(page, "home-flow-genres"))) g_main_context_iteration(NULL, TRUE);
    g_assert_true(jump == find_named(page, "home-recents-link"));
    g_assert_true(play == find_named(page, "home-flow-play"));
    assert_local_find_count(window, 1, 7); /* Both genres count as one menu. */
    g_assert_true(gtk_widget_is_visible(genres));
    g_assert_false(gtk_widget_is_visible(play));
    g_assert_false(gtk_widget_is_visible(find_named(page, "home-genres-link")));
    gtk_editable_set_text(find, "quiet");
    assert_local_find_count(window, 1, 7);
    g_assert_nonnull(find_visible_label(page, "Calm & Quiet"));
    g_assert_false(gtk_widget_is_visible(genres));
    g_assert_false(gtk_widget_is_visible(find_named(page, "home-mixes")));
    gtk_editable_set_text(find, "brass");
    assert_local_find_count(window, 1, 7);
    g_assert_nonnull(find_visible_label(page, "Made for You"));
    g_assert_nonnull(find_visible_label(page, "Brass & Strings"));
    g_assert_cmpuint(visible_child_count(find_named(page, "home-mixes")), ==, 1);
    gtk_editable_set_text(find, "");
    assert_local_find_count(window, 7, 7);
    g_signal_emit_by_name(find, "stop-search");

    for (guint visit = 0; visit < 2; ++visit) {
        if (visit) {
            open_playlist_ui_page(app, "/recents");
            g_assert_null(find_named(page, "home-flow-play"));
            g_assert_null(find_named(page, "home-mixes"));
            open_playlist_ui_page(app, "/");
            geezer_application_test_set_action_sink(app, catalogue_action, &actions);
        }
        gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
        play = find_named(page, "home-flow-play");
        g_assert_true(GTK_IS_BUTTON(play));
        g_assert_cmpuint(widget_child_count(gtk_widget_get_parent(play)), ==, 3);
        GtkWidget *mood = gtk_widget_get_next_sibling(play);
        g_assert_true(GTK_IS_BUTTON(mood));
        g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(mood)), ==, "Calm & Quiet");
        g_signal_emit_by_name(mood, "clicked");
        assert_string_action(&actions, "play-path", "/flow/Chill-2");

        genres = find_named(page, "home-flow-genres");
        g_assert_true(GTK_IS_MENU_BUTTON(genres));
        g_assert_cmpstr(gtk_menu_button_get_label(GTK_MENU_BUTTON(genres)), ==, "Genres");
        g_autoptr(GtkPopoverMenu) menu = open_parent_menu(GTK_MENU_BUTTON(genres));
        g_assert_cmpint(g_menu_model_get_n_items(gtk_popover_menu_get_menu_model(menu)), ==, 2);
        GtkWidget *item = mapped_menu_item(GTK_WIDGET(menu), visit ? "Soul" : "Jazz");
        g_assert_nonnull(item);
        g_assert_true(gtk_widget_activate(item));
        while (gtk_widget_get_mapped(GTK_WIDGET(menu))) g_main_context_iteration(NULL, TRUE);
        assert_string_action(&actions, "play-path", visit ? "/flow/genre_12" : "/flow/Genre_007");
        GtkWidget *cards = find_named(page, "home-mixes");
        g_assert_true(GTK_IS_FLOW_BOX(cards));
        g_assert_cmpuint(widget_child_count(cards), ==, 2);
        g_assert_true(gtk_widget_get_next_sibling(gtk_widget_get_parent(cards)) == gtk_widget_get_last_child(page));
        GtkWidget *card = assert_card_path(GTK_FLOW_BOX(cards), 0, "/smart/daily-2");
        g_signal_emit_by_name(find_named(card, "card-play-button"), "clicked");
        assert_string_action(&actions, "play-path", "/smart/daily-2");
        g_signal_emit_by_name(cards, "child-activated", gtk_flow_box_get_child_at_index(GTK_FLOW_BOX(cards), 1));
        assert_string_action(&actions, "browse", "/smart/weekly");
        geezer_application_test_set_action_sink(app, NULL, NULL);
    }
    g_assert_cmpuint(actions.calls, ==, 9);
    g_variant_unref(actions.target);
    g_free(actions.name);
}

static void test_home_flow(void) { run_display_fixture(check_home_flow); }

/* Check the card identity as well as its displayed position. */
static guint64 assert_saved_grid(GtkWindow *window, const GeezerListing *listing, const guint *order)
{
    GListModel *model = G_LIST_MODEL(assert_browser_models(window, "grid"));
    g_assert_cmpuint(g_list_model_get_n_items(model), ==, listing->length);
    guint64 revision = 0;
    for (guint i = 0; i < listing->length; ++i) {
        guint index = order ? order[i] : i;
        const GeezerEntry *entry = &listing->entries[index];
        g_autoptr(GObject) row = g_list_model_get_item(model, i);
        g_autoptr(GVariant) snapshot = geezer_application_test_row_snapshot(row);
        if (!i) g_variant_get_child(snapshot, 0, "t", &revision);
        g_autoptr(GVariant) expected = g_variant_ref_sink(g_variant_new("(tssuus)", revision, "",
            entry->path, index, 0u, entry->title));
        g_assert_cmpvariant(snapshot, expected);
    }
    return revision;
}

typedef struct { gint pages, dates, directories, fail_last, long_search; } CatalogueFind;

static int catalogue_find_transport(void *data, const char *url, const char *json, const char *cookie,
                                   unsigned char **out, size_t *length, char *error, size_t error_size)
{
    (void)cookie; (void)error; (void)error_size;
    CatalogueFind *fixture = data;
    const char *reply = empty_library_reply(url);
    if (strstr(url, "method=deezer.getUserData&"))
        reply = "{\"results\":{\"checkForm\":\"fixture\",\"USER\":{\"USER_ID\":\"42\",\"LOVEDTRACKS_ID\":\"55\","
                "\"OPTIONS\":{\"license_token\":\"fixture\"}}}}";
    if (!strcmp(url, "https://auth.deezer.com/login/anonymous?jo=p&rto=c")) {
        g_atomic_int_inc(&fixture->dates);
        reply = "{}"; /* Optional date fallback, not a prerequisite for Find. */
    }
    gboolean search = strstr(url, "method=search.music&") != NULL;
    gboolean profile = strstr(url, "method=deezer.pageProfile&") != NULL;
    g_autofree gchar *page = NULL;
    if (g_str_has_prefix(url, "https://api.deezer.com/genre") || !strcmp(url, "https://api.deezer.com/radio")) {
        g_atomic_int_inc(&fixture->directories);
        GString *rows = g_string_new("{\"data\":[");
        for (guint i = 0; i < 117; ++i)
            g_string_append_printf(rows, "%s{\"id\":%u,\"name\":\"Entry %03u%s\"}", i ? "," : "", i+1, i, i == 116 ? " Needle" : "");
        g_string_append(rows, "]}");
        reply = page = g_string_free(rows, FALSE);
    } else if (search || profile) {
        cJSON *body = geezer_json_parse(json);
        guint limit = cJSON_GetObjectItemCaseSensitive(body, "nb")->valueint;
        const gchar *tab = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(body, "tab"));
        if (search || (limit == 50 && g_strcmp0(tab, "playlists"))) {
            if (search) g_assert_cmpstr(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(body, "query")), ==, "original query");
            const gchar *type = search ? cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(body, "output")) :
                !strcmp(tab, "albums") ? "ALBUM" : "ARTIST";
            const gchar *fields = !strcmp(type, "TRACK") ? "\"SNG_ID\":%u,\"SNG_TITLE\"" :
                !strcmp(type, "ARTIST") ? "\"ART_ID\":%u,\"ART_NAME\"" :
                !strcmp(type, "ALBUM") ? "\"ALB_ID\":%u,\"ALB_TITLE\"" : "\"PLAYLIST_ID\":%u,\"TITLE\"";
            guint start = cJSON_GetObjectItemCaseSensitive(body, "start")->valueint;
            g_assert_cmpuint(limit, ==, 50);
            if (start == 100 && g_atomic_int_compare_and_exchange(&fixture->fail_last, TRUE, FALSE)) {
                cJSON_Delete(body);
                g_strlcpy(error, "Synthetic failed page", error_size);
                return -1;
            }
            guint total = g_atomic_int_get(&fixture->long_search) ? 2000 : 117;
            g_assert_cmpuint(start, ==, 50 * (g_atomic_int_add(&fixture->pages, 1) % ((total + 49) / 50)));
            GString *rows = g_string_new("{\"results\":{");
            if (profile) g_string_append_printf(rows, "\"TAB\":{\"%s\":{", tab);
            g_string_append_printf(rows, "\"total\":%u,\"data\":[", total);
            for (guint i = start; i < MIN(start + limit, total); ++i) {
                guint id = !strcmp(type, "TRACK") && i + 1 == total ? 100 : 100 + i;
                g_string_append(rows, i == start ? "{" : ",{");
                if (!strcmp(type, "TRACK") && i + 1 == total)
                    g_string_append(rows, "\"ORIGINAL_RELEASE_DATE\":\"2025-01-01\",");
                g_string_append_printf(rows, fields, id);
                g_string_append_printf(rows, ":\"Entry %03u%s\",\"DATE_FAVORITE\":\"2025-01-%02u 12:00:00\"}",
                    i, i + 1 == total ? " Needle" : "", i + 1 == total ? 2 : 1);
            }
            g_string_append(rows, profile ? "]}}}}" : "]}}");
            reply = page = g_string_free(rows, FALSE);
        }
        cJSON_Delete(body);
    }
    g_assert_nonnull(reply);
    *length = strlen(reply);
    *out = (unsigned char *)(page ? g_steal_pointer(&page) : g_strdup(reply));
    return 0;
}

static CatalogueFind *start_catalogue_find(GeezerController *controller)
{
    CatalogueFind *fixture = g_new0(CatalogueFind, 1);
    g_object_set_data_full(G_OBJECT(controller), "find-fixture", fixture, g_free);
    geezer_controller_test_set_transport(controller, catalogue_find_transport, fixture);
    connect_playlist_account(controller);
    return fixture;
}

static void check_find_catalogue(GeezerApplication *app, GtkWindow *window)
{
    GeezerController *controller = geezer_application_test_controller(app);
    CatalogueFind *fixture = start_catalogue_find(controller);
    const gchar *paths[] = {"/artists", "/albums", "/search/artist?q=original%20query", "/search/album?q=original%20query",
                            "/search/playlist?q=original%20query", "/search/track?q=original%20query"};
    for (guint i = 0; i < G_N_ELEMENTS(paths); ++i) {
        g_test_message("Find on %s", paths[i]);
        geezer_application_test_navigate(app, paths[i]);
        while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
        wait_find_rows(window, 50);
        gboolean tracks = g_str_has_prefix(paths[i], "/search/track");
        if (i >= 2) assert_result_sort(window, "Relevance", tracks || g_str_has_prefix(paths[i], "/search/album"));
        GtkEditable *find = open_local_find(window);
        gtk_editable_set_text(find, "Needle");
        assert_local_find_count(window, 0, 50);
        g_assert_false(gtk_widget_get_visible(find_named(GTK_WIDGET(window), "browser-more")));
        wait_find_rows(window, 1);
        assert_local_find_count(window, 1, 117);
        g_assert_false(gtk_widget_get_visible(find_named(GTK_WIDGET(window), "local-find-action")));
        GtkSingleSelection *model = GTK_SINGLE_SELECTION(assert_browser_models(window, tracks ? "list" : "grid"));
        GtkFilterListModel *filter = GTK_FILTER_LIST_MODEL(gtk_single_selection_get_model(model));
        g_assert_cmpuint(g_list_model_get_n_items(gtk_filter_list_model_get_model(filter)), <=, 2);
        g_autoptr(GObject) row = g_list_model_get_item(G_LIST_MODEL(model), 0);
        if (tracks) assert_row_snapshot(row, paths[i], "Entry 116 Needle", 116, 1);
        else {
            GeezerListing result = *geezer_controller_listing(controller);
            result.length = 1;
            g_assert_cmpstr(result.entries[116].title, ==, "Entry 116 Needle");
            assert_saved_grid(window, &result, (const guint[]){116});
        }
        set_local_find(window, find, "Entry", 50);
        assert_local_find_count(window, 117, 117);
        if (i < 2) {
            g_autoptr(GObject) first = g_list_model_get_item(G_LIST_MODEL(model), 0);
            g_assert_true(first == row); /* Most recently added, same provider position. */
        }
        g_signal_emit_by_name(find, "stop-search");
        wait_find_rows(window, 50);
        if (i == 1) g_assert_cmpint(g_atomic_int_get(&fixture->dates), ==, 1);
        GtkAdjustment *adj = browser_scroll_range(window, tracks ? "browser-list" : "browser-grid");
        gtk_adjustment_set_value(adj, gtk_adjustment_get_upper(adj));
        wait_find_rows(window, 100);
        if (i == 1) g_assert_cmpint(g_atomic_int_get(&fixture->dates), ==, 2);
        if (i < 2) {
            find = open_local_find(window);
            set_local_find(window, find, "Needle", 1);
            gtk_single_selection_set_selected(model, 0);
            g_signal_emit_by_name(find, "stop-search");
            g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(model)), ==, 101);
            g_assert_cmpuint(gtk_single_selection_get_selected(model), ==, 0);
            g_assert_cmpuint(geezer_controller_listing(controller)->length, ==, 100);
        }
        if (tracks) {
            find = open_local_find(window);
            set_local_find(window, find, "Needle", 1);
            gtk_single_selection_set_selected(model, 0);
            choose_sort(GTK_DROP_DOWN(find_named(GTK_WIDGET(window), "catalogue-sort")), "Release date");
            g_signal_emit_by_name(find, "stop-search");
            wait_find_rows(window, 101);
            g_assert_cmpuint(gtk_single_selection_get_selected(model), ==, 0);
            g_autoptr(GObject) selected = g_list_model_get_item(G_LIST_MODEL(model), 0);
            assert_row_snapshot(selected, paths[i], "Entry 116 Needle", 116, 1);
            CatalogueActions actions = {0};
            geezer_application_test_set_action_sink(app, catalogue_action, &actions);
            g_signal_emit_by_name(find_named(GTK_WIDGET(window), "browser-list"), "activate", 0u);
            assert_listed_action(&actions, paths[i], "/track/100", 116);
            geezer_application_test_set_action_sink(app, NULL, NULL);
            g_variant_unref(actions.target);
            g_free(actions.name);
        }
        g_assert_cmpint(g_atomic_int_get(&fixture->pages), ==, 3 * (i + 1));
    }
}

static void check_find_long_sort(GeezerApplication *app, GtkWindow *window)
{
    GeezerController *controller = geezer_application_test_controller(app);
    CatalogueFind *fixture = start_catalogue_find(controller);
    g_atomic_int_set(&fixture->long_search, TRUE);
    const gchar *path = "/search/track?q=original%20query";
    geezer_application_test_navigate(app, path);
    while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
    assert_unbuilt_menu(detail_button(window));
    GtkDropDown *sort = GTK_DROP_DOWN(find_named(GTK_WIDGET(window), "catalogue-sort"));
    choose_sort(sort, "A-Z");
    GtkEditable *find = open_local_find(window);
    gtk_editable_set_text(find, "Needle");
    GtkSingleSelection *model = GTK_SINGLE_SELECTION(assert_browser_models(window, "list"));
    gint64 deadline = g_get_monotonic_time() + 10 * G_TIME_SPAN_SECOND;
    while (!g_list_model_get_n_items(G_LIST_MODEL(model)) && g_get_monotonic_time() < deadline)
        gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    assert_local_find_count(window, 1, 2000);
    assert_unbuilt_menu(detail_button(window));
    g_assert_cmpint(g_atomic_int_get(&fixture->pages), ==, 40);
    gtk_single_selection_set_selected(model, 0);
    g_autoptr(GObject) pick = g_list_model_get_item(G_LIST_MODEL(model), 0);
    assert_row_snapshot(pick, path, "Entry 1999 Needle", 1999, 1);
    set_local_find(window, find, "Entry", 50);
    assert_local_find_count(window, 2000, 2000);
    g_signal_emit_by_name(find, "stop-search");
    g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(model)), ==, 51);
    g_assert_true(gtk_single_selection_get_selected_item(model) == pick);
    GtkWidget *list = find_named(GTK_WIDGET(window), "browser-list");
    for (guint i = 0; i < 12; ++i) gtk_test_widget_wait_for_draw(list);
    GtkWidget *track = find_track_row(list, "Entry 1999 Needle");
    graphene_rect_t bounds;
    g_assert_nonnull(track);
    GtkWidget *scroll = gtk_widget_get_ancestor(list, GTK_TYPE_SCROLLED_WINDOW);
    g_assert_true(gtk_widget_get_mapped(track));
    g_assert_true(gtk_widget_compute_bounds(track, scroll, &bounds));
    g_assert_cmpfloat(bounds.size.height, >, 0);
    g_assert_cmpfloat(bounds.origin.y + bounds.size.height / 2, >=, 0);
    g_assert_cmpfloat(bounds.origin.y + bounds.size.height / 2, <, gtk_widget_get_height(scroll));
    g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(model)), ==, 51);
    GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroll));
    gtk_adjustment_set_value(adj, gtk_adjustment_get_value(adj) - gtk_adjustment_get_page_size(adj) / 4);
    wait_find_rows(window, 101);
    g_assert_true(gtk_single_selection_get_selected_item(model) == pick);
    choose_sort(sort, "Release date");
    g_assert_cmpuint(gtk_single_selection_get_selected(model), ==, 0);
    g_assert_true(gtk_single_selection_get_selected_item(model) == pick);
    g_assert_cmpint(g_atomic_int_get(&fixture->pages), ==, 40);
}

static void test_find_long_sort(void) { run_display_fixture(check_find_long_sort); }

static void check_find_directories(GeezerApplication *app, GtkWindow *window)
{
    GeezerController *controller = geezer_application_test_controller(app);
    CatalogueFind *fixture = start_catalogue_find(controller);
    const gchar *paths[] = {"/genre", "/genre/1/artists", "/genre/1/radios", "/radio"};
    for (guint i = 0; i < G_N_ELEMENTS(paths); ++i) {
        geezer_application_test_navigate(app, paths[i]);
        while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
        wait_find_rows(window, 50);
        assert_result_sort(window, NULL, FALSE);
        GtkEditable *find = open_local_find(window);
        set_local_find(window, find, "Needle", 1);
        assert_local_find_count(window, 1, 117);
        g_assert_false(gtk_widget_get_visible(find_named(GTK_WIDGET(window), "browser-more")));
        g_signal_emit_by_name(find, "stop-search");
        wait_find_rows(window, 50);
        scroll_grid_batch(window, 100);
        g_assert_cmpint(g_atomic_int_get(&fixture->directories), ==, i + 1);
    }
}

static void check_find_saved_retry(GeezerApplication *app, GtkWindow *window)
{
    GeezerController *controller = geezer_application_test_controller(app);
    CatalogueFind *fixture = start_catalogue_find(controller);
    g_atomic_int_set(&fixture->fail_last, TRUE);
    geezer_application_test_navigate(app, "/albums");
    while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
    wait_find_rows(window, 50);
    GtkEditable *find = open_local_find(window);
    gtk_editable_set_text(find, "Needle");
    GtkWidget *action = find_named(GTK_WIDGET(window), "local-find-action");
    g_signal_emit_by_name(action, "clicked"); /* Stop during the typing pause. */
    g_signal_emit_by_name(action, "clicked"); /* Resume immediately. */
    while (geezer_controller_finding_page(controller)) g_main_context_iteration(NULL, TRUE);
    assert_local_find_count(window, 0, 100);
    g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(action)), ==, "Retry");
    g_signal_emit_by_name(find, "stop-search");
    GtkWidget *more = find_named(GTK_WIDGET(window), "browser-more");
    g_assert_false(gtk_widget_get_visible(more)); /* 50 retained entries before the failed offset. */
    scroll_grid_batch(window, 100);
    g_assert_cmpint(g_atomic_int_get(&fixture->dates), ==, 2);
    g_assert_true(gtk_widget_get_visible(more));
    g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(more)), ==, "Retry");
    find = open_local_find(window);
    gtk_editable_set_text(find, "Needle");
    g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(action)), ==, "Retry");
    g_signal_emit_by_name(action, "clicked");
    wait_find_rows(window, 1);
    assert_local_find_count(window, 1, 117);
    g_assert_cmpint(g_atomic_int_get(&fixture->dates), ==, 2);
}

static void test_find_catalogue(void) { run_display_fixture(check_find_catalogue); }
static void test_find_directories(void) { run_display_fixture(check_find_directories); }
static void test_find_saved_retry(void) { run_display_fixture(check_find_saved_retry); }

static void check_find_saved_buffer(GeezerApplication *app, GtkWindow *window)
{
    GeezerEntry entries[125];
    gchar paths[G_N_ELEMENTS(entries)][24], titles[G_N_ELEMENTS(entries)][24];
    GeezerListing listing = {.entries=entries, .length=50, .saved_total=G_N_ELEMENTS(entries), .has_more=TRUE};
    CatalogueActions actions = {0};
    geezer_application_test_set_action_sink(app, catalogue_action, &actions);
    GtkWidget *more = find_named(GTK_WIDGET(window), "browser-more");
    GtkDropDown *sort = GTK_DROP_DOWN(find_named(GTK_WIDGET(window), "catalogue-sort"));
    for (guint album = 0; album <= 1; ++album) {
        for (guint i = 0; i < G_N_ELEMENTS(entries); ++i) {
            g_snprintf(paths[i], sizeof paths[i], album ? "/album/%u" : "/artist/%u", i + 1);
            g_snprintf(titles[i], sizeof titles[i], "Library %03u", 124 - i);
            entries[i] = (GeezerEntry){.kind=album ? GEEZER_ENTITY_ALBUM : GEEZER_ENTITY_ARTIST,
                .path=paths[i], .play_path=paths[i], .title=titles[i], .added_key=125-i};
        }
        entries[117].subtitle = "Silver Quartet";
        geezer_application_test_display_listing(app, &listing, album ? "/albums" : "/artists");
        assert_saved_grid(window, &listing, NULL);
        GtkEditable *find = open_local_find(window);
        set_local_find(window, find, album ? "quar sil" : "007", 1);
        assert_local_find_count(window, 1, 125);
        g_assert_false(gtk_widget_get_visible(more));
        GeezerListing results = listing;
        results.length = 1;
        assert_saved_grid(window, &results, (const guint[]){117});
        GtkSingleSelection *selection = GTK_SINGLE_SELECTION(assert_browser_models(window, "grid"));
        GtkFilterListModel *filter = GTK_FILTER_LIST_MODEL(gtk_single_selection_get_model(selection));
        GListModel *rows = gtk_filter_list_model_get_model(filter);
        /* Only the match and possibly a single restoration anchor, not 125 hidden rows. */
        g_assert_cmpuint(g_list_model_get_n_items(rows), <=, 2);
        g_signal_emit_by_name(find_named(GTK_WIDGET(window), "browser-grid"), "activate", 0u);
        assert_string_action(&actions, "browse", paths[117]);
        set_local_find(window, find, "lib", 50);
        assert_local_find_count(window, 125, 125);
        g_assert_cmpuint(g_list_model_get_n_items(rows), <=, 51);
        g_assert_false(gtk_widget_get_visible(more));
        scroll_grid_batch(window, 100);
        g_assert_cmpuint(listing.length, ==, 50);
        choose_sort(sort, album ? "A-Z (album)" : "A–Z");
        guint reverse[125];
        for (guint i = 0; i < G_N_ELEMENTS(reverse); ++i) reverse[i] = 124-i;
        results.length = 100;
        assert_saved_grid(window, &results, reverse);
        scroll_grid_batch(window, 125);
        g_assert_false(gtk_widget_get_visible(more));
        set_local_find(window, find, "lib 00", 10);
        g_signal_emit_by_name(find, "stop-search");
        wait_find_rows(window, 50);
        assert_saved_grid(window, &listing, album ? reverse + 75 : reverse);
        g_assert_false(gtk_widget_get_visible(more));
    }
    geezer_application_test_display_listing(app, NULL, NULL);
    geezer_application_test_set_action_sink(app, NULL, NULL);
    g_clear_pointer(&actions.target, g_variant_unref);
    g_free(actions.name);
}

static void test_find_saved_buffer(void) { run_display_fixture(check_find_saved_buffer); }

static void check_find_buffer_selection(GeezerApplication *app, GtkWindow *window)
{
    GeezerEntry entries[] = {
        {.kind=GEEZER_ENTITY_ALBUM, .title="Elm", .path="/album/1", .play_path="/album/1"},
        {.kind=GEEZER_ENTITY_ALBUM, .title="Birch", .path="/album/2", .play_path="/album/2"},
        {.kind=GEEZER_ENTITY_ALBUM, .title="Oak", .path="/album/3", .play_path="/album/3"},
        {.kind=GEEZER_ENTITY_ALBUM, .title="Ash", .path="/album/4", .play_path="/album/4"}
    };
    GeezerListing listing = {.entries=entries, .length=2, .saved_total=4, .saved_partial=TRUE, .has_more=TRUE};
    CatalogueActions actions = {0};
    geezer_application_test_set_action_sink(app, catalogue_action, &actions);
    geezer_application_test_display_listing(app, &listing, "/albums");
    geezer_application_test_reset_navigation(app);
    GtkEditable *find = open_local_find(window);
    GActionGroup *group = G_ACTION_GROUP(app);
    g_action_group_activate_action(group, "select-none", NULL);
    g_assert_true(gtk_selection_model_select_item(assert_browser_models(window, "grid"), 0, FALSE));
    set_local_find(window, find, "ash", 1);
    GtkLabel *status = GTK_LABEL(find_named(GTK_WIDGET(window), "local-find-count"));
    g_assert_nonnull(strstr(gtk_label_get_text(status), "partial library"));
    g_action_group_activate_action(group, "select-all", NULL);
    set_local_find(window, find, "oak", 1);
    GtkLabel *count = GTK_LABEL(find_named(GTK_WIDGET(window), "selection-count"));
    g_assert_cmpstr(gtk_label_get_text(count), ==, "2 selected · 2 hidden");
    choose_sort(GTK_DROP_DOWN(find_named(GTK_WIDGET(window), "catalogue-sort")), "A-Z (album)");
    g_assert_true(gtk_widget_get_visible(find_named(GTK_WIDGET(window), "catalogue-sort-scope")));
    g_action_group_activate_action(group, "select-all", NULL);
    /* A normal page request already in flight can fill a visible date. */
    entries[2].detail = "15/12/2026";
    listing.length = 3;
    geezer_application_test_append_listing(app, &listing, "/albums");
    wait_find_rows(window, 1);
    g_assert_nonnull(find_visible_label(find_named(GTK_WIDGET(window), "browser-grid"), entries[2].detail));
    g_assert_cmpstr(gtk_label_get_text(count), ==, "3 selected · 2 hidden");
    g_action_group_activate_action(group, "selection-append", NULL);
    assert_batch_action(&actions, "queue-append", (const gchar *[]){"/album/4", "/album/1", "/album/3"}, 3);
    geezer_application_test_selection_batch_finished(app, geezer_application_test_selection_batch(app), FALSE);
    g_signal_emit_by_name(find, "stop-search");
    wait_find_rows(window, 4);
    assert_selected_rows(assert_browser_models(window, "grid"), (const guint[]){0, 2, 3}, 3);
    g_action_group_change_action_state(group, "select", g_variant_new_boolean(FALSE));
    geezer_application_test_navigate(app, "/album/4");
    GeezerListing detail = {.kind=GEEZER_ENTITY_ALBUM, .title="Ash"};
    geezer_application_test_display_listing(app, &detail, "/album/4");
    g_action_group_activate_action(group, "back", NULL);
    assert_ordered_page_action(&actions, "/albums", 3, 0, GEEZER_RELEASE_ORDER_RANK);
    geezer_application_test_display_listing(app, &listing, "/albums");
    assert_saved_grid(window, &listing, (const guint[]){1, 0, 2});
    geezer_application_test_display_listing(app, NULL, NULL);
    geezer_application_test_set_action_sink(app, NULL, NULL);
    g_clear_pointer(&actions.target, g_variant_unref);
    g_free(actions.name);
}

static void test_find_buffer_selection(void) { run_display_fixture(check_find_buffer_selection); }

static void check_saved_artist_sort(GeezerApplication *app, GtkWindow *window)
{
    GeezerEntry entries[51];
    gchar paths[51][24], titles[51][24];
    guint az[51];
    for (guint i = 0; i < G_N_ELEMENTS(entries); ++i) {
        az[i] = G_N_ELEMENTS(entries) - 1 - i;
        g_snprintf(paths[i], sizeof paths[i], "/artist/%u", 100 + i);
        g_snprintf(titles[i], sizeof titles[i], "Artist %02u", az[i]);
        entries[i] = (GeezerEntry){.kind=GEEZER_ENTITY_ARTIST, .title=titles[i], .path=paths[i], .added_key=51-i};
    }
    GeezerListing artists = {.entries=entries, .length=50, .saved_total=51, .has_more=TRUE};
    CatalogueActions actions = {0};
    geezer_application_test_set_action_sink(app, catalogue_action, &actions);
    geezer_application_test_display_listing(app, &artists, "/artists");
    geezer_application_test_reset_navigation(app);
    GtkDropDown *sort = GTK_DROP_DOWN(find_named(GTK_WIDGET(window), "catalogue-sort"));
    GtkWidget *scope = find_named(GTK_WIDGET(window), "catalogue-sort-scope");
    const gchar *choices[] = {"Recently added", "A–Z"};
    assert_sort_menu(sort, choices, G_N_ELEMENTS(choices), choices[0]);
    assert_saved_grid(window, &artists, NULL);
    g_assert_false(gtk_widget_get_visible(scope));
    choose_sort(sort, "A–Z");
    guint64 revision = assert_saved_grid(window, &artists, az);
    g_assert_false(gtk_widget_get_visible(scope));
    g_action_group_activate_action(G_ACTION_GROUP(app), "select-item",
        g_variant_new("(tssu)", revision, "/artists", paths[50], 50u));
    assert_selected_rows(assert_browser_models(window, "grid"), (const guint[]){0}, 1);
    g_action_group_change_action_state(G_ACTION_GROUP(app), "select", g_variant_new_boolean(FALSE));

    GeezerEntry owned = {.kind=GEEZER_ENTITY_PLAYLIST, .path="/playlist/1", .title="Owned", .playlist_group=GEEZER_PLAYLIST_PERSONAL};
    GeezerListing playlists = {.entries=&owned, .length=1};
    geezer_application_test_navigate(app, "/playlists");
    geezer_application_test_display_listing(app, &playlists, "/playlists");
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_signal_emit_by_name(playlist_filter(window, "Personal"), "clicked");
    g_action_group_activate_action(G_ACTION_GROUP(app), "back", NULL);
    assert_ordered_page_action(&actions, "/artists", 50, 0, GEEZER_RELEASE_ORDER_RANK);
    geezer_application_test_display_listing(app, &artists, "/artists");
    assert_sort_menu(sort, choices, G_N_ELEMENTS(choices), choices[1]);
    assert_saved_grid(window, &artists, az);
    assert_selected_rows(assert_browser_models(window, "grid"), (const guint[]){0}, 1);
    artists.length = artists.saved_total;
    artists.has_more = FALSE;
    geezer_application_test_append_listing(app, &artists, "/artists");
    choose_sort(sort, "Recently added");
    assert_saved_grid(window, &artists, NULL);
    assert_selected_rows(assert_browser_models(window, "grid"), (const guint[]){50}, 1);
    g_action_group_activate_action(G_ACTION_GROUP(app), "forward", NULL);
    assert_ordered_page_action(&actions, "/playlists", 1, 0, GEEZER_RELEASE_ORDER_RANK);
    geezer_application_test_display_listing(app, &playlists, "/playlists");
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_assert_true(gtk_toggle_button_get_active(playlist_filter(window, "Personal")));
    assert_playlist_sort(sort, TRUE, "Recently added");

    /* Paging a coherent overdelivery does not prove that we have the entire library. */
    artists.saved_partial = artists.has_more = TRUE;
    artists.length = 50;
    geezer_application_test_display_listing(app, &artists, "/artists");
    choose_sort(sort, "A–Z");
    assert_saved_grid(window, &artists, az);
    g_assert_true(gtk_widget_is_visible(scope));
    artists.length = artists.saved_total;
    artists.has_more = FALSE;
    geezer_application_test_append_listing(app, &artists, "/artists");
    g_assert_true(gtk_widget_is_visible(scope));
    g_assert_cmpstr(gtk_widget_get_tooltip_text(GTK_WIDGET(sort)), ==, "Sort loaded results");

    /* Ordinary paging: recency is a real sort over just the loaded entries. */
    artists = (GeezerListing){.entries=entries, .length=3, .has_more=TRUE};
    entries[0].added_key = 0;
    geezer_application_test_display_listing(app, &artists, "/artists");
    choose_sort(sort, "Recently added");
    assert_saved_grid(window, &artists, (const guint[]){1, 2, 0});
    g_assert_true(gtk_widget_is_visible(scope));
    choose_sort(sort, "A–Z");
    assert_saved_grid(window, &artists, (const guint[]){2, 1, 0});
    geezer_application_test_display_listing(app, NULL, NULL);
    geezer_application_test_set_action_sink(app, NULL, NULL);
    g_clear_pointer(&actions.target, g_variant_unref);
    g_free(actions.name);
}

static void check_saved_album_sort(GeezerApplication *app, GtkWindow *window)
{
    GeezerEntry entries[] = {
        {.kind=GEEZER_ENTITY_ALBUM, .path="/album/1", .title="Elm", .subtitle="C", .release_date="2020-01-01", .added_key=4},
        {.kind=GEEZER_ENTITY_ALBUM, .path="/album/2", .title="Ash", .subtitle="D", .release_date="2021-01-01", .added_key=3},
        {.kind=GEEZER_ENTITY_ALBUM, .path="/album/3", .title="Bay", .subtitle="B", .release_date="2022-01-01", .added_key=2},
        {.kind=GEEZER_ENTITY_ALBUM, .path="/album/4", .title="Alder", .subtitle="A", .release_date="2023-01-01", .added_key=1}
    };
    GeezerListing albums = {.entries=entries, .length=3, .saved_total=4, .has_more=TRUE};
    geezer_application_test_display_listing(app, &albums, "/albums");
    GtkDropDown *sort = GTK_DROP_DOWN(find_named(GTK_WIDGET(window), "catalogue-sort"));
    GtkWidget *scope = find_named(GTK_WIDGET(window), "catalogue-sort-scope");
    const gchar *choices[] = {"Recently added", "A-Z (album)", "A-Z (artist)", "Release date"};
    const guint orders[][3] = {{0, 1, 2}, {1, 2, 0}, {2, 0, 1}, {2, 1, 0}};
    assert_sort_menu(sort, choices, G_N_ELEMENTS(choices), choices[0]);
    g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(scope)), ==, "Loaded items");
    for (guint i = 0; i < G_N_ELEMENTS(choices); ++i) {
        choose_sort(sort, choices[i]);
        assert_saved_grid(window, &albums, orders[i]);
        g_assert_cmpint(gtk_widget_get_visible(scope), ==, i != 0);
    }
    albums.saved_partial = TRUE;
    choose_sort(sort, "Recently added");
    g_assert_true(gtk_widget_is_visible(scope));
    albums.length = albums.saved_total;
    albums.has_more = FALSE;
    geezer_application_test_append_listing(app, &albums, "/albums");
    g_assert_true(gtk_widget_is_visible(scope));

    /* A terminal partial page is not a complete library, even without Load More. */
    albums.length = 3;
    albums.saved_total = 0;
    entries[0].added_key = 0;
    geezer_application_test_display_listing(app, &albums, "/albums");
    choose_sort(sort, "Recently added");
    assert_saved_grid(window, &albums, (const guint[]){1, 2, 0});
    g_assert_true(gtk_widget_is_visible(scope));
    geezer_application_test_display_listing(app, NULL, NULL);
}

static AdwAlertDialog *open_create_dialog(GtkWindow *window, GtkWidget *opener, PlaylistWrite edit)
{
    gboolean track = edit == PLAYLIST_CREATE_TRACK, queue = edit == PLAYLIST_CREATE_QUEUE;
    g_assert_nonnull(opener);
    g_assert_true(gtk_widget_is_sensitive(opener));
    g_assert_true(gtk_widget_activate(opener));
    AdwDialog *dialog;
    while (!(dialog = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window))))
        g_main_context_iteration(NULL, TRUE);
    AdwAlertDialog *alert = ADW_ALERT_DIALOG(dialog);
    g_assert_cmpstr(adw_alert_dialog_get_heading(alert), ==, queue ? "Save Queue as Playlist" : "Create playlist");
    g_assert_cmpstr(adw_alert_dialog_get_response_label(alert, "create"), ==, track ? "Create and add track" : "Create");
    g_assert_cmpstr(adw_alert_dialog_get_close_response(alert), ==, "cancel");
    g_assert_false(adw_alert_dialog_get_response_enabled(alert, "create"));
    GtkEditable *name = GTK_EDITABLE(find_widget(GTK_WIDGET(alert), ADW_TYPE_ENTRY_ROW));
    g_assert_cmpstr(adw_preferences_row_get_title(ADW_PREFERENCES_ROW(name)), ==, "Name");
    gtk_editable_set_text(name, "  "); /* ASCII and Unicode whitespace only */
    g_assert_false(adw_alert_dialog_get_response_enabled(alert, "create"));
    gtk_editable_set_text(name, "New mix");
    g_assert_true(adw_alert_dialog_get_response_enabled(alert, "create"));
    AdwComboRow *visibility = ADW_COMBO_ROW(find_widget(GTK_WIDGET(alert), ADW_TYPE_COMBO_ROW));
    GtkStringList *choices = GTK_STRING_LIST(adw_combo_row_get_model(visibility));
    g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(choices)), ==, 3);
    g_assert_cmpuint(adw_combo_row_get_selected(visibility), ==, queue ? GEEZER_PLAYLIST_PRIVATE : GEEZER_PLAYLIST_PUBLIC);
    g_assert_cmpstr(gtk_string_list_get_string(choices, GEEZER_PLAYLIST_PUBLIC), ==, "Public");
    g_assert_cmpstr(gtk_string_list_get_string(choices, GEEZER_PLAYLIST_PRIVATE), ==, "Private");
    g_assert_cmpstr(gtk_string_list_get_string(choices, GEEZER_PLAYLIST_COLLABORATIVE), ==, "Public collaborative");
    if (!queue) adw_combo_row_set_selected(visibility, track ? GEEZER_PLAYLIST_COLLABORATIVE : GEEZER_PLAYLIST_PRIVATE);
    if (track) {
        GtkWidget *description = g_object_get_data(G_OBJECT(alert), "description");
        g_assert_cmpstr(adw_preferences_row_get_title(ADW_PREFERENCES_ROW(description)), ==, "Description (optional)");
        gtk_editable_set_text(GTK_EDITABLE(description), "For friends");
    }
    return g_object_ref(alert);
}

static void submit_create_dialog(GeezerApplication *app, GtkWindow *window, PlaylistUi *ui, AdwAlertDialog *alert, PlaylistWrite edit)
{
    g_assert_cmpint(playlist_write_count(ui), ==, 0);
    g_atomic_int_set(&ui->expected_write, edit);
    click_response(window, alert, "create");
    wait_management_write(ui, 1);
    g_assert_false(g_action_group_get_action_enabled(G_ACTION_GROUP(app), "playlist-manage"));
    g_assert_false(g_action_group_get_action_enabled(G_ACTION_GROUP(app), "queue-save"));
    release_management_ack(ui, GEEZER_PLAYLIST_CREATE);
    deliver_menu(ui, MENU_CHANGED);
    g_assert_true(g_action_group_get_action_enabled(G_ACTION_GROUP(app), "playlist-manage"));
    g_assert_cmpint(playlist_write_count(ui), ==, 1);
    if (edit == PLAYLIST_CREATE_QUEUE) g_assert_cmpint(g_atomic_int_get(&ui->queue_readbacks), ==, 1);
    else assert_playlist_queue_unchanged(app, ui->queue_revision);
}

static void check_create_personal(GeezerApplication *app, GtkWindow *window)
{
    PlaylistUi *ui = start_playlist_ui(app);
    open_verified_playlist_grid(window, geezer_application_test_controller(app), ui, MENU_EMPTY);
    GtkWidget *heading = find_named(GTK_WIDGET(window), "catalogue-heading-row");
    GtkWidget *create = response_button(heading, "+ New playlist");
    g_assert_nonnull(create);
    GtkWidget *filters = find_named(heading, "playlist-filters");
    g_assert_true(gtk_widget_get_parent(create) == gtk_widget_get_next_sibling(gtk_widget_get_parent(filters)));
    g_assert_true(gtk_widget_get_mapped(create)); /* All, even with an empty library. */
    g_autoptr(AdwAlertDialog) cancel = open_create_dialog(window, create, PLAYLIST_CREATE);
    click_response(window, cancel, "cancel");
    g_signal_emit_by_name(playlist_filter(window, "Personal"), "clicked");
    g_assert_true(gtk_widget_get_mapped(create) && gtk_widget_is_sensitive(create));
    g_assert_false(g_action_group_get_action_enabled(G_ACTION_GROUP(app), "select-all"));
    g_signal_emit_by_name(playlist_filter(window, "Added"), "clicked");
    g_assert_true(gtk_widget_get_mapped(create));
    g_autoptr(AdwAlertDialog) submit = open_create_dialog(window, create, PLAYLIST_CREATE);
    submit_create_dialog(app, window, ui, submit, PLAYLIST_CREATE);
}

static void check_create_from_track(GeezerApplication *app, GtkWindow *window)
{
    PlaylistUi *ui = start_playlist_ui(app);
    g_autoptr(GtkPopoverMenu) menu = open_browse_submenu(app, window, ui);
    deliver_menu(ui, MENU_EMPTY);
    while (!find_label_if(GTK_WIDGET(menu), "No editable playlists found.", gtk_widget_get_mapped))
        g_main_context_iteration(NULL, TRUE);
    g_autoptr(AdwAlertDialog) submit = open_create_dialog(window, mapped_menu_item(GTK_WIDGET(menu), "New playlist"), PLAYLIST_CREATE_TRACK);
    submit_create_dialog(app, window, ui, submit, PLAYLIST_CREATE_TRACK);
}

static void check_create_relogin(GeezerApplication *app, GtkWindow *window)
{
    PlaylistUi *ui = start_playlist_ui(app);
    g_autoptr(GtkPopoverMenu) menu = open_loading_submenu(playlist_queue_button(app, window), ui);
    deliver_menu(ui, MENU_ORIGINAL);
    assert_destinations(menu);
    g_autoptr(AdwAlertDialog) stale = open_create_dialog(window, mapped_menu_item(GTK_WIDGET(menu), "New playlist"), PLAYLIST_CREATE_TRACK);
    connect_playlist_account(geezer_application_test_controller(app)); /* Same verified user, new session. */
    while (adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) == ADW_DIALOG(stale))
        g_main_context_iteration(NULL, TRUE);
    g_signal_emit_by_name(stale, "response", "create");
    g_assert_cmpint(playlist_write_count(ui), ==, 0);
    g_assert_true(g_action_group_get_action_enabled(G_ACTION_GROUP(app), "playlist-manage"));
}

static AdwAlertDialog *open_queue_save_dialog(GtkWindow *window)
{
    GtkMenuButton *header = GTK_MENU_BUTTON(find_named(GTK_WIDGET(window), "queue-actions"));
    g_assert_nonnull(header);
    g_assert_true(menu_has_action(gtk_menu_button_get_menu_model(header), "app.queue-save"));
    g_autoptr(GtkPopoverMenu) menu = open_parent_menu(header);
    return open_create_dialog(window, mapped_menu_item(GTK_WIDGET(menu), "Save Queue as Playlist…"), PLAYLIST_CREATE_QUEUE);
}

static void check_create_queue(GeezerApplication *app, GtkWindow *window)
{
    PlaylistUi *ui = start_empty_playlist_ui(app);
    GeezerController *controller = geezer_application_test_controller(app);
    GAction *save = g_action_map_lookup_action(G_ACTION_MAP(app), "queue-save");
    g_assert_nonnull(save);
    g_assert_false(g_action_get_enabled(save));

    /* Restore a stopped queue with one past occurrence and current + upcoming ABAC. */
    const gchar *ids[] = {"90", "92", "91", "92", "93"};
    GeezerSession *session = geezer_session_new();
    session->account_id = g_strdup("42");
    session->cursor = 1;
    for (guint i = 0; i < G_N_ELEMENTS(ids); ++i) {
        GeezerSessionItem *item = g_new0(GeezerSessionItem, 1);
        item->serial = i + 1;
        item->id = g_strdup(ids[i]);
        item->title = g_strdup_printf("Track %s", ids[i]);
        g_ptr_array_add(session->items, item);
    }
    g_assert_true(geezer_controller_restore_session(controller, session));
    geezer_session_free(session);
    /* Model a resolved substitute without playing audio. The original ID is still 92. */
    g_set_str(&geezer_controller_current(controller)->track->id, "94");
    playlist_queue_button(app, window);
    g_assert_true(g_action_get_enabled(save));
    g_signal_emit_by_name(find_named(GTK_WIDGET(window), "queue-find-button"), "clicked");
    GtkEditable *entry = GTK_EDITABLE(find_named(GTK_WIDGET(window), "queue-find-entry"));
    gtk_editable_set_text(entry, "91");
    g_assert_false(g_action_get_enabled(save));
    gtk_editable_set_text(entry, "");
    g_assert_true(g_action_get_enabled(save));

    g_autoptr(AdwAlertDialog) cancel = open_queue_save_dialog(window);
    click_response(window, cancel, "cancel");
    g_assert_true(geezer_controller_can_switch(controller));
    g_assert_cmpint(playlist_write_count(ui), ==, 0);
    g_autoptr(AdwAlertDialog) submit = open_queue_save_dialog(window);
    const gchar *body = adw_alert_dialog_get_body(submit);
    g_assert_nonnull(strstr(body, "3 tracks"));
    g_assert_nonnull(strstr(body, "1 repeat will be skipped."));
    geezer_controller_clear_upcoming(controller);
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 2);
    guint64 revision = geezer_controller_queue_revision(controller);
    submit_create_dialog(app, window, ui, submit, PLAYLIST_CREATE_QUEUE);
    g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
    g_assert_true(g_action_get_enabled(save)); /* Current alone is enough. */
}

static void check_create_queue_relogin(GeezerApplication *app, GtkWindow *window)
{
    PlaylistUi *ui = start_playlist_ui(app);
    GeezerController *controller = geezer_application_test_controller(app);
    playlist_queue_button(app, window);
    g_autoptr(AdwAlertDialog) stale = open_queue_save_dialog(window);
    g_assert_cmpstr(adw_alert_dialog_get_body(stale), ==, "1 track");
    refresh_account(controller); /* Same verified ID, no intervening disconnect or queue change. */
    while (adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) == ADW_DIALOG(stale))
        g_main_context_iteration(NULL, TRUE);
    g_signal_emit_by_name(stale, "response", "create");
    g_assert_true(geezer_controller_can_switch(controller));
    g_assert_cmpint(playlist_write_count(ui), ==, 0);
    g_assert_true(g_action_group_get_action_enabled(G_ACTION_GROUP(app), "queue-save"));

    g_atomic_int_set(&ui->offline, TRUE);
    geezer_controller_authenticate(controller);
    while (geezer_controller_authenticated(controller)) g_main_context_iteration(NULL, TRUE);
    assert_playlist_queue_unchanged(app, ui->queue_revision);
    g_assert_false(g_action_group_get_action_enabled(G_ACTION_GROUP(app), "queue-save"));
}

static GtkWidget *find_playlist_card(GtkWidget *widget, const gchar *path)
{
    GObject *row = g_object_get_data(G_OBJECT(widget), "browser-row");
    if (row) {
        g_autoptr(GVariant) snapshot = geezer_application_test_row_snapshot(row);
        const gchar *bound_path;
        g_variant_get_child(snapshot, 2, "&s", &bound_path);
        return !g_strcmp0(bound_path, path) ? widget : NULL;
    }
    for (GtkWidget *child = gtk_widget_get_first_child(widget); child; child = gtk_widget_get_next_sibling(child)) {
        GtkWidget *card = find_playlist_card(child, path);
        if (card) return card;
    }
    return NULL;
}

static GtkPopoverMenu *open_playlist_card_menu(GtkWidget *grid, const gchar *path, GVariant **captured)
{
    GtkWidget *card = find_playlist_card(grid, path);
    g_assert_nonnull(card);
    GtkWidget *button = find_named(card, "card-menu");
    g_assert_true(GTK_IS_MENU_BUTTON(button));
    g_assert_true(gtk_widget_grab_focus(button));
    GtkPopoverMenu *menu = open_parent_menu(GTK_MENU_BUTTON(button));
    const gchar *label = manage_labels[GEEZER_PLAYLIST_DELETE];
    GVariant *target = find_menu_target(gtk_popover_menu_get_menu_model(menu), label, "app.playlist-manage");
    if (captured) {
        g_assert_nonnull(target);
        g_autoptr(GVariant) row = geezer_application_test_row_snapshot(g_object_get_data(G_OBJECT(card), "browser-row"));
        guint64 revision;
        g_variant_get_child(row, 0, "t", &revision);
        g_autoptr(GVariant) expected = g_variant_ref_sink(g_variant_new("(tsi)", revision, path, (gint)GEEZER_PLAYLIST_DELETE));
        g_assert_cmpvariant(target, expected);
        *captured = target;
    } else {
        g_assert_null(target);
        g_assert_null(mapped_menu_item(GTK_WIDGET(menu), label));
    }
    return menu;
}

static void check_playlist_card_delete(GeezerApplication *app, GtkWindow *window)
{
    PlaylistUi *ui = start_playlist_ui(app);
    GeezerController *controller = geezer_application_test_controller(app);
    open_verified_playlist_grid(window, controller, ui, MENU_ORIGINAL);
    GtkWidget *grid = find_named(GTK_WIDGET(window), "browser-grid");
    const gchar *ineligible[] = {"/playlist/82", "/playlist/83"};
    for (guint i = 0; i < G_N_ELEMENTS(ineligible); ++i) {
        g_autoptr(GtkPopoverMenu) menu = open_playlist_card_menu(grid, ineligible[i], NULL);
        gtk_popover_popdown(GTK_POPOVER(menu));
        while (gtk_widget_get_mapped(GTK_WIDGET(menu))) g_main_context_iteration(NULL, TRUE);
    }
    g_autoptr(GVariant) stale = NULL;
    g_autoptr(GtkPopoverMenu) menu = open_playlist_card_menu(grid, "/playlist/81", &stale);
    g_autoptr(AdwAlertDialog) cancel = activate_delete_dialog(window, menu);
    click_response(window, cancel, "cancel");
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/playlists");
    g_assert_cmpint(playlist_write_count(ui), ==, 0);
    g_clear_object(&menu);

    /* The same owned path survives refresh, but its old menu target must not. */
    open_verified_playlist_grid(window, controller, ui, MENU_ORIGINAL);
    g_assert_true(gtk_widget_activate_action_variant(GTK_WIDGET(window), "app.playlist-manage", stale));
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_assert_null(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)));
    g_autoptr(GVariant) current = NULL;
    menu = open_playlist_card_menu(grid, "/playlist/81", &current);
    g_assert_false(g_variant_equal(stale, current));
    g_autoptr(AdwAlertDialog) confirm = activate_delete_dialog(window, menu);
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/playlists");
    g_assert_cmpint(playlist_write_count(ui), ==, 0);
    g_atomic_int_set(&ui->expected_write, PLAYLIST_DELETE);
    click_response(window, confirm, "delete");
    wait_management_write(ui, 1);
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/playlists");
    release_management_ack(ui, GEEZER_PLAYLIST_DELETE);
    deliver_menu(ui, MENU_CHANGED);
    gtk_test_widget_wait_for_draw(GTK_WIDGET(grid));
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/playlists");
    const gchar *remaining[] = {"Renamed owned"};
    assert_playlist_grid(window, remaining, G_N_ELEMENTS(remaining));
    g_assert_nonnull(find_playlist_card(grid, "/playlist/84"));
    g_assert_cmpint(playlist_write_count(ui), ==, 1);
    assert_playlist_queue_unchanged(app, ui->queue_revision);
}

static GtkWidget *playlist_card_heart(GtkWidget *grid, const gchar *path)
{
    GtkWidget *card = find_playlist_card(grid, path);
    g_assert_nonnull(card);
    GtkWidget *heart = find_named(card, "card-favourite-button");
    g_assert_true(GTK_IS_BUTTON(heart));
    return heart;
}

static void assert_no_heart_target(GtkWidget *heart)
{
    g_assert_null(gtk_actionable_get_action_name(GTK_ACTIONABLE(heart)));
    g_assert_null(gtk_actionable_get_action_target_value(GTK_ACTIONABLE(heart)));
}

static GtkWidget *assert_playlist_heart(GtkWidget *grid, const gchar *path, GeezerPlaylistAction action)
{
    GtkWidget *heart = playlist_card_heart(grid, path);
    assert_favourite_overlay(heart);
    g_assert_true(gtk_widget_has_css_class(heart, "favourite-button"));
    g_assert_true(gtk_widget_get_mapped(heart));
    g_assert_true(gtk_widget_is_sensitive(heart));
    GtkImage *image = favourite_image(heart);
    g_assert_true(gtk_widget_get_mapped(GTK_WIDGET(image)));
    g_assert_cmpstr(gtk_image_get_icon_name(image), ==, action == GEEZER_PLAYLIST_UNFOLLOW ?
                    "geezer-heart-filled-symbolic" : "geezer-heart-outline-symbolic");
    g_assert_cmpstr(gtk_actionable_get_action_name(GTK_ACTIONABLE(heart)), ==, "app.playlist-manage");
    GtkWidget *card = find_playlist_card(grid, path);
    g_autoptr(GVariant) snapshot = geezer_application_test_row_snapshot(g_object_get_data(G_OBJECT(card), "browser-row"));
    guint64 revision;
    g_variant_get_child(snapshot, 0, "t", &revision);
    g_autoptr(GVariant) expected = g_variant_ref_sink(g_variant_new("(tsi)", revision, path, (gint)action));
    GVariant *target = gtk_actionable_get_action_target_value(GTK_ACTIONABLE(heart));
    g_assert_nonnull(target);
    g_assert_cmpvariant(target, expected);
    return heart;
}

/* Exercise the row's capture-phase hit test, which must claim Open but let
 * the overlay button receive its own click. Emitting clicked alone skips it. */
static void playlist_primary_gesture(GtkWidget *card, GtkWidget *control)
{
    graphene_rect_t bounds;
    g_assert_true(gtk_widget_compute_bounds(control, card, &bounds));
    gdouble x = bounds.origin.x + bounds.size.width / 2, y = bounds.origin.y + bounds.size.height / 2;
    GtkWidget *picked = gtk_widget_pick(card, x, y, GTK_PICK_DEFAULT);
    g_assert_true(picked && (picked == control || gtk_widget_is_ancestor(picked, control)));
    g_autoptr(GtkEventController) click = named_controller(card, "catalogue-click", GTK_TYPE_GESTURE_CLICK);
    g_assert_cmpuint(gtk_gesture_single_get_button(GTK_GESTURE_SINGLE(click)), ==, GDK_BUTTON_PRIMARY);
    g_signal_emit_by_name(click, "pressed", 1, x, y);
    if (control == g_object_get_data(G_OBJECT(card), "favourite"))
        g_assert_null(g_object_get_data(G_OBJECT(card), "catalogue-pressed"));
    g_signal_emit_by_name(click, "released", 1, x, y);
}

static void check_playlist_card_open(GeezerApplication *app, GtkWindow *window)
{
    PlaylistUi *ui = start_playlist_ui(app);
    GeezerController *controller = geezer_application_test_controller(app);
    const struct { const gchar *path, *control, *shelf; MenuReply reply; } visits[] = {
        {"/playlist/82", "open", "Added", MENU_UNPROVEN}, {"/playlist/81", "title-open", "Personal", MENU_ORIGINAL},
        {"/playlist/83", "title-open", "All", MENU_ORIGINAL}, {"/playlist/81", "open", "Personal", MENU_ORIGINAL},
        {"/playlist/87", "open", "Added", MENU_FOREIGN_CHART}
    };
    for (guint i = 0; i < G_N_ELEMENTS(visits); ++i) {
        open_verified_playlist_grid(window, controller, ui, visits[i].reply);
        gboolean followed = !strcmp(visits[i].shelf, "Added");
        GtkToggleButton *filter = playlist_filter(window, visits[i].shelf);
        if (!gtk_toggle_button_get_active(filter)) g_signal_emit_by_name(filter, "clicked");
        gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
        GtkWidget *grid = find_named(GTK_WIDGET(window), "browser-grid");
        if (followed) assert_playlist_heart(grid, visits[i].path, GEEZER_PLAYLIST_UNFOLLOW);
        else {
            GtkWidget *heart = playlist_card_heart(grid, visits[i].path);
            assert_no_heart_target(heart);
            g_assert_false(gtk_widget_get_visible(heart));
        }
        GtkWidget *card = find_playlist_card(grid, visits[i].path);
        g_autoptr(GtkEventController) context = named_controller(card, NULL, GTK_TYPE_GESTURE_CLICK);
        g_assert_cmpuint(gtk_gesture_single_get_button(GTK_GESTURE_SINGLE(context)), ==, GDK_BUTTON_SECONDARY);
        GtkMenuButton *more = g_object_get_data(G_OBJECT(card), "menu");
        assert_unbuilt_menu(more);
        g_signal_emit_by_name(context, "pressed", 1, 5., 5.);
        GtkPopover *popup = gtk_menu_button_get_popover(more);
        assert_pointer_menu(popup, card, 5, 5);
        g_assert_true(gtk_widget_get_mapped(GTK_WIDGET(popup)));
        gtk_test_widget_wait_for_draw(GTK_WIDGET(popup));
        const gchar *label = "Unfollow Playlist";
        assert_copy_link(button_menu_model(more), visits[i].path);
        g_assert_cmpint(mapped_menu_item(GTK_WIDGET(popup), label) != NULL, ==, followed);
        if (followed) {
            g_autoptr(GVariant) target = find_menu_target(button_menu_model(more), label, "app.playlist-manage");
            g_assert_nonnull(target);
            g_assert_cmpvariant(target, gtk_actionable_get_action_target_value(GTK_ACTIONABLE(playlist_card_heart(grid, visits[i].path))));
        }
        gtk_menu_button_popdown(more);
        while (gtk_widget_get_mapped(GTK_WIDGET(popup))) g_main_context_iteration(NULL, TRUE);
        GtkWidget *control = g_object_get_data(G_OBJECT(card), visits[i].control);
        g_assert_true(GTK_IS_BUTTON(control));
        playlist_primary_gesture(card, control);
        while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
        g_assert_cmpstr(geezer_controller_path(controller), ==, visits[i].path);
        gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
        GtkWidget *button = find_named(GTK_WIDGET(window), "detail-playlist-delete");
        if (!strcmp(visits[i].shelf, "Personal")) {
            g_assert_true(GTK_IS_BUTTON(button));
            g_assert_nonnull(find_label_if(button, manage_labels[GEEZER_PLAYLIST_DELETE], gtk_widget_get_mapped));
            g_assert_true(gtk_widget_is_sensitive(button));
        } else g_assert_false(button && gtk_widget_get_mapped(button));
        GtkWidget *filters = find_named(GTK_WIDGET(window), "playlist-filters");
        g_assert_false(filters && gtk_widget_is_visible(filters));
        GtkWidget *unfollow = visible_unfollow(window);
        if (followed) {
            g_assert_true(GTK_IS_BUTTON(unfollow));
            g_assert_nonnull(find_label_if(unfollow, "Unfollow Playlist", gtk_widget_get_mapped));
            g_assert_true(gtk_widget_is_sensitive(unfollow));
            g_assert_cmpstr(gtk_actionable_get_action_name(GTK_ACTIONABLE(unfollow)), ==, "app.playlist-manage");
            g_autoptr(GVariant) target = management_target(window, visits[i].path, GEEZER_PLAYLIST_UNFOLLOW);
            g_assert_cmpvariant(gtk_actionable_get_action_target_value(GTK_ACTIONABLE(unfollow)), target);
            g_autoptr(GtkPopoverMenu) header = open_parent_menu(detail_button(window));
            g_assert_nonnull(mapped_menu_item(GTK_WIDGET(header), manage_labels[GEEZER_PLAYLIST_UNFOLLOW]));
            g_assert_null(mapped_menu_item(GTK_WIDGET(header), manage_labels[GEEZER_PLAYLIST_FOLLOW]));
            gtk_menu_button_popdown(detail_button(window));
            while (gtk_widget_get_mapped(GTK_WIDGET(header))) g_main_context_iteration(NULL, TRUE);

            GtkMenuButton *track = playlist_track_button(window, "First track");
            g_assert_false(menu_has_action(inspect_row_menu(track), "app.playlist-remove"));
        } else g_assert_null(unfollow);
        if (!strcmp(visits[i].path, "/playlist/82")) {
            GtkMenuButton *track = playlist_track_button(window, "First track");
            g_autoptr(GtkPopoverMenu) choices = open_cached_submenu(track, "Second owned");
            assert_destinations(choices); /* Followed, but not an Add destination. */
            gtk_menu_button_popdown(track);
            while (gtk_widget_get_mapped(GTK_WIDGET(choices))) g_main_context_iteration(NULL, TRUE);

            gint reads = g_atomic_int_get(&ui->menu_reads);
            g_atomic_int_set(&ui->expect_read, TRUE);
            g_action_group_activate_action(G_ACTION_GROUP(app), "back", NULL);
            wait_for_menu_read(ui, reads + 1);
            deliver_menu(ui, MENU_ORIGINAL);
            gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
            g_assert_true(gtk_toggle_button_get_active(playlist_filter(window, "Added")));
            assert_playlist_grid(window, (const gchar *[]){"Foreign list"}, 1);
        }
        g_assert_null(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)));
    }
    g_assert_cmpint(playlist_write_count(ui), ==, 0);
    assert_playlist_queue_unchanged(app, ui->queue_revision);
}

static void check_playlist_card_guards(GeezerApplication *app, GtkWindow *window)
{
    PlaylistUi *ui = start_playlist_ui(app);
    GeezerController *controller = geezer_application_test_controller(app);
    open_verified_playlist_grid(window, controller, ui, MENU_UNPROVEN);
    GtkWidget *grid = find_named(GTK_WIDGET(window), "browser-grid");
    GtkToggleButton *added = playlist_filter(window, "Added");
    g_signal_emit_by_name(added, "clicked");
    gtk_test_widget_wait_for_draw(grid);
    const gchar *path = "/playlist/82";
    g_autoptr(GtkWidget) previous = g_object_ref(assert_playlist_heart(grid, path, GEEZER_PLAYLIST_UNFOLLOW));
    g_autoptr(GVariant) stale = g_variant_ref(gtk_actionable_get_action_target_value(GTK_ACTIONABLE(previous)));

    /* GTK may recycle the very same widget or detach it. In neither case
     * may it keep a foreign target when only owned cards are displayed. */
    g_signal_emit_by_name(playlist_filter(window, "Personal"), "clicked");
    gtk_test_widget_wait_for_draw(grid);
    assert_no_heart_target(previous);
    assert_no_heart_target(playlist_card_heart(grid, "/playlist/81"));
    g_signal_emit_by_name(previous, "clicked");
    g_signal_emit_by_name(added, "clicked");
    gtk_test_widget_wait_for_draw(grid);
    GtkWidget *heart = assert_playlist_heart(grid, path, GEEZER_PLAYLIST_UNFOLLOW);
    g_autoptr(GVariant) current = g_variant_ref(gtk_actionable_get_action_target_value(GTK_ACTIONABLE(heart)));
    g_assert_false(g_variant_equal(stale, current));
    g_assert_true(gtk_widget_activate_action_variant(grid, "app.playlist-manage", stale));

    g_action_group_change_action_state(G_ACTION_GROUP(app), "select", g_variant_new_boolean(TRUE));
    gtk_test_widget_wait_for_draw(grid);
    g_assert_true(selection_mode(app));
    heart = playlist_card_heart(grid, path);
    g_assert_false(gtk_widget_get_mapped(heart));
    g_assert_true(gtk_widget_activate_action_variant(grid, "app.playlist-manage", current));
    gtk_test_widget_wait_for_draw(grid);
    g_assert_true(selection_mode(app));
    g_assert_cmpint(g_atomic_int_get(&ui->foreign_headers), ==, 0);
    g_assert_cmpint(g_atomic_int_get(&ui->menu_reads), ==, 1);
    g_assert_cmpint(playlist_write_count(ui), ==, 0);
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/playlists");
    assert_playlist_queue_unchanged(app, ui->queue_revision);

    /* A failed refresh keeps the card, but must withdraw Unfollow even in an open menu. */
    g_action_group_change_action_state(G_ACTION_GROUP(app), "select", g_variant_new_boolean(FALSE));
    g_atomic_int_set(&ui->expect_read, TRUE);
    geezer_controller_browse(controller, "/playlists", FALSE);
    wait_for_menu_read(ui, 2);
    gtk_test_widget_wait_for_draw(grid);
    g_autoptr(GtkPopoverMenu) menu = open_playlist_card_menu(grid, path, NULL);
    g_assert_nonnull(mapped_menu_item(GTK_WIDGET(menu), "Unfollow Playlist"));
    deliver_menu(ui, MENU_FAILURE);
    g_assert_null(find_menu_target(gtk_popover_menu_get_menu_model(menu), "Unfollow Playlist", "app.playlist-manage"));
}

/* Both directions go through the mapped button and real application action.
 * The fake admits exactly one method/body, only after the explicit click. */
static void click_playlist_heart(GeezerApplication *app, GtkWidget *grid, PlaylistUi *ui,
                                 const gchar *page, GeezerPlaylistAction action)
{
    GeezerController *controller = geezer_application_test_controller(app);
    const gchar *path = "/playlist/82";
    GtkWidget *heart = assert_playlist_heart(grid, path, action);
    g_autoptr(GVariant) target = g_variant_ref(gtk_actionable_get_action_target_value(GTK_ACTIONABLE(heart)));
    g_assert_true(gtk_widget_grab_focus(heart));
    gtk_test_widget_wait_for_draw(grid);
    g_assert_true(gtk_widget_get_can_target(heart));
    playlist_primary_gesture(find_playlist_card(grid, path), heart);
    g_assert_false(geezer_controller_browsing(controller));
    g_assert_cmpstr(geezer_controller_path(controller), ==, page);
    g_assert_cmpint(playlist_write_count(ui), ==, 0);
    gboolean following = action == GEEZER_PLAYLIST_FOLLOW;
    g_atomic_int_set(&ui->expect_read, TRUE);
    g_atomic_int_set(&ui->expected_write, following ? PLAYLIST_FOLLOW : PLAYLIST_UNFOLLOW);
    g_signal_emit_by_name(heart, "clicked");
    wait_for_menu_read(ui, 2);
    g_async_queue_push(ui->menu_gate, GINT_TO_POINTER(following ? MENU_EMPTY : MENU_UNPROVEN));
    wait_management_write(ui, 1);
    g_assert_false(gtk_widget_is_sensitive(heart));
    g_assert_true(gtk_widget_activate_action_variant(grid, "app.playlist-manage", target)); /* ack still held */
    g_assert_cmpstr(geezer_controller_path(controller), ==, page);
    assert_playlist_queue_unchanged(app, ui->queue_revision);
    release_management_ack(ui, action);
    if (following) assert_no_heart_target(playlist_card_heart(grid, path)); /* An ack is not membership. */
    deliver_menu(ui, following ? MENU_UNPROVEN : MENU_CHANGED);
    gtk_test_widget_wait_for_draw(GTK_WIDGET(gtk_widget_get_root(grid))); /* Added can now be empty. */
    g_assert_cmpint(g_atomic_int_get(&ui->menu_reads), ==, 3);
    g_assert_cmpint(playlist_write_count(ui), ==, 1);
    g_assert_cmpstr(geezer_controller_path(controller), ==, page);
    assert_playlist_queue_unchanged(app, ui->queue_revision);
}

static void check_playlist_card_unfollow(GeezerApplication *app, GtkWindow *window)
{
    PlaylistUi *ui = start_playlist_ui(app);
    open_verified_playlist_grid(window, geezer_application_test_controller(app), ui, MENU_UNPROVEN);
    g_signal_emit_by_name(playlist_filter(window, "Added"), "clicked");
    GtkWidget *grid = find_named(GTK_WIDGET(window), "browser-grid");
    gtk_test_widget_wait_for_draw(grid);
    click_playlist_heart(app, grid, ui, "/playlists", GEEZER_PLAYLIST_UNFOLLOW);
    g_assert_true(gtk_toggle_button_get_active(playlist_filter(window, "Added")));
    g_assert_null(find_playlist_card(grid, "/playlist/82"));
}

static void check_search_playlist_follow(GeezerApplication *app, GtkWindow *window)
{
    PlaylistUi *ui = start_playlist_ui(app);
    const gchar *page = "/search/playlist?q=hearts";
    g_atomic_int_set(&ui->expect_read, TRUE); /* First eligible page, without opening any detail or menu. */
    open_playlist_ui_page(app, page);
    GtkWidget *grid = find_named(GTK_WIDGET(window), "browser-grid");
    gtk_test_widget_wait_for_draw(grid);
    assert_no_heart_target(playlist_card_heart(grid, "/playlist/82"));
    wait_for_menu_read(ui, 1);
    deliver_menu(ui, MENU_EMPTY);
    gtk_test_widget_wait_for_draw(grid);
    assert_no_heart_target(playlist_card_heart(grid, "/playlist/81"));
    assert_no_heart_target(playlist_card_heart(grid, "/playlist/83"));
    assert_no_heart_target(playlist_card_heart(grid, "/playlist/87"));
    click_playlist_heart(app, grid, ui, page, GEEZER_PLAYLIST_FOLLOW);
    assert_playlist_heart(grid, "/playlist/82", GEEZER_PLAYLIST_UNFOLLOW);

    open_playlist_ui_page(app, "/search/all?q=hearts");
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    GtkWidget *preview = find_named(GTK_WIDGET(window), "search-section-playlists");
    g_assert_nonnull(preview);
    assert_playlist_heart(preview, "/playlist/82", GEEZER_PLAYLIST_UNFOLLOW);
    g_assert_cmpint(g_atomic_int_get(&ui->menu_reads), ==, 3); /* Reuses the verified result. */
}

static void test_playlist_card_guards(void) { run_display_fixture(check_playlist_card_guards); }
static void test_playlist_card_unfollow(void) { run_display_fixture(check_playlist_card_unfollow); }
static void test_search_playlist_follow(void) { run_display_fixture(check_search_playlist_follow); }
static void test_playlist_card_delete(void) { run_display_fixture(check_playlist_card_delete); }
static void test_playlist_card_open(void) { run_display_fixture(check_playlist_card_open); }
static void test_playlist_filters(void) { run_display_fixture(check_playlist_filters); }
static void test_playlist_sort_history(void) { run_display_fixture(check_playlist_sort_history); }
static void test_saved_artist_sort(void) { run_display_fixture(check_saved_artist_sort); }
static void test_saved_album_sort(void) { run_display_fixture(check_saved_album_sort); }
static void test_create_personal(void) { run_display_fixture(check_create_personal); }
static void test_create_from_track(void) { run_display_fixture(check_create_from_track); }
static void test_create_relogin(void) { run_display_fixture(check_create_relogin); }
static void test_create_queue(void) { run_display_fixture(check_create_queue); }
static void test_create_queue_relogin(void) { run_display_fixture(check_create_queue_relogin); }
static void check_manage_delete(GeezerApplication *app, GtkWindow *window) { check_delete_completion(app, window, DELETE_STAY); }
static void check_manage_delete_away(GeezerApplication *app, GtkWindow *window) { check_delete_completion(app, window, DELETE_AWAY); }
static void check_delete_reopen(GeezerApplication *app, GtkWindow *window) { check_delete_completion(app, window, DELETE_REOPEN); }
static void check_delete_closed(GeezerApplication *app, GtkWindow *window) { check_delete_completion(app, window, DELETE_CLOSED); }
static void test_manage_unverified(void) { run_display_fixture(check_manage_unverified); }
static void test_manage_foreign(void) { run_display_fixture(check_manage_foreign); }
static void test_foreign_incomplete_refresh(void) { run_display_fixture(check_foreign_incomplete_refresh); }
static void test_manage_delete_stale(void) { run_display_fixture(check_manage_delete_stale); }
static void test_manage_delete(void) { run_display_fixture(check_manage_delete); }
static void test_manage_delete_away(void) { run_display_fixture(check_manage_delete_away); }
static void test_delete_reopen(void) { run_display_fixture(check_delete_reopen); }
static void test_delete_closed(void) { run_display_fixture(check_delete_closed); }

static GtkWidget *player_title_button(GtkWindow *window)
{
    GtkWidget *bar = find_named(GTK_WIDGET(window), "player-bar");
    g_assert_nonnull(bar);
    GtkWidget *button = find_named(bar, "player-title-button");
    g_assert_true(GTK_IS_BUTTON(button));
    g_assert_true(gtk_widget_get_focusable(button));
    g_assert_true(GTK_IS_LABEL(find_css_class(button, "player-title")));
    return button;
}

static gboolean record_press(GtkEventControllerLegacy *controller G_GNUC_UNUSED, GdkEvent *event, graphene_point_t *point)
{
    if (gdk_event_get_event_type(event) == GDK_BUTTON_PRESS) {
        double x, y;
        g_assert_true(gdk_event_get_position(event, &x, &y));
        *point = GRAPHENE_POINT_INIT(x, y);
    }
    return FALSE;
}

static graphene_point_t private_mutter_right_click(GDBusConnection *bus, const gchar *session,
                                                  GtkWindow *window, GtkWidget *anchor)
{
    private_mutter_point_at(bus, session, window, anchor);
    /* Capture the actual surface coordinates: the pointer may be off-centre. */
    graphene_point_t point = GRAPHENE_POINT_INIT(-1, -1);
    GtkEventController *probe = gtk_event_controller_legacy_new();
    gtk_event_controller_set_propagation_phase(probe, GTK_PHASE_CAPTURE);
    g_signal_connect(probe, "event", G_CALLBACK(record_press), &point);
    gtk_widget_add_controller(GTK_WIDGET(window), probe);
    g_variant_unref(find_mutter_call(bus, session, "NotifyPointerButton", g_variant_new("(ib)", 0x111, TRUE)));
    g_variant_unref(find_mutter_call(bus, session, "NotifyPointerButton", g_variant_new("(ib)", 0x111, FALSE)));
    while (point.x < 0) g_main_context_iteration(NULL, TRUE);
    gtk_widget_remove_controller(GTK_WIDGET(window), probe);
    return point;
}

static void assert_popup_at_pointer(GtkWidget *popup, graphene_point_t point, gboolean bottom)
{
    /* Compare the visible menu, not the outer edge of its shadow. Now Playing
     * may slide up at the bottom of the monitor. */
    GdkPopup *surface = GDK_POPUP(gtk_native_get_surface(GTK_NATIVE(popup)));
    graphene_rect_t child;
    g_assert_true(gtk_widget_compute_bounds(gtk_popover_get_child(GTK_POPOVER(popup)), popup, &child));
    g_assert_cmpfloat_with_epsilon(gdk_popup_get_position_x(surface) + child.origin.x, point.x + 1, 2);
    if (!bottom)
        g_assert_cmpfloat_with_epsilon(gdk_popup_get_position_y(surface) + child.origin.y, point.y, 2);
    g_assert_cmpint(gtk_popover_get_position(GTK_POPOVER(popup)), ==, GTK_POS_RIGHT);
}

static void check_copy_link(GeezerApplication *app, GtkWindow *window)
{
    /* Only the private display's clipboard may be replaced by a test. */
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    g_autofree gchar *session = private_mutter_start(window, bus);
    GtkWidget *title = player_title_button(window);
    GtkWidget *cover = find_named(GTK_WIDGET(window), "player-artwork");
    g_assert_false(press_named_key(title, NULL, GDK_KEY_Menu, 0));
    GeezerController *controller = geezer_application_test_controller(app);
    connect_playback_account(controller);
    connect_source_audio(geezer_controller_player(controller), "source-audio");

    const gchar *link = "https://www.deezer.com/track/123457";
    g_assert_true(geezer_controller_open_uri(controller, link));
    while (geezer_controller_position(controller) <= 0) g_main_context_iteration(NULL, TRUE);
    geezer_controller_pause(controller);
    g_assert_cmpstr(geezer_controller_current(controller)->track->id, ==, "123456"); /* Playback fallback. */
    guint64 revision = geezer_controller_queue_revision(controller);

    /* With a playable title focused, plain F10 must still open the main
     * menu, not the track menu reached by Shift+F10 below. */
    GtkWidget *header = find_named(GTK_WIDGET(window), "window-header");
    GtkMenuButton *main_menu = GTK_MENU_BUTTON(find_widget(header, GTK_TYPE_MENU_BUTTON));
    GtkWidget *primary = GTK_WIDGET(gtk_menu_button_get_popover(main_menu));
    g_assert_true(gtk_menu_button_get_primary(main_menu));
    g_assert_true(gtk_widget_grab_focus(title));
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_assert_true(gtk_widget_has_focus(title));
    find_send_key(bus, session, GDK_KEY_F10);
    while (!gtk_widget_get_mapped(primary)) g_main_context_iteration(NULL, TRUE);
    gtk_test_widget_wait_for_draw(primary);
    g_assert_true(gtk_menu_button_get_active(main_menu));
    g_assert_nonnull(mapped_menu_item(primary, "Preferences"));
    find_send_key(bus, session, GDK_KEY_Escape);
    while (gtk_widget_get_mapped(primary)) g_main_context_iteration(NULL, TRUE);
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_assert_false(gtk_menu_button_get_active(main_menu));

    GtkWidget *anchors[] = {cover, title, title};
    for (guint i = 0; i < G_N_ELEMENTS(anchors); ++i) {
        GtkWidget *anchor = anchors[i];
        graphene_point_t point = {0};
        if (i < 2) point = private_mutter_right_click(bus, session, window, anchor);
        else {
            g_assert_true(gtk_widget_grab_focus(title));
            gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
            g_assert_true(gtk_widget_has_focus(title));
            find_key_state(bus, session, GDK_KEY_Shift_L, TRUE);
            find_send_key(bus, session, GDK_KEY_F10);
            find_key_state(bus, session, GDK_KEY_Shift_L, FALSE);
        }
        GtkWidget *popup;
        gint64 deadline = g_get_monotonic_time() + 2 * G_TIME_SPAN_SECOND;
        while (!(popup = find_widget(cover, GTK_TYPE_POPOVER_MENU)) || !gtk_widget_get_mapped(popup)) {
            g_assert_cmpint(g_get_monotonic_time(), <, deadline);
            gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
        }
        gtk_test_widget_wait_for_draw(popup);
        if (i < 2) assert_popup_at_pointer(popup, point, TRUE);
        else assert_button_menu(GTK_POPOVER(popup));
        assert_copy_link(gtk_popover_menu_get_menu_model(GTK_POPOVER_MENU(popup)), "/track/123457");
        assert_track_mix(gtk_popover_menu_get_menu_model(GTK_POPOVER_MENU(popup)), "/mix/123457");
        if (i < 2) gtk_popover_popdown(GTK_POPOVER(popup));
        else g_assert_true(gtk_widget_activate(mapped_menu_item(popup, "Copy Deezer Link")));
        while (gtk_widget_get_mapped(popup)) g_main_context_iteration(NULL, TRUE);
        gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    }
    GdkClipboard *clipboard = gtk_widget_get_clipboard(title);
    g_assert_true(gdk_clipboard_is_local(clipboard));
    g_assert_nonnull(find_label_if(GTK_WIDGET(window), "Link copied", gtk_widget_get_mapped));
    g_autoptr(GdkContentProvider) content = g_object_ref(gdk_clipboard_get_content(clipboard));
    GValue text = G_VALUE_INIT;
    g_value_init(&text, G_TYPE_STRING);
    g_assert_true(gdk_content_provider_get_value(content, &text, NULL));
    g_assert_cmpstr(g_value_get_string(&text), ==, link);
    g_value_unset(&text);
    const gchar *invalid[] = {"/artist/41/top", "/playlist/7?extra", "/search/track?q=test", "https://media.example.test/fixture"};
    for (guint i = 0; i < G_N_ELEMENTS(invalid); ++i) {
        g_assert_true(gtk_widget_activate_action(title, "app.copy-link", "s", invalid[i]));
        g_assert_true(gdk_clipboard_get_content(clipboard) == content);
    }
    g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PAUSED);
    geezer_controller_stop(controller);
    g_variant_unref(find_mutter_call(bus, session, "Stop", NULL));
}

static void test_copy_link(void) { run_private_mutter_fixture(check_copy_link); }

static void check_suggestion_actions(GeezerApplication *app, GtkWindow *window)
{
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    g_autofree gchar *session = private_mutter_start(window, bus);
    PlaylistUi *ui = start_playlist_ui(app);
    open_playlist_ui_page(app, "/playlist/81");
    GeezerController *controller = geezer_application_test_controller(app);
    GPtrArray *queue = geezer_controller_queue(controller);
    GtkWidget *search = find_named(GTK_WIDGET(window), "search-entry");
    GtkListBox *list = GTK_LIST_BOX(find_named(GTK_WIDGET(window), "search-suggestion-list"));
    g_assert_true(gtk_widget_grab_focus(search));
    gtk_editable_set_text(GTK_EDITABLE(search), "tracks");
    while (!gtk_list_box_get_row_at_index(list, 1)) g_main_context_iteration(NULL, TRUE);
    GtkWidget *row = GTK_WIDGET(gtk_list_box_get_row_at_index(list, 0));
    GtkMenuButton *button = GTK_MENU_BUTTON(find_widget(row, GTK_TYPE_MENU_BUTTON));
    assert_unbuilt_menu(button);
    graphene_point_t point = private_mutter_right_click(bus, session, window, row);
    while (!gtk_menu_button_get_active(button)) g_main_context_iteration(NULL, TRUE);
    GtkWidget *popup = GTK_WIDGET(gtk_menu_button_get_popover(button));
    gtk_test_widget_wait_for_draw(popup);
    assert_popup_at_pointer(popup, point, FALSE);
    g_assert_true(gtk_widget_activate(mapped_menu_item(popup, "Play Next")));
    while (queue->len < 2 || gtk_widget_get_mapped(popup)) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpuint(queue->len, ==, 2);
    g_assert_cmpstr(((GeezerQueueItem *)queue->pdata[0])->track->id, ==, "91");
    g_assert_cmpstr(((GeezerQueueItem *)queue->pdata[1])->track->id, ==, "92");

    g_assert_true(gtk_widget_grab_focus(search));
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    find_send_key(bus, session, GDK_KEY_Down);
    while (!gtk_widget_has_focus(row)) g_main_context_iteration(NULL, TRUE);
    find_key_state(bus, session, GDK_KEY_Shift_L, TRUE);
    find_send_key(bus, session, GDK_KEY_F10);
    find_key_state(bus, session, GDK_KEY_Shift_L, FALSE);
    while (!gtk_widget_get_mapped(popup)) g_main_context_iteration(NULL, TRUE);
    gtk_test_widget_wait_for_draw(popup);
    assert_button_menu(GTK_POPOVER(popup));
    g_assert_true(gtk_widget_activate(mapped_menu_item(popup, "Add to Queue")));
    while (queue->len < 3 || gtk_widget_get_mapped(popup)) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpuint(queue->len, ==, 3);
    g_assert_cmpstr(((GeezerQueueItem *)queue->pdata[2])->track->id, ==, "91");
    g_assert_null(geezer_controller_current(controller));

    find_click_widget(bus, session, window, GTK_WIDGET(button));
    while (!gtk_widget_get_mapped(popup)) g_main_context_iteration(NULL, TRUE);
    gtk_test_widget_wait_for_draw(popup);
    assert_button_menu(GTK_POPOVER(popup));
    find_send_key(bus, session, GDK_KEY_Escape);
    while (gtk_widget_get_mapped(popup)) g_main_context_iteration(NULL, TRUE);
    g_assert_true(gtk_widget_get_mapped(GTK_WIDGET(list)));
    g_assert_cmpstr(gtk_editable_get_text(GTK_EDITABLE(search)), ==, "tracks");
    g_assert_cmpint(g_atomic_int_get(&ui->menu_reads), ==, 0);

    /* The second suggestion must not inherit Remove from the open, owned playlist. */
    row = GTK_WIDGET(gtk_list_box_get_row_at_index(list, 1));
    button = GTK_MENU_BUTTON(find_widget(row, GTK_TYPE_MENU_BUTTON));
    g_autoptr(GtkPopoverMenu) menu = open_loading_submenu(button, ui);
    deliver_menu(ui, MENU_ORIGINAL);
    assert_destinations(menu);
    assert_copy_link(button_menu_model(button), "/track/92");
    assert_track_mix(button_menu_model(button), "/mix/92");
    g_assert_false(menu_has_action(button_menu_model(button), "app.playlist-remove"));
    g_autoptr(AdwAlertDialog) dialog = open_create_dialog(window, mapped_menu_item(GTK_WIDGET(menu), "New playlist"), PLAYLIST_CREATE_TRACK);
    g_assert_cmpstr(g_object_get_data(G_OBJECT(dialog), "track"), ==, "/track/92");
    click_response(window, dialog, "cancel");
    g_assert_cmpint(playlist_write_count(ui), ==, 0);
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/playlist/81");
    g_variant_unref(find_mutter_call(bus, session, "Stop", NULL));
}

static void test_suggestion_actions(void) { run_private_mutter_fixture(check_suggestion_actions); }

static void check_suggestion_play(GeezerApplication *app, GtkWindow *window)
{
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    g_autofree gchar *session = private_mutter_start(window, bus);
    start_playlist_ui(app);
    GeezerController *controller = geezer_application_test_controller(app);
    play_fixture_track(controller);
    geezer_controller_pause(controller);
    GtkWidget *root = GTK_WIDGET(window);
    GtkWidget *play = find_css_class(find_named(root, "player-bar"), "suggested-action");
    g_assert_cmpstr(gtk_actionable_get_action_name(GTK_ACTIONABLE(play)), ==, "app.play-pause");
    GtkWidget *search = find_named(root, "search-entry");
    GtkListBox *list = GTK_LIST_BOX(find_named(root, "search-suggestion-list"));
    g_assert_true(gtk_widget_grab_focus(search));
    gtk_editable_set_text(GTK_EDITABLE(search), "tracks");
    while (!gtk_list_box_get_row_at_index(list, 1)) g_main_context_iteration(NULL, TRUE);
    GtkWidget *row = GTK_WIDGET(gtk_list_box_get_row_at_index(list, 0));
    private_mutter_right_click(bus, session, window, row);
    GtkWidget *popup = find_widget(row, GTK_TYPE_POPOVER_MENU);
    g_assert_true(gtk_widget_get_mapped(popup));
    gtk_test_widget_wait_for_draw(popup);
    /* The menu has a pointer grab, so the button cannot report hover yet. */
    aim_at_widget(bus, session, root, play);
    g_variant_unref(find_mutter_call(bus, session, "NotifyPointerButton", g_variant_new("(ib)", 0x110, TRUE)));
    g_variant_unref(find_mutter_call(bus, session, "NotifyPointerButton", g_variant_new("(ib)", 0x110, FALSE)));
    while ((popup = find_widget(GTK_WIDGET(list), GTK_TYPE_POPOVER_MENU)) && gtk_widget_get_mapped(popup))
        g_main_context_iteration(NULL, TRUE);
    /* GTK consumes the outside click to dismiss the popup. The next click
     * transfers focus away from its row and must reach the transport. */
    gtk_test_widget_wait_for_draw(root);
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PAUSED);
    find_click_widget(bus, session, window, play);
    while (geezer_controller_state(controller) != GEEZER_PLAYER_PLAYING) g_main_context_iteration(NULL, TRUE);
    g_assert_false(gtk_widget_get_mapped(GTK_WIDGET(list)));
    g_assert_null(gtk_list_box_get_row_at_index(list, 0));
    g_assert_cmpstr(gtk_editable_get_text(GTK_EDITABLE(search)), ==, "tracks");
    geezer_controller_stop(controller);
    g_variant_unref(find_mutter_call(bus, session, "Stop", NULL));
}

static void test_suggestion_play(void) { run_private_mutter_fixture(check_suggestion_play); }

static void open_link_dialog(GtkWindow *window, const gchar *link)
{
    GtkWidget *header = find_named(GTK_WIDGET(window), "window-header");
    g_assert_true(has_menu_action(header, "app.open-link"));
    g_assert_true(gtk_widget_activate_action(header, "app.open-link", NULL));
    AdwAlertDialog *dialog = ADW_ALERT_DIALOG(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)));
    GtkEditable *entry = GTK_EDITABLE(adw_alert_dialog_get_extra_child(dialog));
    gtk_editable_set_text(entry, link);
    click_response(window, dialog, "open");
}

static void check_search_links(GeezerApplication *app, GtkWindow *window)
{
    GeezerController *controller = geezer_application_test_controller(app);
    connect_playback_account(controller);
    GtkWidget *search = find_named(GTK_WIDGET(window), "search-entry");
    GtkWidget *filters = find_named(GTK_WIDGET(window), "search-filters");
    CatalogueActions actions = {0};
    geezer_application_test_set_action_sink(app, catalogue_action, &actions);
    g_assert_true(gtk_widget_grab_focus(search));
    gtk_editable_set_text(GTK_EDITABLE(search), "music");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(find_named(filters, "search-filter-albums")), TRUE);
    const gchar *text[] = {"/track/123456", "https://deezer.com.example.org/album/12", "https://deezer.com/artist/0",
        "https://deezer.com/artist/77/top", "https://deezer.com/playlist/123456789012345678901234567890123",
        "http://deezer.com/track/123456", "https://link.deezer.com/s/fixture"};
    for (guint i = 0; i < G_N_ELEMENTS(text); ++i) {
        gtk_editable_set_text(GTK_EDITABLE(search), text[i]);
        g_assert_true(gtk_widget_get_visible(filters));
        g_assert_true(geezer_application_test_suggestion_pending(app));
        g_signal_emit_by_name(search, "activate");
        g_autofree gchar *route = geezer_search_build_route(text[i], GEEZER_SEARCH_ALBUM);
        assert_ordered_page_action(&actions, route, 0, 0, GEEZER_RELEASE_ORDER_RANK);
    }
    const struct { const gchar *url, *path; } links[] = {
        {"  " FIXTURE_LINK "\u00a0", "/track/123456"}, {ARTIST_LINK, "/artist/77"},
        {"https://deezer.com/album/51/", "/album/51"}, {"https://deezer.com/en/playlist/61#x", "/playlist/61"}
    };
    for (guint i = 0; i < G_N_ELEMENTS(links); ++i) {
        guint before = actions.calls;
        gtk_editable_set_text(GTK_EDITABLE(search), links[i].url);
        g_assert_cmpuint(actions.calls, ==, before);
        g_assert_false(geezer_application_test_suggestion_pending(app));
        g_assert_false(gtk_widget_get_visible(filters));
        g_signal_emit_by_name(search, "activate");
        assert_ordered_page_action(&actions, links[i].path, 0, 0, GEEZER_RELEASE_ORDER_RANK);
    }
    gtk_editable_set_text(GTK_EDITABLE(search), "music");
    g_assert_true(gtk_widget_get_visible(filters));
    g_signal_emit_by_name(search, "activate");
    assert_ordered_page_action(&actions, "/search/album?q=music", 0, 0, GEEZER_RELEASE_ORDER_RANK);
    geezer_application_test_set_action_sink(app, NULL, NULL);
    g_free(actions.name);
    g_variant_unref(actions.target);
    gtk_editable_set_text(GTK_EDITABLE(search), FIXTURE_LINK);
    g_signal_emit_by_name(search, "activate");
    while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/track/123456");
    g_assert_cmpuint(geezer_controller_listing(controller)->length, ==, 1);
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 0);
}

static void test_search_links(void) { run_display_fixture(check_search_links); }

static void check_link_title(GeezerApplication *app, GtkWindow *window)
{
    GeezerController *controller = geezer_application_test_controller(app);
    connect_playback_account(controller);
    connect_source_audio(geezer_controller_player(controller), "source-audio");
    open_link_dialog(window, FIXTURE_LINK);
    while (geezer_controller_position(controller) <= 0) g_main_context_iteration(NULL, TRUE);
    geezer_controller_pause(controller);
    GtkWidget *title = player_title_button(window);
    g_assert_true(gtk_widget_grab_focus(title));
    g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(find_css_class(title, "player-title"))), ==, "Fixture song");
    assert_queue_open(app, window, FALSE);
    guint64 revision = geezer_controller_queue_revision(controller);
    GtkEditable *filter = GTK_EDITABLE(find_named(GTK_WIDGET(window), "queue-find-entry"));
    for (guint i = 0; i < 2; ++i) {
        if (i) {
            g_signal_emit_by_name(find_named(GTK_WIDGET(window), "queue-find-button"), "clicked");
            gtk_editable_set_text(filter, "unmatched");
        }
        g_signal_emit_by_name(title, "clicked");
        assert_queue_open(app, window, TRUE);
        g_assert_cmpstr(gtk_editable_get_text(filter), ==, "");
        g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
        g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PAUSED);
    }
    CatalogueActions actions = {0};
    geezer_application_test_set_action_sink(app, catalogue_action, &actions);
    open_link_dialog(window, ARTIST_LINK);
    assert_ordered_page_action(&actions, "/artist/77", 0, 0, GEEZER_RELEASE_ORDER_RANK);
    g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PAUSED);
    geezer_application_test_set_action_sink(app, NULL, NULL);
    g_free(actions.name);
    g_variant_unref(actions.target);
    geezer_controller_stop(controller);
}

static void test_link_title(void)
{ run_display_fixture(check_link_title); }

enum { SOURCE_TRACKS = 32, SOURCE_PREFIX = SOURCE_TRACKS - 1 };
enum { SOURCE_FULL, SOURCE_EDITED, SOURCE_PAGED, SOURCE_FAIL_MORE, SOURCE_SHORT, SOURCE_REMOVED, SOURCE_LONG };
typedef struct { gint mode, continuations, snapshots, omit_format; gboolean favourites; } SourceFixture;

/* Both sources contain the same tracks, including the same ID at the last
 * two positions. Only the current occurrence in its source may light up. */
static int source_transport(void *data, const char *url, const char *json, const char *cookie,
                            unsigned char **out, size_t *length, char *error, size_t error_size)
{
    (void)cookie;
    SourceFixture *fixture = data;
    gint mode = g_atomic_int_get(&fixture->mode);
    gboolean paged = mode == SOURCE_PAGED || mode == SOURCE_FAIL_MORE || mode == SOURCE_SHORT || mode == SOURCE_LONG;
    guint prefix = mode == SOURCE_LONG ? 50 : mode == SOURCE_SHORT ? 1 : SOURCE_PREFIX;
    gboolean top = strstr(url, "method=artist.getTopTrack&") != NULL;
    guint total = top ? 100 : mode == SOURCE_LONG ? 317 : SOURCE_TRACKS;
    const gchar *reply = empty_library_reply(url);
    g_autofree gchar *page = NULL;
    gboolean playlist = FALSE;
    guint first = 0, end = total;
    if (strstr(url, "method=playlist.getSongs&")) {
        g_assert_null(strstr(json, "Track 316"));
        cJSON *body = geezer_json_parse(json);
        const gchar *id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(body, "playlist_id"));
        playlist = !g_strcmp0(id, "12") || (fixture->favourites && !g_strcmp0(id, "55"));
        if (playlist && paged) {
            const cJSON *start = cJSON_GetObjectItemCaseSensitive(body, "start");
            g_assert_true(cJSON_IsNumber(start));
            first = (guint)start->valueint;
            if (mode == SOURCE_LONG) end = MIN(total, first + 50);
            else if (!first) end = prefix;
        }
        cJSON_Delete(body);
    }
    if (first) {
        if (mode == SOURCE_LONG) g_assert_cmpuint(first, ==, 50 * (1 + g_atomic_int_get(&fixture->continuations)));
        else g_assert_cmpuint(first, ==, prefix);
        /* A retry would succeed, making an unintended second request observable. */
        if (g_atomic_int_add(&fixture->continuations, 1) == 0 && mode == SOURCE_FAIL_MORE) {
            g_strlcpy(error, "Fixture playlist continuation failed", error_size);
            return -1;
        }
    }
    if (strstr(url, "method=favorite_song.remove&")) {
        g_atomic_int_set(&fixture->mode, SOURCE_REMOVED);
        reply = "{\"error\":[],\"results\":true}";
    } else if (playlist || top || strstr(url, "method=song.getListByAlbum&")) {
        if (!playlist) g_atomic_int_inc(&fixture->snapshots);
        if (playlist && mode == SOURCE_REMOVED) first = 1;
        gboolean edited = playlist && mode == SOURCE_EDITED;
        GString *rows = g_string_new("{\"results\":{\"data\":[");
        for (guint i = first; i < end; ++i) {
            /* After the edit the final ID and position still match, but its
             * earlier twin is gone: the occurrence can no longer be verified. */
            gboolean duplicate = i == total - 1 || (!edited && i == total - 2);
            g_string_append_printf(rows, "%s{\"SNG_ID\":%u,\"SNG_TITLE\":\"Track %u\",\"ART_NAME\":\"Fixture\"",
                i != first ? "," : "", duplicate ? 123456 : 100 + i, i);
            if (top && i + 1 == total) g_string_append(rows, ",\"ORIGINAL_RELEASE_DATE\":\"2025-01-01\"");
            if (!playlist && !top && mode == SOURCE_LONG) {
                g_string_append_printf(rows, ",\"DISK_NUMBER\":%u,\"TRACK_NUMBER\":%u", i / 50 + 1, i % 50 + 1);
                if (i + 1 == total) g_string_append(rows, ",\"ARTISTS\":[{\"ART_ID\":88,\"ART_NAME\":\"Élodie\","
                    "\"ROLE_ID\":5,\"ARTISTS_SONGS_ORDER\":1}]");
            }
            g_string_append_c(rows, '}');
        }
        g_string_append_printf(rows, "],\"total\":%u}}", total - (mode == SOURCE_REMOVED));
        reply = page = g_string_free(rows, FALSE);
    } else if (strstr(url, "method=search.music&")) {
        g_assert_nonnull(strstr(json, "\"query\":\"resize\""));
        reply = strstr(json, "\"output\":\"TRACK\"") ?
            "{\"results\":{\"total\":1,\"data\":[" FIXTURE_SONG_JSON "]}}" : "{\"results\":{\"total\":0,\"data\":[]}}";
    } else if (!strcmp(url, "https://api.deezer.com/album/88"))
        reply = "{\"id\":88,\"title\":\"Fixture album\"}";
    else if (strstr(url, "method=album.getData&")) reply = "{\"results\":{\"ALB_ID\":88}}";
    else if (strstr(url, "method=deezer.pagePlaylist&"))
        reply = paged ? "{\"results\":{}}" : "{\"results\":{\"DATA\":{\"PLAYLIST_ID\":12,\"TITLE\":\"Fixture playlist\"}}}";
    else if (!strcmp(url, "https://media.deezer.com/v1/get_url") && !g_atomic_int_get(&fixture->omit_format))
        reply = "{\"data\":[{\"media\":[{\"format\":\"MP3_320\",\"sources\":[{\"url\":\"https://media.example.test/fixture\"}]}]}]}";
    else if (strstr(url, "method=song.getListData&"))
        reply = "{\"results\":{\"data\":[{\"SNG_ID\":123456,\"SNG_TITLE\":\"Playing duplicate\","
                "\"ART_NAME\":\"Fixture\",\"TRACK_TOKEN\":\"synthetic\"}]}}";
    else if (strstr(url, "method=deezer.getUserData&"))
        reply = "{\"results\":{\"checkForm\":\"fixture\",\"USER\":{\"USER_ID\":\"42\",\"LOVEDTRACKS_ID\":\"55\","
                "\"OPTIONS\":{\"license_token\":\"fixture\"}}}}";
    if (!reply) reply = playback_reply(url, json);
    g_assert_nonnull(reply);
    *length = strlen(reply);
    *out = (unsigned char *)(page ? g_steal_pointer(&page) : g_strdup(reply));
    return 0;
}

static SourceFixture *start_paged_source(GeezerController *controller, gboolean favourites, gint mode)
{
    SourceFixture *fixture = g_new0(SourceFixture, 1);
    fixture->favourites = favourites;
    g_object_set_data_full(G_OBJECT(controller), "source-fixture", fixture, g_free);
    geezer_controller_test_set_transport(controller, source_transport, fixture);
    connect_playlist_account(controller);
    g_atomic_int_set(&fixture->mode, mode);
    /* History restoration would fill its 50-track budget across both short pages. */
    geezer_controller_browse(controller, favourites ? "/loved" : "/playlist/12", FALSE);
    while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
    return fixture;
}

static void check_append_menus(GeezerApplication *app, GtkWindow *window)
{
    GeezerController *controller = geezer_application_test_controller(app);
    SourceFixture *fixture = start_paged_source(controller, FALSE, SOURCE_LONG);
    GtkWidget *root = GTK_WIDGET(window);
    GtkWidget *search = find_named(root, "search-entry");
    GtkListBox *list = GTK_LIST_BOX(find_named(root, "search-suggestion-list"));
    g_assert_true(gtk_widget_grab_focus(search));
    gtk_editable_set_text(GTK_EDITABLE(search), "resize");
    while (!gtk_list_box_get_row_at_index(list, 0)) g_main_context_iteration(NULL, TRUE);
    GtkWidget *row = GTK_WIDGET(gtk_list_box_get_row_at_index(list, 0));
    GtkMenuButton *button = GTK_MENU_BUTTON(find_widget(row, GTK_TYPE_MENU_BUTTON));
    for (guint i = 0; i < 2; ++i) {
        if (i) button = GTK_MENU_BUTTON(find_named(root, "detail-menu"));
        g_test_message("Append with the %s menu open", i ? "detail" : "suggestion");
        gtk_menu_button_popup(button);
        g_autoptr(GtkPopover) popup = g_object_ref(gtk_menu_button_get_popover(button));
        while (!gtk_widget_get_mapped(GTK_WIDGET(popup))) g_main_context_iteration(NULL, TRUE);
        geezer_controller_browse(controller, "/playlist/12", TRUE);
        while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
        gtk_test_widget_wait_for_draw(root);
        g_assert_cmpint(g_atomic_int_get(&fixture->continuations), ==, (gint)i + 1);
        g_assert_true(gtk_widget_get_mapped(GTK_WIDGET(popup)));
        if (!i) {
            g_assert_true(gtk_widget_get_mapped(GTK_WIDGET(list)));
            g_assert_true(row == GTK_WIDGET(gtk_list_box_get_row_at_index(list, 0)));
        }
        gtk_menu_button_popdown(button);
        while (gtk_widget_get_mapped(GTK_WIDGET(popup))) g_main_context_iteration(NULL, TRUE);
    }
}

static void test_append_menus(void) { run_display_fixture(check_append_menus); }

static void check_scroll_pages(GeezerApplication *app, GtkWindow *window)
{
    GeezerController *controller = geezer_application_test_controller(app);
    SourceFixture *fixture = start_paged_source(controller, FALSE, SOURCE_FAIL_MORE);
    const GeezerListing *listing = geezer_controller_listing(controller);
    GtkWidget *more = find_named(GTK_WIDGET(window), "browser-more");
    GtkAdjustment *adj = browser_scroll_range(window, "browser-list");
    double page = gtk_adjustment_get_page_size(adj), end = gtk_adjustment_get_upper(adj) - page;
    g_assert_cmpfloat(end, >, page);
    gtk_adjustment_set_value(adj, end - page);
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_assert_false(geezer_controller_browsing(controller));
    g_assert_cmpint(g_atomic_int_get(&fixture->continuations), ==, 0);
    g_assert_false(gtk_widget_get_visible(more));
    gtk_adjustment_set_value(adj, end - page / 4);
    gint64 deadline = g_get_monotonic_time() + 2 * G_TIME_SPAN_SECOND;
    while (!gtk_widget_get_mapped(more) && g_get_monotonic_time() < deadline)
        gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_assert_true(gtk_widget_get_mapped(more));
    g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(more)), ==, "Retry");
    gtk_adjustment_set_value(adj, gtk_adjustment_get_upper(adj));
    gtk_window_set_default_size(window, 820, 680);
    browser_scroll_range(window, "browser-list");
    g_assert_false(geezer_controller_browsing(controller));
    g_assert_cmpint(g_atomic_int_get(&fixture->continuations), ==, 1);
    g_assert_cmpuint(listing->length, ==, SOURCE_PREFIX);
    g_signal_emit_by_name(more, "clicked");
    wait_find_rows(window, SOURCE_TRACKS);
    g_assert_cmpint(g_atomic_int_get(&fixture->continuations), ==, 2);
    g_assert_false(gtk_widget_get_visible(more));
    g_assert_false(listing->has_more);
}

static void check_scroll_short(GeezerApplication *app, GtkWindow *window)
{
    GeezerController *controller = geezer_application_test_controller(app);
    SourceFixture *fixture = start_paged_source(controller, FALSE, SOURCE_SHORT);
    wait_find_rows(window, SOURCE_TRACKS);
    g_assert_cmpint(g_atomic_int_get(&fixture->continuations), ==, 1);
    g_assert_false(geezer_controller_listing(controller)->has_more);
}

static void check_scroll_edited(GeezerApplication *app, GtkWindow *window)
{
    GeezerController *controller = geezer_application_test_controller(app);
    SourceFixture *fixture = start_paged_source(controller, TRUE, SOURCE_PAGED);
    const GeezerListing *listing = geezer_controller_listing(controller);
    g_assert_true(geezer_controller_set_favourite(controller, "/track/100", FALSE));
    while (geezer_controller_favourite_pending(controller, "/track/100")) g_main_context_iteration(NULL, TRUE);
    GtkAdjustment *adj = browser_scroll_range(window, "browser-list");
    gtk_adjustment_set_value(adj, gtk_adjustment_get_upper(adj));
    browser_scroll_range(window, "browser-list");
    g_assert_false(geezer_controller_browsing(controller));
    g_assert_cmpint(g_atomic_int_get(&fixture->continuations), ==, 0);
    g_assert_cmpstr(listing->entries[0].path, ==, "/track/100");
    GtkWidget *more = find_named(GTK_WIDGET(window), "browser-more");
    g_assert_true(gtk_widget_get_mapped(more));
    g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(more)), ==, "Refresh");
    GtkEditable *find = open_local_find(window);
    set_local_find(window, find, "Track 30", 1);
    g_assert_false(gtk_widget_get_visible(find_named(GTK_WIDGET(window), "local-find-action")));
    g_assert_true(gtk_widget_get_mapped(more));
    g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(more)), ==, "Refresh");
    g_signal_emit_by_name(more, "clicked");
    while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpstr(listing->entries[0].path, ==, "/track/101");
    g_assert_false(gtk_widget_get_visible(more));
}

static void check_scroll_departure(GeezerApplication *app, GtkWindow *window)
{
    GeezerController *controller = geezer_application_test_controller(app);
    SourceFixture *fixture = start_paged_source(controller, FALSE, SOURCE_PAGED);
    /* Leave the page after the adjustment changes but before after-paint. */
    for (guint i = 0; i < 3; ++i) {
        GtkAdjustment *adj = browser_scroll_range(window, "browser-list");
        gtk_adjustment_set_value(adj, gtk_adjustment_get_upper(adj));
        g_assert_false(geezer_controller_browsing(controller));
        if (!i) {
            geezer_application_test_navigate(app, "/album/88");
            while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
            g_assert_cmpstr(geezer_controller_path(controller), ==, "/album/88");
        } else if (i == 1) {
            GeezerConfig disconnected = {0};
            geezer_controller_set_account(controller, &disconnected);
            gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
            connect_playlist_account(controller);
        } else {
            g_application_hold(G_APPLICATION(app));
            gtk_window_close(window);
            g_assert_null(gtk_application_get_windows(GTK_APPLICATION(app)));
            g_application_release(G_APPLICATION(app));
            break;
        }
        geezer_controller_browse(controller, "/playlist/12", FALSE);
        while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
        g_assert_cmpuint(geezer_controller_listing(controller)->length, ==, SOURCE_PREFIX);
    }
    g_assert_cmpint(g_atomic_int_get(&fixture->continuations), ==, 0);
}

static void test_scroll_departure(void) { run_display_fixture(check_scroll_departure); }
static void test_scroll_pages(void) { run_display_fixture(check_scroll_pages); }
static void test_scroll_short(void) { run_display_fixture(check_scroll_short); }
static void test_scroll_edited(void) { run_display_fixture(check_scroll_edited); }

static void check_find_track_pages(GeezerApplication *app, GtkWindow *window, gboolean favourites)
{
    GeezerController *controller = geezer_application_test_controller(app);
    /* Membership cannot identify the second occurrence of the last song. */
    SourceFixture *fixture = start_paged_source(controller, favourites, SOURCE_PAGED);
    const gchar *path = favourites ? "/loved" : "/playlist/12";
    const GeezerListing *listing = geezer_controller_listing(controller);
    g_assert_cmpuint(listing->length, ==, SOURCE_PREFIX);
    g_assert_true(listing->has_more);
    /* Find progress must not overwrite the independent missing-header notice. */
    g_autofree gchar *notice = g_strdup(listing->notice);
    if (!favourites) g_assert_nonnull(notice);
    GtkEditable *entry = open_local_find(window);
    g_autofree gchar *last = g_strdup_printf("Track %u", SOURCE_PREFIX);
    set_local_find(window, entry, last, 0);
    GtkLabel *progress = GTK_LABEL(find_named(GTK_WIDGET(window), "local-find-count"));
    g_assert_nonnull(strstr(gtk_label_get_text(progress), "loading tracks"));
    assert_local_find_count(window, 0, SOURCE_PREFIX);
    if (!favourites) {
        GtkWidget *page_notice = find_named(GTK_WIDGET(window), "page-notice");
        g_assert_true(gtk_widget_get_mapped(page_notice));
        g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(page_notice)), ==, notice);
    }
    GtkWidget *more = find_named(GTK_WIDGET(window), "browser-more");
    g_assert_false(gtk_widget_get_visible(more));
    g_assert_false(geezer_controller_browsing(controller));
    g_assert_cmpint(g_atomic_int_get(&fixture->continuations), ==, 0);
    wait_find_rows(window, 1);
    g_assert_cmpint(g_atomic_int_get(&fixture->continuations), ==, 1);
    listing = geezer_controller_listing(controller);
    g_assert_cmpuint(listing->length, ==, SOURCE_TRACKS);
    g_assert_false(listing->has_more);
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_assert_false(gtk_widget_get_mapped(more));
    g_assert_cmpstr(gtk_editable_get_text(entry), ==, last);
    assert_local_find_count(window, 1, SOURCE_TRACKS);
    GListModel *model = G_LIST_MODEL(assert_browser_models(window, "list"));
    g_assert_cmpuint(g_list_model_get_n_items(model), ==, 1);
    g_autoptr(GObject) row = g_list_model_get_item(model, 0);
    assert_row_snapshot(row, path, last, SOURCE_PREFIX, 1);
    g_signal_emit_by_name(entry, "stop-search");
    wait_find_rows(window, SOURCE_PREFIX);
    entry = open_local_find(window);
    set_local_find(window, entry, last, 1);
    assert_local_find_count(window, 1, SOURCE_TRACKS);
    g_signal_emit_by_name(entry, "stop-search");
    GtkAdjustment *adj = browser_scroll_range(window, "browser-list");
    gtk_adjustment_set_value(adj, gtk_adjustment_get_upper(adj));
    wait_find_rows(window, SOURCE_TRACKS);
    g_assert_cmpint(g_atomic_int_get(&fixture->continuations), ==, 1);
}

static void check_find_snapshot(GeezerApplication *app, GtkWindow *window, gboolean top)
{
    GeezerController *controller = geezer_application_test_controller(app);
    SourceFixture *fixture = start_paged_source(controller, FALSE, SOURCE_LONG);
    const gchar *path = top ? "/artist/77/top" : "/album/88";
    guint total = top ? 100 : 317;
    g_autofree gchar *last = g_strdup_printf("Track %u", total - 1);
    geezer_application_test_navigate(app, path);
    while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
    wait_find_rows(window, 50);
    GtkSingleSelection *selection = GTK_SINGLE_SELECTION(assert_browser_models(window, "list"));
    GtkFilterListModel *filter = GTK_FILTER_LIST_MODEL(gtk_single_selection_get_model(selection));
    GListModel *rows = gtk_filter_list_model_get_model(filter);
    g_assert_cmpuint(g_list_model_get_n_items(rows), ==, 50);
    GtkEditable *find = open_local_find(window);
    gtk_editable_set_text(find, last);
    /* No debounce, worker or main-context round trip for a retained result. */
    g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(selection)), ==, 1);
    assert_local_find_count(window, 1, total);
    g_assert_cmpuint(g_list_model_get_n_items(rows), <=, 2);
    g_autoptr(GObject) row = g_list_model_get_item(G_LIST_MODEL(selection), 0);
    assert_row_snapshot(row, path, last, total - 1, 1);
    if (!top) {
        set_local_find(window, find, "élo", 1);
        GtkWidget *list = find_named(GTK_WIDGET(window), "browser-list");
        g_assert_nonnull(find_disk_heading(list, "Disk 7"));
        g_assert_null(find_disk_heading(list, "Disk 1"));
        assert_album_number(find_track_row(list, last), 17);
    }
    g_assert_false(gtk_widget_get_visible(find_named(GTK_WIDGET(window), "browser-more")));
    g_assert_false(gtk_widget_get_visible(find_named(GTK_WIDGET(window), "local-find-action")));
    set_local_find(window, find, "Fixture", 50);
    assert_local_find_count(window, total, total);
    g_assert_cmpuint(g_list_model_get_n_items(rows), <=, 51);
    GtkAdjustment *adj = browser_scroll_range(window, "browser-list");
    gtk_adjustment_set_value(adj, gtk_adjustment_get_upper(adj));
    wait_find_rows(window, 100);
    g_assert_cmpint(g_atomic_int_get(&fixture->snapshots), ==, 1);
    g_signal_emit_by_name(find, "stop-search");
    wait_find_rows(window, 50);
    GtkDropDown *sort = GTK_DROP_DOWN(find_named(GTK_WIDGET(window), "catalogue-sort"));
    g_assert_cmpint(gtk_widget_get_visible(GTK_WIDGET(sort)), ==, top);
    g_assert_false(gtk_widget_get_visible(find_named(GTK_WIDGET(window), "catalogue-sort-scope")));
    if (top) {
        assert_result_sort(window, "Popularity", TRUE);
        choose_sort(sort, "Release date");
        g_autoptr(GObject) first = g_list_model_get_item(G_LIST_MODEL(selection), 0);
        assert_row_snapshot(first, path, last, total - 1, 1);
        find = open_local_find(window);
        set_local_find(window, find, "Track 99", 1);
        gtk_single_selection_set_selected(selection, 0);
        g_signal_emit_by_name(find, "stop-search");
        wait_find_rows(window, 50);
        g_assert_cmpuint(gtk_single_selection_get_selected(selection), ==, 0);
        choose_sort(sort, "Popularity");
        g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(selection)), ==, 51);
        g_assert_cmpuint(gtk_single_selection_get_selected(selection), ==, 50);
        g_assert_true(gtk_single_selection_get_selected_item(selection) == first);
        choose_sort(sort, "Release date");
        wait_find_rows(window, 50);
        g_assert_cmpuint(gtk_single_selection_get_selected(selection), ==, 0);
    }
    adj = browser_scroll_range(window, "browser-list");
    gtk_adjustment_set_value(adj, gtk_adjustment_get_upper(adj));
    wait_find_rows(window, 100);
    g_assert_cmpint(g_atomic_int_get(&fixture->snapshots), ==, 1);
    GeezerPageState *state = geezer_application_test_page_state(app);
    g_assert_cmpuint(state->loaded_count, ==, 100);
    geezer_page_state_free(state);
    geezer_application_test_navigate(app, "/playlist/12");
    while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
    g_action_group_activate_action(G_ACTION_GROUP(app), "back", NULL);
    while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
    wait_find_rows(window, 100);
    g_assert_cmpstr(geezer_controller_path(controller), ==, path);
    g_assert_cmpint(g_atomic_int_get(&fixture->snapshots), ==, 2);
    if (top) {
        g_assert_cmpuint(gtk_single_selection_get_selected(selection), ==, 0);
        g_autoptr(GObject) first = g_list_model_get_item(G_LIST_MODEL(selection), 0);
        assert_row_snapshot(first, path, last, total - 1, 1);
    } else {
        find = open_local_find(window);
        set_local_find(window, find, "élo", 1);
        gtk_single_selection_set_selected(selection, 0);
        g_signal_emit_by_name(find, "stop-search");
        g_assert_cmpuint(g_list_model_get_n_items(rows), ==, 101);
        g_assert_cmpuint(gtk_single_selection_get_selected(selection), ==, 100);
        GObject *picked = gtk_single_selection_get_selected_item(selection);
        assert_row_snapshot(picked, path, last, total - 1, 1);
        g_assert_cmpuint(geezer_application_test_row_track_number(picked), ==, 17);
    }
    g_assert_cmpint(g_atomic_int_get(&fixture->snapshots), ==, 2);
}

static void check_find_album_snapshot(GeezerApplication *app, GtkWindow *window) { check_find_snapshot(app, window, FALSE); }
static void check_find_top_snapshot(GeezerApplication *app, GtkWindow *window) { check_find_snapshot(app, window, TRUE); }
static void test_find_album_snapshot(void) { run_display_fixture(check_find_album_snapshot); }
static void test_find_top_snapshot(void) { run_display_fixture(check_find_top_snapshot); }

static void check_playlist_refresh_at_limit(GeezerApplication *app, GtkWindow *window)
{
    g_autofree GeezerEntry *entries = g_new0(GeezerEntry, GEEZER_BROWSE_LIMIT);
    for (guint i = 0; i < GEEZER_BROWSE_LIMIT; ++i)
        entries[i] = (GeezerEntry){.kind=GEEZER_ENTITY_TRACK, .path="/track/1", .title="Repeated track"};
    GeezerListing listing = {.kind=GEEZER_ENTITY_PLAYLIST, .entries=entries, .length=GEEZER_BROWSE_LIMIT,
        .playable=TRUE, .local_snapshot=TRUE, .has_more=TRUE, .play_path="/playlist/12"};
    GtkWidget *more = find_named(GTK_WIDGET(window), "browser-more");
    geezer_application_test_display_listing(app, &listing, "/playlist/12");
    g_assert_false(gtk_widget_get_visible(more));
    listing.edited = TRUE;
    geezer_application_test_append_listing(app, &listing, "/playlist/12");
    g_assert_true(gtk_widget_get_visible(more));
    g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(more)), ==, "Refresh");
    GtkEditable *find = open_local_find(window);
    gtk_editable_set_text(find, "absent");
    g_assert_true(gtk_widget_get_visible(more));
    g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(more)), ==, "Refresh");
    g_signal_emit_by_name(find, "stop-search");
    geezer_application_test_display_listing(app, NULL, NULL);
}

static void test_playlist_refresh_at_limit(void) { run_display_fixture(check_playlist_refresh_at_limit); }

static void check_find_long_playlist(GeezerApplication *app, GtkWindow *window)
{
    GeezerController *controller = geezer_application_test_controller(app);
    SourceFixture *fixture = start_paged_source(controller, FALSE, SOURCE_LONG);
    geezer_application_test_reset_navigation(app); /* The fixture browses directly through the controller. */
    GtkEditable *find = open_local_find(window);
    GActionGroup *group = G_ACTION_GROUP(app);
    g_action_group_activate_action(group, "select-none", NULL);
    g_assert_true(gtk_selection_model_select_item(assert_browser_models(window, "list"), 2, FALSE));
    gtk_editable_set_text(find, "Track 316");
    assert_local_find_count(window, 0, 50);
    wait_find_rows(window, 1);
    assert_local_find_count(window, 1, 317);
    g_assert_cmpint(g_atomic_int_get(&fixture->continuations), ==, 6);
    GtkSelectionModel *model = assert_browser_models(window, "list");
    GtkFilterListModel *filter = GTK_FILTER_LIST_MODEL(gtk_multi_selection_get_model(GTK_MULTI_SELECTION(model)));
    GListModel *rows = gtk_filter_list_model_get_model(filter);
    /* The match, the hidden selection and at most one restoration anchor. */
    g_assert_cmpuint(g_list_model_get_n_items(rows), <=, 3);
    g_autoptr(GObject) row = g_list_model_get_item(G_LIST_MODEL(model), 0);
    assert_row_snapshot(row, "/playlist/12", "Track 316", 316, 1);
    g_assert_true(gtk_selection_model_select_item(model, 0, FALSE));
    set_local_find(window, find, "Fixture", 50);
    assert_local_find_count(window, 317, 317);
    g_assert_cmpuint(g_list_model_get_n_items(rows), <=, 52);
    g_signal_emit_by_name(find, "stop-search");
    wait_find_rows(window, 51);
    assert_selected_rows(model, (const guint[]){2, 50}, 2);
    g_assert_cmpuint(g_list_model_get_n_items(rows), ==, 51);
    GeezerPageState *state = geezer_application_test_page_state(app);
    g_assert_cmpuint(state->loaded_count, ==, 50);
    geezer_page_state_free(state);
    for (guint n = 100; n <= 350; n += 50) {
        GtkAdjustment *adj = browser_scroll_range(window, "browser-list");
        gtk_adjustment_set_value(adj, gtk_adjustment_get_upper(adj));
        guint end = MIN(n, 316u);
        wait_find_rows(window, end + 1);
        assert_selected_rows(model, (const guint[]){2, end}, 2);
        g_autoptr(GObject) picked = g_list_model_get_item(G_LIST_MODEL(model), end);
        g_assert_true(picked == row);
        assert_row_snapshot(picked, "/playlist/12", "Track 316", 316, 1);
    }
    g_assert_cmpint(g_atomic_int_get(&fixture->continuations), ==, 6);
}

static void check_find_track_retry(GeezerApplication *app, GtkWindow *window)
{
    GeezerController *controller = geezer_application_test_controller(app);
    SourceFixture *fixture = start_paged_source(controller, TRUE, SOURCE_FAIL_MORE);
    GtkEditable *find = open_local_find(window);
    gtk_editable_set_text(find, "Track 30");
    GtkWidget *action = find_named(GTK_WIDGET(window), "local-find-action");
    GtkLabel *progress = GTK_LABEL(find_named(GTK_WIDGET(window), "local-find-count"));
    g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(action)), ==, "Stop");
    g_assert_nonnull(strstr(gtk_label_get_text(progress), "loading tracks"));
    g_signal_emit_by_name(action, "clicked");
    set_local_find(window, find, "Track 29", 1);
    assert_local_find_count(window, 1, SOURCE_PREFIX);
    g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(action)), ==, "Resume");
    g_assert_nonnull(strstr(gtk_label_get_text(progress), "search stopped"));
    g_assert_cmpint(g_atomic_int_get(&fixture->continuations), ==, 0);
    g_signal_emit_by_name(action, "clicked");
    while (geezer_controller_finding_page(controller)) g_main_context_iteration(NULL, TRUE);
    g_assert_true(geezer_controller_listing(controller)->more_failed);
    assert_local_find_count(window, 1, SOURCE_PREFIX);
    g_assert_false(gtk_widget_get_visible(find_named(GTK_WIDGET(window), "browser-more")));
    gtk_editable_set_text(find, "Track 31");
    g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(action)), ==, "Retry");
    g_assert_nonnull(strstr(gtk_label_get_text(progress), "could not load tracks"));
    g_assert_cmpint(g_atomic_int_get(&fixture->continuations), ==, 1);
    g_signal_emit_by_name(action, "clicked");
    wait_find_rows(window, 1);
    assert_local_find_count(window, 1, SOURCE_TRACKS);
    g_assert_null(strstr(gtk_label_get_text(progress), " · "));
    g_assert_cmpint(g_atomic_int_get(&fixture->continuations), ==, 2);
    g_assert_false(gtk_widget_get_visible(action));
}

static void test_find_long_playlist(void) { run_display_fixture(check_find_long_playlist); }
static void test_find_track_retry(void) { run_display_fixture(check_find_track_retry); }
static void check_local_find_continuation(GeezerApplication *app, GtkWindow *window) { check_find_track_pages(app, window, FALSE); }
static void check_find_favourites(GeezerApplication *app, GtkWindow *window) { check_find_track_pages(app, window, TRUE); }
static void test_local_find_continuation(void) { run_display_fixture(check_local_find_continuation); }
static void test_find_favourites(void) { run_display_fixture(check_find_favourites); }

static void source_audio_free(gpointer data)
{
    SourceAudio *audio = data;
    atomic_store(&audio->peer.stop, true);
    shutdown(audio->peer.socket, SHUT_RDWR);
    if (audio->thread) g_thread_join(audio->thread);
    close(audio->fd); close(audio->peer.socket);
    g_free(audio->peer.data); g_free(audio);
}

static SourceAudio *prepare_source_audio(GeezerPlayer *player, const gchar *peer_key, guint rate)
{
    /* Give each load its own socket. Retain both peers through engine teardown:
     * the old stream can still be unwinding after Previous selects the new one. */
    SourceAudio *audio = g_new0(SourceAudio, 1);
    int sockets[2];
    g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets), ==, 0);
    audio->fd = sockets[0]; audio->peer.socket = sockets[1];
    audio->peer.data = make_audio_at(&audio->peer.length, rate);
    audio_encrypt(audio->peer.data, audio->peer.length);
    atomic_init(&audio->peer.stop, false);
    atomic_init(&audio->peer.requests, 0);
    geezer_player_test_connect_fd(player, audio->fd);
    g_object_set_data_full(G_OBJECT(player), peer_key, audio, source_audio_free);
    return audio;
}

static void assert_source_marker(GtkWidget *list, guint position, const gchar *icon)
{
    g_autofree gchar *name = g_strdup_printf("Track %u", position);
    GtkWidget *row = find_track_row(list, name);
    g_assert_nonnull(row);
    GtkWidget *marker = find_named(row, "browse-playback-marker");
    g_assert_true(GTK_IS_IMAGE(marker));
    g_assert_cmpint(gtk_widget_get_visible(marker), ==, icon != NULL);
    if (icon) {
        g_assert_true(gtk_widget_get_mapped(marker));
        g_assert_cmpstr(gtk_image_get_icon_name(GTK_IMAGE(marker)), ==, icon);
    }
}

static gboolean source_row_in_view(GtkWidget *list)
{
    g_autofree gchar *name = g_strdup_printf("Track %u", SOURCE_TRACKS - 1);
    GtkWidget *row = find_track_row(list, name);
    GtkWidget *scroll = gtk_widget_get_ancestor(list, GTK_TYPE_SCROLLED_WINDOW);
    graphene_rect_t bounds;
    if (!row || !gtk_widget_get_mapped(row) || !gtk_widget_compute_bounds(row, scroll, &bounds) ||
        bounds.size.height <= 0) return FALSE;
    gfloat middle = bounds.origin.y + bounds.size.height / 2;
    return middle >= 0 && middle < gtk_widget_get_height(scroll);
}

/* Set up a viewport, independently of the title action under test. A page
 * transition may still be applying its own saved adjustment after binding. */
static void scroll_source_fixture(GtkWidget *list, gboolean end)
{
    GtkAdjustment *scroll = gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(list));
    do {
        gtk_adjustment_set_value(scroll, end ? gtk_adjustment_get_upper(scroll) : gtk_adjustment_get_lower(scroll));
        gtk_test_widget_wait_for_draw(list);
    } while (source_row_in_view(list) != end);
}

static SourceFixture *start_remote_title(GeezerApplication *app, GtkWindow *window, const gchar *source)
{
    GeezerController *controller = geezer_application_test_controller(app);
    SourceFixture *fixture = g_new0(SourceFixture, 1);
    fixture->favourites = g_str_equal(source, "/loved");
    g_object_set_data_full(G_OBJECT(controller), "source-fixture", fixture, g_free);
    geezer_controller_test_set_transport(controller, source_transport, fixture);
    connect_playlist_account(controller);
    GeezerPlayer *player = geezer_controller_player(controller);
    connect_source_audio(player, "source-audio");
    geezer_application_test_navigate(app, source);
    while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
    GtkWidget *list = find_named(GTK_WIDGET(window), "browser-list");
    GtkSelectionModel *selection = assert_browser_models(window, "list");
    g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(selection)), ==, SOURCE_TRACKS);
    g_signal_emit_by_name(list, "activate", (guint)(SOURCE_TRACKS - 1));
    while (geezer_controller_position(controller) <= 0) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpuint(geezer_controller_current(controller)->source_occurrence, ==, 1);
    return fixture;
}

static void check_local_find_reveal(GeezerApplication *app, GtkWindow *window)
{
    start_remote_title(app, window, "/album/88"); /* Playing the second occurrence of the final ID. */
    GeezerController *controller = geezer_application_test_controller(app);
    geezer_controller_pause(controller);
    guint64 serial = geezer_controller_current(controller)->serial;
    guint64 revision = geezer_controller_queue_revision(controller);
    GtkWidget *list = find_named(GTK_WIDGET(window), "browser-list");
    GtkEditable *entry = open_local_find(window);
    scroll_source_fixture(list, TRUE);
    GtkAdjustment *scroll = gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(list));
    gdouble anchor = gtk_adjustment_get_value(scroll);
    set_local_find(window, entry, "Track 10", 1);
    set_local_find(window, entry, "", SOURCE_TRACKS);
    while (fabs(gtk_adjustment_get_value(scroll) - anchor) > 1.0) gtk_test_widget_wait_for_draw(list);

    GtkWidget *title = player_title_button(window);
    set_local_find(window, entry, "Track 31", 1);
    g_signal_emit_by_name(title, "clicked");
    g_assert_cmpstr(gtk_editable_get_text(entry), ==, "Track 31");
    set_local_find(window, entry, "Track 30", 1); /* Same ID but not the current occurrence. */
    g_signal_emit_by_name(title, "clicked");
    while (!source_row_in_view(list)) gtk_test_widget_wait_for_draw(list);
    g_assert_cmpstr(gtk_editable_get_text(entry), ==, "");
    assert_source_marker(list, SOURCE_TRACKS - 1, "media-playback-pause-symbolic");
    assert_queue_open(app, window, FALSE);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
    geezer_controller_stop(controller);
}

static void test_local_find_reveal(void) { run_display_fixture(check_local_find_reveal); }

static void check_remote_title(GeezerApplication *app, GtkWindow *window, const gchar *source, const gchar *other)
{
    SourceFixture *fixture = start_remote_title(app, window, source);
    GeezerController *controller = geezer_application_test_controller(app);
    if (fixture->favourites) {
        GtkListBox *sidebar = GTK_LIST_BOX(find_css_class(GTK_WIDGET(window), "navigation-sidebar"));
        GtkWidget *row = GTK_WIDGET(gtk_list_box_get_selected_row(sidebar));
        g_assert_true(row == GTK_WIDGET(gtk_list_box_get_row_at_index(sidebar, 2)));
        g_assert_nonnull(find_label_if(row, "Tracks", gtk_widget_get_visible));
        GtkImage *icon = GTK_IMAGE(find_widget(row, GTK_TYPE_IMAGE));
        g_assert_cmpstr(gtk_image_get_icon_name(icon), ==, "geezer-heart-filled-symbolic");
        GtkMenuButton *menu = GTK_MENU_BUTTON(find_named(GTK_WIDGET(window), "library-menu"));
        g_autoptr(GVariant) target = find_menu_target(gtk_menu_button_get_menu_model(menu), "Tracks", "app.browse");
        g_assert_nonnull(target);
        g_assert_cmpstr(g_variant_get_string(target, NULL), ==, source);
        GtkWidget *heading = find_named(GTK_WIDGET(window), "catalogue-heading-row");
        g_assert_nonnull(find_label_if(heading, "Tracks", gtk_widget_get_mapped));
        g_assert_cmpstr(geezer_controller_source_title(controller), ==, "Favourite tracks");
    }
    GeezerPlayer *player = geezer_controller_player(controller);
    GtkWidget *list = find_named(GTK_WIDGET(window), "browser-list");
    guint64 revision = geezer_controller_queue_revision(controller);
    guint64 serial = geezer_controller_current(controller)->serial;
    GeezerListeningSnapshot before, after;
    geezer_player_listening_snapshot(player, &before);

    g_action_group_change_action_state(G_ACTION_GROUP(app), "select", g_variant_new_boolean(TRUE));
    GtkSelectionModel *selection = assert_browser_models(window, "list");
    g_assert_true(gtk_selection_model_select_item(selection, 0, TRUE));
    scroll_source_fixture(list, FALSE);
    GtkWidget *button = player_title_button(window);
    g_assert_true(gtk_widget_grab_focus(button));
    g_signal_emit_by_name(button, "clicked");
    while (!source_row_in_view(list)) g_main_context_iteration(NULL, TRUE);
    g_assert_true(selection_mode(app));
    assert_selected_rows(assert_browser_models(window, "list"), (const guint[]){0}, 1);
    assert_source_marker(list, SOURCE_TRACKS - 2, NULL);
    assert_source_marker(list, SOURCE_TRACKS - 1, "audio-volume-high-symbolic");
    GtkWidget *quality = find_named(GTK_WIDGET(window), "player-quality");
    g_assert_true(GTK_IS_LABEL(quality));
    g_assert_true(gtk_widget_get_mapped(quality));
    g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(quality)), ==, "MP3 320"); /* Requested 128. */
    g_assert_cmpstr(gtk_widget_get_tooltip_text(quality), ==, "MP3 · 320 kbit/s");
    geezer_controller_set_quality(controller, GEEZER_QUALITY_FLAC);
    geezer_controller_pause(controller);
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_assert_true(gtk_widget_get_mapped(quality));
    g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(quality)), ==, "MP3 320");
    assert_source_marker(list, SOURCE_TRACKS - 1, "media-playback-pause-symbolic");

    /* Returning to this page's old scroll position alone must not pass. */
    scroll_source_fixture(list, FALSE);
    geezer_application_test_navigate(app, other);
    while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpstr(geezer_controller_path(controller), ==, other);
    scroll_source_fixture(list, TRUE);
    assert_source_marker(list, SOURCE_TRACKS - 1, NULL);
    g_signal_emit_by_name(button, "clicked");
    while (geezer_controller_browsing(controller) || g_strcmp0(geezer_controller_path(controller), source))
        g_main_context_iteration(NULL, TRUE);
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    while (!source_row_in_view(list)) g_main_context_iteration(NULL, TRUE);
    assert_source_marker(list, SOURCE_TRACKS - 2, NULL);
    assert_source_marker(list, SOURCE_TRACKS - 1, "media-playback-pause-symbolic");
    assert_queue_open(app, window, FALSE);
    if (!strcmp(source, "/playlist/12") || fixture->favourites) {
        g_atomic_int_set(&fixture->mode, SOURCE_EDITED);
        geezer_controller_browse(controller, source, FALSE);
        while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
        scroll_source_fixture(list, TRUE);
        assert_source_marker(list, SOURCE_TRACKS - 1, NULL);
        g_signal_emit_by_name(button, "clicked");
        GtkToggleButton *toggle = GTK_TOGGLE_BUTTON(find_named(GTK_WIDGET(window), "queue-toggle"));
        while (!gtk_toggle_button_get_active(toggle)) g_main_context_iteration(NULL, TRUE);
        assert_queue_open(app, window, TRUE);
    }
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
    geezer_player_listening_snapshot(player, &after);
    g_assert_cmpuint(after.generation, ==, before.generation);
    g_assert_cmpuint(after.seeks, ==, before.seeks);
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PAUSED);
    if (!strcmp(source, "/album/88")) {
        /* Both duplicates are bound. Previous must transfer the pause icon live,
         * without a title click, page reload or selection of either duplicate. */
        selection = assert_browser_models(window, "list");
        const guint selected = SOURCE_TRACKS - 3;
        g_assert_true(gtk_selection_model_select_item(selection, selected, TRUE));
        g_assert_true(gtk_widget_grab_focus(button));
        scroll_source_fixture(list, TRUE);
        GtkAdjustment *scroll = gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(list));
        gdouble anchor = gtk_adjustment_get_value(scroll);
        guint64 listing = geezer_controller_listing_generation(controller);
        g_atomic_int_set(&fixture->omit_format, TRUE);
        connect_source_audio(player, "previous-source-audio");
        g_action_group_activate_action(G_ACTION_GROUP(app), "previous", NULL);
        g_assert_false(gtk_widget_get_visible(quality));
        while (geezer_controller_current_loading(controller)) g_main_context_iteration(NULL, TRUE);
        gtk_test_widget_wait_for_draw(list);
        g_assert_cmpuint(geezer_controller_current(controller)->serial, !=, serial);
        g_assert_cmpuint(geezer_controller_current(controller)->source_occurrence, ==, 0);
        g_assert_cmpstr(geezer_controller_current(controller)->track->media_format, ==, "FLAC");
        g_assert_false(gtk_widget_get_visible(quality));
        g_assert_cmpuint(geezer_controller_listing_generation(controller), ==, listing);
        assert_source_marker(list, SOURCE_TRACKS - 1, NULL);
        assert_source_marker(list, SOURCE_TRACKS - 2, "media-playback-pause-symbolic");
        assert_selected_rows(assert_browser_models(window, "list"), &selected, 1);
        g_assert_true(gtk_window_get_focus(window) == button);
        g_assert_cmpfloat(fabs(gtk_adjustment_get_value(scroll) - anchor), <=, 1.0);
    }
    geezer_controller_stop(controller);
    g_assert_false(gtk_widget_get_visible(quality));
    if (!strcmp(source, "/album/88")) {
        gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
        assert_source_marker(list, SOURCE_TRACKS - 2, NULL);
    }
}

static void check_paged_title(GeezerApplication *app, GtkWindow *window, gboolean fail_more, gboolean prefetched)
{
    const gchar *source = "/playlist/12";
    SourceFixture *fixture = start_remote_title(app, window, source);
    GeezerController *controller = geezer_application_test_controller(app);
    geezer_controller_pause(controller);
    guint64 serial = geezer_controller_current(controller)->serial;

    /* Reload just the prefix. It contains the first duplicate, not the
     * current occurrence, and the optional header is now unavailable. */
    g_atomic_int_set(&fixture->mode, fail_more ? SOURCE_FAIL_MORE : SOURCE_PAGED);
    geezer_controller_browse(controller, source, FALSE);
    while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
    const GeezerListing *listing = geezer_controller_listing(controller);
    g_assert_cmpuint(listing->length, ==, SOURCE_PREFIX);
    g_assert_true(listing->has_more);
    g_assert_nonnull(listing->notice);
    g_assert_cmpuint(geezer_controller_current(controller)->source_position, ==, listing->length);
    GtkWidget *list = find_named(GTK_WIDGET(window), "browser-list");
    scroll_source_fixture(list, FALSE);
    if (fail_more) {
        /* A failed continuation during navigation still delivers a usable
         * prefix. That delivery must not trigger another Load More. */
        geezer_application_test_navigate(app, "/album/88");
        while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
        g_assert_cmpstr(geezer_controller_path(controller), ==, "/album/88");
    }
    assert_queue_open(app, window, FALSE);
    g_assert_cmpint(g_atomic_int_get(&fixture->continuations), ==, 0);
    if (prefetched) {
        GtkEditable *find = open_local_find(window);
        gtk_editable_set_text(find, "Track 31");
        wait_find_rows(window, 1);
        g_signal_emit_by_name(find, "stop-search");
        wait_find_rows(window, SOURCE_PREFIX);
        g_assert_cmpuint(listing->length, ==, SOURCE_TRACKS);
        g_assert_cmpint(g_atomic_int_get(&fixture->continuations), ==, 1);
    }
    g_signal_emit_by_name(player_title_button(window), "clicked");
    g_assert_cmpint(geezer_controller_browsing(controller), ==, !prefetched);
    while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpint(g_atomic_int_get(&fixture->continuations), ==, 1);
    g_assert_cmpstr(geezer_controller_path(controller), ==, source);
    assert_queue_open(app, window, fail_more);
    g_assert_cmpuint(geezer_controller_listing(controller)->length, ==, fail_more ? SOURCE_PREFIX : SOURCE_TRACKS);
    if (!fail_more) {
        while (!source_row_in_view(list)) g_main_context_iteration(NULL, TRUE);
        assert_source_marker(list, SOURCE_TRACKS - 2, NULL);
        assert_source_marker(list, SOURCE_TRACKS - 1, "media-playback-pause-symbolic");
    }
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PAUSED);
    geezer_controller_stop(controller);
}

static void check_title_prefix(GeezerApplication *app, GtkWindow *window) { check_paged_title(app, window, FALSE, FALSE); }
static void check_title_prefetched(GeezerApplication *app, GtkWindow *window) { check_paged_title(app, window, FALSE, TRUE); }
static void check_title_failed_page(GeezerApplication *app, GtkWindow *window) { check_paged_title(app, window, TRUE, FALSE); }
static void test_title_prefix(void) { run_display_fixture(check_title_prefix); }
static void test_title_prefetched(void) { run_display_fixture(check_title_prefetched); }
static void test_title_failed_page(void) { run_display_fixture(check_title_failed_page); }

static void supersede_album_title(GeezerApplication *app, GtkWindow *window, const gchar *action)
{
    GeezerController *controller = geezer_application_test_controller(app);
    g_test_message("Supersede pending album title navigation with %s", action);
    assert_queue_open(app, window, FALSE);
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/playlist/12");
    /* No main-context iteration between actions: even a fast album reply
     * cannot be delivered until after the superseding action. */
    g_signal_emit_by_name(player_title_button(window), "clicked");
    g_assert_true(geezer_controller_browsing(controller));
    g_action_group_activate_action(G_ACTION_GROUP(app), action, NULL);
    if (g_str_equal(action, "queue")) assert_queue_open(app, window, TRUE);
    for (;;) {
        guint admitted;
        geezer_controller_test_read_counts(controller, GEEZER_TEST_READ_PAGE, &admitted, NULL, NULL);
        if (!admitted) break;
        g_main_context_iteration(NULL, TRUE);
    }
    g_assert_false(geezer_controller_browsing(controller));
    assert_queue_open(app, window, g_str_equal(action, "queue"));
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/playlist/12");
    GeezerPageState *page = geezer_application_test_page_state(app);
    g_assert_cmpstr(page->path, ==, "/playlist/12");
    geezer_page_state_free(page);
}

static void check_superseded_title(GeezerApplication *app, GtkWindow *window)
{
    start_remote_title(app, window, "/album/88");
    GeezerController *controller = geezer_application_test_controller(app);
    geezer_controller_pause(controller);
    guint64 serial = geezer_controller_current(controller)->serial;
    geezer_application_test_navigate(app, "/playlist/12");
    while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);

    /* A stale reveal would dismiss Queue in the compact layout. */
    AdwOverlaySplitView *split = ADW_OVERLAY_SPLIT_VIEW(find_widget(GTK_WIDGET(window), ADW_TYPE_OVERLAY_SPLIT_VIEW));
    adw_overlay_split_view_set_collapsed(split, TRUE);
    supersede_album_title(app, window, "queue");
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_action_group_activate_action(G_ACTION_GROUP(app), "queue", NULL);

    /* Previous changes the occurrence but not the remote track ID. */
    connect_source_audio(geezer_controller_player(controller), "previous-source-audio");
    supersede_album_title(app, window, "previous");
    while (geezer_controller_current_loading(controller)) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpuint(geezer_controller_current(controller)->serial, !=, serial);
    g_assert_cmpuint(geezer_controller_current(controller)->source_occurrence, ==, 0);
    supersede_album_title(app, window, "stop");
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_STOPPED);
}

static void test_superseded_title(void) { run_display_fixture(check_superseded_title); }
static void check_album_title(GeezerApplication *app, GtkWindow *window)
{ check_remote_title(app, window, "/album/88", "/playlist/12"); }
static void check_playlist_title(GeezerApplication *app, GtkWindow *window)
{ check_remote_title(app, window, "/playlist/12", "/album/88"); }
static void check_favourites_title(GeezerApplication *app, GtkWindow *window)
{ check_remote_title(app, window, "/loved", "/album/88"); }
static void test_favourites_title(void) { run_display_fixture(check_favourites_title); }
static void test_album_title(void) { run_display_fixture(check_album_title); }
static void test_playlist_title(void) { run_display_fixture(check_playlist_title); }

static GeezerSession *load_saved_session(const gchar *id)
{
    g_autoptr(GError) error = NULL;
    GeezerSession *saved = geezer_session_load(id, FALSE, &error);
    g_assert_no_error(error);
    g_assert_nonnull(saved);
    g_assert_cmpstr(saved->account_id, ==, id);
    return saved;
}

static void assert_saved_profile(const gchar *id, const gchar *arl, const gchar *format, gboolean send_history)
{
    g_autofree gchar *path = geezer_profile_path(id, NULL);
    g_autoptr(GKeyFile) file = g_key_file_new();
    g_assert_true(g_key_file_load_from_file(file, path, G_KEY_FILE_NONE, NULL));
    g_autofree gchar *account = g_key_file_get_string(file, "account", "arl", NULL);
    g_autofree gchar *quality = g_key_file_get_string(file, "playback", "quality", NULL);
    g_assert_true(g_strcmp0(account, arl) == 0);
    g_assert_cmpstr(quality, ==, format);
    g_autoptr(GError) error = NULL;
    gboolean saved = g_key_file_get_boolean(file, "privacy", "send-listening-history", &error);
    g_assert_no_error(error);
    g_assert_cmpint(saved, ==, send_history);
}

static void assert_saved_preferences(const gchar *path, const gchar *arl, const gchar *format,
                                     const gchar *style, gboolean quit_on_close, gboolean send_history)
{
    assert_saved_profile("42", arl, format, send_history);
    g_autoptr(GKeyFile) file = g_key_file_new();
    g_assert_true(g_key_file_load_from_file(file, path, G_KEY_FILE_NONE, NULL));
    g_autofree gchar *active = g_key_file_get_string(file, "account", "active-id", NULL);
    g_assert_cmpstr(active, ==, "42");
    g_assert_false(g_key_file_has_key(file, "account", "arl", NULL));
    g_assert_false(g_key_file_has_key(file, "playback", "quality", NULL));
    g_assert_false(g_key_file_has_key(file, "privacy", "send-listening-history", NULL));
    g_autofree gchar *color = g_key_file_get_string(file, "appearance", "color-style", NULL);
    g_assert_cmpstr(color, ==, style);
    g_autoptr(GError) error = NULL;
    gboolean saved = g_key_file_get_boolean(file, "window", "quit-on-close", &error);
    g_assert_no_error(error);
    g_assert_cmpint(saved, ==, quit_on_close);
    g_assert_true(g_key_file_get_boolean(file, "playback", "queue-continuation", &error));
    g_assert_no_error(error);
}

static GtkWidget *preference_row(AdwPreferencesDialog *dialog, const gchar *page_name,
                                 const gchar *group_title, const gchar *id, const gchar *title)
{
    adw_preferences_dialog_set_visible_page_name(dialog, page_name);
    AdwPreferencesPage *page = adw_preferences_dialog_get_visible_page(dialog);
    g_assert_cmpstr(adw_preferences_page_get_name(page), ==, page_name);
    g_assert_cmpint(g_ascii_strcasecmp(adw_preferences_page_get_title(page), page_name), ==, 0);
    GtkWidget *label = find_visible_label(GTK_WIDGET(page), title);
    g_assert_nonnull(label);
    GtkWidget *row = gtk_widget_get_ancestor(label, ADW_TYPE_PREFERENCES_ROW);
    g_assert_nonnull(row);
    g_assert_cmpstr(gtk_buildable_get_buildable_id(GTK_BUILDABLE(row)), ==, id);
    g_assert_cmpstr(adw_preferences_row_get_title(ADW_PREFERENCES_ROW(row)), ==, title);
    GtkWidget *group = gtk_widget_get_ancestor(row, ADW_TYPE_PREFERENCES_GROUP);
    g_assert_true(ADW_IS_PREFERENCES_GROUP(group));
    g_assert_cmpstr(adw_preferences_group_get_title(ADW_PREFERENCES_GROUP(group)), ==, group_title);
    return row;
}

static AdwSwitchRow *window_close_row(AdwPreferencesDialog *dialog)
{
    return ADW_SWITCH_ROW(preference_row(dialog, "appearance", "Window", "quit_on_close", "Quit on Close"));
}

static void assert_floating_hint(GtkWidget *control, const gchar *text)
{
    GtkWidget *label = find_label_if(control, text, gtk_widget_get_mapped);
    g_assert_nonnull(label);
    GtkWidget *bubble = gtk_widget_get_ancestor(label, GTK_TYPE_POPOVER);
    g_assert_nonnull(bubble);
    g_assert_false(gtk_popover_get_autohide(GTK_POPOVER(bubble)));
    g_assert_false(gtk_widget_get_can_target(bubble));
}

static void assert_row_help(AdwSwitchRow *row, const gchar *text)
{
    const char *subtitle = adw_action_row_get_subtitle(ADW_ACTION_ROW(row));
    g_assert_true(!subtitle || !*subtitle);
    gtk_test_accessible_assert_property(row, GTK_ACCESSIBLE_PROPERTY_DESCRIPTION, text);
    gtk_test_widget_wait_for_draw(GTK_WIDGET(row));
    g_assert_true(gtk_widget_grab_focus(GTK_WIDGET(row)));
    gtk_test_widget_wait_for_draw(GTK_WIDGET(row));
    assert_floating_hint(GTK_WIDGET(row), text);
}

static void check_history_edit(AdwSwitchRow *row, GeezerController *controller, gboolean send, gboolean save_succeeds)
{
    g_assert_cmpint(adw_switch_row_get_active(row), ==, !send);
    adw_switch_row_set_active(row, send);
    /* Before main-context delivery, opt-out must already apply and opt-in must not. */
    g_assert_true(geezer_controller_config(controller)->disable_listening_history);
    g_assert_false(gtk_widget_is_sensitive(GTK_WIDGET(row)));
    while (!gtk_widget_is_sensitive(GTK_WIDGET(row))) g_main_context_iteration(NULL, TRUE);
    gboolean enabled = send && save_succeeds;
    g_assert_cmpint(adw_switch_row_get_active(row), ==, enabled);
    g_assert_cmpint(geezer_controller_config(controller)->disable_listening_history, ==, !enabled);
}

static const gchar *const quality_labels[] = {
    [GEEZER_QUALITY_128] = "MP3 128 kbit/s", [GEEZER_QUALITY_320] = "MP3 320 kbit/s", [GEEZER_QUALITY_FLAC] = "FLAC"
};

static AdwComboRow *account_quality_row(AdwPreferencesDialog *dialog)
{
    AdwComboRow *row = ADW_COMBO_ROW(preference_row(dialog, "account", "Streaming", "streaming_quality", "Streaming quality"));
    GListModel *model = adw_combo_row_get_model(row);
    g_assert_true(GTK_IS_STRING_LIST(model));
    g_assert_cmpuint(g_list_model_get_n_items(model), ==, G_N_ELEMENTS(quality_labels));
    for (guint i = 0; i < G_N_ELEMENTS(quality_labels); ++i)
        g_assert_cmpstr(gtk_string_list_get_string(GTK_STRING_LIST(model), i), ==, quality_labels[i]);
    return row;
}

static void assert_quality_choice(AdwComboRow *row, GeezerQuality choice, gboolean fallback)
{
    const gchar *subtitle = adw_action_row_get_subtitle(ADW_ACTION_ROW(row));
    g_assert_cmpuint(adw_combo_row_get_selected(row), ==, choice);
    g_assert_cmpint(subtitle && strstr(subtitle, "MP3 128"), ==, fallback);
}

static void assert_quality_popup(GtkWidget *popup, GeezerQuality denied)
{
    g_assert_true(gtk_widget_get_mapped(popup));
    gtk_test_widget_wait_for_draw(popup);
    GtkWidget *list = find_widget(popup, GTK_TYPE_LIST_VIEW);
    g_assert_nonnull(list);
    for (guint i = 0; i < G_N_ELEMENTS(quality_labels); ++i) {
        GtkWidget *label = find_visible_label(list, quality_labels[i]);
        g_assert_nonnull(label);
        g_assert_true(gtk_widget_get_mapped(label));
        gboolean dimmed = !gtk_widget_is_sensitive(label);
        GtkWidget *item = label;
        for (;; item = gtk_widget_get_parent(item)) {
            dimmed |= gtk_widget_has_css_class(item, "dim-label") || gtk_widget_get_opacity(item) < 1;
            if (gtk_widget_get_parent(item) == list) break;
        }
        g_assert_cmpint(dimmed, ==, i == denied);
        /* GtkListView exposes GtkListItem:activatable on its row CSS node. */
        g_assert_cmpint(gtk_widget_is_sensitive(item) && gtk_widget_has_css_class(item, "activatable"), ==, i != denied);
        if (i == denied) {
            GtkSelectionModel *model = gtk_list_view_get_model(GTK_LIST_VIEW(list));
            gboolean selected = gtk_selection_model_is_selected(model, i);
            gtk_widget_activate_action(item, "listitem.select", "(bb)", FALSE, FALSE);
            g_assert_cmpint(gtk_selection_model_is_selected(model, i), ==, selected);
        }
    }
}

static AdwSwitchRow *history_row(AdwPreferencesDialog *dialog)
{
    return ADW_SWITCH_ROW(preference_row(dialog, "account", "Privacy", "send_listening_history",
                                         "Send listening history to Deezer"));
}

static AdwSwitchRow *lyrics_row(AdwPreferencesDialog *dialog)
{
    return ADW_SWITCH_ROW(preference_row(dialog, "account", "Privacy", "show_lyrics", "Show lyrics"));
}

static void edit_first_profile(AdwPreferencesDialog *prefs, GeezerController *controller, GeezerQuality choice)
{
    AdwSwitchRow *history = history_row(prefs);
    g_assert_true(gtk_widget_is_sensitive(GTK_WIDGET(history)));
    check_history_edit(history, controller, FALSE, TRUE);
    AdwComboRow *quality = account_quality_row(prefs);
    assert_quality_choice(quality, GEEZER_QUALITY_128, FALSE);
    g_assert_true(gtk_widget_is_sensitive(GTK_WIDGET(quality)));
    adw_combo_row_set_selected(quality, choice);
    g_assert_false(gtk_widget_is_sensitive(GTK_WIDGET(quality)));
    while (!gtk_widget_is_sensitive(GTK_WIDGET(quality))) g_main_context_iteration(NULL, TRUE);
    assert_quality_choice(quality, choice, FALSE);
    g_assert_cmpint(geezer_controller_effective_quality(controller), ==, choice);
}

static void refresh_account(GeezerController *controller)
{
    geezer_controller_authenticate(controller);
    guint admitted;
    do {
        g_main_context_iteration(NULL, TRUE);
        geezer_controller_test_read_counts(controller, GEEZER_TEST_READ_ACCOUNT, &admitted, NULL, NULL);
    } while (admitted);
    g_assert_true(geezer_controller_authenticated(controller));
}

static void check_playback_quality(AdwPreferencesDialog *dialog, AdwComboRow *style, AdwSwitchRow *close,
                                   GeezerController *controller, const gchar *path, const gchar *arl)
{
    adw_switch_row_set_active(close, FALSE);
    while (geezer_controller_config(controller)->quit_on_close) g_main_context_iteration(NULL, TRUE);
    g_assert_false(adw_switch_row_get_active(close));
    assert_saved_preferences(path, arl, "FLAC", "dark", FALSE, FALSE);
    AdwComboRow *quality = account_quality_row(dialog);
    assert_quality_choice(quality, GEEZER_QUALITY_FLAC, TRUE);
    g_assert_true(gtk_widget_is_sensitive(GTK_WIDGET(quality)));
    g_assert_cmpint(geezer_controller_effective_quality(controller), ==, GEEZER_QUALITY_128);
    adw_combo_row_set_selected(quality, GEEZER_QUALITY_320);
    g_assert_false(gtk_widget_is_sensitive(GTK_WIDGET(quality)));
    /* Queue both Appearance edits before the quality-save completion is delivered. */
    adw_preferences_dialog_set_visible_page_name(dialog, "appearance");
    adw_switch_row_set_active(close, TRUE);
    adw_combo_row_set_selected(style, GEEZER_COLOR_LIGHT);
    while (!geezer_controller_config(controller)->quit_on_close || !gtk_widget_is_sensitive(GTK_WIDGET(quality)) ||
           !gtk_widget_get_sensitive(GTK_WIDGET(style)))
        g_main_context_iteration(NULL, TRUE);
    g_assert_cmpint(geezer_controller_effective_quality(controller), ==, GEEZER_QUALITY_320);
    assert_saved_preferences(path, arl, "MP3_320", "light", TRUE, FALSE);
    adw_preferences_dialog_set_visible_page_name(dialog, "account");

    g_autofree gchar *profile = geezer_profile_path("42", NULL);
    GStatBuf before, after;
    g_assert_cmpint(g_stat(profile, &before), ==, 0);
    /* Bypass popup input: even a direct request for the denied, noncurrent
     * option must restore the saved selection without starting a save. */
    assert_quality_choice(quality, GEEZER_QUALITY_320, FALSE);
    adw_combo_row_set_selected(quality, GEEZER_QUALITY_FLAC);
    assert_quality_choice(quality, GEEZER_QUALITY_320, FALSE);
    g_assert_true(gtk_widget_is_sensitive(GTK_WIDGET(quality)));

    /* Keep the popup open across refresh to catch stale bound items. */
    gtk_test_widget_wait_for_draw(GTK_WIDGET(quality));
    adw_action_row_activate(ADW_ACTION_ROW(quality));
    GtkWidget *popup = find_widget(GTK_WIDGET(quality), GTK_TYPE_POPOVER);
    g_assert_nonnull(popup);
    assert_quality_popup(popup, GEEZER_QUALITY_FLAC);
    refresh_account(controller);
    assert_quality_popup(popup, GEEZER_QUALITY_320);
    gtk_popover_popdown(GTK_POPOVER(popup));
    assert_quality_choice(quality, GEEZER_QUALITY_320, TRUE);
    g_assert_cmpint(geezer_controller_effective_quality(controller), ==, GEEZER_QUALITY_128);
    assert_saved_preferences(path, arl, "MP3_320", "light", TRUE, FALSE);
    g_assert_cmpint(g_stat(profile, &after), ==, 0);
    g_assert_cmpuint(before.st_ino, ==, after.st_ino);
}

static void assert_profile_row(AdwSwitchRow *row, GeezerController *controller, GeezerProfilePrivacy state, gboolean editable)
{
    while (geezer_controller_profile_privacy(controller) == GEEZER_PROFILE_BUSY) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpint(geezer_controller_profile_privacy(controller), ==, state);
    g_assert_cmpint(adw_switch_row_get_active(row), ==, state == GEEZER_PROFILE_PRIVATE);
    g_assert_cmpint(gtk_widget_is_sensitive(GTK_WIDGET(row)), ==, editable);
    const gchar *subtitle = adw_action_row_get_subtitle(ADW_ACTION_ROW(row));
    if (state == GEEZER_PROFILE_UNAVAILABLE) g_assert_nonnull(strstr(subtitle, "Could not verify"));
    else g_assert_cmpstr(subtitle, ==, "Hide your music and feed from other users.");
}

static void count_profile_checks(GeezerController *controller, guint *count)
{
    if (geezer_controller_profile_privacy(controller) == GEEZER_PROFILE_BUSY) ++*count;
}

static AdwPreferencesDialog *open_preferences(AdwApplicationWindow *parent);

/* Navigation transitions can leave both pages mapped. Don't use the hidden
 * first-run form, or keep a borrowed profile row across a list rebuild. */
static GtkWidget *accounts_page(AdwPreferencesDialog *prefs)
{
    GtkWidget *root = GTK_WIDGET(prefs), *add;
    while (find_label_if(root, "Change account", gtk_widget_get_mapped) ||
           find_label_if(root, "ARL token", gtk_widget_get_mapped) ||
           !(add = find_label_if(root, "Add account", gtk_widget_get_mapped)))
        g_main_context_iteration(NULL, TRUE);
    GtkWidget *page = gtk_widget_get_ancestor(add, ADW_TYPE_NAVIGATION_PAGE);
    g_assert_nonnull(page);
    g_assert_cmpstr(adw_navigation_page_get_title(ADW_NAVIGATION_PAGE(page)), ==, "Accounts");
    return page;
}

static GtkWidget *open_accounts(AdwPreferencesDialog *prefs)
{
    GtkWidget *page = GTK_WIDGET(adw_preferences_dialog_get_visible_page(prefs));
    GtkWidget *change = account_button(page, "Change account");
    while (!gtk_widget_get_mapped(change)) g_main_context_iteration(NULL, TRUE);
    g_assert_true(gtk_widget_is_sensitive(change));
    g_signal_emit_by_name(change, "clicked");
    return accounts_page(prefs);
}

static void wait_for_account_page(AdwPreferencesDialog *prefs)
{
    GtkWidget *root = GTK_WIDGET(prefs);
    while (find_label_if(root, "Add account", gtk_widget_get_mapped) ||
           !find_label_if(root, "Change account", gtk_widget_get_mapped))
        g_main_context_iteration(NULL, TRUE);
    assert_account_page(ADW_DIALOG(prefs), TRUE);
}

static GtkWidget *account_row(GtkWidget *root, const gchar *name, const gchar *id)
{
    if (ADW_IS_ACTION_ROW(root) && find_visible_label(root, name)) {
        const gchar *subtitle = adw_action_row_get_subtitle(ADW_ACTION_ROW(root));
        if (!id || (subtitle && strstr(subtitle, id))) return root;
    }
    for (GtkWidget *child = gtk_widget_get_first_child(root); child; child = gtk_widget_get_next_sibling(child)) {
        GtkWidget *row = account_row(child, name, id);
        if (row) return row;
    }
    return NULL;
}

static GtkEditable *open_arl_editor(AdwPreferencesDialog *prefs, GtkWidget *row, gboolean add)
{
    g_assert_true(ADW_IS_ACTION_ROW(row));
    g_assert_true(gtk_widget_get_mapped(row));
    g_assert_true(gtk_widget_is_sensitive(row));
    g_autoptr(GtkWidget) list = g_object_ref(gtk_widget_get_ancestor(row, ADW_TYPE_NAVIGATION_PAGE));
    if (add) g_signal_emit_by_name(row, "activated");
    else {
        GtkMenuButton *button = GTK_MENU_BUTTON(find_widget(row, GTK_TYPE_MENU_BUTTON));
        g_assert_nonnull(button);
        gtk_menu_button_popup(button);
        GtkWidget *menu = GTK_WIDGET(gtk_menu_button_get_popover(button));
        g_assert_nonnull(menu);
        while (!gtk_widget_get_mapped(menu)) g_main_context_iteration(NULL, TRUE);
        g_assert_nonnull(mapped_menu_item(menu, "Remove from Geezer"));
        GtkWidget *change = mapped_menu_item(menu, "Change ARL");
        g_assert_nonnull(change);
        g_assert_true(gtk_widget_activate(change));
    }
    GtkWidget *title;
    while (gtk_widget_get_mapped(list) || !(title = find_label_if(GTK_WIDGET(prefs), "ARL token", gtk_widget_get_mapped)))
        g_main_context_iteration(NULL, TRUE);
    GtkWidget *group = gtk_widget_get_ancestor(title, ADW_TYPE_PREFERENCES_GROUP);
    g_assert_nonnull(group);
    return assert_arl_form(group, add ? "Add account" : "Save");
}

static void submit_arl(GtkEditable *entry, const gchar *arl, gboolean expect_failure)
{
    GtkWidget *group = gtk_widget_get_ancestor(GTK_WIDGET(entry), ADW_TYPE_PREFERENCES_GROUP);
    gtk_editable_set_text(entry, arl);
    g_autoptr(GtkWidget) save = g_object_ref(account_button(group, find_visible_label(group, "Save") ? "Save" : "Add account"));
    g_assert_true(gtk_widget_is_sensitive(save));
    g_signal_emit_by_name(save, "clicked");
    if (expect_failure) {
        g_assert_false(gtk_widget_is_sensitive(save));
        while (!gtk_widget_is_sensitive(save)) g_main_context_iteration(NULL, TRUE);
        g_assert_true(gtk_widget_get_mapped(save));
    }
}

static ProfileUi *install_profile_transport(GeezerController *controller, gboolean two_accounts)
{
    ProfileUi *ui = g_new0(ProfileUi, 1);
    ui->social = 1;
    ui->two_accounts = two_accounts;
    g_object_set_data_full(G_OBJECT(controller), "profile-ui", ui, g_free);
    geezer_controller_test_set_transport(controller, preferences_transport, ui);
    return ui;
}

static void check_preferences(GeezerApplication *application, GtkWindow *window)
{
    AdwApplicationWindow *parent = ADW_APPLICATION_WINDOW(window);
    g_autoptr(GListModel) dialogs = adw_application_window_get_dialogs(parent);
    AdwStyleManager *manager = adw_application_get_style_manager(ADW_APPLICATION(application));
    g_assert_cmpint(adw_style_manager_get_color_scheme(manager), ==, ADW_COLOR_SCHEME_FORCE_DARK);

    /* Startup authenticates a saved ARL before activate. Submit one only after
     * installing the offline transport; the first-run prompt is already closing. */
    while (g_list_model_get_n_items(dialogs)) g_main_context_iteration(NULL, TRUE);
    GeezerController *controller = geezer_application_test_controller(application);
    ProfileUi *ui = install_profile_transport(controller, FALSE);
    g_atomic_int_set(&ui->restrict_high, TRUE); /* Allow FLAC until the first restriction refresh. */
    guint profile_checks = 0, expected_checks = 0;
    gulong handler = g_signal_connect(controller, "profile-privacy-changed", G_CALLBACK(count_profile_checks), &profile_checks);
    GtkWidget *empty = find_named(GTK_WIDGET(window), "browser-empty");
    g_signal_emit_by_name(adw_status_page_get_child(ADW_STATUS_PAGE(empty)), "clicked");
    GtkWidget *account = GTK_WIDGET(adw_application_window_get_visible_dialog(parent));
    GtkEditable *entry = assert_account_page(ADW_DIALOG(account), FALSE);
    g_assert_nonnull(find_visible_label(account, "Connect to Deezer"));
    while (!gtk_widget_get_mapped(GTK_WIDGET(entry))) g_main_context_iteration(NULL, TRUE);
    g_assert_true(find_focus_within(window, GTK_WIDGET(entry)));
    g_autofree gchar *arl = g_strnfill(64, 'a');
    gtk_editable_set_text(entry, arl);
    GtkWidget *help_link = find_visible_label(account, "How do I find my ARL?");
    g_assert_nonnull(help_link);
    g_assert_true(gtk_widget_grab_focus(help_link));
    g_signal_emit_by_name(help_link, "activate-current-link");
    AdwDialog *help = adw_application_window_get_visible_dialog(parent);
    g_assert_true(ADW_IS_ALERT_DIALOG(help));
    g_assert_cmpstr(adw_alert_dialog_get_heading(ADW_ALERT_DIALOG(help)), ==, "Find your Deezer ARL");
    click_response(window, ADW_ALERT_DIALOG(help), "close");
    g_assert_true(GTK_WIDGET(adw_application_window_get_visible_dialog(parent)) == account);
    g_assert_true(g_str_equal(gtk_editable_get_text(entry), arl));
    AdwComboRow *initial_quality = account_quality_row(ADW_PREFERENCES_DIALOG(account));
    AdwSwitchRow *initial_history = history_row(ADW_PREFERENCES_DIALOG(account));
    AdwSwitchRow *initial_lyrics = lyrics_row(ADW_PREFERENCES_DIALOG(account));
    g_assert_false(adw_switch_row_get_active(initial_lyrics));
    g_assert_false(gtk_widget_is_sensitive(GTK_WIDGET(initial_lyrics)));
    assert_quality_choice(initial_quality, GEEZER_QUALITY_128, FALSE);
    g_assert_true(adw_switch_row_get_active(initial_history));
    g_assert_false(gtk_widget_is_sensitive(GTK_WIDGET(initial_quality)));
    g_assert_false(gtk_widget_is_sensitive(GTK_WIDGET(initial_history)));
    g_signal_emit_by_name(account_button(account, "Save and Connect"), "clicked");
    g_assert_false(gtk_widget_get_sensitive(account));
    g_assert_false(adw_dialog_get_can_close(ADW_DIALOG(account)));
    while (g_list_model_get_n_items(dialogs) || !geezer_controller_authenticated(controller))
        g_main_context_iteration(NULL, TRUE);
    g_autofree gchar *path = geezer_config_path(NULL);
    g_autofree gchar *profile_path = geezer_profile_path("42", NULL);
    assert_saved_preferences(path, arl, "MP3_128", "dark", TRUE, TRUE);
    g_assert_cmpstr(geezer_controller_account_id(controller), ==, "42");
    g_assert_false(geezer_controller_config(controller)->disable_listening_history);
    g_assert_true(geezer_controller_config(controller)->queue_continuation);

    /* Make both listener edits through a verified profile. Restrict the stored
     * choice only after saving it, so reopening must show the fallback. */
    AdwPreferencesDialog *first = open_preferences(parent);
    assert_account_page(ADW_DIALOG(first), TRUE);
    ++expected_checks;
    edit_first_profile(first, controller, GEEZER_QUALITY_FLAC);
    assert_saved_preferences(path, arl, "FLAC", "dark", TRUE, FALSE);
    g_assert_true(adw_dialog_close(ADW_DIALOG(first)));
    while (g_list_model_get_n_items(dialogs)) g_main_context_iteration(NULL, TRUE);
    g_atomic_int_set(&ui->restrict_high, FALSE);
    refresh_account(controller);

    g_auto(GStrv) actions = gtk_application_get_actions_for_accel(GTK_APPLICATION(application), "<Control>comma");
    g_assert_cmpuint(g_strv_length(actions), ==, 1);
    g_assert_cmpstr(actions[0], ==, "app.preferences");
    GtkWidget *header = find_named(GTK_WIDGET(window), "window-header");
    g_assert_true(has_menu_action(header, actions[0]));
    g_assert_false(has_menu_action(header, "app.account"));
    static const struct { GeezerColorStyle choice; AdwColorScheme scheme; const gchar *key; gboolean send_history; } cases[] = {
        {GEEZER_COLOR_LIGHT, ADW_COLOR_SCHEME_FORCE_LIGHT, "light", TRUE},
        {GEEZER_COLOR_DARK, ADW_COLOR_SCHEME_FORCE_DARK, "dark", FALSE},
        {GEEZER_COLOR_SYSTEM, ADW_COLOR_SCHEME_DEFAULT, "system", TRUE}
    };
    play_fixture_track(controller);
    geezer_controller_pause(controller);
    g_assert_nonnull(geezer_controller_current(controller));
    guint64 serial = geezer_controller_current(controller)->serial;
    guint64 revision = geezer_controller_queue_revision(controller);
    guint previous = GEEZER_COLOR_DARK;
    for (guint i = 0; i < G_N_ELEMENTS(cases); ++i) {
        g_test_message("Reopen Preferences and select %s", cases[i].key);
        g_atomic_int_set(&ui->kid, FALSE);
        if (i == 2) g_atomic_int_set(&ui->social, -1); /* A missing value is not public. */
        ++expected_checks;
        if (!i) g_signal_emit_by_name(find_named(GTK_WIDGET(window), "account-button"), "clicked");
        else g_assert_true(gtk_widget_activate_action(GTK_WIDGET(window), actions[0], NULL));
        AdwDialog *dialog = adw_application_window_get_visible_dialog(parent);
        assert_account_page(dialog, TRUE);
        AdwPreferencesDialog *prefs = ADW_PREFERENCES_DIALOG(dialog);
        AdwSwitchRow *profile = ADW_SWITCH_ROW(preference_row(prefs, "account", "Privacy", "private_profile", "Private Deezer profile"));
        g_assert_cmpint(geezer_controller_profile_privacy(controller), ==, GEEZER_PROFILE_BUSY);
        g_assert_false(gtk_widget_is_sensitive(GTK_WIDGET(profile)));
        if (i < 2) {
            assert_profile_row(profile, controller, i ? GEEZER_PROFILE_PRIVATE : GEEZER_PROFILE_PUBLIC, TRUE);
            /* Only this activation may send one user.setSettings request. */
            g_atomic_int_set(&ui->allow_write, TRUE);
            adw_action_row_activate(ADW_ACTION_ROW(profile));
            while (g_atomic_int_get(&ui->allow_write)) g_main_context_iteration(NULL, TRUE);
            assert_profile_row(profile, controller, i ? GEEZER_PROFILE_PUBLIC : GEEZER_PROFILE_PRIVATE, TRUE);
            ++expected_checks;
        } else assert_profile_row(profile, controller, GEEZER_PROFILE_UNAVAILABLE, FALSE);
        if (!i) {
            GtkWidget *page = GTK_WIDGET(adw_preferences_dialog_get_visible_page(prefs));
            g_assert_nonnull(find_visible_label(page, "Test Listener"));
            AdwAvatar *avatar = ADW_AVATAR(find_widget(page, ADW_TYPE_AVATAR));
            g_assert_cmpstr(adw_avatar_get_text(avatar), ==, "Test Listener");
            g_autoptr(GdkPaintable) image = gdk_paintable_new_empty(64, 64);
            adw_avatar_set_custom_image(ADW_AVATAR(find_named(GTK_WIDGET(window), "account-avatar")), image);
            g_assert_true(adw_avatar_get_custom_image(avatar) == image);
            GtkWidget *accounts = open_accounts(prefs);
            entry = open_arl_editor(prefs, account_row(accounts, "Test Listener", NULL), FALSE);
            g_assert_true(find_focus_within(window, GTK_WIDGET(entry)));
            gtk_editable_set_text(entry, "unsaved");
            gtk_text_set_visibility(GTK_TEXT(gtk_editable_get_delegate(entry)), TRUE);
            g_assert_true(adw_preferences_dialog_pop_subpage(prefs));
            accounts = accounts_page(prefs);
            entry = open_arl_editor(prefs, account_row(accounts, "Test Listener", NULL), FALSE);

            /* A failed private save must not replace the live account or queue. */
            g_autofree gchar *backup = g_strconcat(profile_path, ".fixture", NULL);
            g_assert_cmpint(g_rename(profile_path, backup), ==, 0);
            g_assert_cmpint(g_mkdir(profile_path, 0700), ==, 0);
            g_autofree gchar *replacement = g_strnfill(64, 'b');
            submit_arl(entry, replacement, TRUE);
            g_assert_true(adw_dialog_get_can_close(dialog));
            g_assert_true(adw_application_window_get_visible_dialog(parent) == dialog);
            g_assert_true(geezer_controller_authenticated(controller));
            g_assert_true(g_strcmp0(geezer_controller_config(controller)->arl, arl) == 0);
            g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
            g_assert_cmpint(g_rmdir(profile_path), ==, 0);
            g_assert_cmpint(g_rename(backup, profile_path), ==, 0);
            g_assert_true(adw_preferences_dialog_pop_subpage(prefs));
            accounts_page(prefs);
            g_assert_true(adw_preferences_dialog_pop_subpage(prefs));
            wait_for_account_page(prefs);
            adw_preferences_dialog_set_visible_page_name(prefs, "playback");
            g_assert_null(find_visible_label(GTK_WIDGET(adw_preferences_dialog_get_visible_page(prefs)), "Streaming quality"));
            g_action_group_activate_action(G_ACTION_GROUP(application), "account", NULL);
            assert_account_page(dialog, TRUE);
        }
        g_action_group_activate_action(G_ACTION_GROUP(application), "preferences", NULL);
        g_assert_true(adw_application_window_get_visible_dialog(parent) == dialog);
        g_assert_cmpuint(g_list_model_get_n_items(dialogs), ==, 1);
        AdwSwitchRow *close = window_close_row(ADW_PREFERENCES_DIALOG(dialog));
        if (!i) assert_row_help(close, "Stop playback and quit when the main window closes.");
        g_assert_true(adw_switch_row_get_active(close));
        AdwComboRow *row = ADW_COMBO_ROW(preference_row(prefs, "appearance", "Style", "color_style", "Color style"));
        g_assert_cmpuint(g_list_model_get_n_items(adw_combo_row_get_model(row)), ==, 3);
        g_assert_cmpuint(adw_combo_row_get_selected(row), ==, previous);
        if (!i) {
            g_atomic_int_set(&ui->restrict_high, TRUE);
            g_atomic_int_set(&ui->kid, TRUE);
            check_playback_quality(ADW_PREFERENCES_DIALOG(dialog), row, close, controller, path, arl);
            assert_profile_row(profile, controller, GEEZER_PROFILE_PRIVATE, FALSE);
            ++expected_checks; /* Reauthentication while Preferences is open. */
        } else adw_combo_row_set_selected(row, cases[i].choice);
        while (!gtk_widget_get_sensitive(GTK_WIDGET(row))) g_main_context_iteration(NULL, TRUE);
        AdwSwitchRow *history = history_row(prefs);
        check_history_edit(history, controller, cases[i].send_history, TRUE);
        g_assert_cmpint(adw_style_manager_get_color_scheme(manager), ==, cases[i].scheme);
        g_assert_true(adw_switch_row_get_active(close));
        g_assert_true(geezer_controller_config(controller)->quit_on_close);
        assert_saved_preferences(path, arl, "MP3_320", cases[i].key, TRUE, cases[i].send_history);
        g_assert_cmpuint(adw_combo_row_get_selected(row), ==, cases[i].choice);
        if (cases[i].choice != GEEZER_COLOR_SYSTEM) {
            AdwStyleManager *display = adw_style_manager_get_for_display(gtk_widget_get_display(GTK_WIDGET(window)));
            g_assert_cmpint(adw_style_manager_get_dark(display), ==, cases[i].choice == GEEZER_COLOR_DARK);
        } else {
            /* History fails closed; the other controls revert to their saved choices. */
            g_assert_true(g_file_set_contents(profile_path, "not a key file\n", -1, NULL));
            check_history_edit(history, controller, FALSE, FALSE);
            check_history_edit(history, controller, TRUE, FALSE);
            g_assert_true(g_file_set_contents(path, "not a key file\n", -1, NULL));
            adw_switch_row_set_active(close, FALSE);
            g_assert_false(adw_switch_row_get_active(close));
            while (!adw_switch_row_get_active(close)) g_main_context_iteration(NULL, TRUE);
            g_assert_true(geezer_controller_config(controller)->quit_on_close);
            adw_combo_row_set_selected(row, GEEZER_COLOR_LIGHT);
            while (!gtk_widget_get_sensitive(GTK_WIDGET(row))) g_main_context_iteration(NULL, TRUE);
            g_assert_cmpint(adw_style_manager_get_color_scheme(manager), ==, ADW_COLOR_SCHEME_DEFAULT);
            g_assert_cmpuint(adw_combo_row_get_selected(row), ==, GEEZER_COLOR_SYSTEM);

            AdwComboRow *quality = account_quality_row(prefs);
            assert_quality_choice(quality, GEEZER_QUALITY_320, TRUE);
            adw_combo_row_set_selected(quality, GEEZER_QUALITY_FLAC);
            g_assert_cmpuint(adw_combo_row_get_selected(quality), ==, GEEZER_QUALITY_FLAC);
            g_assert_false(gtk_widget_is_sensitive(GTK_WIDGET(quality)));
            while (!gtk_widget_is_sensitive(GTK_WIDGET(quality))) g_main_context_iteration(NULL, TRUE);
            assert_quality_choice(quality, GEEZER_QUALITY_320, TRUE);
            g_assert_cmpint(geezer_controller_effective_quality(controller), ==, GEEZER_QUALITY_128);
            g_assert_cmpstr(geezer_controller_config(controller)->quality, ==, "MP3_320");
            g_autofree gchar *contents = NULL;
            g_assert_true(g_file_get_contents(path, &contents, NULL, NULL));
            g_assert_cmpstr(contents, ==, "not a key file\n");
            g_clear_pointer(&contents, g_free);
            g_assert_true(g_file_get_contents(profile_path, &contents, NULL, NULL));
            g_assert_cmpstr(contents, ==, "not a key file\n");
        }
        g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
        g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 1);
        g_assert_nonnull(geezer_controller_current(controller));
        g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
        g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PAUSED);
        g_assert_true(adw_dialog_close(dialog));
        while (g_list_model_get_n_items(dialogs)) g_main_context_iteration(NULL, TRUE);
        g_assert_cmpuint(profile_checks, ==, expected_checks);
        previous = cases[i].choice;
    }
    g_signal_handler_disconnect(controller, handler);
}

static void test_preferences(void)
{
    if (!require_gui_display()) return;
    /* /gui/preferences is also a suite: trapping it by name would run its
     * children against the deliberately damaged global and profile files. */
    if (!g_test_subprocess()) { trap_gui_fixture_at("/gui/subprocess/preferences"); return; }
    GeezerConfig seed;
    geezer_config_init(&seed);
    seed.color_style = GEEZER_COLOR_DARK;
    seed.quit_on_close = TRUE;
    seed.queue_continuation = TRUE;
    g_assert_true(geezer_config_save(&seed, NULL));
    geezer_config_clear(&seed);
    run_display_fixture(check_preferences);
}

static void assert_listener(GeezerController *controller, const gchar *id, const gchar *arl,
                            GeezerQuality quality, gboolean send_history)
{
    GeezerConfig global;
    geezer_config_init(&global);
    g_assert_true(geezer_config_load(&global, NULL));
    g_assert_cmpstr(global.active_id, ==, id);
    geezer_config_clear(&global);
    g_assert_true(geezer_controller_authenticated(controller));
    g_assert_cmpstr(geezer_controller_account_id(controller), ==, id);
    const GeezerConfig *live = geezer_controller_config(controller);
    g_assert_cmpstr(live->active_id, ==, id);
    g_assert_true(g_strcmp0(live->arl, arl) == 0);
    g_assert_cmpstr(live->quality, ==, geezer_quality_name(quality));
    g_assert_cmpint(live->disable_listening_history, ==, !send_history);
    g_assert_cmpint(geezer_controller_effective_quality(controller), ==, quality);
    assert_saved_profile(id, arl, geezer_quality_name(quality), send_history);
}

static gboolean row_has_icon(GtkWidget *widget, const gchar *name)
{
    if (!gtk_widget_get_mapped(widget) || !gtk_widget_get_opacity(widget)) return FALSE;
    if (GTK_IS_IMAGE(widget) && !g_strcmp0(gtk_image_get_icon_name(GTK_IMAGE(widget)), name)) return TRUE;
    for (GtkWidget *child = gtk_widget_get_first_child(widget); child; child = gtk_widget_get_next_sibling(child))
        if (row_has_icon(child, name)) return TRUE;
    return FALSE;
}

static GtkWidget *other_listener_row(GtkWidget *accounts, const gchar *active, const gchar *other)
{
    GtkWidget *current = account_row(accounts, TWIN_NAME, active);
    GtkWidget *target = account_row(accounts, TWIN_NAME, other);
    g_assert_nonnull(current);
    g_assert_nonnull(target);
    g_assert_true(current != target);
    g_assert_true(row_has_icon(current, "object-select-symbolic"));
    g_assert_false(row_has_icon(target, "object-select-symbolic"));
    g_assert_true(gtk_widget_is_sensitive(target));
    return target;
}

static void remove_profile_row(GtkWindow *window, AdwPreferencesDialog *prefs, GtkWidget *row, const gchar *response);

static void connect_first_listener(AdwApplicationWindow *parent, GeezerController *controller, const gchar *a)
{
    AdwPreferencesDialog *prefs = open_preferences(parent);
    GtkEditable *entry = assert_account_page(ADW_DIALOG(prefs), FALSE);
    while (!gtk_widget_get_mapped(GTK_WIDGET(entry))) g_main_context_iteration(NULL, TRUE);
    gtk_editable_set_text(entry, a);
    g_signal_emit_by_name(account_button(GTK_WIDGET(prefs), "Save and Connect"), "clicked");
    g_autoptr(GListModel) dialogs = adw_application_window_get_dialogs(parent);
    while (g_list_model_get_n_items(dialogs) || !geezer_controller_authenticated(controller))
        g_main_context_iteration(NULL, TRUE);
    assert_listener(controller, "42", a, GEEZER_QUALITY_128, TRUE);
}

static void edit_lyrics(GeezerApplication *app, GtkWindow *window, AdwPreferencesDialog *prefs,
                        gboolean show, gboolean success)
{
    AdwSwitchRow *row = lyrics_row(prefs);
    GeezerController *controller = geezer_application_test_controller(app);
    g_assert_true(gtk_widget_is_sensitive(GTK_WIDGET(row)));
    g_assert_cmpint(adw_switch_row_get_active(row), ==, !show);
    adw_switch_row_set_active(row, show);
    g_assert_false(gtk_widget_is_sensitive(GTK_WIDGET(row)));
    g_assert_false(geezer_controller_config(controller)->show_lyrics);
    assert_lyrics_available(app, window, FALSE);
    while (!gtk_widget_is_sensitive(GTK_WIDGET(row))) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpint(adw_switch_row_get_active(row), ==, show && success);
    g_assert_cmpint(geezer_controller_config(controller)->show_lyrics, ==, show && success);
    assert_lyrics_available(app, window, show && success);
}

static gboolean capture_lyrics_link(GtkLabel *label G_GNUC_UNUSED, const gchar *uri, gboolean *opened)
{
    g_assert_cmpstr(uri, ==, "https://lrclib.net/");
    *opened = TRUE;
    return TRUE; /* Don't launch a browser from the fixture. */
}

static void check_lyrics_privacy(GeezerApplication *app, GtkWindow *window)
{
    AdwApplicationWindow *parent = ADW_APPLICATION_WINDOW(window);
    GeezerController *controller = geezer_application_test_controller(app);
    install_profile_transport(controller, TRUE);
    g_autofree gchar *a = g_strnfill(64, 'a');
    g_autofree gchar *b = g_strnfill(64, 'b');
    connect_first_listener(parent, controller, a);
    AdwPreferencesDialog *prefs = open_preferences(parent);
    GtkWidget *profile = preference_row(prefs, "account", "Privacy", "private_profile", "Private Deezer profile");
    AdwSwitchRow *lyrics = lyrics_row(prefs);
    g_assert_true(gtk_widget_get_next_sibling(GTK_WIDGET(history_row(prefs))) == profile);
    g_assert_true(gtk_widget_get_next_sibling(profile) == GTK_WIDGET(lyrics));
    GtkWidget *link = find_visible_label(GTK_WIDGET(lyrics),
        "While Lyrics is open, LRCLIB receives the artist, title, album and duration and sees your IP address.");
    g_assert_nonnull(link);
    gtk_test_widget_wait_for_draw(link);
    g_assert_true(gtk_widget_grab_focus(link));
    gboolean opened = FALSE;
    gulong handler = g_signal_connect(link, "activate-link", G_CALLBACK(capture_lyrics_link), &opened);
    g_signal_emit_by_name(link, "activate-current-link");
    g_signal_handler_disconnect(link, handler);
    g_assert_true(opened);
    g_assert_false(adw_switch_row_get_active(lyrics));

    g_autofree gchar *path = geezer_profile_path("42", NULL);
    g_autofree gchar *backup = g_strconcat(path, ".tmp", NULL);
    g_assert_cmpint(g_rename(path, backup), ==, 0);
    edit_lyrics(app, window, prefs, TRUE, FALSE);
    g_assert_cmpint(g_rename(backup, path), ==, 0);
    edit_lyrics(app, window, prefs, TRUE, TRUE);
    g_assert_null(find_named(GTK_WIDGET(window), "lyrics-pane"));
    GtkWidget *add = account_row(open_accounts(prefs), "Add account", NULL);
    submit_arl(open_arl_editor(prefs, add, TRUE), b, FALSE);
    g_signal_emit_by_name(other_listener_row(accounts_page(prefs), "42", "43"), "activated");
    wait_for_account_page(prefs);
    assert_lyrics_available(app, window, FALSE);
    edit_lyrics(app, window, prefs, TRUE, TRUE);
    g_action_group_activate_action(G_ACTION_GROUP(app), "lyrics", NULL);
    GtkWidget *toggle = find_named(GTK_WIDGET(window), "lyrics-toggle");
    g_assert_true(gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(toggle)));
    /* Renewal of an inactive listener must preserve their opt-in. */
    g_autofree gchar *renewed = g_strnfill(65, 'a');
    GtkWidget *inactive = other_listener_row(open_accounts(prefs), "43", "42");
    submit_arl(open_arl_editor(prefs, inactive, FALSE), renewed, FALSE);
    /* Both listeners opted in. Changing listeners still closes the pane. */
    g_signal_emit_by_name(other_listener_row(accounts_page(prefs), "43", "42"), "activated");
    wait_for_account_page(prefs);
    assert_lyrics_available(app, window, TRUE);
    g_assert_true(adw_switch_row_get_active(lyrics_row(prefs)));
    assert_queue_open(app, window, FALSE);
    g_assert_false(gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(toggle)));
    g_action_group_activate_action(G_ACTION_GROUP(app), "lyrics", NULL);
    g_assert_cmpint(g_rename(path, backup), ==, 0);
    edit_lyrics(app, window, prefs, FALSE, FALSE);
    assert_queue_open(app, window, FALSE);
    g_assert_cmpint(g_rename(backup, path), ==, 0);
    g_signal_emit_by_name(other_listener_row(open_accounts(prefs), "42", "43"), "activated");
    wait_for_account_page(prefs);
    assert_lyrics_available(app, window, TRUE);
    g_action_group_activate_action(G_ACTION_GROUP(app), "queue", NULL);
    edit_lyrics(app, window, prefs, FALSE, TRUE);
    assert_queue_open(app, window, TRUE);
    g_signal_emit_by_name(other_listener_row(open_accounts(prefs), "43", "42"), "activated");
    wait_for_account_page(prefs);
    assert_lyrics_available(app, window, FALSE);
    g_assert_false(adw_switch_row_get_active(lyrics_row(prefs)));
    edit_lyrics(app, window, prefs, TRUE, TRUE);
    assert_queue_open(app, window, TRUE);
    g_assert_true(adw_dialog_close(ADW_DIALOG(prefs)));
}

static void test_lyrics_privacy(void)
{
    if (!require_gui_display()) return;
    if (!g_test_subprocess()) { trap_gui_fixture(); return; }
    run_display_fixture_full(check_lyrics_privacy, TRUE);
}

static void check_failed_history_switch(GeezerApplication *app, GtkWindow *window)
{
    AdwApplicationWindow *parent = ADW_APPLICATION_WINDOW(window);
    GeezerController *controller = geezer_application_test_controller(app);
    install_profile_transport(controller, TRUE);
    g_autofree gchar *a = g_strnfill(64, 'a');
    g_autofree gchar *b = g_strnfill(64, 'b');
    connect_first_listener(parent, controller, a);
    AdwPreferencesDialog *prefs = open_preferences(parent);
    g_autofree gchar *path = geezer_profile_path("42", NULL);
    g_autofree gchar *backup = g_strconcat(path, ".tmp", NULL);
    g_assert_cmpint(g_rename(path, backup), ==, 0);
    g_assert_true(g_file_set_contents(path, "not a key file\n", -1, NULL));
    check_history_edit(history_row(prefs), controller, FALSE, FALSE);
    g_assert_cmpint(g_rename(backup, path), ==, 0);
    GtkWidget *add = account_row(open_accounts(prefs), "Add account", NULL);
    submit_arl(open_arl_editor(prefs, add, TRUE), b, FALSE);
    for (guint round = 0; round < 2; ++round) {
        GtkWidget *accounts = round ? open_accounts(prefs) : accounts_page(prefs);
        g_signal_emit_by_name(other_listener_row(accounts, "42", "43"), "activated");
        wait_for_account_page(prefs);
        assert_listener(controller, "43", b, GEEZER_QUALITY_128, TRUE);
        g_signal_emit_by_name(other_listener_row(open_accounts(prefs), "43", "42"), "activated");
        wait_for_account_page(prefs);
        if (!round) {
            assert_saved_profile("42", a, "MP3_128", TRUE);
            g_assert_true(geezer_controller_config(controller)->disable_listening_history);
            check_history_edit(history_row(prefs), controller, TRUE, TRUE);
        } else assert_listener(controller, "42", a, GEEZER_QUALITY_128, TRUE);
    }
    g_assert_true(adw_dialog_close(ADW_DIALOG(prefs)));
}

static void test_failed_history_switch(void)
{
    if (!require_gui_display()) return;
    if (!g_test_subprocess()) { trap_gui_fixture(); return; }
    run_display_fixture_full(check_failed_history_switch, TRUE);
}

static void check_multi_account(GeezerApplication *app, GtkWindow *window)
{
    AdwApplicationWindow *parent = ADW_APPLICATION_WINDOW(window);
    GeezerController *controller = geezer_application_test_controller(app);
    ProfileUi *ui = install_profile_transport(controller, TRUE);
    g_autofree gchar *a = g_strnfill(64, 'a');
    g_autofree gchar *b = g_strnfill(64, 'b');
    g_autofree gchar *renewed = g_strnfill(64, 'c');
    connect_first_listener(parent, controller, a);
    g_autoptr(GListModel) dialogs = adw_application_window_get_dialogs(parent);
    g_assert_true(gtk_widget_activate_action(GTK_WIDGET(window), "app.account", NULL));
    AdwPreferencesDialog *prefs = ADW_PREFERENCES_DIALOG(adw_application_window_get_visible_dialog(parent));
    assert_account_page(ADW_DIALOG(prefs), TRUE);
    edit_first_profile(prefs, controller, GEEZER_QUALITY_320);
    edit_lyrics(app, window, prefs, TRUE, TRUE);
    geezer_controller_set_volume(controller, 0.37);
    play_fixture_track(controller);
    guint64 serial = geezer_controller_current(controller)->serial;
    guint64 revision = geezer_controller_queue_revision(controller);
    gint64 position = geezer_controller_position(controller);

    GtkWidget *accounts = open_accounts(prefs);
    GtkWidget *add = account_row(accounts, "Add account", NULL);
    g_assert_nonnull(add);
    g_assert_true(row_has_icon(add, "list-add-symbolic"));
    submit_arl(open_arl_editor(prefs, add, TRUE), b, FALSE);
    accounts = accounts_page(prefs);
    assert_listener(controller, "42", a, GEEZER_QUALITY_320, FALSE);
    assert_saved_profile("43", b, "MP3_128", TRUE);
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PLAYING);
    g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);

    /* The new cookie also verifies as 43. Add must not replace the original;
     * only Change ARL on that row, with a matching verified ID, may do so. */
    add = account_row(accounts, "Add account", NULL);
    submit_arl(open_arl_editor(prefs, add, TRUE), renewed, TRUE);
    assert_saved_profile("43", b, "MP3_128", TRUE);
    g_assert_true(adw_preferences_dialog_pop_subpage(prefs));
    GtkWidget *target = other_listener_row(accounts_page(prefs), "42", "43");
    GtkEditable *entry = open_arl_editor(prefs, target, FALSE);
    submit_arl(entry, a, TRUE);
    assert_saved_profile("43", b, "MP3_128", TRUE);
    submit_arl(entry, renewed, FALSE);
    accounts_page(prefs);
    assert_saved_profile("43", renewed, "MP3_128", TRUE);
    assert_listener(controller, "42", a, GEEZER_QUALITY_320, FALSE);
    g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
    g_assert_nonnull(geezer_controller_current(controller));
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PLAYING);
    while (geezer_controller_position(controller) <= position) g_main_context_iteration(NULL, TRUE);

    g_assert_true(adw_dialog_close(ADW_DIALOG(prefs)));
    while (g_list_model_get_n_items(dialogs)) g_main_context_iteration(NULL, TRUE);
    g_assert_true(gtk_widget_activate_action(GTK_WIDGET(window), "app.account", NULL));
    g_assert_null(adw_application_window_get_visible_dialog(parent));
    GtkWidget *manage;
    while (!(manage = find_label_if(GTK_WIDGET(window), "Manage accounts", gtk_widget_get_mapped)))
        g_main_context_iteration(NULL, TRUE);
    g_autoptr(GtkWidget) popup = g_object_ref(gtk_widget_get_ancestor(manage, GTK_TYPE_POPOVER));
    gtk_popover_popdown(GTK_POPOVER(popup));
    while (gtk_widget_get_mapped(popup)) g_main_context_iteration(NULL, TRUE);

    playlist_queue_button(app, window);
    g_signal_emit_by_name(find_named(GTK_WIDGET(window), "queue-find-button"), "clicked");
    GtkEditable *filter = GTK_EDITABLE(find_named(GTK_WIDGET(window), "queue-find-entry"));
    gtk_editable_set_text(filter, "fixture");
    prefs = open_preferences(parent);
    assert_account_page(ADW_DIALOG(prefs), TRUE);
    target = other_listener_row(open_accounts(prefs), "42", "43");
    /* First fail verification, then fail the save after verification. The
     * first must never pause A; the second must resume A without replacing it. */
    g_autofree gchar *blocked = g_build_filename(test_home, "state", "geezer", "42.json", NULL);
    for (guint step = 0; step < 2; ++step) {
        g_atomic_int_set(&ui->reject_second, step == 0);
        if (step) g_assert_cmpint(g_mkdir_with_parents(blocked, 0700), ==, 0);
        g_signal_emit_by_name(target, "activated");
        g_assert_false(gtk_widget_is_sensitive(target));
        while (!gtk_widget_is_sensitive(target)) g_main_context_iteration(NULL, TRUE);
        g_assert_true(gtk_widget_get_mapped(target));
        assert_listener(controller, "42", a, GEEZER_QUALITY_320, FALSE);
        g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
        g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PLAYING);
        if (step) g_assert_cmpint(g_rmdir(blocked), ==, 0);
        else g_assert_false(g_file_test(blocked, G_FILE_TEST_EXISTS));
        g_assert_cmpstr(gtk_editable_get_text(filter), ==, "fixture");
    }
    g_signal_emit_by_name(target, "activated");
    wait_for_account_page(prefs);
    assert_listener(controller, "43", renewed, GEEZER_QUALITY_128, TRUE);
    g_assert_cmpstr(gtk_editable_get_text(filter), ==, "");
    assert_quality_choice(account_quality_row(prefs), GEEZER_QUALITY_128, FALSE);
    g_assert_true(adw_switch_row_get_active(history_row(prefs)));
    g_assert_true(geezer_controller_quality_limits(controller) & (1u << GEEZER_QUALITY_320));
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 0);
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_STOPPED);
    g_assert_cmpfloat_with_epsilon(geezer_player_get_volume(geezer_controller_player(controller)), 0.37, 0.0001);
    GeezerSession *saved = load_saved_session("42");
    g_assert_cmpuint(saved->items->len, ==, 1);
    g_assert_cmpuint(saved->cursor, ==, 0);
    GeezerSessionItem *item = g_ptr_array_index(saved->items, saved->cursor);
    g_assert_cmpstr(item->id, ==, "123456");
    g_assert_cmpuint(item->serial, ==, serial);
    g_assert_true(saved->resumable);
    gint64 bookmark = saved->position_us;
    g_assert_cmpint(bookmark, >, position);
    geezer_session_free(saved);

    /* Queue without playing: B has history enabled and must never report A. */
    const gchar *paths[] = {"/track/123457"};
    g_assert_true(geezer_controller_queue_paths(controller, paths, 1, GEEZER_QUEUE_NEXT));
    while (!geezer_controller_queue(controller)->len) g_main_context_iteration(NULL, TRUE);
    target = other_listener_row(open_accounts(prefs), "43", "42");
    connect_source_audio(geezer_controller_player(controller), "restored-audio");
    g_signal_emit_by_name(target, "activated");
    wait_for_account_page(prefs);
    while (!geezer_controller_current(controller)) g_main_context_iteration(NULL, TRUE);
    assert_listener(controller, "42", a, GEEZER_QUALITY_320, FALSE);
    assert_quality_choice(account_quality_row(prefs), GEEZER_QUALITY_320, FALSE);
    g_assert_false(adw_switch_row_get_active(history_row(prefs)));
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 1);
    g_assert_cmpstr(geezer_controller_current(controller)->source_track_id, ==, "123456");
    g_assert_cmpuint(geezer_controller_current(controller)->serial, ==, serial);
    GeezerPlayer *restored = geezer_controller_player(controller);
    while (geezer_player_get_state(restored) != GEEZER_PLAYER_PAUSED || geezer_player_get_loading(restored))
        g_main_context_iteration(NULL, TRUE);
    g_assert_cmpint(geezer_controller_position(controller), ==, bookmark);
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PAUSED);
    g_assert_false(geezer_controller_active(controller));
    g_assert_cmpfloat_with_epsilon(geezer_player_get_volume(geezer_controller_player(controller)), 0.37, 0.0001);
    saved = load_saved_session("43");
    g_assert_cmpuint(saved->items->len, ==, 1);
    g_assert_cmpstr(((GeezerSessionItem *)saved->items->pdata[0])->id, ==, "123457");
    g_assert_false(saved->resumable);
    geezer_session_free(saved);

    revision = geezer_controller_queue_revision(controller);
    g_autofree gchar *new_a = g_strnfill(65, 'a');
    GtkWidget *current = account_row(open_accounts(prefs), TWIN_NAME, "42");
    submit_arl(open_arl_editor(prefs, current, FALSE), new_a, FALSE);
    accounts_page(prefs);
    assert_listener(controller, "42", new_a, GEEZER_QUALITY_320, FALSE);
    assert_lyrics_available(app, window, TRUE);
    g_assert_cmpuint(geezer_controller_queue_revision(controller), ==, revision);
    g_assert_cmpint(geezer_controller_position(controller), ==, bookmark);
    g_assert_true(adw_dialog_close(ADW_DIALOG(prefs)));
    while (g_list_model_get_n_items(dialogs)) g_main_context_iteration(NULL, TRUE);
    g_assert_true(gtk_widget_activate_action(GTK_WIDGET(window), "app.account", NULL));
    while (!(manage = find_label_if(GTK_WIDGET(window), "Manage accounts", gtk_widget_get_mapped)))
        g_main_context_iteration(NULL, TRUE);
    GtkWidget *quick = gtk_widget_get_ancestor(manage, GTK_TYPE_POPOVER);
    g_signal_emit_by_name(other_listener_row(quick, "42", "43"), "activated");
    while (g_strcmp0(geezer_controller_account_id(controller), "43")) g_main_context_iteration(NULL, TRUE);
    assert_listener(controller, "43", renewed, GEEZER_QUALITY_128, TRUE);
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 1);
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_STOPPED);
    g_assert_true(gtk_widget_activate_action(GTK_WIDGET(window), "app.account", NULL));
    while (!(manage = find_label_if(GTK_WIDGET(window), "Manage accounts", gtk_widget_get_mapped)))
        g_main_context_iteration(NULL, TRUE);
    g_signal_emit_by_name(gtk_widget_get_ancestor(manage, ADW_TYPE_ACTION_ROW), "activated");
    prefs = ADW_PREFERENCES_DIALOG(adw_application_window_get_visible_dialog(parent));
    target = other_listener_row(accounts_page(prefs), "43", "42");
    g_signal_emit_by_name(target, "activated");
    wait_for_account_page(prefs);
    geezer_controller_play(controller);
    while (geezer_controller_position(controller) <= bookmark || !geezer_controller_can_switch(controller))
        g_main_context_iteration(NULL, TRUE);
    current = account_row(open_accounts(prefs), TWIN_NAME, "42");
    remove_profile_row(window, prefs, current, "remove");
    g_assert_null(geezer_controller_account_id(controller));
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_STOPPED);
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 0);
    g_assert_false(g_file_test(blocked, G_FILE_TEST_EXISTS));
    g_assert_nonnull(account_row(accounts_page(prefs), TWIN_NAME, NULL));
    assert_saved_profile("43", renewed, "MP3_128", TRUE);
    geezer_session_free(load_saved_session("43"));
}

static void test_multi_account(void)
{
    if (!require_gui_display()) return;
    if (!g_test_subprocess()) { trap_gui_fixture(); return; }
    run_display_fixture_full(check_multi_account, TRUE);
    g_autofree gchar *removed = geezer_profile_path("42", NULL);
    g_assert_false(g_file_test(removed, G_FILE_TEST_EXISTS));
    g_assert_null(geezer_session_load("42", FALSE, NULL));
}

/* Only armed in isolated account fixtures with no outgoing queue.
 * The file sync precedes the rename; the directory sync follows it. */
enum { SYNC_NONE, SYNC_FILE, SYNC_DIRECTORY };
static gint fail_sync;

/* Stop just after staging the old queue, not at a configuration or exit sync. */
static struct stat removal_directory;
static gint hold_removal;
static enum { REMOVE_OK, REMOVE_FAIL, REMOVE_CONFLICT, REMOVE_ABSENT_FAIL, REMOVE_ABSENT_CONFLICT } removal_result;
static GAsyncQueue *removal_staged, *removal_release;

static gboolean fail_unstaged_removal(const gchar *id, GError **error)
{
    g_assert_cmpstr(id, ==, "42");
    g_async_queue_push(removal_staged, GINT_TO_POINTER(1));
    g_assert_nonnull(g_async_queue_timeout_pop(removal_release, 10 * G_USEC_PER_SEC));
    g_set_error_literal(error, G_FILE_ERROR, G_FILE_ERROR_ACCES, "Synthetic profile removal failure");
    return FALSE;
}

int __real_fsync(int fd);
int __wrap_fsync(int fd)
{
    if (g_atomic_int_get(&hold_removal)) {
        struct stat st;
        g_assert_cmpint(fstat(fd, &st), ==, 0);
        if (st.st_dev == removal_directory.st_dev && st.st_ino == removal_directory.st_ino &&
            g_atomic_int_compare_and_exchange(&hold_removal, TRUE, FALSE)) {
            g_async_queue_push(removal_staged, GINT_TO_POINTER(1));
            g_assert_nonnull(g_async_queue_timeout_pop(removal_release, 10 * G_USEC_PER_SEC));
            if (removal_result != REMOVE_OK) { errno = EIO; return -1; }
        }
    }
    if (g_atomic_int_get(&fail_sync)) {
        struct stat st;
        g_assert_cmpint(fstat(fd, &st), ==, 0);
        gint kind = S_ISDIR(st.st_mode) ? SYNC_DIRECTORY : SYNC_FILE;
        if (g_atomic_int_compare_and_exchange(&fail_sync, kind, SYNC_NONE)) {
            errno = EIO;
            return -1;
        }
    }
    return __real_fsync(fd);
}

static void expect_account_sync_warning(void)
{
    g_test_expect_message(NULL, G_LOG_LEVEL_MESSAGE, "*Account change applied*may not survive a crash*");
    g_atomic_int_set(&fail_sync, SYNC_DIRECTORY);
}

static void test_account_config_sync(void)
{
    if (!g_test_subprocess()) { trap_gui_fixture(); return; }
    g_autofree gchar *a = g_strnfill(64, 'a');
    GeezerConfig config = {.arl=a, .quality="MP3_128"};
    GeezerProfile profile = {.id="42"};
    g_autoptr(GError) error = NULL;
    expect_account_sync_warning();
    g_assert_true(geezer_profile_save(&profile, &config, FALSE, &error));
    g_assert_no_error(error);
    g_test_assert_expected_messages();
    assert_saved_profile(profile.id, a, "MP3_128", TRUE);

    g_atomic_int_set(&fail_sync, SYNC_DIRECTORY);
    g_assert_false(geezer_config_save_preference(NULL, GEEZER_PREF_STYLE, GEEZER_COLOR_DARK, NULL, &error));
    g_assert_error(error, G_FILE_ERROR, G_FILE_ERROR_IO);
    g_clear_error(&error);
    g_atomic_int_set(&fail_sync, SYNC_DIRECTORY);
    g_assert_false(geezer_config_save_preference(profile.id, GEEZER_PREF_SEND_LISTENING_HISTORY, FALSE, NULL, &error));
    g_assert_error(error, G_FILE_ERROR, G_FILE_ERROR_IO);
    g_clear_error(&error);

    expect_account_sync_warning();
    g_assert_true(geezer_profile_remove(profile.id, &error));
    g_assert_no_error(error);
    g_test_assert_expected_messages();
    g_autofree gchar *path = geezer_profile_path(profile.id, NULL);
    g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
}

static void test_account_switch_sync(void)
{
    if (!g_test_subprocess()) { trap_gui_fixture(); return; }
    g_autofree gchar *a = g_strnfill(64, 'a');
    g_autofree gchar *b = g_strnfill(64, 'b');
    GeezerConfig first = {.active_id="42", .arl=a, .quality="MP3_128"};
    GeezerConfig second = {.active_id="43", .arl=b, .quality="MP3_128"};
    g_assert_true(geezer_profile_save(&(GeezerProfile){.id="42"}, &first, FALSE, NULL));
    g_assert_true(geezer_profile_save(&(GeezerProfile){.id="43"}, &second, FALSE, NULL));
    g_assert_true(geezer_config_select("42", NULL));
    g_autoptr(GPtrArray) profiles = geezer_profiles_load(NULL);
    g_autoptr(GeezerController) controller = geezer_controller_new(&first, TRUE, NULL);
    g_assert_nonnull(controller);
    install_profile_transport(controller, TRUE);
    geezer_controller_activate_account(controller, &first, TWIN_NAME, NULL, 0);
    for (gint failure = SYNC_FILE; failure <= SYNC_DIRECTORY; ++failure) {
        g_assert_false(geezer_controller_has_session(controller));
        if (failure == SYNC_DIRECTORY) expect_account_sync_warning();
        else g_atomic_int_set(&fail_sync, SYNC_FILE);
        g_autoptr(GTask) task = geezer_account_change(controller, profiles, GEEZER_ACCOUNT_SWITCH, "43", NULL);
        while (!g_task_get_completed(task)) g_main_context_iteration(NULL, TRUE);
        g_assert_cmpint(g_atomic_int_get(&fail_sync), ==, SYNC_NONE);
        g_autoptr(GError) error = NULL;
        gboolean switched = g_task_propagate_boolean(task, &error);
        if (failure == SYNC_FILE) {
            g_assert_false(switched);
            g_assert_error(error, G_FILE_ERROR, G_FILE_ERROR_IO);
            assert_listener(controller, "42", a, GEEZER_QUALITY_128, TRUE);
        } else {
            g_test_assert_expected_messages();
            assert_listener(controller, "43", b, GEEZER_QUALITY_128, TRUE);
            g_assert_no_error(error);
            g_assert_true(switched);
        }
    }
    geezer_controller_shutdown(controller);
}

static void test_account_removal_rollback(gconstpointer data)
{
    if (!g_test_subprocess()) { trap_gui_fixture(); return; }
    const gchar *id = data;
    gboolean active = !strcmp(id, "42");
    g_assert_true(geezer_config_select("42", NULL));
    GeezerConfig config = {0};
    g_assert_true(geezer_config_load(&config, NULL));
    g_autoptr(GeezerController) controller = geezer_controller_new(&config, TRUE, NULL);
    g_assert_nonnull(controller);
    geezer_config_clear(&config);
    g_autofree gchar *profile = geezer_profile_path(id, NULL);
    g_autofree gchar *directory = g_path_get_dirname(profile);
    g_assert_true(g_file_set_contents(profile, "[account]\nname=Fixture\n", -1, NULL));
    g_autoptr(GPtrArray) profiles = geezer_profiles_load(NULL);
    g_assert_cmpuint(profiles->len, ==, 1);
    GeezerSession *saved = geezer_session_new();
    saved->account_id = g_strdup(id);
    saved->shuffle = TRUE;
    g_assert_true(geezer_session_save(saved, NULL));
    geezer_session_free(saved);

    /* For the active listener, allow the global selection write but reject
     * profile removal. A directory also works when running as root. */
    gboolean blocked = active || geteuid() == 0;
    g_autofree gchar *backup = g_strconcat(profile, ".saved", NULL);
    if (blocked) {
        g_assert_cmpint(g_rename(profile, backup), ==, 0);
        g_assert_cmpint(g_mkdir(profile, 0700), ==, 0);
    } else g_assert_cmpint(g_chmod(directory, 0500), ==, 0);
    g_autoptr(GTask) task = geezer_account_change(controller, profiles, GEEZER_ACCOUNT_REMOVE, id, NULL);
    while (!g_task_get_completed(task)) g_main_context_iteration(NULL, TRUE);
    if (blocked) {
        g_assert_cmpint(g_rmdir(profile), ==, 0);
        g_assert_cmpint(g_rename(backup, profile), ==, 0);
    } else g_assert_cmpint(g_chmod(directory, 0700), ==, 0);
    g_autoptr(GError) error = NULL;
    g_assert_false(g_task_propagate_boolean(task, &error));
    g_assert_error(error, G_FILE_ERROR, (blocked ? G_FILE_ERROR_INVAL : G_FILE_ERROR_ACCES));
    g_assert_true(g_file_test(profile, G_FILE_TEST_IS_REGULAR));
    g_assert_cmpuint(profiles->len, ==, 1);
    g_assert_cmpstr(geezer_controller_config(controller)->active_id, ==, "42");
    g_assert_true(geezer_config_load(&config, NULL));
    g_assert_cmpstr(config.active_id, ==, "42");
    geezer_config_clear(&config);
    saved = load_saved_session(id);
    g_assert_true(saved->shuffle);
    geezer_session_free(saved);
}

static gint offline_attempts;
static int offline_transport(void *data G_GNUC_UNUSED, const char *url, const char *json G_GNUC_UNUSED,
                             const char *cookie, unsigned char **out, size_t *length,
                             char *error G_GNUC_UNUSED, size_t size G_GNUC_UNUSED)
{
    const char *reply = empty_library_reply(url);
    if (strstr(url, "method=deezer.getUserData&")) {
        g_assert_nonnull(strstr(cookie, "arl=aaaa")); /* Never try the second account. */
        g_atomic_int_inc(&offline_attempts);
        reply = "{\"results\":{\"USER\":{\"USER_ID\":0}}}";
    }
    g_assert_nonnull(reply);
    *out = (unsigned char *)g_strdup(reply);
    *length = strlen(reply);
    return 0;
}

static void install_offline(GeezerApplication *app, const gchar *name G_GNUC_UNUSED, gpointer unused G_GNUC_UNUSED)
{
    geezer_controller_test_set_transport(geezer_application_test_controller(app), offline_transport, NULL);
}

static void request_profile_removal(GtkWindow *window, GtkWidget *row, const gchar *response)
{
    GtkMenuButton *button = GTK_MENU_BUTTON(find_widget(row, GTK_TYPE_MENU_BUTTON));
    gtk_menu_button_popup(button);
    GtkWidget *menu = GTK_WIDGET(gtk_menu_button_get_popover(button));
    while (!gtk_widget_get_mapped(menu)) g_main_context_iteration(NULL, TRUE);
    g_assert_true(gtk_widget_activate(mapped_menu_item(menu, "Remove from Geezer")));
    AdwDialog *dialog;
    while (!ADW_IS_ALERT_DIALOG(dialog = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window))))
        g_main_context_iteration(NULL, TRUE);
    g_assert_cmpstr(adw_alert_dialog_get_heading(ADW_ALERT_DIALOG(dialog)), ==, "Remove from Geezer?");
    click_response(window, ADW_ALERT_DIALOG(dialog), response);
}

static void remove_profile_row(GtkWindow *window, AdwPreferencesDialog *prefs, GtkWidget *row, const gchar *response)
{
    request_profile_removal(window, row, response);
    while (!gtk_widget_get_sensitive(GTK_WIDGET(prefs))) g_main_context_iteration(NULL, TRUE);
}

static void quit_during_removal(GeezerApplication *app, GtkWindow *window)
{
    AdwApplicationWindow *parent = ADW_APPLICATION_WINDOW(window);
    GeezerController *controller = geezer_application_test_controller(app);
    install_profile_transport(controller, TRUE);
    g_autofree gchar *arl = g_strnfill(64, 'a');
    connect_first_listener(parent, controller, arl);
    geezer_controller_set_send_listening_history(controller, FALSE);
    gboolean absent = removal_result == REMOVE_ABSENT_FAIL || removal_result == REMOVE_ABSENT_CONFLICT;
    if (!absent) {
        GeezerSession *old = geezer_session_new();
        old->account_id = g_strdup("42");
        g_assert_true(geezer_session_save(old, NULL));
        geezer_session_free(old);
    }
    play_fixture_track(controller);
    while (!geezer_controller_can_switch(controller)) g_main_context_iteration(NULL, TRUE);
    AdwPreferencesDialog *prefs = open_preferences(parent);
    GtkWidget *row = account_row(open_accounts(prefs), TWIN_NAME, NULL);
    g_assert_nonnull(row);
    if (absent) {
        /* With nothing to stage there is no directory sync before profile removal. */
        geezer_account_test_set_remove_profile(fail_unstaged_removal);
    } else {
        g_autofree gchar *state = g_build_filename(test_home, "state", "geezer", NULL);
        g_assert_cmpint(g_stat(state, &removal_directory), ==, 0);
        g_atomic_int_set(&hold_removal, TRUE);
    }
    request_profile_removal(window, row, "remove");
    g_assert_nonnull(g_async_queue_timeout_pop(removal_staged, 5 * G_USEC_PER_SEC));
    g_assert_false(geezer_controller_can_switch(controller));
    g_autoptr(GError) error = NULL;
    g_assert_null(geezer_session_load("42", FALSE, &error));
    g_assert_no_error(error);
    g_action_group_activate_action(G_ACTION_GROUP(app), "quit", NULL);
    g_assert_false(gtk_widget_get_visible(GTK_WIDGET(window)));
    if (removal_result == REMOVE_CONFLICT || removal_result == REMOVE_ABSENT_CONFLICT) {
        /* Neither rollback nor the exit save may replace a newer file. */
        GeezerSession *newer = geezer_session_new();
        newer->account_id = g_strdup("42");
        GeezerSessionItem *item = g_new0(GeezerSessionItem, 1);
        item->id = g_strdup("123457");
        item->serial = 7;
        g_ptr_array_add(newer->items, item);
        g_assert_true(geezer_session_save(newer, NULL));
        geezer_session_free(newer);
    }
    g_async_queue_push(removal_release, GINT_TO_POINTER(1));
}

static void test_quit_during_removal(gconstpointer data)
{
    if (!require_gui_display()) return;
    if (!g_test_subprocess()) { trap_gui_fixture(); return; }
    removal_result = GPOINTER_TO_INT(data);
    removal_staged = g_async_queue_new();
    removal_release = g_async_queue_new();
    run_display_fixture_full(quit_during_removal, TRUE);
    g_async_queue_unref(removal_staged);
    g_async_queue_unref(removal_release);
    GeezerConfig global = {0};
    g_assert_true(geezer_config_load(&global, NULL));
    g_assert_cmpstr(global.active_id, ==, removal_result == REMOVE_OK ? "" : "42");
    geezer_config_clear(&global);
    g_autofree gchar *profile = geezer_profile_path("42", NULL);
    if (removal_result == REMOVE_OK) {
        g_assert_false(g_file_test(profile, G_FILE_TEST_EXISTS));
        g_autoptr(GError) error = NULL;
        g_assert_null(geezer_session_load("42", FALSE, &error));
        g_assert_no_error(error);
        return;
    }
    g_assert_true(g_file_test(profile, G_FILE_TEST_IS_REGULAR));
    GeezerSession *saved = load_saved_session("42");
    g_assert_cmpuint(saved->items->len, ==, 1);
    GeezerSessionItem *item = saved->items->pdata[0];
    if (removal_result == REMOVE_CONFLICT || removal_result == REMOVE_ABSENT_CONFLICT) {
        g_assert_cmpstr(item->id, ==, "123457");
        g_assert_cmpuint(item->serial, ==, 7);
    } else {
        g_assert_cmpstr(item->id, ==, "123456");
        g_assert_cmpuint(saved->cursor, ==, 0);
        g_assert_true(saved->resumable);
        g_assert_cmpint(saved->position_us, >, 0);
    }
    geezer_session_free(saved);
}

static void check_offline_accounts(GeezerApplication *app, GtkWindow *window)
{
    GeezerController *controller = geezer_application_test_controller(app);
    g_assert_cmpint(g_atomic_int_get(&offline_attempts), ==, 1);
    g_assert_false(geezer_controller_authenticated(controller));
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 0);
    AdwPreferencesDialog *prefs = open_preferences(ADW_APPLICATION_WINDOW(window));
    GtkWidget *accounts = open_accounts(prefs);
    GtkWidget *row = account_row(accounts, "First", NULL);
    g_assert_nonnull(row);
    g_assert_false(row_has_icon(row, "object-select-symbolic"));
    g_signal_emit_by_name(row, "activated"); /* Explicit retry. */
    while (!gtk_widget_is_sensitive(row)) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpint(g_atomic_int_get(&offline_attempts), ==, 2);
    remove_profile_row(window, prefs, row, "cancel");
    g_autofree gchar *first = geezer_profile_path("42", NULL);
    g_assert_true(g_file_test(first, G_FILE_TEST_IS_REGULAR));
    geezer_session_free(load_saved_session("42"));
    remove_profile_row(window, prefs, row, "remove");
    g_assert_false(g_file_test(first, G_FILE_TEST_EXISTS));
    g_assert_null(geezer_session_load("42", FALSE, NULL));
    GeezerConfig config = {0};
    g_assert_true(geezer_config_load(&config, NULL));
    g_assert_cmpstr(config.active_id, ==, "");
    geezer_config_clear(&config);
    g_assert_false(geezer_controller_authenticated(controller));
    geezer_session_free(load_saved_session("43"));
    row = account_row(accounts_page(prefs), "Second", NULL);
    g_assert_nonnull(row);
    remove_profile_row(window, prefs, row, "remove");
    while (!find_label_if(GTK_WIDGET(prefs), "Save and Connect", gtk_widget_get_mapped))
        g_main_context_iteration(NULL, TRUE);
    assert_account_page(ADW_DIALOG(prefs), FALSE);
    g_assert_cmpint(g_atomic_int_get(&offline_attempts), ==, 2);
    g_assert_true(adw_dialog_close(ADW_DIALOG(prefs)));
}

static void test_offline_accounts(void)
{
    if (!require_gui_display()) return;
    if (!g_test_subprocess()) { trap_gui_fixture(); return; }
    GeezerProfile profiles[] = {{.id="42", .name="First"}, {.id="43", .name="Second"}};
    for (guint i = 0; i < G_N_ELEMENTS(profiles); ++i) {
        GeezerConfig config = {.arl=g_strnfill(64, 'a' + i), .quality=g_strdup("MP3_128")};
        g_assert_true(geezer_profile_save(&profiles[i], &config, FALSE, NULL));
        geezer_config_clear(&config);
        GeezerSession *saved = geezer_session_new();
        saved->account_id = g_strdup(profiles[i].id);
        g_assert_true(geezer_session_save(saved, NULL));
        geezer_session_free(saved);
    }
    g_assert_true(geezer_config_select("42", NULL));
    g_autoptr(GeezerApplication) app = new_window_fixture();
    g_signal_connect(app, "action-added::play-pause", G_CALLBACK(install_offline), NULL);
    DisplayFixture fixture = {.check=check_offline_accounts, .quit_action=TRUE};
    g_signal_connect_after(app, "activate", G_CALLBACK(drive_display_fixture), &fixture);
    gchar *args[] = {"geezer-offline-test", NULL};
    g_assert_cmpint(g_application_run(G_APPLICATION(app), 1, args), ==, 0);
    g_assert_true(fixture.completed);
    g_autoptr(GPtrArray) remaining = geezer_profiles_load(NULL);
    g_assert_cmpuint(remaining->len, ==, 0);
    g_assert_null(geezer_session_load("42", FALSE, NULL));
    g_assert_null(geezer_session_load("43", FALSE, NULL));
}

typedef struct {
    AdwSwitchRow *enabled;
    AdwComboRow *preset;
    AdwSpinRow *preamp;
    GtkScale *bands[GEEZER_EQ_BANDS];
    GtkMenuButton *actions;
} EqEditor;

/* Hiding an ancestor or removing the editor are both valid. Reacquire the
 * borrowed controls after each toggle, and look only on the visible Playback page. */
static GtkWidget *eq_control(GtkWidget *page, const gchar *name, GType type, gboolean shown)
{
    GtkWidget *widget = find_named(page, name);
    if (widget) g_assert_true(G_TYPE_CHECK_INSTANCE_TYPE(widget, type));
    if ((widget && gtk_widget_get_mapped(widget)) != shown)
        g_test_message("%s expected %s; widget %s", name, shown ? "mapped" : "hidden", widget ? "found" : "absent");
    g_assert_cmpint(widget && gtk_widget_get_mapped(widget), ==, shown);
    return shown ? widget : NULL;
}

static EqEditor read_eq_editor_with_named(AdwPreferencesDialog *prefs, gboolean enabled, guint n_named)
{
    g_assert_cmpstr(adw_preferences_dialog_get_visible_page_name(prefs), ==, "playback");
    GtkWidget *page = GTK_WIDGET(adw_preferences_dialog_get_visible_page(prefs));
    gtk_test_widget_wait_for_draw(page);
    EqEditor editor = {.enabled=ADW_SWITCH_ROW(eq_control(page, "eq-enabled", ADW_TYPE_SWITCH_ROW, TRUE)),
        .preset=ADW_COMBO_ROW(eq_control(page, "eq-preset", ADW_TYPE_COMBO_ROW, enabled)),
        .preamp=ADW_SPIN_ROW(eq_control(page, "eq-preamp", ADW_TYPE_SPIN_ROW, enabled)),
        .actions=GTK_MENU_BUTTON(eq_control(page, "eq-preset-actions", GTK_TYPE_MENU_BUTTON, enabled))};
    g_assert_cmpint(adw_switch_row_get_active(editor.enabled), ==, enabled);
    if (enabled) {
        g_assert_true(gtk_widget_is_sensitive(GTK_WIDGET(editor.preset)));
        g_assert_true(gtk_widget_is_sensitive(GTK_WIDGET(editor.preamp)));
        GtkAdjustment *range = adw_spin_row_get_adjustment(editor.preamp);
        g_assert_cmpfloat(gtk_adjustment_get_lower(range), ==, -12.0);
        g_assert_cmpfloat(gtk_adjustment_get_upper(range), ==, 0.0);
        g_assert_cmpfloat(gtk_adjustment_get_step_increment(range), ==, 0.1);
        g_assert_cmpuint(adw_spin_row_get_digits(editor.preamp), ==, 1);
        g_assert_true(gtk_widget_is_ancestor(GTK_WIDGET(editor.actions), GTK_WIDGET(editor.preset)));
        g_assert_true(gtk_widget_is_sensitive(GTK_WIDGET(editor.actions)));
        gtk_test_accessible_assert_property(editor.actions, GTK_ACCESSIBLE_PROPERTY_LABEL, "Preset actions");
        g_assert_cmpuint(g_list_model_get_n_items(adw_combo_row_get_model(editor.preset)), ==, GEEZER_EQ_COUNT + n_named);
    }
    for (guint i = 0; i < G_N_ELEMENTS(editor.bands); ++i) {
        g_autofree gchar *name = g_strdup_printf("eq-band-%u", i);
        editor.bands[i] = GTK_SCALE(eq_control(page, name, GTK_TYPE_SCALE, enabled));
    }
    return editor;
}

static EqEditor read_eq_editor(AdwPreferencesDialog *prefs, gboolean enabled)
{ return read_eq_editor_with_named(prefs, enabled, 0); }

static void assert_eq_editor(const EqEditor *editor, GeezerPlayer *player, gboolean enabled,
                             guint preset, const gdouble *expected)
{
    GeezerEqualiser state = geezer_player_get_equaliser(player);
    g_assert_cmpint(state.enabled, ==, enabled);
    g_assert_cmpint(state.preset, ==, preset);
    g_assert_cmpint(adw_switch_row_get_active(editor->enabled), ==, enabled);
    if (enabled) {
        g_assert_cmpuint(adw_combo_row_get_selected(editor->preset), ==, preset);
        g_assert_cmpfloat_with_epsilon(adw_spin_row_get_value(editor->preamp), geezer_equaliser_preamp(&state), 1e-9);
    }
    const gdouble *selected = geezer_equaliser_bands(&state);
    for (guint i = 0; i < G_N_ELEMENTS(editor->bands); ++i) {
        g_assert_cmpfloat(selected[i], ==, expected[i]);
        if (enabled) {
            g_assert_cmpfloat(gtk_range_get_value(GTK_RANGE(editor->bands[i])), ==, expected[i]);
            gchar db[32];
            g_snprintf(db, sizeof db, "%s%.1f dB", expected[i] < 0 ? "−" : expected[i] > 0 ? "+" : "", fabs(expected[i]));
            gtk_test_accessible_assert_property(editor->bands[i], GTK_ACCESSIBLE_PROPERTY_VALUE_TEXT, db);
        }
    }
}

/* At the band centre, only the solid trace moves with the preamp.
 * The dashed reference remains visible even if the solid trace is clipped. */
static void check_eq_plot(const EqEditor *editor, double gain, double preamp)
{
    GtkWidget *band = GTK_WIDGET(editor->bands[4]);
    GtkWidget *grid = gtk_widget_get_ancestor(band, GTK_TYPE_GRID);
    GtkWidget *overlay = gtk_widget_get_parent(grid);
    g_assert_true(GTK_IS_OVERLAY(overlay));
    GtkWidget *plot = gtk_overlay_get_child(GTK_OVERLAY(overlay));
    g_assert_true(GTK_IS_DRAWING_AREA(plot));
    g_assert_false(gtk_widget_get_can_target(plot));
    gtk_test_widget_wait_for_draw(plot);
    if (!adw_style_manager_get_high_contrast(adw_style_manager_get_for_display(gtk_widget_get_display(plot)))) {
        GdkRGBA ink;
        gtk_widget_get_color(plot, &ink);
        g_assert_true(ink.red > ink.green && ink.green > ink.blue); /* App-specific orange. */
    }
    int width = gtk_widget_get_width(plot), height = gtk_widget_get_height(plot);
    g_assert_cmpint(width, ==, gtk_widget_get_width(grid));
    GtkSnapshot *snapshot = gtk_snapshot_new();
    gtk_widget_snapshot_child(overlay, plot, snapshot);
    g_autoptr(GskRenderNode) node = gtk_snapshot_free_to_node(snapshot);
    g_assert_nonnull(node);
    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_A8, width, height);
    cairo_t *cr = cairo_create(surface);
    gsk_render_node_draw(node, cr);
    cairo_destroy(cr);
    cairo_surface_flush(surface);

    GdkRectangle rect;
    gtk_range_get_range_rect(GTK_RANGE(band), &rect);
    graphene_point_t centre;
    g_assert_true(gtk_widget_compute_point(band, plot,
        &GRAPHENE_POINT_INIT(rect.x + rect.width / 2., rect.y + rect.height / 2.), &centre));
    double scale = (rect.height - rect.width) / 18.;
    int dashed = 0;
    for (int x = (int)centre.x - 5; x < (int)centre.x + 5; x++) {
        gboolean solid = FALSE, second = FALSE;
        for (int y = 0; y < height; y++) {
            guint8 alpha = cairo_image_surface_get_data(surface)[y * cairo_image_surface_get_stride(surface) + x];
            if (alpha <= 50) continue; /* Exclude the faint zero reference. */
            double db = (centre.y - y - 0.5) / scale;
            if (fabs(db - gain - preamp) < 0.8) solid = TRUE;
            else {
                g_assert_true(preamp < 0 && fabs(db - gain) < 0.8);
                second = TRUE;
            }
        }
        g_assert_cmpint(solid, ==, gain + preamp >= -9);
        dashed += second;
    }
    g_assert_cmpint(dashed, <, 10);
    g_assert_cmpint(dashed > 0, ==, preamp < 0);
    cairo_surface_destroy(surface);
}

static void check_eq_bands(const EqEditor *editor)
{
    GtkWidget *page = gtk_widget_get_ancestor(GTK_WIDGET(editor->enabled), ADW_TYPE_PREFERENCES_PAGE);
    g_assert_cmpint(gtk_widget_get_width(page), >, 0);
    g_assert_cmpint(gtk_widget_get_width(page), <=, 360);
    GtkWidget *grid = gtk_widget_get_ancestor(GTK_WIDGET(editor->bands[0]), GTK_TYPE_GRID);
    g_assert_true(GTK_IS_GRID(grid) && gtk_grid_get_column_homogeneous(GTK_GRID(grid)));
    GtkWidget *strip = gtk_widget_get_ancestor(grid, GTK_TYPE_SCROLLED_WINDOW);
    graphene_rect_t previous;
    g_assert_true(gtk_widget_compute_bounds(strip, GTK_WIDGET(editor->preamp), &previous));
    g_assert_cmpfloat(previous.origin.y + previous.size.height, <=, 0);
    GtkPolicyType horizontal, vertical;
    gtk_scrolled_window_get_policy(GTK_SCROLLED_WINDOW(strip), &horizontal, &vertical);
    g_assert_cmpint(horizontal, ==, GTK_POLICY_AUTOMATIC);
    g_assert_cmpint(vertical, ==, GTK_POLICY_NEVER);
    for (guint i = 0; i < G_N_ELEMENTS(editor->bands); ++i) {
        GtkWidget *band = GTK_WIDGET(editor->bands[i]);
        GtkAdjustment *range = gtk_range_get_adjustment(GTK_RANGE(band));
        g_assert_cmpint(gtk_orientable_get_orientation(GTK_ORIENTABLE(band)), ==, GTK_ORIENTATION_VERTICAL);
        g_assert_cmpfloat(gtk_adjustment_get_lower(range), ==, -9.0);
        g_assert_cmpfloat(gtk_adjustment_get_upper(range), ==, 9.0);
        g_assert_cmpfloat(gtk_adjustment_get_step_increment(range), ==, 0.1);
        gtk_test_accessible_assert_role(band, GTK_ACCESSIBLE_ROLE_SLIDER);
        gtk_test_accessible_assert_property(band, GTK_ACCESSIBLE_PROPERTY_VALUE_MIN, -9.0);
        gtk_test_accessible_assert_property(band, GTK_ACCESSIBLE_PROPERTY_VALUE_MAX, 9.0);
        g_assert_true(gtk_test_accessible_has_property(GTK_ACCESSIBLE(band), GTK_ACCESSIBLE_PROPERTY_LABEL) ||
                      gtk_test_accessible_has_relation(GTK_ACCESSIBLE(band), GTK_ACCESSIBLE_RELATION_LABELLED_BY));
        g_autoptr(GListModel) controllers = gtk_widget_observe_controllers(band);
        for (guint j = 0; j < g_list_model_get_n_items(controllers); ++j) {
            g_autoptr(GtkEventController) controller = g_list_model_get_item(controllers, j);
            if (!GTK_IS_EVENT_CONTROLLER_SCROLL(controller) ||
                gtk_event_controller_get_propagation_phase(controller) == GTK_PHASE_NONE) continue;
            GtkEventControllerScrollFlags flags = gtk_event_controller_scroll_get_flags(GTK_EVENT_CONTROLLER_SCROLL(controller));
            g_assert_cmpuint(flags & GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES, ==, 0);
        }
        /* A viewport-relative x can repeat as focus scrolls new bands into view.
         * Compare unscrolled allocations, including columns outside the viewport. */
        graphene_rect_t bounds;
        g_assert_true(gtk_widget_is_ancestor(band, grid));
        g_assert_true(gtk_widget_compute_bounds(band, grid, &bounds));
        g_assert_cmpfloat(bounds.size.height, >, 0);
        g_assert_cmpfloat(bounds.size.width, >, 0);
        if (i) {
            g_assert_cmpfloat_with_epsilon(bounds.origin.y, previous.origin.y, 1.0);
            if (gtk_widget_get_direction(grid) == GTK_TEXT_DIR_RTL)
                g_assert_cmpfloat(bounds.origin.x + bounds.size.width, <=, previous.origin.x + 1);
            else g_assert_cmpfloat(bounds.origin.x, >=, previous.origin.x + previous.size.width - 1);
        }
        previous = bounds;
        if (!i) g_assert_true(gtk_widget_grab_focus(band));
        else g_assert_true(gtk_widget_child_focus(grid, GTK_DIR_TAB_FORWARD));
        g_assert_true(gtk_root_get_focus(gtk_widget_get_root(page)) == band);
        /* Separately, Tab should reveal the focused scale without pointer input. */
        gint64 deadline = g_get_monotonic_time() + G_TIME_SPAN_SECOND;
        do {
            gtk_test_widget_wait_for_draw(page);
            g_assert_true(gtk_widget_compute_bounds(band, strip, &bounds));
            if (bounds.origin.x >= -1 && bounds.origin.x + bounds.size.width <= gtk_widget_get_width(strip) + 1) break;
        } while (g_get_monotonic_time() < deadline);
        g_assert_cmpfloat(bounds.origin.x, >=, -1);
        g_assert_cmpfloat(bounds.origin.x + bounds.size.width, <=, gtk_widget_get_width(strip) + 1);
    }
}

static AdwPreferencesDialog *open_preferences(AdwApplicationWindow *parent)
{
    g_autoptr(GListModel) dialogs = adw_application_window_get_dialogs(parent);
    while (g_list_model_get_n_items(dialogs)) g_main_context_iteration(NULL, TRUE);
    g_assert_true(gtk_widget_activate_action(GTK_WIDGET(parent), "app.preferences", NULL));
    AdwDialog *dialog = adw_application_window_get_visible_dialog(parent);
    g_assert_true(ADW_IS_PREFERENCES_DIALOG(dialog));
    return ADW_PREFERENCES_DIALOG(dialog);
}

static void check_pending_preference(GeezerApplication *app, GtkWindow *window)
{
    AdwApplicationWindow *parent = ADW_APPLICATION_WINDOW(window);
    GeezerController *controller = geezer_application_test_controller(app);
    AdwPreferencesDialog *dialog = open_preferences(parent);
    AdwSwitchRow *row = window_close_row(dialog);
    g_assert_false(adw_switch_row_get_active(row));

    /* Hold just the save's GTask delivery while GTK closes and reopens the
     * dialog on its usual context. No assumptions about filesystem speed. */
    g_autoptr(GMainContext) delivery = g_main_context_new();
    g_main_context_push_thread_default(delivery);
    adw_switch_row_set_active(row, TRUE);
    g_main_context_pop_thread_default(delivery);
    g_assert_true(adw_dialog_close(ADW_DIALOG(dialog)));
    dialog = open_preferences(parent);
    row = window_close_row(dialog);
    g_assert_true(adw_switch_row_get_active(row));
    g_assert_false(gtk_widget_get_sensitive(GTK_WIDGET(row)));
    g_assert_false(geezer_controller_config(controller)->quit_on_close);
    while (!gtk_widget_get_sensitive(GTK_WIDGET(row))) g_main_context_iteration(delivery, TRUE);
    g_assert_true(geezer_controller_config(controller)->quit_on_close);
    g_assert_true(adw_switch_row_get_active(row));
    g_assert_true(adw_dialog_close(ADW_DIALOG(dialog)));
}

static void test_pending_preference(void)
{
    if (!require_gui_display()) return;
    if (!g_test_subprocess()) { trap_gui_fixture(); return; }
    run_display_fixture_full(check_pending_preference, TRUE);
}

/* GNotification has no public action getters. Capture the two actions on
 * the actual notice and never send fixture notifications to the desktop. */
static guint background_sent, background_withdrawn;

void __wrap_g_notification_set_default_action(GNotification *notice, const gchar *action)
{ g_object_set_data_full(G_OBJECT(notice), "default", g_strdup(action), g_free); }

void __wrap_g_notification_add_button(GNotification *notice, const gchar *label, const gchar *action)
{ g_object_set_data_full(G_OBJECT(notice), label, g_strdup(action), g_free); }

void __wrap_g_application_send_notification(GApplication *app, const gchar *id, GNotification *notice)
{
    if (g_str_equal(id, "playback-error")) return;
    g_assert_cmpstr(id, ==, "background-playback");
    g_assert_null(gtk_application_get_windows(GTK_APPLICATION(app)));
    g_assert_cmpstr(g_object_get_data(G_OBJECT(notice), "default"), ==, "app.present");
    g_assert_cmpstr(g_object_get_data(G_OBJECT(notice), "Quit"), ==, "app.quit");
    ++background_sent;
}

void __wrap_g_application_withdraw_notification(GApplication *app G_GNUC_UNUSED, const gchar *id)
{
    g_assert_cmpstr(id, ==, "background-playback");
    g_assert_cmpuint(background_withdrawn, <, background_sent);
    ++background_withdrawn;
}

static void close_paused(GeezerApplication *app, GtkWindow *window)
{
    GeezerController *controller = geezer_application_test_controller(app);
    connect_playback_account(controller);
    play_fixture_track(controller);
    geezer_controller_pause(controller);
    g_assert_true(geezer_controller_active(controller));
    if (!background_sent) {
        gtk_window_close(window);
        g_action_group_activate_action(G_ACTION_GROUP(app), "present", NULL);
        window = gtk_application_get_active_window(GTK_APPLICATION(app));
        gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
        g_assert_cmpuint(background_sent, ==, 0); /* Reopened before the close idle. */
    }
    gtk_window_close(window);
    while (g_main_context_iteration(NULL, FALSE)) {}
    g_assert_cmpuint(background_sent, ==, 1);
    g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PAUSED);
}

static void test_background_notice(void)
{
    if (!require_gui_display()) return;
    if (!g_test_subprocess()) { trap_gui_fixture(); return; }
    /* The fixture activates app.quit with no window. A second application
     * reads the same shared window state, not the old controller's flags. */
    run_display_fixture_full(close_paused, TRUE);
    g_assert_cmpuint(background_withdrawn, ==, 1);
    run_display_fixture_full(close_paused, TRUE);
    g_assert_cmpuint(background_withdrawn, ==, 1);
}

static void stop_in_background(GeezerApplication *app, gpointer data G_GNUC_UNUSED)
{
    GtkWindow *window = gtk_application_get_active_window(GTK_APPLICATION(app));
    AdwApplicationWindow *parent = ADW_APPLICATION_WINDOW(window);
    while (!adw_application_window_get_visible_dialog(parent)) g_main_context_iteration(NULL, TRUE);
    adw_dialog_force_close(adw_application_window_get_visible_dialog(parent));
    GeezerController *controller = geezer_application_test_controller(app);
    install_profile_transport(controller, TRUE);
    g_autofree gchar *a = g_strnfill(64, 'a');
    connect_first_listener(parent, controller, a);
    /* Enabling mid-track cannot backfill a report or keep the process alive. */
    geezer_controller_set_send_listening_history(controller, FALSE);
    play_fixture_track(controller);
    geezer_controller_set_send_listening_history(controller, TRUE);
    AdwPreferencesDialog *prefs = open_preferences(parent);
    g_assert_true(adw_switch_row_get_active(history_row(prefs)));
    /* No main-context turn between these edits and Stop: the opt-out is
     * queued behind quality, even if the first worker has already finished. */
    adw_combo_row_set_selected(account_quality_row(prefs), GEEZER_QUALITY_320);
    adw_switch_row_set_active(history_row(prefs), FALSE);
    g_assert_true(geezer_controller_config(controller)->disable_listening_history);
    adw_dialog_force_close(ADW_DIALOG(prefs));
    gtk_window_close(window);
    g_assert_null(gtk_application_get_windows(GTK_APPLICATION(app)));
    g_assert_true(geezer_controller_active(controller));
    g_assert_cmpuint(geezer_controller_listening_pending(controller), ==, 0);
    geezer_controller_stop(controller);
}

static void test_background_preferences(void)
{
    if (!require_gui_display()) return;
    if (!g_test_subprocess()) { trap_gui_fixture(); return; }
    g_autoptr(GeezerApplication) app = new_window_fixture();
    g_signal_connect_after(app, "activate", G_CALLBACK(stop_in_background), NULL);
    char *args[] = {"geezer-background-test", NULL};
    g_assert_cmpint(g_application_run(G_APPLICATION(app), 1, args), ==, 0);
    g_assert_cmpuint(background_sent, ==, 0); /* Stopped before the close idle. */
    GeezerConfig saved = {0};
    g_assert_true(geezer_profile_load("42", &saved, NULL));
    g_assert_true(saved.disable_listening_history);
    g_assert_cmpstr(saved.quality, ==, "MP3_320");
    geezer_config_clear(&saved);
}

static AdwComboRow *accent_row(AdwPreferencesDialog *prefs)
{ return ADW_COMBO_ROW(preference_row(prefs, "appearance", "Style", "accent_color", "Accent color")); }

static const gchar *const accent_labels[] = {
    "System", "Blue", "Teal", "Green", "Yellow", "Orange", "Red", "Pink", "Purple", "Slate"
};

/* Snapshot just the widget, so translucent fills are measured without the
 * background of the window or list. Cairo stores premultiplied components. */
static guint32 widget_pixel(GtkWidget *widget, int x, int y)
{
    GtkWidget *parent = gtk_widget_get_parent(widget);
    graphene_rect_t bounds;
    g_assert_true(gtk_widget_compute_bounds(widget, parent, &bounds));
    GtkSnapshot *snapshot = gtk_snapshot_new();
    gtk_widget_snapshot_child(parent, widget, snapshot);
    g_autoptr(GskRenderNode) node = gtk_snapshot_free_to_node(snapshot);
    g_assert_nonnull(node);
    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
    cairo_t *cr = cairo_create(surface);
    cairo_translate(cr, -floor(bounds.origin.x + (x < 0 ? bounds.size.width / 2 : x)),
                    -floor(bounds.origin.y + (y < 0 ? bounds.size.height + y : y)));
    gsk_render_node_draw(node, cr);
    cairo_destroy(cr);
    cairo_surface_flush(surface);
    guint32 pixel = *(guint32 *)cairo_image_surface_get_data(surface);
    cairo_surface_destroy(surface);
    return pixel;
}

static void assert_pixel(guint32 pixel, GdkRGBA color, double alpha)
{
    g_assert_cmpfloat_with_epsilon(pixel >> 24, 255 * alpha, 1.1);
    g_assert_cmpfloat_with_epsilon((pixel >> 16) & 255, 255 * alpha * color.red, 2);
    g_assert_cmpfloat_with_epsilon((pixel >> 8) & 255, 255 * alpha * color.green, 2);
    g_assert_cmpfloat_with_epsilon(pixel & 255, 255 * alpha * color.blue, 2);
}

static void assert_widget_pixel(GtkWidget *widget, int y, GdkRGBA color, double alpha)
{
    assert_pixel(widget_pixel(widget, -1, y), color, alpha);
}

static GtkWidget *assert_accent_item(GtkWidget *root, guint index)
{
    GtkWidget *label = find_label_if(root, accent_labels[index], gtk_widget_get_mapped);
    g_assert_nonnull(label);
    g_assert_false(gtk_label_get_use_markup(GTK_LABEL(label)));
    GtkWidget *swatch = gtk_widget_get_prev_sibling(label);
    g_assert_nonnull(swatch);
    g_assert_true(gtk_widget_has_css_class(swatch, "accent-swatch"));
    g_assert_true(gtk_widget_get_mapped(swatch));
    g_assert_cmpint(gtk_widget_get_width(swatch), >, 0);
    g_assert_cmpint(gtk_widget_get_height(swatch), ==, gtk_widget_get_width(swatch));
    GdkRGBA expected;
    AdwStyleManager *style = adw_style_manager_get_for_display(gtk_widget_get_display(root));
    adw_accent_color_to_rgba(index ? (AdwAccentColor)(index - 1) : adw_style_manager_get_accent_color(style), &expected);
    assert_widget_pixel(swatch, gtk_widget_get_height(swatch) / 2, expected, 1);
    return label;
}

static void assert_accent_popup(AdwComboRow *row, guint selected)
{
    adw_action_row_activate(ADW_ACTION_ROW(row));
    GtkWidget *popup = find_widget(GTK_WIDGET(row), GTK_TYPE_POPOVER);
    g_assert_nonnull(popup);
    g_assert_true(gtk_widget_get_mapped(popup));
    gtk_test_widget_wait_for_draw(popup);
    GtkWidget *list = find_widget(popup, GTK_TYPE_LIST_VIEW);
    g_assert_nonnull(list);
    for (guint i = 0; i < G_N_ELEMENTS(accent_labels); ++i) {
        gtk_list_view_scroll_to(GTK_LIST_VIEW(list), i, GTK_LIST_SCROLL_NONE, NULL);
        gtk_test_widget_wait_for_draw(list);
        GtkWidget *label = assert_accent_item(list, i);
        GtkWidget *icon = gtk_widget_get_next_sibling(label);
        gboolean shown = icon && gtk_widget_get_mapped(icon) && gtk_widget_get_opacity(icon) > 0;
        g_assert_cmpint(shown, ==, i == selected);
        if (shown) {
            g_assert_true(GTK_IS_IMAGE(icon));
            gtk_test_accessible_assert_role(icon, GTK_ACCESSIBLE_ROLE_PRESENTATION);
            g_assert_cmpstr(gtk_image_get_icon_name(GTK_IMAGE(icon)), ==, "object-select-symbolic");
        }
    }
    gtk_popover_popdown(GTK_POPOVER(popup));
}

static void assert_widget_color(GtkWidget *widget, GdkRGBA expected)
{
    GdkRGBA actual;
    gtk_widget_get_color(widget, &actual);
    g_assert_cmpfloat_with_epsilon(CLAMP(actual.red, 0, 1), expected.red, 0.01);
    g_assert_cmpfloat_with_epsilon(CLAMP(actual.green, 0, 1), expected.green, 0.01);
    g_assert_cmpfloat_with_epsilon(CLAMP(actual.blue, 0, 1), expected.blue, 0.01);
    g_assert_cmpfloat_with_epsilon(actual.alpha, expected.alpha, 0.01);
}

static void assert_accent(GtkWindow *window, guint selected, gboolean rendered)
{
    GtkWidget *root = GTK_WIDGET(window);
    if (rendered) gtk_test_widget_wait_for_draw(root);
    AdwStyleManager *style = adw_style_manager_get_for_display(gtk_widget_get_display(root));
    AdwAccentColor accent = selected && !adw_style_manager_get_high_contrast(style) ?
        (AdwAccentColor)(selected - 1) : adw_style_manager_get_accent_color(style);
    GdkRGBA fill, ink;
    adw_accent_color_to_rgba(accent, &fill);
    adw_accent_color_to_standalone_rgba(accent, adw_style_manager_get_dark(style), &ink);
    assert_widget_color(find_named(root, "test-fill"), fill);
    assert_widget_color(find_named(root, "test-foreground"), (GdkRGBA){1, 1, 1, 1});
    GtkWidget *title = find_named(root, "player-title-button");
    GtkWidget *source = find_named(root, "queue-source-button");
    assert_widget_color(gtk_button_get_child(GTK_BUTTON(title)), ink);
    assert_widget_color(gtk_button_get_child(GTK_BUTTON(source)), ink);
    if (!rendered) return;

    /* Inline metadata links have their own foreground, not the label’s. */
    GtkLabel *caption = GTK_LABEL(find_named(root, "test-caption"));
    PangoAttrList *attrs = pango_layout_get_attributes(gtk_label_get_layout(caption));
    PangoAttrIterator *iter = pango_attr_list_get_iterator(attrs);
    PangoAttrColor *link = (PangoAttrColor *)pango_attr_iterator_get(iter, PANGO_ATTR_FOREGROUND);
    g_assert_nonnull(link);
    g_assert_cmpfloat_with_epsilon(link->color.red / 65535., ink.red, 0.01);
    g_assert_cmpfloat_with_epsilon(link->color.green / 65535., ink.green, 0.01);
    g_assert_cmpfloat_with_epsilon(link->color.blue / 65535., ink.blue, 0.01);
    if (adw_style_manager_get_high_contrast(style)) {
        PangoAttrInt *underline = (PangoAttrInt *)pango_attr_iterator_get(iter, PANGO_ATTR_UNDERLINE);
        g_assert_nonnull(underline);
        g_assert_cmpint(underline->value, !=, PANGO_UNDERLINE_NONE);
    }
    pango_attr_iterator_destroy(iter);
    assert_widget_pixel(find_css_class(root, "queue-current"), 8, fill, 0.12);
    assert_widget_pixel(find_css_class(root, "queue-drop-before"), 1, ink, 1);
    assert_widget_pixel(find_css_class(root, "queue-drop-after"), -2, ink, 1);
    GtkWidget *handle = find_named(root, "test-focus");
    assert_widget_pixel(handle, 0, ink, 1);
    assert_widget_pixel(handle, 8, fill, 0.18);
}

static void finish_accent_edit(AdwComboRow *row, GeezerController *controller, guint saved)
{
    g_assert_false(gtk_widget_is_sensitive(GTK_WIDGET(row)));
    while (!gtk_widget_is_sensitive(GTK_WIDGET(row))) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpuint(adw_combo_row_get_selected(row), ==, saved);
    g_assert_cmpuint(geezer_controller_config(controller)->accent_color, ==, saved);
}

static void assert_saved_accent(guint expected)
{
    GeezerConfig config;
    geezer_config_init(&config);
    g_assert_true(geezer_config_load(&config, NULL));
    g_assert_cmpuint(config.accent_color, ==, expected);
    geezer_config_clear(&config);
}

static void check_accent_color(GeezerApplication *app, GtkWindow *window)
{
    enum { SYSTEM = 0, BLUE = 1, ORANGE = 5 };
    g_autoptr(GDBusConnection) bus = NULL;
    g_autofree char *session = NULL;
    if (!g_strcmp0(g_getenv("GEEZER_TEST_PRIVATE_MUTTER"), "1")) {
        /* Establish the virtual seat before opening any popovers. An already
         * active headless window doesn't imply GDK has a keyboard yet. */
        bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
        session = private_mutter_start(window, bus);
        GdkSeat *seat = gdk_display_get_default_seat(gtk_widget_get_display(GTK_WIDGET(window)));
        while (!(gdk_seat_get_capabilities(seat) & GDK_SEAT_CAPABILITY_KEYBOARD)) g_main_context_iteration(NULL, TRUE);
    }
    GeezerController *controller = geezer_application_test_controller(app);
    AdwPreferencesDialog *prefs = open_preferences(ADW_APPLICATION_WINDOW(window));
    AdwComboRow *row = accent_row(prefs);
    gtk_test_accessible_assert_role(row, GTK_ACCESSIBLE_ROLE_COMBO_BOX);
    g_assert_true(gtk_widget_get_focusable(GTK_WIDGET(row)));
    GListModel *model = adw_combo_row_get_model(row);
    g_assert_true(GTK_IS_STRING_LIST(model));
    g_assert_cmpuint(g_list_model_get_n_items(model), ==, G_N_ELEMENTS(accent_labels));
    for (guint i = 0; i < G_N_ELEMENTS(accent_labels); ++i)
        g_assert_cmpstr(gtk_string_list_get_string(GTK_STRING_LIST(model), i), ==, accent_labels[i]);
    g_assert_cmpuint(adw_combo_row_get_selected(row), ==, SYSTEM);
    g_assert_cmpuint(geezer_controller_config(controller)->accent_color, ==, SYSTEM);
    gtk_test_widget_wait_for_draw(GTK_WIDGET(row));
    assert_accent_item(GTK_WIDGET(row), SYSTEM);
    assert_accent_popup(row, SYSTEM);

    /* Expose the semantic pair as computed widget colors. Exercise the real
     * feedback rules on empty boxes so no row contents obscure the pixels. */
    GtkWidget *root = GTK_WIDGET(window);
    GdkDisplay *display = gtk_widget_get_display(root);
    AdwStyleManager *style = adw_style_manager_get_for_display(display);
    if (!g_strcmp0(g_getenv("ADW_DEBUG_HIGH_CONTRAST"), "1")) g_assert_true(adw_style_manager_get_high_contrast(style));
    g_autoptr(GtkCssProvider) theme = gtk_css_provider_new();
    gtk_css_provider_load_from_string(theme, "#test-fill { color: var(--accent-bg-color); }"
                                             "#test-foreground { color: var(--accent-fg-color); }");
    gtk_style_context_add_provider_for_display(display, GTK_STYLE_PROVIDER(theme), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    GtkWidget *probes = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_name(probes, "test-fill");
    gtk_box_append(GTK_BOX(find_named(root, "player-bar")), probes);
    const char *classes[] = {"queue-current", "queue-drop-before", "queue-drop-after", "pane-resize-handle"};
    for (guint i = 0; i < G_N_ELEMENTS(classes); i++) {
        GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
        gtk_widget_add_css_class(box, classes[i]);
        gtk_widget_set_size_request(box, 24, 24);
        gtk_box_append(GTK_BOX(probes), box);
    }
    gtk_widget_set_name(gtk_widget_get_first_child(probes), "test-foreground");
    GtkWidget *handle = gtk_widget_get_last_child(probes);
    gtk_widget_set_name(handle, "test-focus");
    gtk_widget_set_state_flags(handle, GTK_STATE_FLAG_FOCUS_VISIBLE, FALSE);
    GtkLabel *caption = geezer_caption_new("test-caption", 20);
    geezer_caption_set(caption, "Artist", "/artist/123", NULL, NULL, FALSE, TRUE);
    gtk_box_append(GTK_BOX(probes), GTK_WIDGET(caption));
    gtk_widget_set_sensitive(find_named(root, "queue-source-button"), TRUE);
    assert_accent(window, SYSTEM, TRUE);
    adw_combo_row_set_selected(row, ORANGE);
    assert_accent(window, ORANGE, FALSE); /* Before the save can complete on the main context. */
    finish_accent_edit(row, controller, ORANGE);
    assert_accent(window, ORANGE, TRUE);
    assert_saved_accent(ORANGE);
    g_assert_true(adw_dialog_close(ADW_DIALOG(prefs)));
    prefs = open_preferences(ADW_APPLICATION_WINDOW(window));
    row = accent_row(prefs);
    g_assert_cmpuint(adw_combo_row_get_selected(row), ==, ORANGE);
    gtk_test_widget_wait_for_draw(GTK_WIDGET(row));
    assert_accent_item(GTK_WIDGET(row), ORANGE);
    assert_accent_popup(row, ORANGE);
    assert_accent(window, ORANGE, TRUE);

    /* Only the isolated memory backend may simulate desktop changes. */
    g_assert_cmpstr(g_getenv("GSETTINGS_BACKEND"), ==, "memory");
    GSettingsSchemaSource *schemas = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) desktop = g_settings_schema_source_lookup(schemas, "org.gnome.desktop.interface", TRUE);
    g_autoptr(GSettingsSchema) a11y = g_settings_schema_source_lookup(schemas, "org.gnome.desktop.a11y.interface", TRUE);
    g_autoptr(GSettings) settings = NULL;
    if (desktop && g_settings_schema_has_key(desktop, "accent-color") && !g_getenv("ADW_DEBUG_ACCENT_COLOR")) {
        settings = g_settings_new_full(desktop, NULL, NULL);
        g_assert_true(g_settings_set_string(settings, "accent-color", "purple"));
        g_assert_cmpint(adw_style_manager_get_accent_color(style), ==, ADW_ACCENT_COLOR_PURPLE);
        assert_accent(window, ORANGE, TRUE);
        assert_accent_popup(row, ORANGE);
    } else g_test_message("Desktop accent changes require the GNOME accent schema and no forced debug accent");
    if (a11y && !g_getenv("ADW_DEBUG_HIGH_CONTRAST")) {
        g_autoptr(GSettings) contrast = g_settings_new_full(a11y, NULL, NULL);
        for (int enabled = 1; enabled >= 0; enabled--) {
            g_assert_true(g_settings_set_boolean(contrast, "high-contrast", enabled));
            g_assert_cmpint(adw_style_manager_get_high_contrast(style), ==, enabled);
            g_assert_cmpuint(adw_combo_row_get_selected(row), ==, ORANGE);
            assert_saved_accent(ORANGE);
            assert_accent(window, ORANGE, TRUE);
        }
    }

    AdwComboRow *scheme = ADW_COMBO_ROW(preference_row(prefs, "appearance", "Style", "color_style", "Color style"));
    const GeezerColorStyle choices[] = {GEEZER_COLOR_LIGHT, GEEZER_COLOR_DARK, GEEZER_COLOR_SYSTEM};
    for (guint i = 0; i < G_N_ELEMENTS(choices); i++) {
        adw_combo_row_set_selected(scheme, choices[i]);
        while (!gtk_widget_is_sensitive(GTK_WIDGET(scheme))) g_main_context_iteration(NULL, TRUE);
        if (choices[i] != GEEZER_COLOR_SYSTEM)
            g_assert_cmpint(adw_style_manager_get_dark(style), ==, choices[i] == GEEZER_COLOR_DARK);
        assert_accent(window, ORANGE, TRUE);
    }

    g_autofree gchar *path = geezer_config_path(NULL), *original = NULL;
    g_assert_true(g_file_get_contents(path, &original, NULL, NULL));
    g_assert_true(g_file_set_contents(path, "not a key file\n", -1, NULL));
    adw_combo_row_set_selected(row, BLUE);
    assert_accent(window, BLUE, FALSE);
    finish_accent_edit(row, controller, ORANGE);
    assert_accent(window, ORANGE, TRUE);
    g_autofree gchar *contents = NULL;
    g_assert_true(g_file_get_contents(path, &contents, NULL, NULL));
    g_assert_cmpstr(contents, ==, "not a key file\n");
    g_assert_true(g_file_set_contents(path, original, -1, NULL));

    for (guint i = BLUE; i < G_N_ELEMENTS(accent_labels); ++i) {
        adw_combo_row_set_selected(row, i);
        assert_accent(window, i, FALSE);
        finish_accent_edit(row, controller, i);
        assert_accent(window, i, TRUE);
        assert_accent_item(GTK_WIDGET(row), i);
    }
    adw_combo_row_set_selected(row, SYSTEM);
    assert_accent(window, SYSTEM, FALSE);
    finish_accent_edit(row, controller, SYSTEM);
    assert_accent(window, SYSTEM, TRUE);
    assert_saved_accent(SYSTEM);
    if (settings) {
        g_assert_true(g_settings_set_string(settings, "accent-color", "green"));
        g_assert_cmpint(adw_style_manager_get_accent_color(style), ==, ADW_ACCENT_COLOR_GREEN);
        assert_accent(window, SYSTEM, TRUE);
        assert_accent_item(GTK_WIDGET(row), SYSTEM);
    }
    if (session) {
        GtkWidget *popup = find_widget(GTK_WIDGET(row), GTK_TYPE_POPOVER);
        g_assert_true(gtk_widget_grab_focus(GTK_WIDGET(row)));
        find_send_key(bus, session, GDK_KEY_Return);
        while (!gtk_widget_get_mapped(popup)) g_main_context_iteration(NULL, TRUE);
        gtk_test_widget_wait_for_draw(popup);
        find_send_key(bus, session, GDK_KEY_Down);
        find_send_key(bus, session, GDK_KEY_Return);
        while (gtk_widget_get_mapped(popup) || !gtk_widget_is_sensitive(GTK_WIDGET(row)))
            g_main_context_iteration(NULL, TRUE);
        g_assert_cmpuint(adw_combo_row_get_selected(row), ==, BLUE);
        assert_saved_accent(BLUE);
        assert_accent(window, BLUE, TRUE);
        g_variant_unref(find_mutter_call(bus, session, "Stop", NULL));
    }
    gtk_style_context_remove_provider_for_display(display, GTK_STYLE_PROVIDER(theme));
    g_assert_true(adw_dialog_close(ADW_DIALOG(prefs)));
}

static void test_accent_color(void)
{
    if (!require_gui_display()) return;
    if (g_test_subprocess()) { run_display_fixture(check_accent_color); return; }
    const char *home = g_getenv("GEEZER_GUI_SESSION_FIXTURE");
    g_assert_cmpint(g_mkdir(home, 0700), ==, 0);
    g_auto(GStrv) env = g_get_environ();
    env = g_environ_setenv(env, "GSETTINGS_BACKEND", "memory", TRUE);
    env = g_environ_setenv(env, "ADW_DISABLE_PORTAL", "1", TRUE);
    g_test_trap_subprocess_with_envp(NULL, (const char *const *)env, 20 * G_USEC_PER_SEC, 0);
    remove_tree(home);
    g_test_trap_assert_passed();
}

static AdwPreferencesDialog *open_narrow_playback(AdwApplicationWindow *parent)
{
    AdwPreferencesDialog *prefs = open_preferences(parent);
    g_assert_null(find_named(GTK_WIDGET(prefs), "eq-band-0"));
    adw_dialog_set_presentation_mode(ADW_DIALOG(prefs), ADW_DIALOG_FLOATING);
    adw_dialog_set_content_width(ADW_DIALOG(prefs), 360);
    adw_preferences_dialog_set_visible_page_name(prefs, "playback");
    return prefs;
}

static void check_continuation_edit(AdwSwitchRow *row, GeezerController *controller, gboolean enable, gboolean save_succeeds)
{
    g_assert_cmpint(adw_switch_row_get_active(row), ==, !enable);
    adw_action_row_activate(ADW_ACTION_ROW(row));
    g_assert_cmpint(adw_switch_row_get_active(row), ==, enable);
    g_assert_false(gtk_widget_is_sensitive(GTK_WIDGET(row)));
    /* The worker may finish, but its main-context completion has not run. */
    g_assert_false(geezer_controller_config(controller)->queue_continuation);
    while (!gtk_widget_is_sensitive(GTK_WIDGET(row))) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpint(adw_switch_row_get_active(row), ==, enable && save_succeeds);
    g_assert_cmpint(geezer_controller_config(controller)->queue_continuation, ==, enable && save_succeeds);
}

static void check_queue_continuation(GeezerApplication *app, GtkWindow *window)
{
    AdwPreferencesDialog *dialog = open_narrow_playback(ADW_APPLICATION_WINDOW(window));
    AdwSwitchRow *row = ADW_SWITCH_ROW(preference_row(dialog, "playback", "Queue", "queue_continuation",
                                                     "Continue playing after the queue ends"));
    assert_row_help(row, "Play related tracks from Deezer when the last queued track finishes.");
    g_assert_true(ADW_IS_SWITCH_ROW(preference_row(dialog, "playback", "Audio", "equaliser_row", "Equaliser")));

    GeezerController *controller = geezer_application_test_controller(app);
    check_continuation_edit(row, controller, TRUE, TRUE);
    check_continuation_edit(row, controller, FALSE, TRUE);
    check_continuation_edit(row, controller, TRUE, TRUE);
    g_autofree gchar *path = geezer_config_path(NULL);
    g_autoptr(GKeyFile) file = g_key_file_new();
    g_assert_true(g_key_file_load_from_file(file, path, G_KEY_FILE_NONE, NULL));
    g_assert_true(g_key_file_get_boolean(file, "playback", "queue-continuation", NULL));
    g_assert_true(g_file_set_contents(path, "not a key file\n", -1, NULL));
    check_continuation_edit(row, controller, FALSE, FALSE);
    check_continuation_edit(row, controller, TRUE, FALSE);
    g_assert_true(adw_dialog_close(ADW_DIALOG(dialog)));
    /* Restore the shared fixture's valid, off-by-default config. */
    g_key_file_set_boolean(file, "playback", "queue-continuation", FALSE);
    g_assert_true(g_key_file_save_to_file(file, path, NULL));
}

static void test_queue_continuation(void)
{ run_display_fixture(check_queue_continuation); }

static void check_normalise_volume(GeezerApplication *app, GtkWindow *window)
{
    AdwPreferencesDialog *dialog = open_narrow_playback(ADW_APPLICATION_WINDOW(window));
    AdwSwitchRow *row = ADW_SWITCH_ROW(preference_row(dialog, "playback", "Audio", "normalise_volume", "Normalise track volume"));
    g_assert_false(adw_switch_row_get_active(row));
    GeezerController *controller = geezer_application_test_controller(app);
    gboolean available = geezer_player_has_preamp(geezer_controller_player(controller));
    g_assert_cmpint(gtk_widget_is_sensitive(GTK_WIDGET(row)), ==, available);
    if (!available) g_assert_cmpstr(adw_action_row_get_subtitle(ADW_ACTION_ROW(row)), ==, "Requires the GStreamer audioamplify plug-in.");
    if (available) {
        assert_row_help(row, "Reduce loud tracks in mixed playback. Tracks played from albums keep their original levels.");
        g_autofree gchar *path = geezer_config_path(NULL);
        const struct { gboolean enable, save; } edits[] = {
            {TRUE, FALSE}, {TRUE, TRUE}, {FALSE, FALSE}, {FALSE, TRUE}
        };
        for (guint i = 0; i < G_N_ELEMENTS(edits); ++i) {
            gboolean enable = edits[i].enable;
            g_autofree gchar *original = NULL;
            if (!edits[i].save) {
                g_assert_true(g_file_get_contents(path, &original, NULL, NULL));
                g_assert_true(g_file_set_contents(path, "not a key file\n", -1, NULL));
            }
            adw_action_row_activate(ADW_ACTION_ROW(row));
            g_assert_cmpint(adw_switch_row_get_active(row), ==, enable);
            g_assert_false(gtk_widget_is_sensitive(GTK_WIDGET(row)));
            g_assert_cmpint(geezer_controller_config(controller)->normalise_volume, ==, !enable);
            while (!gtk_widget_is_sensitive(GTK_WIDGET(row))) g_main_context_iteration(NULL, TRUE);
            gboolean committed = edits[i].save ? enable : !enable;
            g_assert_cmpint(adw_switch_row_get_active(row), ==, committed);
            g_assert_cmpint(geezer_controller_config(controller)->normalise_volume, ==, committed);
            if (original) g_assert_true(g_file_set_contents(path, original, -1, NULL));
        }
    }
    g_assert_true(adw_dialog_close(ADW_DIALOG(dialog)));
}

static void test_normalise_volume(void)
{ run_display_fixture(check_normalise_volume); }

static void assert_eq_unavailable(AdwSwitchRow *row)
{
    g_assert_false(gtk_widget_is_sensitive(GTK_WIDGET(row)));
    const gchar *subtitle = adw_action_row_get_subtitle(ADW_ACTION_ROW(row));
    g_assert_nonnull(subtitle);
    g_autofree gchar *reason = g_ascii_strdown(subtitle, -1);
    g_assert_true(strstr(reason, "gstreamer") || strstr(reason, "plugin") || strstr(reason, "plug-in"));
}

static void assert_restored_warm(gboolean enabled, const gdouble *custom, gdouble preamp_db)
{
    GeezerConfig saved;
    geezer_config_init(&saved);
    /* Wait for this edit's distinct (enabled, preset) pair on disk; dialog
     * dismissal need not wait for the worker. The fixture bounds the wait. */
    for (;;) {
        g_assert_true(geezer_config_load(&saved, NULL));
        if (saved.equaliser.enabled == enabled && saved.equaliser.preset == GEEZER_EQ_WARM) break;
        g_main_context_iteration(NULL, TRUE);
    }
    g_autoptr(GeezerController) fresh = geezer_controller_new(&saved, TRUE, NULL);
    g_assert_nonnull(fresh);
    GeezerEqualiser restored = geezer_player_get_equaliser(geezer_controller_player(fresh));
    g_assert_cmpint(restored.enabled, ==, enabled);
    g_assert_cmpint(restored.preset, ==, GEEZER_EQ_WARM);
    g_assert_cmpfloat(geezer_equaliser_preamp(&restored), ==, 0);
    g_assert_cmpfloat_with_epsilon(restored.custom_preamp_db, preamp_db, 1e-9);
    for (guint i = 0; i < GEEZER_EQ_BANDS; ++i) g_assert_cmpfloat(restored.custom[i], ==, custom[i]);
    g_assert_true(saved.queue_continuation);
    geezer_config_clear(&saved);
}

static void assert_reset_at_quit(GApplication *app G_GNUC_UNUSED, gpointer data G_GNUC_UNUSED)
{
    GeezerConfig saved;
    geezer_config_init(&saved);
    g_assert_true(geezer_config_load(&saved, NULL));
    g_assert_true(saved.equaliser.enabled);
    g_assert_cmpint(saved.equaliser.preset, ==, GEEZER_EQ_FLAT);
    g_assert_cmpfloat(saved.equaliser.custom_preamp_db, ==, 0.0);
    for (guint i = 0; i < GEEZER_EQ_BANDS; ++i) g_assert_cmpfloat(saved.equaliser.custom[i], ==, 0.0);
    g_assert_true(saved.queue_continuation);
    geezer_config_clear(&saved);
}

static guint mapped_popovers(GtkWidget *widget)
{
    if (!gtk_widget_get_mapped(widget)) return 0;
    guint count = GTK_IS_POPOVER(widget);
    for (GtkWidget *child = gtk_widget_get_first_child(widget); child; child = gtk_widget_get_next_sibling(child))
        count += mapped_popovers(child);
    return count;
}

static void check_eq_menu_item(const EqEditor *editor, const gchar *label, const gchar *action, gboolean enabled)
{
    GtkWidget *row = GTK_WIDGET(editor->preset), *button = GTK_WIDGET(editor->actions);
    g_assert_true(gtk_widget_grab_focus(button));
    GtkWidget *focus = gtk_root_get_focus(gtk_widget_get_root(row));
    g_assert_nonnull(focus);
    g_assert_true(focus == button || gtk_widget_is_ancestor(focus, button));
    g_assert_true(gtk_widget_activate(focus));

    GtkPopover *popup = gtk_menu_button_get_popover(editor->actions);
    g_assert_true(GTK_IS_POPOVER_MENU(popup));
    g_autoptr(GtkWidget) menu = g_object_ref(GTK_WIDGET(popup));
    while (!gtk_widget_get_mapped(menu)) g_main_context_iteration(NULL, TRUE);
    gtk_test_widget_wait_for_draw(menu);
    g_assert_cmpuint(mapped_popovers(row), ==, 1); /* The preset picker stayed closed. */
    g_assert_true(menu_has_action(gtk_popover_menu_get_menu_model(GTK_POPOVER_MENU(menu)), action));
    GtkWidget *item = mapped_menu_item(menu, label);
    g_assert_nonnull(item);
    g_assert_cmpint(gtk_widget_is_sensitive(item), ==, enabled);
    if (enabled) {
        g_assert_true(gtk_widget_grab_focus(item));
        g_assert_true(gtk_widget_activate(item));
        while (gtk_widget_get_mapped(menu)) g_main_context_iteration(NULL, TRUE);
    } else gtk_menu_button_popdown(editor->actions);
}

static void check_equaliser(GeezerApplication *application, GtkWindow *window)
{
    AdwApplicationWindow *parent = ADW_APPLICATION_WINDOW(window);
    GeezerPlayer *player = geezer_controller_player(geezer_application_test_controller(application));

    AdwPreferencesDialog *prefs = open_narrow_playback(parent);
    EqEditor editor = read_eq_editor(prefs, FALSE);
    const gdouble flat[GEEZER_EQ_BANDS] = {0};
    assert_eq_editor(&editor, player, FALSE, GEEZER_EQ_FLAT, flat);
    if (!geezer_player_has_equaliser(player)) assert_eq_unavailable(editor.enabled);
    else {
        g_assert_true(gtk_widget_grab_focus(GTK_WIDGET(editor.enabled)));
        g_assert_true(gtk_widget_activate(GTK_WIDGET(editor.enabled)));
        editor = read_eq_editor(prefs, TRUE);
        assert_eq_editor(&editor, player, TRUE, GEEZER_EQ_FLAT, flat);
        adw_preferences_dialog_set_visible_page_name(prefs, "account");
        adw_preferences_dialog_set_visible_page_name(prefs, "playback");
        g_assert_true(read_eq_editor(prefs, TRUE).bands[0] == editor.bands[0]);
        GtkWidget *row = GTK_WIDGET(editor.preset), *button = GTK_WIDGET(editor.actions);
        GtkWidget *arrow = find_css_class(row, "dropdown-arrow");
        graphene_rect_t bounds;
        g_assert_nonnull(arrow);
        g_assert_true(gtk_widget_compute_bounds(arrow, button, &bounds));
        if (gtk_widget_get_direction(row) == GTK_TEXT_DIR_RTL)
            g_assert_cmpfloat(bounds.origin.x + bounds.size.width, <=, 0);
        else g_assert_cmpfloat(bounds.origin.x, >=, gtk_widget_get_width(button));
        g_assert_cmpfloat(adw_spin_row_get_value(editor.preamp), ==, 0.0);
        GtkWidget *preamp = GTK_WIDGET(editor.preamp);
        GtkWidget *group = gtk_widget_get_ancestor(preamp, ADW_TYPE_PREFERENCES_GROUP);
        const gchar *title = adw_preferences_group_get_title(ADW_PREFERENCES_GROUP(group));
        g_assert_true(!title || !*title);
        g_assert_true(gtk_widget_grab_focus(preamp));
        gtk_test_widget_wait_for_draw(preamp);
        const char *help = "Lower the preamp to avoid clipping when boosting bands. "
            "The solid line includes the preamp; the dashed line shows the bands alone. Preview ";
        g_autofree char *hint = g_strdup_printf("%sassumes %g kHz.", help, 44.1);
        assert_floating_hint(preamp, hint);
        gtk_test_accessible_assert_property(preamp, GTK_ACCESSIBLE_PROPERTY_DESCRIPTION, hint);
        check_eq_plot(&editor, 0, 0);

        /* A paused preroll negotiates a rate without rendering any audio. */
        gsize size;
        g_autofree guint8 *wav = make_audio(&size);
        g_autofree char *path = g_build_filename(test_home, "preview.wav", NULL);
        g_autofree char *uri = g_filename_to_uri(path, NULL, NULL);
        g_assert_true(g_file_set_contents(path, (const char *)wav, size, NULL));
        g_assert_true(geezer_player_load_at(player, uri, NULL, NULL, 0, 0, TRUE, NULL));
        while (geezer_player_get_loading(player)) g_main_context_iteration(NULL, TRUE);
        g_assert_cmpint(geezer_player_get_equaliser_rate(player), ==, 8000);
        g_autofree char *negotiated = g_strconcat(help, "at 8 kHz.", NULL);
        /* The engine publishes the rate before the main-context change
         * notification updates the hint. A draw can precede that notification. */
        while (!find_label_if(preamp, negotiated, gtk_widget_get_mapped)) g_main_context_iteration(NULL, TRUE);
        gtk_test_widget_wait_for_draw(preamp);
        assert_floating_hint(preamp, negotiated);
        geezer_player_stop(player);
        assert_floating_hint(preamp, hint);
        adw_spin_row_set_value(editor.preamp, -3.5);
        check_eq_plot(&editor, 0, -3.5);
        adw_spin_row_set_value(editor.preamp, -12);
        check_eq_plot(&editor, 0, -12);
        gtk_range_set_value(GTK_RANGE(editor.bands[4]), 5);
        adw_spin_row_set_value(editor.preamp, -3.5);
        check_eq_plot(&editor, 5, -3.5);
        adw_spin_row_set_value(editor.preamp, 0);
        check_eq_plot(&editor, 5, 0);
        const GeezerEqPreset presets[] = {GEEZER_EQ_BRIGHT, GEEZER_EQ_VOCAL, GEEZER_EQ_DEEP_WARM};
        for (guint i = 0; i < G_N_ELEMENTS(presets); ++i) {
            GeezerEqualiser reference = {.enabled=TRUE, .preset=presets[i]};
            adw_combo_row_set_selected(editor.preset, presets[i]);
            assert_eq_editor(&editor, player, TRUE, presets[i], geezer_equaliser_bands(&reference));
        }
        GeezerEqualiser deep = {.enabled=TRUE, .preset=GEEZER_EQ_DEEP_WARM};
        gdouble custom[GEEZER_EQ_BANDS];
        memcpy(custom, geezer_equaliser_bands(&deep), sizeof(custom));
        assert_eq_editor(&editor, player, TRUE, deep.preset, custom);
        check_eq_bands(&editor);
        /* Use GtkRange's keyboard action on the focused last band. The nine
         * untouched values must be seeded from Deep Warm, not Flat. */
        guint last = G_N_ELEMENTS(custom) - 1;
        g_signal_emit_by_name(editor.bands[last], "move-slider",
            custom[last] < 9.0 ? GTK_SCROLL_STEP_FORWARD : GTK_SCROLL_STEP_BACKWARD);
        custom[last] += custom[last] < 9.0 ? 0.1 : -0.1;
        assert_eq_editor(&editor, player, TRUE, GEEZER_EQ_CUSTOM, custom);
        GtkAccessibleRange *first = GTK_ACCESSIBLE_RANGE(editor.bands[0]);
        custom[0] = 8.3;
        g_assert_true(GTK_ACCESSIBLE_RANGE_GET_IFACE(first)->set_current_value(first, 8.34));
        gtk_test_accessible_assert_property(first, GTK_ACCESSIBLE_PROPERTY_VALUE_NOW, custom[0]);

        assert_eq_editor(&editor, player, TRUE, GEEZER_EQ_CUSTOM, custom);
        const gdouble preamp_db = -4.7;
        adw_spin_row_set_value(editor.preamp, preamp_db);
        adw_combo_row_set_selected(editor.preset, GEEZER_EQ_FLAT);
        assert_eq_editor(&editor, player, TRUE, GEEZER_EQ_FLAT, flat);
        g_assert_cmpfloat(adw_spin_row_get_value(editor.preamp), ==, 0);
        adw_combo_row_set_selected(editor.preset, GEEZER_EQ_CUSTOM);
        assert_eq_editor(&editor, player, TRUE, GEEZER_EQ_CUSTOM, custom);
        g_assert_cmpfloat(adw_spin_row_get_value(editor.preamp), ==, preamp_db);

        GeezerEqualiser warm = {.preset=GEEZER_EQ_WARM};
        adw_combo_row_set_selected(editor.preset, warm.preset);
        assert_eq_editor(&editor, player, TRUE, warm.preset, geezer_equaliser_bands(&warm));
        adw_action_row_activate(ADW_ACTION_ROW(editor.enabled));
        g_assert_true(adw_dialog_close(ADW_DIALOG(prefs)));
        assert_restored_warm(FALSE, custom, preamp_db);
        prefs = open_narrow_playback(parent);
        editor = read_eq_editor(prefs, FALSE);
        assert_eq_editor(&editor, player, FALSE, warm.preset, geezer_equaliser_bands(&warm));
        adw_action_row_activate(ADW_ACTION_ROW(editor.enabled));
        editor = read_eq_editor(prefs, TRUE);
        assert_eq_editor(&editor, player, TRUE, warm.preset, geezer_equaliser_bands(&warm));
        assert_restored_warm(TRUE, custom, preamp_db);
        /* Reset is the only new edit. Quit with Preferences still open and
         * inspect the file at shutdown, without giving the worker extra time. */
        g_signal_connect_after(application, "shutdown", G_CALLBACK(assert_reset_at_quit), NULL);
        check_eq_menu_item(&editor, "Reset equaliser", "preset.reset", TRUE);
        assert_eq_editor(&editor, player, TRUE, GEEZER_EQ_FLAT, flat);
        g_assert_cmpfloat(adw_spin_row_get_value(editor.preamp), ==, 0.0);
        check_eq_plot(&editor, 0, 0);
    }
}

static void test_equaliser(void)
{
    if (!require_gui_display()) return;
    if (!g_test_subprocess()) { trap_gui_fixture(); return; }
    g_assert_true(geezer_config_save_preference(NULL, GEEZER_PREF_QUEUE_CONTINUATION, TRUE, NULL, NULL));
    g_assert_true(geezer_config_save_preference(NULL, GEEZER_PREF_ACCENT, 5, NULL, NULL)); /* Orange. */
    run_display_fixture_full(check_equaliser, TRUE);
}

static AdwAlertDialog *eq_alert_with_response(GtkWindow *window, const gchar *id)
{
    for (;;) {
        AdwDialog *dialog = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window));
        if (ADW_IS_ALERT_DIALOG(dialog)) {
            AdwAlertDialog *alert = ADW_ALERT_DIALOG(dialog);
            if (!id || (adw_alert_dialog_has_response(alert, id) && adw_alert_dialog_get_response_enabled(alert, id)))
                return g_object_ref(alert);
        }
        g_main_context_iteration(NULL, TRUE); /* Bounded by the display fixture. */
    }
}

static void save_eq_as(GtkWindow *window, const EqEditor *editor, const gchar *name, const gchar *on_duplicate)
{
    check_eq_menu_item(editor, "Save as", "preset.save", TRUE);
    g_autoptr(AdwAlertDialog) prompt = eq_alert_with_response(window, NULL);
    g_assert_true(adw_alert_dialog_has_response(prompt, "save"));
    GtkWidget *entry = find_named(GTK_WIDGET(prompt), "eq-preset-name");
    g_assert_true(GTK_IS_EDITABLE(entry));
    if (!on_duplicate) {
        gtk_editable_set_text(GTK_EDITABLE(entry), "Warm");
        g_assert_false(adw_alert_dialog_get_response_enabled(prompt, "save"));
    }
    gtk_editable_set_text(GTK_EDITABLE(entry), name);
    if (!on_duplicate) {
        click_response(window, prompt, "save");
        return;
    }
    /* A duplicate can offer Replace here, or only after Save opens a confirmation. */
    if (!adw_alert_dialog_has_response(prompt, "replace") || !adw_alert_dialog_get_response_enabled(prompt, "replace"))
        activate_response(prompt, "save");
    g_autoptr(AdwAlertDialog) confirm = eq_alert_with_response(window, "replace");
    click_response(window, confirm, on_duplicate);
    if (adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) == ADW_DIALOG(prompt))
        click_response(window, prompt, "cancel");
}

static void assert_named_entry(const GeezerEqualiser *eq, const GeezerNamedPreset *expected)
{
    g_assert_cmpuint(geezer_equaliser_count(eq), ==, GEEZER_EQ_COUNT + 1);
    g_assert_cmpint(geezer_equaliser_find_name(eq, expected->name), ==, GEEZER_EQ_COUNT);
    const GeezerNamedPreset *entry = geezer_equaliser_named(eq, GEEZER_EQ_COUNT);
    g_assert_nonnull(entry);
    g_assert_cmpstr(entry->name, ==, expected->name);
    g_assert_cmpfloat(entry->preamp_db, ==, expected->preamp_db);
    for (guint i = 0; i < GEEZER_EQ_BANDS; ++i) g_assert_cmpfloat(entry->bands[i], ==, expected->bands[i]);
}

static void assert_preset_sound(const EqEditor *editor, GeezerPlayer *player, guint index, const GeezerNamedPreset *sound)
{
    assert_eq_editor(editor, player, TRUE, index, sound->bands);
    g_assert_cmpfloat(adw_spin_row_get_value(editor->preamp), ==, sound->preamp_db);
    if (index == GEEZER_EQ_COUNT) {
        GeezerEqualiser eq = geezer_player_get_equaliser(player);
        assert_named_entry(&eq, sound);
        GtkStringObject *item = GTK_STRING_OBJECT(adw_combo_row_get_selected_item(editor->preset));
        g_assert_cmpstr(gtk_string_object_get_string(item), ==, sound->name);
    }
}

static GeezerNamedPreset fixture_preset(gboolean replaced)
{
    GeezerEqualiser warm = {.preset=GEEZER_EQ_WARM};
    GeezerNamedPreset sound = {.name="Café", .preamp_db=replaced ? -6.5 : -3.5};
    memcpy(sound.bands, geezer_equaliser_bands(&warm), sizeof sound.bands);
    if (replaced) sound.bands[2] = -4.0;
    return sound;
}

static void check_named_equaliser(GeezerApplication *app, GtkWindow *window)
{
    GeezerPlayer *player = geezer_controller_player(geezer_application_test_controller(app));
    g_assert_true(geezer_player_has_equaliser(player));
    AdwPreferencesDialog *prefs = open_narrow_playback(ADW_APPLICATION_WINDOW(window));
    EqEditor editor = read_eq_editor(prefs, TRUE);
    GeezerNamedPreset original = fixture_preset(FALSE), replacement = fixture_preset(TRUE);
    adw_combo_row_set_selected(editor.preset, GEEZER_EQ_WARM);
    adw_spin_row_set_value(editor.preamp, original.preamp_db);
    save_eq_as(window, &editor, original.name, NULL);
    assert_preset_sound(&editor, player, GEEZER_EQ_COUNT, &original);

    for (guint i = 0; i < GEEZER_EQ_CUSTOM; ++i) {
        GeezerEqualiser choice = {.preset=i};
        adw_combo_row_set_selected(editor.preset, i);
        assert_eq_editor(&editor, player, TRUE, i, geezer_equaliser_bands(&choice));
        g_assert_cmpfloat(adw_spin_row_get_value(editor.preamp), ==, 0);
        check_eq_menu_item(&editor, "Delete preset", "preset.delete", FALSE);
        adw_spin_row_set_value(editor.preamp, -1.0);
        assert_eq_editor(&editor, player, TRUE, GEEZER_EQ_CUSTOM, geezer_equaliser_bands(&choice));
        g_assert_cmpfloat(adw_spin_row_get_value(editor.preamp), ==, -1);
        adw_combo_row_set_selected(editor.preset, GEEZER_EQ_COUNT);
        assert_preset_sound(&editor, player, GEEZER_EQ_COUNT, &original);
    }

    GeezerNamedPreset fork = original;
    fork.bands[0] = 4.5;
    gtk_range_set_value(GTK_RANGE(editor.bands[0]), fork.bands[0]);
    assert_preset_sound(&editor, player, GEEZER_EQ_CUSTOM, &fork);
    adw_combo_row_set_selected(editor.preset, GEEZER_EQ_COUNT);
    assert_preset_sound(&editor, player, GEEZER_EQ_COUNT, &original);

    /* A preamp-only fork must start from the named bands, not the last Custom edit. */
    fork = original;
    fork.preamp_db = replacement.preamp_db;
    adw_spin_row_set_value(editor.preamp, fork.preamp_db);
    assert_preset_sound(&editor, player, GEEZER_EQ_CUSTOM, &fork);
    gtk_range_set_value(GTK_RANGE(editor.bands[2]), replacement.bands[2]);
    save_eq_as(window, &editor, original.name, "cancel");
    assert_preset_sound(&editor, player, GEEZER_EQ_CUSTOM, &replacement);
    GeezerEqualiser eq = geezer_player_get_equaliser(player);
    assert_named_entry(&eq, &original);
    save_eq_as(window, &editor, original.name, "replace");
    assert_preset_sound(&editor, player, GEEZER_EQ_COUNT, &replacement);
    g_assert_true(adw_dialog_close(ADW_DIALOG(prefs)));
}

static void check_reopened_named_equaliser(GeezerApplication *app, GtkWindow *window)
{
    GeezerPlayer *player = geezer_controller_player(geezer_application_test_controller(app));
    GeezerNamedPreset replacement = fixture_preset(TRUE);
    AdwPreferencesDialog *prefs = open_narrow_playback(ADW_APPLICATION_WINDOW(window));
    EqEditor editor = read_eq_editor_with_named(prefs, TRUE, 1);
    assert_preset_sound(&editor, player, GEEZER_EQ_COUNT, &replacement);
    check_eq_menu_item(&editor, "Reset equaliser", "preset.reset", TRUE);
    const GeezerNamedPreset flat = {0};
    assert_preset_sound(&editor, player, GEEZER_EQ_FLAT, &flat);
    adw_combo_row_set_selected(editor.preset, GEEZER_EQ_CUSTOM);
    assert_preset_sound(&editor, player, GEEZER_EQ_CUSTOM, &flat);
    adw_combo_row_set_selected(editor.preset, GEEZER_EQ_COUNT);
    assert_preset_sound(&editor, player, GEEZER_EQ_COUNT, &replacement);
    check_eq_menu_item(&editor, "Delete preset", "preset.delete", TRUE);
    g_autoptr(AdwAlertDialog) confirm = eq_alert_with_response(window, "delete");
    click_response(window, confirm, "delete");
    assert_preset_sound(&editor, player, GEEZER_EQ_CUSTOM, &replacement);
    GeezerEqualiser eq = geezer_player_get_equaliser(player);
    g_assert_cmpuint(geezer_equaliser_count(&eq), ==, GEEZER_EQ_COUNT);
    g_assert_cmpint(geezer_equaliser_find_name(&eq, replacement.name), ==, -1);
    g_assert_cmpuint(g_list_model_get_n_items(adw_combo_row_get_model(editor.preset)), ==, GEEZER_EQ_COUNT);
}

static void test_named_equaliser(void)
{
    if (!require_gui_display()) return;
    if (!g_test_subprocess()) {
        gst_init(NULL, NULL);
        g_autoptr(GstElementFactory) eq = gst_element_factory_find("equalizer-10bands");
        g_autoptr(GstElementFactory) preamp = gst_element_factory_find("audioamplify");
        if (!eq || !preamp) { g_test_skip("Requires GStreamer's equaliser and preamp"); return; }
        trap_gui_fixture();
        return;
    }
    GeezerConfig seed;
    geezer_config_init(&seed);
    seed.equaliser.enabled = TRUE;
    seed.queue_continuation = TRUE;
    seed.color_style = GEEZER_COLOR_DARK;
    g_assert_true(geezer_config_save(&seed, NULL));
    run_display_fixture_full(check_named_equaliser, TRUE);
    /* A fresh application and player must reconstruct the selected name from disk. */
    run_display_fixture_full(check_reopened_named_equaliser, TRUE);
    g_assert_true(geezer_config_load(&seed, NULL));
    g_assert_cmpuint(seed.equaliser.preset, ==, GEEZER_EQ_CUSTOM);
    g_assert_cmpuint(geezer_equaliser_count(&seed.equaliser), ==, GEEZER_EQ_COUNT);
    g_assert_true(seed.queue_continuation);
    g_assert_cmpint(seed.color_style, ==, GEEZER_COLOR_DARK);
    geezer_config_clear(&seed);
}

static void check_equaliser_unavailable(GeezerApplication *app, GtkWindow *window)
{
    GeezerPlayer *player = geezer_controller_player(geezer_application_test_controller(app));
    g_assert_false(geezer_player_has_equaliser(player));
    AdwPreferencesDialog *prefs = open_narrow_playback(ADW_APPLICATION_WINDOW(window));
    EqEditor editor = read_eq_editor(prefs, FALSE);
    assert_eq_unavailable(editor.enabled);
    g_autoptr(GListModel) dialogs = adw_application_window_get_dialogs(ADW_APPLICATION_WINDOW(window));
    g_assert_true(adw_dialog_close(ADW_DIALOG(prefs)));
    while (g_list_model_get_n_items(dialogs)) g_main_context_iteration(NULL, TRUE);
}

static void test_equaliser_unavailable(void)
{
    if (!require_gui_display()) return;
    if (!g_test_subprocess()) { trap_gui_fixture(); return; }
    /* Remove just this factory from the child's in-memory registry before the
     * player is constructed. No changes to the installation or sibling cases. */
    gst_init(NULL, NULL);
    g_autoptr(GstElementFactory) factory = gst_element_factory_find("equalizer-10bands");
    if (factory) gst_registry_remove_feature(gst_registry_get(), GST_PLUGIN_FEATURE(factory));
    GeezerEqualiser eq = {.enabled=TRUE, .preset=GEEZER_EQ_WARM, .custom={2.5}, .custom_preamp_db=-3.5};
    g_assert_true(geezer_config_save_preference(NULL, GEEZER_PREF_EQUALISER, 0, &eq, NULL));
    g_autofree gchar *path = geezer_config_path(NULL);
    g_autofree gchar *before = NULL, *after = NULL;
    GStatBuf original, final;
    g_assert_true(g_file_get_contents(path, &before, NULL, NULL));
    g_assert_cmpint(g_stat(path, &original), ==, 0);
    /* Pin the inode so even a byte-identical atomic save is detectable. */
    g_autoptr(GFile) config = g_file_new_for_path(path);
    g_autoptr(GFileInputStream) held = g_file_read(config, NULL, NULL);
    g_assert_nonnull(held);
    run_display_fixture_full(check_equaliser_unavailable, TRUE);
    g_assert_cmpint(g_stat(path, &final), ==, 0);
    g_assert_cmpuint(final.st_ino, ==, original.st_ino);
    g_assert_true(g_file_get_contents(path, &after, NULL, NULL));
    g_assert_cmpstr(after, ==, before);
}


static void wait_preset_popovers(GtkWidget *row, guint expected)
{
    gint64 deadline = g_get_monotonic_time() + 2 * G_TIME_SPAN_SECOND;
    while (mapped_popovers(row) != expected && g_get_monotonic_time() < deadline)
        gtk_test_widget_wait_for_draw(row);

    g_assert_cmpuint(mapped_popovers(row), ==, expected);
}


static void check_equaliser_scroll(GeezerApplication *app, GtkWindow *window)
{
    GeezerPlayer *player = geezer_controller_player(geezer_application_test_controller(app));
    g_assert_true(geezer_player_has_equaliser(player)); /* The opted-in test must exercise a live band. */
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    g_assert_nonnull(bus);
    g_autofree gchar *session = private_mutter_start(window, bus);
    AdwPreferencesDialog *prefs = open_narrow_playback(ADW_APPLICATION_WINDOW(window));
    adw_dialog_set_content_height(ADW_DIALOG(prefs), 300);
    EqEditor editor = read_eq_editor(prefs, FALSE);
    adw_action_row_activate(ADW_ACTION_ROW(editor.enabled));
    editor = read_eq_editor(prefs, TRUE);
    GtkWidget *preset = GTK_WIDGET(editor.preset);
    GtkWidget *menu = GTK_WIDGET(gtk_menu_button_get_popover(editor.actions));
    g_assert_true(gtk_widget_grab_focus(preset));
    g_assert_true(gtk_widget_has_focus(preset));
    find_send_key(bus, session, GDK_KEY_Tab);
    gint64 deadline = g_get_monotonic_time() + 2 * G_TIME_SPAN_SECOND;
    while (gtk_widget_has_focus(preset) && g_get_monotonic_time() < deadline) gtk_test_widget_wait_for_draw(preset);
    g_assert_true(find_focus_within(window, GTK_WIDGET(editor.actions)));
    find_send_key(bus, session, GDK_KEY_Return);
    wait_preset_popovers(preset, 1);
    g_assert_true(gtk_widget_get_mapped(menu));
    find_send_key(bus, session, GDK_KEY_Escape);
    wait_preset_popovers(preset, 0);
    g_assert_true(gtk_widget_grab_focus(preset));
    find_send_key(bus, session, GDK_KEY_Return);
    wait_preset_popovers(preset, 1);
    g_assert_false(gtk_widget_get_mapped(menu)); /* The row opens only the picker. */
    find_send_key(bus, session, GDK_KEY_Escape);
    wait_preset_popovers(preset, 0);
    GtkWidget *band = GTK_WIDGET(editor.bands[0]);
    g_assert_true(gtk_widget_grab_focus(band));
    find_send_key(bus, session, GDK_KEY_Up);
    gint64 key_deadline = g_get_monotonic_time() + 2 * G_TIME_SPAN_SECOND;
    while (adw_combo_row_get_selected(editor.preset) != GEEZER_EQ_CUSTOM && g_get_monotonic_time() < key_deadline)
        gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    gdouble gains[GEEZER_EQ_BANDS] = {0.1};
    assert_eq_editor(&editor, player, TRUE, GEEZER_EQ_CUSTOM, gains);

    g_autofree gchar *initial_db = g_strdup_printf("+%.1f dB", gains[0]);

    assert_floating_hint(band, initial_db);

    GtkWidget *page_scroll = gtk_widget_get_ancestor(GTK_WIDGET(editor.enabled), GTK_TYPE_SCROLLED_WINDOW);
    g_assert_true(GTK_IS_SCROLLED_WINDOW(page_scroll));
    g_assert_true(gtk_widget_is_ancestor(band, page_scroll));
    GtkAdjustment *v = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(page_scroll));

    for (guint smooth = 0; smooth <= 1; ++smooth) {
        /* Bring the band back after the wheel moved the page. Clamp to the
         * actual allocation, then send input in the direction with more room. */
        graphene_rect_t bounds;
        g_assert_true(gtk_widget_compute_bounds(band, page_scroll, &bounds));
        gtk_adjustment_set_value(v, gtk_adjustment_get_value(v) + bounds.origin.y + bounds.size.height / 2 -
                                  gtk_adjustment_get_page_size(v) / 2);
        if (!smooth) g_assert_true(gtk_widget_grab_focus(GTK_WIDGET(editor.bands[1])));
        private_mutter_point_at(bus, session, window, band);
        if (!smooth) {
            /* Hover a different band without changing keyboard focus, then drag it. */
            assert_floating_hint(band, initial_db);
            g_assert_true(gtk_widget_has_focus(GTK_WIDGET(editor.bands[1])));
            g_assert_null(find_widget(GTK_WIDGET(editor.bands[1]), GTK_TYPE_POPOVER));
            g_variant_unref(find_mutter_call(bus, session, "NotifyPointerButton", g_variant_new("(ib)", 0x110, TRUE)));
            g_variant_unref(find_mutter_call(bus, session, "NotifyPointerMotionRelative", g_variant_new("(dd)", 0.0, -18.0)));
            gint64 deadline = g_get_monotonic_time() + 2 * G_TIME_SPAN_SECOND;
            do {
                gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
                gains[0] = gtk_range_get_value(GTK_RANGE(band));
            } while (gains[0] <= 0.1 && g_get_monotonic_time() < deadline);
            g_assert_cmpfloat(gains[0], >, 0.1);
            g_autofree gchar *db = g_strdup_printf("+%.1f dB", gains[0]);
            assert_floating_hint(band, db);
            g_variant_unref(find_mutter_call(bus, session, "NotifyPointerButton", g_variant_new("(ib)", 0x110, FALSE)));
        }
        gdouble at = gtk_adjustment_get_value(v), lo = gtk_adjustment_get_lower(v);
        gdouble hi = gtk_adjustment_get_upper(v) - gtk_adjustment_get_page_size(v);
        gint direction = at - lo > hi - at ? -1 : 1;
        g_assert_cmpfloat(hi, >, lo);
        if (smooth) {
            g_variant_unref(find_mutter_call(bus, session, "NotifyPointerAxis", g_variant_new("(ddu)", 0.0, direction * 24.0, 0u)));
        } else {
            g_variant_unref(find_mutter_call(bus, session, "NotifyPointerAxisDiscrete", g_variant_new("(ui)", 0u, direction)));
        }
        gint64 deadline = g_get_monotonic_time() + 2 * G_TIME_SPAN_SECOND;
        while ((gtk_adjustment_get_value(v) - at) * direction <= 0 && g_get_monotonic_time() < deadline)
            gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
        if (smooth) g_variant_unref(find_mutter_call(bus, session, "NotifyPointerAxis", g_variant_new("(ddu)", 0.0, 0.0, 1u)));
        g_test_message("%s over band: Playback offset %.1f -> %.1f (range %.1f..%.1f)",
            smooth ? "Smooth scroll" : "Wheel", at, gtk_adjustment_get_value(v), lo, hi);
        assert_eq_editor(&editor, player, TRUE, GEEZER_EQ_CUSTOM, gains);
        g_assert_cmpfloat((gtk_adjustment_get_value(v) - at) * direction, >, 0);
    }
    g_assert_true(adw_dialog_close(ADW_DIALOG(prefs)));
    g_variant_unref(find_mutter_call(bus, session, "Stop", NULL));
}

static void test_equaliser_scroll(void)
{ run_private_mutter_fixture(check_equaliser_scroll); }

static void assert_release_retry(GtkWindow *window, gboolean failed)
{
    GtkWidget *button = find_named(GTK_WIDGET(window), "artist-releases-more");
    if (!failed) {
        g_assert_true(!button || !gtk_widget_is_visible(button));
        return;
    }
    g_assert_true(GTK_IS_BUTTON(button));
    g_assert_true(gtk_widget_is_visible(button));
    g_assert_true(gtk_widget_is_sensitive(button));
    g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(button)), ==, "Retry");
}

static void assert_release_status(GtkWindow *window, const gchar *text)
{
    GtkWidget *label = find_named(GTK_WIDGET(window), "artist-releases-status");
    g_assert_true(GTK_IS_LABEL(label));
    g_assert_true(gtk_widget_is_visible(label));
    g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(label)), ==, text);
}

/* CSS opacity isn't reflected by gtk_widget_get_opacity(). With animations
 * disabled the first draw must already match the pointer targets. */
static void assert_cover_actions(GtkWidget *card, gboolean shown)
{
    gtk_test_widget_wait_for_draw(card);
    const gchar *names[] = {"card-play-button", "card-favourite-button", "card-menu"};
    for (guint i = 0; i < G_N_ELEMENTS(names); ++i) {
        GtkWidget *control = find_named(card, names[i]);
        g_assert_true(gtk_widget_get_mapped(control));
        g_assert_cmpint(gtk_widget_get_can_target(control), ==, shown);
        GtkSnapshot *snapshot = gtk_snapshot_new();
        gtk_widget_snapshot_child(gtk_widget_get_parent(control), control, snapshot);
        g_autoptr(GskRenderNode) node = gtk_snapshot_free_to_node(snapshot);
        g_assert_cmpint(node != NULL, ==, shown);
    }
}

static void check_artist_release_groups(GeezerApplication *application, GtkWindow *window)
{
    CatalogueActions actions = {0};
    geezer_application_test_set_action_sink(application, catalogue_action, &actions);
    guint64 revision = geezer_application_test_queue_revision(application);
    /* The next page inserts earlier groups and takes Singles alone beyond
     * the first batch of twelve cards. */
    GeezerEntry releases[20];
    gchar paths[20][32], titles[20][32];
    for (guint i = 0; i < G_N_ELEMENTS(releases); ++i) {
        g_snprintf(paths[i], sizeof paths[i], "/album/%u", 900 + i);
        g_snprintf(titles[i], sizeof titles[i], "Release %02u", (guint)G_N_ELEMENTS(releases) - i);
        releases[i] = (GeezerEntry){.kind=GEEZER_ENTITY_ALBUM, .release_kind=GEEZER_RELEASE_SINGLE,
            .path=paths[i], .play_path=paths[i], .title=titles[i]};
    }
    releases[0].release_kind = GEEZER_RELEASE_UNKNOWN;
    releases[1].detail = "16/05/1966"; /* Already formatted by the service. */
    releases[14].release_kind = GEEZER_RELEASE_LIVE_ALBUM;
    releases[15].release_kind = releases[19].release_kind = GEEZER_RELEASE_ALBUM;
    releases[16].release_kind = GEEZER_RELEASE_COMPILATION;
    releases[17].release_kind = GEEZER_RELEASE_EP;
    releases[18].release_kind = GEEZER_RELEASE_BUNDLE;

    GeezerListing artist = {.kind=GEEZER_ENTITY_ARTIST, .title="Group fixture", .releases=releases,
        .releases_length=2, .releases_has_more=TRUE};
    geezer_application_test_display_listing(application, &artist, "/artist/900");
    GtkWidget *groups = artist_groups(window, 2);
    assert_browser_models(window, "artist");
    GtkStack *stack = GTK_STACK(find_named(GTK_WIDGET(window), "browser-stack"));
    g_assert_cmpstr(gtk_stack_get_visible_child_name(stack), ==, "artist");
    g_assert_false(gtk_widget_get_visible(find_named(GTK_WIDGET(window), "browser-more")));
    assert_release_retry(window, FALSE);
    assert_release_status(window, "2 releases loaded · more releases available");
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_assert_true(compact_allocated(window));
    GtkFlowBox *singles = assert_release_group(groups, 0, "Singles", 1);
    GtkFlowBox *other = assert_release_group(groups, 1, "Other releases", 1);
    /* Hold the actual cards so a destroy/recreate cannot pass an identity
     * comparison by recycling the address of a widget from the first page. */
    GtkWidget *previous[] = {
        g_object_ref(assert_card_path(other, 0, paths[0])),
        g_object_ref(assert_card_path(singles, 0, paths[1]))
    };
    g_assert_nonnull(find_visible_label(previous[1], releases[1].detail));
    GtkImage *heart = favourite_image(find_named(previous[1], "card-favourite-button"));
    g_assert_cmpint(gtk_image_get_storage_type(heart), ==, GTK_IMAGE_ICON_NAME);
    GtkEventControllerMotion *motion = g_object_get_data(G_OBJECT(previous[1]), "card-motion");
    g_assert_true(gtk_widget_grab_focus(find_named(previous[1], "card-play-button")));
    assert_cover_actions(previous[1], TRUE);
    g_assert_true(gtk_widget_grab_focus(find_named(GTK_WIDGET(window), "search-entry")));
    assert_cover_actions(previous[1], gtk_event_controller_motion_contains_pointer(motion));

    GtkMenuButton *menu = g_object_get_data(G_OBJECT(previous[1]), "menu");
    g_assert_null(gtk_menu_button_get_popover(menu));
    g_assert_true(press_named_key(previous[1], NULL, GDK_KEY_Menu, 0));
    GtkPopover *popup = gtk_menu_button_get_popover(menu);
    g_assert_true(GTK_IS_POPOVER_MENU(popup));
    g_assert_true(gtk_widget_get_mapped(GTK_WIDGET(popup)));
    GVariant *target = find_menu_target(button_menu_model(menu), "Add to Queue", "app.append-path");
    g_assert_nonnull(target);
    g_assert_true(gtk_widget_activate_action_variant(GTK_WIDGET(popup), "app.append-path", target));
    assert_string_action(&actions, "append-path", paths[1]);
    g_variant_unref(target);
    gtk_menu_button_popdown(menu);
    gtk_menu_button_popup(menu);
    g_assert_true(gtk_menu_button_get_popover(menu) == popup);
    gtk_menu_button_popdown(menu);
    g_assert_null(gtk_menu_button_get_popover(g_object_get_data(G_OBJECT(previous[0]), "menu")));

    /* Deliver the next raw page without a click, sort change or navigation. */
    artist.releases_length = G_N_ELEMENTS(releases);
    geezer_application_test_refresh_releases(application, &artist);
    assert_release_retry(window, FALSE);
    assert_release_status(window, "20 releases loaded · more releases available");
    scroll_release_batch(window);
    const struct { const gchar *title; guint start, end; } sections[] = {
        {"Albums", 0, 2}, {"EPs", 2, 3}, {"Singles", 3, 16}, {"Live Albums", 16, 17},
        {"Compilations", 17, 18}, {"Other releases", 18, 20}
    };
    const guint order[] = {15, 19, 17, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 16, 0, 18};
    groups = artist_groups(window, G_N_ELEMENTS(sections));
    for (guint i = 0; i < G_N_ELEMENTS(sections); ++i) {
        guint start = sections[i].start, end = sections[i].end;
        GtkFlowBox *flow = assert_release_group(groups, i, sections[i].title, end - start);
        for (guint j = start; j < end; ++j) {
            guint source = order[j];
            GtkWidget *card = assert_card_path(flow, j - start, paths[source]);
            if (source < G_N_ELEMENTS(previous)) g_assert_true(card == previous[source]);
        }
    }
    for (guint i = 0; i < G_N_ELEMENTS(previous); ++i) g_object_unref(previous[i]);

    artist.releases_failed = TRUE;
    geezer_application_test_refresh_releases(application, &artist);
    assert_release_retry(window, TRUE);
    artist.releases_failed = artist.releases_has_more = FALSE;
    geezer_application_test_refresh_releases(application, &artist);
    assert_release_retry(window, FALSE);
    assert_release_status(window, "20 releases loaded");

    GtkDropDown *sort = GTK_DROP_DOWN(find_named(GTK_WIDGET(window), "catalogue-sort"));
    g_assert_cmpuint(gtk_drop_down_get_selected(sort), ==, sort_option(sort, "Most played"));
    /* A replacement can have the same length. The server interleaves groups;
     * neither the old cards nor the local title comparator can supply this order. */
    GeezerEntry reordered[G_N_ELEMENTS(releases)];
    for (guint i = 0; i < G_N_ELEMENTS(releases); ++i)
        reordered[i] = releases[(i + 10) % G_N_ELEMENTS(releases)];
    artist.release_order = GEEZER_RELEASE_ORDER_ALPHA;
    artist.releases = reordered;
    geezer_application_test_refresh_releases(application, &artist);
    g_assert_cmpuint(gtk_drop_down_get_selected(sort), ==, sort_option(sort, "A-Z"));
    scroll_release_batch(window);
    const guint alpha[] = {15, 19, 17, 10, 11, 12, 13, 1, 2, 3, 4, 5, 6, 7, 8, 9, 14, 16, 18, 0};
    groups = artist_groups(window, G_N_ELEMENTS(sections));
    for (guint i = 0; i < G_N_ELEMENTS(sections); ++i) {
        guint end = sections[i].end, count = end - sections[i].start;
        GtkFlowBox *flow = assert_release_group(groups, i, sections[i].title, count);
        for (guint j = 0; j < count; ++j) assert_card_path(flow, j, paths[alpha[sections[i].start + j]]);
    }
    other = assert_release_group(groups, 5, "Other releases", 2);
    GtkWidget *bundle = assert_card_path(other, 0, paths[18]);
    guint calls = actions.calls;
    g_signal_emit_by_name(find_named(bundle, "card-open-button"), "clicked");
    assert_string_action(&actions, "browse", paths[18]);
    g_signal_emit_by_name(other, "child-activated", gtk_flow_box_get_child_at_index(other, 1));
    assert_string_action(&actions, "browse", paths[0]);
    g_assert_cmpuint(actions.calls, ==, calls + 2);
    g_assert_cmpuint(geezer_application_test_queue_revision(application), ==, revision);

    GeezerListing empty = {.kind=GEEZER_ENTITY_ARTIST, .title="No releases"};
    geezer_application_test_display_listing(application, &empty, "/artist/901");
    artist_groups(window, 0);
    g_assert_true(gtk_widget_is_visible(GTK_WIDGET(sort)));
    g_assert_true(gtk_widget_is_sensitive(GTK_WIDGET(sort)));
    g_assert_cmpuint(gtk_drop_down_get_selected(sort), ==, sort_option(sort, "Most played"));
    assert_release_status(window, "No releases were returned.");
    assert_release_retry(window, FALSE);
    geezer_application_test_display_listing(application, NULL, NULL);
    geezer_application_test_set_action_sink(application, NULL, NULL);
    g_clear_pointer(&actions.target, g_variant_unref);
    g_free(actions.name);
}

static void test_artist_release_groups(void)
{ run_display_fixture(check_artist_release_groups); }

/* Intentionally disagree with both local title and date comparators. Only the
 * requested connection determines which of these permutations is displayed. */
static gchar *ordered_release_response(const gchar *json, gint *fail_alpha)
{
    cJSON *body = geezer_json_parse(json);
    const cJSON *vars = cJSON_GetObjectItemCaseSensitive(body, "variables");
    const gchar *order = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(vars, "order"));
    const gchar *subtype = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(vars, "subType"));
    const gchar *after = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(vars, "after"));
    gboolean more = !g_strcmp0(subtype, "STUDIO") && !g_strcmp0(order, "RELEASE_DATE") && !after;
    const gchar *id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(vars, "artistId"));
    cJSON *edges, *root = discography_fixture_connection(id, more, more ? "next-date-page" : NULL, &edges);
    if (!g_strcmp0(subtype, "STUDIO")) {
        static const struct { const gchar *id, *title, *date; } records[] = {
            {"301", "Zulu", "2022-01-01"}, {"302", "Alpha", "2020-01-01"}, {"303", "Beta", "2025-01-01"}
        };
        static const guint rank[] = {1, 0, 2}, alpha[] = {2, 0, 1}, date[] = {0, 2, 1};
        const guint *sequence = rank;
        if (!g_strcmp0(order, "ALPHA")) sequence = alpha;
        else if (!g_strcmp0(order, "RELEASE_DATE")) sequence = date;
        else g_assert_cmpstr(order, ==, "RANK");
        if (sequence == alpha && g_atomic_int_get(fail_alpha)) {
            cJSON_Delete(root);
            cJSON_Delete(body);
            return g_strdup("{\"errors\":[{\"message\":\"fixture failure\"}]}");
        }
        if (after) {
            g_assert_true(sequence == date);
            g_assert_cmpstr(after, ==, "next-date-page");
        }
        for (guint i = after ? 1 : 0; i < (more ? 1 : G_N_ELEMENTS(records)); ++i) {
            guint n = sequence[i];
            cJSON *node = discography_fixture_node(edges, records[n].id, records[n].title, "ALBUM");
            cJSON_AddBoolToObject(cJSON_AddObjectToObject(node, "subtypes"), "isStudio", TRUE);
            cJSON_AddStringToObject(node, "releaseDate", records[n].date);
        }
    }
    gchar *response = geezer_json_print(root);
    cJSON_Delete(root);
    cJSON_Delete(body);
    return response;
}

static int ordered_artist_transport(void *data, const char *url, const char *json, const char *cookie,
                                    unsigned char **out, size_t *length, char *error, size_t error_size)
{
    (void)cookie; (void)error; (void)error_size;
    const gchar *reply = empty_library_reply(url);
    gchar *owned = NULL;
    if (strstr(url, "method=deezer.getUserData&"))
        reply = "{\"results\":{\"checkForm\":\"fixture\",\"USER\":{\"USER_ID\":\"42\",\"BLOG_NAME\":\"Fixture\","
                "\"LOVEDTRACKS_ID\":\"55\",\"OPTIONS\":{\"license_token\":\"fixture\"}}}}";
    else if (strstr(url, "method=artist.getTopTrack&"))
        reply = "{\"results\":{\"total\":1,\"data\":[{\"SNG_ID\":101,\"SNG_TITLE\":\"Top track\",\"ART_ID\":77,\"ART_NAME\":\"Fixture\"}]}}";
    else if (!strcmp(url, "https://api.deezer.com/artist/77")) reply = "{\"id\":77,\"name\":\"Fixture\"}";
    else if (!strcmp(url, "https://auth.deezer.com/login/anonymous?jo=p&rto=c")) reply = "{\"jwt\":\"header.fixture.signature\"}";
    else if (!strcmp(url, "https://pipe.deezer.com/api")) owned = ordered_release_response(json, data);
    else if (!reply) g_error("Unexpected service request in artist window fixture");
    *out = (unsigned char *)(owned ? owned : g_strdup(reply));
    *length = strlen((const char *)*out);
    return 0;
}

static void assert_discography_order(GtkWindow *window, const gchar *first, const gchar *second, const gchar *third)
{
    GtkFlowBox *albums = assert_release_group(artist_groups(window, 1), 0, "Albums", 3);
    assert_card_path(albums, 0, first);
    assert_card_path(albums, 1, second);
    assert_card_path(albums, 2, third);
}

static void wait_for_discography(GeezerController *controller)
{
    for (;;) {
        const GeezerListing *listing = geezer_controller_listing(controller);
        if (!geezer_controller_loading_continuation(controller) &&
            (!listing->releases_has_more || listing->releases_failed)) return;
        g_main_context_iteration(NULL, TRUE);
    }
}

static int scrolling_artist_transport(void *data, const char *url, const char *json, const char *cookie,
                                      unsigned char **out, size_t *length, char *error, size_t error_size)
{
    if (strcmp(url, "https://pipe.deezer.com/api"))
        return ordered_artist_transport(data, url, json, cookie, out, length, error, error_size);
    cJSON *body = geezer_json_parse(json);
    const cJSON *vars = cJSON_GetObjectItemCaseSensitive(body, "variables");
    const gchar *type = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(vars, "subType"));
    const gchar *after = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(vars, "after"));
    guint start = after ? (guint)g_ascii_strtoull(after, NULL, 10) : 0;
    g_assert_null(strstr(json, "Harbour"));
    g_assert_null(strstr(json, "Finale"));
    if (start == 62 && data && g_atomic_int_get((gint *)data)) {
        cJSON_Delete(body);
        g_strlcpy(error, "Fixture failed to load the next page", error_size);
        return -1;
    }
    guint first = cJSON_GetObjectItemCaseSensitive(vars, "first")->valueint;
    guint total = data ? 313u : 63u; /* Long Find fixtures cross the five-page batch. */
    guint end = !g_strcmp0(type, "STUDIO") ? MIN(start + first, total) : 0;
    gboolean more = end && end < total;
    char cursor[16];
    g_snprintf(cursor, sizeof cursor, "%u", end);
    cJSON *edges, *root = discography_fixture_connection("77", more, cursor, &edges);
    for (guint i = start; i < end; ++i) {
        char id[16];
        g_snprintf(id, sizeof id, "%u", 1000 + i);
        cJSON *node = discography_fixture_node(edges, id, i == total - 1 ? "Finale" : i == 61 ? "Harbour" : "Record", "ALBUM");
        cJSON_AddBoolToObject(cJSON_AddObjectToObject(node, "subtypes"), "isStudio", TRUE);
    }
    *out = (unsigned char *)geezer_json_print(root);
    *length = strlen((const char *)*out);
    cJSON_Delete(root);
    cJSON_Delete(body);
    return 0;
}

static void check_discography_find(GeezerApplication *app, GtkWindow *window)
{
    CatalogueActions actions = {0};
    geezer_application_test_set_action_sink(app, catalogue_action, &actions);
    gtk_window_set_default_size(window, 760, 620);
    GeezerEntry releases[301];
    gchar paths[G_N_ELEMENTS(releases)][24];
    for (guint i = 0; i < G_N_ELEMENTS(releases); ++i) {
        g_snprintf(paths[i], sizeof paths[i], "/album/%u", i + 1);
        releases[i] = (GeezerEntry){.kind=GEEZER_ENTITY_ALBUM, .release_kind=GEEZER_RELEASE_ALBUM,
            .path=paths[i], .play_path=paths[i], .title="Studio record", .subtitle="Ensemble"};
    }
    releases[286].title = "Northern shore";
    releases[286].art_uri = "fixture:north";
    releases[300].detail = "04/10/1982";
    GeezerListing artist = {.kind=GEEZER_ENTITY_ARTIST, .title="Ensemble", .releases=releases,
        .releases_length=300, .releases_has_more=TRUE};
    geezer_application_test_display_listing(app, &artist, "/artist/900");
    GtkWidget *groups = artist_groups(window, 1);
    GtkFlowBox *flow = assert_release_group(groups, 0, "Albums", 12);
    g_assert_cmpuint(widget_child_count(GTK_WIDGET(flow)), ==, 12);
    GtkEditable *find = open_local_find(window);
    GtkAdjustment *adj = discography_scroll(window);
    for (guint i = 0; i < 4; ++i) gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    gtk_adjustment_set_value(adj, 100);
    g_assert_cmpfloat(gtk_adjustment_get_value(adj), ==, 100);
    gtk_editable_set_text(find, "shore nor");
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    assert_local_find_count(window, 1, 300);
    g_assert_cmpfloat(gtk_adjustment_get_value(adj), ==, 0);
    flow = assert_release_group(groups, 0, "Albums", 1);
    g_assert_cmpuint(widget_child_count(GTK_WIDGET(flow)), ==, 1);
    GtkWidget *card = assert_card_path(flow, 0, "/album/287");
    GtkWidget *picture = find_widget(card, GTK_TYPE_PICTURE);
    g_assert_cmpstr(g_object_get_data(G_OBJECT(picture), "geezer-image-uri"), ==, "fixture:north");
    g_signal_emit_by_name(flow, "child-activated", gtk_flow_box_get_child_at_index(flow, 0));
    assert_string_action(&actions, "browse", "/album/287");

    gtk_editable_set_text(find, "ensem");
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    assert_local_find_count(window, 300, 300);
    assert_release_group(groups, 0, "Albums", 12);
    scroll_release_batch(window);
    assert_card_path(assert_release_group(groups, 0, "Albums", 24), 23, "/album/24");
    assert_local_find_count(window, 300, 300);
    g_signal_emit_by_name(find, "stop-search");
    for (guint i = 0; i < 5; ++i) gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    assert_card_path(assert_release_group(groups, 0, "Albums", 12), 11, "/album/12");
    g_assert_cmpfloat_with_epsilon(gtk_adjustment_get_value(adj), 100, 1);

    /* A page requested before typing can turn a miss into a hit. A new
     * sort must not keep that source position even if the count is equal. */
    find = open_local_find(window);
    gtk_editable_set_text(find, "1982");
    assert_local_find_count(window, 0, 300);
    g_assert_cmpuint(release_card_count(groups), ==, 0);
    artist.releases_length = G_N_ELEMENTS(releases);
    artist.releases_has_more = FALSE;
    geezer_application_test_refresh_releases(app, &artist);
    assert_local_find_count(window, 1, 301);
    assert_card_path(assert_release_group(groups, 0, "Albums", 1), 0, "/album/301");
    artist.release_order = GEEZER_RELEASE_ORDER_ALPHA;
    releases[300].detail = NULL;
    releases[29].detail = "11/05/1982";
    geezer_application_test_refresh_releases(app, &artist);
    assert_local_find_count(window, 1, 301);
    assert_card_path(assert_release_group(groups, 0, "Albums", 1), 0, "/album/30");
    geezer_application_test_display_listing(app, NULL, NULL);
    geezer_application_test_set_action_sink(app, NULL, NULL);
    g_clear_pointer(&actions.target, g_variant_unref);
    g_free(actions.name);
}

static void test_discography_find(void) { run_display_fixture(check_discography_find); }

static gint *open_long_discography(GeezerApplication *app, GtkWindow *window)
{
    GeezerController *controller = geezer_application_test_controller(app);
    gint *fail_page = g_new0(gint, 1);
    g_object_set_data_full(G_OBJECT(controller), "fixture-fail-page", fail_page, g_free);
    geezer_controller_test_set_transport(controller, scrolling_artist_transport, fail_page);
    connect_playlist_account(controller);
    gtk_window_set_default_size(window, 760, 620);
    geezer_application_test_navigate(app, "/artist/77");
    while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
    for (guint i = 0; i < 5; ++i) gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    return fail_page;
}

static void check_find_last_release(GeezerApplication *app, GtkWindow *window)
{
    GeezerController *controller = geezer_application_test_controller(app);
    open_long_discography(app, window);
    GtkWidget *groups = artist_groups(window, 1);
    GtkEditable *find = open_local_find(window);
    gtk_editable_set_text(find, "Finale");
    assert_local_find_count(window, 0, 13);
    GSource *initial = geezer_application_test_find_source(app);
    g_assert_nonnull(initial);
    g_assert_cmpint(g_source_get_ready_time(initial), >, 0);
    /* At the five-page boundary, yield to GTK without another typing timer. */
    while (geezer_controller_listing(controller)->releases_length < 262) g_main_context_iteration(NULL, TRUE);
    g_assert_false(geezer_controller_loading_continuation(controller));
    GSource *next = geezer_application_test_find_source(app);
    g_assert_nonnull(next);
    g_assert_cmpint(g_source_get_priority(next), ==, G_PRIORITY_DEFAULT_IDLE);
    wait_for_discography(controller);
    assert_local_find_count(window, 1, 314);
    assert_card_path(assert_release_group(groups, 0, "Albums", 1), 0, "/album/1312");
    g_signal_emit_by_name(find, "stop-search");
    assert_release_group(groups, 0, "Albums", 12);
    g_assert_cmpuint(geezer_controller_listing(controller)->releases_length, ==, 313);
    g_assert_nonnull(gtk_menu_button_get_menu_model(detail_button(window)));

    geezer_application_test_navigate(app, "/loved");
    while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/loved");
    assert_unbuilt_menu(detail_button(window));
    g_action_group_activate_action(G_ACTION_GROUP(app), "back", NULL);
    while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/artist/77");
    const GeezerListing *artist = geezer_controller_listing(controller);
    g_assert_cmpuint(artist->releases_length, ==, 12);
    g_assert_true(artist->releases_has_more);
    groups = artist_groups(window, 1);
    assert_release_group(groups, 0, "Albums", 12);
    scroll_release_batch(window);
    g_assert_cmpuint(artist->releases_length, ==, 62);
    assert_card_path(assert_release_group(groups, 0, "Albums", 24), 23, "/album/1023");
}

static void test_find_last_release(void) { run_display_fixture(check_find_last_release); }

static void check_find_more_releases(GeezerApplication *app, GtkWindow *window)
{
    GeezerController *controller = geezer_application_test_controller(app);
    gint *fail_page = open_long_discography(app, window);
    GtkWidget *groups = artist_groups(window, 1);
    GtkEditable *find = open_local_find(window);
    GtkWidget *more = find_named(GTK_WIDGET(window), "local-find-action");
    g_assert_true(GTK_IS_BUTTON(more));
    g_assert_false(gtk_widget_get_visible(more));
    gtk_editable_set_text(find, "Harbour");
    const GeezerListing *artist = geezer_controller_listing(controller);
    g_assert_cmpuint(artist->releases_length, ==, 12);
    assert_local_find_count(window, 0, 13);
    g_assert_false(geezer_controller_loading_continuation(controller));
    GtkLabel *status = GTK_LABEL(find_named(GTK_WIDGET(window), "local-find-count"));
    g_assert_true(gtk_widget_get_visible(more));
    g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(more)), ==, "Stop");
    while (!geezer_controller_finding_page(controller)) g_main_context_iteration(NULL, TRUE);
    g_assert_true(gtk_widget_get_visible(more));
    g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(more)), ==, "Stop");
    g_assert_nonnull(strstr(gtk_label_get_text(status), "loading releases"));
    while (artist->releases_length == 12) g_main_context_iteration(NULL, TRUE);
    /* A committed page is searchable before the next delivery. */
    g_assert_cmpuint(artist->releases_length, ==, 62);
    g_assert_true(geezer_controller_loading_continuation(controller));
    assert_local_find_count(window, 1, 63);
    assert_card_path(assert_release_group(groups, 0, "Albums", 1), 0, "/album/1061");
    g_signal_emit_by_name(more, "clicked");
    g_assert_false(geezer_controller_loading_continuation(controller));
    g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(more)), ==, "Resume");
    gtk_editable_set_text(find, "Finale");
    assert_local_find_count(window, 0, 63);
    g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(more)), ==, "Resume");
    g_signal_emit_by_name(more, "clicked");
    g_assert_true(geezer_controller_finding_page(controller));
    g_signal_emit_by_name(find, "stop-search");
    g_assert_false(geezer_controller_loading_continuation(controller));
    g_assert_cmpuint(artist->releases_length, ==, 62);
    assert_release_group(groups, 0, "Albums", 12);
    find = open_local_find(window);
    g_atomic_int_set(fail_page, TRUE);
    gtk_editable_set_text(find, "Harbour");
    wait_for_discography(controller);
    g_assert_true(artist->releases_failed);
    assert_local_find_count(window, 1, 63);
    assert_card_path(assert_release_group(groups, 0, "Albums", 1), 0, "/album/1061");
    assert_release_retry(window, FALSE);
    g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(more)), ==, "Retry");
    g_assert_nonnull(strstr(gtk_label_get_text(status), "could not load releases"));
    gtk_editable_set_text(find, "Finale");
    g_atomic_int_set(fail_page, FALSE);
    g_signal_emit_by_name(more, "clicked");
    wait_for_discography(controller);
    g_assert_cmpuint(artist->releases_length, ==, 313);
    g_assert_false(gtk_widget_get_visible(more));
    assert_local_find_count(window, 1, 314);
    assert_card_path(assert_release_group(groups, 0, "Albums", 1), 0, "/album/1312");
    g_signal_emit_by_name(find, "stop-search");
    assert_release_group(groups, 0, "Albums", 12);
}

static void test_find_more_releases(void) { run_display_fixture(check_find_more_releases); }

static void check_find_release_lifetime(GeezerApplication *app, GtkWindow *window)
{
    GeezerController *controller = geezer_application_test_controller(app);
    geezer_controller_test_set_transport(controller, scrolling_artist_transport, NULL);
    connect_playlist_account(controller);
    gtk_window_set_default_size(window, 760, 620);
    geezer_application_test_navigate(app, "/artist/77");
    while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
    for (guint i = 0; i < 5; ++i) gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    GtkEditable *find = open_local_find(window);
    GtkWidget *more = find_named(GTK_WIDGET(window), "local-find-action");
    geezer_controller_load_more_releases(controller);
    gtk_editable_set_text(find, "Harbour");
    g_assert_false(geezer_controller_finding_page(controller));
    while (!geezer_controller_finding_page(controller)) g_main_context_iteration(NULL, TRUE);
    assert_local_find_count(window, 1, 63);
    g_assert_true(gtk_widget_is_sensitive(more));

    /* Replacing the text must not cancel or reissue the last page. */
    gtk_editable_set_text(find, "Finale");
    g_assert_true(geezer_controller_finding_page(controller));
    assert_local_find_count(window, 0, 63);
    gtk_window_close(window);
    g_assert_false(geezer_controller_loading_continuation(controller));
    g_assert_cmpuint(geezer_controller_listing(controller)->releases_length, ==, 62);
}

static void test_find_release_lifetime(void) { run_display_fixture(check_find_release_lifetime); }

static void check_artist_scroll_pages(GeezerApplication *app, GtkWindow *window)
{
    GeezerController *controller = geezer_application_test_controller(app);
    geezer_controller_test_set_transport(controller, scrolling_artist_transport, NULL);
    connect_playlist_account(controller);
    gtk_window_set_default_size(window, 760, 620);
    geezer_application_test_navigate(app, "/artist/77");
    while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
    GtkWidget *groups = artist_groups(window, 1);
    GtkAdjustment *adj = discography_scroll(window);
    for (guint i = 0; i < 4; ++i) gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    const GeezerListing *listing = geezer_controller_listing(controller);
    g_assert_true(listing->releases_has_more);
    g_assert_false(geezer_controller_loading_continuation(controller));
    assert_release_group(groups, 0, "Albums", 12);
    assert_release_retry(window, FALSE);

    /* Closing Find before the typing pause must leave scrolling in control. */
    GtkEditable *find = open_local_find(window);
    gtk_editable_set_text(find, "Finale");
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    assert_local_find_count(window, 0, 13);
    g_assert_false(geezer_controller_loading_continuation(controller));
    g_signal_emit_by_name(find, "stop-search");
    for (guint i = 0; i < 4; ++i) gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    double page = gtk_adjustment_get_page_size(adj), end = gtk_adjustment_get_upper(adj) - page;
    g_assert_cmpfloat(end, >, page);
    gtk_adjustment_set_value(adj, end - page);
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_assert_false(geezer_controller_loading_continuation(controller));
    g_assert_cmpuint(listing->releases_length, ==, 12);
    gtk_adjustment_set_value(adj, end - page / 4);
    while (listing->releases_length == 12 && !listing->releases_failed) g_main_context_iteration(NULL, TRUE);
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_assert_true(listing->releases_has_more);
    g_assert_false(geezer_controller_loading_continuation(controller));
    g_assert_cmpuint(listing->releases_length, ==, 62);
    assert_release_group(groups, 0, "Albums", 24);
    find = open_local_find(window);
    gtk_editable_set_text(find, "Harbour");
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    assert_local_find_count(window, 1, 63);
    assert_card_path(assert_release_group(groups, 0, "Albums", 1), 0, "/album/1061");
    g_assert_false(geezer_controller_loading_continuation(controller));
    g_signal_emit_by_name(find, "stop-search");
    for (guint i = 0; i < 4; ++i) gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    assert_release_group(groups, 0, "Albums", 24);
    for (guint n = 36; n <= 60; n += 12) {
        scroll_release_batch(window);
        assert_release_group(groups, 0, "Albums", n);
        g_assert_cmpuint(listing->releases_length, ==, 62);
        g_assert_false(geezer_controller_loading_continuation(controller));
    }
    scroll_release_batch(window);
    assert_card_path(assert_release_group(groups, 0, "Albums", 62), 61, "/album/1061");
    gtk_adjustment_set_value(adj, gtk_adjustment_get_upper(adj) - gtk_adjustment_get_page_size(adj));
    wait_for_discography(controller);
    g_assert_cmpuint(listing->releases_length, ==, 63);
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    assert_card_path(assert_release_group(groups, 0, "Albums", 63), 62, "/album/1062");
    assert_release_status(window, "63 releases loaded");
}

static void test_artist_scroll_pages(void) { run_display_fixture(check_artist_scroll_pages); }

static void check_artist_server_order(GeezerApplication *application, GtkWindow *window)
{
    GeezerController *controller = geezer_application_test_controller(application);
    gint *fail_alpha = g_new(gint, 1);
    *fail_alpha = TRUE;
    g_object_set_data_full(G_OBJECT(controller), "fixture-fail-alpha", fail_alpha, g_free);
    geezer_controller_test_set_transport(controller, ordered_artist_transport, fail_alpha);
    GeezerConfig config = {.active_id="42", .arl=g_strnfill(64, 'a'), .quality=g_strdup("MP3_128")};
    geezer_controller_set_account(controller, &config);
    geezer_config_clear(&config);
    while (!geezer_controller_authenticated(controller) || geezer_controller_browsing(controller) ||
           geezer_controller_refreshing_favourites(controller)) g_main_context_iteration(NULL, TRUE);
    geezer_application_test_navigate(application, "/artist/77");
    while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
    GtkWidget *heading = find_named(GTK_WIDGET(window), "artist-discography-heading");
    g_assert_nonnull(heading);
    GtkDropDown *sort = GTK_DROP_DOWN(find_named(heading, "catalogue-sort"));
    g_assert_true(gtk_widget_is_visible(GTK_WIDGET(sort)));
    GtkStringList *options = GTK_STRING_LIST(gtk_drop_down_get_model(sort));
    g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(options)), ==, 3);
    g_assert_cmpstr(gtk_string_list_get_string(options, 0), ==, "Release date");
    g_assert_cmpstr(gtk_string_list_get_string(options, 1), ==, "A-Z");
    g_assert_cmpstr(gtk_string_list_get_string(options, 2), ==, "Most played");
    g_assert_cmpuint(gtk_drop_down_get_selected(sort), ==, 2);
    assert_discography_order(window, "/album/302", "/album/301", "/album/303");
    GtkWidget *top = find_named(GTK_WIDGET(window), "artist-top-tracks");
    GtkWidget *track = g_object_ref(gtk_widget_get_first_child(top));
    guint64 revision = geezer_application_test_queue_revision(application);

    choose_sort(sort, "Release date");
    /* No main-context delivery yet: the first page is in flight. */
    g_assert_true(geezer_controller_loading_continuation(controller));
    artist_groups(window, 0);
    g_assert_true(gtk_widget_is_visible(GTK_WIDGET(sort)));
    g_assert_true(gtk_widget_is_sensitive(GTK_WIDGET(sort)));
    choose_sort(sort, "A-Z");
    wait_for_discography(controller);
    assert_release_retry(window, TRUE);
    artist_groups(window, 0);
    g_assert_true(gtk_widget_is_visible(GTK_WIDGET(sort)));
    g_assert_true(gtk_widget_is_sensitive(GTK_WIDGET(sort)));
    choose_sort(sort, "Release date");
    assert_release_retry(window, FALSE);
    /* Even the single first result can overflow a short window. */
    GtkAdjustment *adj = discography_scroll(window);
    while (geezer_controller_listing(controller)->releases_length == 1 || geezer_controller_loading_continuation(controller)) {
        gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
        gtk_adjustment_set_value(adj, gtk_adjustment_get_upper(adj));
    }
    wait_for_discography(controller);
    assert_discography_order(window, "/album/301", "/album/303", "/album/302");
    choose_sort(sort, "A-Z");
    wait_for_discography(controller);
    assert_release_retry(window, TRUE);
    g_atomic_int_set(fail_alpha, FALSE);
    g_signal_emit_by_name(find_named(GTK_WIDGET(window), "artist-releases-more"), "clicked");
    wait_for_discography(controller);
    assert_release_retry(window, FALSE);
    assert_discography_order(window, "/album/303", "/album/301", "/album/302");
    g_assert_true(track == gtk_widget_get_first_child(find_named(GTK_WIDGET(window), "artist-top-tracks")));
    g_object_unref(track);

    g_action_group_activate_action(G_ACTION_GROUP(application), "back", NULL);
    while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/");
    g_action_group_activate_action(G_ACTION_GROUP(application), "forward", NULL);
    while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpuint(gtk_drop_down_get_selected(sort), ==, sort_option(sort, "A-Z"));
    assert_discography_order(window, "/album/303", "/album/301", "/album/302");
    choose_sort(sort, "Most played");
    wait_for_discography(controller);
    assert_discography_order(window, "/album/302", "/album/301", "/album/303");
    g_assert_cmpuint(geezer_application_test_queue_revision(application), ==, revision);
}

static void test_artist_server_order(void)
{ run_display_fixture(check_artist_server_order); }

typedef struct {
    GAsyncQueue *similar_gate;
    gint similar_reads, bio_reads, featured_reads, featured_continuations;
    gboolean long_discography;
} ArtistPanesUi;

enum { SIMILAR_EMPTY = 1, SIMILAR_CARDS, SIMILAR_FIRST, SIMILAR_NEXT, SIMILAR_FAIL, SIMILAR_LAST };

static void artist_panes_ui_free(gpointer data)
{
    ArtistPanesUi *ui = data;
    g_async_queue_unref(ui->similar_gate);
    g_free(ui);
}

static gchar *featured_page_response(ArtistPanesUi *ui, const gchar *json)
{
    cJSON *body = geezer_json_parse(json);
    const gchar *query = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(body, "query"));
    const cJSON *vars = cJSON_GetObjectItemCaseSensitive(body, "variables");
    g_assert_nonnull(query);
    g_assert_nonnull(strstr(query, "query GeezerArtistFeatured("));
    g_assert_nonnull(strstr(query, "artist(artistId:$artistId)"));
    g_assert_nonnull(strstr(query, "roles:[FEATURED]"));
    g_assert_nonnull(strstr(query, "mode:ALL"));
    g_assert_nonnull(strstr(query, "onlyCanonical:true"));
    g_assert_cmpstr(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(vars, "artistId")), ==, "77");
    const gchar *order = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(vars, "order"));
    const cJSON *after = cJSON_GetObjectItemCaseSensitive(vars, "after");
    gboolean empty = !g_strcmp0(order, "ALPHA"), first = cJSON_IsNull(after);
    if (!empty) g_assert_cmpstr(order, ==, "RANK");
    g_atomic_int_inc(&ui->featured_reads);
    if (!first) {
        g_assert_false(empty);
        g_assert_cmpstr(cJSON_GetStringValue(after), ==, "guest-next");
        if (!ui->long_discography && g_atomic_int_add(&ui->featured_continuations, 1) == 0) {
            cJSON_Delete(body);
            return g_strdup("{\"errors\":[{\"message\":\"Synthetic continuation failure\"}]}");
        }
    }
    cJSON *edges, *root = discography_fixture_connection("77", !empty && first,
                                                         !empty && first ? "guest-next" : NULL, &edges);
    if (!empty && first) {
        cJSON *node = discography_fixture_node(edges, "701", "Guest Session", "ALBUM");
        cJSON *credits = cJSON_AddArrayToObject(cJSON_AddObjectToObject(node, "contributors"), "edges");
        cJSON *edge = cJSON_CreateObject();
        cJSON_AddItemToArray(credits, edge);
        cJSON *artist = cJSON_AddObjectToObject(edge, "node");
        cJSON_AddStringToObject(artist, "id", "92");
        cJSON_AddStringToObject(artist, "name", "Copper Quartet");
        /* A later main-credit page claims this release. */
        discography_fixture_node(edges, ui->long_discography ? "1061" : "702", "Interlude", "EP");
    } else if (ui->long_discography) {
        for (guint i = 703; i <= 727; ++i) {
            g_autofree gchar *id = g_strdup_printf("%u", i);
            discography_fixture_node(edges, id, "Guest appearance", "EP");
        }
    } else if (!empty) discography_fixture_node(edges, "703", "Encore", "EP");
    gchar *reply = geezer_json_print(root);
    cJSON_Delete(root);
    cJSON_Delete(body);
    return reply;
}

static int artist_panes_transport(void *data, const char *url, const char *json, const char *cookie,
                                  unsigned char **out, size_t *length, char *error, size_t error_size)
{
    ArtistPanesUi *ui = data;
    if (g_str_has_prefix(url, "https://api.deezer.com/artist/77/related?")) {
        g_assert_null(cookie);
        g_assert_null(json);
        g_atomic_int_inc(&ui->similar_reads);
        gint reply = GPOINTER_TO_INT(g_async_queue_timeout_pop(ui->similar_gate, 10 * G_TIME_SPAN_SECOND));
        g_assert_cmpint(reply, >=, SIMILAR_EMPTY);
        guint start = reply == SIMILAR_NEXT ? 25 : reply == SIMILAR_LAST || reply == SIMILAR_FAIL ? 50 : 0;
        if (reply >= SIMILAR_FIRST) {
            g_autofree gchar *suffix = g_strdup_printf("index=%u&limit=25", start);
            g_assert_true(g_str_has_suffix(url, suffix));
        }
        if (reply == SIMILAR_FAIL) {
            g_strlcpy(error, "Failed to load similar artists", error_size);
            return -1;
        }
        GString *page = g_string_new("{\"data\":[");
        guint total = reply == SIMILAR_EMPTY ? 0 : reply == SIMILAR_CARDS ? 24 : 52;
        for (guint i = start; i < MIN(start + 25, total); ++i)
            g_string_append_printf(page, "%s{\"id\":%u,\"name\":\"Peer %u%s\"}", i == start ? "" : ",", 78 + i, 78 + i,
                                   i == 0 ? " Quartet" : "");
        g_string_append_printf(page, "],\"total\":%u}", total);
        *out = (unsigned char *)g_string_free(page, FALSE);
    } else if (!strcmp(url, "https://pipe.deezer.com/api") && json && strstr(json, "GeezerArtistFeatured")) {
        g_assert_null(cookie);
        g_assert_null(strstr(json, "Encore"));
        *out = (unsigned char *)featured_page_response(ui, json);
    } else if (!strcmp(url, "https://pipe.deezer.com/api") && json && strstr(json, "bio")) {
        g_assert_null(cookie);
        *out = (unsigned char *)g_strdup(g_atomic_int_add(&ui->bio_reads, 1) == 0 ?
            "{\"errors\":[{\"message\":\"Synthetic failure\"}]}" :
            "{\"data\":{\"artist\":{\"id\":\"77\",\"bio\":{\"full\":\"<p>A &amp; B play &lt;i&gt;jazz&lt;/i&gt;.</p>"
            "<p>They met on tour.</p><p>Their second jazz album was recorded live.</p>\"}}}}");
    } else if (!strcmp(url, "https://api.deezer.com/artist/92")) {
        *out = (unsigned char *)g_strdup("{\"id\":92,\"name\":\"Peer 92\"}");
    } else {
        if (ui->long_discography) return scrolling_artist_transport(NULL, url, json, cookie, out, length, error, error_size);
        gint fail_alpha = FALSE;
        return ordered_artist_transport(&fail_alpha, url, json, cookie, out, length, error, error_size);
    }
    *length = strlen((const char *)*out);
    return 0;
}

static GtkStack *artist_pane_stack(GtkWindow *window)
{
    GtkWidget *switcher = find_named(GTK_WIDGET(window), "artist-pane-switcher");
    g_assert_true(GTK_IS_STACK_SWITCHER(switcher));
    g_assert_true(gtk_widget_is_visible(switcher));
    g_assert_true(gtk_widget_is_sensitive(switcher));
    g_assert_true(gtk_widget_get_next_sibling(switcher) == find_named(GTK_WIDGET(window), "local-find-button"));
    GtkStack *stack = gtk_stack_switcher_get_stack(GTK_STACK_SWITCHER(switcher));
    g_assert_true(GTK_IS_STACK(stack));
    return stack;
}

static void choose_artist_pane(GtkWindow *window, const gchar *name, const gchar *title)
{
    GtkStack *stack = artist_pane_stack(window);
    GtkWidget *child = gtk_stack_get_child_by_name(stack, name);
    g_assert_nonnull(child);
    GtkStackPage *page = gtk_stack_get_page(stack, child);
    g_assert_true(gtk_stack_page_get_visible(page));
    g_assert_cmpstr(gtk_stack_page_get_title(page), ==, title);
    gtk_stack_set_visible_child_name(stack, name);
    g_assert_cmpstr(gtk_stack_get_visible_child_name(stack), ==, name);
}

static ArtistPanesUi *start_artist_pages(GeezerApplication *app, GtkWindow *window, gboolean long_discography)
{
    GeezerController *controller = geezer_application_test_controller(app);
    ArtistPanesUi *ui = g_new0(ArtistPanesUi, 1);
    ui->long_discography = long_discography;
    ui->similar_gate = g_async_queue_new();
    g_object_set_data_full(G_OBJECT(controller), "artist-panes-ui", ui, artist_panes_ui_free);
    geezer_controller_test_set_transport(controller, artist_panes_transport, ui);
    connect_playlist_account(controller);
    geezer_application_test_navigate(app, "/artist/77");
    while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
    /* A compact breakpoint transition temporarily unmaps the browser. */
    GtkWidget *find = find_named(GTK_WIDGET(window), "local-find-button");
    do gtk_test_widget_wait_for_draw(GTK_WIDGET(window)); while (!gtk_widget_get_mapped(find));
    GtkStack *stack = artist_pane_stack(window);
    g_assert_cmpstr(gtk_stack_get_visible_child_name(stack), ==, "music");
    g_assert_nonnull(find_track_row(gtk_stack_get_visible_child(stack), "Top track"));
    if (long_discography) assert_release_group(artist_groups(window, 1), 0, "Albums", 12);
    else assert_discography_order(window, "/album/302", "/album/301", "/album/303");
    g_assert_false(geezer_controller_artist_pane_loading(controller, GEEZER_ARTIST_SIMILAR));
    g_assert_false(geezer_controller_artist_pane_loading(controller, GEEZER_ARTIST_BIO));
    g_assert_cmpint(g_atomic_int_get(&ui->similar_reads), ==, 0);
    g_assert_cmpint(g_atomic_int_get(&ui->bio_reads), ==, 0);
    return ui;
}

static ArtistPanesUi *start_compact_artist_pages(GeezerApplication *app, GtkWindow *window, gboolean long_discography)
{
    /* Request the resize after the initial artist page has drawn. Find can
     * still be mapped at the old width; only compact mode maps Library. */
    ArtistPanesUi *ui = start_artist_pages(app, window, long_discography);
    GtkWidget *menu = find_named(GTK_WIDGET(window), "library-menu");
    GtkWidget *find = find_named(GTK_WIDGET(window), "local-find-button");
    gtk_window_set_default_size(window, 760, 620);
    do gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    while (!gtk_widget_get_mapped(menu) || !gtk_widget_get_mapped(find));
    return ui;
}

static void check_artist_card_lifetime(GeezerApplication *app, GtkWindow *window)
{
    ArtistPanesUi *ui = start_compact_artist_pages(app, window, TRUE);
    GeezerController *controller = geezer_application_test_controller(app);
    const GeezerListing *artist = geezer_controller_listing(controller);
    GtkWidget *groups = artist_groups(window, 1);
    scroll_release_batch(window);
    assert_release_group(groups, 0, "Albums", 24);
    GtkEditable *find = open_local_find(window);
    gtk_editable_set_text(find, "Harbour");
    GtkWidget *card = assert_card_path(assert_release_group(groups, 0, "Albums", 1), 0, "/album/1061");
    GWeakRef weak;
    g_weak_ref_init(&weak, card);
    g_autoptr(GListModel) sections = gtk_widget_observe_children(groups);
    RowChanges changes = {0};
    g_signal_connect(sections, "items-changed", G_CALLBACK(record_row_changes), &changes);
    choose_artist_pane(window, "bio", "Bio");
    /* Exactly one removal: clearing Find must not recreate the ordinary cards first. */
    g_assert_cmpuint(changes.calls, ==, 1);
    g_assert_cmpuint(changes.removed, ==, 1);
    g_assert_cmpuint(changes.added, ==, 0);
    g_assert_null(g_weak_ref_get(&weak));
    g_weak_ref_clear(&weak);
    g_assert_cmpstr(gtk_editable_get_text(find), ==, "");
    artist_groups(window, 0);
    choose_artist_pane(window, "music", "Music");
    assert_card_path(assert_release_group(groups, 0, "Albums", 24), 23, "/album/1023");
    g_assert_cmpuint(artist->releases_length, ==, 62);
    g_assert_false(geezer_controller_loading_continuation(controller));

    /* A normal page can finish while Similar is visible. Keep the data, not the widgets. */
    geezer_controller_load_more_releases(controller);
    g_assert_true(geezer_controller_loading_continuation(controller));
    g_async_queue_push(ui->similar_gate, GINT_TO_POINTER(SIMILAR_CARDS));
    choose_artist_pane(window, "similar", "Similar artists");
    artist_groups(window, 0);
    wait_for_discography(controller);
    while (!geezer_controller_similar_artists(controller)) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpuint(artist->releases_length, ==, 63);
    artist_groups(window, 0);
    choose_artist_pane(window, "music", "Music");
    assert_release_group(groups, 0, "Albums", 24);
    g_signal_handlers_disconnect_by_data(sections, &changes);
}

static void test_artist_card_lifetime(void) { run_display_fixture(check_artist_card_lifetime); }

static GtkExpander *featured_expander(GtkWindow *window)
{
    GtkWidget *music = gtk_stack_get_visible_child(artist_pane_stack(window));
    GtkWidget *heading = find_named(music, "artist-discography-heading");
    g_assert_nonnull(heading);
    GtkWidget *section = gtk_widget_get_parent(heading);
    const gchar *before[] = {"artist-releases", "artist-releases-status", "artist-releases-more"};
    for (guint i = 0; i < G_N_ELEMENTS(before); ++i) {
        GtkWidget *item = find_named(section, before[i]);
        g_assert_nonnull(item);
        g_assert_true(gtk_widget_get_parent(item) == section);
    }
    GtkWidget *last = gtk_widget_get_last_child(section);
    g_assert_true(GTK_IS_EXPANDER(last));
    g_assert_cmpstr(gtk_widget_get_name(last), ==, "artist-featured");
    g_assert_cmpstr(gtk_expander_get_label(GTK_EXPANDER(last)), ==, "Featured in");
    g_assert_true(gtk_widget_is_visible(last));
    return GTK_EXPANDER(last);
}

static GtkFlowBox *featured_grid(GtkExpander *expander)
{
    GtkWidget *box = gtk_expander_get_child(expander);
    g_assert_true(GTK_IS_BOX(box));
    GtkWidget *grid = find_named(box, "artist-featured-grid");
    g_assert_true(GTK_IS_FLOW_BOX(grid));
    return GTK_FLOW_BOX(grid);
}

static GtkWidget *assert_featured_footer(GtkExpander *expander, const gchar *label)
{
    GtkWidget *button = gtk_widget_get_last_child(gtk_expander_get_child(expander));
    g_assert_true(GTK_IS_BUTTON(button));
    g_assert_cmpint(gtk_widget_is_visible(button), ==, label != NULL);
    if (label) {
        g_assert_true(gtk_widget_is_sensitive(button));
        g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(button)), ==, label);
    }
    return button;
}

static void wait_featured_reads(GeezerController *controller, ArtistPanesUi *ui, gint expected)
{
    while (geezer_controller_artist_pane_loading(controller, GEEZER_ARTIST_FEATURED))
        g_main_context_iteration(NULL, TRUE);
    g_assert_cmpint(g_atomic_int_get(&ui->featured_reads), ==, expected);
}

static void scroll_artist_page(GtkWindow *window, gint *reads, gint expected)
{
    GtkAdjustment *adj = discography_scroll(window);
    for (guint i = 0; i < 6; ++i) gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    double page = gtk_adjustment_get_page_size(adj), end = gtk_adjustment_get_upper(adj) - page;
    g_assert_cmpfloat(end, >, 0);
    g_assert_cmpint(g_atomic_int_get(reads), ==, expected - 1);
    gtk_adjustment_set_value(adj, end - MIN(page / 4, end / 2));
    gint64 deadline = g_get_monotonic_time() + 2 * G_TIME_SPAN_SECOND;
    while (g_atomic_int_get(reads) < expected && g_get_monotonic_time() < deadline)
        gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_assert_cmpint(g_atomic_int_get(reads), ==, expected);
}

static void check_artist_featured_find_paging(GeezerApplication *app, GtkWindow *window)
{
    ArtistPanesUi *ui = start_compact_artist_pages(app, window, FALSE);
    GeezerController *controller = geezer_application_test_controller(app);
    GtkExpander *expander = featured_expander(window);
    g_assert_false(gtk_expander_get_expanded(expander));
    GtkEditable *find = open_local_find(window);
    gtk_editable_set_text(find, "quartet");
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    assert_local_find_count(window, 0, 4); /* Top track and three main releases. */
    wait_featured_reads(controller, ui, 0);
    gtk_editable_set_text(find, "");
    g_assert_false(gtk_expander_get_expanded(expander));

    gtk_expander_set_expanded(expander, TRUE);
    wait_featured_reads(controller, ui, 1);
    GtkFlowBox *grid = featured_grid(expander);
    GtkWidget *card = assert_card_path(grid, 0, "/album/701");
    g_assert_nonnull(find_visible_label(card, "Guest Session"));
    GtkWidget *credit = find_visible_label(card, "Copper Quartet");
    g_assert_nonnull(credit);
    g_assert_nonnull(strstr(gtk_label_get_label(GTK_LABEL(credit)), "href=\"https://www.deezer.com/artist/92\""));
    assert_card_path(grid, 1, "/album/702");
    assert_featured_footer(expander, NULL);

    /* A cached page outlives its card widgets, but is outside Find until reopened. */
    gtk_expander_set_expanded(expander, FALSE);
    GtkWidget *content = gtk_expander_get_child(expander);
    g_assert_true(!content || !find_named(content, "card-open-button"));
    gtk_editable_set_text(find, "qUaRtEt");
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    assert_local_find_count(window, 0, 4);
    g_assert_false(gtk_expander_get_expanded(expander));
    g_assert_false(gtk_widget_is_visible(GTK_WIDGET(expander)));
    wait_featured_reads(controller, ui, 1);
    gtk_editable_set_text(find, "");
    g_assert_false(gtk_expander_get_expanded(expander));
    g_assert_true(gtk_widget_is_visible(GTK_WIDGET(expander)));
    gtk_expander_set_expanded(expander, TRUE);
    wait_featured_reads(controller, ui, 1);

    gtk_editable_set_text(find, "qUaRtEt");
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    assert_local_find_count(window, 1, 6);
    grid = featured_grid(expander);
    g_assert_cmpuint(visible_child_count(GTK_WIDGET(grid)), ==, 1);
    g_assert_true(gtk_widget_get_mapped(assert_card_path(grid, 0, "/album/701")));
    assert_featured_footer(expander, NULL);
    g_assert_cmpuint(widget_child_count(GTK_WIDGET(grid)), ==, 1);
    gtk_editable_set_text(find, "Encore");
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    assert_local_find_count(window, 0, 6);
    assert_featured_footer(expander, NULL);
    GtkWidget *action = find_named(GTK_WIDGET(window), "local-find-action");
    g_assert_true(gtk_widget_get_mapped(action));
    g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(action)), ==, "Stop");
    wait_featured_reads(controller, ui, 1);
    gtk_editable_set_text(find, "");
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    assert_local_find_count(window, 6, 6);
    grid = featured_grid(expander);
    g_assert_cmpuint(visible_child_count(GTK_WIDGET(grid)), ==, 2);
    assert_card_path(grid, 0, "/album/701");
    assert_card_path(grid, 1, "/album/702");
    wait_featured_reads(controller, ui, 1);
    assert_featured_footer(expander, NULL);
    scroll_artist_page(window, &ui->featured_reads, 2);
    wait_featured_reads(controller, ui, 2);
    assert_card_path(featured_grid(expander), 0, "/album/701");
    GtkAdjustment *adj = discography_scroll(window);
    gtk_adjustment_set_value(adj, gtk_adjustment_get_upper(adj));
    for (guint i = 0; i < 4; ++i) gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    wait_featured_reads(controller, ui, 2);
    assert_release_retry(window, FALSE);
    g_signal_emit_by_name(assert_featured_footer(expander, "Retry"), "clicked");
    wait_featured_reads(controller, ui, 3);
    grid = featured_grid(expander);
    g_assert_cmpuint(visible_child_count(GTK_WIDGET(grid)), ==, 3);
    assert_card_path(grid, 0, "/album/701");
    assert_card_path(grid, 1, "/album/702");
    assert_card_path(grid, 2, "/album/703");
    assert_featured_footer(expander, NULL);
    assert_discography_order(window, "/album/302", "/album/301", "/album/303");
}

static void check_artist_featured_sort_empty_back(GeezerApplication *app, GtkWindow *window)
{
    ArtistPanesUi *ui = start_compact_artist_pages(app, window, FALSE);
    GeezerController *controller = geezer_application_test_controller(app);
    GtkDropDown *sort = GTK_DROP_DOWN(find_named(GTK_WIDGET(window), "catalogue-sort"));
    choose_sort(sort, "A-Z");
    wait_for_discography(controller);
    GtkExpander *expander = featured_expander(window);
    g_assert_false(gtk_expander_get_expanded(expander));
    wait_featured_reads(controller, ui, 0);
    gtk_expander_set_expanded(expander, TRUE);
    wait_featured_reads(controller, ui, 1);
    const GeezerListing *empty = geezer_controller_featured_releases(controller);
    g_assert_nonnull(empty);
    g_assert_cmpuint(empty->length, ==, 0);
    g_assert_null(gtk_widget_get_first_child(GTK_WIDGET(featured_grid(expander))));
    GtkWidget *status = find_widget(gtk_expander_get_child(expander), GTK_TYPE_LABEL);
    g_assert_true(GTK_IS_LABEL(status));
    g_assert_true(gtk_widget_get_mapped(status));
    g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(status)), !=, "");
    assert_featured_footer(expander, NULL);
    gtk_expander_set_expanded(expander, FALSE);
    gtk_expander_set_expanded(expander, TRUE);
    wait_featured_reads(controller, ui, 1);
    g_assert_true(gtk_expander_get_expanded(expander));
    assert_featured_footer(expander, NULL);

    choose_sort(sort, "Most played");
    wait_for_discography(controller);
    wait_featured_reads(controller, ui, 2);
    expander = featured_expander(window);
    g_assert_true(gtk_expander_get_expanded(expander));
    GtkWidget *card = assert_card_path(featured_grid(expander), 0, "/album/701");
    GtkWidget *credit = find_visible_label(card, "Copper Quartet");
    g_assert_nonnull(credit);
    activate_caption(credit, "/artist/92");
    while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/artist/92");
    g_assert_false(gtk_expander_get_expanded(featured_expander(window)));
    wait_featured_reads(controller, ui, 2);

    g_action_group_activate_action(G_ACTION_GROUP(app), "back", NULL);
    while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/artist/77");
    expander = featured_expander(window);
    g_assert_true(gtk_expander_get_expanded(expander));
    wait_featured_reads(controller, ui, 3);
    assert_card_path(featured_grid(expander), 1, "/album/702");
    assert_featured_footer(expander, NULL);
}

static void wait_artist_reads(GtkWindow *window, gint *reads, gint target)
{
    gint64 until = g_get_monotonic_time() + 3 * G_TIME_SPAN_SECOND;
    while (g_atomic_int_get(reads) < target && g_get_monotonic_time() < until)
        gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_assert_cmpint(g_atomic_int_get(reads), ==, target);
}

static void scroll_cached_cards(GtkWindow *window, GtkWidget *grid, guint target)
{
    GtkAdjustment *adj = discography_scroll(window);
    for (guint i = 0; i < 6; ++i) gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_assert_cmpfloat(gtk_adjustment_get_upper(adj), >, gtk_adjustment_get_page_size(adj));
    gtk_adjustment_set_value(adj, gtk_adjustment_get_upper(adj));
    gint64 until = g_get_monotonic_time() + 2 * G_TIME_SPAN_SECOND;
    while (widget_child_count(grid) < target && g_get_monotonic_time() < until)
        gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_assert_cmpuint(widget_child_count(grid), ==, target);
}

static void check_featured_collapse_back(GeezerApplication *app, GtkWindow *window)
{
    ArtistPanesUi *ui = start_compact_artist_pages(app, window, TRUE);
    GeezerController *controller = geezer_application_test_controller(app);
    scroll_release_batch(window);
    assert_release_group(artist_groups(window, 1), 0, "Albums", 24);
    gtk_expander_set_expanded(featured_expander(window), TRUE);
    wait_featured_reads(controller, ui, 1);
    GeezerPageState *saved = geezer_application_test_page_state(app);
    g_assert_cmpfloat(saved->scroll, >, 0);
    geezer_page_state_free(saved);

    geezer_application_test_navigate(app, "/artist/77/top");
    while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/artist/77/top");
    g_action_group_activate_action(G_ACTION_GROUP(app), "back", NULL);
    while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
    /* Collapse before the next main-context iteration can deliver Featured. */
    GtkExpander *expander = featured_expander(window);
    g_assert_true(gtk_expander_get_expanded(expander));
    g_assert_true(geezer_controller_artist_pane_loading(controller, GEEZER_ARTIST_FEATURED));
    gtk_expander_set_expanded(expander, FALSE);
    wait_featured_reads(controller, ui, 2);
    assert_release_group(artist_groups(window, 1), 0, "Albums", 24);
    scroll_release_batch(window);
    assert_release_group(artist_groups(window, 1), 0, "Albums", 36);
    gtk_expander_set_expanded(expander, TRUE);
    wait_featured_reads(controller, ui, 2);
    assert_card_path(featured_grid(expander), 0, "/album/701");
}

static void test_featured_collapse_back(void) { run_display_fixture(check_featured_collapse_back); }

static void check_featured_priority(GeezerApplication *app, GtkWindow *window)
{
    ArtistPanesUi *ui = start_compact_artist_pages(app, window, TRUE);
    GeezerController *controller = geezer_application_test_controller(app);
    GtkExpander *expander = featured_expander(window);
    gtk_expander_set_expanded(expander, TRUE);
    wait_featured_reads(controller, ui, 1);
    GtkFlowBox *grid = featured_grid(expander);
    assert_card_path(grid, 1, "/album/1061");
    GtkEditable *find = open_local_find(window);
    gtk_editable_set_text(find, "Guest");
    assert_local_find_count(window, 1, 15);
    wait_for_discography(controller);
    g_assert_cmpint(g_atomic_int_get(&ui->featured_reads), ==, 1);
    assert_local_find_count(window, 1, 65);
    wait_artist_reads(window, &ui->featured_reads, 2);
    wait_featured_reads(controller, ui, 2);
    assert_local_find_count(window, 26, 90);
    g_assert_cmpuint(widget_child_count(GTK_WIDGET(grid)), ==, 12);
    assert_card_path(grid, 1, "/album/703");
    scroll_cached_cards(window, GTK_WIDGET(grid), 24);
    gtk_editable_set_text(find, "Harbour");
    assert_local_find_count(window, 1, 90);
    g_assert_cmpuint(widget_child_count(GTK_WIDGET(grid)), ==, 0);
    g_signal_emit_by_name(find, "stop-search");
    g_assert_cmpuint(widget_child_count(GTK_WIDGET(grid)), ==, 1);
    assert_card_path(grid, 0, "/album/701");
    wait_featured_reads(controller, ui, 2);
}

static void check_featured_auto(GeezerApplication *app, GtkWindow *window)
{
    ArtistPanesUi *ui = start_compact_artist_pages(app, window, FALSE);
    GeezerController *controller = geezer_application_test_controller(app);
    GtkExpander *expander = featured_expander(window);
    gtk_expander_set_expanded(expander, TRUE);
    wait_featured_reads(controller, ui, 1);
    GtkEditable *find = open_local_find(window);
    GtkWidget *action = find_named(GTK_WIDGET(window), "local-find-action");
    gtk_editable_set_text(find, "Encore");
    assert_local_find_count(window, 0, 6);
    g_assert_true(gtk_widget_get_visible(action));
    wait_artist_reads(window, &ui->featured_reads, 2);
    wait_featured_reads(controller, ui, 2);
    g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(action)), ==, "Retry");
    assert_featured_footer(expander, NULL);
    gtk_editable_set_text(find, "quartet");
    assert_local_find_count(window, 1, 6);
    gtk_editable_set_text(find, "Encore");
    g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(action)), ==, "Retry");
    g_signal_emit_by_name(action, "clicked");
    wait_featured_reads(controller, ui, 3);
    assert_local_find_count(window, 1, 7);
    GtkFlowBox *grid = featured_grid(expander);
    g_assert_cmpuint(widget_child_count(GTK_WIDGET(grid)), ==, 1);
    assert_card_path(grid, 0, "/album/703");
    g_assert_false(gtk_widget_get_visible(action));
    gtk_editable_set_text(find, "");
    g_assert_cmpuint(widget_child_count(GTK_WIDGET(grid)), ==, 2);
    gtk_editable_set_text(find, "Encore");
    assert_local_find_count(window, 1, 7);
    gtk_expander_set_expanded(expander, FALSE);
    assert_local_find_count(window, 0, 4);
    g_assert_cmpuint(widget_child_count(GTK_WIDGET(grid)), ==, 0);
    wait_featured_reads(controller, ui, 3);
}

static void test_featured_priority(void) { run_display_fixture(check_featured_priority); }
static void test_featured_auto(void) { run_display_fixture(check_featured_auto); }
static void test_artist_featured_find_paging(void) { run_display_fixture(check_artist_featured_find_paging); }
static void test_artist_featured_sort_empty_back(void) { run_display_fixture(check_artist_featured_sort_empty_back); }

static GtkWidget *artist_similar_results(GtkWindow *window)
{
    GtkStack *stack = artist_pane_stack(window);
    g_assert_cmpstr(gtk_stack_get_visible_child_name(stack), ==, "similar");
    GtkWidget *results = find_named(gtk_stack_get_visible_child(stack), "artist-similar");
    g_assert_nonnull(results);
    return results;
}

static void check_similar_scroll(GeezerApplication *app, GtkWindow *window)
{
    ArtistPanesUi *ui = start_compact_artist_pages(app, window, FALSE);
    GeezerController *controller = geezer_application_test_controller(app);
    g_async_queue_push(ui->similar_gate, GINT_TO_POINTER(SIMILAR_FIRST));
    choose_artist_pane(window, "similar", "Similar artists");
    while (!geezer_controller_similar_artists(controller)) g_main_context_iteration(NULL, TRUE);
    GtkWidget *grid = artist_similar_results(window);
    GtkWidget *button = gtk_widget_get_last_child(gtk_widget_get_parent(grid));
    g_assert_cmpuint(visible_child_count(grid), ==, 25);
    g_assert_false(gtk_widget_get_visible(button));
    GtkEditable *find = open_local_find(window);
    gtk_editable_set_text(find, "Missing");
    for (guint i = 0; i < 4; ++i) gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    assert_local_find_count(window, 0, 25);
    g_assert_false(gtk_widget_get_visible(button));
    g_assert_cmpuint(widget_child_count(grid), ==, 0);
    g_assert_true(gtk_widget_get_visible(find_named(GTK_WIDGET(window), "local-find-action")));
    g_assert_false(geezer_controller_artist_pane_loading(controller, GEEZER_ARTIST_SIMILAR));
    g_signal_emit_by_name(find, "stop-search");
    g_assert_false(gtk_widget_get_visible(button));

    GtkAdjustment *adj = discography_scroll(window);
    gtk_adjustment_set_value(adj, gtk_adjustment_get_upper(adj));
    choose_artist_pane(window, "music", "Music");
    for (guint i = 0; i < 4; ++i) gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_assert_false(geezer_controller_artist_pane_loading(controller, GEEZER_ARTIST_SIMILAR));
    g_assert_cmpint(g_atomic_int_get(&ui->similar_reads), ==, 1);
    g_assert_cmpint(g_atomic_int_get(&ui->featured_reads), ==, 0);
    choose_artist_pane(window, "similar", "Similar artists");
    scroll_artist_page(window, &ui->similar_reads, 2);
    g_async_queue_push(ui->similar_gate, GINT_TO_POINTER(SIMILAR_NEXT));
    while (geezer_controller_artist_pane_loading(controller, GEEZER_ARTIST_SIMILAR)) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpuint(visible_child_count(grid), ==, 50);
    assert_card_path(GTK_FLOW_BOX(grid), 25, "/artist/103");
    g_assert_false(gtk_widget_get_visible(button));
    scroll_artist_page(window, &ui->similar_reads, 3);
    g_async_queue_push(ui->similar_gate, GINT_TO_POINTER(SIMILAR_FAIL));
    while (!geezer_controller_artist_pane_failed(controller, GEEZER_ARTIST_SIMILAR)) g_main_context_iteration(NULL, TRUE);
    gtk_adjustment_set_value(adj, gtk_adjustment_get_upper(adj));
    for (guint i = 0; i < 4; ++i) gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_assert_cmpint(g_atomic_int_get(&ui->similar_reads), ==, 3);
    g_assert_cmpuint(visible_child_count(grid), ==, 50);
    g_assert_true(gtk_widget_get_mapped(button));
    g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(button)), ==, "Retry");
    g_async_queue_push(ui->similar_gate, GINT_TO_POINTER(SIMILAR_LAST));
    g_signal_emit_by_name(button, "clicked");
    while (geezer_controller_artist_pane_loading(controller, GEEZER_ARTIST_SIMILAR)) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpint(g_atomic_int_get(&ui->similar_reads), ==, 4);
    g_assert_cmpuint(visible_child_count(grid), ==, 52);
    assert_card_path(GTK_FLOW_BOX(grid), 51, "/artist/129");
    g_assert_false(gtk_widget_get_visible(button));
}

static void check_similar_auto(GeezerApplication *app, GtkWindow *window)
{
    ArtistPanesUi *ui = start_compact_artist_pages(app, window, FALSE);
    GeezerController *controller = geezer_application_test_controller(app);
    GeezerArtistPane pane = GEEZER_ARTIST_SIMILAR;
    choose_artist_pane(window, "similar", "Similar artists");
    GtkEditable *find = open_local_find(window);
    GtkWidget *grid = artist_similar_results(window);
    GtkWidget *action = find_named(GTK_WIDGET(window), "local-find-action");
    gtk_editable_set_text(find, "Peer 129");
    g_async_queue_push(ui->similar_gate, GINT_TO_POINTER(SIMILAR_FIRST));
    wait_artist_reads(window, &ui->similar_reads, 2);
    assert_local_find_count(window, 0, 25);
    gtk_editable_set_text(find, "Peer 103");
    g_async_queue_push(ui->similar_gate, GINT_TO_POINTER(SIMILAR_NEXT));
    wait_artist_reads(window, &ui->similar_reads, 3);
    assert_local_find_count(window, 1, 50);
    g_assert_cmpuint(widget_child_count(grid), ==, 1);
    assert_card_path(GTK_FLOW_BOX(grid), 0, "/artist/103");
    g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(action)), ==, "Stop");
    g_signal_emit_by_name(action, "clicked");
    g_assert_false(geezer_controller_artist_pane_loading(controller, pane));
    g_async_queue_push(ui->similar_gate, GINT_TO_POINTER(SIMILAR_LAST));
    gtk_editable_set_text(find, "Peer 129");
    g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(action)), ==, "Resume");
    assert_local_find_count(window, 0, 50);
    g_async_queue_push(ui->similar_gate, GINT_TO_POINTER(SIMILAR_LAST));
    g_signal_emit_by_name(action, "clicked");
    wait_artist_reads(window, &ui->similar_reads, 4);
    while (geezer_controller_artist_pane_loading(controller, pane)) g_main_context_iteration(NULL, TRUE);
    assert_local_find_count(window, 1, 52);
    assert_card_path(GTK_FLOW_BOX(grid), 0, "/artist/129");
    g_assert_false(gtk_widget_get_visible(action));
    gtk_editable_set_text(find, "Peer");
    assert_local_find_count(window, 52, 52);
    g_assert_cmpuint(widget_child_count(grid), ==, 25);
    scroll_cached_cards(window, grid, 50);
    g_signal_emit_by_name(find, "stop-search");
    g_assert_cmpuint(widget_child_count(grid), ==, 25);
    scroll_cached_cards(window, grid, 50);
    find = open_local_find(window);
    gtk_editable_set_text(find, "Peer 129");
    assert_local_find_count(window, 1, 52);
    g_assert_cmpint(g_atomic_int_get(&ui->similar_reads), ==, 4);
    g_assert_cmpint(g_atomic_int_get(&ui->featured_reads), ==, 0);
}

static void check_similar_departure(GeezerApplication *app, GtkWindow *window)
{
    ArtistPanesUi *ui = start_artist_pages(app, window, FALSE);
    GeezerController *controller = geezer_application_test_controller(app);
    g_async_queue_push(ui->similar_gate, GINT_TO_POINTER(SIMILAR_FIRST));
    choose_artist_pane(window, "similar", "Similar artists");
    GtkEditable *find = open_local_find(window);
    gtk_editable_set_text(find, "Peer 129");
    wait_artist_reads(window, &ui->similar_reads, 2);
    choose_artist_pane(window, "music", "Music");
    g_assert_false(geezer_controller_artist_pane_loading(controller, GEEZER_ARTIST_SIMILAR));
    g_async_queue_push(ui->similar_gate, GINT_TO_POINTER(SIMILAR_NEXT));
    choose_artist_pane(window, "similar", "Similar artists");
    g_assert_cmpuint(widget_child_count(artist_similar_results(window)), ==, 25);
    find = open_local_find(window);
    gtk_editable_set_text(find, "Peer 129");
    wait_artist_reads(window, &ui->similar_reads, 3);
    gtk_window_close(window);
    g_assert_false(geezer_controller_artist_pane_loading(controller, GEEZER_ARTIST_SIMILAR));
    g_async_queue_push(ui->similar_gate, GINT_TO_POINTER(SIMILAR_NEXT));
    g_assert_cmpuint(geezer_controller_similar_artists(controller)->length, ==, 25);
}

static void test_similar_departure(void) { run_display_fixture(check_similar_departure); }
static void test_similar_auto(void) { run_display_fixture(check_similar_auto); }
static void test_similar_scroll(void) { run_display_fixture(check_similar_scroll); }

static void check_artist_pane_switches(GeezerApplication *app, GtkWindow *window)
{
    ArtistPanesUi *ui = start_artist_pages(app, window, FALSE);
    GeezerController *controller = geezer_application_test_controller(app);
    GtkEditable *entry = open_local_find(window);
    gtk_editable_set_text(entry, "Top");
    GtkSearchBar *bar = GTK_SEARCH_BAR(gtk_widget_get_ancestor(GTK_WIDGET(entry), GTK_TYPE_SEARCH_BAR));
    GtkWidget *find = find_named(GTK_WIDGET(window), "local-find-button");
    choose_artist_pane(window, "bio", "Bio");
    g_assert_false(gtk_widget_get_visible(find));
    g_assert_false(gtk_search_bar_get_search_mode(bar));
    g_assert_null(gtk_search_bar_get_key_capture_widget(bar));
    g_assert_cmpstr(gtk_editable_get_text(entry), ==, "");
    while (!geezer_controller_artist_pane_failed(controller, GEEZER_ARTIST_BIO)) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpint(g_atomic_int_get(&ui->bio_reads), ==, 1);
    g_assert_cmpint(g_atomic_int_get(&ui->similar_reads), ==, 0);
    GtkWidget *bio = gtk_stack_get_visible_child(artist_pane_stack(window));
    GtkWidget *label = find_visible_label(bio, "Retry");
    g_assert_nonnull(label);
    GtkWidget *retry = gtk_widget_get_ancestor(label, GTK_TYPE_BUTTON);
    g_assert_true(GTK_IS_BUTTON(retry));
    g_assert_true(gtk_widget_is_sensitive(retry));
    g_signal_emit_by_name(retry, "clicked");
    /* No main-context iteration between Retry and Music: even a fast worker
     * cannot deliver its successful response until after the switch. */
    g_assert_true(geezer_controller_artist_pane_loading(controller, GEEZER_ARTIST_BIO));
    choose_artist_pane(window, "music", "Music");
    g_assert_true(gtk_widget_get_visible(find));
    g_assert_nonnull(gtk_search_bar_get_key_capture_widget(bar));
    while (geezer_controller_artist_pane_loading(controller, GEEZER_ARTIST_BIO)) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpstr(gtk_stack_get_visible_child_name(artist_pane_stack(window)), ==, "music");
    choose_artist_pane(window, "bio", "Bio");
    while (!geezer_controller_artist_bio(controller)) g_main_context_iteration(NULL, TRUE);
    bio = gtk_stack_get_visible_child(artist_pane_stack(window));
    label = find_named(bio, "artist-bio-text");
    g_assert_true(GTK_IS_LABEL(label));
    g_assert_true(gtk_widget_is_visible(label));
    const gchar *full_bio = "A & B play <i>jazz</i>.\n\nThey met on tour.\n\nTheir second jazz album was recorded live.";
    g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(label)), ==, full_bio);
    g_assert_cmpint(g_atomic_int_get(&ui->bio_reads), ==, 2);
    g_assert_null(find_visible_label(bio, "Retry"));
    g_assert_cmpint(g_atomic_int_get(&ui->similar_reads), ==, 0);

    g_assert_true(gtk_label_get_selectable(GTK_LABEL(label)));

    g_async_queue_push(ui->similar_gate, GINT_TO_POINTER(SIMILAR_EMPTY));
    choose_artist_pane(window, "similar", "Similar artists");
    g_assert_true(gtk_widget_get_visible(find));
    g_assert_nonnull(gtk_search_bar_get_key_capture_widget(bar));
    while (!geezer_controller_similar_artists(controller)) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpuint(geezer_controller_similar_artists(controller)->length, ==, 0);
    g_assert_cmpint(g_atomic_int_get(&ui->similar_reads), ==, 1);
    g_assert_null(find_named(gtk_stack_get_visible_child(artist_pane_stack(window)), "card-open-button"));
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/artist/77");

    choose_artist_pane(window, "bio", "Bio");
    g_assert_false(gtk_widget_get_visible(find));
    g_assert_null(gtk_search_bar_get_key_capture_widget(bar));
    label = find_named(gtk_stack_get_visible_child(artist_pane_stack(window)), "artist-bio-text");
    g_assert_true(GTK_IS_LABEL(label));
    g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(label)), ==, full_bio);
    g_assert_false(geezer_controller_artist_pane_loading(controller, GEEZER_ARTIST_BIO));
    g_assert_cmpint(g_atomic_int_get(&ui->bio_reads), ==, 2);
}

static GtkWidget *similar_peer_button(GtkWindow *window)
{
    GtkWidget *label = find_visible_label(artist_similar_results(window), "Peer 92");
    g_assert_nonnull(label);
    GtkWidget *button = gtk_widget_get_ancestor(label, GTK_TYPE_BUTTON);
    g_assert_true(GTK_IS_BUTTON(button));
    g_assert_cmpstr(gtk_actionable_get_action_name(GTK_ACTIONABLE(button)), ==, "app.browse");
    return button;
}

static void check_artist_pane_back(GeezerApplication *app, GtkWindow *window)
{
    ArtistPanesUi *ui = start_artist_pages(app, window, FALSE);
    GeezerController *controller = geezer_application_test_controller(app);
    g_async_queue_push(ui->similar_gate, GINT_TO_POINTER(SIMILAR_CARDS));
    choose_artist_pane(window, "similar", "Similar artists");
    while (!geezer_controller_similar_artists(controller)) g_main_context_iteration(NULL, TRUE);
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    GtkWidget *button = similar_peer_button(window);
    GtkWidget *scroll = gtk_widget_get_ancestor(button, GTK_TYPE_SCROLLED_WINDOW);
    g_assert_true(GTK_IS_SCROLLED_WINDOW(scroll));
    GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroll));
    graphene_rect_t bounds;
    g_assert_true(gtk_widget_compute_bounds(button, scroll, &bounds));
    gdouble height = gtk_adjustment_get_page_size(adj);
    gdouble saved = CLAMP(floor(gtk_adjustment_get_value(adj) + bounds.origin.y - (height - bounds.size.height) / 2),
                          0., gtk_adjustment_get_upper(adj) - height);
    g_assert_cmpfloat(saved, >, 1);
    do {
        gtk_adjustment_set_value(adj, saved);
        gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    } while (fabs(gtk_adjustment_get_value(adj) - saved) > 1);
    g_signal_emit_by_name(button, "clicked");
    while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/artist/92");
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_assert_cmpstr(gtk_stack_get_visible_child_name(artist_pane_stack(window)), ==, "music");
    g_assert_cmpint(g_atomic_int_get(&ui->similar_reads), ==, 1);

    g_action_group_activate_action(G_ACTION_GROUP(app), "back", NULL);
    while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpstr(geezer_controller_path(controller), ==, "/artist/77");
    while (!geezer_controller_artist_pane_loading(controller, GEEZER_ARTIST_SIMILAR)) g_main_context_iteration(NULL, TRUE);
    /* Give the ordinary short-page scroll restore time to expire. A fast
     * reply in the first frame would hide a lost restore on a slow service. */
    gint64 until = g_get_monotonic_time() + G_TIME_SPAN_SECOND / 2;
    do gtk_test_widget_wait_for_draw(GTK_WIDGET(window)); while (g_get_monotonic_time() < until);
    GtkStack *stack = artist_pane_stack(window);
    g_assert_cmpstr(gtk_stack_get_visible_child_name(stack), ==, "similar");
    artist_groups(window, 0);
    g_assert_null(find_visible_label(gtk_stack_get_visible_child(stack), "Peer 92"));
    g_async_queue_push(ui->similar_gate, GINT_TO_POINTER(SIMILAR_CARDS));
    while (!geezer_controller_similar_artists(controller)) g_main_context_iteration(NULL, TRUE);
    button = similar_peer_button(window);
    scroll = gtk_widget_get_ancestor(button, GTK_TYPE_SCROLLED_WINDOW);
    g_assert_true(GTK_IS_SCROLLED_WINDOW(scroll));
    adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroll));
    until = g_get_monotonic_time() + 2 * G_TIME_SPAN_SECOND;
    do gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    while (fabs(gtk_adjustment_get_value(adj) - saved) > 1 && g_get_monotonic_time() < until);
    g_assert_cmpfloat_with_epsilon(gtk_adjustment_get_value(adj), saved, 1.0);
    g_assert_cmpint(g_atomic_int_get(&ui->similar_reads), ==, 2);

    GtkEditable *entry = open_local_find(window);
    gtk_editable_set_text(entry, "qUaR");
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    assert_local_find_count(window, 1, 24);
    GtkWidget *results = artist_similar_results(window);
    g_assert_cmpuint(visible_child_count(results), ==, 1);
    GtkWidget *match = visible_sibling(gtk_widget_get_first_child(results));
    assert_card_path(GTK_FLOW_BOX(results), gtk_flow_box_child_get_index(GTK_FLOW_BOX_CHILD(match)), "/artist/78");

    choose_artist_pane(window, "music", "Music");
    assert_discography_order(window, "/album/302", "/album/301", "/album/303");
    g_assert_cmpstr(gtk_editable_get_text(entry), ==, "");
    choose_artist_pane(window, "similar", "Similar artists");
    open_local_find(window);
    assert_local_find_count(window, 24, 24);
    g_assert_cmpuint(visible_child_count(artist_similar_results(window)), ==, 24);
    g_assert_false(geezer_controller_artist_pane_loading(controller, GEEZER_ARTIST_SIMILAR));
    g_assert_cmpint(g_atomic_int_get(&ui->similar_reads), ==, 2);
    g_assert_cmpint(g_atomic_int_get(&ui->bio_reads), ==, 0);
}

static void test_artist_pane_switches(void) { run_display_fixture(check_artist_pane_switches); }
static void test_artist_pane_back(void) { run_display_fixture(check_artist_pane_back); }

static gboolean scroll_to_last_release(GtkWidget *scroll, GdkFrameClock *clock, gpointer data)
{
    (void)clock; (void)data;
    GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroll));
    gtk_adjustment_set_value(adj, gtk_adjustment_get_upper(adj) - gtk_adjustment_get_page_size(adj));
    return G_SOURCE_REMOVE;
}

static GtkStack *assert_backdrop(GtkWidget *toolbar, gboolean contrast)
{
    GtkWidget *overlay = gtk_widget_get_parent(toolbar);
    g_assert_true(GTK_IS_OVERLAY(overlay));
    g_assert_true(gtk_overlay_get_child(GTK_OVERLAY(overlay)) == toolbar);
    GtkStack *tint = GTK_STACK(find_css_class(overlay, "player-backdrop"));
    g_assert_true(GTK_IS_STACK(tint));
    g_assert_cmpint(gtk_widget_get_mapped(GTK_WIDGET(tint)), ==, !contrast);
    g_assert_false(gtk_widget_get_can_target(GTK_WIDGET(tint)));
    gtk_test_accessible_assert_role(tint, GTK_ACCESSIBLE_ROLE_PRESENTATION);
    g_assert_true(gtk_overlay_get_clip_overlay(GTK_OVERLAY(overlay), GTK_WIDGET(tint)));
    g_assert_true(gtk_widget_get_next_sibling(GTK_WIDGET(tint)) == toolbar);
    return tint;
}

static void assert_pane_gradient(GtkWidget *toolbar, GtkWidget *pane)
{
    GtkWidget *overlay = gtk_widget_get_parent(toolbar);
    graphene_rect_t bounds;
    g_assert_true(gtk_widget_compute_bounds(pane, toolbar, &bounds));
    /* Use the outer gutter, away from the resize separator on the inner edge. */
    int x = bounds.origin.x == 0 ? 3 : bounds.origin.x + bounds.size.width - 4;
    int top = bounds.origin.y, height = bounds.size.height;
    /* The same cover must continue across each join, not restart in each pane. */
    for (int offset = -1; offset <= 0; ++offset) {
        assert_pixel(widget_pixel(overlay, x, top + offset), (GdkRGBA){1, 0, 0, 1}, 0.13);
        assert_pixel(widget_pixel(overlay, x, top + height + offset), (GdkRGBA){0, 0, 1, 1}, 0.13);
    }
    /* The stationary foreground reduces 13% to 10% at the quarters and 7% in the middle. */
    g_assert_cmpfloat_with_epsilon(widget_pixel(toolbar, x, top + height / 4) >> 24, 255 * 3. / 13, 2);
    g_assert_cmpfloat_with_epsilon(widget_pixel(toolbar, x, top + height / 2) >> 24, 255 * 6. / 13, 2);
    g_assert_cmpfloat_with_epsilon(widget_pixel(toolbar, x, top + height * 3 / 4) >> 24, 255 * 3. / 13, 2);
    /* The fixture has no horizontal colour variation, so the composite should match too. */
    g_assert_true(gtk_widget_compute_bounds(find_css_class(toolbar, "catalogue-pane"), toolbar, &bounds));
    guint32 side = widget_pixel(overlay, x, top + height / 2);
    guint32 centre = widget_pixel(overlay, bounds.origin.x + 2, top + height / 2);
    for (int shift = 0; shift < 32; shift += 8)
        g_assert_cmpfloat_with_epsilon((side >> shift) & 255, (centre >> shift) & 255, 1.1);
}

static void check_player_backdrop(GeezerApplication *app, GtkWindow *window)
{
    GeezerController *controller = geezer_application_test_controller(app);
    connect_playback_account(controller);
    geezer_controller_set_show_lyrics(controller, TRUE);
    GtkWidget *bar = find_named(GTK_WIDGET(window), "player-bar");
    GtkWidget *header = find_named(GTK_WIDGET(window), "window-header");
    GtkPicture *cover = GTK_PICTURE(find_widget(find_named(bar, "player-artwork"), GTK_TYPE_PICTURE));
    gboolean contrast = adw_style_manager_get_high_contrast(adw_style_manager_get_default());
    g_action_group_change_action_state(G_ACTION_GROUP(app), "queue", g_variant_new_boolean(TRUE));
    gtk_test_widget_wait_for_draw(bar);
    GskRenderer *renderer = gtk_native_get_renderer(GTK_NATIVE(window));
    g_test_message("Backdrop renderer: %s", G_OBJECT_TYPE_NAME(renderer));
    gboolean crossfade = !contrast && !GSK_IS_CAIRO_RENDERER(renderer);
    GtkWidget *toolbar = find_named(GTK_WIDGET(window), "window-toolbar");
    GtkStack *tint = assert_backdrop(toolbar, contrast);
    GtkWidget *library = find_named(toolbar, "library-sidebar");
    GtkWidget *queue = find_named(toolbar, "queue-pane");
    GtkWidget *sidebar = find_named(toolbar, "queue-container");
    AdwOverlaySplitView *split = ADW_OVERLAY_SPLIT_VIEW(find_widget(toolbar, ADW_TYPE_OVERLAY_SPLIT_VIEW));
    g_assert_false(adw_overlay_split_view_get_collapsed(split));
    int height = gtk_widget_get_height(bar), header_height = gtk_widget_get_height(header);
    const guint8 stripes[] = {255, 0, 0, 255, 0, 0, 0, 0, 255, 0, 0, 255};
    g_autoptr(GBytes) pixels = g_bytes_new(stripes, sizeof stripes);
    g_autoptr(GdkTexture) first = gdk_memory_texture_new(1, 4, GDK_MEMORY_R8G8B8, pixels, 3);
    g_autoptr(GBytes) replacement = session_artwork_bytes(0x99);
    g_autoptr(GdkTexture) second = gdk_texture_new_from_bytes(replacement, NULL);
    gtk_picture_set_paintable(cover, GDK_PAINTABLE(first));
    g_assert_cmpfloat(gtk_widget_get_opacity(GTK_WIDGET(cover)), ==, 1.);
    gtk_test_widget_wait_for_draw(bar);
    if (!contrast) {
        assert_pane_gradient(toolbar, library);
        assert_pane_gradient(toolbar, queue);
    }
    /* The catalogue leaves 7% artwork from edge to edge, except in High Contrast. */
    graphene_rect_t bounds;
    g_assert_true(gtk_widget_compute_bounds(find_css_class(toolbar, "catalogue-pane"), toolbar, &bounds));
    int x = bounds.origin.x + 2, y = bounds.origin.y, h = bounds.size.height;
    double mask = contrast ? 255 : 255 * 6. / 13;
    g_assert_cmpfloat_with_epsilon(widget_pixel(toolbar, x, y) >> 24, mask, 0.5);
    g_assert_cmpfloat_with_epsilon(widget_pixel(toolbar, x, y + h / 2) >> 24, mask, 0.5);
    g_assert_cmpfloat_with_epsilon(widget_pixel(toolbar, x, y + h - 1) >> 24, mask, 0.5);
    /* Native list and grid backgrounds must not cover the tint inside the viewport. */
    GtkStack *browser = GTK_STACK(find_named(toolbar, "browser-stack"));
    GtkWidget *page = gtk_stack_get_visible_child(browser);
    const gchar *views[] = {"list", "grid"};
    for (guint i = 0; i < G_N_ELEMENTS(views); ++i) {
        gtk_stack_set_visible_child_name(browser, views[i]);
        gtk_test_widget_wait_for_draw(bar);
        g_assert_true(gtk_widget_compute_bounds(GTK_WIDGET(browser), toolbar, &bounds));
        int cx = bounds.origin.x + bounds.size.width / 2, cy = bounds.origin.y + bounds.size.height / 2;
        g_assert_cmpfloat_with_epsilon(widget_pixel(toolbar, cx, cy) >> 24, mask, 0.5);
    }
    gtk_stack_set_visible_child(browser, page);
    gtk_test_widget_wait_for_draw(bar);
    g_assert_cmpint(gtk_widget_get_height(bar), ==, height);
    g_assert_cmpint(gtk_widget_get_height(header), ==, header_height);
    GtkWidget *menu = find_widget(header, GTK_TYPE_MENU_BUTTON);
    assert_pointer_route(window, menu, menu, TRUE);
    assert_pointer_route(window, find_widget(header, ADW_TYPE_WINDOW_TITLE), header, TRUE);

    GtkPicture *outgoing = GTK_PICTURE(gtk_stack_get_visible_child(tint));
    g_assert_true(gtk_picture_get_paintable(outgoing) == GDK_PAINTABLE(first));
    g_assert_false(gtk_stack_get_transition_running(tint));
    g_action_group_activate_action(G_ACTION_GROUP(app), "lyrics", NULL);
    GtkWidget *lyrics = find_named(toolbar, "lyrics-pane");
    gtk_test_widget_wait_for_draw(bar);
    g_assert_false(gtk_widget_get_mapped(queue));
    g_assert_true(gtk_widget_get_mapped(lyrics));
    g_assert_true(gtk_stack_get_visible_child(tint) == GTK_WIDGET(outgoing));
    if (!contrast) assert_pane_gradient(toolbar, lyrics);

    g_object_set(gtk_settings_get_default(), "gtk-enable-animations", TRUE, NULL);
    g_object_notify(G_OBJECT(cover), "paintable");
    g_assert_false(gtk_stack_get_transition_running(tint));
    /* A cached replacement can arrive before the first frame of the fade. */
    gtk_picture_set_paintable(cover, NULL);
    g_assert_true(gtk_picture_get_paintable(outgoing) == (crossfade ? GDK_PAINTABLE(first) : NULL));
    gtk_picture_set_paintable(cover, GDK_PAINTABLE(second));
    g_assert_cmpint(gtk_stack_get_transition_running(tint), ==, crossfade);
    g_assert_cmpfloat(gtk_widget_get_opacity(GTK_WIDGET(cover)), ==, contrast ? 1. : 0.);
    while (gtk_stack_get_transition_running(tint) || gtk_widget_get_opacity(GTK_WIDGET(cover)) < 1.)
        gtk_test_widget_wait_for_draw(bar);
    if (crossfade) g_assert_null(gtk_picture_get_paintable(outgoing));
    g_assert_cmpfloat(gtk_widget_get_opacity(GTK_WIDGET(cover)), ==, 1.);
    g_object_set(gtk_settings_get_default(), "gtk-enable-animations", FALSE, NULL);
    adw_overlay_split_view_set_collapsed(split, TRUE);
    gtk_test_widget_wait_for_draw(bar);
    g_assert_true(gtk_widget_get_mapped(lyrics));
    g_assert_cmpuint(widget_pixel(sidebar, 3, 0) >> 24, ==, 255);
    g_action_group_activate_action(G_ACTION_GROUP(app), "queue", NULL);
    gtk_test_widget_wait_for_draw(bar);
    g_assert_false(gtk_widget_get_mapped(lyrics));
    g_assert_true(gtk_widget_get_mapped(queue));
    g_assert_cmpuint(widget_pixel(sidebar, 3, -1) >> 24, ==, 255);
    GtkPicture *incoming = GTK_PICTURE(gtk_stack_get_visible_child(tint));
    g_assert_true(gtk_picture_get_paintable(incoming) == GDK_PAINTABLE(second));
    geezer_application_bind_image(app, GTK_WIDGET(cover), NULL);
    g_assert_null(gtk_picture_get_paintable(incoming));
}

static void test_player_backdrop(void) { run_display_fixture(check_player_backdrop); }

static void check_detail_backdrop(GeezerApplication *app, GtkWindow *window)
{
    GtkWidget *header = find_named(GTK_WIDGET(window), "detail-header");
    GtkPicture *cover = GTK_PICTURE(find_widget(find_named(header, "detail-artwork"), GTK_TYPE_PICTURE));
    GtkWidget *backdrop = find_css_class(header, "detail-backdrop");
    g_assert_true(GTK_IS_PICTURE(backdrop));
    g_assert_false(gtk_widget_get_can_target(backdrop));
    gtk_test_accessible_assert_role(backdrop, GTK_ACCESSIBLE_ROLE_PRESENTATION);
    g_assert_true(gtk_overlay_get_clip_overlay(GTK_OVERLAY(header), backdrop));
    g_assert_true(gtk_widget_get_next_sibling(backdrop) == gtk_overlay_get_child(GTK_OVERLAY(header)));

    /* Simulate delivery after layout with a texture larger than the header. */
    g_autoptr(GBytes) pixels = g_bytes_new_take(g_malloc0(512 * 512 * 3), 512 * 512 * 3);
    g_autoptr(GdkTexture) art = gdk_memory_texture_new(512, 512, GDK_MEMORY_R8G8B8, pixels, 512 * 3);
    GeezerListing pages[] = {{.kind=GEEZER_ENTITY_ALBUM}, {.kind=GEEZER_ENTITY_ARTIST}, {.kind=GEEZER_ENTITY_PLAYLIST}};
    const gchar *paths[] = {"/album/1", "/artist/2", "/playlist/3"};
    for (guint i = 0; i < G_N_ELEMENTS(pages); ++i) {
        geezer_application_test_display_listing(app, &pages[i], paths[i]);
        g_assert_null(gtk_picture_get_paintable(GTK_PICTURE(backdrop)));
        gtk_test_widget_wait_for_draw(header);
        int height = gtk_widget_get_height(header);
        gboolean animate = i == 1;
        g_object_set(gtk_settings_get_default(), "gtk-enable-animations", animate, NULL);
        gtk_picture_set_paintable(cover, GDK_PAINTABLE(art));
        g_assert_true(gtk_picture_get_paintable(GTK_PICTURE(backdrop)) == GDK_PAINTABLE(art));
        gboolean fade = animate && !adw_style_manager_get_high_contrast(adw_style_manager_get_default());
        g_assert_cmpfloat(gtk_widget_get_opacity(GTK_WIDGET(cover)), ==, fade ? 0. : 1.);
        do gtk_test_widget_wait_for_draw(header); while (gtk_widget_get_opacity(GTK_WIDGET(cover)) < 1.);
        g_assert_cmpint(gtk_widget_get_height(header), ==, height);
        GtkSnapshot *snapshot = gtk_snapshot_new();
        gtk_widget_snapshot_child(header, backdrop, snapshot);
        g_autoptr(GskRenderNode) node = gtk_snapshot_free_to_node(snapshot);
        g_assert_cmpint(node == NULL, ==, adw_style_manager_get_high_contrast(adw_style_manager_get_default()));
    }
    geezer_application_test_display_listing(app, NULL, NULL);
    g_assert_null(gtk_picture_get_paintable(GTK_PICTURE(backdrop)));
}

static void test_detail_backdrop(void) { run_display_fixture(check_detail_backdrop); }

static GObject *catalogue_picture(GtkWidget *view, const gchar *path)
{
    GtkWidget *row = find_playlist_card(view, path);
    g_assert_nonnull(row);
    g_assert_true(gtk_widget_get_mapped(row));
    return g_object_get_data(G_OBJECT(row), "picture");
}

static void check_catalogue_artwork_viewport(GeezerApplication *app, GtkWindow *window)
{
    for (guint grid = 0; grid < 2; ++grid) {
        GeezerEntry entries[96];
        gchar paths[96][24];
        for (guint i = 0; i < G_N_ELEMENTS(entries); ++i) {
            g_snprintf(paths[i], sizeof paths[i], "/%s/%u", grid ? "album" : "track", i + 1);
            entries[i] = (GeezerEntry){.kind=grid ? GEEZER_ENTITY_ALBUM : GEEZER_ENTITY_TRACK,
                .path=paths[i], .title="Fixture", .art_uri=paths[i]};
        }
        GeezerListing listing = {.entries=entries, .length=G_N_ELEMENTS(entries), .playable=!grid};
        const gchar *name = grid ? "browser-grid" : "browser-list", *path = grid ? "/albums" : "/loved";
        GtkWidget *view = find_named(GTK_WIDGET(window), name);
        /* Local paths fail without a fetch. Hold those replies separately so an
         * old failure can arrive after the same cover has been requested again. */
        g_autoptr(GMainContext) initial = g_main_context_new(), current = g_main_context_new();
        g_main_context_push_thread_default(initial);
        geezer_application_test_display_listing(app, &listing, path);
        GtkAdjustment *adj = browser_scroll_range(window, name);
        g_main_context_pop_thread_default(initial);
        g_autoptr(GObject) first = g_object_ref(catalogue_picture(view, paths[0]));
        g_assert_cmpstr(g_object_get_data(first, "geezer-image-uri"), ==, paths[0]);
        g_autoptr(GCancellable) request = g_object_ref(g_object_get_data(first, "geezer-image-cancel"));
        g_autoptr(GBytes) pixel = g_bytes_new_static("RGB", 3);
        g_autoptr(GdkTexture) texture = gdk_memory_texture_new(1, 1, GDK_MEMORY_R8G8B8, pixel, 3);
        gtk_picture_set_paintable(GTK_PICTURE(first), GDK_PAINTABLE(texture));

        g_main_context_push_thread_default(current);
        gtk_adjustment_set_value(adj, gtk_adjustment_get_upper(adj));
        browser_scroll_range(window, name);
        GeezerEntry *end = &entries[G_N_ELEMENTS(entries) - 1];
        GObject *last = catalogue_picture(view, end->path);
        g_assert_cmpstr(g_object_get_data(last, "geezer-image-uri"), ==, end->art_uri);
        g_assert_true(g_cancellable_is_cancelled(request));
        g_assert_null(gtk_picture_get_paintable(GTK_PICTURE(first)));
        gtk_adjustment_set_value(adj, 0);
        browser_scroll_range(window, name);
        while (g_main_context_iteration(initial, FALSE)) {}
        GObject *back = catalogue_picture(view, paths[0]);
        g_assert_cmpstr(g_object_get_data(back, "geezer-image-uri"), ==, paths[0]);

        entries[0].art_uri = "fixture:replacement";
        geezer_application_test_display_listing(app, &listing, path);
        browser_scroll_range(window, name);
        g_main_context_pop_thread_default(current);
        GObject *replacement = catalogue_picture(view, paths[0]);
        g_assert_cmpstr(g_object_get_data(replacement, "geezer-image-uri"), ==, entries[0].art_uri);
        while (g_main_context_iteration(current, FALSE)) {}
        g_assert_null(g_object_get_data(replacement, "geezer-image-uri"));
        geezer_application_test_display_listing(app, NULL, NULL);
    }
}

static void test_catalogue_artwork_viewport(void) { run_display_fixture(check_catalogue_artwork_viewport); }

static void check_release_artwork_viewport(GeezerApplication *application, GtkWindow *window)
{
    GeezerEntry releases[96];
    gchar paths[96][24];
    for (guint i = 0; i < G_N_ELEMENTS(releases); ++i) {
        g_snprintf(paths[i], sizeof paths[i], "/album/%u", 1000 + i);
        releases[i] = (GeezerEntry){.kind=GEEZER_ENTITY_ALBUM, .release_kind=GEEZER_RELEASE_ALBUM,
            .path=paths[i], .title="Fixture release"};
    }
    /* Unrecognized URIs exercise picture request ownership without any network fetch. */
    releases[0].art_uri = "fixture:first";
    releases[G_N_ELEMENTS(releases) - 1].art_uri = "fixture:last";
    GeezerListing artist = {.kind=GEEZER_ENTITY_ARTIST, .title="Artwork fixture",
        .releases=releases, .releases_length=G_N_ELEMENTS(releases)};
    geezer_application_test_display_listing(application, &artist, "/artist/1000");
    GtkWidget *groups = artist_groups(window, 1);
    GtkFlowBox *flow = assert_release_group(groups, 0, "Albums", 12);
    for (guint n = 24; n <= G_N_ELEMENTS(releases); n += 12) {
        scroll_release_batch(window);
        g_assert_true(assert_release_group(groups, 0, "Albums", n) == flow);
    }
    /* Hold the invalid-URI replies until after scrolling: a delivered failure
     * clears the URI for retry, independently of viewport cancellation. */
    g_autoptr(GMainContext) delivery = g_main_context_new();
    g_main_context_push_thread_default(delivery);
    gtk_adjustment_set_value(discography_scroll(window), 0);
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    GtkPicture *first = GTK_PICTURE(find_widget(GTK_WIDGET(gtk_flow_box_get_child_at_index(flow, 0)), GTK_TYPE_PICTURE));
    GtkPicture *last = GTK_PICTURE(find_widget(gtk_widget_get_last_child(GTK_WIDGET(flow)), GTK_TYPE_PICTURE));
    g_assert_null(g_object_get_data(G_OBJECT(last), "geezer-image-uri"));
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_assert_cmpstr(g_object_get_data(G_OBJECT(first), "geezer-image-uri"), ==, "fixture:first");
    g_assert_null(g_object_get_data(G_OBJECT(last), "geezer-image-uri"));
    GCancellable *request = g_object_ref(g_object_get_data(G_OBJECT(first), "geezer-image-cancel"));
    GBytes *pixel = g_bytes_new_static("RGB", 3);
    GdkTexture *texture = gdk_memory_texture_new(1, 1, GDK_MEMORY_R8G8B8, pixel, 3);
    gtk_picture_set_paintable(first, GDK_PAINTABLE(texture));
    g_object_unref(texture);
    g_bytes_unref(pixel);

    /* Scroll in the update phase so the page's initial navigation restore
     * cannot reset the adjustment between our jump and this frame's layout. */
    GtkWidget *scroll = gtk_widget_get_ancestor(GTK_WIDGET(flow), GTK_TYPE_SCROLLED_WINDOW);
    gtk_widget_add_tick_callback(scroll, scroll_to_last_release, NULL, NULL);
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    g_main_context_pop_thread_default(delivery);
    g_assert_cmpstr(g_object_get_data(G_OBJECT(last), "geezer-image-uri"), ==, "fixture:last");
    g_assert_true(g_cancellable_is_cancelled(request));
    g_assert_null(gtk_picture_get_paintable(first));
    g_assert_null(g_object_get_data(G_OBJECT(first), "geezer-image-uri"));
    g_object_unref(request);
    while (g_main_context_iteration(delivery, FALSE)) {}
    g_assert_null(g_object_get_data(G_OBJECT(last), "geezer-image-uri"));
    geezer_application_test_display_listing(application, NULL, NULL);
}

static void test_release_artwork_viewport(void)
{ run_display_fixture(check_release_artwork_viewport); }

typedef struct {
    gboolean with_account, requested;
    GWeakRef window, dialog;
} QuitFixture;

static void quit_with_open_window(GeezerApplication *application, QuitFixture *fixture)
{
    GtkWindow *window = gtk_application_get_active_window(GTK_APPLICATION(application));
    g_assert_true(ADW_IS_APPLICATION_WINDOW(window));
    g_assert_true(gtk_widget_get_visible(GTK_WIDGET(window)));
    g_weak_ref_set(&fixture->window, window);

    /* Activation has queued the first-run Account prompt. Quit before it
     * runs for the bare-window case, or leave the presented dialog open. */
    AdwApplicationWindow *parent = ADW_APPLICATION_WINDOW(window);
    if (fixture->with_account) {
        AdwDialog *dialog;
        while (!(dialog = adw_application_window_get_visible_dialog(parent)))
            g_main_context_iteration(NULL, TRUE);
        assert_account_page(dialog, FALSE);
        g_weak_ref_set(&fixture->dialog, dialog);
    } else g_assert_null(adw_application_window_get_visible_dialog(parent));
    g_auto(GStrv) actions = gtk_application_get_actions_for_accel(GTK_APPLICATION(application), "<Control>q");
    g_assert_cmpstr(actions[0], ==, "app.quit");
    fixture->requested = TRUE;
    g_action_group_activate_action(G_ACTION_GROUP(application), "quit", NULL);
}

static void test_window_quit(gconstpointer data)
{
    if (!require_gui_display()) return;
    GeezerApplication *application = new_window_fixture();
    QuitFixture fixture = {.with_account=GPOINTER_TO_INT(data)};
    GWeakRef app;
    g_weak_ref_init(&app, application);
    g_weak_ref_init(&fixture.window, NULL);
    g_weak_ref_init(&fixture.dialog, NULL);
    g_signal_connect_after(application, "activate", G_CALLBACK(quit_with_open_window), &fixture);
    guint timeout = g_timeout_add_seconds(15, display_fixture_timeout, NULL);
    char *arguments[] = {"geezer-quit-test", NULL};
    g_assert_cmpint(g_application_run(G_APPLICATION(application), 1, arguments), ==, 0);
    g_assert_true(fixture.requested);
    g_object_unref(application);
    while (g_main_context_iteration(NULL, FALSE)) {}
    g_source_remove(timeout);
    g_assert_null(g_weak_ref_get(&fixture.window));
    g_assert_null(g_weak_ref_get(&fixture.dialog));
    g_assert_null(g_weak_ref_get(&app));
    g_weak_ref_clear(&fixture.window);
    g_weak_ref_clear(&fixture.dialog);
    g_weak_ref_clear(&app);
}

static void recover_window_file(GeezerApplication *app, GtkWindow *window)
{
    /* The first-run prompt is presented only after the startup read. */
    g_test_assert_expected_messages();
    g_autofree gchar *blocker = g_build_filename(test_home, "window-link", NULL);
    g_assert_cmpint(g_unlink(blocker), ==, 0);
    assert_pane_preferences(app, (const gdouble[]){0, 0});
    assert_queue_open(app, window, FALSE);

    GeezerController *controller = geezer_application_test_controller(app);
    connect_playback_account(controller);
    const gchar *path = "/track/123457";
    g_assert_true(geezer_controller_queue_paths(controller, &path, 1, GEEZER_QUEUE_NEXT));
    while (!geezer_controller_queue(controller)->len) g_main_context_iteration(NULL, TRUE);
}

static void edit_recovered_window(GeezerApplication *app, GtkWindow *window)
{
    recover_window_file(app, window);
    g_action_group_activate_action(G_ACTION_GROUP(app), "queue", NULL);
    assert_queue_open(app, window, TRUE);
}

static void test_window_read_failure(gconstpointer data)
{
    if (!require_gui_display()) return;
    if (!g_test_subprocess()) { trap_gui_fixture(); return; }
    gboolean edit = GPOINTER_TO_INT(data);
    GeezerSessionLayout layout = {.navigation_width=212, .queue_width=323, .queue_open=!edit,
                                  .volume=0.37, .background_notice_sent=TRUE};
    g_assert_true(geezer_window_save(&layout, NULL));
    /* A second link makes this valid file unsafe to read, even as root. */
    g_autofree gchar *file = g_build_filename(test_home, "state", "geezer", "window", NULL);
    g_autofree gchar *blocker = g_build_filename(test_home, "window-link", NULL);
    g_assert_cmpint(link(file, blocker), ==, 0);
    g_test_expect_message(NULL, G_LOG_LEVEL_MESSAGE, "*could not restore the window:*");
    run_display_fixture_full(edit ? edit_recovered_window : recover_window_file, TRUE);
    g_assert_true(geezer_window_load(&layout, NULL));
    g_assert_cmpfloat(layout.volume, ==, 0.37);
    g_assert_cmpfloat(layout.navigation_width, ==, 212);
    g_assert_cmpfloat(layout.queue_width, ==, 323);
    g_assert_true(layout.queue_open);
    g_assert_true(layout.background_notice_sent);
    GeezerSession *saved = load_saved_session("42");
    g_assert_cmpuint(saved->items->len, ==, 1);
    g_assert_cmpstr(((GeezerSessionItem *)saved->items->pdata[0])->id, ==, "123457");
    geezer_session_free(saved);
}

static gint startup_auth_held;

static int startup_link_transport(void *data, const char *url, const char *json, const char *cookie,
                                  unsigned char **out, size_t *length, char *error, size_t size)
{
    if (strstr(url, "method=deezer.getUserData&") && g_atomic_int_compare_and_exchange(&startup_auth_held, FALSE, TRUE))
        g_assert_nonnull(g_async_queue_timeout_pop(data, 10 * G_USEC_PER_SEC));
    if (strstr(url, "method=artist.") || strstr(url, "/artist/77") || strstr(url, "https://pipe.deezer.com/") ||
        strstr(url, "https://auth.deezer.com/"))
        return ordered_artist_transport(NULL, url, json, cookie, out, length, error, size);
    return preferences_transport(NULL, url, json, cookie, out, length, error, size);
}

static void install_startup_link_transport(GeezerApplication *app, GAsyncQueue *gate)
{
    GeezerController *controller = geezer_application_test_controller(app);
    geezer_controller_test_set_transport(controller, startup_link_transport, gate);
    connect_source_audio(geezer_controller_player(controller), "source-audio");
}

static void startup_link_reply(GObject *source G_GNUC_UNUSED, GAsyncResult *result, gpointer data)
{
    *(GAsyncResult **)data = g_object_ref(result);
}

static void interrupt_startup_link(GeezerApplication *app, GFile **files, gint count,
                                   const gchar *hint G_GNUC_UNUSED, GAsyncQueue *gate)
{
    g_assert_cmpint(count, ==, 1);
    g_assert_true(geezer_application_connecting(app));
    g_autofree gchar *uri = g_file_get_uri(files[0]);
    gboolean artist = !strcmp(uri, ARTIST_LINK);
    /* Address only this application's connection, never another player's name. */
    GDBusConnection *bus = g_application_get_dbus_connection(G_APPLICATION(app));
    GAsyncResult *result = NULL;
    g_dbus_connection_call(bus, g_dbus_connection_get_unique_name(bus), GEEZER_MPRIS_PATH,
        "org.mpris.MediaPlayer2.Player", "OpenUri", g_variant_new("(s)", artist ? "https://example.invalid/track/99" : ARTIST_LINK),
        G_VARIANT_TYPE_UNIT, G_DBUS_CALL_FLAGS_NONE, 5000, NULL, startup_link_reply, &result);
    while (!result) g_main_context_iteration(NULL, TRUE);
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(bus, result, &error);
    g_object_unref(result);
    g_assert_true(geezer_application_connecting(app));
    g_async_queue_push(gate, GINT_TO_POINTER(1));
    GeezerController *controller = geezer_application_test_controller(app);
    g_assert_null(reply);
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
    while (!geezer_controller_current(controller)) g_main_context_iteration(NULL, TRUE);
    if (artist) {
        while (geezer_controller_browsing(controller)) g_main_context_iteration(NULL, TRUE);
        g_assert_cmpstr(geezer_controller_path(controller), ==, "/artist/77");
        g_assert_cmpint(geezer_controller_listing(controller)->kind, ==, GEEZER_ENTITY_ARTIST);
        g_assert_cmpstr(geezer_controller_current(controller)->source_track_id, ==, "123457");
        g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PAUSED);
    } else {
        g_assert_cmpstr(geezer_controller_current(controller)->source_track_id, ==, "123456");
        while (geezer_controller_position(controller) <= 0) g_main_context_iteration(NULL, TRUE);
    }
    g_action_group_activate_action(G_ACTION_GROUP(app), "quit", NULL);
}

static void test_startup_link(gconstpointer data)
{
    if (!require_gui_display()) return;
    if (!g_test_subprocess()) { trap_gui_fixture(); return; }
    g_autofree gchar *arl = g_strnfill(64, 'a');
    GeezerConfig config = {.arl=arl, .quality="MP3_128", .disable_listening_history=TRUE};
    g_assert_true(geezer_profile_save(&(GeezerProfile){.id="42"}, &config, FALSE, NULL));
    g_assert_true(geezer_config_select("42", NULL));
    GeezerSession *previous = geezer_session_new();
    previous->account_id = g_strdup("42");
    GeezerSessionItem *item = g_new0(GeezerSessionItem, 1);
    item->id = g_strdup("123457");
    item->serial = 7;
    g_ptr_array_add(previous->items, item);
    previous->cursor = 0;
    previous->resumable = TRUE;
    g_assert_true(geezer_session_save(previous, NULL));
    geezer_session_free(previous);
    g_autoptr(GAsyncQueue) gate = g_async_queue_new();
    g_autoptr(GeezerApplication) app = new_window_fixture();
    g_signal_connect_after(app, "startup", G_CALLBACK(install_startup_link_transport), gate);
    g_signal_connect_after(app, "open", G_CALLBACK(interrupt_startup_link), gate);
    char *args[] = {"geezer-startup-link", data ? ARTIST_LINK : FIXTURE_LINK, NULL};
    g_assert_cmpint(g_application_run(G_APPLICATION(app), 2, args), ==, 0);
    g_assert_true(g_atomic_int_get(&startup_auth_held));
}

typedef enum { SESSION_EMPTY, SESSION_OFFLINE, SESSION_SAVE, SESSION_INTERRUPTED, SESSION_INVALID_OPEN,
               SESSION_RESTORE, SESSION_SHUFFLE, SESSION_OPEN, SESSION_CLOSE } SessionPhase;
static const gchar *const session_launches[] = {
    [SESSION_EMPTY] = "/gui/subprocess/session-empty",
    [SESSION_OFFLINE] = "/gui/subprocess/session-offline-layout",
    [SESSION_SAVE] = "/gui/subprocess/session-save",
    [SESSION_INTERRUPTED] = "/gui/subprocess/session-interrupted",
    [SESSION_INVALID_OPEN] = "/gui/subprocess/session-invalid-open",
    [SESSION_RESTORE] = "/gui/subprocess/session-restore",
    [SESSION_SHUFFLE] = "/gui/subprocess/session-shuffle",
    [SESSION_OPEN] = "/gui/subprocess/session-open",
    [SESSION_CLOSE] = "/gui/subprocess/session-close"
};

typedef struct {
    GeezerApplication *app;
    SessionPhase phase;
    GAsyncQueue *auth;
    GeezerSessionLayout layout;
    const gchar *track_id;
    gint64 background_position;
    gboolean paused, reopened, checked;
} SessionRun;

/* Dispatch Open at verification, before normal account-changed handlers can
 * apply the previous account-bound snapshot. This forces the late-restore
 * ordering whether the disk worker has already delivered its result or not. */
static gboolean session_link_on_verification(GSignalInvocationHint *hint G_GNUC_UNUSED, guint n G_GNUC_UNUSED,
                                             const GValue *values, gpointer data)
{
    SessionRun *run = data;
    GeezerController *controller = g_value_get_object(values);
    g_assert_true(controller == geezer_application_test_controller(run->app));
    g_assert_true(geezer_controller_authenticated(controller));
    g_assert_cmpstr(geezer_controller_account_id(controller), ==, "42");
    g_assert_null(geezer_controller_current(controller));
    g_autofree gchar *uri = g_strconcat("https://www.deezer.com/track/", run->track_id, NULL);
    g_autoptr(GFile) link = g_file_new_for_uri(uri);
    g_application_open(G_APPLICATION(run->app), &link, 1, "");
    if (run->phase == SESSION_INTERRUPTED) geezer_controller_stop(controller);
    return FALSE; /* One-shot hook in this isolated subprocess. */
}

static void install_session_transport(GeezerApplication *app, const gchar *name G_GNUC_UNUSED, SessionRun *run)
{
    /* Action registration is synchronous, after controller construction and
     * before startup dispatches its saved-ARL verification to a worker. */
    GeezerController *controller = geezer_application_test_controller(app);
    geezer_controller_test_set_transport(controller, preferences_transport, NULL);
    connect_source_audio(geezer_controller_player(controller), "source-audio");
    if (run->phase == SESSION_RESTORE || run->phase == SESSION_INVALID_OPEN) return;
    guint signal = g_signal_lookup("account-changed", GEEZER_TYPE_CONTROLLER);
    g_assert_cmpuint(g_signal_add_emission_hook(signal, 0, session_link_on_verification, run, NULL), !=, 0);
}

static void open_idle_queue(GeezerApplication *app, GtkWindow *window)
{
    /* Even with an account-bound snapshot, expose no playback rows when signed out. */
    GeezerController *controller = geezer_application_test_controller(app);
    g_assert_null(geezer_controller_account_id(controller));
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 0);
    assert_pane_preferences(app, (const gdouble[]){0, 0});
    assert_queue_open(app, window, FALSE);
    g_signal_emit_by_name(find_named(GTK_WIDGET(window), "queue-toggle"), "clicked");
    assert_queue_open(app, window, TRUE);
}

static gdouble resize_session_handle(GeezerApplication *app, GtkWindow *window, gboolean queue)
{
    gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
    GtkWidget *handle = find_named(GTK_WIDGET(window), queue ? "queue-resize-handle" : "navigation-resize-handle");
    GeezerPaneSizing sizing = current_pane_sizing(app, window);
    gdouble min = queue ? sizing.queue_min : sizing.navigation_min;
    gdouble max = queue ? sizing.queue_max : sizing.navigation_max;
    gdouble current = queue ? sizing.queue_width : sizing.navigation_width;
    g_assert_cmpfloat(max - min, >, 1);
    /* Use the live coupled range, not a particular monitor size or rounded allocation. */
    gdouble width = min + (max - min) * (current < (min + max) / 2 ? 0.625 : 0.375);
    g_assert_true(set_accessible_pane_width(handle, width));
    g_assert_cmpfloat_with_epsilon(pane_preference(app, queue), width, 0.001);
    return width;
}

static void check_session_layout(SessionRun *run, GtkWindow *window)
{
    GeezerSessionLayout *layout = &run->layout;
    assert_pane_preferences(run->app, (const gdouble[]){layout->navigation_width, layout->queue_width});
    assert_queue_open(run->app, window, layout->queue_open);
    if (run->phase == SESSION_INVALID_OPEN || run->phase == SESSION_SHUFFLE) return;
    if (run->phase == SESSION_OPEN) {
        if (!run->reopened) {
            GeezerPaneSizing sizing = current_pane_sizing(run->app, window);
            assert_pane_accessibility(find_named(GTK_WIDGET(window), "navigation-resize-handle"), FALSE, &sizing);
            assert_pane_accessibility(find_named(GTK_WIDGET(window), "queue-resize-handle"), TRUE, &sizing);
        }
        return;
    }
    /* Save a hidden custom Queue with default navigation, then resize navigation
     * on plain Restore and leave both custom panes visible for explicit Open. */
    if (run->phase == SESSION_SAVE) layout->queue_width = resize_session_handle(run->app, window, TRUE);
    if (run->phase == SESSION_RESTORE) layout->navigation_width = resize_session_handle(run->app, window, FALSE);
    layout->queue_open = !layout->queue_open;
    g_action_group_activate_action(G_ACTION_GROUP(run->app), "queue", NULL);
    assert_queue_open(run->app, window, layout->queue_open);
}

static gboolean check_playback_session(gpointer data)
{
    SessionRun *run = data;
    GtkApplication *app = GTK_APPLICATION(run->app);
    GeezerController *controller = geezer_application_test_controller(run->app);
    if (run->background_position && !run->reopened) {
        /* No test hold: the player itself must keep the application alive. */
        if (gtk_application_get_windows(app) || geezer_controller_position(controller) <= run->background_position)
            return G_SOURCE_CONTINUE;
        g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PLAYING);
        if (!background_sent) return G_SOURCE_CONTINUE;
        g_assert_cmpuint(background_withdrawn, ==, 0);
        g_action_group_activate_action(G_ACTION_GROUP(app), "present", NULL);
        g_assert_cmpuint(background_withdrawn, ==, 1);
        gtk_window_close(gtk_application_get_active_window(app));
        while (g_main_context_iteration(NULL, FALSE)) {}
        g_assert_cmpuint(background_sent, ==, 1); /* Already explained this session. */
        g_application_activate(G_APPLICATION(app));
        run->reopened = TRUE;
    }
    GtkWindow *window = gtk_application_get_active_window(app);
    if (!window) return G_SOURCE_CONTINUE;
    GeezerQueueItem *item = geezer_controller_current(controller);
    if (run->phase == SESSION_SHUFFLE && !geezer_controller_shuffle(controller)) {
        if (!g_atomic_int_get(&startup_auth_held)) return G_SOURCE_CONTINUE;
        GtkWidget *quality = find_named(GTK_WIDGET(window), "player-quality");
        GtkWidget *shuffle = gtk_widget_get_next_sibling(quality);
        g_assert_cmpstr(gtk_button_get_icon_name(GTK_BUTTON(shuffle)), ==, "media-playlist-shuffle-symbolic");
        if (!gtk_widget_get_mapped(shuffle)) return G_SOURCE_CONTINUE;
        g_assert_true(gtk_widget_is_sensitive(shuffle));
        g_assert_false(geezer_controller_authenticated(controller));
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(shuffle), TRUE);
        g_assert_true(geezer_controller_shuffle(controller));
        g_async_queue_push(run->auth, GINT_TO_POINTER(1));
        return G_SOURCE_CONTINUE;
    }
    if (run->phase == SESSION_SHUFFLE && geezer_controller_authenticated(controller)) g_assert_nonnull(item);
    if (run->phase == SESSION_INTERRUPTED) {
        if (!geezer_controller_authenticated(controller)) return G_SOURCE_CONTINUE;
        g_assert_null(item); /* Open won over restore, but never committed a replacement. */
        run->checked = TRUE;
        g_action_group_activate_action(G_ACTION_GROUP(run->app), "quit", NULL);
        return G_SOURCE_REMOVE;
    }
    if (!item) return G_SOURCE_CONTINUE; /* Plain activation restores asynchronously. */
    /* The shared window read can finish after the account queue or explicit Open. */
    gboolean restoring = run->phase == SESSION_RESTORE || run->phase == SESSION_INVALID_OPEN || run->phase == SESSION_SHUFFLE;
    GeezerPlayer *player = geezer_controller_player(controller);
    if (!run->reopened && !run->paused &&
        (fabs(geezer_player_get_volume(player) - run->layout.volume) > 0.0001 ||
         gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(find_named(GTK_WIDGET(window), "queue-toggle"))) != run->layout.queue_open))
        return G_SOURCE_CONTINUE;
    g_assert_cmpstr(geezer_controller_account_id(controller), ==, "42");
    assert_lyrics_available(run->app, window, TRUE);
    g_assert_null(find_named(GTK_WIDGET(window), "lyrics-pane"));
    gint64 position = geezer_controller_position(controller);
    const gint64 offset = 7 * G_USEC_PER_SEC + G_USEC_PER_SEC / 4;
    g_assert_cmpuint(geezer_controller_queue(controller)->len, ==, 1);
    g_assert_cmpstr(item->source_track_id, ==, run->track_id);
    if (restoring) {
        g_assert_null(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)));
        g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PAUSED);
        g_assert_false(geezer_controller_active(controller));
        g_assert_false(geezer_controller_loading(controller));
        if (geezer_player_get_state(player) == GEEZER_PLAYER_STOPPED || geezer_player_get_loading(player))
            return G_SOURCE_CONTINUE;
        g_assert_cmpint(geezer_player_get_state(player), ==, GEEZER_PLAYER_PAUSED);
        g_assert_cmpint(geezer_player_get_position(player), ==, offset);
        g_assert_cmpint(geezer_controller_duration(controller), ==, 30 * G_USEC_PER_SEC);
        g_assert_cmpint(position, ==, offset);
        g_assert_cmpfloat_with_epsilon(geezer_player_get_volume(player), 0.37, 0.0001);
        GtkWidget *title = find_css_class(GTK_WIDGET(window), "player-title");
        g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(title)), ==, "Fixture song");
        GtkRange *seek = GTK_RANGE(find_named(GTK_WIDGET(window), "player-position"));
        g_assert_cmpfloat(gtk_range_get_value(seek), ==, (gdouble)offset / G_USEC_PER_SEC);
    } else if (!run->paused) {
        /* Require decoded, advancing audio, not just a request to play. */
        if (position < G_USEC_PER_SEC || !geezer_player_get_seekable(player)) return G_SOURCE_CONTINUE;
        g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PLAYING);
        if (run->phase == SESSION_SAVE) {
            gtk_window_maximize(window); /* Give the docked Queue room to resize. */
            g_action_group_activate_action(G_ACTION_GROUP(run->app), "play-pause", NULL);
            geezer_controller_set_volume(controller, 0.37);
            geezer_controller_seek(controller, offset);
            run->paused = TRUE;
            return G_SOURCE_CONTINUE;
        }
    } else {
        g_assert_cmpint(geezer_controller_state(controller), ==, GEEZER_PLAYER_PAUSED);
        if (position != offset) return G_SOURCE_CONTINUE;
    }
    check_session_layout(run, window);
    if (run->phase == SESSION_OPEN) {
        if (!run->background_position) {
            g_assert_false(geezer_controller_config(controller)->quit_on_close);
            run->background_position = position;
            gtk_window_close(window);
            return G_SOURCE_CONTINUE;
        }
        /* Enable it in the reopened window. Explicit Quit still exits, and
         * the next process must honour the saved choice without opening Preferences. */
        g_assert_true(gtk_widget_activate_action(GTK_WIDGET(window), "app.preferences", NULL));
        AdwDialog *dialog = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window));
        g_assert_true(ADW_IS_PREFERENCES_DIALOG(dialog));
        AdwSwitchRow *close = window_close_row(ADW_PREFERENCES_DIALOG(dialog));
        g_assert_false(adw_switch_row_get_active(close));
        adw_switch_row_set_active(close, TRUE);
        while (!geezer_controller_config(controller)->quit_on_close) g_main_context_iteration(NULL, TRUE);
        adw_dialog_force_close(dialog);
    }
    run->checked = TRUE;
    if (run->phase == SESSION_RESTORE) {
        g_assert_false(geezer_controller_config(controller)->quit_on_close);
        gtk_window_close(window); /* Preloading alone must not keep the application alive. */
    } else if (run->phase == SESSION_CLOSE) {
        g_assert_true(geezer_controller_config(controller)->quit_on_close);
        g_assert_true(geezer_controller_active(controller));
        g_assert_null(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)));
        gtk_window_close(window);
    } else g_action_group_activate_action(G_ACTION_GROUP(run->app), "quit", NULL);
    return G_SOURCE_REMOVE;
}


static void run_session_launch(gconstpointer data)
{
    g_assert_true(g_test_subprocess());
    g_assert_true(require_gui_display());
    SessionRun run = {.phase = GPOINTER_TO_UINT(data)};
    if (run.phase == SESSION_EMPTY) {
        run_display_fixture(open_idle_queue);
        g_assert_true(geezer_window_load(&run.layout, NULL));
        g_assert_true(run.layout.queue_open);
        g_assert_cmpfloat(run.layout.navigation_width, ==, 0);
        g_assert_cmpfloat(run.layout.queue_width, ==, 0);
        g_assert_cmpfloat(run.layout.volume, ==, 1.0);
        g_autoptr(GError) error = NULL;
        g_assert_null(geezer_session_load("42", FALSE, &error));
        g_assert_no_error(error);
        return;
    }
    g_assert_true(geezer_window_load(&run.layout, NULL));
    if (run.phase == SESSION_OFFLINE) {
        GeezerSession *previous = geezer_session_new();
        previous->account_id = g_strdup("42");
        GeezerSessionItem *track = g_new0(GeezerSessionItem, 1);
        track->id = g_strdup("100"); track->serial = 9;
        g_ptr_array_add(previous->items, track);
        previous->cursor = 0; previous->resumable = TRUE; previous->position_us = 12345;
        run.layout.queue_open = FALSE;
        g_assert_true(geezer_window_save(&run.layout, NULL));
        g_assert_true(geezer_session_save(previous, NULL));
        geezer_session_free(previous);
        run_display_fixture(open_idle_queue);
        g_assert_true(geezer_window_load(&run.layout, NULL));
        g_assert_true(run.layout.queue_open);
        GeezerSession *saved = load_saved_session("42");
        g_assert_cmpuint(saved->items->len, ==, 1);
        g_assert_cmpstr(((GeezerSessionItem *)saved->items->pdata[0])->id, ==, "100");
        g_assert_cmpint(saved->position_us, ==, 12345);
        geezer_session_free(saved);
        return;
    }
    if (run.phase == SESSION_SAVE) {
        GeezerConfig config = {.arl=g_strnfill(64, 'a'), .quality=g_strdup("MP3_128"),
                               .disable_listening_history=TRUE, .show_lyrics=TRUE};
        GeezerProfile profile = {.id="42", .name="Test Listener"};
        g_assert_true(geezer_profile_save(&profile, &config, FALSE, NULL));
        g_assert_true(geezer_config_select(profile.id, NULL));
        geezer_config_clear(&config);
    }
    run.track_id = run.phase == SESSION_OPEN ? "123457" : "123456";
    run.app = new_window_fixture();
    g_autoptr(GAsyncQueue) auth = NULL;
    if (run.phase == SESSION_SHUFFLE) {
        run.auth = auth = g_async_queue_new();
        g_signal_connect_after(run.app, "startup", G_CALLBACK(install_startup_link_transport), auth);
    } else g_signal_connect(run.app, "action-added::play-pause", G_CALLBACK(install_session_transport), &run);
    /* A native command-line path must neither play nor suppress the valid
     * account-bound bookmark. Plain activation is checked on the next launch. */
    g_autofree gchar *local = NULL;
    if (run.phase == SESSION_INVALID_OPEN) {
        gsize size;
        g_autofree guint8 *wav = make_audio(&size);
        local = g_build_filename(test_home, "not-a-deezer-link.wav", NULL);
        g_assert_true(g_file_set_contents(local, (const gchar *)wav, size, NULL));
    }
    char *args[] = {"geezer-session-test", local, NULL};
    g_timeout_add(20, check_playback_session, &run);
    g_assert_cmpint(g_application_run(G_APPLICATION(run.app), args[1] ? 2 : 1, args), ==, 0);
    g_assert_true(run.checked);
    g_assert_false(geezer_application_failed(run.app));
    g_assert_cmpuint(background_sent, ==, run.phase == SESSION_OPEN ? 1 : 0);
    g_assert_cmpuint(background_withdrawn, ==, background_sent);

    /* Check each exit before the next launch: neither an idle shutdown nor a
     * stale snapshot from the previous track can stand in for a playing close. */
    GeezerSessionLayout layout;
    g_assert_true(geezer_window_load(&layout, NULL));
    g_assert_cmpfloat_with_epsilon(layout.navigation_width, run.layout.navigation_width, 0.001);
    g_assert_cmpfloat_with_epsilon(layout.queue_width, run.layout.queue_width, 0.001);
    g_assert_cmpint(layout.queue_open, ==, run.layout.queue_open);
    g_assert_cmpfloat_with_epsilon(layout.volume, 0.37, 0.0001);
    GeezerSession *saved = load_saved_session("42");
    g_assert_cmpuint(saved->items->len, ==, 1);
    g_assert_cmpuint(saved->cursor, ==, 0);
    GeezerSessionItem *current = g_ptr_array_index(saved->items, saved->cursor);
    g_assert_cmpstr(current->id, ==, run.track_id);
    g_assert_cmpstr(current->title, ==, run.phase == SESSION_OPEN ? "Explicit song" : "Fixture song");
    g_assert_true(saved->resumable);
    g_assert_cmpint(saved->position_us, >=, G_USEC_PER_SEC);
    if (run.phase == SESSION_SHUFFLE) {
        g_assert_true(saved->shuffle);
        g_assert_cmpint(saved->position_us, ==, 7250000);
    }
    geezer_session_free(saved);
    g_object_unref(run.app);
}

static void test_playback_session(void)
{
    if (!require_gui_display()) return;
    /* Separate address spaces: only files in the private fixture survive Quit. */
    const gchar *home = g_getenv("GEEZER_GUI_SESSION_FIXTURE");
    g_assert_cmpint(g_mkdir(home, 0700), ==, 0);
    for (guint i = 0; i < G_N_ELEMENTS(session_launches); ++i) {
        g_test_trap_subprocess(session_launches[i], 15 * G_USEC_PER_SEC, 0);
        if (!g_test_trap_has_passed()) remove_tree(home);
        g_test_trap_assert_passed();
    }
    remove_tree(home);
}

static void test_window_lifecycle(void)
{
    if (!require_gui_display()) return;
    GeezerApplication *application = new_window_fixture();
    GuiRun run = {.application = application,
                  .deadline = g_get_monotonic_time() + 15 * G_USEC_PER_SEC};
    g_weak_ref_init(&run.old_window, NULL);
    g_application_hold(G_APPLICATION(application));
    g_signal_connect_after(application, "activate", G_CALLBACK(activated), &run);
    g_signal_connect_after(application, "shutdown", G_CALLBACK(shutdown_finished), &run);
    char *arguments[] = {"geezer-ui-test", NULL};
    int status = g_application_run(G_APPLICATION(application), 1, arguments);
    if (run.source) g_source_remove(run.source);
    g_assert_cmpint(status, ==, 0);
    g_assert_false(geezer_application_failed(application));
    g_assert_true(run.shutdown);
    g_assert_cmpuint(run.step, ==, 9);
    g_assert_cmpuint(run.activations, ==, 2);
    g_weak_ref_clear(&run.old_window);
    g_clear_object(&run.browser_model);
    g_clear_object(&run.queue_model);
    g_clear_object(&run.browser_scroll);
    g_object_unref(application);
}

typedef struct {
    guint width;
    gboolean queue, mixed, album;
} ResizeCase;

/* The 680-pixel requests exercise the supported minimum. Other widths are
 * expressed in sp, as is the queue breakpoint. A window manager may grant a
 * different size: assertions below use actual painted bounds and require
 * observed narrow/wide coverage, not equality with these requests. */
static const ResizeCase resize_cases[] = {
    {1400, TRUE, FALSE, FALSE},
    {1200, FALSE, FALSE, FALSE}, {1060, FALSE, FALSE, FALSE}, {680, FALSE, FALSE, FALSE},
    {1200, TRUE, TRUE, FALSE}, {1100, TRUE, TRUE, FALSE}, {1060, TRUE, TRUE, FALSE}, {680, TRUE, TRUE, FALSE},
    {1200, TRUE, FALSE, FALSE}, {680, FALSE, TRUE, FALSE},
    {1200, FALSE, FALSE, TRUE}, {680, FALSE, FALSE, TRUE}, {1200, TRUE, FALSE, TRUE},
    {1400, TRUE, FALSE, FALSE}
};

typedef struct {
    GeezerApplication *application;
    GtkWindow *window;
    GdkFrameClock *clock;
    guint source, tick, step, sample, frames, stable_frames;
    enum { FOCUS_SEARCH, MEASURE_NUMBER, MEASURE_PLAY, MEASURE_NUMBER_AGAIN } album_focus_phase;
    gint last_width, last_height, last_content_width, previous_width, desired_width;
    gint last_navigation_width, last_queue_width, last_centre_width;
    gint64 deadline, sample_started;
    graphene_rect_t album_bounds[4];
    GtkWidget *queue_container, *queue_pane;
    GListModel *pane_model;
    GObject *pane_row;
    guint pane_model_changes;
    guint64 queue_revision;
    gdouble pane_preferences[2];
    gboolean size_requested, pane_setup_done, pane_controls_covered[2], pane_restore_covered;
    gboolean pane_cancel_constrained_covered, pane_geometry_constrained;
    gboolean covered[2][2], navigation_covered[2], album_covered[2], shutdown;
} ResizeRun;

static GtkWindowControls *find_end_controls(GtkWidget *widget)
{
    if (GTK_IS_WINDOW_CONTROLS(widget) &&
        gtk_window_controls_get_side(GTK_WINDOW_CONTROLS(widget)) == GTK_PACK_END)
        return GTK_WINDOW_CONTROLS(widget);
    for (GtkWidget *child = gtk_widget_get_first_child(widget); child;
         child = gtk_widget_get_next_sibling(child)) {
        GtkWindowControls *controls = find_end_controls(child);
        if (controls) return controls;
    }
    return NULL;
}

static GtkWidget *find_title_button(GtkWidget *widget, const gchar *style)
{
    if (GTK_IS_BUTTON(widget) && gtk_widget_has_css_class(widget, style)) return widget;
    for (GtkWidget *child = gtk_widget_get_first_child(widget); child;
         child = gtk_widget_get_next_sibling(child)) {
        GtkWidget *button = find_title_button(child, style);
        if (button) return button;
    }
    return NULL;
}

static void assert_painted_inside(GtkWidget *widget, GtkWidget *container)
{
    g_assert_nonnull(widget);
    g_assert_true(gtk_widget_get_visible(widget));
    g_assert_true(gtk_widget_get_child_visible(widget));
    g_assert_true(gtk_widget_get_mapped(widget));
    graphene_rect_t bounds;
    g_assert_true(gtk_widget_compute_bounds(widget, container, &bounds));
    g_assert_cmpfloat(bounds.size.width, >, 0);
    g_assert_cmpfloat(bounds.size.height, >, 0);
    /* Allow one logical pixel for fractional transforms, never a clipped
     * button or a header allocated wider than its containing surface. */
    g_assert_cmpfloat(bounds.origin.x, >=, -1);
    g_assert_cmpfloat(bounds.origin.y, >=, -1);
    g_assert_cmpfloat(bounds.origin.x + bounds.size.width, <=, gtk_widget_get_width(container) + 1);
    g_assert_cmpfloat(bounds.origin.y + bounds.size.height, <=, gtk_widget_get_height(container) + 1);
}

static void check_animated_queue_restore(GeezerApplication *app, GtkWindow *window)
{
    AdwOverlaySplitView *split = ADW_OVERLAY_SPLIT_VIEW(find_widget(GTK_WIDGET(window), ADW_TYPE_OVERLAY_SPLIT_VIEW));
    GtkWidget *sidebar = adw_overlay_split_view_get_sidebar(split);
    /* Check both startup and a normal animated reopening. The action alone
     * can be correct even when the first allocation fails. */
    for (guint i = 0; i < 2; ++i) {
        if (i) {
            g_action_group_activate_action(G_ACTION_GROUP(app), "queue", NULL);
            assert_queue_open(app, window, FALSE);
            while (gtk_widget_get_mapped(sidebar)) gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
            g_action_group_activate_action(G_ACTION_GROUP(app), "queue", NULL);
        }
        assert_queue_open(app, window, TRUE);
        do gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
        while (adw_swipeable_get_progress(ADW_SWIPEABLE(split)) != 1.);
        assert_painted_inside(sidebar, GTK_WIDGET(split));
        assert_painted_inside(adw_overlay_split_view_get_content(split), GTK_WIDGET(split));
    }
}

static void test_animated_queue_restore(gconstpointer data)
{
    if (!require_gui_display()) return;
    if (!g_test_subprocess()) { trap_gui_fixture(); return; }
    /* Large text puts the default 1100px window below the 1080sp overlay breakpoint. */
    g_object_set(gtk_settings_get_default(), "gtk-enable-animations", TRUE,
                 "gtk-xft-dpi", GPOINTER_TO_INT(data) * 1024, NULL);
    g_autoptr(GeezerApplication) app = new_window_fixture();
    GeezerSessionLayout layout = {.queue_open=TRUE, .volume=0.7};
    g_assert_true(geezer_window_save(&layout, NULL));
    DisplayFixture fixture = {.check=check_animated_queue_restore, .quit_action=TRUE};
    g_signal_connect_after(app, "activate", G_CALLBACK(drive_display_fixture), &fixture);
    gchar *args[] = {"geezer-queue-restore-test", NULL};
    g_assert_cmpint(g_application_run(G_APPLICATION(app), 1, args), ==, 0);
    g_assert_true(fixture.completed);
}

static void assert_header_geometry(ResizeRun *run)
{
    GtkWidget *window = GTK_WIDGET(run->window);
    GtkWidget *header = find_named(window, "window-header");
    GtkWidget *bin = find_named(window, "content-breakpoints");
    GtkWidget *toolbar = find_named(window, "window-toolbar");
    GtkWidget *player = find_named(window, "player-bar");
    g_assert_true(ADW_IS_HEADER_BAR(header));
    g_assert_true(ADW_IS_BREAKPOINT_BIN(bin));
    g_assert_true(ADW_IS_TOOLBAR_VIEW(toolbar));
    g_assert_true(gtk_widget_is_ancestor(header, toolbar));
    g_assert_true(gtk_widget_is_ancestor(player, toolbar));
    g_assert_false(gtk_widget_is_ancestor(header, bin));
    g_assert_false(gtk_widget_is_ancestor(player, bin));
    assert_painted_inside(header, window);
    assert_painted_inside(player, window);
    assert_painted_inside(find_named(player, "lyrics-toggle"), player);
    assert_painted_inside(find_named(player, "queue-toggle"), player);
    GtkWindowControls *controls = find_end_controls(header);
    g_assert_nonnull(controls);
    g_assert_false(gtk_window_controls_get_empty(controls));
    g_assert_false(gtk_widget_is_ancestor(GTK_WIDGET(controls), bin));
    assert_painted_inside(GTK_WIDGET(controls), header);
    assert_painted_inside(GTK_WIDGET(controls), window);
    const gchar *styles[] = {"minimize", "maximize", "close"};
    for (guint i = 0; i < G_N_ELEMENTS(styles); ++i) {
        GtkWidget *button = find_title_button(GTK_WIDGET(controls), styles[i]);
        g_assert_nonnull(button);
        assert_painted_inside(button, GTK_WIDGET(controls));
        assert_painted_inside(button, window);
    }
}

static void assert_pane_geometry(ResizeRun *run)
{
    GtkWidget *window = GTK_WIDGET(run->window);
    GtkWidget *layout = find_named(window, "pane-layout");
    GtkWidget *navigation = find_named(window, "library-sidebar");
    GtkWidget *centre = gtk_widget_get_parent(find_named(window, "album-breakpoints"));
    GtkWidget *queue = find_named(window, "queue-container");
    GtkWidget *handles[] = {find_named(window, "navigation-resize-handle"),
        find_named(window, "queue-resize-handle")};
    AdwOverlaySplitView *split = ADW_OVERLAY_SPLIT_VIEW(find_widget(window, ADW_TYPE_OVERLAY_SPLIT_VIEW));
    gboolean visible[] = {gtk_widget_get_visible(navigation),
        adw_overlay_split_view_get_show_sidebar(split) && !adw_overlay_split_view_get_collapsed(split)};
    gdouble scale = adw_length_unit_to_px(ADW_LENGTH_UNIT_SP, 1, gtk_widget_get_settings(window));
    GeezerPaneSizing sizing = current_pane_sizing(run->application, run->window);
    g_assert_true(sizing.valid);
    assert_pane_preferences(run->application, run->pane_preferences);
    g_assert_true(queue == run->queue_container);
    g_assert_true(find_named(window, "queue-pane") == run->queue_pane);
    GtkWidget *pages = gtk_overlay_get_child(GTK_OVERLAY(queue));
    g_assert_true(GTK_IS_STACK(pages));
    g_assert_true(gtk_widget_get_parent(run->queue_pane) == pages);
    g_assert_true(gtk_stack_get_visible_child(GTK_STACK(pages)) == run->queue_pane);
    g_assert_true(adw_overlay_split_view_get_sidebar(split) == queue);
    for (guint i = 0; i < G_N_ELEMENTS(handles); ++i) {
        g_assert_cmpint(gtk_widget_is_visible(handles[i]), ==, visible[i]);
        assert_pane_accessibility(handles[i], i, &sizing);
        if (!visible[i]) {
            g_assert_false(gtk_widget_has_focus(handles[i]));
            g_assert_false(set_accessible_pane_width(handles[i], 480));
            continue;
        }
        GtkWidget *pane = i ? queue : navigation;
        assert_painted_inside(handles[i], pane);
        g_assert_cmpint(gtk_widget_get_width(handles[i]), ==, 8);
        gdouble minimum = i ? sizing.queue_min : sizing.navigation_min;
        gdouble maximum = i ? sizing.queue_max : sizing.navigation_max;
        g_assert_cmpint(gtk_widget_is_sensitive(handles[i]), ==, sizing.fits && maximum > minimum);
    }
    if (!visible[1]) {
        g_assert_cmpfloat(adw_overlay_split_view_get_min_sidebar_width(split), ==, 340);
        g_assert_cmpfloat(adw_overlay_split_view_get_max_sidebar_width(split), ==, 380);
    }
    if (sizing.fits) {
        if (visible[0])
            g_assert_cmpfloat_with_epsilon(gtk_widget_get_width(navigation), sizing.navigation_width * scale, 1.1);
        if (visible[1])
            g_assert_cmpfloat_with_epsilon(gtk_widget_get_width(queue), sizing.queue_width * scale, 1.1);
        graphene_rect_t centre_bounds;
        g_assert_true(gtk_widget_compute_bounds(centre, layout, &centre_bounds));
        gdouble centre_outer = centre_bounds.size.width;
        g_assert_cmpfloat_with_epsilon(centre_outer, sizing.centre_width * scale, 2.1);
        g_assert_cmpfloat_with_epsilon((visible[0] ? gtk_widget_get_width(navigation) : 0) +
            centre_outer + (visible[1] ? gtk_widget_get_width(queue) : 0), gtk_widget_get_width(layout), 2.1);
    } else {
        run->pane_geometry_constrained = TRUE;
        g_test_message("Pane sample %u cannot fit measured minima; handles are locked and preferences retained", run->sample + 1);
    }
    if (run->pane_model) {
        GObject *same = g_list_model_get_item(run->pane_model, 0);
        g_assert_true(same == run->pane_row);
        g_object_unref(same);
        g_assert_cmpuint(run->pane_model_changes, ==, 0);
    }
    g_assert_cmpuint(geezer_application_test_queue_revision(run->application), ==, run->queue_revision);
    if (run->sample + 1 == G_N_ELEMENTS(resize_cases) && visible[0] && visible[1] && sizing.fits &&
        fabs(sizing.navigation_width - run->pane_preferences[0]) < 0.01 &&
        fabs(sizing.queue_width - run->pane_preferences[1]) < 0.01)
        run->pane_restore_covered = TRUE;
}

static void assert_album_geometry(ResizeRun *run)
{
    GtkWidget *window = GTK_WIDGET(run->window);
    assert_detail_find(run->window);
    GtkWidget *header = find_named(window, "detail-header");
    assert_painted_inside(find_named(window, "local-find-button"), header);
    GtkWidget *scroll = gtk_widget_get_ancestor(header, GTK_TYPE_SCROLLED_WINDOW);
    GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroll));
    /* Do not start scrolling controls while there is still enough room for
     * the whole header above the catalogue's requested minimum. */
    GtkWidget *bin = find_named(window, "album-breakpoints");
    if (gtk_adjustment_get_page_size(adj) < gtk_adjustment_get_upper(adj)) {
        gint minimum;
        gtk_widget_measure(bin, GTK_ORIENTATION_VERTICAL, gtk_widget_get_width(bin), &minimum, NULL, NULL, NULL);
        g_assert_cmpint(gtk_widget_get_height(bin), ==, minimum);
    }
    GtkWidget *list = find_named(window, "browser-list");
    GtkWidget *columns = find_named(window, "album-track-columns");
    g_assert_true(ADW_IS_BREAKPOINT_BIN(bin));
    GtkWidget *ordinary = find_track_row(list, "Ordinary album track");
    GtkWidget *guest = find_track_row(list,
        "A long album track title that must yield space to artist credits and its actions");
    g_assert_nonnull(ordinary);
    g_assert_nonnull(guest);
    g_assert_false(gtk_list_view_get_show_separators(GTK_LIST_VIEW(list)));
    assert_album_number(ordinary, 7);
    assert_album_number(guest, 12345);
    GtkWidget *title = g_object_get_data(G_OBJECT(guest), "title");
    GtkWidget *caption = g_object_get_data(G_OBJECT(guest), "subtitle");
    GtkWidget *plain = g_object_get_data(G_OBJECT(ordinary), "subtitle");
    g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(plain)), ==, "");
    g_assert_false(geezer_caption_has_links(GTK_LABEL(plain)));
    g_assert_false(gtk_widget_get_can_target(plain));
    g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(caption)), ==,
        "A guest artist with a deliberately long name, Another featured performer with a long name");
    g_assert_cmpstr(gtk_widget_get_tooltip_text(caption), ==,
        gtk_label_get_text(GTK_LABEL(caption)));
    assert_painted_inside(title, guest);
    assert_painted_inside(caption, guest);
    assert_painted_inside(g_object_get_data(G_OBJECT(guest), "tail"), guest);
    assert_painted_inside(find_named(guest, "track-favourite-button"), guest);
    g_assert_false(gtk_widget_get_visible(find_named(guest, "track-artwork")));
    g_assert_false(gtk_widget_get_visible(find_named(ordinary, "track-artwork")));
    gdouble sp = adw_length_unit_from_px(ADW_LENGTH_UNIT_SP, gtk_widget_get_width(bin),
        gtk_widget_get_settings(bin));
    if (sp < 679 || sp > 681) {
        gboolean narrow = sp < 679;
        GtkWidget *labels = g_object_get_data(G_OBJECT(guest), "labels");
        g_assert_true(gtk_widget_get_parent(caption) == (narrow ? labels : guest));
        g_assert_cmpint(gtk_widget_get_visible(columns), ==, !narrow);
        g_assert_cmpint(gtk_widget_get_visible(plain), ==, !narrow);
        graphene_rect_t title_bounds, caption_bounds;
        g_assert_true(gtk_widget_compute_bounds(title, guest, &title_bounds));
        g_assert_true(gtk_widget_compute_bounds(caption, guest, &caption_bounds));
        if (narrow)
            g_assert_cmpfloat(caption_bounds.origin.y, >=,
                title_bounds.origin.y + title_bounds.size.height - 1);
        else {
            g_assert_cmpfloat(caption_bounds.origin.x, >=,
                title_bounds.origin.x + title_bounds.size.width - 1);
            assert_painted_inside(find_named(window, "album-artist-column"), columns);
        }
        run->album_covered[narrow] = TRUE;
    }
    g_test_message("Album catalogue allocation %.1f sp: credits %s", sp,
        gtk_widget_get_parent(caption) == guest ? "beside titles" : "below titles");
}

static gboolean sample_album_play_geometry(ResizeRun *run)
{
    GtkWidget *window = GTK_WIDGET(run->window);
    if (run->album_focus_phase == FOCUS_SEARCH) {
        /* The preceding size may still have a modal Queue overlay. Establish
         * the unfocused baseline only after arriving at this sample's size. */
        g_assert_true(gtk_widget_grab_focus(find_named(window, "search-entry")));
        run->album_focus_phase = MEASURE_NUMBER;
        run->frames = run->stable_frames = 0;
        return FALSE;
    }
    GtkWidget *row = find_track_row(find_named(window, "browser-list"),
        "A long album track title that must yield space to artist credits and its actions");
    g_assert_nonnull(row);
    GtkWidget *widgets[] = {find_named(row, "track-leading-slot"),
        find_named(row, "track-play-button"), g_object_get_data(G_OBJECT(row), "title"),
        g_object_get_data(G_OBJECT(row), "subtitle")};
    GtkEventControllerMotion *motion = g_object_get_data(G_OBJECT(row), "card-motion");
    assert_album_number(row, 12345);
    assert_painted_inside(find_named(row, "album-track-number"), widgets[0]);
    for (guint i = 0; i < G_N_ELEMENTS(widgets); ++i) {
        assert_painted_inside(widgets[i], row);
        graphene_rect_t bounds;
        g_assert_true(gtk_widget_compute_bounds(widgets[i], row, &bounds));
        if (run->album_focus_phase == MEASURE_NUMBER) run->album_bounds[i] = bounds;
        else {
            const graphene_rect_t *before = &run->album_bounds[i];
            g_assert_cmpfloat_with_epsilon(bounds.origin.x, before->origin.x, 0.5);
            g_assert_cmpfloat_with_epsilon(bounds.origin.y, before->origin.y, 0.5);
            g_assert_cmpfloat_with_epsilon(bounds.size.width, before->size.width, 0.5);
            g_assert_cmpfloat_with_epsilon(bounds.size.height, before->size.height, 0.5);
        }
    }
    if (run->album_focus_phase == MEASURE_PLAY) assert_album_play_revealed(row, TRUE);
    else if (!gtk_event_controller_motion_contains_pointer(motion))
        assert_album_play_revealed(row, FALSE);
    if (run->album_focus_phase == MEASURE_NUMBER_AGAIN) return TRUE;
    /* Compare actual allocations across painted frames, including a number
     * wider than the Play icon. Merely comparing pre-paint allocations would
     * miss an incorrect overlay measurement or a deferred title shift. */
    g_assert_true(gtk_widget_grab_focus(run->album_focus_phase == MEASURE_PLAY ?
        find_named(window, "search-entry") : widgets[1]));
    ++run->album_focus_phase;
    run->frames = run->stable_frames = 0;
    return FALSE;
}

static void resize_after_paint(GdkFrameClock *clock, ResizeRun *run)
{
    (void)clock;
    GtkWidget *window = GTK_WIDGET(run->window);
    if (!gtk_widget_get_mapped(window) || gtk_widget_get_width(window) <= 0 ||
        gtk_widget_get_height(window) <= 0) return;
    /* Check every valid painted frame, including intermediate allocations;
     * checking only the settled size could miss disappearing controls. */
    assert_header_geometry(run);
    GtkWidget *bin = find_named(window, "content-breakpoints");
    /* AdwBreakpointBin temporarily unmaps its child when switching layouts.
     * Chrome must still be painted, but this is not a live content sample. */
    if (!gtk_widget_get_child_visible(adw_breakpoint_bin_get_child(ADW_BREAKPOINT_BIN(bin)))) {
        run->stable_frames = 0;
        return;
    }
    assert_painted_inside(find_named(window, "account-button"), window);
    gint width = gtk_widget_get_width(window), height = gtk_widget_get_height(window);
    gint content_width = gtk_widget_get_width(bin);
    gint navigation_width = gtk_widget_get_width(find_named(window, "library-sidebar"));
    gint queue_width = gtk_widget_get_width(find_named(window, "queue-container"));
    gint centre_width = gtk_widget_get_width(gtk_widget_get_parent(find_named(window, "album-breakpoints")));
    run->stable_frames = width == run->last_width && height == run->last_height &&
        content_width == run->last_content_width && navigation_width == run->last_navigation_width &&
        queue_width == run->last_queue_width && centre_width == run->last_centre_width ?
        run->stable_frames + 1 : 0;
    run->last_width = width;
    run->last_height = height;
    run->last_content_width = content_width;
    run->last_navigation_width = navigation_width;
    run->last_queue_width = queue_width;
    run->last_centre_width = centre_width;
    ++run->frames;
}

static gboolean resize_tick(GtkWidget *widget, GdkFrameClock *clock, gpointer data)
{
    (void)clock; (void)data;
    /* Request real paint phases while collecting a short allocation sample. */
    gtk_widget_queue_draw(widget);
    return G_SOURCE_CONTINUE;
}

static void resize_listing(GeezerApplication *application, gboolean mixed, gboolean album)
{
    geezer_application_test_profile(application,
        "A deliberately long account display name that must yield space to Search and the window controls", NULL);
    static GeezerEntry albums[12];
    static gchar paths[12][32];
    static GeezerListing gallery = {.entries=albums, .length=G_N_ELEMENTS(albums)};
    static GeezerEntry results[] = {
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/901", .play_path="/track/901",
         .title="A long song title that should remain readable without moving the window controls outside the window",
         .subtitle="An artist with a long display name", .artist_path="/artist/902"},
        {.kind=GEEZER_ENTITY_ARTIST, .path="/artist/902", .play_path="/artist/902/top",
         .title="An artist with a long display name and an extended subtitle"},
        {.kind=GEEZER_ENTITY_ALBUM, .path="/album/903", .play_path="/album/903",
         .title="A very long album title with an expanded edition and additional tracks"},
        {.kind=GEEZER_ENTITY_PLAYLIST, .path="/playlist/904", .play_path="/playlist/904",
         .title="A playlist title that is substantially longer than the available compact card width"}
    };
    static GeezerListing overview = {.entries=results, .length=G_N_ELEMENTS(results),
        .search_all=TRUE, .title="Search results", .play_path="/search/track?q=resize"};
    static GeezerArtistCredit credits[] = {
        {.name="Album performer", .path="/artist/902", .role=0},
        {.name="A guest artist with a deliberately long name", .path="/artist/905", .role=0},
        {.name="Another featured performer with a long name", .path="/artist/906", .role=5}
    };
    static GeezerEntry tracks[] = {
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/907", .play_path="/track/907",
         .title="Ordinary album track", .subtitle="Album performer", .artist_path="/artist/902",
         .album="Resize album", .album_path="/album/903", .detail="3:00",
         .track_number=7,
         .artists=credits, .n_artists=1, .artists_known=TRUE},
        {.kind=GEEZER_ENTITY_TRACK, .path="/track/908", .play_path="/track/908",
         .title="A long album track title that must yield space to artist credits and its actions",
         .subtitle="Album performer", .artist_path="/artist/902", .album="Resize album",
         .album_path="/album/903", .detail="4:00",
         .track_number=12345,
         .artists=credits, .n_artists=G_N_ELEMENTS(credits), .artists_known=TRUE}
    };
    static GeezerListing album_listing = {.kind=GEEZER_ENTITY_ALBUM, .title="Resize album",
        .subtitle="Album performer", .artist_path="/artist/902", .play_path="/album/903",
        .entries=tracks, .length=G_N_ELEMENTS(tracks), .playable=TRUE,
        .album_artists=credits, .n_album_artists=1, .album_artist_mode=GEEZER_ALBUM_ARTISTS_WITH};
    for (guint i = 0; i < G_N_ELEMENTS(albums); ++i) {
        g_snprintf(paths[i], sizeof paths[i], "/album/%u", 950 + i);
        albums[i] = (GeezerEntry){.kind=GEEZER_ENTITY_ALBUM, .path=paths[i], .play_path=paths[i],
            .title="Long catalogue title with an expanded edition, bonus tracks and additional descriptive text",
            .subtitle="A deliberately long artist name for the window allocation fixture",
            .artist_path="/artist/902"};
    }
    geezer_application_test_display_listing(application, album ? &album_listing : mixed ? &overview : &gallery,
        album ? "/album/903" : mixed ? "/search/all?q=resize" : "/albums");
}

static void check_compact_window(GeezerApplication *app, GtkWindow *window)
{
    start_remote_title(app, window, "/album/88");
    GeezerController *controller = geezer_application_test_controller(app);
    geezer_controller_pause(controller);
    geezer_controller_set_show_lyrics(controller, TRUE);
    GtkWidget *root = GTK_WIDGET(window);
    GtkWidget *player = find_named(root, "player-bar");
    GtkWidget *row = gtk_widget_get_first_child(player);
    GtkWidget *quality = find_named(player, "player-quality");
    GtkWidget *bin = find_named(root, "content-breakpoints");
    GtkWidget *stack = find_named(bin, "browser-stack");
    GtkWidget *search = find_named(root, "search-entry");
    GtkWidget *scroll = gtk_widget_get_ancestor(search, GTK_TYPE_SCROLLED_WINDOW);
    GtkSettings *settings = gtk_widget_get_settings(root);
    gboolean constrained = FALSE;
    gtk_window_unmaximize(window);
    gtk_test_widget_wait_for_draw(root);
    gtk_window_set_default_size(window, 680, 520);
    for (gint percent = 100; percent <= 150; percent += 25) {
        g_object_set(settings, "gtk-xft-dpi", 96 * 1024 * percent / 100, NULL);
        for (guint i = 0; i < 3; ++i) {
            resize_listing(app, i == 1, i == 2);
            for (guint frame = 0; frame < 5; ++frame) gtk_test_widget_wait_for_draw(root);
            double scale = adw_length_unit_to_px(ADW_LENGTH_UNIT_SP, 1, settings);
            g_test_message("Compact %dx%d, %.2f px/sp, page %u, catalogue %dx%d", gtk_widget_get_width(root),
                gtk_widget_get_height(root), scale, i, gtk_widget_get_width(stack), gtk_widget_get_height(stack));
            if (gtk_widget_get_width(root) > 680 || gtk_widget_get_height(root) > 520) constrained = TRUE;
            g_assert_cmpint(gtk_widget_get_height(stack), >=, 100);
            g_assert_cmpfloat_with_epsilon(scale, percent / 100., 0.01);
            assert_painted_inside(find_named(root, "window-header"), root);
            assert_painted_inside(player, root);
            g_assert_true(gtk_widget_get_mapped(quality));
            g_assert_false(pango_layout_is_ellipsized(gtk_label_get_layout(GTK_LABEL(quality))));
            g_assert_true(gtk_widget_get_mapped(find_named(player, "lyrics-toggle")));
            g_assert_true(gtk_widget_get_mapped(find_named(player, "queue-toggle")));
            for (GtkWidget *child = gtk_widget_get_first_child(row); child; child = gtk_widget_get_next_sibling(child))
                assert_painted_inside(child, player);
            assert_painted_inside(scroll, bin);
            assert_painted_inside(stack, bin);
            if (i == 2) {
                GtkWidget *find = find_named(root, "local-find-button");
                g_assert_true(gtk_widget_grab_focus(find));
                gtk_test_widget_wait_for_draw(root);
                assert_painted_inside(find, scroll);
                g_action_group_change_action_state(G_ACTION_GROUP(app), "select", g_variant_new_boolean(TRUE));
                gtk_test_widget_wait_for_draw(root);
                GtkWidget *append = find_named(root, "selection-append");
                g_assert_true(gtk_widget_get_mapped(append));
                assert_painted_inside(stack, bin);
                g_action_group_change_action_state(G_ACTION_GROUP(app), "select", g_variant_new_boolean(FALSE));
                g_assert_true(gtk_widget_grab_focus(search));
                gtk_test_widget_wait_for_draw(root);
                assert_painted_inside(search, scroll);
                GtkWidget *area = find_named(root, "search-area");
                GtkListBox *list = GTK_LIST_BOX(find_named(area, "search-suggestion-list"));
                while (!gtk_list_box_get_row_at_index(list, 0)) g_main_context_iteration(NULL, TRUE);
                gtk_test_widget_wait_for_draw(root);
                g_assert_true(press_named_key(area, "search-navigation", GDK_KEY_Down, 0));
                gtk_test_widget_wait_for_draw(root);
                GtkWidget *suggestion = GTK_WIDGET(gtk_list_box_get_row_at_index(list, 0));
                g_assert_true(gtk_root_get_focus(GTK_ROOT(window)) == suggestion);
                g_assert_true(gtk_list_box_get_selected_row(list) == GTK_LIST_BOX_ROW(suggestion));
                assert_painted_inside(suggestion, scroll);
                g_assert_true(press_named_key(area, "search-shortcuts", GDK_KEY_Escape, 0));
                g_assert_false(gtk_widget_get_visible(find_named(area, "search-suggestions")));
            }
        }
    }
    gtk_settings_reset_property(settings, "gtk-xft-dpi");
    geezer_application_test_display_listing(app, NULL, NULL);
    geezer_controller_stop(controller);
    if (constrained) g_test_skip("Compositor did not grant the minimum 680×520 at every text size");
}

static void test_compact_window(void) { run_display_fixture(check_compact_window); }

static void clear_resize_model(ResizeRun *run)
{
    if (run->pane_model)
        g_signal_handlers_disconnect_by_data(run->pane_model, &run->pane_model_changes);
    g_clear_object(&run->pane_row);
    g_clear_object(&run->pane_model);
}

static void start_resize_case(ResizeRun *run)
{
    clear_resize_model(run);
    const ResizeCase *sample = &resize_cases[run->sample];
    resize_listing(run->application, sample->mixed, sample->album);
    g_action_group_change_action_state(G_ACTION_GROUP(run->application), "queue",
        g_variant_new_boolean(sample->queue));
    assert_queue_open(run->application, run->window, sample->queue);
    GtkSelectionModel *model = gtk_list_view_get_model(GTK_LIST_VIEW(
        find_named(GTK_WIDGET(run->window), "browser-list")));
    if (!model) model = gtk_grid_view_get_model(GTK_GRID_VIEW(
        find_named(GTK_WIDGET(run->window), "browser-grid")));
    if (model) {
        run->pane_model = g_object_ref(G_LIST_MODEL(model));
        run->pane_row = g_list_model_get_item(run->pane_model, 0);
        run->pane_model_changes = 0;
        g_signal_connect(run->pane_model, "items-changed", G_CALLBACK(model_changed), &run->pane_model_changes);
    }
    run->queue_revision = geezer_application_test_queue_revision(run->application);
    run->size_requested = FALSE;
    run->frames = run->stable_frames = 0;
    run->album_focus_phase = FOCUS_SEARCH;
    run->last_width = run->last_height = run->last_content_width = 0;
    run->last_navigation_width = run->last_queue_width = run->last_centre_width = 0;
}

static void finish_resize_run(ResizeRun *run)
{
    clear_resize_model(run);
    if (run->tick && run->window) {
        gtk_widget_remove_tick_callback(GTK_WIDGET(run->window), run->tick);
        run->tick = 0;
    }
    if (run->clock) g_signal_handlers_disconnect_by_data(run->clock, run);
    if (run->window) {
        geezer_application_test_display_listing(run->application, NULL, NULL);
        gtk_window_close(run->window);
        run->window = NULL;
    }
    g_application_release(G_APPLICATION(run->application));
    g_application_quit(G_APPLICATION(run->application));
    run->source = 0;
}

static gboolean drive_resize(gpointer data)
{
    ResizeRun *run = data;
    if (g_get_monotonic_time() >= run->deadline) {
        g_test_message("Resize fixture exceeded 20 seconds (step %u, sample %u, painted frames %u, width %d)",
            run->step, run->sample, run->frames, run->last_width);
        g_test_fail();
        finish_resize_run(run);
        return G_SOURCE_REMOVE;
    }
    if (run->step == 0) {
        run->window = gtk_application_get_active_window(GTK_APPLICATION(run->application));
        if (!run->window) return G_SOURCE_CONTINUE;
        AdwDialog *dialog = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(run->window));
        if (!dialog) return G_SOURCE_CONTINUE;
        adw_dialog_force_close(dialog);
        ++run->step;
        return G_SOURCE_CONTINUE;
    }
    if (run->step == 1) {
        if (adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(run->window)))
            return G_SOURCE_CONTINUE;
        GeezerController *controller = geezer_application_test_controller(run->application);
        assert_lyrics_available(run->application, run->window, FALSE);
        connect_playback_account(controller);
        geezer_controller_set_show_lyrics(controller, TRUE);
        GtkWidget *header = find_named(GTK_WIDGET(run->window), "window-header");
        g_assert_true(ADW_IS_HEADER_BAR(header));
        /* A test-local layout exercises all controls without overriding the
         * user's decoration preference in production. */
        adw_header_bar_set_decoration_layout(ADW_HEADER_BAR(header), ":minimize,maximize,close");
        AdwWindowTitle *title = ADW_WINDOW_TITLE(find_widget(header, ADW_TYPE_WINDOW_TITLE));
        adw_window_title_set_title(title, "A long account and collection title that must not displace window controls");
        adw_window_title_set_subtitle(title, "Additional catalogue information with a deliberately long subtitle");
        gtk_window_unmaximize(run->window);
        gtk_window_unfullscreen(run->window);

        GtkWidget *back = find_named(header, "navigation-back");
        g_assert_true(GTK_IS_BUTTON(back));
        gint old_width, old_height, minimum, enlarged;
        gtk_widget_get_size_request(back, &old_width, &old_height);
        gtk_widget_measure(GTK_WIDGET(run->window), GTK_ORIENTATION_HORIZONTAL, -1, &minimum, NULL, NULL, NULL);
        gint requested = MAX(900, minimum + 128);
        gtk_widget_set_size_request(back, requested, old_height);
        gtk_widget_measure(GTK_WIDGET(run->window), GTK_ORIENTATION_HORIZONTAL, -1, &enlarged, NULL, NULL, NULL);
        /* The former whole-window breakpoint discarded this chrome minimum.
         * Restore it before any frame so small desktops need not allocate a
         * deliberately oversized window merely to exercise propagation. */
        gtk_widget_set_size_request(back, old_width, old_height);
        g_assert_cmpint(enlarged, >=, requested);

        run->clock = g_object_ref(gtk_widget_get_frame_clock(GTK_WIDGET(run->window)));
        g_assert_nonnull(run->clock);
        g_signal_connect(run->clock, "after-paint", G_CALLBACK(resize_after_paint), run);
        run->tick = gtk_widget_add_tick_callback(GTK_WIDGET(run->window), resize_tick, run, NULL);
        start_resize_case(run);
        ++run->step;
        return G_SOURCE_CONTINUE;
    }
    if (!run->size_requested) {
        /* Paint the fixture's Queue action before synthesizing a window resize.
         * Otherwise the breakpoint can snapshot a just-opened overlay before
         * its dimming layer has received even its first allocation. */
        if (!run->frames) return G_SOURCE_CONTINUE;
        guint requested = resize_cases[run->sample].width;
        gint width = requested == 680 ? 680 : (gint)(adw_length_unit_to_px(ADW_LENGTH_UNIT_SP,
            requested, gtk_widget_get_settings(GTK_WIDGET(run->window))) + 0.5);
        gint minimum;
        gtk_widget_measure(GTK_WIDGET(run->window), GTK_ORIENTATION_HORIZONTAL, -1, &minimum, NULL, NULL, NULL);
        run->previous_width = gtk_widget_get_width(GTK_WIDGET(run->window));
        run->desired_width = MAX(width, minimum);
        gtk_window_set_default_size(run->window, width, 640);
        run->sample_started = g_get_monotonic_time();
        run->size_requested = TRUE;
        run->frames = run->stable_frames = 0;
        return G_SOURCE_CONTINUE;
    }
    if (run->frames < 4 || run->stable_frames < 3) return G_SOURCE_CONTINUE;
    /* Wait for an actual size change when the request differs substantially;
     * this avoids accepting several old frames before a WM configure arrives.
     * Small decoration differences and legitimate minimum clamping are fine. */
    gboolean awaiting_size =
        (run->desired_width < run->previous_width - 64 && run->last_width >= run->previous_width - 16) ||
        (run->desired_width > run->previous_width + 64 && run->last_width <= run->previous_width + 16);
    /* A small display, large text setting or tiling policy can constrain the
     * request. Advance after valid, stable paints instead of treating that
     * constraint as clipping; incomplete coverage is an explicit skip below. */
    if (awaiting_size && g_get_monotonic_time() - run->sample_started < 750 * 1000)
        return G_SOURCE_CONTINUE;
    if (awaiting_size)
        g_test_message("Resize sample %u: compositor constrained the requested size", run->sample + 1);
    AdwOverlaySplitView *settling_split = ADW_OVERLAY_SPLIT_VIEW(find_widget(
        GTK_WIDGET(run->window), ADW_TYPE_OVERLAY_SPLIT_VIEW));
    if (!adw_overlay_split_view_get_show_sidebar(settling_split) &&
        !adw_overlay_split_view_get_collapsed(settling_split) &&
        gtk_widget_get_width(adw_overlay_split_view_get_content(settling_split)) + 1 <
            gtk_widget_get_width(find_named(GTK_WIDGET(run->window), "pane-layout")))
        return G_SOURCE_CONTINUE; /* Finish the docked Queue's closing allocation. */
    if (!run->pane_setup_done) {
        run->queue_container = find_named(GTK_WIDGET(run->window), "queue-container");
        run->queue_pane = find_named(GTK_WIDGET(run->window), "queue-pane");
        for (guint i = 0; i < 2; ++i)
            run->pane_controls_covered[i] = exercise_pane_control(run->application, run->window, i);
        geezer_application_test_pane_preferences(run->application,
            &run->pane_preferences[0], &run->pane_preferences[1]);
        run->pane_setup_done = TRUE;
        run->frames = run->stable_frames = 0;
        return G_SOURCE_CONTINUE;
    }
    if (!run->pane_cancel_constrained_covered) {
        GeezerPaneSizing sizing = current_pane_sizing(run->application, run->window);
        GtkWidget *handles[] = {find_named(GTK_WIDGET(run->window), "navigation-resize-handle"),
            find_named(GTK_WIDGET(run->window), "queue-resize-handle")};
        gdouble current[] = {sizing.navigation_width, sizing.queue_width};
        for (guint i = 0; i < G_N_ELEMENTS(handles); ++i) {
            if (gtk_widget_get_mapped(handles[i]) && gtk_widget_is_sensitive(handles[i]) &&
                run->pane_preferences[i] > current[i] + 1) {
                assert_pane_drag_cancel(run->application, run->window, i);
                assert_pane_preferences(run->application, run->pane_preferences);
                run->pane_cancel_constrained_covered = TRUE;
                run->frames = run->stable_frames = 0;
                return G_SOURCE_CONTINUE;
            }
        }
    }
    if (resize_cases[run->sample].album && !sample_album_play_geometry(run))
        return G_SOURCE_CONTINUE;
    GtkWidget *bin = find_named(GTK_WIDGET(run->window), "content-breakpoints");
    AdwOverlaySplitView *split = ADW_OVERLAY_SPLIT_VIEW(find_widget(bin, ADW_TYPE_OVERLAY_SPLIT_VIEW));
    gboolean collapsed = adw_overlay_split_view_get_collapsed(split);
    gdouble sp = adw_length_unit_from_px(ADW_LENGTH_UNIT_SP, gtk_widget_get_width(bin),
        gtk_widget_get_settings(bin));
    if (sp < 1079) g_assert_true(collapsed);
    if (sp > 1081) g_assert_false(collapsed);
    GtkWidget *library_menu = find_named(GTK_WIDGET(run->window), "library-menu");
    GtkWidget *sidebar = find_css_class(GTK_WIDGET(run->window), "navigation-sidebar");
    g_assert_nonnull(library_menu);
    g_assert_nonnull(sidebar);
    g_assert_true(gtk_widget_is_ancestor(library_menu, bin));
    g_assert_false(gtk_widget_is_ancestor(library_menu, find_named(GTK_WIDGET(run->window), "window-header")));
    if (sp < 819) {
        g_assert_true(gtk_widget_is_visible(library_menu));
        g_assert_false(gtk_widget_is_visible(sidebar));
        assert_painted_inside(library_menu, GTK_WIDGET(run->window));
        run->navigation_covered[0] = TRUE;
    } else if (sp > 821) {
        g_assert_false(gtk_widget_is_visible(library_menu));
        g_assert_true(gtk_widget_is_visible(sidebar));
        run->navigation_covered[1] = TRUE;
    }
    gboolean queue = resize_cases[run->sample].queue;
    assert_pane_geometry(run);
    if (resize_cases[run->sample].album) assert_album_geometry(run);
    else if (!resize_cases[run->sample].mixed) {
        GtkWidget *grid = find_named(bin, "browser-grid");
        GtkWidget *card = find_css_class(grid, "cover-card");
        GtkWidget *cover = gtk_button_get_child(GTK_BUTTON(find_named(card, "card-open-button")));
        g_assert_cmpint(gtk_widget_get_width(cover), ==, 128);
        g_assert_cmpint(gtk_widget_get_height(cover), ==, 128);
        assert_painted_inside(find_named(card, "card-play-button"), cover);
        assert_painted_inside(find_named(card, "card-menu"), cover);
    }
    if (sp < 1079 || sp > 1081) run->covered[queue][collapsed] = TRUE;
    assert_queue_open(run->application, run->window, queue);
    g_test_message("Resize sample %u: actual window %dx%d, content %.1f sp, queue %s, %s (%u painted frames)",
        run->sample + 1, run->last_width, run->last_height, sp, queue ? "shown" : "hidden",
        collapsed ? "collapsed" : "expanded", run->frames);
    if (++run->sample < G_N_ELEMENTS(resize_cases)) {
        GtkWidget *navigation_handle = find_named(GTK_WIDGET(run->window), "navigation-resize-handle");
        if (resize_cases[run->sample].width == 680 && gtk_widget_is_visible(navigation_handle) &&
            gtk_widget_is_sensitive(navigation_handle)) {
            /* An open Queue overlay traps focus; its background handle is
             * visible but must not be focusable until the overlay closes. */
            g_assert_cmpint(gtk_widget_grab_focus(navigation_handle), ==, !(queue && collapsed));
        }
        start_resize_case(run);
        return G_SOURCE_CONTINUE;
    }
    gboolean complete = run->navigation_covered[0] && run->navigation_covered[1] &&
        run->album_covered[0] && run->album_covered[1] && run->pane_controls_covered[0] &&
        run->pane_controls_covered[1] && run->pane_restore_covered &&
        run->pane_cancel_constrained_covered && !run->pane_geometry_constrained;
    for (guint visible = 0; visible < 2; ++visible)
        for (guint narrow = 0; narrow < 2; ++narrow)
            complete = complete && run->covered[visible][narrow];
    if (!complete)
        g_test_skip("Painted assertions passed, but this display/compositor did not provide full pane adjustment/restoration and cancellation, measured-minimum and 680sp album/820sp navigation/1080sp Queue coverage; use a larger floating window for complete resize coverage");
    ++run->step;
    finish_resize_run(run);
    return G_SOURCE_REMOVE;
}

static void resize_activated(GApplication *application, ResizeRun *run)
{
    (void)application;
    if (!run->source) run->source = g_timeout_add(10, drive_resize, run);
}

static void resize_shutdown(GApplication *application, ResizeRun *run)
{ (void)application; run->shutdown = TRUE; }

static void test_window_resize(void)
{
    if (!require_gui_display()) return;
    GeezerApplication *application = new_window_fixture();
    ResizeRun run = {.application=application, .deadline=g_get_monotonic_time() + 20 * G_USEC_PER_SEC};
    g_application_hold(G_APPLICATION(application));
    g_signal_connect_after(application, "activate", G_CALLBACK(resize_activated), &run);
    g_signal_connect_after(application, "shutdown", G_CALLBACK(resize_shutdown), &run);
    char *arguments[] = {"geezer-resize-test", NULL};
    int status = g_application_run(G_APPLICATION(application), 1, arguments);
    if (run.source) g_source_remove(run.source);
    if (run.clock) g_signal_handlers_disconnect_by_data(run.clock, &run);
    g_clear_object(&run.clock);
    g_assert_cmpint(status, ==, 0);
    g_assert_false(geezer_application_failed(application));
    g_assert_true(run.shutdown);
    g_assert_cmpuint(run.sample, ==, G_N_ELEMENTS(resize_cases));
    g_assert_cmpuint(run.step, ==, 3);
    g_object_unref(application);
}


int main(int argc, char **argv)
{
    GError *error = NULL;
    g_test_init(&argc, &argv, NULL);
    /* Isolate all roots before GTK/GIO starts any workers. Only the trapped
     * playback launches share a home, owned and removed by the parent. */
    if (g_test_subprocess()) {
        test_home = g_strdup(g_getenv("GEEZER_GUI_SESSION_FIXTURE"));
        g_assert_nonnull(test_home);
    } else {
        test_home = g_dir_make_tmp("geezer-gui-XXXXXX", &error);
        g_assert_no_error(error);
        g_autofree gchar *fixture = g_build_filename(test_home, "playback-session", NULL);
        g_setenv("GEEZER_GUI_SESSION_FIXTURE", fixture, TRUE);
    }
    g_setenv("HOME", test_home, TRUE);
    g_setenv("GIO_USE_NETWORK_MONITOR", "base", TRUE);
    g_autofree gchar *config_home = g_build_filename(test_home, "config", NULL);
    g_assert_true(g_setenv("XDG_CONFIG_HOME", config_home, TRUE));
    g_autofree gchar *state = g_build_filename(test_home, "state", NULL);
    g_setenv("XDG_STATE_HOME", state, TRUE);
    if (!g_test_subprocess()) {
        GeezerConfig config;
        geezer_config_init(&config);
        g_assert_true(geezer_config_save(&config, &error));
        g_assert_no_error(error);
        geezer_config_clear(&config);
    }
    g_assert_cmpint(curl_global_init(CURL_GLOBAL_DEFAULT), ==, CURLE_OK);
    g_test_add_func("/gui/resources", test_resources);
    g_test_add_func("/gui/pane-sizing", test_pane_sizing);
    g_test_add_func("/gui/mpris-artwork-session", test_mpris_artwork_session);
    g_test_add_func("/gui/widget-artwork", test_widget_artwork);
    g_test_add_func("/gui/catalogue-row-ownership", test_catalogue_row_ownership);
    g_test_add_data_func("/gui/playlist-fixed-order", "/playlist/500", test_fixed_track_order);
    g_test_add_data_func("/gui/favourites-fixed-order", "/loved", test_fixed_track_order);
    g_test_add_data_func("/gui/flow-fixed-order", "/flow/Chill-2", test_fixed_track_order);
    g_test_add_data_func("/gui/radio-fixed-order", "/artist/7/radio", test_fixed_track_order);
    g_test_add_func("/gui/overview-row-release", test_overview_row_release);
    g_test_add_func("/gui/album-row-credit-ownership", test_album_row_credit_ownership);
    g_test_add_func("/gui/catalogue-notification-consistency", test_catalogue_notification_consistency);
    g_test_add_func("/gui/album-disk-sections", test_album_disk_sections);
    g_test_add_func("/gui/album-row-availability", test_album_row_availability);
    g_test_add_func("/gui/album-row-availability/hover", test_album_row_availability_hover);
    g_test_add_func("/gui/metadata-caption", test_metadata_caption);
    g_test_add_func("/gui/caption-link-tooltip", test_caption_link_tooltip);
    g_test_add_func("/gui/artist-credit-caption", test_artist_credit_caption);
    g_test_add_func("/gui/playlist-album-link", test_playlist_album_link);
    g_test_add_func("/gui/home/flow", test_home_flow);
    g_test_add_func("/gui/home/albums", test_home_albums);
    g_test_add_func("/gui/track-credits", test_credits);
    g_test_add_func("/gui/local-find/scope", test_local_find_scope);
    g_test_add_func("/gui/local-find/grids", test_local_find_grids);
    g_test_add_data_func("/gui/local-find/sidebar-keyboard", GUINT_TO_POINTER(FIND_SIDEBAR), test_find_keyboard);
    g_test_add_data_func("/gui/local-find/home-album-keyboard", GUINT_TO_POINTER(FIND_HOME_ALBUM), test_find_keyboard);
    g_test_add_data_func("/gui/local-find/search-artist-keyboard", GUINT_TO_POINTER(FIND_SEARCH_ARTIST), test_find_keyboard);
    g_test_add_data_func("/gui/local-find/pending-global-focus", GUINT_TO_POINTER(FIND_KEEP_GLOBAL), test_find_keyboard);
    g_test_add_func("/gui/local-find/artist-overview", test_local_find_artist);
    g_test_add_func("/gui/local-find/discography", test_discography_find);
    g_test_add_func("/gui/local-find/last-release", test_find_last_release);
    g_test_add_func("/gui/local-find/automatic-releases", test_find_more_releases);
    g_test_add_func("/gui/local-find/release-lifetime", test_find_release_lifetime);
    g_test_add_func("/gui/local-find/home", test_local_find_home);
    g_test_add_func("/gui/local-find/search-all", test_local_find_search_all);
    g_test_add_func("/gui/local-find/playlist-intersection", test_local_find_playlist_intersection);
    g_test_add_func("/gui/local-find/playlist-snapshot", test_find_playlist_snapshot);
    g_test_add_func("/gui/local-find/saved-buffer", test_find_saved_buffer);
    g_test_add_func("/gui/local-find/paged-catalogue", test_find_catalogue);
    g_test_add_func("/gui/local-find/long-sort", test_find_long_sort);
    g_test_add_func("/gui/local-find/directories", test_find_directories);
    g_test_add_func("/gui/local-find/saved-retry", test_find_saved_retry);
    g_test_add_func("/gui/local-find/buffer-selection", test_find_buffer_selection);
    g_test_add_func("/gui/local-find/pending-page", test_find_pending_page);
    g_test_add_func("/gui/local-find/album", test_local_find_album);
    g_test_add_func("/gui/local-find/album-snapshot", test_find_album_snapshot);
    g_test_add_func("/gui/local-find/top-snapshot", test_find_top_snapshot);
    g_test_add_func("/gui/local-find/selection", test_local_find_selection);
    g_test_add_func("/gui/local-find/sorted-grid-selection", test_local_find_sorted_grid_selection);
    g_test_add_func("/gui/scroll/departure", test_scroll_departure);
    g_test_add_func("/gui/scroll/pages", test_scroll_pages);
    g_test_add_func("/gui/scroll/append-menus", test_append_menus);
    g_test_add_func("/gui/scroll/short", test_scroll_short);
    g_test_add_func("/gui/scroll/edited", test_scroll_edited);
    g_test_add_func("/gui/local-find/continuation", test_local_find_continuation);
    g_test_add_func("/gui/local-find/favourites", test_find_favourites);
    g_test_add_func("/gui/local-find/long-playlist", test_find_long_playlist);
    g_test_add_func("/gui/local-find/playlist-refresh-at-limit", test_playlist_refresh_at_limit);
    g_test_add_func("/gui/local-find/track-retry", test_find_track_retry);
    g_test_add_func("/gui/local-find/reveal", test_local_find_reveal);
    g_test_add_func("/gui/search/links", test_search_links);
    g_test_add_func("/gui/search/suggestion-actions", test_suggestion_actions);
    g_test_add_func("/gui/search/suggestion-play", test_suggestion_play);
    g_test_add_func("/gui/playlist-edit/track-menus", test_playlist_track_menus);
    g_test_add_func("/gui/slider/repeat", test_slider_repeat);
    g_test_add_func("/gui/slider/next", test_slider_next);
    g_test_add_func("/gui/lyrics/lrclib", test_lyrics);
    g_test_add_func("/gui/lyrics/late-duration", test_lyrics_late_duration);
    g_test_add_func("/gui/lyrics/follow", test_lyrics_follow);
    g_test_add_func("/gui/lyrics/privacy", test_lyrics_privacy);

    g_test_add_func("/gui/queue/find", test_queue_find);
    g_test_add_func("/gui/queue/find-keyboard", test_queue_find_keyboard);
    g_test_add_func("/gui/queue/menu-promotion", test_queue_menu_promotion);
    g_test_add_func("/gui/playlist-edit/browse-add", test_browse_playlist_add);
    g_test_add_func("/gui/playlist-edit/queue-add", test_queue_playlist_add);
    g_test_add_func("/gui/playlist-edit/submenu-cancel", test_submenu_cancel);
    g_test_add_func("/gui/playlist-edit/submenu-disconnect", test_submenu_disconnect);
    g_test_add_func("/gui/playlist-edit/submenu-detach", test_submenu_detach);
    g_test_add_func("/gui/playlist-edit/submenu-rebind", test_submenu_rebind);
    g_test_add_func("/gui/playlist-edit/remove", test_playlist_remove);
    g_test_add_func("/gui/playlist-edit/remove-closed", test_remove_closed);
    g_test_add_func("/gui/playlist-edit/submenu-read-error", test_submenu_read_error);
    g_test_add_func("/gui/playlist-edit/shared-refresh", test_shared_playlist_refresh);
    g_test_add_func("/gui/playlist-manage/unverified", test_manage_unverified);
    g_test_add_func("/gui/playlist-manage/foreign-membership", test_manage_foreign);
    g_test_add_func("/gui/playlist-manage/foreign-incomplete-refresh", test_foreign_incomplete_refresh);
    g_test_add_func("/gui/playlist-manage/delete-stale", test_manage_delete_stale);
    g_test_add_func("/gui/playlist-manage/delete", test_manage_delete);
    g_test_add_func("/gui/playlist-manage/delete-after-navigation", test_manage_delete_away);
    g_test_add_func("/gui/playlist-manage/delete-reopened", test_delete_reopen);
    g_test_add_func("/gui/playlist-manage/delete-closed", test_delete_closed);
    g_test_add_func("/gui/playlist-manage/card-delete", test_playlist_card_delete);
    g_test_add_func("/gui/playlist-manage/card-open", test_playlist_card_open);
    g_test_add_func("/gui/playlist-manage/card-guards", test_playlist_card_guards);
    g_test_add_func("/gui/playlist-manage/card-unfollow", test_playlist_card_unfollow);
    g_test_add_func("/gui/playlist-manage/search-card-follow", test_search_playlist_follow);
    g_test_add_func("/gui/playlist-library/filters", test_playlist_filters);
    g_test_add_func("/gui/playlist-library/sort-history", test_playlist_sort_history);
    g_test_add_func("/gui/saved-library/artists", test_saved_artist_sort);
    g_test_add_func("/gui/saved-library/albums", test_saved_album_sort);
    g_test_add_func("/gui/playlist-create/personal-empty", test_create_personal);
    g_test_add_func("/gui/playlist-create/track-empty", test_create_from_track);
    g_test_add_func("/gui/playlist-create/relogin", test_create_relogin);
    g_test_add_func("/gui/playlist-create/queue", test_create_queue);
    g_test_add_func("/gui/playlist-create/queue-relogin", test_create_queue_relogin);
    g_test_add_func("/gui/player-title/link", test_link_title);
    g_test_add_func("/gui/player-title/copy-link", test_copy_link);
    g_test_add_func("/gui/player-title/album", test_album_title);
    g_test_add_func("/gui/player-title/playlist", test_playlist_title);
        g_test_add_func("/gui/player-title/favourites", test_favourites_title);
    g_test_add_func("/gui/player-title/superseded", test_superseded_title);
    g_test_add_func("/gui/player-title/playlist-prefix", test_title_prefix);
    g_test_add_func("/gui/player-title/playlist-prefetched", test_title_prefetched);
    g_test_add_func("/gui/player-title/playlist-failed-continuation", test_title_failed_page);
    g_test_add_func("/gui/preferences", test_preferences);
    g_test_add_func("/gui/subprocess/preferences", test_preferences);
    g_test_add_func("/gui/multi-account", test_multi_account);
    g_test_add_func("/gui/failed-history-switch", test_failed_history_switch);
    g_test_add_func("/gui/account-switch-sync", test_account_switch_sync);
    g_test_add_func("/gui/account-config-sync", test_account_config_sync);
    g_test_add_func("/gui/offline-accounts", test_offline_accounts);
    g_test_add_data_func("/gui/account-removal/active", "42", test_account_removal_rollback);
    g_test_add_data_func("/gui/account-removal/inactive", "43", test_account_removal_rollback);
    g_test_add_data_func("/gui/account-removal/quit-failure", GINT_TO_POINTER(REMOVE_FAIL), test_quit_during_removal);
    g_test_add_data_func("/gui/account-removal/quit-success", GINT_TO_POINTER(REMOVE_OK), test_quit_during_removal);
    g_test_add_data_func("/gui/account-removal/quit-conflict", GINT_TO_POINTER(REMOVE_CONFLICT), test_quit_during_removal);
    g_test_add_data_func("/gui/account-removal/quit-absent-failure", GINT_TO_POINTER(REMOVE_ABSENT_FAIL), test_quit_during_removal);
    g_test_add_data_func("/gui/account-removal/quit-absent-conflict", GINT_TO_POINTER(REMOVE_ABSENT_CONFLICT), test_quit_during_removal);
    g_test_add_func("/gui/preferences/reopen-pending", test_pending_preference);
    g_test_add_func("/gui/preferences/background-stop", test_background_preferences);
    g_test_add_func("/gui/background-notice", test_background_notice);
    g_test_add_func("/gui/preferences/accent-color", test_accent_color);
    g_test_add_func("/gui/preferences/queue-continuation", test_queue_continuation);
    g_test_add_func("/gui/preferences/normalise-volume", test_normalise_volume);
    g_test_add_func("/gui/preferences/equaliser/persistence", test_equaliser);
    g_test_add_func("/gui/preferences/equaliser/named-presets", test_named_equaliser);
    g_test_add_func("/gui/preferences/equaliser/unavailable", test_equaliser_unavailable);
    g_test_add_func("/gui/preferences/equaliser/scroll-input", test_equaliser_scroll);
    g_test_add_func("/gui/artist-release-groups", test_artist_release_groups);
    g_test_add_func("/gui/artist-server-order", test_artist_server_order);
    g_test_add_func("/gui/artist-scroll-pages", test_artist_scroll_pages);
    g_test_add_func("/gui/local-find/featured-auto", test_featured_auto);
    g_test_add_func("/gui/local-find/featured-priority", test_featured_priority);
    g_test_add_func("/gui/local-find/similar-auto", test_similar_auto);
    g_test_add_func("/gui/local-find/similar-departure", test_similar_departure);
    g_test_add_func("/gui/artist-featured/find-paging", test_artist_featured_find_paging);
    g_test_add_func("/gui/artist-featured/sort-empty-back", test_artist_featured_sort_empty_back);
    g_test_add_func("/gui/artist-featured/collapse-back", test_featured_collapse_back);
    g_test_add_func("/gui/artist-panes/card-lifetime", test_artist_card_lifetime);
    g_test_add_func("/gui/artist-panes/similar-scroll", test_similar_scroll);
    g_test_add_func("/gui/artist-panes/switches", test_artist_pane_switches);
    g_test_add_func("/gui/artist-panes/back-late-rows", test_artist_pane_back);
    g_test_add_func("/gui/player-backdrop", test_player_backdrop);
    g_test_add_func("/gui/detail-backdrop", test_detail_backdrop);
    g_test_add_func("/gui/catalogue-artwork-viewport", test_catalogue_artwork_viewport);
    g_test_add_func("/gui/release-artwork-viewport", test_release_artwork_viewport);
    g_test_add_data_func("/gui/window-quit/open", GINT_TO_POINTER(FALSE), test_window_quit);
    g_test_add_data_func("/gui/window-quit/account", GINT_TO_POINTER(TRUE), test_window_quit);
    g_test_add_data_func("/gui/window-read-failure/untouched", GINT_TO_POINTER(FALSE), test_window_read_failure);
    g_test_add_data_func("/gui/window-read-failure/edit", GINT_TO_POINTER(TRUE), test_window_read_failure);
    g_test_add_data_func("/gui/startup-link", NULL, test_startup_link);
    g_test_add_data_func("/gui/startup-artist-link", GINT_TO_POINTER(TRUE), test_startup_link);
    g_test_add_func("/gui/playback-session", test_playback_session);
    for (guint i = 0; i < G_N_ELEMENTS(session_launches); ++i)
        g_test_add_data_func(session_launches[i], GUINT_TO_POINTER(i), run_session_launch);
    g_test_add_func("/gui/about", test_about);
    g_test_add_func("/gui/window-lifecycle", test_window_lifecycle);
    g_test_add_data_func("/gui/window-queue-restore/normal", GINT_TO_POINTER(96), test_animated_queue_restore);
    g_test_add_data_func("/gui/window-queue-restore/large-text", GINT_TO_POINTER(120), test_animated_queue_restore);
    g_test_add_func("/gui/window-resize", test_window_resize);
    g_test_add_func("/gui/window-compact", test_compact_window);
    int result = g_test_run();
    if (!g_test_subprocess()) remove_tree(test_home);
    g_free(test_home);
    return result;
}
