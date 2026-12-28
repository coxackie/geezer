#ifndef GEEZER_APPLICATION_H
#define GEEZER_APPLICATION_H

#include <adwaita.h>

#define GEEZER_TYPE_APPLICATION (geezer_application_get_type())
G_DECLARE_FINAL_TYPE(GeezerApplication, geezer_application, GEEZER, APPLICATION, AdwApplication)

GeezerApplication *geezer_application_new(gboolean silent);
gboolean geezer_application_failed(GeezerApplication *application);

/* Main-context services shared with the account controls. */
gboolean geezer_application_connecting(GeezerApplication *self);
void geezer_application_refresh_spinner(GeezerApplication *self);
void geezer_application_notice(GeezerApplication *self, const gchar *message);
/* Bind a GtkPicture or AdwAvatar; a missing URI clears even a manually set image. */
void geezer_application_bind_image(GeezerApplication *self, GtkWidget *image, const gchar *uri);
void geezer_cancel_widget_images(GtkWidget *widget);

#ifdef GEEZER_TESTING
#include "model.h"
#include "catalogue.h"
#include "navigation.h"
#include "controller.h"
#include "artwork.h"
/* Borrowed; a window fixture may install a fake transport before connecting. */
GeezerController *geezer_application_test_controller(GeezerApplication *application);
GSource *geezer_application_test_find_source(GeezerApplication *application);
/* View-only fixtures intercept catalogue actions before any service work.
 * These symbols and fields are absent from the production application. */
typedef gboolean (*GeezerTestActionSink)(GeezerApplication *, const gchar *, GVariant *, gpointer);
void geezer_application_test_set_action_sink(GeezerApplication *application,
    GeezerTestActionSink sink, gpointer data);
void geezer_application_test_display_listing(GeezerApplication *application,
    const GeezerListing *listing, const gchar *path);
void geezer_application_test_append_listing(GeezerApplication *application,
    const GeezerListing *listing, const gchar *path);
/* Headless fixture for the production owned-row projection. Generation has
 * the controller's replacement-only semantics; the model is borrowed. */
GListModel *geezer_application_test_project_listing(GeezerApplication *application,
    const GeezerListing *listing, const gchar *path, GeezerCatalogueSort sort, guint64 generation);
/* Owned (revision, listing path, item path, provider index, occurrence, title). */
GVariant *geezer_application_test_row_snapshot(GObject *row);
/* Owned artist name/path pairs, independent of the provider entry lifetime. */
GVariant *geezer_application_test_row_artists(GObject *row);
/* Original album track number, including a stable provider-order fallback;
 * zero outside album track presentation. */
guint geezer_application_test_row_track_number(GObject *row);
/* Session intent, independent of temporary allocation or compact state. */
void geezer_application_test_pane_preferences(GeezerApplication *application,
    gdouble *navigation_sp, gdouble *queue_sp);
void geezer_application_test_refresh_releases(GeezerApplication *application,
    const GeezerListing *listing);
guint64 geezer_application_test_queue_revision(GeezerApplication *application);
void geezer_application_test_navigate(GeezerApplication *application, const gchar *path);
GeezerPageState *geezer_application_test_page_state(GeezerApplication *application);
void geezer_application_test_reset_navigation(GeezerApplication *application);
gboolean geezer_application_test_suggestion_pending(GeezerApplication *application);
void geezer_application_test_display_suggestions(GeezerApplication *application,
    const GeezerListing *listing, const gchar *query, GeezerSearchFilter filter,
    const gchar *error);
void geezer_application_test_fail_navigation(GeezerApplication *application);
/* A view-only state for one identity; NULL clears it. No account or service
 * state is changed. Actions still pass normal guards before the test sink. */
void geezer_application_test_favourite_state(GeezerApplication *application,
    const gchar *path, GeezerFavouriteState state, gboolean pending,
    gboolean refreshing, const gchar *error);
void geezer_application_test_favourites_refreshed(GeezerApplication *application);
/* Reuse the real profile presentation without authenticating an account. */
void geezer_application_test_profile(GeezerApplication *application,
    const gchar *name, const gchar *art_uri);
/* View-only queue completion uses the production selection-completion guard. */
guint64 geezer_application_test_selection_batch(GeezerApplication *application);
void geezer_application_test_selection_batch_finished(GeezerApplication *application,
    guint64 request_id, gboolean success);
/* Install a fixture loader without a window, account or playback worker. */
void geezer_application_test_set_artwork(GeezerApplication *application, GeezerArtwork *artwork);
void geezer_application_test_mpris_artwork(GeezerApplication *application,
    GeezerArtwork *artwork, const gchar *source_uri, guint64 serial);
const gchar *geezer_application_test_mpris_artwork_state(GeezerApplication *application,
    gboolean *pending);
#endif

#endif
