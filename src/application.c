/* SPDX-License-Identifier: GPL-3.0-only */

#include "application.h"
#include "artwork.h"
#include "caption.h"
#include "catalogue.h"
#include "config.h"
#include "controller.h"
#include "identity.h"
#include "lyrics_ui.h"
#include "mpris.h"
#include "navigation.h"
#include "pane_handle.h"
#include "pane_sizing.h"
#include "preferences.h"
#include "service.h"
#include <math.h>
#include <string.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif

/* This module translates controller state into GTK widgets and actions on
 * the main context. It does not fetch catalogue data or own audio threads.
 * The controller and artwork service outlive an optional window, so closing
 * that window releases its presentation while background playback continues.
 *
 * GeezerRow owns the small metadata copy needed by a visible list. Widgets
 * borrow application pointers; list models and asynchronous requests have
 * explicit ownership below. A provider page may be replaced while its old
 * rows are still bound, which is why rows never borrow entry strings. */
typedef struct {
    GObject parent;
    gchar *path, *title, *subtitle, *album, *detail, *art_uri, *section;
    gchar *play_path, *artist_path, *album_path, *listing_path;
    GeezerEntityKind kind;
    guint position, occurrence, track_number, disk_number;
    guint64 listing_revision;
    guint64 serial;
    GeezerPlayerState state;
    gboolean current, loading, playlist_followable, unavailable;
    GeezerArtistCredit *artists;
    gsize n_artists;
    gboolean artists_known;
} GeezerRow;
typedef GObjectClass GeezerRowClass;
G_DEFINE_TYPE(GeezerRow, geezer_row, G_TYPE_OBJECT)
static guint row_changed_signal, playback_marker_signal;
static void row_finalize(GObject *object)
{
    GeezerRow *row = (GeezerRow *)object;
    g_free(row->path); g_free(row->title); g_free(row->subtitle);
    g_free(row->album);
    g_free(row->detail); g_free(row->art_uri); g_free(row->section);
    g_free(row->play_path); g_free(row->artist_path); g_free(row->album_path);
    geezer_artist_credits_free(row->artists, row->n_artists);
    if (row->listing_path) g_ref_string_release(row->listing_path);
    G_OBJECT_CLASS(geezer_row_parent_class)->finalize(object);
}
static void geezer_row_class_init(GeezerRowClass *klass)
{
    klass->finalize = row_finalize;
    row_changed_signal = g_signal_new("changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
                                      0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}
static void geezer_row_init(GeezerRow *row) { (void)row; }

enum { LAYOUT_NAV = 1, LAYOUT_QUEUE = 2, LAYOUT_OPEN = 4, LAYOUT_VOLUME = 8, LAYOUT_NOTICE = 16, LAYOUT_ALL = 31 };

typedef struct {
    guint count, drawn; /* Metadata examined and cards built for the current query. */
    GtkBitset *matches; /* Source indices, only during Find. */
} ArtistCards;

typedef struct {
    GeezerCatalogueOrder order;
    GHashTable *counts;
    guint *occurrences, length;
    GByteArray *hits; /* One byte per provider position for the current query. */
} CatalogueIndex;

typedef enum { PLAYLIST_IDLE, PLAYLIST_WRITING, PLAYLIST_SAVING_QUEUE } PlaylistWriteState;

struct _GeezerApplication {
    AdwApplication parent_instance;
    /* Session objects are owned. Widget fields are borrowed from the window
     * tree; the application keeps its own references to list/selection models. */
    GeezerController *controller;
    GeezerSession *pending_session; /* Until authentication identifies the owner. */
    GAsyncQueue *session_saved; /* One completion; shared with the exit worker. */
    GeezerPreferences *preferences;
    gchar *listener, *pending_open;
    guint64 listener_generation;
    gboolean connecting;
    GtkWidget *playlist_popup; /* Only the disclosed track menu receives destinations. */
    guint playlist_close_idle;
    PlaylistWriteState playlist_write_pending;
    gboolean playlist_status_failed;
    guint64 playlist_lookup_revision; /* At most one automatic membership read per search snapshot. */
    GtkWidget *playlist_filters;
    AdwAlertDialog *create_playlist_dialog, *credits_dialog; /* Weak; retired on any account reset. */
    GeezerPlaylistGroup playlist_filter; /* Displayed page, independent of an incoming navigation. */
    gboolean setting_playlist_prefix;
    GeezerArtwork *artwork;
    GeezerMpris *mpris;
    GtkWindow *window;
    AdwToastOverlay *toasts;
    AdwWindowTitle *window_title;
    GtkLabel *heading, *status, *track_title, *track_subtitle, *elapsed, *remaining;
    GtkWidget *track_quality, *play_button, *previous_button, *next_button, *repeat_button;
    GtkWidget *play_all, *enqueue_button, *more_button, *recents_refresh;
    GtkWidget *heading_row, *detail_header, *artist_sections, *home_sections;
    AdwWrapBox *flow_buttons;
    GtkWidget *home_albums;
    GtkWidget *local_find_button, *find_action, *artist_tab_row, *detail_action_row;
    GtkSearchBar *local_find_bar, *queue_find_bar;
    GtkSearchEntry *local_find_entry;
    GtkLabel *local_find_count_label;
    GtkWidget *artist_tracks, *artist_tracks_toggle, *release_groups, *release_retry;
    GtkFlowBox *release_flows[GEEZER_RELEASE_GROUP_COUNT];
    GtkScrolledWindow *artist_scroll;
    GtkStackSwitcher *artist_switcher;
    GtkStack *artist_stack;
    GtkExpander *featured_expander;
    GtkFlowBox *similar_grid, *featured_grid;
    GtkLabel *bio_text;
    GeezerArtistPane artist_pane;
    guint release_browse, similar_browse, featured_browse;
    gsize featured_restore;
    /* Music can show Featured alongside Discography, but never alongside Similar. */
    ArtistCards releases, pane_cards;
    GeezerReleaseOrder rendered_release_order;
    GHashTable *release_images; /* Pictures requested by the last viewport update. */
    GQueue cover_items; /* GtkListItems borrowed between factory bind and unbind. */
    gulong browser_after_paint;
    GtkLabel *release_status;
    GtkLabel *page_notice, *detail_title, *detail_subtitle, *detail_meta;
    GtkPicture *detail_cover;
    GtkWidget *detail_artist, *detail_play, *detail_add, *detail_favourite, *detail_delete;
    GtkMenuButton *detail_menu;
    GMenu *playlist_commands; /* Live section of the current playlist header menu. */
    GtkWidget *player_favourite;
    GtkToggleButton *shuffle_button;
    GtkRange *seek, *volume;
    GtkPicture *cover;
    GtkSearchEntry *search;
    GtkWidget *search_area, *search_filter_bar, *search_sections;
    GtkWidget *suggestions, *suggestion_more;
    GtkLabel *suggestion_status;
    GtkListBox *suggestion_list, *sidebar;
    GtkEventControllerFocus *search_focus;
    GtkToggleButton *search_filters[GEEZER_SEARCH_COUNT];
    GeezerSearchFilter search_filter;
    gboolean changing_search, updating_suggestions;
    GtkStack *content_stack;
    AdwStatusPage *empty;
    GtkSpinner *spinner;
    GListStore *rows;
    GListStore *row_sections;
    GtkFlattenListModel *sectioned_rows;
    GtkFilterListModel *display_rows; /* Filters the current sorted/shelf projection, never the provider listing. */
    GtkBitset *find_hidden; /* Selected provider positions omitted by the current filter. */
    CatalogueIndex find_index; /* Append-only during Find on one listing. */
    guint find_single, find_source;
    guint find_limit, find_matches; /* Separate batch budget; zero limit when inactive. */
    gboolean find_picked, find_stopped, find_started;
    gdouble find_scroll;
    GtkSingleSelection *selection;
    GtkMultiSelection *multi_selection;
    GtkSingleSelection *queue_selection;
    GtkListView *queue_list;
    GtkScrolledWindow *queue_scroll;
    GtkDropDown *sort_dropdown;
    GtkWidget *selection_bar, *select_toggle, *selection_next;
    GtkLabel *sort_scope, *selection_count;
    GtkWidget *library_menu, *sidebar_container;
    GeezerCatalogueSort catalogue_sort, sort_choices[GEEZER_CATALOGUE_SORT_COUNT];
    guint sort_choices_length;
    gboolean selection_mode, changing_selection, changing_sort, selection_allowed;
    guint64 selection_batch;
    GtkListView *browser_list;
    GtkListItemFactory *album_header_factory;
    GtkWidget *album_columns;
    GtkLabel *album_column_title;
    GtkSizeGroup *album_play_size, *album_tail_size;
    gboolean album_narrow;
    GtkGridView *browser_grid;
    AdwOverlaySplitView *queue_split;
    GtkWidget *pane_layout, *browser_content, *queue_container, *queue_pane;
    GtkWidget *navigation_handle, *queue_handle, *queue_toggle;
    GtkStack *side_pages;
    GtkPicture *side_frame;
    GtkWidget *lyrics_pane;
    gboolean lyrics_open;
    GeezerSessionLayout layout; /* User intent in sp, never the constrained allocation. */
    guint layout_fields; /* Edited fields win; only a successful read makes all fields known. */
    gdouble navigation_width_before_drag, queue_width_before_drag;
    gboolean updating_pane_widths;
    GtkStack *queue_stack;
    GtkLabel *queue_count, *queue_source;
    GtkWidget *queue_source_button, *queue_source_box;
    GListStore *queue_rows;
    GeezerRow *current_queue_row;
    gboolean queue_filtered;
    GeezerNavigation *navigation, *navigation_backup;
    GeezerPageState *pending_state, *scroll_state;
    guint suggestion_source, restore_source, restore_attempts;
    gchar *startup_error, *browser_path, *artist_key;
    gchar mpris_track_path[96];
    gchar *mpris_art_source, *mpris_art_uri;
    GCancellable *mpris_art_cancel;
    guint64 mpris_art_generation, mpris_art_serial;
    gboolean mpris_art_retry;
    guint quit_source, background_source;
    gboolean background_notice_live;
    gint64 quit_deadline;
    gboolean quit_pending, quit_hold;
    guint64 queue_revision;
    guint64 queue_selected_serial;
    gdouble queue_scroll_value;
    guint queue_restore_tick, queue_restore_attempts;
    guint64 player_revision, marker_serial, reveal_serial;
    GeezerPlayerState marker_state;
    guint marker_position; /* Provider index, not the displayed sort position. */
        gsize reveal_min_length; /* A requested page must advance before requesting another. */
    gboolean player_metadata_valid;
    guint64 listing_revision;
    guint64 catalogue_generation;
    gboolean catalogue_valid;
    guint browse_prefix; /* Ordinary prefix when more metadata is already available. */
    gboolean top_tracks_expanded;
    guint library_refresh_pending; /* Sections requested by Refresh Library. */
    AdwToast *undo_toast;
    gboolean silent, failed, holding, updating, shutting_down;
#ifdef GEEZER_TESTING
    GeezerTestActionSink test_action_sink;
    gpointer test_action_data;
    const GeezerListing *test_listing;
    gchar *test_favourite_path, *test_favourites_error;
    GeezerFavouriteState test_favourite_state;
    gboolean test_favourite_pending, test_favourites_refreshing;
    guint64 test_next_selection_batch;
    guint64 test_listing_generation;
#endif
};
G_DEFINE_TYPE(GeezerApplication, geezer_application, ADW_TYPE_APPLICATION)

static void create_window(GeezerApplication *self);
static void update_pane_widths(GeezerApplication *self, gint width);
static void rebuild_rows(GeezerApplication *self);
static void refresh_queue(GeezerApplication *self);
static void reveal_queue_item(GeezerApplication *self);
static void refresh_player(GeezerApplication *self);
static void navigate(GeezerApplication *self, const gchar *path);
static void refresh_snapshot(GeezerApplication *self);
static void update_page_controls(GeezerApplication *self);
static void update_more_button(GeezerApplication *self);
static void queue_browser_viewport(GeezerApplication *self);
static GtkSearchEntry *search_entry_new(const gchar *name, const gchar *prompt);
static gboolean local_find_matches(const gchar *query, const gchar *title, const gchar *artist,
                                   const gchar *album, const gchar *extra);
static void local_find_set_query(GeezerApplication *self, guint limit);
static void show_error(GeezerController *controller, const gchar *message, GeezerApplication *self);
static void request_quit(GeezerApplication *self);
static void refresh_discography(GeezerApplication *self, const GeezerListing *listing);
static void show_artist_pane(GeezerApplication *self, gsize target);
static GeezerArtistPane visible_artist_read(GeezerApplication *self);
static void local_find_update(GeezerApplication *self);
static gboolean start_find_pages(gpointer data);
static void local_find_capture(GtkWindow *window, GParamSpec *spec, GeezerApplication *self);

static const GeezerListing *visible_listing(GeezerApplication *self);
static void dismiss_suggestions(GeezerApplication *self);
static void sync_search_controls(GeezerApplication *self, const gchar *query, GeezerSearchFilter filter);
static void save_page_state(GeezerApplication *self);
static void cancel_page_restore(GeezerApplication *self);
static void suggestions_changed(GeezerController *controller, GeezerApplication *self);
static void restore_page_view(GeezerApplication *self, const GeezerPageState *state);
static gboolean dispatched_for_test(GeezerApplication *self, const gchar *name, GVariant *target);
static void rollback_navigation(GeezerApplication *self, gboolean controls);
static void set_selection_mode(GeezerApplication *self, gboolean enabled);
static gsize update_catalogue_controls(GeezerApplication *self, const GeezerListing *listing);
static void render_listing(GeezerApplication *self, const GeezerListing *listing, const gchar *path);
static void selection_changed(GObject *object, GParamSpec *spec, GeezerApplication *self);
static void refresh_queue_actions(GeezerApplication *self);
static void favourites_changed(GeezerController *controller, GeezerApplication *self);
static void refresh_visible_library(GeezerApplication *self);
static void update_album_columns(GeezerApplication *self);
static void local_find_close(GeezerApplication *self);

static const gchar *text_or(const gchar *text, const gchar *fallback)
{ return text && *text ? text : fallback; }

static void set_label(GtkLabel *label, const gchar *text)
{
    if (!g_strcmp0(gtk_label_get_text(label), text_or(text, ""))) return;
    gchar *valid = g_utf8_make_valid(text_or(text, ""), -1);
    if (g_strcmp0(gtk_label_get_text(label), valid)) gtk_label_set_text(label, valid);
    g_free(valid);
}

static GtkWidget *label_new(const gchar *text, const gchar *style)
{
    GtkWidget *label = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
    if (style) gtk_widget_add_css_class(label, style);
    return label;
}

static GtkWidget *icon_button(const gchar *icon, const gchar *label, const gchar *action)
{
    GtkWidget *button = gtk_button_new_from_icon_name(icon);
    gtk_widget_set_tooltip_text(button, label);
    gtk_accessible_update_property(GTK_ACCESSIBLE(button), GTK_ACCESSIBLE_PROPERTY_LABEL, label, -1);
    if (action) gtk_actionable_set_action_name(GTK_ACTIONABLE(button), action);
    return button;
}

static GtkWidget *cover_new(gint size, GtkPicture **picture)
{
    GtkWidget *overlay = gtk_overlay_new();
    GtkWidget *base = gtk_image_new_from_icon_name("audio-x-generic-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(base), size > 64 ? 48 : 24);
    gtk_widget_set_size_request(base, size, size);
    gtk_widget_add_css_class(base, "dim-label");
    gtk_overlay_set_child(GTK_OVERLAY(overlay), base);
    GtkWidget *image = gtk_picture_new();
    gtk_picture_set_can_shrink(GTK_PICTURE(image), TRUE);
    gtk_picture_set_content_fit(GTK_PICTURE(image), GTK_CONTENT_FIT_COVER);
    gtk_picture_set_alternative_text(GTK_PICTURE(image), "Cover artwork");
    gtk_widget_set_halign(image, GTK_ALIGN_FILL);
    gtk_widget_set_valign(image, GTK_ALIGN_FILL);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), image);
    gtk_overlay_set_measure_overlay(GTK_OVERLAY(overlay), image, FALSE);
    gtk_overlay_set_clip_overlay(GTK_OVERLAY(overlay), image, TRUE);
    gtk_widget_set_overflow(overlay, GTK_OVERFLOW_HIDDEN);
    gtk_widget_add_css_class(overlay, "cover-art");
    *picture = GTK_PICTURE(image);
    return overlay;
}

/* Covers and the account avatar share request cancellation and weak ownership. */
static void set_image(gpointer image, GdkPaintable *paintable)
{
    if (GTK_IS_PICTURE(image)) gtk_picture_set_paintable(GTK_PICTURE(image), paintable);
    else if (ADW_IS_AVATAR(image)) adw_avatar_set_custom_image(ADW_AVATAR(image), paintable);
}

static void image_loaded(GObject *source, GAsyncResult *result, gpointer data)
{
    g_autoptr(GdkTexture) texture = geezer_artwork_load_finish(GEEZER_ARTWORK(source), result, NULL);
    g_autoptr(GObject) picture = g_weak_ref_get(data);
    /* Even a rebind to the same URI has its own cancellation token. */
    if (picture && g_object_get_data(picture, "geezer-image-cancel") == g_task_get_cancellable(G_TASK(result))) {
        if (texture) set_image(picture, GDK_PAINTABLE(texture));
        else g_object_set_data(picture, "geezer-image-uri", NULL); /* Allow a later bind to retry. */
    }
    g_weak_ref_clear(data);
    g_free(data);
}

static void cancel_image_request(gpointer cancel)
{
    g_cancellable_cancel(cancel);
    g_object_unref(cancel);
}

static void cancel_image(gpointer picture)
{
    g_object_set_data(G_OBJECT(picture), "geezer-image-cancel", NULL);
    g_object_set_data(G_OBJECT(picture), "geezer-image-uri", NULL);
    set_image(picture, NULL);
}

void geezer_cancel_widget_images(GtkWidget *widget)
{
    if (GTK_IS_PICTURE(widget) || ADW_IS_AVATAR(widget)) cancel_image(widget);
    for (GtkWidget *child = gtk_widget_get_first_child(widget); child;
         child = gtk_widget_get_next_sibling(child))
        geezer_cancel_widget_images(child);
}

void geezer_application_bind_image(GeezerApplication *self, GtkWidget *image, const gchar *uri)
{
    const gchar *bound = g_object_get_data(G_OBJECT(image), "geezer-image-uri");
    if (bound && uri && geezer_artwork_same_image(bound, uri)) return;
    cancel_image(image);
    if (!uri || !*uri) return;
    GCancellable *cancellable = g_cancellable_new();
    g_object_set_data_full(G_OBJECT(image), "geezer-image-uri", g_strdup(uri), g_free);
    g_object_set_data_full(G_OBJECT(image), "geezer-image-cancel", cancellable, cancel_image_request);
    GWeakRef *request = g_new(GWeakRef, 1);
    g_weak_ref_init(request, image);
    geezer_artwork_load_async(self->artwork, uri, cancellable, image_loaded, request);
}

static void set_target(GtkWidget *widget, const gchar *action, GVariant *target)
{
    /* Clear the previous action before changing a parameter's type when a
     * virtualized row is rebound from a collection to a contextual track. */
    if (target) g_variant_ref_sink(target);
    gtk_actionable_set_action_name(GTK_ACTIONABLE(widget), NULL);
    gtk_actionable_set_action_target_value(GTK_ACTIONABLE(widget), target);
    gtk_actionable_set_action_name(GTK_ACTIONABLE(widget), action);
    if (target) g_variant_unref(target);
}

static void set_browse_target(GtkWidget *widget, const gchar *path)
{
    const gchar *previous = g_object_get_data(G_OBJECT(widget), "browse-path");
    if (g_strcmp0(previous, path)) {
        g_object_set_data_full(G_OBJECT(widget), "browse-path", g_strdup(path), g_free);
        set_target(widget, path && *path ? "app.browse" : NULL,
                   path && *path ? g_variant_new_string(path) : NULL);
    }
}

static GeezerFavouriteState favourite_state(GeezerApplication *self, const gchar *path)
{
#ifdef GEEZER_TESTING
    if (self->test_favourite_path && !g_strcmp0(self->test_favourite_path, path))
        return self->test_favourite_state;
#endif
    return geezer_controller_favourite_state(self->controller, path);
}

static gboolean favourite_pending(GeezerApplication *self, const gchar *path)
{
#ifdef GEEZER_TESTING
    if (self->test_favourite_path && !g_strcmp0(self->test_favourite_path, path))
        return self->test_favourite_pending;
#endif
    return geezer_controller_favourite_pending(self->controller, path);
}

static gboolean favourites_refreshing(GeezerApplication *self)
{
#ifdef GEEZER_TESTING
    if (self->test_favourite_path) return self->test_favourites_refreshing;
#endif
    return geezer_controller_refreshing_favourites(self->controller);
}

static gboolean favourites_available(GeezerApplication *self)
{
#ifdef GEEZER_TESTING
    if (self->test_favourite_path) return TRUE; /* Presentation only; never authenticates the controller. */
#endif
    return geezer_controller_authenticated(self->controller);
}

static const gchar *favourites_error(GeezerApplication *self)
{
#ifdef GEEZER_TESTING
    if (self->test_favourite_path) return self->test_favourites_error;
#endif
    return geezer_controller_favourites_error(self->controller);
}

static void menu_action(GMenu *menu, const gchar *label, const gchar *action, GVariant *target)
{
    GMenuItem *item = g_menu_item_new(label, NULL);
    g_menu_item_set_action_and_target_value(item, action, target);
    g_menu_append_item(menu, item);
    g_object_unref(item);
}

static gchar *share_path(const gchar *path)
{
    if (path && g_str_has_prefix(path, "/playlist/") && geezer_canonical_id_valid(path + strlen("/playlist/")))
        return g_strdup(path);
    return geezer_service_favourite_path(path);
}

static GMenuModel *menu_with_link(GMenu *menu, const gchar *path)
{
    gchar *canonical = share_path(path);
    if (canonical) {
        g_autoptr(GMenu) share = g_menu_new();
        if (g_str_has_prefix(canonical, "/track/"))
            menu_action(share, "Show Credits", "app.track-credits", g_variant_new_string(canonical));
        menu_action(share, "Copy Deezer Link", "app.copy-link", g_variant_new_take_string(canonical));
        g_menu_append_section(menu, NULL, G_MENU_MODEL(share));
    }
    return G_MENU_MODEL(menu);
}

static void card_actions_update(GtkWidget *box);

static GtkWidget *favourite_button_new(const gchar *name)
{
    GtkWidget *button = gtk_button_new();
    gtk_widget_set_name(button, name);
    gtk_widget_add_css_class(button, "osd");
    gtk_widget_add_css_class(button, "favourite-button");
    gtk_widget_add_css_class(button, "circular");
    GtkWidget *image = gtk_image_new();
    gtk_widget_set_size_request(image, 16, 16);
    gtk_button_set_child(GTK_BUTTON(button), image);
    gtk_widget_set_visible(button, FALSE);
    return button;
}

static void favourite_overlay_add(GtkWidget *overlay, GtkWidget *button, gint inset)
{
    gtk_widget_set_halign(button, GTK_ALIGN_START);
    gtk_widget_set_valign(button, GTK_ALIGN_END);
    gtk_widget_set_margin_start(button, inset);
    gtk_widget_set_margin_bottom(button, inset);
    /* Keep the control outside the clipped artwork and any cover Open
     * button. Its focus ring and pointer target belong to this overlay. */
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), button);
    gtk_overlay_set_measure_overlay(GTK_OVERLAY(overlay), button, FALSE);
    gtk_overlay_set_clip_overlay(GTK_OVERLAY(overlay), button, FALSE);
}

static void favourite_button_update(GeezerApplication *self, GtkWidget *button)
{
    GtkWidget *card = g_object_get_data(G_OBJECT(button), "card");
    GeezerRow *row = card ? g_object_get_data(G_OBJECT(card), "browser-row") : NULL;
    gboolean playlist = row && row->playlist_followable;
    const gchar *path = playlist ? row->path : g_object_get_data(G_OBJECT(button), "favourite-path");
    const gchar *title = text_or(g_object_get_data(G_OBJECT(button), "favourite-title"), "this item");
    gboolean selection_hidden = card && g_object_get_data(G_OBJECT(card), "selection-mode");
    GtkImage *image = GTK_IMAGE(gtk_button_get_child(GTK_BUTTON(button)));
    gtk_widget_set_visible(button, path && !selection_hidden);
    if (!path) {
        gtk_image_clear(image);
        g_object_set_data(G_OBJECT(button), "unfollow-menu", NULL);
        g_object_set_data(G_OBJECT(button), "favourite-busy", NULL);
        set_target(button, NULL, NULL);
        if (card) card_actions_update(card);
        return;
    }
    GeezerFavouriteState state = playlist ? geezer_controller_playlist_follow_state(self->controller, path) : favourite_state(self, path);
    gboolean saved = state == GEEZER_FAVOURITE_YES;
    gboolean pending = !playlist && favourite_pending(self, path);
    gboolean refreshing = !playlist && favourites_refreshing(self);
    gboolean busy = pending || refreshing;
    gboolean known = state != GEEZER_FAVOURITE_UNKNOWN;
    gboolean available = favourites_available(self);
    if (busy) {
        if (!gtk_image_get_paintable(image)) {
            g_autoptr(AdwSpinnerPaintable) spinner = adw_spinner_paintable_new(GTK_WIDGET(image));
            gtk_image_set_from_paintable(image, GDK_PAINTABLE(spinner));
        }
    } else gtk_image_set_from_icon_name(image, !known ? "dialog-question-symbolic" :
        saved ? "geezer-heart-filled-symbolic" : "geezer-heart-outline-symbolic");
    if (saved) gtk_widget_add_css_class(button, "accent");
    else gtk_widget_remove_css_class(button, "accent");
    gchar *description;
    if (playlist) description = known ? g_strdup_printf("%s %s", saved ? "Unfollow" : "Follow", title) : g_strdup("Playlist follow status unavailable");
    else if (!available) description = g_strdup("Connect your account to use Favourites");
    else if (pending) description = g_strdup_printf("%s %s %s Favourites…",
        saved ? "Removing" : "Adding", title, saved ? "from" : "to");
    else if (refreshing) description = g_strdup("Checking Favourites…");
    else if (!known) description = g_strdup(favourites_error(self) ?
        "Favourites status unavailable. Use Refresh Library to try again." :
        "Favourites have not been loaded. Use Refresh Library to check their status.");
    else description = g_strdup_printf("%s %s %s Favourites", saved ? "Remove" : "Add", title, saved ? "from" : "to");
    gtk_widget_set_tooltip_text(button, description);
    gtk_accessible_update_property(GTK_ACCESSIBLE(button), GTK_ACCESSIBLE_PROPERTY_LABEL, description, -1);
    gtk_accessible_update_state(GTK_ACCESSIBLE(button), GTK_ACCESSIBLE_STATE_BUSY, busy, -1);
    g_free(description);
    gboolean enabled = available && known && !busy && !selection_hidden && (!playlist || row->listing_revision == self->listing_revision);
    gtk_widget_set_sensitive(button, enabled);
    if (enabled && playlist)
        set_target(button, "app.playlist-manage", g_variant_new("(tsi)", row->listing_revision, path,
            (gint)(saved ? GEEZER_PLAYLIST_UNFOLLOW : GEEZER_PLAYLIST_FOLLOW)));
    else set_target(button, enabled ? "app.favourite" : NULL, enabled ? g_variant_new("(sb)", path, !saved) : NULL);
    GMenu *unfollow = g_object_get_data(G_OBJECT(button), "unfollow-menu");
    if (unfollow && g_menu_model_get_n_items(G_MENU_MODEL(unfollow)) != (enabled && saved)) {
        if (enabled && saved) menu_action(unfollow, "Unfollow Playlist", "app.playlist-manage", gtk_actionable_get_action_target_value(GTK_ACTIONABLE(button)));
        else g_menu_remove_all(unfollow);
    }
    g_object_set_data(G_OBJECT(button), "favourite-busy", GINT_TO_POINTER(pending));
    if (card) card_actions_update(card);
}

static void favourite_button_bind(GeezerApplication *self, GtkWidget *button,
                                   const gchar *path, const gchar *title)
{
    /* Bind only canonical public identities. Neither signed media URLs nor
     * collection subroutes are account-library mutation targets. */
    gchar *canonical = geezer_service_favourite_path(path);
    g_object_set_data_full(G_OBJECT(button), "favourite-path", canonical, g_free);
    g_object_set_data_full(G_OBJECT(button), "favourite-title", title ? g_utf8_make_valid(title, -1) : NULL, g_free);
    favourite_button_update(self, button);
}

static void update_favourite_tree(GeezerApplication *self, GtkWidget *widget)
{
    if (gtk_widget_has_css_class(widget, "favourite-button")) favourite_button_update(self, widget);
    for (GtkWidget *child = gtk_widget_get_first_child(widget); child; child = gtk_widget_get_next_sibling(child))
        update_favourite_tree(self, child);
}

static GtkWidget *text_link_new(const gchar *name, guint width)
{
    GtkWidget *button = gtk_button_new();
    gtk_widget_add_css_class(button, "flat");
    gtk_widget_add_css_class(button, "entity-link");
    if (name) gtk_widget_set_name(button, name);
    GtkWidget *label = label_new("", NULL);
    gtk_label_set_max_width_chars(GTK_LABEL(label), (gint)width);
    gtk_button_set_child(GTK_BUTTON(button), label);
    gtk_widget_set_halign(button, GTK_ALIGN_START);
    return button;
}

static void style_artist_line(GtkWidget *button, gboolean artist)
{
    /* Album identity uses normal text size in both linked and plain forms.
     * Keep the artist link's comfortable hit height when reusing the header. */
    if (artist)
        gtk_widget_add_css_class(button, "artist-link");
    else
        gtk_widget_remove_css_class(button, "artist-link");
}

static void set_entity_link(GtkWidget *button, GtkLabel *plain,
                            const gchar *text, const gchar *path)
{
    set_label(plain, text);
    set_label(GTK_LABEL(gtk_button_get_child(GTK_BUTTON(button))), text);
    gboolean linked = path && *path && text && *text;
    gtk_widget_set_visible(button, linked);
    gtk_widget_set_visible(GTK_WIDGET(plain), !linked && text && *text);
    set_browse_target(button, linked ? path : NULL);
    gchar *label = g_strdup_printf("Open %s", text_or(gtk_label_get_text(plain), "collection"));
    gtk_widget_set_tooltip_text(button, label);
    gtk_accessible_update_property(GTK_ACCESSIBLE(button), GTK_ACCESSIBLE_PROPERTY_LABEL, label, -1);
    g_free(label);
}

static GVariant *listed_target(const GeezerRow *row)
{
    return g_variant_new("(tssu)", row->listing_revision,
                         text_or(row->listing_path, ""), text_or(row->path, ""), row->position);
}

static const gchar *row_play_action(const GeezerRow *row)
{ return row->listing_path ? "app.play-listed" : "app.play-path"; }

static GVariant *row_play_target(const GeezerRow *row)
{ return row->listing_path ? listed_target(row) : g_variant_new_string(text_or(row->play_path, "")); }

static void set_track_menu(GeezerApplication *self, GtkMenuButton *button, GMenu *menu,
                           const gchar *track, const gchar *owned_playlist);

static void track_mix_action(GMenu *menu, const gchar *path)
{
    g_autofree gchar *track = geezer_service_favourite_path(path);
    if (track && g_str_has_prefix(track, "/track/"))
        menu_action(menu, "Start Track Mix", "app.play-path",
                    g_variant_new_take_string(g_strconcat("/mix/", track + strlen("/track/"), NULL)));
}

static void queue_path_actions(GMenu *menu, const gchar *path, GeezerEntityKind kind)
{
    menu_action(menu, "Play Next", "app.next-path", g_variant_new_string(path));
    menu_action(menu, kind == GEEZER_ENTITY_ARTIST ? "Add Top Tracks to Queue" : "Add to Queue",
                "app.append-path", g_variant_new_string(path));
    if (kind == GEEZER_ENTITY_TRACK) track_mix_action(menu, path);
}

static GMenu *entry_menu(const GeezerRow *row, gboolean include_open)
{
    GMenu *menu = g_menu_new(), *play = g_menu_new(), *browse = g_menu_new();
    if (row->play_path && *row->play_path) {
        menu_action(play, row->kind == GEEZER_ENTITY_ARTIST ? "Play Top Tracks" : "Play",
                    row_play_action(row), row_play_target(row));
        if (include_open && row->kind == GEEZER_ENTITY_ARTIST) {
            g_autofree gchar *artist = geezer_service_favourite_path(row->path);
            if (artist && g_str_has_prefix(artist, "/artist/"))
                menu_action(play, "Play Artist Radio", "app.play-path",
                            g_variant_new_take_string(g_strconcat(artist, "/radio", NULL)));
        }
        queue_path_actions(play, row->play_path, row->kind);
    }
    if (include_open && row->path && *row->path && row->kind != GEEZER_ENTITY_TRACK)
        menu_action(browse, row->kind == GEEZER_ENTITY_ARTIST ? "Open Artist" : "Open",
                    "app.browse", g_variant_new_string(row->path));
    if (row->artist_path && *row->artist_path && g_strcmp0(row->artist_path, row->path))
        menu_action(browse, "Open Artist", "app.browse", g_variant_new_string(row->artist_path));
    if (row->album_path && *row->album_path && g_strcmp0(row->album_path, row->path))
        menu_action(browse, "Open Album", "app.browse", g_variant_new_string(row->album_path));
    if (row->n_artists) {
        /* The native submenu also exposes every name to keyboard users when
         * the compact artist column is ellipsized. Keep provider order. */
        GMenu *artists = g_menu_new();
        for (gsize i = 0; i < row->n_artists; ++i) {
            const GeezerArtistCredit *artist = &row->artists[i];
            if (!artist->name || !*artist->name) continue;
            gchar *name = g_utf8_make_valid(artist->name, -1);
            if (artist->path)
                menu_action(artists, name, "app.browse", g_variant_new_string(artist->path));
            else g_menu_append(artists, name, NULL);
            g_free(name);
        }
        if (g_menu_model_get_n_items(G_MENU_MODEL(artists)))
            g_menu_append_submenu(browse, "Artists", G_MENU_MODEL(artists));
        g_object_unref(artists);
    }
    if (g_menu_model_get_n_items(G_MENU_MODEL(play))) g_menu_append_section(menu, NULL, G_MENU_MODEL(play));
    if (g_menu_model_get_n_items(G_MENU_MODEL(browse))) g_menu_append_section(menu, NULL, G_MENU_MODEL(browse));
    g_object_unref(play); g_object_unref(browse);
    return menu;
}

static void position_context(GtkPopover *popup, const GdkRectangle *click)
{
    /* A cached popover also serves the ⋮ button and keyboard. Restore their
     * normal anchor on close, without detaching the menu during dispatch. */
    if (click && !g_object_get_data(G_OBJECT(popup), "context-position")) {
        g_signal_connect(popup, "closed", G_CALLBACK(position_context), NULL);
        g_object_set_data(G_OBJECT(popup), "context-position", GINT_TO_POINTER(TRUE));
    }
    gtk_popover_set_pointing_to(popup, click);
    gtk_popover_set_position(popup, click ? GTK_POS_RIGHT : GTK_POS_BOTTOM);
    gtk_popover_set_has_arrow(popup, !click);
    gtk_widget_set_valign(GTK_WIDGET(popup), click ? GTK_ALIGN_START : GTK_ALIGN_FILL);
}

static void context_created(GtkMenuButton *button, GParamSpec *spec G_GNUC_UNUSED, GdkRectangle *click)
{
    GtkPopover *popup = gtk_menu_button_get_popover(button);
    if (popup) position_context(popup, click);
}

static gboolean popup_context(GtkWidget *target, GdkRectangle *click)
{
    if (GTK_IS_MENU_BUTTON(target)) {
        if (!gtk_widget_get_visible(target)) return FALSE;
        GtkMenuButton *button = GTK_MENU_BUTTON(target);
        GtkPopover *popup = gtk_menu_button_get_popover(button);
        /* Lazy menus are created synchronously inside popup(), before mapping. */
        gulong handler = 0;
        if (click && popup) position_context(popup, click);
        else if (click) handler = g_signal_connect(button, "notify::popover", G_CALLBACK(context_created), click);
        gtk_menu_button_popup(button);
        g_clear_signal_handler(&handler, button);
    } else {
        /* Now Playing has no menu button. Snapshot the heart's catalogue ID,
         * not the substitute recording or whatever plays when the action fires. */
        const gchar *track = g_object_get_data(G_OBJECT(target), "favourite-path");
        if (!track) return FALSE;
        /* GTK closes the popover before dispatching Copy. Keep it attached
         * to the artwork overlay so it still has access to window actions. */
        GtkWidget *popup = g_object_get_data(G_OBJECT(target), "copy-menu");
        if (!popup) {
            popup = gtk_popover_menu_new_from_model(NULL);
            gtk_widget_set_parent(popup, gtk_widget_get_parent(target));
            g_object_set_data(G_OBJECT(target), "copy-menu", popup);
        }
        g_autoptr(GMenu) menu = g_menu_new();
        track_mix_action(menu, track);
        gtk_popover_menu_set_menu_model(GTK_POPOVER_MENU(popup), menu_with_link(menu, track));
        if (click) position_context(GTK_POPOVER(popup), click);
        gtk_popover_popup(GTK_POPOVER(popup));
    }
    return TRUE;
}

static void context_pressed(GtkGestureClick *gesture, gint presses, gdouble x, gdouble y, GtkWidget *target)
{
    (void)presses;
    GtkWidget *source = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
    GtkWidget *parent = GTK_IS_MENU_BUTTON(target) ? target : gtk_widget_get_parent(target);
    graphene_point_t point;
    if (!gtk_widget_compute_point(source, parent, &GRAPHENE_POINT_INIT(x, y), &point)) return;
    if (popup_context(target, &(GdkRectangle){floorf(point.x), floorf(point.y), 1, 1}))
        gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
}

static gboolean context_key(GtkEventControllerKey *controller, guint key, guint code,
                             GdkModifierType state, GtkWidget *target)
{
    (void)controller; (void)code;
    if (key != GDK_KEY_Menu && !(key == GDK_KEY_F10 && (state & GDK_SHIFT_MASK))) return FALSE;
    return popup_context(target, NULL);
}

static void add_context_menu(GtkWidget *widget, GtkWidget *target)
{
    GtkGesture *context = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(context), GDK_BUTTON_SECONDARY);
    g_signal_connect_object(context, "pressed", G_CALLBACK(context_pressed), target, 0);
    gtk_widget_add_controller(widget, GTK_EVENT_CONTROLLER(context));
    GtkEventController *keys = gtk_event_controller_key_new();
    g_signal_connect_object(keys, "key-pressed", G_CALLBACK(context_key), target, 0);
    gtk_widget_add_controller(widget, keys);
}

/* Preserve space and keyboard access while hiding artwork actions.
 * Invisible controls cannot intercept a click intended for the artwork. */
static void card_actions_update(GtkWidget *box)
{
    GtkEventControllerMotion *motion = g_object_get_data(G_OBJECT(box), "card-motion");
    GtkEventControllerFocus *focus = g_object_get_data(G_OBJECT(box), "card-focus");
    GtkMenuButton *menu = g_object_get_data(G_OBJECT(box), "menu");
    GtkWidget *favourite = g_object_get_data(G_OBJECT(box), "favourite");
    gboolean selecting = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(box), "selection-mode"));
    gboolean revealed = !selecting && ((motion && gtk_event_controller_motion_contains_pointer(motion)) ||
        (focus && gtk_event_controller_focus_contains_focus(focus)) ||
        (menu && gtk_menu_button_get_active(menu)) ||
        (favourite && GPOINTER_TO_INT(g_object_get_data(G_OBJECT(favourite), "favourite-busy"))));
    /* Cover cards fade in CSS. Track numbers and Play share a slot and must swap instantly. */
    gboolean grid = g_object_get_data(G_OBJECT(box), "grid") != NULL;
    if (grid) {
        if (revealed) gtk_widget_add_css_class(box, "show-actions");
        else gtk_widget_remove_css_class(box, "show-actions");
    }
    const gchar *controls[] = {"play", "favourite", "menu"};
    for (guint i = 0; i < G_N_ELEMENTS(controls); ++i) {
        GtkWidget *control = g_object_get_data(G_OBJECT(box), controls[i]);
        /* Detail menus sit beside the artwork. Their open state reveals the
         * artwork controls, but they keep their own ordinary presentation. */
        if (!control || !gtk_widget_is_ancestor(control, box)) continue;
        if (!grid) gtk_widget_set_opacity(control, revealed ? 1 : 0);
        gtk_widget_set_can_target(control, revealed);
        gtk_widget_set_focusable(control, !selecting);
    }
    GtkWidget *number = g_object_get_data(G_OBJECT(box), "track-number");
    if (number) {
        GtkWidget *play = g_object_get_data(G_OBJECT(box), "play");
        /* The noninteractive album number shares Play's allocation. Keep it
         * measured while the icon is revealed, so hovering never shifts text. */
        gtk_widget_set_opacity(number,
            !selecting && (!revealed || !gtk_widget_get_visible(play)) ? 1 : 0);
    }
}

static void card_state_changed(GObject *object, GParamSpec *spec, GtkWidget *box)
{ (void)object; (void)spec; card_actions_update(box); }

static void card_parent_changed(GObject *object, GParamSpec *spec, gpointer unused)
{
    (void)spec; (void)unused;
    GtkWidget *box = GTK_WIDGET(object), *parent = gtk_widget_get_parent(box);
    GtkEventController *focus = g_object_get_data(object, "card-focus");
    if (!focus) return;
    GtkWidget *previous = gtk_event_controller_get_widget(focus);
    if (!parent) {
        /* The card owns a reference until it is reparented or destroyed.
         * A surviving row wrapper must not retain the old observer. */
        if (previous) gtk_widget_remove_controller(previous, focus);
        return;
    }
    /* Collection views may focus their row wrapper rather than a child.
     * Observe that wrapper, without retaining it or any old page. */
    GtkWidget *target = g_object_get_data(object, "list-item") ||
        GTK_IS_LIST_BOX_ROW(parent) || GTK_IS_FLOW_BOX_CHILD(parent) ? parent : box;
    if (previous != target) {
        g_object_ref(focus);
        if (previous) gtk_widget_remove_controller(previous, focus);
        gtk_widget_add_controller(target, focus);
    }
    card_actions_update(box);
}

static void card_actions_setup(GtkWidget *box)
{
    GtkWidget *favourite = g_object_get_data(G_OBJECT(box), "favourite");
    GtkMenuButton *menu = g_object_get_data(G_OBJECT(box), "menu");
    g_object_set_data(G_OBJECT(favourite), "card", box);
    GtkEventController *motion = gtk_event_controller_motion_new();
    gtk_event_controller_set_name(motion, "card-motion");
    g_object_set_data(G_OBJECT(box), "card-motion", motion);
    g_signal_connect_object(motion, "notify::contains-pointer", G_CALLBACK(card_state_changed), box, 0);
    gtk_widget_add_controller(box, motion);
    GtkEventController *focus = gtk_event_controller_focus_new();
    gtk_event_controller_set_name(focus, "card-focus");
    g_object_set_data_full(G_OBJECT(box), "card-focus", g_object_ref(focus), g_object_unref);
    g_signal_connect_object(focus, "notify::contains-focus", G_CALLBACK(card_state_changed), box, 0);
    gtk_widget_add_controller(box, focus);
    g_signal_connect(box, "notify::parent", G_CALLBACK(card_parent_changed), NULL);
    if (menu) g_signal_connect_object(menu, "notify::active", G_CALLBACK(card_state_changed), box, 0);
    card_actions_update(box);
}

static GtkMenuButton *find_bound_menu(GtkWidget *widget)
{
    if (g_object_get_data(G_OBJECT(widget), "browser-row"))
        return g_object_get_data(G_OBJECT(widget), "menu");
    for (GtkWidget *child = gtk_widget_get_first_child(widget); child;
         child = gtk_widget_get_next_sibling(child)) {
        GtkMenuButton *menu = find_bound_menu(child);
        if (menu) return menu;
    }
    return NULL;
}

static gboolean view_context_key(GtkEventControllerKey *controller, guint key, guint code,
                                  GdkModifierType state, gpointer unused)
{
    (void)code; (void)unused;
    if (key != GDK_KEY_Menu && !(key == GDK_KEY_F10 && (state & GDK_SHIFT_MASK))) return FALSE;
    GtkWidget *view = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(controller));
    /* GTK can focus the item wrapper or a control inside it. Selection is
     * independent of focus, so only search that wrapper's bound subtree. */
    GtkWidget *item = gtk_widget_get_focus_child(view);
    GtkMenuButton *menu = item ? find_bound_menu(item) : NULL;
    if (!menu || !gtk_widget_get_visible(GTK_WIDGET(menu))) return FALSE;
    gtk_menu_button_popup(menu);
    return TRUE;
}

static void add_view_context_keys(GtkWidget *view)
{
    GtkEventController *keys = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
    g_signal_connect(keys, "key-pressed", G_CALLBACK(view_context_key), NULL);
    gtk_widget_add_controller(view, keys);
}

static void detach_inactive_browser_views(GeezerApplication *self, const gchar *active)
{
    /* Hiding a GtkStack page does not detach its list/grid model. GTK keeps
     * an anchor range of rows bound even in those hidden descendants, so
     * attaching both views duplicates artwork and complete card trees. */
    if (strcmp(active, "list") && gtk_list_view_get_model(self->browser_list))
        gtk_list_view_set_model(self->browser_list, NULL);
    if (strcmp(active, "grid") && gtk_grid_view_get_model(self->browser_grid))
        gtk_grid_view_set_model(self->browser_grid, NULL);
}

static void show_browser_view(GeezerApplication *self, const gchar *active)
{
    detach_inactive_browser_views(self, active);
    GtkSelectionModel *model = self->selection_mode ? GTK_SELECTION_MODEL(self->multi_selection) :
                                                     GTK_SELECTION_MODEL(self->selection);
    /* Setters retain the model. Keep the application-owned reference and
     * leave an already attached view alone to preserve its scroll anchor. */
    if (!strcmp(active, "list") && gtk_list_view_get_model(self->browser_list) != model)
        gtk_list_view_set_model(self->browser_list, model);
    else if (!strcmp(active, "grid") && gtk_grid_view_get_model(self->browser_grid) != model)
        gtk_grid_view_set_model(self->browser_grid, model);
    gtk_stack_set_visible_child_name(self->content_stack, active);
}

static GtkWidget *browser_row_new(gboolean grid, gboolean compact)
{
    GtkWidget *box = gtk_box_new(grid ? GTK_ORIENTATION_VERTICAL : GTK_ORIENTATION_HORIZONTAL, grid ? 8 : 10);
    gtk_widget_add_css_class(box, grid ? "cover-card" : "track-row");
    if (compact) {
        gtk_widget_add_css_class(box, "discography-card");
        gtk_widget_set_size_request(box, 128, -1);
        gtk_widget_set_halign(box, GTK_ALIGN_START);
        gtk_widget_set_hexpand(box, FALSE);
    }
    g_object_set_data(G_OBJECT(box), "grid", GINT_TO_POINTER(grid));
    g_object_set_data(G_OBJECT(box), "compact", GINT_TO_POINTER(compact));
    GtkPicture *picture;
    GtkWidget *cover = cover_new(grid ? (compact ? 96 : 128) : 40, &picture);
    gtk_widget_set_valign(cover, GTK_ALIGN_START);
    if (compact) gtk_widget_set_name(cover, "discography-cover");
    GtkWidget *play = icon_button("media-playback-start-symbolic", "Play", NULL);
    gtk_widget_set_name(play, grid ? "card-play-button" : "track-play-button");
    gtk_widget_set_valign(play, GTK_ALIGN_CENTER);
    GtkWidget *menu = gtk_menu_button_new();
    gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(menu), "view-more-symbolic");
    gtk_widget_set_name(menu, grid ? "card-menu" : "track-menu");
    gtk_widget_set_valign(menu, GTK_ALIGN_CENTER);
    gtk_widget_add_css_class(menu, "flat");
    GtkWidget *favourite = favourite_button_new(grid ? "card-favourite-button" : "track-favourite-button");
    GtkWidget *open = NULL, *title_open = NULL;
    if (grid) {
        GtkWidget *overlay = gtk_overlay_new();
        /* A wider cell can give the captions more room without spreading the cover or its controls. */
        gtk_widget_set_halign(cover, GTK_ALIGN_START);
        gtk_widget_set_halign(overlay, GTK_ALIGN_START);
        open = gtk_button_new();
        gtk_widget_set_name(open, "card-open-button");
        gtk_widget_add_css_class(open, "flat");
        gtk_widget_add_css_class(open, "card-open");
        gtk_button_set_child(GTK_BUTTON(open), cover);
        gtk_overlay_set_child(GTK_OVERLAY(overlay), open);
        gtk_widget_add_css_class(play, "circular");
        gtk_widget_add_css_class(play, "suggested-action");
        gtk_widget_add_css_class(play, "card-action");
        gtk_widget_add_css_class(favourite, "card-action");
        gtk_widget_add_css_class(menu, "card-action");
        gtk_widget_set_halign(play, GTK_ALIGN_END);
        gtk_widget_set_valign(play, GTK_ALIGN_END);
        gtk_widget_set_margin_end(play, compact ? 3 : 8);
        gtk_widget_set_margin_bottom(play, compact ? 3 : 8);
        gtk_overlay_add_overlay(GTK_OVERLAY(overlay), play);
        gtk_widget_add_css_class(menu, "osd");
        gtk_widget_set_halign(menu, GTK_ALIGN_END);
        gtk_widget_set_valign(menu, GTK_ALIGN_START);
        gtk_widget_set_margin_end(menu, compact ? 2 : 6);
        gtk_widget_set_margin_top(menu, compact ? 2 : 6);
        gtk_overlay_add_overlay(GTK_OVERLAY(overlay), menu);
        favourite_overlay_add(overlay, favourite, compact ? 3 : 8);
        gtk_box_append(GTK_BOX(box), overlay);
    } else {
        gtk_widget_add_css_class(play, "flat");
        GtkWidget *slot = gtk_overlay_new();
        gtk_widget_set_name(slot, "track-leading-slot");
        gtk_widget_set_valign(slot, GTK_ALIGN_CENTER);
        gtk_overlay_set_child(GTK_OVERLAY(slot), play);
        GtkWidget *number = gtk_label_new("");
        gtk_widget_set_name(number, "album-track-number");
        gtk_widget_add_css_class(number, "dim-label");
        gtk_widget_set_halign(number, GTK_ALIGN_CENTER);
        gtk_widget_set_valign(number, GTK_ALIGN_CENTER);
        gtk_widget_set_can_target(number, FALSE);
        gtk_widget_set_focusable(number, FALSE);
        gtk_overlay_add_overlay(GTK_OVERLAY(slot), number);
        gtk_overlay_set_measure_overlay(GTK_OVERLAY(slot), number, TRUE);
        gtk_widget_set_visible(number, FALSE);
        gtk_box_append(GTK_BOX(box), slot);
        g_object_set_data(G_OBJECT(box), "play-slot", slot);
        g_object_set_data(G_OBJECT(box), "track-number", number);
        GtkWidget *overlay = gtk_overlay_new();
        gtk_widget_set_name(overlay, "track-artwork");
        gtk_widget_set_valign(overlay, GTK_ALIGN_START);
        gtk_overlay_set_child(GTK_OVERLAY(overlay), cover);
        favourite_overlay_add(overlay, favourite, 2);
        gtk_box_append(GTK_BOX(box), overlay);
        g_object_set_data(G_OBJECT(box), "artwork", overlay);
    }
    GtkWidget *labels = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
    gtk_widget_set_hexpand(labels, TRUE);
    gtk_widget_set_valign(labels, GTK_ALIGN_CENTER);
    GtkWidget *title = label_new("", "heading");
    GtkWidget *subtitle = GTK_WIDGET(geezer_caption_new(grid ? "card-metadata" : "track-metadata",
        compact ? 14 : grid ? 22 : 50));
    GtkWidget *detail = label_new("", "dim-label");
    gtk_label_set_max_width_chars(GTK_LABEL(title), compact ? 14 : grid ? 22 : 50);
    if (compact) gtk_label_set_max_width_chars(GTK_LABEL(detail), 14);
    if (grid) {
        title_open = gtk_button_new();
        gtk_widget_add_css_class(title_open, "flat");
        gtk_widget_add_css_class(title_open, "card-title");
        gtk_button_set_child(GTK_BUTTON(title_open), title);
        gtk_box_append(GTK_BOX(labels), title_open);
    } else {
        GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);
        GtkWidget *marker = gtk_image_new();
        gtk_widget_set_name(marker, "browse-playback-marker");
        gtk_widget_set_visible(marker, FALSE);
        gtk_box_append(GTK_BOX(line), marker);
        gtk_box_append(GTK_BOX(line), title);
        gtk_box_append(GTK_BOX(labels), line);
        g_object_set_data(G_OBJECT(box), "playback-marker", marker);
    }
    gtk_box_append(GTK_BOX(labels), subtitle);
    if (grid) gtk_box_append(GTK_BOX(labels), detail);
    gtk_box_append(GTK_BOX(box), labels);
    if (!grid) {
        gtk_widget_set_valign(detail, GTK_ALIGN_CENTER);
        GtkWidget *tail = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
        gtk_widget_set_valign(tail, GTK_ALIGN_CENTER);
        gtk_box_append(GTK_BOX(tail), detail);
        gtk_box_append(GTK_BOX(tail), menu);
        gtk_box_append(GTK_BOX(box), tail);
        g_object_set_data(G_OBJECT(box), "tail", tail);
    }
    g_object_set_data(G_OBJECT(box), "picture", picture);
    g_object_set_data(G_OBJECT(box), "title", title);
    g_object_set_data(G_OBJECT(box), "subtitle", subtitle);
    g_object_set_data(G_OBJECT(box), "labels", labels);
    g_object_set_data(G_OBJECT(box), "detail", detail);
    g_object_set_data(G_OBJECT(box), "play", play);
    g_object_set_data(G_OBJECT(box), "menu", menu);
    g_object_set_data(G_OBJECT(box), "favourite", favourite);
    g_object_set_data(G_OBJECT(box), "open", open);
    g_object_set_data(G_OBJECT(box), "title-open", title_open);
    card_actions_setup(box);
    add_context_menu(box, menu);
    return box;
}

static void size_group_member(GtkSizeGroup *group, GtkWidget *widget, gboolean member)
{
    if (!group || !widget) return;
    gboolean present = g_slist_find(gtk_size_group_get_widgets(group), widget) != NULL;
    if (member && !present) gtk_size_group_add_widget(group, widget);
    else if (!member && present) gtk_size_group_remove_widget(group, widget);
}

static void album_row_layout(GeezerApplication *self, GtkWidget *box)
{
    gboolean album = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(box), "album-row"));
    GtkWidget *caption = g_object_get_data(G_OBJECT(box), "subtitle");
    GtkWidget *labels = g_object_get_data(G_OBJECT(box), "labels");
    GtkWidget *tail = g_object_get_data(G_OBJECT(box), "tail");
    const GeezerListing *listing = visible_listing(self);
    gboolean column = album && listing->album_artist_mode != GEEZER_ALBUM_ARTISTS_NONE && !self->album_narrow;
    GtkWidget *parent = column ? box : labels;
    if (gtk_widget_get_parent(caption) != parent) {
        g_object_ref(caption);
        gtk_box_remove(GTK_BOX(gtk_widget_get_parent(caption)), caption);
        if (column) gtk_box_insert_child_after(GTK_BOX(box), caption, labels);
        else gtk_box_append(GTK_BOX(labels), caption);
        g_object_unref(caption);
    }
    gtk_label_set_width_chars(GTK_LABEL(caption), column ? 24 : -1);
    gtk_label_set_max_width_chars(GTK_LABEL(caption), column ? 24 :
        GPOINTER_TO_INT(g_object_get_data(G_OBJECT(box), "compact")) ? 14 :
        GPOINTER_TO_INT(g_object_get_data(G_OBJECT(box), "grid")) ? 22 : 50);
    gtk_widget_set_valign(caption, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(caption, column || *gtk_label_get_text(GTK_LABEL(caption)));
    size_group_member(self->album_play_size, g_object_get_data(G_OBJECT(box), "play-slot"), album);
    size_group_member(self->album_tail_size, tail, album);
}

static void update_album_row_layouts(GeezerApplication *self, GtkWidget *widget)
{
    if (g_object_get_data(G_OBJECT(widget), "browser-row")) {
        album_row_layout(self, widget);
        return;
    }
    for (GtkWidget *child = gtk_widget_get_first_child(widget); child;
         child = gtk_widget_get_next_sibling(child))
        update_album_row_layouts(self, child);
}

static void update_album_columns(GeezerApplication *self)
{
    if (!self->album_columns) return;
    const GeezerListing *listing = visible_listing(self);
    gboolean show = listing->kind == GEEZER_ENTITY_ALBUM && listing->length &&
        listing->album_artist_mode != GEEZER_ALBUM_ARTISTS_NONE &&
        !self->album_narrow && !self->selection_mode;
    set_label(self->album_column_title,
        listing->album_artist_mode == GEEZER_ALBUM_ARTISTS_WITH ? "With" : "Artists");
    gtk_widget_set_visible(self->album_columns, show);
}

static void album_breakpoint_apply(AdwBreakpoint *breakpoint, GeezerApplication *self)
{
    (void)breakpoint;
    self->album_narrow = TRUE;
    if (self->browser_list) update_album_row_layouts(self, GTK_WIDGET(self->browser_list));
    update_album_columns(self);
}

static void album_breakpoint_unapply(AdwBreakpoint *breakpoint, GeezerApplication *self)
{
    (void)breakpoint;
    self->album_narrow = FALSE;
    if (self->browser_list) update_album_row_layouts(self, GTK_WIDGET(self->browser_list));
    update_album_columns(self);
}

static void album_row_artwork(GtkWidget *box, gboolean album)
{
    GtkWidget *artwork = g_object_get_data(G_OBJECT(box), "artwork");
    if (!artwork) return; /* Grid cards retain their artwork and overlay. */
    GtkWidget *favourite = g_object_get_data(G_OBJECT(box), "favourite");
    GtkWidget *tail = g_object_get_data(G_OBJECT(box), "tail");
    GtkWidget *parent = album ? tail : artwork;
    if (gtk_widget_get_parent(favourite) != parent) {
        g_object_ref(favourite);
        if (album) {
            gtk_overlay_remove_overlay(GTK_OVERLAY(artwork), favourite);
            gtk_widget_set_margin_start(favourite, 0);
            gtk_widget_set_margin_bottom(favourite, 0);
            gtk_widget_set_halign(favourite, GTK_ALIGN_CENTER);
            gtk_widget_set_valign(favourite, GTK_ALIGN_CENTER);
            gtk_widget_remove_css_class(favourite, "osd");
            gtk_widget_add_css_class(favourite, "flat");
            gtk_box_insert_child_after(GTK_BOX(tail), favourite, g_object_get_data(G_OBJECT(box), "detail"));
        } else {
            gtk_box_remove(GTK_BOX(tail), favourite);
            gtk_widget_remove_css_class(favourite, "flat");
            gtk_widget_add_css_class(favourite, "osd");
            favourite_overlay_add(artwork, favourite, 2);
        }
        g_object_unref(favourite);
    }
    gtk_widget_set_visible(artwork, !album);
    if (album) {
        gtk_widget_add_css_class(box, "album-track-row");
        cancel_image(g_object_get_data(G_OBJECT(box), "picture"));
    } else gtk_widget_remove_css_class(box, "album-track-row");
}

static void create_card_menu(GtkMenuButton *button, gpointer row)
{
    if (gtk_menu_button_get_popover(button)) return;
    GMenu *model = entry_menu(row, TRUE);
    gtk_menu_button_set_menu_model(button, menu_with_link(model, ((GeezerRow *)row)->path));
    g_object_unref(model);
}

static void create_browser_menu(GtkMenuButton *button, gpointer box)
{
    GtkRoot *root = gtk_widget_get_root(GTK_WIDGET(button));
    if (gtk_menu_button_get_popover(button) || !GTK_IS_WINDOW(root)) return;
    GeezerApplication *self = GEEZER_APPLICATION(gtk_window_get_application(GTK_WINDOW(root)));
    GeezerRow *row = g_object_get_data(G_OBJECT(box), "browser-row");
    if (!row || row->listing_revision != self->listing_revision) return;
    g_autoptr(GMenu) model = entry_menu(row, TRUE);
    if (row->playlist_followable && !g_strcmp0(self->browser_path, "/playlists")) {
        GtkWidget *heart = g_object_get_data(G_OBJECT(box), "favourite");
        GMenu *unfollow = g_menu_new();
        g_object_set_data_full(G_OBJECT(heart), "unfollow-menu", unfollow, g_object_unref);
        g_menu_append_section(model, NULL, G_MENU_MODEL(unfollow));
        favourite_button_update(self, heart);
    }
    const GeezerListing *listing = visible_listing(self);
    if (row->kind == GEEZER_ENTITY_PLAYLIST && !g_strcmp0(self->browser_path, "/playlists") &&
        row->position < listing->length && listing->entries[row->position].playlist_owned &&
        !g_strcmp0(row->path, listing->entries[row->position].path))
        menu_action(model, "Delete Playlist…", "app.playlist-manage",
                    g_variant_new("(tsi)", row->listing_revision, row->path, (gint)GEEZER_PLAYLIST_DELETE));
    if (g_object_get_data(G_OBJECT(box), "list-item") && self->selection_allowed && !self->selection_mode) {
        g_autoptr(GMenu) selection = g_menu_new();
        menu_action(selection, "Select", "app.select-item",
            g_variant_new("(tssu)", row->listing_revision, text_or(self->browser_path, ""),
                text_or(row->path, ""), row->position));
        g_menu_append_section(model, NULL, G_MENU_MODEL(selection));
    }
    if (row->kind == GEEZER_ENTITY_TRACK)
        set_track_menu(self, button, model, row->path, listing->playlist_owned ? row->listing_path : NULL);
    else gtk_menu_button_set_menu_model(button, menu_with_link(model, row->path));
}

static void clear_row_menu(GtkMenuButton *menu)
{
    gtk_menu_button_set_create_popup_func(menu, NULL, NULL, NULL);
    gtk_menu_button_popdown(menu);
    gtk_menu_button_set_popover(menu, NULL);
}

static void set_menu_label(GtkMenuButton *menu, const gchar *title)
{
    g_autofree gchar *label = g_strdup_printf("More actions for %s", text_or(title, "selection"));
    gtk_widget_set_tooltip_text(GTK_WIDGET(menu), label);
    gtk_accessible_update_property(GTK_ACCESSIBLE(menu), GTK_ACCESSIBLE_PROPERTY_LABEL, label, -1);
}

static void bind_row_caption(GeezerApplication *self, GtkWidget *box, GeezerRow *row, gboolean album)
{
    const GeezerListing *listing = visible_listing(self);
    GtkLabel *detail_label = g_object_get_data(G_OBJECT(box), "detail");
    set_label(detail_label, row->detail);
    gtk_widget_set_visible(GTK_WIDGET(detail_label), row->detail && *row->detail);
    gtk_widget_set_tooltip_text(GTK_WIDGET(detail_label), gtk_label_get_text(detail_label));
    GtkLabel *subtitle = g_object_get_data(G_OBJECT(box), "subtitle");
    if (album && listing->album_artist_mode == GEEZER_ALBUM_ARTISTS_NONE)
        geezer_caption_set(subtitle, NULL, NULL, NULL, NULL, TRUE, FALSE);
    else if (album && row->artists_known && row->n_artists) {
        const gchar *exclude = listing->album_artist_mode == GEEZER_ALBUM_ARTISTS_WITH ? listing->artist_path : NULL;
        geezer_caption_set_artists(subtitle, row->artists, row->n_artists, exclude, TRUE, !self->selection_mode);
    } else
        geezer_caption_set(subtitle, row->kind == GEEZER_ENTITY_ARTIST ? NULL : row->subtitle, row->artist_path,
            !album && row->kind == GEEZER_ENTITY_TRACK ? row->album : NULL,
            !album && row->kind == GEEZER_ENTITY_TRACK ? row->album_path : NULL,
            row->kind == GEEZER_ENTITY_TRACK || row->kind == GEEZER_ENTITY_ALBUM,
            !self->selection_mode);
}

static void browser_row_bind(GeezerApplication *self, GtkWidget *box, GeezerRow *row, gboolean viewport_card)
{
    g_object_set_data_full(G_OBJECT(box), "browser-row", g_object_ref(row), g_object_unref);
    GtkWidget *play = g_object_get_data(G_OBJECT(box), "play");
    GtkMenuButton *menu = g_object_get_data(G_OBJECT(box), "menu");
    set_label(g_object_get_data(G_OBJECT(box), "title"), row->title);
    const gchar *display_title = gtk_label_get_text(g_object_get_data(G_OBJECT(box), "title"));

    const GeezerListing *listing = visible_listing(self);
    gboolean album = listing->kind == GEEZER_ENTITY_ALBUM && row->kind == GEEZER_ENTITY_TRACK &&
        !GPOINTER_TO_INT(g_object_get_data(G_OBJECT(box), "grid"));
    g_object_set_data(G_OBJECT(box), "album-row", GINT_TO_POINTER(album));
    album_row_artwork(box, album);
    GtkLabel *number = g_object_get_data(G_OBJECT(box), "track-number");
    if (number) {
        gchar text[16] = "";
        if (album && row->track_number)
            g_snprintf(text, sizeof text, "%u", row->track_number);
        set_label(number, text);
        gtk_widget_set_visible(GTK_WIDGET(number), album && row->track_number != 0);
    }
    bind_row_caption(self, box, row, album);
    album_row_layout(self, box);
    favourite_button_bind(self, g_object_get_data(G_OBJECT(box), "favourite"),
        row->kind == GEEZER_ENTITY_TRACK || row->kind == GEEZER_ENTITY_ALBUM || row->kind == GEEZER_ENTITY_ARTIST ?
        row->path : NULL, display_title);
    const gchar *reason = row->unavailable ? "Unavailable on Deezer" : NULL;
    if (reason) gtk_widget_add_css_class(box, "dim-label");
    else gtk_widget_remove_css_class(box, "dim-label");
    gtk_widget_set_tooltip_text(box, reason);
    gtk_accessible_update_property(GTK_ACCESSIBLE(box), GTK_ACCESSIBLE_PROPERTY_DESCRIPTION, reason, -1);
    gboolean playable = row->play_path && *row->play_path;
    gtk_widget_set_visible(play, playable);
    GtkWidget *slot = g_object_get_data(G_OBJECT(box), "play-slot");
    if (slot) gtk_widget_set_visible(slot, album || playable);
    set_target(play, playable ? row_play_action(row) : NULL, playable ? row_play_target(row) : NULL);
    gchar *label = album && row->track_number ?
        g_strdup_printf("Play track %u: %s", row->track_number, text_or(display_title, "selection")) :
        g_strdup_printf("%s %s", row->kind == GEEZER_ENTITY_ARTIST ? "Play top tracks by" : "Play",
                        text_or(display_title, "selection"));
    gtk_widget_set_tooltip_text(play, label);
    gtk_accessible_update_property(GTK_ACCESSIBLE(play), GTK_ACCESSIBLE_PROPERTY_LABEL, label, -1);
    g_free(label);
    if (viewport_card && row->path && *row->path) {
        /* Artist cards survive release pagination and need no listing-bound actions. */
        gtk_menu_button_set_create_popup_func(menu, create_card_menu, g_object_ref(row), g_object_unref);
    } else {
        gtk_menu_button_set_create_popup_func(menu, create_browser_menu, box, NULL);
        gboolean has_actions = playable || (row->path && *row->path &&
            (row->kind != GEEZER_ENTITY_TRACK || g_str_has_prefix(row->path, "/track/"))) ||
            (self->selection_allowed && g_object_get_data(G_OBJECT(box), "list-item"));
        if (!has_actions) {
            g_autoptr(GMenu) model = entry_menu(row, TRUE);
            has_actions = g_menu_model_get_n_items(G_MENU_MODEL(model)) > 0;
        }
        gtk_widget_set_visible(GTK_WIDGET(menu), has_actions);
    }
    set_menu_label(menu, display_title);
    GtkWidget *open = g_object_get_data(G_OBJECT(box), "open");
    GtkWidget *title_open = g_object_get_data(G_OBJECT(box), "title-open");
    if (open) {
        set_browse_target(open, row->path);
        set_browse_target(title_open, row->path);
        label = g_strdup_printf("Open %s", text_or(display_title, "selection"));
        gtk_widget_set_tooltip_text(open, label);
        gtk_accessible_update_property(GTK_ACCESSIBLE(open), GTK_ACCESSIBLE_PROPERTY_LABEL, label, -1);
        gtk_accessible_update_property(GTK_ACCESSIBLE(title_open), GTK_ACCESSIBLE_PROPERTY_LABEL, label, -1);
        g_free(label);
    }
    if (!album && !viewport_card && row->art_uri && *row->art_uri) {
        GtkListItem *item = g_object_get_data(G_OBJECT(box), "list-item");
        if (item) {
            g_queue_push_tail(&self->cover_items, item);
            queue_browser_viewport(self);
        } else geezer_application_bind_image(self, g_object_get_data(G_OBJECT(box), "picture"), row->art_uri);
    }
    card_actions_update(box);
    update_album_columns(self);
}

static void item_selection_changed(GtkListItem *item, GParamSpec *spec, GtkCheckButton *check)
{
    (void)spec;
    gtk_check_button_set_active(check, gtk_list_item_get_selected(item));
}

static void item_selection_toggled(GtkCheckButton *check, GtkListItem *item)
{
    GeezerApplication *self = g_object_get_data(G_OBJECT(item), "application");
    if (!self->selection_mode || self->changing_selection ||
        gtk_list_item_get_selected(item) == gtk_check_button_get_active(check)) return;
    guint position = gtk_list_item_get_position(item);
    if (position == GTK_INVALID_LIST_POSITION) return;
    if (gtk_check_button_get_active(check))
        gtk_selection_model_select_item(GTK_SELECTION_MODEL(self->multi_selection), position, FALSE);
    else gtk_selection_model_unselect_item(GTK_SELECTION_MODEL(self->multi_selection), position);
}

static void catalogue_press(GtkGestureClick *gesture, gint presses, gdouble x, gdouble y,
                            GtkListItem *item)
{
    (void)presses;
    GeezerApplication *self = g_object_get_data(G_OBJECT(item), "application");
    GtkWidget *box = gtk_list_item_get_child(item);
    g_object_set_data(G_OBJECT(box), "catalogue-pressed", NULL);
    g_object_set_data(G_OBJECT(box), "catalogue-open", NULL);
    if (!self->selection_allowed || !gtk_list_item_get_item(item)) return;
    if (!self->selection_mode) {
        GtkWidget *picked = gtk_widget_pick(box, x, y, GTK_PICK_DEFAULT);
        const gchar *controls[] = {"play", "favourite", "menu", "subtitle"};
        for (guint i = 0; i < G_N_ELEMENTS(controls); ++i) {
            GtkWidget *control = g_object_get_data(G_OBJECT(box), controls[i]);
            if (picked && control && (picked == control || gtk_widget_is_ancestor(picked, control))) {
                gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_DENIED);
                return;
            }
        }
        GtkWidget *open = g_object_get_data(G_OBJECT(box), "open");
        GtkWidget *title = g_object_get_data(G_OBJECT(box), "title-open");
        gboolean opening = picked && ((open && (picked == open || gtk_widget_is_ancestor(picked, open))) ||
            (title && (picked == title || gtk_widget_is_ancestor(picked, title))));
        g_object_set_data(G_OBJECT(box), "catalogue-open", GINT_TO_POINTER(opening));
    }
    g_object_set_data(G_OBJECT(box), "catalogue-pressed", GINT_TO_POINTER(TRUE));
    /* Claim before an embedded Open button can claim the sequence and deny
     * its ancestor's long press. The grouped hold gesture shares this claim. */
    gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
}

static void activate_browser_row(GeezerApplication *self, GeezerRow *row)
{
    gboolean track = row->kind == GEEZER_ENTITY_TRACK;
    if (!(track ? row->play_path : row->path)) return;
    const gchar *action = !track ? "browse" : row->listing_path ? "play-listed" : "play-path";
    g_autoptr(GVariant) target = g_variant_ref_sink(track ? row_play_target(row) : g_variant_new_string(row->path));
    g_action_group_activate_action(G_ACTION_GROUP(self), action, target);
}

static void catalogue_release(GtkGestureClick *gesture, gint presses, gdouble x, gdouble y,
                              GtkListItem *item)
{
    (void)gesture;
    GtkWidget *box = gtk_list_item_get_child(item);
    if (!GPOINTER_TO_INT(g_object_get_data(G_OBJECT(box), "catalogue-pressed"))) return;
    g_object_set_data(G_OBJECT(box), "catalogue-pressed", NULL);
    if (!gtk_widget_contains(box, x, y)) return;
    GeezerApplication *self = g_object_get_data(G_OBJECT(item), "application");
    GeezerRow *row = gtk_list_item_get_item(item);
    guint position = gtk_list_item_get_position(item);
    if (!row || position == GTK_INVALID_LIST_POSITION) return;
    if (self->selection_mode) {
        GtkSelectionModel *selection = GTK_SELECTION_MODEL(self->multi_selection);
        if (gtk_selection_model_is_selected(selection, position))
            gtk_selection_model_unselect_item(selection, position);
        else gtk_selection_model_select_item(selection, position, FALSE);
    } else if (presses == 1 && !GPOINTER_TO_INT(g_object_get_data(G_OBJECT(box), "catalogue-open"))) {
        gtk_single_selection_set_selected(self->selection, position);
        gtk_widget_grab_focus(gtk_widget_get_parent(box));
    } else {
        if (row->kind != GEEZER_ENTITY_TRACK) gtk_widget_grab_focus(gtk_widget_get_parent(box));
        activate_browser_row(self, row);
    }
}

static void catalogue_hold(GtkGestureLongPress *gesture, gdouble x, gdouble y, GtkListItem *item)
{
    (void)x; (void)y;
    GeezerApplication *self = g_object_get_data(G_OBJECT(item), "application");
    GeezerRow *row = gtk_list_item_get_item(item);
    GtkWidget *box = gtk_list_item_get_child(item);
    if (self->selection_mode || !self->selection_allowed || !row ||
        !GPOINTER_TO_INT(g_object_get_data(G_OBJECT(box), "catalogue-pressed"))) return;
    GVariant *target = g_variant_ref_sink(g_variant_new("(tssu)", row->listing_revision,
        text_or(self->browser_path, ""), text_or(row->path, ""), row->position));
    g_object_set_data(G_OBJECT(box), "catalogue-pressed", NULL);
    gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
    /* Changing the attached selection model may immediately recycle item. */
    g_action_group_activate_action(G_ACTION_GROUP(self), "select-item", target);
    g_variant_unref(target);
}

static void catalogue_hold_cancelled(GtkGestureLongPress *gesture, GtkListItem *item)
{
    GdkEvent *event = gtk_event_controller_get_current_event(GTK_EVENT_CONTROLLER(gesture));
    if (event && (gdk_event_get_event_type(event) == GDK_BUTTON_RELEASE ||
                  gdk_event_get_event_type(event) == GDK_TOUCH_END)) return;
    g_object_set_data(G_OBJECT(gtk_list_item_get_child(item)), "catalogue-pressed", NULL);
    /* Give touch motion back to the scroller through GTK's early-claim
     * replay. A mouse drag simply cancels this click until its release. */
    if (event && gdk_event_get_event_type(event) == GDK_TOUCH_UPDATE)
        gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_DENIED);
}

static void update_bound_marker(GeezerApplication *self, GtkListItem *item)
{
    GeezerRow *row = gtk_list_item_get_item(item);
    GtkWidget *box = gtk_list_item_get_child(item);
    GtkWidget *marker = box ? g_object_get_data(G_OBJECT(box), "playback-marker") : NULL;
    if (!marker) return;
    gboolean visible = self->marker_state != GEEZER_PLAYER_STOPPED && row &&
        row->listing_revision == self->listing_revision && row->position == self->marker_position;
    if (visible) {
        gboolean paused = self->marker_state == GEEZER_PLAYER_PAUSED;
        gtk_image_set_from_icon_name(GTK_IMAGE(marker), paused ? "media-playback-pause-symbolic" : "audio-volume-high-symbolic");
        gtk_accessible_update_property(GTK_ACCESSIBLE(marker), GTK_ACCESSIBLE_PROPERTY_LABEL,
                                       paused ? "Paused" : "Now playing", -1);
    }
    gtk_widget_set_visible(marker, visible);
}

static void cancel_source_reveal(GeezerApplication *self)
{
    if (!self->reveal_serial) return;
    self->reveal_serial = 0;
    /* Only title-initiated navigation owns a history checkpoint. An unrelated
     * continuation on the already visible page can finish normally. */
    if (self->pending_state && self->navigation_backup) {
        geezer_controller_cancel_browse(self->controller);
        rollback_navigation(self, TRUE);
    }
}

static void refresh_playback_marker(GeezerApplication *self, gboolean listing_changed)
{
    const GeezerQueueItem *item = geezer_controller_current(self->controller);
    guint64 serial = item ? item->serial : 0;
    GeezerPlayerState state = geezer_controller_source_state(self->controller);
    if (!listing_changed && serial == self->marker_serial && state == self->marker_state) return;
    self->marker_serial = serial;
    self->marker_state = state;
    self->marker_position = GTK_INVALID_LIST_POSITION;
    if (state != GEEZER_PLAYER_STOPPED && !g_strcmp0(self->browser_path, geezer_controller_path(self->controller)) &&
        visible_listing(self) == geezer_controller_listing(self->controller))
        geezer_controller_source_position(self->controller, &self->marker_position);
    if (self->reveal_serial != serial || state == GEEZER_PLAYER_STOPPED) cancel_source_reveal(self);
    g_signal_emit(self, playback_marker_signal, 0);
}

static void factory_setup(GtkSignalListItemFactory *factory, GtkListItem *item, gpointer data)
{
    GtkWidget *box = browser_row_new(GPOINTER_TO_INT(g_object_get_data(G_OBJECT(factory), "grid")), FALSE);
    GtkWidget *check = gtk_check_button_new();
    gtk_widget_set_name(check, "catalogue-select-item");
    gtk_widget_set_tooltip_text(check, "Select this item");
    gtk_accessible_update_property(GTK_ACCESSIBLE(check), GTK_ACCESSIBLE_PROPERTY_LABEL, "Select item", -1);
    gtk_widget_set_valign(check, GTK_ALIGN_START);
    GtkWidget *open = g_object_get_data(G_OBJECT(box), "open");
    if (open) {
        gtk_widget_set_halign(check, GTK_ALIGN_START);
        gtk_widget_set_margin_start(check, 4);
        gtk_widget_set_margin_top(check, 4);
        gtk_widget_add_css_class(check, "selection-check");
        gtk_overlay_add_overlay(GTK_OVERLAY(gtk_widget_get_parent(open)), check);
    } else {
        gtk_box_prepend(GTK_BOX(box), check);
        g_signal_connect_object(data, "playback-marker-changed", G_CALLBACK(update_bound_marker), item, 0);
    }
    g_object_set_data(G_OBJECT(item), "application", data);
    g_object_set_data(G_OBJECT(box), "list-item", item);
    g_object_set_data(G_OBJECT(item), "selection-check", check);
    g_signal_connect_object(check, "toggled", G_CALLBACK(item_selection_toggled), item, 0);
    g_signal_connect_object(item, "notify::selected", G_CALLBACK(item_selection_changed), check, 0);
    g_object_set_data(G_OBJECT(item), "picture", g_object_get_data(G_OBJECT(box), "picture"));
    GtkGesture *click = gtk_gesture_click_new(), *hold = gtk_gesture_long_press_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), GDK_BUTTON_PRIMARY);
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(hold), GDK_BUTTON_PRIMARY);
    gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(click), GTK_PHASE_CAPTURE);
    gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(hold), GTK_PHASE_CAPTURE);
    gtk_event_controller_set_name(GTK_EVENT_CONTROLLER(click), "catalogue-click");
    gtk_event_controller_set_name(GTK_EVENT_CONTROLLER(hold), "catalogue-hold");
    g_signal_connect_object(click, "pressed", G_CALLBACK(catalogue_press), item, 0);
    g_signal_connect_object(click, "released", G_CALLBACK(catalogue_release), item, 0);
    g_signal_connect_object(hold, "pressed", G_CALLBACK(catalogue_hold), item, 0);
    g_signal_connect_object(hold, "cancelled", G_CALLBACK(catalogue_hold_cancelled), item, 0);
    gtk_widget_add_controller(box, GTK_EVENT_CONTROLLER(click));
    gtk_widget_add_controller(box, GTK_EVENT_CONTROLLER(hold));
    gtk_gesture_group(click, hold);
    gtk_list_item_set_child(item, box);
}

static void factory_bind(GtkSignalListItemFactory *factory, GtkListItem *item, gpointer data)
{
    (void)factory;
    GtkWidget *box = gtk_list_item_get_child(item);

    GeezerApplication *self = data;
    g_object_set_data(G_OBJECT(box), "selection-mode", GINT_TO_POINTER(self->selection_mode));
    browser_row_bind(self, box, gtk_list_item_get_item(item), FALSE);
    update_bound_marker(self, item);
    g_object_set_data(G_OBJECT(box), "catalogue-pressed", NULL);
    /* In selection mode the row's content participates in selection rather
     * than starting playback or navigating away from the selected batch. */
    const gchar *buttons[] = {"open", "title-open", "play", "favourite"};
    for (guint i = 0; i < G_N_ELEMENTS(buttons); ++i) {
        GtkWidget *button = g_object_get_data(G_OBJECT(box), buttons[i]);
        if (button) gtk_widget_set_can_target(button, !self->selection_mode);
        if (button) gtk_widget_set_focusable(button, !self->selection_mode);
    }
    if (self->selection_mode) {
        gtk_widget_set_visible(g_object_get_data(G_OBJECT(box), "play"), FALSE);
        gtk_widget_set_visible(g_object_get_data(G_OBJECT(box), "menu"), FALSE);
        GtkWidget *slot = g_object_get_data(G_OBJECT(box), "play-slot");
        if (slot) gtk_widget_set_visible(slot, FALSE);
    }

    GtkCheckButton *check = g_object_get_data(G_OBJECT(item), "selection-check");
    gtk_widget_set_visible(GTK_WIDGET(check), self->selection_mode);
    item_selection_changed(item, NULL, check);
    card_parent_changed(G_OBJECT(box), NULL, NULL);
}

static void factory_unbind(GtkSignalListItemFactory *factory, GtkListItem *item, gpointer data)
{
    (void)factory; (void)data;
    cancel_image(g_object_get_data(G_OBJECT(item), "picture"));
}

static void browser_factory_unbind(GtkSignalListItemFactory *factory, GtkListItem *item, gpointer data)
{
    GeezerApplication *self = data;
    g_queue_remove(&self->cover_items, item);
    GtkWidget *box = gtk_list_item_get_child(item);
    GtkMenuButton *menu = g_object_get_data(G_OBJECT(box), "menu");
    clear_row_menu(menu);
    g_object_set_data(G_OBJECT(box), "browser-row", NULL);
    favourite_button_bind(data, g_object_get_data(G_OBJECT(box), "favourite"), NULL, NULL);
    geezer_caption_set(g_object_get_data(G_OBJECT(box), "subtitle"), NULL, NULL, NULL, NULL, FALSE, FALSE);
    size_group_member(self->album_play_size, g_object_get_data(G_OBJECT(box), "play-slot"), FALSE);
    size_group_member(self->album_tail_size, g_object_get_data(G_OBJECT(box), "tail"), FALSE);
    GtkLabel *number = g_object_get_data(G_OBJECT(box), "track-number");
    if (number) {
        set_label(number, "");
        gtk_widget_set_visible(GTK_WIDGET(number), FALSE);
    }
    g_object_set_data(G_OBJECT(box), "album-row", NULL);
    factory_unbind(factory, item, data);
}

static GtkListItemFactory *factory_new(GeezerApplication *self, gboolean grid)
{
    GtkListItemFactory *factory = gtk_signal_list_item_factory_new();
    g_object_set_data(G_OBJECT(factory), "grid", GINT_TO_POINTER(grid));
    g_signal_connect(factory, "setup", G_CALLBACK(factory_setup), self);
    g_signal_connect(factory, "bind", G_CALLBACK(factory_bind), self);
    g_signal_connect(factory, "unbind", G_CALLBACK(browser_factory_unbind), self);
    return factory;
}

static void show_error(GeezerController *controller, const gchar *message, GeezerApplication *self)
{
    gboolean recents_failed = controller && self->pending_state && self->navigation_backup &&
        !g_strcmp0(self->browser_path, "/recents") && !g_strcmp0(self->pending_state->path, "/recents") &&
        !geezer_controller_browsing(controller);
    if (controller && self->window && self->reveal_serial && !geezer_controller_browsing(controller)) {
        GeezerQueueItem *item = geezer_controller_current(controller);
        guint64 serial = self->reveal_serial;
        self->reveal_serial = 0;
        if (item && item->serial == serial) reveal_queue_item(self);
    }
    if (controller && self->pending_state && self->navigation_backup && !geezer_controller_browsing(controller))
        rollback_navigation(self, TRUE);
    if (self->window) {
        AdwToast *toast = adw_toast_new(message);
        adw_toast_set_timeout(toast, 6);
        adw_toast_overlay_add_toast(self->toasts, toast);
        set_label(self->status, message);
        if (recents_failed) {
            set_label(self->page_notice, "Could not refresh Recents. Showing the previously loaded history.");
            gtk_widget_set_visible(GTK_WIDGET(self->page_notice), TRUE);
        }
    } else if (!self->shutting_down) {
        GNotification *notification = g_notification_new("Geezer needs attention");
        g_notification_set_body(notification, message);
        g_notification_set_default_action(notification, "app.present");
        g_application_send_notification(G_APPLICATION(self), "playback-error", notification);
        g_object_unref(notification);
    }
    /* An explicit refresh may have been deferred during navigation. */
    refresh_visible_library(self);
    if (self->find_limit) local_find_update(self);
    else update_more_button(self);
    update_page_controls(self);
}

void geezer_application_notice(GeezerApplication *self, const gchar *message)
{ show_error(NULL, message, self); }

static void update_back(GeezerApplication *self)
{
    GAction *action = g_action_map_lookup_action(G_ACTION_MAP(self), "back");
    if (action) g_simple_action_set_enabled(G_SIMPLE_ACTION(action), geezer_navigation_can_back(self->navigation));
    action = g_action_map_lookup_action(G_ACTION_MAP(self), "forward");
    if (action) g_simple_action_set_enabled(G_SIMPLE_ACTION(action), geezer_navigation_can_forward(self->navigation));
}

static void rollback_navigation(GeezerApplication *self, gboolean controls)
{
    local_find_close(self);
    g_clear_pointer(&self->pending_state, geezer_page_state_free);
    if (self->navigation_backup) {
        geezer_navigation_free(self->navigation);
        self->navigation = g_steal_pointer(&self->navigation_backup);
    }
    if (controls && self->window) {
        dismiss_suggestions(self);
        const GeezerPageState *state = geezer_navigation_current(self->navigation);
        if (state) sync_search_controls(self, text_or(state->search_text, ""),
                                       MIN(state->search_filter, GEEZER_SEARCH_COUNT - 1));
        /* A failed navigation leaves the previous artist on screen. Its
         * continuation may have been cancelled when the request began. */
        const GeezerListing *listing = visible_listing(self);
        if (listing->kind == GEEZER_ENTITY_ARTIST) {
            update_catalogue_controls(self, listing);
            refresh_discography(self, listing);
            gtk_widget_set_sensitive(GTK_WIDGET(self->artist_switcher), TRUE);
            self->featured_restore = state ? state->featured_count : 0;
            show_artist_pane(self, state ? state->similar_count : 0);
        }
    }
    local_find_update(self);
    update_back(self);
}

static GtkAdjustment *browser_adjustment(GeezerApplication *self)
{
    if (!self->window || !self->content_stack) return NULL;
    GtkWidget *page = gtk_stack_get_visible_child(self->content_stack);
    return GTK_IS_SCROLLED_WINDOW(page) ?
        gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(page)) : NULL;
}

static GtkSelectionModel *browser_selection(GeezerApplication *self)
{
    return self->selection_mode ? GTK_SELECTION_MODEL(self->multi_selection) :
                                  GTK_SELECTION_MODEL(self->selection);
}

static guint first_selected(GtkSelectionModel *selection)
{
    if (!selection) return GTK_INVALID_LIST_POSITION;
    GtkBitset *set = gtk_selection_model_get_selection(selection);
    guint position = gtk_bitset_get_minimum(set);
    gtk_bitset_unref(set);
    return position;
}

static guint provider_position_in(GListModel *model, guint provider)
{
    if (provider != GTK_INVALID_LIST_POSITION) {
        guint n = g_list_model_get_n_items(model);
        for (guint i = 0; i < n; ++i) {
            g_autoptr(GObject) item = g_list_model_get_item(model, i);
            if (((GeezerRow *)item)->position == provider) return i;
        }
    }
    return GTK_INVALID_LIST_POSITION;
}

static gchar *row_selection_key(const GeezerRow *row)
{ return g_strdup_printf("%u:%s", row->occurrence, text_or(row->path, "")); }

static GHashTable *capture_bulk_selection(GeezerApplication *self)
{
    if (!self->selection_mode || !self->multi_selection) return NULL;
    GHashTable *keys = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    GtkBitset *set = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(self->multi_selection));
    GtkBitsetIter iter;
    guint position;
    for (gboolean valid = gtk_bitset_iter_init_first(&iter, set, &position); valid;
         valid = gtk_bitset_iter_next(&iter, &position)) {
        GeezerRow *row = g_list_model_get_item(G_LIST_MODEL(self->display_rows), position);
        if (row) { g_hash_table_add(keys, row_selection_key(row)); g_object_unref(row); }
    }
    gtk_bitset_unref(set);
    return keys;
}

static void restore_bulk_selection(GeezerApplication *self, GHashTable *keys)
{
    if (!keys || !self->selection_mode) return;
    /* A shelf or sort can replace the loaded prefix. Rows no longer on the
     * page are not hidden Find selections and must not survive for queuing. */
    if (self->find_hidden && !gtk_bitset_is_empty(self->find_hidden)) {
        g_autoptr(GtkBitset) members = gtk_bitset_new_empty();
        guint n = g_list_model_get_n_items(G_LIST_MODEL(self->rows));
        for (guint i = 0; i < n; ++i) {
            g_autoptr(GObject) item = g_list_model_get_item(G_LIST_MODEL(self->rows), i);
            gtk_bitset_add(members, ((GeezerRow *)item)->position);
        }
        gtk_bitset_intersect(self->find_hidden, members);
    }
    GtkBitset *selected = gtk_bitset_new_empty();
    guint count = g_list_model_get_n_items(G_LIST_MODEL(self->display_rows));
    for (guint i = 0; i < count; ++i) {
        GeezerRow *row = g_list_model_get_item(G_LIST_MODEL(self->display_rows), i);
        gchar *key = row_selection_key(row);
        if (g_hash_table_contains(keys, key)) gtk_bitset_add(selected, i);
        g_free(key); g_object_unref(row);
    }
    GtkBitset *mask = gtk_bitset_new_range(0, count);
    gboolean changing = self->changing_selection;
    self->changing_selection = TRUE;
    gtk_selection_model_set_selection(GTK_SELECTION_MODEL(self->multi_selection), selected, mask);
    self->changing_selection = changing;
    gtk_bitset_unref(mask); gtk_bitset_unref(selected);
}

static GeezerPageState *snapshot_page(GeezerApplication *self, gboolean for_history)
{
    GeezerPageState *state = geezer_page_state_new(text_or(self->browser_path, "/"));
    state->search_text = g_strdup(self->search ? gtk_editable_get_text(GTK_EDITABLE(self->search)) : "");
    state->search_filter = self->search_filter;
    state->catalogue_sort = self->catalogue_sort;
    state->playlist_filter = self->playlist_filter;
    /* A draft in the entry must not replace the query of a saved results page. */
    gchar *query = NULL;
    GeezerSearchFilter filter;
    if (geezer_search_parse_route(state->path, &query, &filter)) {
        g_free(state->search_text);
        state->search_text = query;
        state->search_filter = filter;
    }
    state->top_tracks_expanded = self->top_tracks_expanded;
    const GeezerListing *listing = visible_listing(self);
    state->loaded_count = self->browse_prefix ? self->browse_prefix : geezer_listing_loaded_count(listing);
    if (listing->kind == GEEZER_ENTITY_ARTIST) state->releases_count = MIN(self->release_browse, listing->releases_length);
    state->artist_pane = self->artist_pane;
    if (self->artist_pane == GEEZER_ARTIST_SIMILAR) state->similar_count = MIN(self->similar_browse, self->pane_cards.count);
    state->featured_expanded = self->featured_expander && gtk_expander_get_expanded(self->featured_expander);
    if (state->featured_expanded) {
        const GeezerListing *featured = geezer_controller_featured_releases(self->controller);
        state->featured_count = MAX(featured ? MIN(featured->length, self->featured_browse) : 0, self->featured_restore);
    }
    state->release_order = listing->kind == GEEZER_ENTITY_ARTIST ? listing->release_order : GEEZER_RELEASE_ORDER_RANK;
    GtkAdjustment *adjustment = browser_adjustment(self);
    state->scroll = adjustment ? gtk_adjustment_get_value(adjustment) : 0;
    if (self->scroll_state && !g_strcmp0(self->scroll_state->path, state->path))
        state->scroll = self->scroll_state->scroll;
    guint position = first_selected(browser_selection(self));
    GListModel *model = G_LIST_MODEL(self->display_rows);
    /* Back returns to the collection, not to a pixel offset in a temporary filter. */
    if (for_history && self->find_hidden) {
        state->scroll = self->find_scroll;
        if (!self->selection_mode) {
            model = G_LIST_MODEL(self->rows);
            position = provider_position_in(model, self->find_single);
        }
    }
    GeezerRow *selected = model ? g_list_model_get_item(model, position) : NULL;
    if (selected && selected->path) {
        state->selected_path = g_strdup(selected->path);
        state->selected_occurrence = selected->occurrence;
    }
    g_clear_object(&selected);
    return state;
}

static void save_page_state(GeezerApplication *self)
{
    const GeezerPageState *current = geezer_navigation_current(self->navigation);
    if (!self->window || !self->rows || !current ||
        g_strcmp0(current->path, self->browser_path) || self->pending_state) return;
    GeezerPageState *state = snapshot_page(self, TRUE);
    geezer_navigation_update_current(self->navigation, state);
    geezer_page_state_free(state);
}

static void cancel_page_restore(GeezerApplication *self)
{
    if (self->restore_source) { g_source_remove(self->restore_source); self->restore_source = 0; }
    g_clear_pointer(&self->scroll_state, geezer_page_state_free);
}

static gboolean restore_scroll(gpointer data)
{
    GeezerApplication *self = data;
    GtkAdjustment *adjustment = browser_adjustment(self);
    if (!self->scroll_state || !adjustment ||
        g_strcmp0(self->scroll_state->path, self->browser_path)) goto finished;
    gdouble maximum = MAX(0., gtk_adjustment_get_upper(adjustment) - gtk_adjustment_get_page_size(adjustment));
    ++self->restore_attempts;
    /* Wait for the new layout. If live results became shorter, eventually
     * clamp to their available range instead of retaining a retry forever. */
    if (maximum + 1 < self->scroll_state->scroll && self->restore_attempts < 20)
        return G_SOURCE_CONTINUE;
    gtk_adjustment_set_value(adjustment, MIN(self->scroll_state->scroll, maximum));
    if (self->restore_attempts < 2) return G_SOURCE_CONTINUE;
finished:
    self->restore_source = 0;
    g_clear_pointer(&self->scroll_state, geezer_page_state_free);
    queue_browser_viewport(self);
    return G_SOURCE_REMOVE;
}

static void restore_browser_scroll(GeezerApplication *self, gdouble scroll)
{
    cancel_page_restore(self);
    self->scroll_state = geezer_page_state_new(self->browser_path);
    self->scroll_state->scroll = scroll;
    self->restore_attempts = 0;
    /* A restored tab may still contain only its loading label. Its delivery
     * starts the layout timer; do not clamp the saved offset to an empty page. */
    if (!scroll || !geezer_controller_artist_pane_loading(self->controller, visible_artist_read(self)))
        self->restore_source = g_timeout_add(16, restore_scroll, self);
}

static void restore_page_view(GeezerApplication *self, const GeezerPageState *state)
{
    if (!self->window || !state) return;
    if (self->selection) {
        gtk_single_selection_set_selected(self->selection, GTK_INVALID_LIST_POSITION);
        for (guint i = 0; state->selected_path && i < g_list_model_get_n_items(G_LIST_MODEL(self->display_rows)); ++i) {
            GeezerRow *row = g_list_model_get_item(G_LIST_MODEL(self->display_rows), i);
            gboolean match = !g_strcmp0(row->path, state->selected_path) &&
                             row->occurrence == state->selected_occurrence;
            g_object_unref(row);
            if (match) {
                gtk_single_selection_set_selected(self->selection, i);
                break;
            }
        }
    }
    restore_browser_scroll(self, state->scroll);
}

static gboolean same_artist(const gchar *left, const gchar *right)
{
    if (!left || !right || !g_str_has_prefix(left, "/artist/") || !g_str_has_prefix(right, "/artist/")) return FALSE;
    gsize a = strcspn(left + 8, "/?"), b = strcspn(right + 8, "/?");
    return a && a == b && !strncmp(left + 8, right + 8, a);
}

static guint library_mask(const gchar *path)
{
    if (!g_strcmp0(path, "/loved")) return 1u;
    if (!g_strcmp0(path, "/albums")) return 2u;
    if (!g_strcmp0(path, "/artists")) return 4u;
    return 0;
}

/* A local prefix change can publish synchronously. The caller owns the one
 * render (chip activation) or is about to dispatch the actual page restore. */
static void set_playlist_prefix(GeezerApplication *self, GeezerPlaylistGroup group, GeezerCatalogueSort sort)
{
    self->setting_playlist_prefix = TRUE;
    geezer_controller_set_playlist_view(self->controller, group, sort);
    self->setting_playlist_prefix = FALSE;
}

static void load_navigation_state(GeezerApplication *self, const GeezerPageState *state, guint64 reveal_serial)
{
    /* Copy before clearing callbacks or updating history; state may be borrowed. */
    GeezerPageState *copy = geezer_page_state_copy(state);
    /* This request starts at page zero and fulfils an explicit refresh for
     * this section. Membership edits alone keep the visible listing intact. */
    self->library_refresh_pending &= ~library_mask(copy->path);
    local_find_close(self);
    set_selection_mode(self, FALSE);
    cancel_page_restore(self);
    g_clear_pointer(&self->pending_state, geezer_page_state_free);
    self->pending_state = copy;
    local_find_update(self);
    self->reveal_serial = reveal_serial;
    const GeezerQueueItem *item = geezer_controller_current(self->controller);
    if (item && item->serial == reveal_serial) {
        self->reveal_min_length = (gsize)item->source_position + 1;
        copy->loaded_count = MAX(copy->loaded_count, self->reveal_min_length);
    }
    dismiss_suggestions(self);
    sync_search_controls(self, text_or(copy->search_text, ""), MIN(copy->search_filter, GEEZER_SEARCH_COUNT - 1));
    if (self->window) {
        if (!reveal_serial) set_label(self->status, "Loading…");
        if (visible_listing(self)->kind == GEEZER_ENTITY_ARTIST) {
            gtk_widget_set_sensitive(GTK_WIDGET(self->sort_dropdown), FALSE);
            gtk_widget_set_sensitive(GTK_WIDGET(self->artist_switcher), FALSE);
        }
    }
#ifdef GEEZER_TESTING
    g_autoptr(GVariant) target = g_variant_ref_sink(g_variant_new("(sttu)", copy->path,
        (guint64)copy->loaded_count, (guint64)copy->releases_count, (guint)copy->release_order));
    if (!dispatched_for_test(self, "load-page", target))
#endif
    {
        if (!strcmp(copy->path, "/playlists"))
            set_playlist_prefix(self, copy->playlist_filter, copy->catalogue_sort);
        if (self->pending_state == copy && !self->shutting_down && !self->quit_pending)
            geezer_controller_restore_ordered(self->controller, copy->path, copy->loaded_count,
                                              copy->releases_count, copy->release_order);
    }
    update_back(self);
    update_page_controls(self);
}

static gboolean page_controls_idle(GeezerApplication *self)
{
    return self->window && self->controller && !self->shutting_down && !self->quit_pending &&
        !self->pending_state && !geezer_controller_browsing(self->controller);
}

static void update_page_controls(GeezerApplication *self)
{
    gboolean idle = page_controls_idle(self);
    gboolean visible = self->window && !g_strcmp0(self->browser_path, "/recents");
    gboolean enabled = visible && idle && !self->selection_mode;
    GAction *action = g_action_map_lookup_action(G_ACTION_MAP(self), "refresh-recents");
    if (action) g_simple_action_set_enabled(G_SIMPLE_ACTION(action), enabled);
    if (self->recents_refresh) {
        gtk_widget_set_visible(self->recents_refresh, visible);
        gtk_widget_set_sensitive(self->recents_refresh, enabled);
    }
    if (self->playlist_filters) gtk_widget_set_sensitive(self->playlist_filters, idle);
    action = g_action_map_lookup_action(G_ACTION_MAP(self), "playlist-create");
    if (action) g_simple_action_set_enabled(G_SIMPLE_ACTION(action), idle && !self->selection_mode &&
        !g_strcmp0(self->browser_path, "/playlists") && !self->playlist_write_pending &&
        geezer_controller_authenticated(self->controller));
}

static void refresh_snapshot(GeezerApplication *self)
{
    if (!self->controller || self->shutting_down || self->quit_pending ||
        self->selection_mode || self->pending_state || geezer_controller_browsing(self->controller)) return;
    /* A playlist edit can finish in the background. In that case the last
     * window already saved the checkpoint before releasing its widgets. */
    save_page_state(self);
    const GeezerPageState *state = geezer_navigation_current(self->navigation);
    if (!state || g_strcmp0(state->path, self->browser_path)) return;
    if (!self->navigation_backup) self->navigation_backup = geezer_navigation_copy(self->navigation);
    load_navigation_state(self, state, 0);
}

static void action_refresh_recents(GSimpleAction *action, GVariant *parameter, gpointer data)
{
    (void)action; (void)parameter;
    GeezerApplication *self = data;
    if (!g_strcmp0(self->browser_path, "/recents")) refresh_snapshot(self);
}

static void refresh_visible_library(GeezerApplication *self)
{
    if (self->shutting_down || !self->window || self->selection_mode || self->pending_state ||
        geezer_controller_browsing(self->controller) || favourites_refreshing(self) ||
        !(self->library_refresh_pending & library_mask(self->browser_path))) return;
    refresh_snapshot(self);
}

static void navigate_to(GeezerApplication *self, const gchar *path, guint64 reveal_serial)
{
    if (!self->controller || !path || !*path || self->shutting_down) return;
    gchar *destination = geezer_controller_collection_path(path), *query = NULL;
    if (!reveal_serial) cancel_source_reveal(self);
    GeezerSearchFilter filter = self->search_filter;
    gboolean search = geezer_search_parse_route(destination, &query, &filter);
    if (search && !*query) {
        dismiss_suggestions(self);
        sync_search_controls(self, "", filter);
        if (self->search) gtk_widget_grab_focus(GTK_WIDGET(self->search));
        g_free(query); g_free(destination);
        return;
    }
    /* A repeated sidebar/menu activation must obey the same busy guard as
     * Refresh. It can still leave a different pending destination. */
    gboolean refreshable = !strcmp(destination, "/recents") || !strcmp(destination, "/") || !strcmp(destination, "/playlists");
    if (refreshable && self->pending_state && !g_strcmp0(self->pending_state->path, destination)) {
        g_free(query); g_free(destination);
        return;
    }
    const GeezerPageState *current = geezer_navigation_current(self->navigation);
    if (current && !g_strcmp0(current->path, destination) &&
        !g_strcmp0(self->browser_path, destination) && !self->pending_state && !geezer_controller_browsing(self->controller)) {
        dismiss_suggestions(self);
        if (search) sync_search_controls(self, query, filter);
        if (refreshable) refresh_snapshot(self);
        g_free(query); g_free(destination);
        return;
    }
    /* An uncompleted destination is not a new branch point. Keep the last
     * successfully displayed history until this replacement actually loads. */
    if (self->navigation_backup) rollback_navigation(self, FALSE);
    save_page_state(self);
    self->navigation_backup = geezer_navigation_copy(self->navigation);
    gboolean related = same_artist(self->browser_path, destination);
    gboolean added = geezer_navigation_visit(self->navigation, destination);
    if (added) {
        GeezerPageState state = {.path=destination,
            .search_text=search ? query : self->search ? (gchar *)gtk_editable_get_text(GTK_EDITABLE(self->search)) : "",
            .search_filter=filter,
            .catalogue_sort=GEEZER_CATALOGUE_SORT_PROVIDER,
            .top_tracks_expanded=related && self->top_tracks_expanded};
        geezer_navigation_update_current(self->navigation, &state);
    }
    load_navigation_state(self, geezer_navigation_current(self->navigation), reveal_serial);
    g_free(query); g_free(destination);
}

static void navigate(GeezerApplication *self, const gchar *path)
{ navigate_to(self, path, 0); }

static gboolean dispatched_for_test(GeezerApplication *self, const gchar *name, GVariant *target)
{
#ifdef GEEZER_TESTING
    if (self->test_action_sink) return self->test_action_sink(self, name, target, self->test_action_data);
#else
    (void)self; (void)name; (void)target;
#endif
    return FALSE;
}

static void action_favourite(GSimpleAction *action, GVariant *parameter, gpointer data)
{
    (void)action;
    GeezerApplication *self = data;
    if (self->shutting_down || !self->controller || !favourites_available(self)) return;
    const gchar *path;
    gboolean desired;
    g_variant_get(parameter, "(&sb)", &path, &desired);
    gchar *canonical = geezer_service_favourite_path(path);
    if (!canonical) return;
    GeezerFavouriteState state = favourite_state(self, canonical);
    if (state != GEEZER_FAVOURITE_UNKNOWN && !favourite_pending(self, canonical) &&
        !favourites_refreshing(self) && (state == GEEZER_FAVOURITE_YES) != desired) {
#ifdef GEEZER_TESTING
        g_autoptr(GVariant) target = g_variant_ref_sink(g_variant_new("(sb)", canonical, desired));
        if (!dispatched_for_test(self, "favourite", target))
#endif
            geezer_controller_set_favourite(self->controller, canonical, desired);
    }
    g_free(canonical);
}

static void playlist_notice(GeezerApplication *self, const gchar *message)
{
    if (self->window && !self->quit_pending && !self->shutting_down)
        adw_toast_overlay_add_toast(self->toasts, adw_toast_new(message));
}

static GMenu *reset_playlist_choices(GtkWidget *popup, const gchar *placeholder)
{
    GMenu *choices = g_object_get_data(G_OBJECT(popup), "choices");
    g_menu_remove_all(choices);
    if (placeholder) g_menu_append(choices, placeholder, NULL);
    return choices;
}

static gboolean clear_playlist_menu(gpointer data)
{
    GeezerApplication *self = data;
    g_clear_handle_id(&self->playlist_close_idle, g_source_remove);
    if (self->playlist_popup) reset_playlist_choices(self->playlist_popup, NULL);
    g_clear_object(&self->playlist_popup);
    return G_SOURCE_REMOVE;
}

static void playlist_menu_closed(GtkWidget *popup, GeezerApplication *self)
{
    /* GTK pops down a menu before dispatching its selected action. Retire the
     * targets after that dispatch, but ignore late read results immediately. */
    if (popup == self->playlist_popup && !self->playlist_close_idle)
        self->playlist_close_idle = g_idle_add_full(G_PRIORITY_HIGH, clear_playlist_menu, self, NULL);
}

/* Disable every management entry point while the shared playlist writer is busy.
 * The active account owns the write even when its window is closed. */
static PlaylistWriteState set_playlist_writing(GeezerApplication *self, PlaylistWriteState busy)
{
    PlaylistWriteState observed = self->playlist_write_pending;
    self->playlist_write_pending = busy;
    GAction *manage = g_action_map_lookup_action(G_ACTION_MAP(self), "playlist-manage");
    if (manage) g_simple_action_set_enabled(G_SIMPLE_ACTION(manage), !busy);
    if (self->playlist_popup) g_simple_action_set_enabled(g_object_get_data(G_OBJECT(self->playlist_popup), "create"), !busy);
    refresh_queue_actions(self);
    update_page_controls(self);
    return observed;
}

static void playlist_name_changed(GtkEditable *entry, AdwAlertDialog *dialog)
{
    const gchar *name = gtk_editable_get_text(entry);
    while (*name && g_unichar_isspace(g_utf8_get_char(name))) name = g_utf8_next_char(name);
    adw_alert_dialog_set_response_enabled(dialog, "create", *name != '\0');
}

static void create_playlist_response(AdwAlertDialog *dialog, const gchar *response, GeezerApplication *self)
{
    if (self->create_playlist_dialog != dialog) return;
    g_clear_weak_pointer(&self->create_playlist_dialog);
    if (strcmp(response, "create") || !adw_alert_dialog_get_response_enabled(dialog, "create") ||
        !self->window || self->quit_pending || self->shutting_down || !geezer_controller_authenticated(self->controller)) return;
    const gchar *title = gtk_editable_get_text(g_object_get_data(G_OBJECT(dialog), "name"));
    const gchar *description = gtk_editable_get_text(g_object_get_data(G_OBJECT(dialog), "description"));
    GeezerPlaylistVisibility visibility = adw_combo_row_get_selected(g_object_get_data(G_OBJECT(dialog), "visibility"));
    const gchar *track = g_object_get_data(G_OBJECT(dialog), "track");
    const GeezerQueuePlaylist *queue = g_object_get_data(G_OBJECT(dialog), "queue");
    gboolean started = queue ? geezer_controller_save_queue_playlist(self->controller, queue, title, description, visibility) :
        geezer_controller_create_playlist(self->controller, title, description, visibility, track);
    if (started) set_playlist_writing(self, queue ? PLAYLIST_SAVING_QUEUE : PLAYLIST_WRITING);
    else playlist_notice(self, "Could not start playlist creation. Check your account and try again when the current request finishes.");
}

static void show_create_playlist(GeezerApplication *self, const gchar *track, gboolean from_queue)
{
    if (!self->window || self->quit_pending || self->shutting_down || !geezer_controller_authenticated(self->controller) ||
        adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(self->window))) return;
    if (self->playlist_write_pending) { playlist_notice(self, "A playlist change is already in progress."); return; }
    g_autoptr(GeezerQueuePlaylist) queue = NULL;
    g_autofree gchar *summary = NULL;
    if (from_queue) {
        guint count, repeats;
        g_autoptr(GError) error = NULL;
        queue = geezer_controller_queue_playlist(self->controller, &count, &repeats, &error);
        if (!queue) { playlist_notice(self, error->message); return; }
        if (!self->window || self->quit_pending || self->shutting_down) return;
        const gchar *unit = count == 1 ? "track" : "tracks";
        summary = repeats ? g_strdup_printf("%u %s · %u %s will be skipped.", count, unit, repeats, repeats == 1 ? "repeat" : "repeats") :
            g_strdup_printf("%u %s", count, unit);
    }
    AdwAlertDialog *dialog = ADW_ALERT_DIALOG(adw_alert_dialog_new(from_queue ? "Save Queue as Playlist" : "Create playlist", summary));
    if (queue) g_object_set_data_full(G_OBJECT(dialog), "queue", g_steal_pointer(&queue), (GDestroyNotify)geezer_queue_playlist_free);
    GtkWidget *group = adw_preferences_group_new();
    GtkWidget *name = g_object_new(ADW_TYPE_ENTRY_ROW, "title", "Name", NULL);
    GtkWidget *description = g_object_new(ADW_TYPE_ENTRY_ROW, "title", "Description (optional)", NULL);
    const gchar *labels[] = {[GEEZER_PLAYLIST_PUBLIC] = "Public", [GEEZER_PLAYLIST_PRIVATE] = "Private",
                             [GEEZER_PLAYLIST_COLLABORATIVE] = "Public collaborative", NULL};
    g_autoptr(GtkStringList) choices = gtk_string_list_new(labels);
    GtkWidget *visibility = g_object_new(ADW_TYPE_COMBO_ROW, "title", "Visibility", "model", choices, NULL);
    adw_combo_row_set_selected(ADW_COMBO_ROW(visibility), from_queue ? GEEZER_PLAYLIST_PRIVATE : GEEZER_PLAYLIST_PUBLIC);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), name);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), description);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), visibility);
    adw_alert_dialog_set_extra_child(dialog, group);
    adw_alert_dialog_add_responses(dialog, "cancel", "Cancel", "create", track ? "Create and add track" : "Create", NULL);
    adw_alert_dialog_set_close_response(dialog, "cancel");
    adw_alert_dialog_set_response_appearance(dialog, "create", ADW_RESPONSE_SUGGESTED);
    adw_dialog_set_focus(ADW_DIALOG(dialog), name);
    g_object_set_data(G_OBJECT(dialog), "name", name);
    g_object_set_data(G_OBJECT(dialog), "description", description);
    g_object_set_data(G_OBJECT(dialog), "visibility", visibility);
    g_object_set_data_full(G_OBJECT(dialog), "track", g_strdup(track), g_free);
    playlist_name_changed(GTK_EDITABLE(name), dialog);
    g_signal_connect_object(name, "changed", G_CALLBACK(playlist_name_changed), dialog, 0);
    g_signal_connect_object(dialog, "response", G_CALLBACK(create_playlist_response), self, 0);
    g_set_weak_pointer(&self->create_playlist_dialog, dialog);
    adw_dialog_present(ADW_DIALOG(dialog), GTK_WIDGET(self->window));
}

static void action_playlist_create(GSimpleAction *action G_GNUC_UNUSED, GVariant *parameter G_GNUC_UNUSED, gpointer data)
{ show_create_playlist(data, NULL, FALSE); }

static void edit_playlist(GeezerApplication *self, const gchar *playlist, const gchar *track, gboolean add)
{
    if (geezer_controller_edit_playlist_track(self->controller, playlist, track, add))
        set_playlist_writing(self, PLAYLIST_WRITING);
    else playlist_notice(self, "Could not start the edit. Check your account and try again when the current request finishes.");
}

static void update_playlist_commands(GeezerApplication *self, gboolean ensure_status)
{
    if (!self->window || !self->detail_delete || self->quit_pending || self->shutting_down) return;
    GMenu *menu = self->playlist_commands;
    if (menu) g_menu_remove_all(menu);
    const GeezerListing *page = geezer_controller_listing(self->controller);
    const gchar *path = self->browser_path, *label = NULL;
    if (page->search_all || (path && g_str_has_prefix(path, "/search/playlist?")) || !g_strcmp0(path, "/playlists"))
        update_favourite_tree(self, page->search_all ? self->search_sections : GTK_WIDGET(self->browser_grid));
    GeezerPlaylistAction action = GEEZER_PLAYLIST_DELETE;
    if (menu && page->kind == GEEZER_ENTITY_PLAYLIST && path && !g_strcmp0(path, geezer_controller_path(self->controller))) {
        if (page->playlist_owned) label = "Delete Playlist…";
        else if (page->playlist_foreign) {
            if (ensure_status && !self->pending_state && !geezer_controller_playlists(self->controller))
                self->playlist_status_failed = !geezer_controller_ensure_playlists(self->controller);
            GeezerFavouriteState state = geezer_controller_playlist_follow_state(self->controller, path);
            if (state == GEEZER_FAVOURITE_UNKNOWN)
                g_menu_append(menu, self->playlist_status_failed || geezer_controller_playlists(self->controller) ?
                    "Follow status unavailable" : "Checking follow status…", NULL);
            else {
                action = state == GEEZER_FAVOURITE_YES ? GEEZER_PLAYLIST_UNFOLLOW : GEEZER_PLAYLIST_FOLLOW;
                label = action == GEEZER_PLAYLIST_UNFOLLOW ? "Unfollow Playlist" : "Follow Playlist";
            }
        }
    }
    g_autoptr(GVariant) target = label ? g_variant_ref_sink(g_variant_new("(tsi)", self->listing_revision, path, (gint)action)) : NULL;
    if (label) menu_action(menu, label, "app.playlist-manage", target);
    gboolean show = label && action != GEEZER_PLAYLIST_FOLLOW;
    if (show) {
        gtk_button_set_label(GTK_BUTTON(self->detail_delete), label);
        gtk_widget_set_name(self->detail_delete, action == GEEZER_PLAYLIST_DELETE ? "detail-playlist-delete" : "detail-playlist-unfollow");
    }
    set_target(self->detail_delete, show ? "app.playlist-manage" : NULL, show ? target : NULL);
    gtk_widget_set_visible(self->detail_delete, show);
    gtk_widget_set_visible(gtk_widget_get_parent(self->detail_delete), show);
}

static void detail_menu_opened(GtkMenuButton *button, GParamSpec *pspec G_GNUC_UNUSED, GeezerApplication *self)
{
    if (self->playlist_commands && gtk_menu_button_get_active(button) &&
        geezer_controller_listing(self->controller)->playlist_foreign && !geezer_controller_playlists(self->controller)) {
        update_playlist_commands(self, TRUE);
    }
}

static void playlists_changed(GeezerController *controller, GeezerApplication *self)
{
    self->playlist_status_failed = FALSE;
    update_playlist_commands(self, FALSE);
    if (!self->playlist_popup || self->playlist_close_idle) return;
    const GeezerListing *listing = geezer_controller_playlists(controller);
    GMenu *choices = reset_playlist_choices(self->playlist_popup, listing ? NULL : "Loading playlists…");
    if (!listing) return;
    for (gsize i = 0; i < listing->length; ++i) {
        const GeezerEntry *entry = &listing->entries[i];
        if (entry->playlist_owned) menu_action(choices, entry->title, "playlist.add", g_variant_new_string(entry->path));
    }
    if (!g_menu_model_get_n_items(G_MENU_MODEL(choices))) g_menu_append(choices, "No editable playlists found.", NULL);
}

static void playlist_action(GSimpleAction *action, GVariant *value, gpointer popup)
{
    GtkRoot *root = gtk_widget_get_root(popup);
    if (!GTK_IS_WINDOW(root)) return;
    GeezerApplication *self = GEEZER_APPLICATION(gtk_window_get_application(GTK_WINDOW(root)));
    if (!self || self->window != GTK_WINDOW(root) || self->quit_pending || self->shutting_down) return;
    const gchar *track = g_object_get_data(popup, "track");
    if (!value || g_variant_is_of_type(value, G_VARIANT_TYPE_STRING)) {
        if (self->playlist_popup != popup) return;
        if (value) edit_playlist(self, g_variant_get_string(value, NULL), track, TRUE);
        else show_create_playlist(self, track, FALSE);
        clear_playlist_menu(self);
        return;
    }
    g_simple_action_set_state(action, value);
    if (!g_variant_get_boolean(value)) { playlist_menu_closed(popup, self); return; }
    if (popup == self->playlist_popup && !self->playlist_close_idle) return;
    clear_playlist_menu(self);
    gboolean connected = geezer_controller_ensure_playlists(self->controller);
    GSimpleAction *create = g_object_get_data(popup, "create");
    g_simple_action_set_enabled(create, connected && !self->playlist_write_pending);
    if (connected) {
        self->playlist_popup = g_object_ref(popup);
        playlists_changed(self->controller, self);
    } else reset_playlist_choices(popup, "Connect your Deezer account first.");
}

static void set_track_menu(GeezerApplication *self, GtkMenuButton *button, GMenu *menu,
                           const gchar *track, const gchar *owned_playlist)
{
    if (!track || !g_str_has_prefix(track, "/track/")) {
        gtk_menu_button_set_menu_model(button, G_MENU_MODEL(menu));
        return;
    }
    GMenu *choices = g_menu_new();
    g_autoptr(GMenu) submenu = g_menu_new(), create = g_menu_new();
    g_menu_append(create, "New playlist", "playlist.create");
    g_menu_append_section(submenu, NULL, G_MENU_MODEL(choices));
    g_menu_append_section(submenu, NULL, G_MENU_MODEL(create));
    g_autoptr(GMenuItem) item = g_menu_item_new_submenu("Add to Playlist", G_MENU_MODEL(submenu));
    g_menu_item_set_attribute(item, "submenu-action", "s", "playlist.open");
    g_menu_append_item(menu, item);
    if (owned_playlist) menu_action(menu, "Remove from This Playlist", "app.playlist-remove",
                                   g_variant_new("(ss)", owned_playlist, track));
    GtkWidget *popup = gtk_popover_menu_new_from_model_full(menu_with_link(menu, track), GTK_POPOVER_MENU_NESTED);
    g_object_set_data_full(G_OBJECT(popup), "choices", choices, g_object_unref);
    g_object_set_data_full(G_OBJECT(popup), "track", g_strdup(track), g_free);
    static const GActionEntry actions[] = {{.name="open", .state="false", .change_state=playlist_action},
                                           {.name="add", .parameter_type="s", .activate=playlist_action},
                                           {.name="create", .activate=playlist_action}};
    g_autoptr(GSimpleActionGroup) group = g_simple_action_group_new();
    g_action_map_add_action_entries(G_ACTION_MAP(group), actions, G_N_ELEMENTS(actions), popup);
    g_object_set_data(G_OBJECT(popup), "create", g_action_map_lookup_action(G_ACTION_MAP(group), "create"));
    gtk_widget_insert_action_group(popup, "playlist", G_ACTION_GROUP(group));
    g_signal_connect_object(popup, "unmap", G_CALLBACK(playlist_menu_closed), self, 0);
    gtk_accessible_update_relation(GTK_ACCESSIBLE(popup), GTK_ACCESSIBLE_RELATION_LABELLED_BY, button, NULL, -1);
    gtk_menu_button_set_popover(button, popup);
}

static void playlists_error(GeezerController *controller, const gchar *message, GeezerApplication *self)
{
    self->playlist_status_failed = TRUE;
    update_playlist_commands(self, FALSE);
    if (!geezer_controller_playlists(controller)) {
        if (self->playlist_popup && !self->playlist_close_idle) reset_playlist_choices(self->playlist_popup, message);
    } else if (!self->pending_state && !g_strcmp0(self->browser_path, "/playlists"))
        playlist_notice(self, "Could not refresh My Playlists. Showing the previous list.");
}

static void action_playlist_remove(GSimpleAction *action G_GNUC_UNUSED, GVariant *parameter, gpointer data)
{
    GeezerApplication *self = data;
    if (!self->window || self->quit_pending || self->shutting_down) return;
    const gchar *playlist, *track;
    g_variant_get(parameter, "(&s&s)", &playlist, &track);
    const GeezerListing *listing = geezer_controller_listing(self->controller);
    if (listing->playlist_owned && !self->pending_state &&
        !geezer_controller_browsing(self->controller) && !g_strcmp0(playlist, self->browser_path) &&
        !g_strcmp0(playlist, geezer_controller_path(self->controller))) {
        for (gsize i = 0; i < listing->length; ++i)
            if (listing->entries[i].kind == GEEZER_ENTITY_TRACK && !g_strcmp0(listing->entries[i].path, track)) {
                edit_playlist(self, playlist, track, FALSE);
                return;
            }
    }
    playlist_notice(self, "Open the track menu in a playlist you own to remove it.");
}

static void playlist_error(GeezerController *controller, const gchar *message, GeezerApplication *self)
{
    if (set_playlist_writing(self, PLAYLIST_IDLE)) playlist_notice(self, message);
    if (geezer_controller_listing(controller)->edited) local_find_update(self);
}

static void playlist_edited(GeezerController *controller, const gchar *playlist, gboolean add, GeezerApplication *self)
{
    if (!set_playlist_writing(self, PLAYLIST_IDLE)) return;
    playlist_notice(self, add ? "Track added to playlist." : "Track removed from playlist.");
    local_find_update(self);
    if (!g_strcmp0(playlist, self->browser_path) && !g_strcmp0(playlist, geezer_controller_path(controller)))
        refresh_snapshot(self);
}

static void confirm_playlist_delete(AdwAlertDialog *dialog, const gchar *response, GeezerApplication *self);

static void manage_target(GeezerApplication *self, GVariant *target, gboolean confirmed)
{
    guint64 revision;
    const gchar *path;
    gint action;
    g_variant_get(target, "(t&si)", &revision, &path, &action);
    if (!self->window || self->quit_pending || self->shutting_down || self->pending_state || self->selection_mode ||
        self->listing_revision != revision || g_strcmp0(self->browser_path, geezer_controller_path(self->controller)) ||
        geezer_controller_browsing(self->controller)) return;
    if (action == GEEZER_PLAYLIST_DELETE && !confirmed) {
        const gchar *title = geezer_controller_deletable_playlist(self->controller, path);
        if (!title || adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(self->window))) return;
        g_autofree gchar *heading = g_strdup_printf("Delete “%s”?", text_or(title, path));
        AdwAlertDialog *dialog = ADW_ALERT_DIALOG(adw_alert_dialog_new(heading, "This deletes the playlist from Deezer, not just from your library."));
        adw_alert_dialog_add_responses(dialog, "cancel", "Cancel", "delete", "Delete Playlist", NULL);
        adw_alert_dialog_set_default_response(dialog, "cancel");
        adw_alert_dialog_set_close_response(dialog, "cancel");
        adw_alert_dialog_set_response_appearance(dialog, "delete", ADW_RESPONSE_DESTRUCTIVE);
        g_object_set_data_full(G_OBJECT(dialog), "target", g_variant_ref(target), (GDestroyNotify)g_variant_unref);
        g_signal_connect_object(dialog, "response::delete", G_CALLBACK(confirm_playlist_delete), self, 0);
        adw_dialog_present(ADW_DIALOG(dialog), GTK_WIDGET(self->window));
    } else if (geezer_controller_manage_playlist(self->controller, path, action)) set_playlist_writing(self, PLAYLIST_WRITING);
    else playlist_notice(self, "Could not start the playlist change. Check its current status and try again.");
}

static void confirm_playlist_delete(AdwAlertDialog *dialog, const gchar *response G_GNUC_UNUSED, GeezerApplication *self)
{
    /* Confirmation belongs to the captured page, not to whatever is open now. */
    manage_target(self, g_object_get_data(G_OBJECT(dialog), "target"), TRUE);
}

static void action_playlist_manage(GSimpleAction *action G_GNUC_UNUSED, GVariant *target, gpointer data)
{ manage_target(data, target, FALSE); }

static void playlist_managed(GeezerController *controller, const gchar *path, gint action, GeezerApplication *self)
{
    PlaylistWriteState pending = set_playlist_writing(self, PLAYLIST_IDLE);
    if (!pending) return;
    playlist_notice(self, pending == PLAYLIST_SAVING_QUEUE ? "Playlist created and tracks verified." :
                    action == GEEZER_PLAYLIST_CREATE ? "Playlist created on Deezer." :
                    action == GEEZER_PLAYLIST_DELETE ? "Playlist deleted." :
                    action == GEEZER_PLAYLIST_FOLLOW ? "Playlist added to your library." : "Playlist removed from your library.");
    if (action == GEEZER_PLAYLIST_DELETE && !self->pending_state && !g_strcmp0(path, self->browser_path) &&
        !g_strcmp0(path, geezer_controller_path(controller))) navigate(self, "/playlists");
}

static void action_refresh_library(GSimpleAction *action, GVariant *parameter, gpointer data)
{
    (void)action; (void)parameter;
    GeezerApplication *self = data;
    if (self->shutting_down || !self->controller || !favourites_available(self) || favourites_refreshing(self)) return;
    self->library_refresh_pending |= 7u;
    if (!dispatched_for_test(self, "refresh-library", NULL))
        geezer_controller_refresh_favourites(self->controller);
}

static void credits_closed(AdwAlertDialog *dialog, GeezerApplication *self)
{
    if (self->credits_dialog != dialog) return;
    g_clear_weak_pointer(&self->credits_dialog);
    geezer_controller_track_credits(self->controller, NULL);
}

static void close_credits(GeezerApplication *self)
{
    AdwAlertDialog *dialog = self->credits_dialog;
    if (!dialog) return;
    credits_closed(dialog, self);
    adw_dialog_force_close(ADW_DIALOG(dialog));
}

static void track_credits(GeezerController *controller G_GNUC_UNUSED, const gchar *title,
                          const gchar *text, GeezerApplication *self)
{
    AdwAlertDialog *dialog = self->credits_dialog;
    if (!dialog) return;
    adw_alert_dialog_set_body(dialog, text_or(title, ""));
    GtkWidget *label = gtk_label_new(!text ? "Could not load credits. Try again later." :
                                     *text ? text : "No credits available for this track.");
    gtk_label_set_selectable(GTK_LABEL(label), TRUE);
    gtk_label_set_wrap(GTK_LABEL(label), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    adw_alert_dialog_set_extra_child(dialog, label);
}

static void show_credits(GeezerApplication *self, const gchar *path)
{
    if (!self->window || self->quit_pending || !geezer_controller_authenticated(self->controller) ||
        adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(self->window))) return;
    AdwAlertDialog *dialog = ADW_ALERT_DIALOG(adw_alert_dialog_new("Track Credits", "Loading credits…"));
    adw_alert_dialog_add_response(dialog, "close", "Close");
    adw_alert_dialog_set_close_response(dialog, "close");
    g_set_weak_pointer(&self->credits_dialog, dialog);
    g_signal_connect_object(dialog, "closed", G_CALLBACK(credits_closed), self, 0);
    adw_dialog_present(ADW_DIALOG(dialog), GTK_WIDGET(self->window));
    geezer_controller_track_credits(self->controller, path);
}

static void action_catalogue(GSimpleAction *action, GVariant *parameter, gpointer data)
{
    GeezerApplication *self = data;
    if (self->shutting_down) return;
    const gchar *name = g_action_get_name(G_ACTION(action));
    const gchar *path = g_variant_get_string(parameter, NULL);
    if (!*path) return;
    if (dispatched_for_test(self, name, parameter)) return;
    if (!strcmp(name, "browse")) navigate(self, path);
    else if (!strcmp(name, "track-credits")) show_credits(self, path);
    else if (!strcmp(name, "copy-link")) {
        g_autofree gchar *canonical = share_path(path);
        if (!canonical || !self->window || self->quit_pending) return;
        g_autofree gchar *url = g_strconcat("https://www.deezer.com", canonical, NULL);
        gdk_clipboard_set_text(gtk_widget_get_clipboard(GTK_WIDGET(self->window)), url);
        adw_toast_overlay_add_toast(self->toasts, adw_toast_new("Link copied"));
    } else if (!strcmp(name, "next-path")) {
        const gchar *paths[] = {path};
        geezer_controller_queue_paths(self->controller, paths, 1, GEEZER_QUEUE_NEXT);
    } else geezer_controller_play_path(self->controller, path, !strcmp(name, "append-path"));
}

static void action_play_listed(GSimpleAction *action, GVariant *parameter, gpointer data)
{
    (void)action;
    GeezerApplication *self = data;
    if (self->shutting_down || !self->rows) return;
    guint64 revision;
    guint position;
    const gchar *path, *track;
    g_variant_get(parameter, "(t&s&su)", &revision, &path, &track, &position);
    const GeezerListing *listing = visible_listing(self);
    const GeezerEntry *entry = position < listing->length ? &listing->entries[position] : NULL;
    gboolean current = revision == self->listing_revision &&
        !g_strcmp0(path, self->browser_path) && entry && entry->kind == GEEZER_ENTITY_TRACK &&
        !g_strcmp0(track, entry->path);
    if (!current) {
        show_error(NULL, "This view changed. Select the track again.", self);
        return;
    }
    if (entry->unavailable) return;
    if (self->find_hidden) {
        self->find_single = position;
        self->find_picked = TRUE;
    }
    if (dispatched_for_test(self, "play-listed", parameter)) return;
    if (g_strcmp0(path, geezer_controller_path(self->controller))) return;
    geezer_controller_play_listing(self->controller, position);
}

static void list_activated(GtkWidget *view, guint position, GeezerApplication *self)
{
    (void)view;
    if (self->selection_mode) return;
    GeezerRow *row = g_list_model_get_item(G_LIST_MODEL(self->display_rows), position);
    if (!row) return;
    activate_browser_row(self, row);
    g_object_unref(row);
}

static void selection_changed(GObject *object, GParamSpec *spec, GeezerApplication *self)
{
    (void)spec;
    if (!self->window || !self->selection || self->changing_selection) return;
    if (object && self->find_hidden && !self->selection_mode) {
        GeezerRow *row = gtk_single_selection_get_selected_item(self->selection);
        if (row && row->position != self->find_single) {
            self->find_single = row->position;
            self->find_picked = TRUE;
        }
    }
    GtkBitset *set = gtk_selection_model_get_selection(browser_selection(self));
    guint64 count = gtk_bitset_get_size(set);
    gtk_bitset_unref(set);
    guint64 hidden = self->find_hidden ? gtk_bitset_get_size(self->find_hidden) : 0;
    count += hidden;
    g_autofree gchar *hidden_text = hidden ? g_strdup_printf(" · %" G_GUINT64_FORMAT " hidden", hidden) : NULL;
    gchar *text = g_strdup_printf("%" G_GUINT64_FORMAT " selected%s%s", count, text_or(hidden_text, ""),
                                  self->selection_batch ? " · Queuing…" : "");
    if (self->selection_count) set_label(self->selection_count, text);
    g_free(text);
    gboolean available = self->selection_allowed && count > 0 && !self->selection_batch;
    if (self->enqueue_button) gtk_widget_set_sensitive(self->enqueue_button, available);
    if (self->selection_next) gtk_widget_set_sensitive(self->selection_next, available);
    const gchar *actions[] = {"selection-next", "selection-append"};
    for (guint i = 0; i < G_N_ELEMENTS(actions); ++i) {
        GAction *action = g_action_map_lookup_action(G_ACTION_MAP(self), actions[i]);
        if (action) g_simple_action_set_enabled(G_SIMPLE_ACTION(action), available);
    }
}

static void multi_selection_changed(GtkSelectionModel *model, guint position, guint count,
                                     GeezerApplication *self)
{
    (void)model; (void)position; (void)count;
    /* A user edit starts a different selection. The accepted queue request
     * continues, but its completion must not discard these new marks. */
    if (!self->changing_selection) self->selection_batch = 0;
    selection_changed(NULL, NULL, self);
}

static void set_selection_mode(GeezerApplication *self, gboolean enabled)
{
    if (!self->window || !self->multi_selection || (enabled && !self->selection_allowed)) return;
    if (self->selection_mode == enabled) return;
    GeezerPageState *state = snapshot_page(self, FALSE);
    guint first = first_selected(browser_selection(self));
    self->selection_batch = 0;
    self->selection_mode = enabled;
    if (self->find_hidden) gtk_bitset_remove_all(self->find_hidden);
    gtk_selection_model_unselect_all(GTK_SELECTION_MODEL(self->multi_selection));
    if (enabled && first != GTK_INVALID_LIST_POSITION)
        gtk_selection_model_select_item(GTK_SELECTION_MODEL(self->multi_selection), first, FALSE);
    else if (!enabled) gtk_single_selection_set_selected(self->selection, first);
    GAction *action = g_action_map_lookup_action(G_ACTION_MAP(self), "select");
    if (action) g_simple_action_set_state(G_SIMPLE_ACTION(action), g_variant_new_boolean(enabled));
    if (self->select_toggle) gtk_widget_set_visible(self->select_toggle, enabled);
    if (self->selection_bar) gtk_widget_set_visible(self->selection_bar, enabled);
    const gchar *view = gtk_stack_get_visible_child_name(self->content_stack);
    if (view) show_browser_view(self, view);
    restore_page_view(self, state);
    geezer_page_state_free(state);
    selection_changed(NULL, NULL, self);
    update_page_controls(self);
    update_album_columns(self);
}

static void exit_selection(GeezerApplication *self)
{
    set_selection_mode(self, FALSE);
    refresh_visible_library(self);
}

static void selection_batch_finished(GeezerController *controller, guint64 id,
                                      gboolean success, GeezerApplication *self)
{
    (void)controller;
    if (!id || id != self->selection_batch) return;
    self->selection_batch = 0;
    if (!self->window || self->shutting_down) return;
    if (success && self->selection_mode) exit_selection(self);
    else selection_changed(NULL, NULL, self);
}

static void action_select(GSimpleAction *action, GVariant *parameter, gpointer data)
{
    (void)action; (void)parameter;
    GeezerApplication *self = data;
    set_selection_mode(self, !self->selection_mode);
    refresh_visible_library(self);
}

static void action_select_item(GSimpleAction *action, GVariant *parameter, gpointer data)
{
    (void)action;
    GeezerApplication *self = data;
    guint64 revision;
    guint raw_position;
    const gchar *path, *entry_path;
    g_variant_get(parameter, "(t&s&su)", &revision, &path, &entry_path, &raw_position);
    if (self->shutting_down || !self->rows || !self->selection_allowed ||
        revision != self->listing_revision || g_strcmp0(path, self->browser_path)) return;
    for (guint i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(self->display_rows)); ++i) {
        GeezerRow *row = g_list_model_get_item(G_LIST_MODEL(self->display_rows), i);
        gboolean matches = row->position == raw_position && !g_strcmp0(row->path, entry_path);
        g_object_unref(row);
        if (!matches) continue;
        gboolean entering = !self->selection_mode;
        set_selection_mode(self, TRUE);
        gtk_selection_model_select_item(GTK_SELECTION_MODEL(self->multi_selection), i, entering);
        return;
    }
}

static void selection_change_state(GSimpleAction *action, GVariant *state, gpointer data)
{
    (void)action;
    set_selection_mode(data, g_variant_get_boolean(state));
    refresh_visible_library(data);
}

static void action_select_items(GSimpleAction *action, GVariant *parameter, gpointer data)
{
    (void)parameter;
    GeezerApplication *self = data;
    if (!self->selection_allowed || !self->multi_selection) return;
    set_selection_mode(self, TRUE);
    if (!strcmp(g_action_get_name(G_ACTION(action)), "select-all"))
        gtk_selection_model_select_all(GTK_SELECTION_MODEL(self->multi_selection));
    else {
        if (self->find_hidden) gtk_bitset_remove_all(self->find_hidden);
        gtk_selection_model_unselect_all(GTK_SELECTION_MODEL(self->multi_selection));
        selection_changed(NULL, NULL, self);
    }
}

/* Provider positions identify occurrences even when Find, sorting or a shelf
 * moves them. Queue batches still follow the unfiltered display order. */
static GtkBitset *source_selection(GeezerApplication *self, GtkSelectionModel *selection)
{
    g_autoptr(GtkBitset) visible = gtk_selection_model_get_selection(selection);
    GtkBitset *all = self->find_hidden ? gtk_bitset_copy(self->find_hidden) : gtk_bitset_new_empty();
    GtkBitsetIter iter;
    guint pos;
    for (gboolean valid = gtk_bitset_iter_init_first(&iter, visible, &pos); valid;
         valid = gtk_bitset_iter_next(&iter, &pos)) {
        GeezerRow *row = g_list_model_get_item(G_LIST_MODEL(self->display_rows), pos);
        if (row->listing_revision == self->listing_revision) gtk_bitset_add(all, row->position);
        g_object_unref(row);
    }
    return all;
}

/* Return selection indices in this model's order; leave nonmembers in providers. */
static GtkBitset *take_selection_in(GListModel *model, GtkBitset *providers)
{
    GtkBitset *indices = gtk_bitset_new_empty();
    guint n = g_list_model_get_n_items(model);
    for (guint i = 0; i < n && !gtk_bitset_is_empty(providers); ++i) {
        g_autoptr(GObject) item = g_list_model_get_item(model, i);
        if (gtk_bitset_remove(providers, ((GeezerRow *)item)->position)) gtk_bitset_add(indices, i);
    }
    return indices;
}

static void action_selection_queue(GSimpleAction *action, GVariant *parameter, gpointer data)
{
    (void)parameter;
    GeezerApplication *self = data;
    if (!self->rows || !self->selection_allowed || self->selection_batch) return;
    GtkBitset *set;
    if (self->find_hidden) {
        g_autoptr(GtkBitset) providers = source_selection(self, GTK_SELECTION_MODEL(self->multi_selection));
        set = take_selection_in(G_LIST_MODEL(self->rows), providers);
    } else set = gtk_selection_model_get_selection(browser_selection(self));
    g_autoptr(GArray) positions = g_array_new(FALSE, FALSE, sizeof(guint));
    GtkBitsetIter iter;
    guint position;
    for (gboolean valid = gtk_bitset_iter_init_first(&iter, set, &position); valid;
         valid = gtk_bitset_iter_next(&iter, &position)) {
        GeezerRow *row = g_list_model_get_item(G_LIST_MODEL(self->rows), position);
        g_array_append_val(positions, row->position);
        g_object_unref(row);
    }
    gtk_bitset_unref(set);
    if (!positions->len) return;
    gboolean next = !strcmp(g_action_get_name(G_ACTION(action)), "selection-next");
#ifdef GEEZER_TESTING
    if (self->test_action_sink) {
        g_autoptr(GPtrArray) paths = g_ptr_array_new();
        for (guint i = 0; i < positions->len; ++i) {
            const GeezerEntry *entry = &visible_listing(self)->entries[g_array_index(positions, guint, i)];
            if (!entry->unavailable) g_ptr_array_add(paths, entry->play_path);
        }
        if (!paths->len) return;
        g_autoptr(GVariant) target = g_variant_ref_sink(g_variant_new_strv((const gchar *const *)paths->pdata, paths->len));
        self->selection_batch = ++self->test_next_selection_batch;
        dispatched_for_test(self, next ? "queue-next" : "queue-append", target);
    } else
#endif
        geezer_controller_queue_listing_tracked(self->controller, (const guint *)positions->data, positions->len,
            next ? GEEZER_QUEUE_NEXT : GEEZER_QUEUE_APPEND, &self->selection_batch);
    selection_changed(NULL, NULL, self);
}

static gboolean catalogue_key(GtkEventControllerKey *controller, guint key, guint code,
                               GdkModifierType state, GeezerApplication *self)
{
    (void)controller; (void)code;
    if ((state & GDK_CONTROL_MASK) && !(state & GDK_ALT_MASK) &&
        (key == GDK_KEY_a || key == GDK_KEY_A)) {
        const gchar *name = state & GDK_SHIFT_MASK ? "select-none" : "select-all";
        g_action_group_activate_action(G_ACTION_GROUP(self), name, NULL);
        return TRUE;
    }
    return FALSE;
}

static void sidebar_selected(GtkListBox *box, GtkListBoxRow *row, GeezerApplication *self)
{
    (void)box;
    if (!row) return;
    navigate(self, g_object_get_data(G_OBJECT(row), "path"));
}

static void search_activate(GtkSearchEntry *entry, GeezerApplication *self)
{
    gchar *query = geezer_search_query_normalize(gtk_editable_get_text(GTK_EDITABLE(entry)));
    if (!query) {
        show_error(NULL, "Use a search of at most 256 characters without control characters.", self);
        return;
    }
    if (!*query) { g_free(query); dismiss_suggestions(self); return; }
    gchar *path = geezer_controller_link_path(query);
    if (!path) path = geezer_search_build_route(query, self->search_filter);
    navigate(self, path);
    g_free(query); g_free(path);
}

static void clear_suggestion_rows(GeezerApplication *self)
{
    if (!self->suggestion_list) return;
    for (GtkWidget *child = gtk_widget_get_first_child(GTK_WIDGET(self->suggestion_list)); child;
         child = gtk_widget_get_first_child(GTK_WIDGET(self->suggestion_list)))
        gtk_list_box_remove(self->suggestion_list, child);
}

static void dismiss_suggestions(GeezerApplication *self)
{
    if (self->updating_suggestions) return;
    self->updating_suggestions = TRUE;
    g_clear_handle_id(&self->suggestion_source, g_source_remove);
    if (self->suggestions) gtk_widget_set_visible(self->suggestions, FALSE);
    clear_suggestion_rows(self);
    if (self->controller) geezer_controller_cancel_suggestions(self->controller);
    self->updating_suggestions = FALSE;
}

/* Links are destinations, not queries. Show filters for text from the first
 * character; only offer suggestions from the second. */
static gboolean update_search_filters(GeezerApplication *self)
{
    if (!self->search || !self->search_filter_bar) return FALSE;
    g_autofree gchar *query = geezer_search_query_normalize(gtk_editable_get_text(GTK_EDITABLE(self->search)));
    g_autofree gchar *link = geezer_controller_link_path(query);
    gboolean visible = query && *query && !link;
    GtkWidget *focus = self->window ? gtk_window_get_focus(GTK_WINDOW(self->window)) : NULL;
    if (!visible && focus && (focus == self->search_filter_bar ||
        gtk_widget_is_ancestor(focus, self->search_filter_bar)))
        gtk_widget_grab_focus(GTK_WIDGET(self->search));
    gtk_widget_set_visible(self->search_filter_bar, visible);
    return visible && g_utf8_strlen(query, -1) >= 2;
}

static void sync_search_controls(GeezerApplication *self, const gchar *query, GeezerSearchFilter filter)
{
    self->changing_search = TRUE;
    self->search_filter = MIN(filter, GEEZER_SEARCH_COUNT - 1);
    if (self->search && query) gtk_editable_set_text(GTK_EDITABLE(self->search), query);
    for (guint i = 0; i < GEEZER_SEARCH_COUNT; ++i)
        if (self->search_filters[i])
            gtk_toggle_button_set_active(self->search_filters[i], i == self->search_filter);
    /* Restored text skips the normal changed handler, including visibility. */
    update_search_filters(self);
    self->changing_search = FALSE;
}

static gboolean suggest_after_delay(gpointer data)
{
    GeezerApplication *self = data;
    self->suggestion_source = 0;
    if (!self->window || self->shutting_down || !self->search_focus ||
        !gtk_event_controller_focus_contains_focus(self->search_focus)) return G_SOURCE_REMOVE;
    geezer_controller_suggest(self->controller,
        gtk_editable_get_text(GTK_EDITABLE(self->search)), self->search_filter);
    return G_SOURCE_REMOVE;
}

static void search_text_changed(GtkEditable *entry G_GNUC_UNUSED, GeezerApplication *self)
{
    if (self->changing_search || !self->window || self->shutting_down) return;
    dismiss_suggestions(self);
    if (update_search_filters(self) && geezer_controller_authenticated(self->controller))
        self->suggestion_source = g_timeout_add(350, suggest_after_delay, self);
}

static void search_focus_enter(GtkEventControllerFocus *focus, GeezerApplication *self)
{
    (void)focus;
    if (!self->updating_suggestions && self->search && !gtk_widget_get_visible(self->suggestions))
        search_text_changed(GTK_EDITABLE(self->search), self);
}

static gboolean dismiss_unfocused_suggestions(gpointer data)
{
    GeezerApplication *self = data;
    self->suggestion_source = 0;
    if (!gtk_event_controller_focus_contains_focus(self->search_focus)) dismiss_suggestions(self);
    return G_SOURCE_REMOVE;
}

static void search_focus_leave(GtkEventControllerFocus *focus, GeezerApplication *self)
{
    if (focus != self->search_focus || self->updating_suggestions) return;
    /* GTK still walks the old focus ancestry during leave. Removing a row
     * here can break the walk from its menu button to the new control. */
    g_clear_handle_id(&self->suggestion_source, g_source_remove);
    if (gtk_widget_get_visible(self->suggestions))
        self->suggestion_source = g_idle_add_full(G_PRIORITY_HIGH, dismiss_unfocused_suggestions, self, NULL);
}

static void search_filter_toggled(GtkToggleButton *button, GeezerApplication *self)
{
    if (self->changing_search || !gtk_toggle_button_get_active(button)) return;
    self->search_filter = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(button), "search-filter"));
    if (gtk_widget_get_visible(self->search_filter_bar)) search_activate(self->search, self);
}

static const gchar *suggestion_path(GeezerApplication *self, GtkWidget *row)
{
    if (!row || gtk_widget_get_parent(row) != GTK_WIDGET(self->suggestion_list)) return NULL;
    const gchar *expected = g_object_get_data(G_OBJECT(row), "suggestion-query");
    g_autofree gchar *query = geezer_search_query_normalize(gtk_editable_get_text(GTK_EDITABLE(self->search)));
    GeezerSearchFilter filter = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(row), "suggestion-filter"));
    return query && !g_strcmp0(query, expected) && filter == self->search_filter ?
        g_object_get_data(G_OBJECT(row), "suggestion-path") : NULL;
}

static void suggestion_activated(GtkListBox *list G_GNUC_UNUSED, GtkListBoxRow *row, GeezerApplication *self)
{
    const gchar *path = suggestion_path(self, GTK_WIDGET(row));
    if (!path) return;
    g_autoptr(GVariant) target = g_variant_ref_sink(g_variant_new_string(path));
    dismiss_suggestions(self);
    gtk_widget_grab_focus(self->local_find_button); /* Don't leave focus on the dismissed row. */
    g_action_group_activate_action(G_ACTION_GROUP(self), "browse", target);
}

static void create_suggestion_menu(GtkMenuButton *button, gpointer data)
{
    if (gtk_menu_button_get_popover(button) || !gtk_widget_get_root(GTK_WIDGET(button))) return;
    GtkWidget *row = gtk_widget_get_ancestor(GTK_WIDGET(button), GTK_TYPE_LIST_BOX_ROW);
    const gchar *track = suggestion_path(data, row);
    if (!track) return;
    g_autoptr(GMenu) menu = g_menu_new();
    if (g_object_get_data(G_OBJECT(row), "suggestion-playable"))
        queue_path_actions(menu, track, GEEZER_ENTITY_TRACK);
    set_track_menu(data, button, menu, track, NULL);
}

static void suggestion_more_clicked(GtkButton *button, GeezerApplication *self)
{
    (void)button;
    /* Full results and Enter use the same selected category. Typing a new
     * query must not silently replace that choice with All. */
    search_activate(self->search, self);
}

static gboolean page_has_focus(GeezerApplication *self)
{
    GtkWidget *w = gtk_window_get_focus(self->window);
    return w && gtk_widget_get_mapped(w) && (gtk_widget_is_ancestor(w, GTK_WIDGET(self->content_stack)) ||
        gtk_widget_is_ancestor(w, self->artist_tab_row) || gtk_widget_is_ancestor(w, self->detail_header) ||
        gtk_widget_is_ancestor(w, self->heading_row));
}

static void focus_browsing(GeezerApplication *self)
{
    if (!self->window || !self->content_stack ||
        adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(self->window))) return;
    const gchar *view = gtk_stack_get_visible_child_name(self->content_stack);
    GtkWidget *target = !g_strcmp0(view, "list") ? GTK_WIDGET(self->browser_list) :
        !g_strcmp0(view, "grid") ? GTK_WIDGET(self->browser_grid) : NULL;
    if (target && gtk_widget_grab_focus(target)) return;
    GtkWidget *page = gtk_stack_get_visible_child(self->content_stack);
    if (page && gtk_widget_child_focus(page, GTK_DIR_TAB_FORWARD)) return;
    gtk_widget_grab_focus(self->local_find_button); /* Empty page: stay in the browser. */
}

static void search_stop(GtkSearchEntry *entry, GeezerApplication *self)
{
    (void)entry;
    /* GtkSearchEntry owns Escape, including native input-method priority.
     * Its consumed stop-search action can return focus without the same key
     * also reaching the window's selection handler. Keep the query/category. */
    dismiss_suggestions(self);
    focus_browsing(self);
}

static gboolean search_key(GtkEventControllerKey *keys, guint key, guint code,
                            GdkModifierType modifiers, GeezerApplication *self)
{
    (void)keys; (void)code;
    if (key != GDK_KEY_Escape ||
        (modifiers & (GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SUPER_MASK | GDK_META_MASK | GDK_SHIFT_MASK)) ||
        !self->window || !self->search_area ||
        adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(self->window))) return FALSE;
    GtkWidget *focus = gtk_root_get_focus(GTK_ROOT(self->window));
    if (!focus || (focus != self->search_area && !gtk_widget_is_ancestor(focus, self->search_area)))
        return FALSE;
    for (GtkWidget *widget = focus; widget; widget = gtk_widget_get_parent(widget))
        if (GTK_IS_POPOVER(widget) || ADW_IS_DIALOG(widget) ||
            GTK_IS_EDITABLE(widget) || GTK_IS_TEXT_VIEW(widget)) return FALSE;
    if (self->suggestions && gtk_widget_get_visible(self->suggestions) &&
        (focus == self->suggestions || gtk_widget_is_ancestor(focus, self->suggestions))) {
        /* Move focus first: dismissal must cancel any resulting suggestion
         * scheduling rather than allow focus-enter to reopen the panel. */
        gtk_widget_grab_focus(GTK_WIDGET(self->search));
        dismiss_suggestions(self);
    } else {
        /* Category controls and the compact Library button have no native
         * stop-search action. End that interaction without exiting selection. */
        search_stop(self->search, self);
    }
    return TRUE;
}

static gboolean search_navigation_key(GtkEventControllerKey *keys, guint key, guint code,
                                       GdkModifierType modifiers, GeezerApplication *self)
{
    (void)keys; (void)code;
    /* Keep the existing Down bridge narrow. Escape and text input are left
     * to the entry and its input method before any bubbling app handler. */
    if (key != GDK_KEY_Down ||
        (modifiers & (GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SUPER_MASK | GDK_META_MASK))) return FALSE;
    GtkWidget *focus = self->window ? gtk_root_get_focus(GTK_ROOT(self->window)) : NULL;
    if (focus && self->suggestions && gtk_widget_get_visible(self->suggestions) &&
        (focus == GTK_WIDGET(self->search) || gtk_widget_is_ancestor(focus, GTK_WIDGET(self->search)))) {
        GtkListBoxRow *row = gtk_list_box_get_row_at_index(self->suggestion_list, 0);
        if (row) {
            gtk_list_box_select_row(self->suggestion_list, row);
            gtk_widget_grab_focus(GTK_WIDGET(row));
            return TRUE;
        }
    }
    return FALSE;
}

static void render_suggestions(GeezerApplication *self, const GeezerListing *listing,
                                const gchar *query, GeezerSearchFilter filter,
                                gboolean loading, const gchar *error)
{
    if (!self->window || !self->suggestions) return;
    if (self->updating_suggestions) return;
    self->updating_suggestions = TRUE;
    gchar *text = geezer_search_query_normalize(gtk_editable_get_text(GTK_EDITABLE(self->search)));
    gboolean current = query && text && *query && !g_strcmp0(query, text) &&
        filter == self->search_filter;
    g_free(text);
    clear_suggestion_rows(self);
    gtk_widget_set_visible(self->suggestions, current);
    if (!current) { self->updating_suggestions = FALSE; return; }
    const gchar *status = loading ? "Searching…" : error ? "Suggestions unavailable. Press Enter to search." :
        listing->notice ? listing->notice : listing->length ? "Suggestions" : "No suggestions. Press Enter to search.";
    set_label(self->suggestion_status, status);
    static const gchar *const result_labels[] = {"See all results", "See all tracks",
        "See all artists", "See all albums", "See all playlists"};
    G_STATIC_ASSERT(G_N_ELEMENTS(result_labels) == GEEZER_SEARCH_COUNT);
    gtk_button_set_label(GTK_BUTTON(self->suggestion_more), result_labels[filter]);
    gtk_widget_set_visible(self->suggestion_more, !loading);
    for (gsize i = 0; !loading && i < MIN(listing->length, 8); ++i) {
        const GeezerEntry *entry = &listing->entries[i];
        if (!entry->path || !*entry->path) continue;
        const gchar *kind = entry->kind == GEEZER_ENTITY_TRACK ? "Track" :
            entry->kind == GEEZER_ENTITY_ARTIST ? "Artist" :
            entry->kind == GEEZER_ENTITY_ALBUM ? "Album" : "Playlist";
        const gchar *icon = entry->kind == GEEZER_ENTITY_TRACK ? "audio-x-generic-symbolic" :
            entry->kind == GEEZER_ENTITY_ARTIST ? "avatar-default-symbolic" :
            entry->kind == GEEZER_ENTITY_ALBUM ? "media-optical-symbolic" : "view-list-symbolic";
        GtkWidget *row = gtk_list_box_row_new();
        GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
        gtk_widget_add_css_class(box, "search-suggestion");
        gtk_box_append(GTK_BOX(box), gtk_image_new_from_icon_name(icon));
        GtkWidget *labels = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
        gtk_widget_set_hexpand(labels, TRUE);
        GtkLabel *title = GTK_LABEL(label_new("", "heading"));
        set_label(title, entry->title);
        gtk_label_set_max_width_chars(title, 48);
        gtk_box_append(GTK_BOX(labels), GTK_WIDGET(title));
        GtkLabel *detail;
        if (entry->kind == GEEZER_ENTITY_TRACK) {
            detail = geezer_caption_new("track-suggestion-metadata", 48);
            geezer_caption_set(detail, entry->subtitle, entry->artist_path,
                entry->album, entry->album_path, TRUE, TRUE);
        } else {
            detail = GTK_LABEL(label_new("", "dim-label"));
            const gchar *credit = entry->kind == GEEZER_ENTITY_ARTIST ? NULL : entry->subtitle;
            gchar *subtitle = g_strdup_printf("%s%s%s", kind,
                credit && *credit ? " · " : "", text_or(credit, ""));
            set_label(detail, subtitle);
            g_free(subtitle);
            gtk_label_set_max_width_chars(detail, 48);
        }
        gtk_box_append(GTK_BOX(labels), GTK_WIDGET(detail));
        gtk_box_append(GTK_BOX(box), labels);
        if (entry->kind == GEEZER_ENTITY_TRACK) {
            GtkWidget *kind_label = label_new(kind, "dim-label");
            gtk_widget_add_css_class(kind_label, "caption");
            gtk_box_append(GTK_BOX(box), kind_label);
            GtkWidget *menu = g_object_new(GTK_TYPE_MENU_BUTTON, "icon-name", "view-more-symbolic",
                                           "valign", GTK_ALIGN_CENTER, "has-frame", FALSE, NULL);
            set_menu_label(GTK_MENU_BUTTON(menu), gtk_label_get_text(title));
            if (!entry->unavailable && !g_strcmp0(entry->play_path, entry->path))
                g_object_set_data(G_OBJECT(row), "suggestion-playable", GINT_TO_POINTER(TRUE));
            gtk_menu_button_set_create_popup_func(GTK_MENU_BUTTON(menu), create_suggestion_menu, self, NULL);
            add_context_menu(row, menu);
            gtk_box_append(GTK_BOX(box), menu);
        } else gtk_box_append(GTK_BOX(box), gtk_image_new_from_icon_name("go-next-symbolic"));
        gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), box);
        g_object_set_data_full(G_OBJECT(row), "suggestion-path", g_strdup(entry->path), g_free);
        g_object_set_data_full(G_OBJECT(row), "suggestion-query", g_strdup(query), g_free);
        g_object_set_data(G_OBJECT(row), "suggestion-filter", GUINT_TO_POINTER(filter));
        gtk_list_box_append(self->suggestion_list, row);
    }
    self->updating_suggestions = FALSE;
}

static void suggestions_changed(GeezerController *controller, GeezerApplication *self)
{
    render_suggestions(self, geezer_controller_suggestions(controller),
        geezer_controller_suggestion_query(controller), geezer_controller_suggestion_filter(controller),
        geezer_controller_suggesting(controller),
        geezer_controller_suggestion_error(controller));
}

static void play_all_clicked(GtkButton *button, GeezerApplication *self)
{
    (void)button;
    const GeezerListing *listing = geezer_controller_listing(self->controller);
    geezer_controller_play_path(self->controller,
        text_or(listing->play_path, geezer_controller_path(self->controller)), FALSE);
}

static void time_text(gchar *text, gsize size, gint64 us)
{
    guint64 seconds = (guint64)MAX((gint64)0, us) / G_USEC_PER_SEC;
    if (seconds >= 3600) g_snprintf(text, size, "%" G_GUINT64_FORMAT ":%02u:%02u",
        seconds / 3600, (guint)(seconds / 60 % 60), (guint)(seconds % 60));
    else g_snprintf(text, size, "%" G_GUINT64_FORMAT ":%02u", seconds / 60, (guint)(seconds % 60));
}

static void queue_play_clicked(GtkButton *button, GtkListItem *item)
{
    (void)button;
    GeezerApplication *self = g_object_get_data(G_OBJECT(item), "application");
    GeezerRow *row = gtk_list_item_get_item(item);
    if (!row || self->shutting_down) return;
    /* A row binding can outlive an array position after a removal or shuffle. */
    guint64 serial = row->serial;
    GeezerQueueItem *current = geezer_controller_current(self->controller);
    if (current && current->serial == serial &&
        geezer_controller_state(self->controller) == GEEZER_PLAYER_PLAYING)
        geezer_controller_pause(self->controller);
    else geezer_controller_play_serial(self->controller, serial);
}

static guint queue_serial_position(GeezerApplication *self, guint64 serial)
{
    GPtrArray *queue = geezer_controller_queue(self->controller);
    for (guint i = 0; serial && i < queue->len; ++i)
        if (((GeezerQueueItem *)g_ptr_array_index(queue, i))->serial == serial) return i;
    return G_MAXUINT;
}

static guint queue_first_upcoming(GeezerApplication *self)
{
    guint cursor = geezer_controller_current_index(self->controller);
    return cursor < geezer_controller_queue(self->controller)->len ? cursor + 1 : 0;
}

static gboolean queue_can_drag(GeezerApplication *self, guint64 serial)
{
    if (self->queue_filtered) return FALSE;
    guint position = queue_serial_position(self, serial);
    return position != G_MAXUINT && position >= queue_first_upcoming(self);
}

static void queue_activate_serial(GeezerApplication *self, const gchar *action, guint64 serial)
{
    GVariant *target = g_variant_ref_sink(g_variant_new_uint64(serial));
    g_action_group_activate_action(G_ACTION_GROUP(self), action, target);
    g_variant_unref(target);
}

static void action_queue_edit(GSimpleAction *action, GVariant *parameter, gpointer data)
{
    GeezerApplication *self = data;
    if (self->shutting_down || !self->controller) return;
    const gchar *name = g_action_get_name(G_ACTION(action));
    if (!strcmp(name, "undo")) { geezer_controller_undo(self->controller); return; }
    if (dispatched_for_test(self, name, parameter)) return;
    if (!strcmp(name, "queue-save")) { show_create_playlist(self, NULL, TRUE); return; }
    if (!strcmp(name, "queue-clear")) { geezer_controller_clear_upcoming(self->controller); return; }
    if (!strcmp(name, "queue-move")) {
        guint64 serial, before;
        g_variant_get(parameter, "(tt)", &serial, &before);
        geezer_controller_move_serial(self->controller, serial, before);
        return;
    }
    guint64 serial = g_variant_get_uint64(parameter);
    if (!strcmp(name, "queue-remove")) {
        geezer_controller_remove_serial(self->controller, serial);
        return;
    }
    GPtrArray *queue = geezer_controller_queue(self->controller);
    guint position = queue_serial_position(self, serial), first = queue_first_upcoming(self);
    if (position == G_MAXUINT || position < first) return;
    guint64 before = 0;
    if (!strcmp(name, "queue-next-item")) {
        if (position == first) return;
        before = ((GeezerQueueItem *)g_ptr_array_index(queue, first))->serial;
    } else if (!strcmp(name, "queue-up")) {
        if (position == first) return;
        before = ((GeezerQueueItem *)g_ptr_array_index(queue, position - 1))->serial;
    } else if (!strcmp(name, "queue-down")) {
        if (position + 1 >= queue->len) return;
        if (position + 2 < queue->len)
            before = ((GeezerQueueItem *)g_ptr_array_index(queue, position + 2))->serial;
    } else if (strcmp(name, "queue-end")) return;
    geezer_controller_move_serial(self->controller, serial, before);
}

static void queue_toast_dismissed(AdwToast *toast, GeezerApplication *self)
{
    if (self->undo_toast == toast) g_clear_object(&self->undo_toast);
}

static void refresh_queue_actions(GeezerApplication *self)
{
    if (!self->controller) return;
    gboolean undo = geezer_controller_can_undo(self->controller);
    GAction *action = g_action_map_lookup_action(G_ACTION_MAP(self), "undo");
    if (action) g_simple_action_set_enabled(G_SIMPLE_ACTION(action), undo);
    action = g_action_map_lookup_action(G_ACTION_MAP(self), "queue-save");
    if (action) g_simple_action_set_enabled(G_SIMPLE_ACTION(action), !self->queue_filtered && !self->playlist_write_pending &&
        geezer_controller_authenticated(self->controller) && geezer_controller_queue(self->controller)->len);
    action = g_action_map_lookup_action(G_ACTION_MAP(self), "queue-clear");
    if (action) g_simple_action_set_enabled(G_SIMPLE_ACTION(action),
        !self->queue_filtered && geezer_controller_can_clear_upcoming(self->controller));
    if (!undo && self->undo_toast) {
        adw_toast_dismiss(self->undo_toast);
        g_clear_object(&self->undo_toast);
    }
}

static void queue_edited(GeezerController *controller, const gchar *description,
                         GeezerApplication *self)
{
    if (self->undo_toast) {
        adw_toast_dismiss(self->undo_toast);
        g_clear_object(&self->undo_toast);
    }
    if (!self->window || !self->toasts || self->shutting_down ||
        !geezer_controller_can_undo(controller)) return;
    AdwToast *toast = adw_toast_new(description);
    adw_toast_set_button_label(toast, "Undo");
    adw_toast_set_action_name(toast, "app.undo");
    adw_toast_set_timeout(toast, 8);
    self->undo_toast = g_object_ref(toast);
    g_signal_connect_object(toast, "dismissed", G_CALLBACK(queue_toast_dismissed), self, 0);
    adw_toast_overlay_add_toast(self->toasts, toast);
}

static gboolean queue_shortcut_key(GtkEventControllerKey *keys, guint key, guint code,
                                    GdkModifierType modifiers, GeezerApplication *self)
{
    if (key == GDK_KEY_Menu || (key == GDK_KEY_F10 && (modifiers & GDK_SHIFT_MASK)))
        return view_context_key(keys, key, code, modifiers, NULL);
    GeezerRow *row = self->queue_selection ? gtk_single_selection_get_selected_item(self->queue_selection) : NULL;
    if (!row || self->shutting_down) return FALSE;
    GdkModifierType relevant = modifiers & (GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SHIFT_MASK | GDK_SUPER_MASK);
    if (key == GDK_KEY_Delete && !relevant) {
        queue_activate_serial(self, "queue-remove", row->serial);
        return TRUE;
    }
    if (relevant == GDK_ALT_MASK && !self->queue_filtered && !row->current && (key == GDK_KEY_Up || key == GDK_KEY_Down)) {
        queue_activate_serial(self, key == GDK_KEY_Up ? "queue-up" : "queue-down", row->serial);
        return TRUE;
    }
    return FALSE;
}

static GdkContentProvider *queue_drag_prepare(GtkDragSource *source, gdouble x, gdouble y,
                                             GtkListItem *item)
{
    /* Caption hyperlinks own their pointer interaction. The title, artwork
     * and surrounding body still share the broad reorder surface. */
    GtkWidget *surface = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(source));
    GtkWidget *hit = gtk_widget_pick(surface, x, y, GTK_PICK_DEFAULT);
    if (GTK_IS_LABEL(hit) && geezer_caption_has_links(GTK_LABEL(hit))) return NULL;
    GeezerApplication *self = g_object_get_data(G_OBJECT(item), "application");
    GeezerRow *row = gtk_list_item_get_item(item);
    if (!row || self->shutting_down || !queue_can_drag(self, row->serial)) return NULL;
    guint64 *serial = g_new(guint64, 1);
    *serial = row->serial;
    g_object_set_data_full(G_OBJECT(self), "queue-active-drag-serial", serial, g_free);
    g_object_set_data_full(G_OBJECT(source), "queue-drag-serial", g_memdup2(serial, sizeof *serial), g_free);
    gtk_single_selection_set_selected(self->queue_selection, gtk_list_item_get_position(item));
    return gdk_content_provider_new_typed(G_TYPE_UINT64, *serial);
}

static void queue_drag_begin(GtkDragSource *source, GdkDrag *drag, GeezerApplication *self)
{
    const guint64 *serial = g_object_get_data(G_OBJECT(source), "queue-drag-serial");
    if (!serial) return;
    g_object_set_data(G_OBJECT(drag), "queue-drag-owner", self);
    g_object_set_data_full(G_OBJECT(drag), "queue-drag-serial", g_memdup2(serial, sizeof *serial), g_free);
}

static void queue_drag_end(GtkDragSource *source, GdkDrag *drag, gboolean delete_data,
                            GeezerApplication *self)
{
    (void)source; (void)delete_data;
    const guint64 *serial = g_object_get_data(G_OBJECT(drag), "queue-drag-serial");
    const guint64 *active = g_object_get_data(G_OBJECT(self), "queue-active-drag-serial");
    if (serial && active && *serial == *active)
        g_object_set_data_full(G_OBJECT(self), "queue-active-drag-serial", NULL, NULL);
    /* MOVE already reordered the existing entry; it must not delete it. */
}

static gboolean queue_drag_cancel(GtkDragSource *source, GdkDrag *drag,
                                   GdkDragCancelReason reason, GeezerApplication *self)
{
    (void)reason;
    queue_drag_end(source, drag, FALSE, self);
    return FALSE;
}

static gboolean queue_drop_valid(GeezerApplication *self, GdkDrop *drop, guint64 target_serial)
{
    if (!drop || self->shutting_down || !queue_can_drag(self, target_serial)) return FALSE;
    GdkDrag *drag = gdk_drop_get_drag(drop);
    const guint64 *active = g_object_get_data(G_OBJECT(self), "queue-active-drag-serial");
    const guint64 *serial = drag ? g_object_get_data(G_OBJECT(drag), "queue-drag-serial") : NULL;
    return drag && g_object_get_data(G_OBJECT(drag), "queue-drag-owner") == self &&
        active && serial && *active == *serial && *serial != target_serial &&
        queue_can_drag(self, *serial) &&
        (gdk_drop_get_actions(drop) & GDK_ACTION_MOVE) &&
        gdk_content_formats_contain_gtype(gdk_drop_get_formats(drop), G_TYPE_UINT64);
}

static gboolean queue_drop_accept(GtkDropTarget *target, GdkDrop *drop, GtkListItem *item)
{
    (void)target;
    GeezerApplication *self = g_object_get_data(G_OBJECT(item), "application");
    GeezerRow *row = gtk_list_item_get_item(item);
    return row && queue_drop_valid(self, drop, row->serial);
}

static gboolean queue_drop_position(GtkDropTarget *target, gdouble y, GtkListItem *item,
                                     guint64 *before, gboolean *after)
{
    GeezerApplication *self = g_object_get_data(G_OBJECT(item), "application");
    GeezerRow *row = gtk_list_item_get_item(item);
    if (!row || !queue_drop_valid(self, gtk_drop_target_get_current_drop(target), row->serial))
        return FALSE;
    GtkWidget *box = g_object_get_data(G_OBJECT(item), "row-box");
    const guint64 *active = g_object_get_data(G_OBJECT(self), "queue-active-drag-serial");
    gboolean lower_half = y >= gtk_widget_get_height(box) / 2.0;
    /* Resolve against the live queue each time: playback and queue edits may
     * have changed it since this drag started or last crossed a row. */
    if (!geezer_controller_queue_move_target(self->controller, *active, row->serial,
                                             lower_half, before)) return FALSE;
    *after = lower_half;
    return TRUE;
}

static GdkDragAction queue_drop_motion(GtkDropTarget *target, gdouble x, gdouble y, GtkListItem *item)
{
    (void)x;
    GtkWidget *box = g_object_get_data(G_OBJECT(item), "row-box");
    guint64 before;
    gboolean after = FALSE;
    gboolean valid = queue_drop_position(target, y, item, &before, &after);
    gtk_widget_remove_css_class(box, "queue-drop-before");
    gtk_widget_remove_css_class(box, "queue-drop-after");
    if (valid) gtk_widget_add_css_class(box, after ? "queue-drop-after" : "queue-drop-before");
    return valid ? GDK_ACTION_MOVE : 0;
}

static void queue_drop_leave(GtkDropTarget *target, GtkListItem *item)
{
    (void)target;
    GtkWidget *box = g_object_get_data(G_OBJECT(item), "row-box");
    gtk_widget_remove_css_class(box, "queue-drop-before");
    gtk_widget_remove_css_class(box, "queue-drop-after");
}

static gboolean queue_drop(GtkDropTarget *target, const GValue *value,
                            gdouble x, gdouble y, GtkListItem *item)
{
    (void)x;
    GeezerApplication *self = g_object_get_data(G_OBJECT(item), "application");
    queue_drop_leave(target, item);
    guint64 before;
    gboolean after;
    if (!G_VALUE_HOLDS_UINT64(value) || !queue_drop_position(target, y, item, &before, &after))
        return FALSE;
    const guint64 *active = g_object_get_data(G_OBJECT(self), "queue-active-drag-serial");
    if (g_value_get_uint64(value) != *active) return FALSE;
    GVariant *move = g_variant_ref_sink(g_variant_new("(tt)", *active, before));
    g_action_group_activate_action(G_ACTION_GROUP(self), "queue-move", move);
    g_variant_unref(move);
    return TRUE;
}

static void queue_remove_clicked(GtkButton *button, GtkListItem *item)
{
    (void)button;
    GeezerApplication *self = g_object_get_data(G_OBJECT(item), "application");
    GeezerRow *row = gtk_list_item_get_item(item);
    if (row && !self->shutting_down)
        queue_activate_serial(self, "queue-remove", row->serial);
}

static void create_queue_menu(GtkMenuButton *button, gpointer item)
{
    if (gtk_menu_button_get_popover(button)) return;
    GeezerRow *row = gtk_list_item_get_item(item);
    GeezerApplication *self = g_object_get_data(G_OBJECT(item), "application");
    guint position = row ? queue_serial_position(self, row->serial) : G_MAXUINT;
    if (position == G_MAXUINT) return;
    GeezerQueueItem *queued = g_ptr_array_index(geezer_controller_queue(self->controller), position);
    gboolean upcoming = position >= queue_first_upcoming(self);
    g_autoptr(GMenu) actions = g_menu_new();
    if (upcoming) {
        menu_action(actions, "Play Next", "app.queue-next-item", g_variant_new_uint64(row->serial));
        menu_action(actions, "Move Up", "app.queue-up", g_variant_new_uint64(row->serial));
        menu_action(actions, "Move Down", "app.queue-down", g_variant_new_uint64(row->serial));
        menu_action(actions, "Move to End", "app.queue-end", g_variant_new_uint64(row->serial));
    }
    menu_action(actions, "Remove from Queue", "app.queue-remove", g_variant_new_uint64(row->serial));
    g_autofree gchar *track = queued->source_track_id ? g_strconcat("/track/", queued->source_track_id, NULL) : NULL;
    track_mix_action(actions, track);
    set_track_menu(self, button, actions, track, NULL);
    g_object_set_data(G_OBJECT(gtk_menu_button_get_popover(button)), "upcoming", GINT_TO_POINTER(upcoming));
}

static void queue_row_changed(GeezerRow *row, GtkListItem *item)
{
    GeezerApplication *self = g_object_get_data(G_OBJECT(item), "application");
    GtkWidget *box = g_object_get_data(G_OBJECT(item), "row-box");
    GtkLabel *section = g_object_get_data(G_OBJECT(item), "section");
    GtkLabel *title = g_object_get_data(G_OBJECT(item), "title");
    GtkWidget *play = g_object_get_data(G_OBJECT(item), "play");
    GtkWidget *remove = g_object_get_data(G_OBJECT(item), "remove");
    GtkWidget *drag_surface = g_object_get_data(G_OBJECT(item), "drag-surface");
    GtkMenuButton *menu = g_object_get_data(G_OBJECT(item), "menu");
    GtkSpinner *spinner = g_object_get_data(G_OBJECT(item), "spinner");
    set_label(section, row->section);
    gtk_widget_set_visible(GTK_WIDGET(section), row->section && *row->section);
    set_label(title, text_or(row->title, "Unknown track"));
    geezer_caption_set(g_object_get_data(G_OBJECT(item), "subtitle"),
        row->subtitle, row->artist_path, row->album, row->album_path, TRUE, TRUE);
    const gchar *state = !row->current ? "" :
        row->loading ? (row->state == GEEZER_PLAYER_PAUSED ? "Paused · Loading" : "Loading") :
        row->state == GEEZER_PLAYER_PLAYING ? "Playing" :
        row->state == GEEZER_PLAYER_PAUSED ? "Paused" : "Stopped";
    gchar *detail = g_strdup_printf("%s%s%s", state,
        *state && row->detail && *row->detail ? " · " : "", text_or(row->detail, ""));
    set_label(g_object_get_data(G_OBJECT(item), "detail"), detail);
    g_free(detail);
    if (row->current) gtk_widget_add_css_class(box, "queue-current");
    else gtk_widget_remove_css_class(box, "queue-current");
    gboolean pause = row->current && row->state == GEEZER_PLAYER_PLAYING;
    gtk_button_set_icon_name(GTK_BUTTON(play), pause ?
                              "media-playback-pause-symbolic" : "media-playback-start-symbolic");
    gchar *play_label = g_strdup_printf("%s %s", pause ? "Pause" : "Play", gtk_label_get_text(title));
    gchar *remove_label = g_strdup_printf("Remove %s from Queue", gtk_label_get_text(title));
    gtk_widget_set_tooltip_text(play, play_label);
    gtk_widget_set_tooltip_text(remove, remove_label);
    gtk_accessible_update_property(GTK_ACCESSIBLE(play), GTK_ACCESSIBLE_PROPERTY_LABEL, play_label, -1);
    gtk_accessible_update_property(GTK_ACCESSIBLE(remove), GTK_ACCESSIBLE_PROPERTY_LABEL, remove_label, -1);
    g_free(play_label); g_free(remove_label);
    gboolean upcoming = !row->current; /* The projection contains only Current and Up Next. */
    gboolean draggable = upcoming && !self->queue_filtered;
    gtk_widget_set_cursor_from_name(drag_surface, draggable ? "grab" : NULL);
    gtk_widget_set_tooltip_text(drag_surface, draggable ? "Drag to move in Up Next" : NULL);
    GtkPopover *popup = gtk_menu_button_get_popover(menu);
    if (popup && GPOINTER_TO_INT(g_object_get_data(G_OBJECT(popup), "upcoming")) != upcoming)
        gtk_menu_button_set_popover(menu, NULL);
    gtk_spinner_set_spinning(spinner, row->current && row->loading);
    gtk_widget_set_visible(GTK_WIDGET(spinner), row->current && row->loading);
    geezer_application_bind_image(self, g_object_get_data(G_OBJECT(item), "picture"), row->art_uri);
}

static void queue_factory_setup(GtkSignalListItemFactory *factory, GtkListItem *item, gpointer data)
{
    (void)factory;
    GtkWidget *outer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    GtkWidget *section = label_new("", "heading");
    gtk_widget_add_css_class(section, "queue-section");
    gtk_box_append(GTK_BOX(outer), section);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_add_css_class(box, "queue-track");
    /* Artwork and text share a drag surface; action buttons remain outside
     * it so their ordinary clicks never start a reorder. */
    GtkWidget *drag_surface = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_name(drag_surface, "queue-drag-surface");
    gtk_widget_set_hexpand(drag_surface, TRUE);
    gtk_widget_set_can_target(drag_surface, TRUE);
    gtk_box_append(GTK_BOX(box), drag_surface);
    GtkDragSource *drag = gtk_drag_source_new();
    gtk_event_controller_set_name(GTK_EVENT_CONTROLLER(drag), "queue-drag-source");
    gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(drag), GTK_PHASE_CAPTURE);
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(drag), GDK_BUTTON_PRIMARY);
    gtk_drag_source_set_actions(drag, GDK_ACTION_MOVE);
    g_signal_connect_object(drag, "prepare", G_CALLBACK(queue_drag_prepare), item, 0);
    g_signal_connect_object(drag, "drag-begin", G_CALLBACK(queue_drag_begin), data, 0);
    g_signal_connect_object(drag, "drag-end", G_CALLBACK(queue_drag_end), data, 0);
    g_signal_connect_object(drag, "drag-cancel", G_CALLBACK(queue_drag_cancel), data, 0);
    gtk_widget_add_controller(drag_surface, GTK_EVENT_CONTROLLER(drag));
    GtkDropTarget *drop = gtk_drop_target_new(G_TYPE_UINT64, GDK_ACTION_MOVE);
    gtk_event_controller_set_name(GTK_EVENT_CONTROLLER(drop), "queue-drop-target");
    g_signal_connect_object(drop, "accept", G_CALLBACK(queue_drop_accept), item, 0);
    g_signal_connect_object(drop, "enter", G_CALLBACK(queue_drop_motion), item, 0);
    g_signal_connect_object(drop, "motion", G_CALLBACK(queue_drop_motion), item, 0);
    g_signal_connect_object(drop, "leave", G_CALLBACK(queue_drop_leave), item, 0);
    g_signal_connect_object(drop, "drop", G_CALLBACK(queue_drop), item, 0);
    gtk_widget_add_controller(box, GTK_EVENT_CONTROLLER(drop));
    GtkPicture *picture;
    GtkWidget *cover = cover_new(40, &picture);
    gtk_widget_set_valign(cover, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(drag_surface), cover);
    GtkWidget *labels = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_hexpand(labels, TRUE);
    gtk_widget_set_valign(labels, GTK_ALIGN_CENTER);
    GtkWidget *title = label_new("", "heading");
    GtkWidget *subtitle = GTK_WIDGET(geezer_caption_new("queue-track-metadata", 30));
    GtkWidget *detail = label_new("", "dim-label");
    gtk_widget_set_name(detail, "queue-track-state");
    gtk_label_set_max_width_chars(GTK_LABEL(title), 20);
    gtk_label_set_max_width_chars(GTK_LABEL(detail), 20);
    gtk_box_append(GTK_BOX(labels), title);
    gtk_box_append(GTK_BOX(labels), subtitle);
    gtk_box_append(GTK_BOX(labels), detail);
    gtk_box_append(GTK_BOX(drag_surface), labels);
    GtkWidget *spinner = gtk_spinner_new();
    gtk_widget_set_valign(spinner, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(box), spinner);
    GtkWidget *play = icon_button("media-playback-start-symbolic", "Play track", NULL);
    GtkWidget *remove = icon_button("list-remove-symbolic", "Remove from Queue", NULL);
    GtkMenuButton *menu = GTK_MENU_BUTTON(gtk_menu_button_new());
    gtk_menu_button_set_icon_name(menu, "view-more-symbolic");
    gtk_widget_set_name(GTK_WIDGET(menu), "queue-track-menu");
    gtk_widget_set_tooltip_text(GTK_WIDGET(menu), "Queue track actions");
    gtk_accessible_update_property(GTK_ACCESSIBLE(menu), GTK_ACCESSIBLE_PROPERTY_LABEL, "Queue track actions", -1);
    gtk_widget_set_name(play, "queue-play-button");
    gtk_widget_set_name(remove, "queue-remove-button");
    gtk_widget_add_css_class(play, "flat");
    gtk_widget_add_css_class(remove, "flat");
    gtk_widget_add_css_class(GTK_WIDGET(menu), "flat");
    gtk_widget_set_valign(play, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(remove, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(GTK_WIDGET(menu), GTK_ALIGN_CENTER);
    g_signal_connect_object(play, "clicked", G_CALLBACK(queue_play_clicked), item, 0);
    g_signal_connect_object(remove, "clicked", G_CALLBACK(queue_remove_clicked), item, 0);
    gtk_box_append(GTK_BOX(box), play);
    gtk_box_append(GTK_BOX(box), remove);
    gtk_box_append(GTK_BOX(box), GTK_WIDGET(menu));
    GtkGesture *context = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(context), GDK_BUTTON_SECONDARY);
    g_signal_connect(context, "pressed", G_CALLBACK(context_pressed), menu);
    gtk_widget_add_controller(box, GTK_EVENT_CONTROLLER(context));
    gtk_box_append(GTK_BOX(outer), box);
    g_object_set_data(G_OBJECT(item), "application", data);
    g_object_set_data(G_OBJECT(item), "row-box", box);
    g_object_set_data(G_OBJECT(item), "section", section);
    g_object_set_data(G_OBJECT(item), "picture", picture);
    g_object_set_data(G_OBJECT(item), "title", title);
    g_object_set_data(G_OBJECT(item), "subtitle", subtitle);
    g_object_set_data(G_OBJECT(item), "detail", detail);
    g_object_set_data(G_OBJECT(item), "spinner", spinner);
    g_object_set_data(G_OBJECT(item), "play", play);
    g_object_set_data(G_OBJECT(item), "remove", remove);
    g_object_set_data(G_OBJECT(item), "drag-surface", drag_surface);
    g_object_set_data(G_OBJECT(item), "menu", menu);
    g_object_set_data(G_OBJECT(box), "menu", menu);
    gtk_list_item_set_child(item, outer);
}

static void queue_factory_bind(GtkSignalListItemFactory *factory, GtkListItem *item, gpointer data)
{
    (void)factory; (void)data;
    GeezerRow *row = gtk_list_item_get_item(item);
    g_object_set_data_full(G_OBJECT(item), "queue-row", g_object_ref(row), g_object_unref);
    g_object_set_data(G_OBJECT(g_object_get_data(G_OBJECT(item), "row-box")), "browser-row", row);
    gtk_menu_button_set_create_popup_func(g_object_get_data(G_OBJECT(item), "menu"), create_queue_menu, item, NULL);
    g_signal_connect_object(row, "changed", G_CALLBACK(queue_row_changed), item, 0);
    queue_row_changed(row, item);
}

static void queue_factory_unbind(GtkSignalListItemFactory *factory, GtkListItem *item, gpointer data)
{
    GeezerRow *row = g_object_get_data(G_OBJECT(item), "queue-row");
    if (row) g_signal_handlers_disconnect_by_data(row, item);
    clear_row_menu(g_object_get_data(G_OBJECT(item), "menu"));
    gtk_widget_remove_css_class(g_object_get_data(G_OBJECT(item), "row-box"), "queue-drop-before");
    gtk_widget_remove_css_class(g_object_get_data(G_OBJECT(item), "row-box"), "queue-drop-after");
    g_object_set_data(G_OBJECT(g_object_get_data(G_OBJECT(item), "row-box")), "browser-row", NULL);
    g_object_set_data_full(G_OBJECT(item), "queue-row", NULL, NULL);
    geezer_caption_set(g_object_get_data(G_OBJECT(item), "subtitle"), NULL, NULL, NULL, NULL, TRUE, FALSE);
    factory_unbind(factory, item, data);
}

static void queue_activated(GtkListView *view, guint position, GeezerApplication *self)
{
    (void)view;
    GeezerRow *row = g_list_model_get_item(G_LIST_MODEL(self->queue_rows), position);
    if (!row) return;
    geezer_controller_play_serial(self->controller, row->serial);
    g_object_unref(row);
}

static void queue_source_clicked(GtkButton *button, GeezerApplication *self)
{
    (void)button;
    /* Browse can emit signals synchronously; keep our own copy of provenance. */
    gchar *path = g_strdup(geezer_controller_source_path(self->controller));
    if (path && *path) navigate(self, path);
    g_free(path);
}

static GtkWidget *find_button(GtkSearchBar *bar, const gchar *name, const gchar *prompt)
{
    GtkWidget *button = gtk_toggle_button_new();
    gtk_button_set_icon_name(GTK_BUTTON(button), "edit-find-symbolic");
    gtk_widget_set_name(button, name);
    gtk_widget_add_css_class(button, "flat");
    gtk_widget_set_valign(button, GTK_ALIGN_START);
    gtk_widget_set_tooltip_text(button, prompt);
    gtk_accessible_update_property(GTK_ACCESSIBLE(button), GTK_ACCESSIBLE_PROPERTY_LABEL, prompt, -1);
    g_object_bind_property(bar, "search-mode-enabled", button, "active", G_BINDING_BIDIRECTIONAL);
    return button;
}

static void queue_find_changed(GtkEditable *entry, GParamSpec *spec G_GNUC_UNUSED, GeezerApplication *self)
{
    if (!self->window || !self->queue_find_bar || self->shutting_down ||
        GTK_WIDGET(entry) != gtk_search_bar_get_child(self->queue_find_bar)) return;
    self->queue_revision = G_MAXUINT64;
    refresh_queue(self);
}

static void build_queue(GeezerApplication *self, GtkBox *pane)
{
    GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_add_css_class(header, "queue-header");
    GtkWidget *labels = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_widget_set_hexpand(labels, TRUE);
    gtk_box_append(GTK_BOX(labels), label_new("Queue", "title-2"));
    self->queue_count = GTK_LABEL(label_new("", "dim-label"));
    gtk_box_append(GTK_BOX(labels), GTK_WIDGET(self->queue_count));
    gtk_box_append(GTK_BOX(header), labels);
    self->queue_find_bar = GTK_SEARCH_BAR(gtk_search_bar_new());
    gtk_box_append(GTK_BOX(header), find_button(self->queue_find_bar, "queue-find-button", "Find in Queue"));
    GtkMenuButton *actions = GTK_MENU_BUTTON(gtk_menu_button_new());
    gtk_widget_set_name(GTK_WIDGET(actions), "queue-actions");
    gtk_menu_button_set_icon_name(actions, "view-more-symbolic");
    gtk_widget_add_css_class(GTK_WIDGET(actions), "flat");
    gtk_widget_set_valign(GTK_WIDGET(actions), GTK_ALIGN_START);
    gtk_widget_set_tooltip_text(GTK_WIDGET(actions), "Queue actions");
    gtk_accessible_update_property(GTK_ACCESSIBLE(actions), GTK_ACCESSIBLE_PROPERTY_LABEL, "Queue actions", -1);
    GMenu *menu = g_menu_new();
    g_menu_append(menu, "Undo", "app.undo");
    g_menu_append(menu, "Save Queue as Playlist…", "app.queue-save");
    g_menu_append(menu, "Clear Up Next", "app.queue-clear");
    gtk_menu_button_set_menu_model(actions, G_MENU_MODEL(menu));
    g_object_unref(menu);
    gtk_box_append(GTK_BOX(header), GTK_WIDGET(actions));
    GtkWidget *close = icon_button("window-close-symbolic", "Close Queue", "app.queue");
    gtk_widget_add_css_class(close, "flat");
    gtk_widget_set_valign(close, GTK_ALIGN_START);
    gtk_box_append(GTK_BOX(header), close);
    gtk_box_append(pane, header);
    GtkSearchEntry *entry = search_entry_new("queue-find-entry", "Find in Queue");
    gtk_search_bar_set_child(self->queue_find_bar, GTK_WIDGET(entry));
    gtk_search_bar_set_key_capture_widget(self->queue_find_bar, GTK_WIDGET(pane));
    g_signal_connect_object(entry, "notify::text", G_CALLBACK(queue_find_changed), self, 0);
    gtk_box_append(pane, GTK_WIDGET(self->queue_find_bar));
    self->queue_source_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_add_css_class(self->queue_source_box, "queue-source");
    gtk_box_append(GTK_BOX(self->queue_source_box), label_new("Playing from", "dim-label"));
    self->queue_source = GTK_LABEL(label_new("", NULL));
    self->queue_source_button = gtk_button_new();
    gtk_widget_set_name(self->queue_source_button, "queue-source-button");
    gtk_widget_add_css_class(self->queue_source_button, "flat");
    gtk_widget_add_css_class(self->queue_source_button, "queue-source-link");
    gtk_button_set_child(GTK_BUTTON(self->queue_source_button), GTK_WIDGET(self->queue_source));
    gtk_label_set_max_width_chars(self->queue_source, 32);
    g_signal_connect(self->queue_source_button, "clicked", G_CALLBACK(queue_source_clicked), self);
    gtk_box_append(GTK_BOX(self->queue_source_box), self->queue_source_button);
    gtk_box_append(pane, self->queue_source_box);
    self->queue_stack = GTK_STACK(gtk_stack_new());
    gtk_widget_set_vexpand(GTK_WIDGET(self->queue_stack), TRUE);
    self->queue_rows = g_list_store_new(geezer_row_get_type());
    self->queue_selection = gtk_single_selection_new(G_LIST_MODEL(g_object_ref(self->queue_rows)));
    gtk_single_selection_set_autoselect(self->queue_selection, FALSE);
    gtk_single_selection_set_can_unselect(self->queue_selection, TRUE);
    GtkListItemFactory *factory = gtk_signal_list_item_factory_new();
    g_signal_connect(factory, "setup", G_CALLBACK(queue_factory_setup), self);
    g_signal_connect(factory, "bind", G_CALLBACK(queue_factory_bind), self);
    g_signal_connect(factory, "unbind", G_CALLBACK(queue_factory_unbind), self);
    /* A hidden pane has no row projection. Attach only after filling it on
     * reveal, so opening a window does not duplicate an unseen queue. */
    GtkWidget *list = gtk_list_view_new(NULL, factory);
    self->queue_list = GTK_LIST_VIEW(list);
    gtk_widget_set_name(list, "queue-list");
    gtk_widget_add_css_class(list, "queue-list");
    gtk_accessible_update_property(GTK_ACCESSIBLE(list), GTK_ACCESSIBLE_PROPERTY_LABEL, "Current track and upcoming queue", -1);
    gtk_list_view_set_single_click_activate(GTK_LIST_VIEW(list), FALSE);
    GtkEventController *keys = gtk_event_controller_key_new();
    gtk_event_controller_set_name(keys, "queue-shortcuts");
    gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
    g_signal_connect(keys, "key-pressed", G_CALLBACK(queue_shortcut_key), self);
    gtk_widget_add_controller(list, keys);
    g_signal_connect(list, "activate", G_CALLBACK(queue_activated), self);
    GtkWidget *scroll = gtk_scrolled_window_new();
    self->queue_scroll = GTK_SCROLLED_WINDOW(scroll);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), list);
    gtk_stack_add_named(self->queue_stack, scroll, "tracks");
    gtk_stack_add_named(self->queue_stack, gtk_label_new("No matching tracks"), "no-matches");
    AdwStatusPage *empty = ADW_STATUS_PAGE(adw_status_page_new());
    gtk_widget_set_name(GTK_WIDGET(empty), "queue-empty");
    gtk_widget_add_css_class(GTK_WIDGET(empty), "compact");
    adw_status_page_set_icon_name(empty, "view-list-symbolic");
    adw_status_page_set_title(empty, "Your queue is empty");
    adw_status_page_set_description(empty, "Play a track, choose Play All, or add music to your queue while browsing.");
    gtk_stack_add_named(self->queue_stack, GTK_WIDGET(empty), "empty");
    gtk_box_append(pane, GTK_WIDGET(self->queue_stack));
}

static gboolean replace_text(gchar **target, const gchar *value)
{
    if (!g_strcmp0(*target, value)) return FALSE;
    g_free(*target); *target = g_strdup(value);
    return TRUE;
}

static void cancel_queue_restore(GeezerApplication *self)
{
    if (self->queue_restore_tick && self->queue_list)
        gtk_widget_remove_tick_callback(GTK_WIDGET(self->queue_list), self->queue_restore_tick);
    self->queue_restore_tick = 0;
    self->queue_restore_attempts = 0;
}

static gboolean restore_queue_scroll(GtkWidget *widget, GdkFrameClock *clock, gpointer data)
{
    (void)clock;
    GeezerApplication *self = data;
    if (!self->layout.queue_open || !self->queue_scroll ||
        !g_list_model_get_n_items(G_LIST_MODEL(self->queue_rows))) {
        self->queue_scroll_value = 0;
        self->queue_restore_tick = 0;
        return G_SOURCE_REMOVE;
    }
    /* Let the rebuilt virtual list receive an allocation before clamping.
     * The saved value is deliberately small state, not retained row widgets. */
    if (++self->queue_restore_attempts < 3) return G_SOURCE_CONTINUE;
    if (gtk_widget_get_height(widget) <= 0) {
        if (self->queue_restore_attempts < 20) return G_SOURCE_CONTINUE;
        self->queue_scroll_value = 0;
        self->queue_restore_tick = 0;
        return G_SOURCE_REMOVE;
    }
    GtkAdjustment *adjustment = gtk_scrolled_window_get_vadjustment(self->queue_scroll);
    gdouble maximum = MAX(0., gtk_adjustment_get_upper(adjustment) - gtk_adjustment_get_page_size(adjustment));
    gtk_adjustment_set_value(adjustment, CLAMP(self->queue_scroll_value, 0., maximum));
    self->queue_restore_tick = 0;
    return G_SOURCE_REMOVE;
}

static gboolean set_queue_filtered(GeezerApplication *self, gboolean filtered)
{
    if (self->queue_filtered == filtered) return FALSE;
    self->queue_filtered = filtered;
    /* Relative moves are ambiguous when neighbouring tracks are hidden. */
    const gchar *moves[] = {"queue-up", "queue-down"};
    for (guint i = 0; i < G_N_ELEMENTS(moves); ++i) {
        GAction *action = g_action_map_lookup_action(G_ACTION_MAP(self), moves[i]);
        g_simple_action_set_enabled(G_SIMPLE_ACTION(action), !filtered);
    }
    refresh_queue_actions(self);
    return TRUE;
}

static void release_queue_projection(GeezerApplication *self)
{
    if (self->queue_list && gtk_list_view_get_model(self->queue_list)) {
        GeezerRow *selected = gtk_single_selection_get_selected_item(self->queue_selection);
        if (selected || !self->queue_filtered) self->queue_selected_serial = selected ? selected->serial : 0;
        if (self->queue_filtered) self->queue_scroll_value = 0;
        else if (!self->queue_restore_tick)
            self->queue_scroll_value = gtk_adjustment_get_value(
                gtk_scrolled_window_get_vadjustment(self->queue_scroll));
        gtk_list_view_set_model(self->queue_list, NULL);
    }
    cancel_queue_restore(self);
    g_clear_object(&self->current_queue_row);
    if (self->queue_rows) g_list_store_remove_all(self->queue_rows);
    set_queue_filtered(self, FALSE);
    self->queue_revision = G_MAXUINT64;
}

static void sync_queue_rows(GeezerApplication *self)
{
    GPtrArray *queue = geezer_controller_queue(self->controller);
    GeezerQueueItem *current = geezer_controller_current(self->controller);
    GeezerRow *selected = self->queue_selection ? gtk_single_selection_get_selected_item(self->queue_selection) : NULL;
    gboolean restoring = !gtk_list_view_get_model(self->queue_list);
    guint64 selected_serial = selected ? selected->serial :
        (restoring || self->queue_filtered) ? self->queue_selected_serial : 0;
    const gchar *query = gtk_editable_get_text(GTK_EDITABLE(gtk_search_bar_get_child(self->queue_find_bar)));
    gboolean filter_changed = set_queue_filtered(self, *query != '\0');
    guint start = current ? geezer_controller_current_index(self->controller) : 0;
    GPtrArray *old = g_ptr_array_new_with_free_func(g_object_unref);
    GHashTable *by_serial = g_hash_table_new(g_int64_hash, g_int64_equal);
    for (guint i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(self->queue_rows)); i++) {
        GeezerRow *row = g_list_model_get_item(G_LIST_MODEL(self->queue_rows), i);
        g_ptr_array_add(old, row);
        g_hash_table_insert(by_serial, &row->serial, row);
    }
    GPtrArray *desired = g_ptr_array_new_with_free_func(g_object_unref);
    g_clear_object(&self->current_queue_row);
    for (guint i = start; i < queue->len; i++) {
        GeezerQueueItem *item = g_ptr_array_index(queue, i);
        if (!local_find_matches(query, item->track->title, item->track->artist, item->track->album, NULL)) continue;
        GeezerRow *row = g_hash_table_lookup(by_serial, &item->serial);
        row = row ? g_object_ref(row) : g_object_new(geezer_row_get_type(), NULL);
        row->serial = item->serial;
        gboolean changed = replace_text(&row->title, item->track->title);
        if (row->position != i) { row->position = i; changed = TRUE; }
        changed |= replace_text(&row->subtitle, item->track->artist);
        changed |= replace_text(&row->album, item->track->album);
        changed |= replace_text(&row->artist_path, item->track->artist_path);
        changed |= replace_text(&row->album_path, item->track->album_path);
        changed |= replace_text(&row->art_uri, item->track->art_uri);
        gchar duration[32] = "";
        if (item->track->duration_us > 0) time_text(duration, sizeof duration, item->track->duration_us);
        changed |= replace_text(&row->detail, duration);
        gboolean is_current = item == current;
        if (row->current != is_current) { row->current = is_current; changed = TRUE; }
        gboolean first_upcoming = desired->len == (self->current_queue_row ? 1u : 0u);
        const gchar *section = is_current ? "Current" : first_upcoming ? "Up Next" : "";
        changed |= replace_text(&row->section, section);
        if (is_current) g_set_object(&self->current_queue_row, row);
        if (changed || filter_changed) g_signal_emit(row, row_changed_signal, 0);
        g_ptr_array_add(desired, row);
    }
    /* Keep unchanged objects and the unaffected ends of the list in place.
     * Neither transport progress nor play/pause emits items-changed. */
    guint prefix = 0, suffix = 0;
    while (prefix < MIN(old->len, desired->len) && old->pdata[prefix] == desired->pdata[prefix]) prefix++;
    while (suffix < MIN(old->len, desired->len) - prefix &&
           old->pdata[old->len - suffix - 1] == desired->pdata[desired->len - suffix - 1]) suffix++;
    if (prefix + suffix != old->len || prefix + suffix != desired->len)
        g_list_store_splice(self->queue_rows, prefix, old->len - prefix - suffix,
                            desired->len > prefix ? desired->pdata + prefix : NULL,
                            desired->len - prefix - suffix);
    if (self->queue_selection) {
        guint selected_position = GTK_INVALID_LIST_POSITION;
        for (guint i = 0; selected_serial && i < desired->len; ++i)
            if (((GeezerRow *)desired->pdata[i])->serial == selected_serial) { selected_position = i; break; }
        gtk_single_selection_set_selected(self->queue_selection, selected_position);
        self->queue_selected_serial = (self->queue_filtered || selected_position != GTK_INVALID_LIST_POSITION) ? selected_serial : 0;
        if (restoring && selected_serial && !self->queue_selected_serial)
            self->queue_scroll_value = 0;
    }
    if (!desired->len) {
        self->queue_scroll_value = 0;
        cancel_queue_restore(self);
    }
    guint shown = desired->len;
    g_hash_table_unref(by_serial);
    g_ptr_array_unref(old); g_ptr_array_unref(desired);
    gtk_stack_set_visible_child_name(self->queue_stack, shown ? "tracks" : queue->len ? "no-matches" : "empty");
    guint upcoming = queue->len - start - (current ? 1 : 0);
    gchar *count = self->queue_filtered ? g_strdup_printf("%u of %u tracks", shown, queue->len - start) :
                   upcoming ? g_strdup_printf("%u %s up next", upcoming, upcoming == 1 ? "track" : "tracks") :
                   g_strdup(current ? "End of queue" : "0 tracks");
    set_label(self->queue_count, count); g_free(count);
    gtk_widget_set_visible(self->queue_source_box, current != NULL);
    set_label(self->queue_source, text_or(geezer_controller_source_title(self->controller), "Queue"));
    const gchar *path = geezer_controller_source_path(self->controller);
    /* A new request for the same seed would open a different batch. */
    gtk_widget_set_sensitive(self->queue_source_button, path && *path && !geezer_track_mix_path_valid(path));
    gchar *source_label = g_strdup_printf("Browse %s", gtk_label_get_text(self->queue_source));
    gtk_widget_set_tooltip_text(self->queue_source_button, source_label);
    gtk_accessible_update_property(GTK_ACCESSIBLE(self->queue_source_button), GTK_ACCESSIBLE_PROPERTY_LABEL, source_label, -1);
    g_free(source_label);
    self->queue_revision = geezer_controller_queue_revision(self->controller);
}

static void refresh_queue(GeezerApplication *self)
{
    if (!self->window || !self->queue_rows || !self->layout.queue_open) return;
    if (self->queue_revision != geezer_controller_queue_revision(self->controller))
        sync_queue_rows(self);
    GeezerRow *row = self->current_queue_row;
    if (row) {
        GeezerPlayerState state = geezer_controller_state(self->controller);
        gboolean loading = geezer_controller_current_loading(self->controller);
        if (row->state != state || row->loading != loading) {
            row->state = state; row->loading = loading;
            g_signal_emit(row, row_changed_signal, 0);
        }
    }
    if (!gtk_list_view_get_model(self->queue_list)) {
        gtk_list_view_set_model(self->queue_list, GTK_SELECTION_MODEL(self->queue_selection));
        if (self->queue_scroll_value > 0 && g_list_model_get_n_items(G_LIST_MODEL(self->queue_rows))) {
            self->queue_restore_attempts = 0;
            self->queue_restore_tick = gtk_widget_add_tick_callback(GTK_WIDGET(self->queue_list),
                restore_queue_scroll, self, NULL);
        }
    }
}

static gboolean seek_changed(GtkRange *range, GtkScrollType scroll, gdouble value, GeezerApplication *self)
{
    (void)range; (void)scroll;
    if (self->updating) return FALSE;
    /* A handoff can refresh the slider synchronously. Do not let GTK's
     * default handler write the rejected target over the new position. */
    return !isfinite(value) || value < 0 ||
        !geezer_controller_seek(self->controller, (gint64)(value * G_USEC_PER_SEC));
}

static void volume_changed(GtkRange *range, GeezerApplication *self)
{
    if (self->updating) return;
    self->layout_fields |= LAYOUT_VOLUME;
    geezer_controller_set_volume(self->controller, gtk_range_get_value(range));
}

static void shuffle_toggled(GtkToggleButton *button, GeezerApplication *self)
{
    if (!self->updating)
        geezer_controller_set_shuffle(self->controller, gtk_toggle_button_get_active(button));
}

static void repeat_clicked(GtkButton *button, GeezerApplication *self)
{
    (void)button;
    GeezerRepeat repeat = geezer_controller_repeat(self->controller);
    geezer_controller_set_repeat(self->controller, (repeat + 1) % 3);
}

static void reveal_queue_item(GeezerApplication *self)
{
    g_action_group_change_action_state(G_ACTION_GROUP(self), "queue", g_variant_new_boolean(TRUE));
    gtk_search_bar_set_search_mode(self->queue_find_bar, FALSE);
    cancel_queue_restore(self);
    if (self->current_queue_row)
        gtk_list_view_scroll_to(self->queue_list, 0, GTK_LIST_SCROLL_NONE, NULL);
}

/* Only a title click may scroll. A future listing delivery must still belong
 * to that same occurrence; a newer navigation or track change cancels it. */
static void finish_source_reveal(GeezerApplication *self)
{
    const GeezerQueueItem *item = geezer_controller_current(self->controller);
    if (!self->reveal_serial || !self->window || self->pending_state) return;
    guint64 serial = self->reveal_serial;
    self->reveal_serial = 0;
    if (!item || serial != item->serial || g_strcmp0(item->source_path, self->browser_path)) return;
    const GeezerListing *listing = visible_listing(self);
    if (self->marker_position != GTK_INVALID_LIST_POSITION) {
        GListModel *model = G_LIST_MODEL(self->display_rows);
        guint i = provider_position_in(model, self->marker_position);
        if (i == GTK_INVALID_LIST_POSITION && self->browse_prefix && self->marker_position >= self->browse_prefix) {
            self->browse_prefix = self->marker_position + 1;
            if (self->browse_prefix == listing->length) self->browse_prefix = 0;
            if (!self->find_hidden) rebuild_rows(self);
            i = provider_position_in(model, self->marker_position);
        }
        if (i == GTK_INVALID_LIST_POSITION && self->find_hidden && gtk_list_view_get_model(self->browser_list)) {
            local_find_close(self);
            i = provider_position_in(model, self->marker_position);
        }
        if (i != GTK_INVALID_LIST_POSITION) {
            cancel_page_restore(self);
            if (adw_overlay_split_view_get_collapsed(self->queue_split))
                adw_overlay_split_view_set_show_sidebar(self->queue_split, FALSE);
            gtk_list_view_scroll_to(self->browser_list, i, GTK_LIST_SCROLL_NONE, NULL);
            return;
        }
    }
    if (listing->has_more && !listing->more_failed && listing->length >= self->reveal_min_length &&
        item->source_position >= listing->length && item->source_position < GEEZER_BROWSE_LIMIT) {
        self->reveal_serial = serial;
        self->reveal_min_length = listing->length + 1;
        if (!geezer_controller_browsing(self->controller))
            geezer_controller_browse(self->controller, self->browser_path, TRUE);
        return;
    }
    reveal_queue_item(self);
}

static void player_title_clicked(GtkButton *button, GeezerApplication *self)
{
    (void)button;
    const GeezerQueueItem *item = geezer_controller_current(self->controller);
    if (!item) return;
    const gchar *path = item->source_path;
    gboolean stable = path && (g_str_equal(path, "/loved") ||
            g_str_has_prefix(path, "/album/") || g_str_has_prefix(path, "/playlist/") || geezer_smart_path_valid(path));
    refresh_playback_marker(self, TRUE);
    if (self->marker_state != GEEZER_PLAYER_STOPPED && !self->pending_state && !g_strcmp0(path, self->browser_path) &&
        (stable || self->marker_position != GTK_INVALID_LIST_POSITION)) {
        self->reveal_serial = item->serial;
        self->reveal_min_length = 0;
        finish_source_reveal(self);
    } else if (self->marker_state != GEEZER_PLAYER_STOPPED && stable && item->source_position < GEEZER_BROWSE_LIMIT) {
        navigate_to(self, path, item->serial);
    } else {
        self->reveal_serial = 0;
        reveal_queue_item(self);
    }
}

static GtkWidget *pane_toggle(const gchar *name, const gchar *icon, const gchar *label,
                              const gchar *tip, const gchar *action)
{
    GtkWidget *toggle = gtk_toggle_button_new();
    gtk_widget_set_name(toggle, name);
    gtk_button_set_icon_name(GTK_BUTTON(toggle), icon);
    gtk_widget_set_tooltip_text(toggle, tip);
    gtk_accessible_update_property(GTK_ACCESSIBLE(toggle), GTK_ACCESSIBLE_PROPERTY_LABEL, label, -1);
    gtk_actionable_set_action_name(GTK_ACTIONABLE(toggle), action);
    return toggle;
}

static void fade_paintable(GtkPicture *picture, GParamSpec *spec G_GNUC_UNUSED, AdwAnimation *fade)
{
    if (!gtk_picture_get_paintable(picture)) {
        adw_animation_reset(fade);
        return;
    }
    AdwStyleManager *style = adw_style_manager_get_for_display(gtk_widget_get_display(GTK_WIDGET(picture)));
    if (adw_style_manager_get_high_contrast(style)) adw_animation_skip(fade);
    else if (adw_animation_get_state(fade) == ADW_ANIMATION_IDLE) adw_animation_play(fade);
}

static void clear_side_frame(GtkPicture *frame)
{
    gtk_picture_set_paintable(frame, NULL);
}

/* The outgoing page snapshot is transparent now that the artwork lives
 * behind both pages. Fade in the new text as the old text disappears. */
static void sync_side_opacity(GtkPicture *frame, GParamSpec *spec G_GNUC_UNUSED, GtkWidget *pages)
{
    gtk_widget_set_opacity(pages, gtk_picture_get_paintable(frame) ? 1. - gtk_widget_get_opacity(GTK_WIDGET(frame)) : 1.);
}

static void setup_picture_fade(GtkPicture *picture, gboolean fade_out)
{
    double from = fade_out ? 1. : 0.;
    gtk_widget_set_opacity(GTK_WIDGET(picture), from);
    AdwAnimation *fade = adw_timed_animation_new(GTK_WIDGET(picture), from, 1. - from, 160,
        adw_property_animation_target_new(G_OBJECT(picture), "opacity"));
    g_object_set_data_full(G_OBJECT(picture), "picture-fade", fade, g_object_unref);
    if (fade_out) {
        adw_timed_animation_set_easing(ADW_TIMED_ANIMATION(fade), ADW_EASE_IN_OUT_QUAD);
        g_signal_connect_object(fade, "done", G_CALLBACK(clear_side_frame), picture, G_CONNECT_SWAPPED);
    }
    g_signal_connect(picture, "notify::paintable", G_CALLBACK(fade_paintable), fade);
}

static GtkWidget *backdrop_picture(void)
{
    return g_object_new(GTK_TYPE_PICTURE, "content-fit", GTK_CONTENT_FIT_FILL,
        "can-target", FALSE, "accessible-role", GTK_ACCESSIBLE_ROLE_PRESENTATION, NULL);
}

/* Only the foreground determines the size. Clip the blur underneath
 * without clipping focus rings on the controls. */
static void add_backdrop(GtkOverlay *overlay, GtkWidget *backdrop, const gchar *style)
{
    gtk_widget_add_css_class(backdrop, style);
    gtk_overlay_add_overlay(overlay, backdrop);
    gtk_widget_insert_before(backdrop, GTK_WIDGET(overlay), gtk_overlay_get_child(overlay));
    gtk_overlay_set_clip_overlay(overlay, backdrop, TRUE);
}

static GtkPicture *other_cover(GtkStack *stack)
{
    GtkWidget *first = gtk_widget_get_first_child(GTK_WIDGET(stack));
    return GTK_PICTURE(first == gtk_stack_get_visible_child(stack) ? gtk_widget_get_next_sibling(first) : first);
}

static void release_faded_cover(GtkStack *stack, GParamSpec *spec G_GNUC_UNUSED)
{
    if (!gtk_stack_get_transition_running(stack)) gtk_picture_set_paintable(other_cover(stack), NULL);
}

static void player_cover_changed(GtkPicture *cover, GParamSpec *spec G_GNUC_UNUSED, GtkStack *stack)
{
    GdkPaintable *art = gtk_picture_get_paintable(cover);
    GtkPicture *current = GTK_PICTURE(gtk_stack_get_visible_child(stack));
    if (art == gtk_picture_get_paintable(current)) return;
    /* Changing tracks clears the cover before the new image arrives. If the
     * fade to blank is still running, fill its incoming layer instead. */
    if (!gtk_picture_get_paintable(current) && gtk_stack_get_transition_running(stack)) {
        gtk_picture_set_paintable(current, art);
        return;
    }
    GtkPicture *next = other_cover(stack);
    gtk_picture_set_paintable(next, art);
    gtk_stack_set_visible_child(stack, GTK_WIDGET(next));
    release_faded_cover(stack, NULL); /* No transition when animations are disabled. */
}

/* The renderer is available at map time. Cairo's full-width crossfades are costly. */
static void backdrop_mapped(GtkStack *stack)
{
    GskRenderer *renderer = gtk_native_get_renderer(gtk_widget_get_native(GTK_WIDGET(stack)));
    gtk_stack_set_transition_type(stack, GSK_IS_CAIRO_RENDERER(renderer) ?
        GTK_STACK_TRANSITION_TYPE_NONE : GTK_STACK_TRANSITION_TYPE_CROSSFADE);
}

static void add_player_backdrop(GtkOverlay *overlay, GtkPicture *cover)
{
    AdwStyleManager *style = adw_style_manager_get_for_display(gtk_widget_get_display(GTK_WIDGET(overlay)));
    GtkStack *tint = g_object_new(GTK_TYPE_STACK, "transition-duration", 250u,
        "can-target", FALSE, "accessible-role", GTK_ACCESSIBLE_ROLE_PRESENTATION, NULL);
    g_signal_connect(tint, "map", G_CALLBACK(backdrop_mapped), NULL);
    gtk_stack_add_child(tint, backdrop_picture());
    gtk_stack_add_child(tint, backdrop_picture());
    add_backdrop(overlay, GTK_WIDGET(tint), "player-backdrop");
    g_object_bind_property(style, "high-contrast", tint, "visible", G_BINDING_SYNC_CREATE | G_BINDING_INVERT_BOOLEAN);
    g_signal_connect(tint, "notify::transition-running", G_CALLBACK(release_faded_cover), NULL);
    g_signal_connect_object(cover, "notify::paintable", G_CALLBACK(player_cover_changed), tint, 0);
}

static void build_player_bar(GeezerApplication *self, GtkBox *bar)
{
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    GtkWidget *cover = gtk_overlay_new();
    gtk_widget_set_name(cover, "player-artwork");
    gtk_overlay_set_child(GTK_OVERLAY(cover), cover_new(48, &self->cover));
    setup_picture_fade(self->cover, FALSE);
    self->player_favourite = favourite_button_new("player-favourite-button");
    favourite_overlay_add(cover, self->player_favourite, 2);
    g_object_set_data(G_OBJECT(cover), "favourite", self->player_favourite);
    card_actions_setup(cover);
    gtk_box_append(GTK_BOX(row), cover);
    GtkWidget *metadata = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
    gtk_widget_set_hexpand(metadata, TRUE);
    GtkWidget *title = text_link_new("player-title-button", 38);
    self->track_title = GTK_LABEL(gtk_button_get_child(GTK_BUTTON(title)));
    gtk_widget_add_css_class(GTK_WIDGET(self->track_title), "player-title");
    gtk_widget_set_tooltip_text(title, "Show the current track");
    g_signal_connect(title, "clicked", G_CALLBACK(player_title_clicked), self);
    add_context_menu(title, self->player_favourite);
    add_context_menu(cover, self->player_favourite);
    self->track_subtitle = geezer_caption_new("player-metadata", 48);
    gtk_box_append(GTK_BOX(metadata), title);
    gtk_box_append(GTK_BOX(metadata), GTK_WIDGET(self->track_subtitle));
    gtk_box_append(GTK_BOX(row), metadata);
    self->track_quality = gtk_label_new(NULL);
    gtk_widget_add_css_class(self->track_quality, "dim-label");
    gtk_widget_set_name(self->track_quality, "player-quality");
    gtk_widget_add_css_class(self->track_quality, "caption");
    gtk_box_append(GTK_BOX(row), self->track_quality);
    self->shuffle_button = GTK_TOGGLE_BUTTON(gtk_toggle_button_new());
    gtk_button_set_icon_name(GTK_BUTTON(self->shuffle_button), "media-playlist-shuffle-symbolic");
    gtk_widget_set_tooltip_text(GTK_WIDGET(self->shuffle_button), "Shuffle");
    gtk_accessible_update_property(GTK_ACCESSIBLE(self->shuffle_button), GTK_ACCESSIBLE_PROPERTY_LABEL, "Shuffle", -1);
    g_signal_connect(self->shuffle_button, "toggled", G_CALLBACK(shuffle_toggled), self);
    gtk_box_append(GTK_BOX(row), GTK_WIDGET(self->shuffle_button));
    self->previous_button = icon_button("media-skip-backward-symbolic", "Previous", "app.previous");
    self->play_button = icon_button("media-playback-start-symbolic", "Play or Pause", "app.play-pause");
    self->next_button = icon_button("media-skip-forward-symbolic", "Next", "app.next");
    gtk_widget_add_css_class(self->play_button, "suggested-action");
    gtk_widget_add_css_class(self->play_button, "circular");
    gtk_box_append(GTK_BOX(row), self->previous_button);
    gtk_box_append(GTK_BOX(row), self->play_button);
    gtk_box_append(GTK_BOX(row), self->next_button);
    self->repeat_button = icon_button("media-playlist-repeat-symbolic", "Repeat: Off", NULL);
    g_signal_connect(self->repeat_button, "clicked", G_CALLBACK(repeat_clicked), self);
    gtk_box_append(GTK_BOX(row), self->repeat_button);
    GtkWidget *lyrics = pane_toggle("lyrics-toggle", "audio-input-microphone-symbolic", "Lyrics",
                                    "Show or hide Lyrics (Ctrl+L)", "app.lyrics");
    g_object_bind_property(g_action_map_lookup_action(G_ACTION_MAP(self), "lyrics"), "enabled",
                           lyrics, "visible", G_BINDING_SYNC_CREATE);
    gtk_box_append(GTK_BOX(row), lyrics);
    self->queue_toggle = pane_toggle("queue-toggle", "view-list-symbolic", "Queue",
                                     "Show or hide Queue (Ctrl+J)", "app.queue");
    gtk_box_append(GTK_BOX(row), self->queue_toggle);
    GtkWidget *volume_icon = gtk_image_new_from_icon_name("audio-volume-high-symbolic");
    gtk_widget_set_margin_start(volume_icon, 12);
    gtk_box_append(GTK_BOX(row), volume_icon);
    self->volume = GTK_RANGE(gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 1, 0.01));
    gtk_scale_set_draw_value(GTK_SCALE(self->volume), FALSE);
    gtk_widget_set_size_request(GTK_WIDGET(self->volume), 85, -1);
    gtk_accessible_update_property(GTK_ACCESSIBLE(self->volume), GTK_ACCESSIBLE_PROPERTY_LABEL, "Volume", -1);
    g_signal_connect(self->volume, "value-changed", G_CALLBACK(volume_changed), self);
    gtk_box_append(GTK_BOX(row), GTK_WIDGET(self->volume));
    gtk_box_append(bar, row);
    GtkWidget *progress = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    self->elapsed = GTK_LABEL(label_new("0:00", "elapsed"));
    self->remaining = GTK_LABEL(label_new("0:00", "elapsed"));
    gtk_label_set_width_chars(self->elapsed, 5);
    gtk_label_set_width_chars(self->remaining, 5);
    gtk_box_append(GTK_BOX(progress), GTK_WIDGET(self->elapsed));
    self->seek = GTK_RANGE(gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 1, 1));
    gtk_widget_set_name(GTK_WIDGET(self->seek), "player-position");
    gtk_scale_set_draw_value(GTK_SCALE(self->seek), FALSE);
    gtk_widget_set_hexpand(GTK_WIDGET(self->seek), TRUE);
    gtk_accessible_update_property(GTK_ACCESSIBLE(self->seek), GTK_ACCESSIBLE_PROPERTY_LABEL, "Track position", -1);
    g_signal_connect(self->seek, "change-value", G_CALLBACK(seek_changed), self);
    gtk_box_append(GTK_BOX(progress), GTK_WIDGET(self->seek));
    gtk_box_append(GTK_BOX(progress), GTK_WIDGET(self->remaining));
    gtk_box_append(bar, progress);
}

static GeezerRow *row_from_entry(GeezerApplication *self, const GeezerEntry *entry,
                                  guint position, const gchar *context)
{
    GeezerRow *row = g_object_new(geezer_row_get_type(), NULL);
    row->kind = entry->kind;
    row->playlist_followable = entry->playlist_followable;

    row->path = g_strdup(entry->path);
    row->title = g_strdup(entry->title);
    row->subtitle = g_strdup(entry->subtitle);
    row->album = g_strdup(entry->album);
    row->detail = g_strdup(entry->detail);
    gboolean album_track = entry->kind == GEEZER_ENTITY_TRACK && context && g_str_has_prefix(context, "/album/");
    row->art_uri = album_track ? NULL : g_strdup(entry->art_uri);
    /* Preserve supplied disk-relative numbers; use album order only if absent. */
    if (album_track) {
        row->track_number = entry->track_number ? entry->track_number : position + 1;
        row->disk_number = entry->disk_number;
    }
    row->unavailable = entry->unavailable;
    row->play_path = row->unavailable ? NULL : g_strdup(entry->play_path);
    row->artist_path = g_strdup(entry->artist_path);
    row->album_path = g_strdup(entry->album_path);
    row->artists = geezer_artist_credits_copy(entry->artists, entry->n_artists);
    row->n_artists = entry->n_artists;
    row->artists_known = entry->artists_known;
    row->position = position;
    row->listing_path = context ? g_ref_string_new_intern(context) : NULL;
    row->listing_revision = self->listing_revision;
    return row;
}

static void preview_track_activated(GtkListBox *list, GtkListBoxRow *item, GeezerApplication *self)
{
    (void)list;
    GtkWidget *box = gtk_list_box_row_get_child(item);
    GeezerRow *row = g_object_get_data(G_OBJECT(box), "browser-row");
    if (row) activate_browser_row(self, row);
}

static void preview_release_activated(GtkFlowBox *flow, GtkFlowBoxChild *child, GeezerApplication *self)
{
    (void)flow;
    GeezerRow *row = g_object_get_data(G_OBJECT(gtk_flow_box_child_get_child(child)), "browser-row");
    if (!row || !row->path) return;
    GVariant *target = g_variant_ref_sink(g_variant_new_string(row->path));
    g_action_group_activate_action(G_ACTION_GROUP(self), "browse", target);
    g_variant_unref(target);
}

static GtkWidget *section_heading(const gchar *title, const gchar *label, const gchar *path)
{
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_add_css_class(box, "section-heading");
    GtkWidget *heading = label_new(title, "title-3");
    gtk_widget_set_hexpand(heading, TRUE);
    gtk_box_append(GTK_BOX(box), heading);
    if (path && *path) {
        GtkWidget *button = gtk_button_new_with_label(label);
        gtk_widget_add_css_class(button, "flat");
        set_browse_target(button, path);
        gtk_box_append(GTK_BOX(box), button);
    }
    return box;
}

static void place_heading_control(GtkWidget *control, GtkWidget *heading)
{
    GtkWidget *parent = gtk_widget_get_parent(control);
    if (parent == heading) return;
    g_object_ref(control);
    if (parent) gtk_box_remove(GTK_BOX(parent), control);
    gtk_box_append(GTK_BOX(heading), control);
    g_object_unref(control);
}

static const GeezerListing *visible_listing(GeezerApplication *self)
{
#ifdef GEEZER_TESTING
    if (self->test_listing) return self->test_listing;
#endif
    return geezer_controller_listing(self->controller);
}

static void create_catalogue_rows(GeezerApplication *self)
{
    self->rows = g_list_store_new(geezer_row_get_type());
    self->row_sections = g_list_store_new(GTK_TYPE_SLICE_LIST_MODEL);
    self->sectioned_rows = gtk_flatten_list_model_new(G_LIST_MODEL(g_object_ref(self->row_sections)));
}

/* Native sections reference contiguous ranges of the same owned rows. There
 * are no heading entries, extra track copies or changes to provider indices. */
static void update_row_sections(GeezerApplication *self, GPtrArray *rows, gboolean disks)
{
    guint count = g_list_model_get_n_items(G_LIST_MODEL(self->row_sections));
    GPtrArray *sections = g_ptr_array_new_with_free_func(g_object_unref);
    guint prefix = 0;
    for (guint start = 0; start < rows->len;) {
        guint end = rows->len;
        if (disks) {
            guint disk = ((GeezerRow *)rows->pdata[start])->disk_number;
            end = start + 1;
            while (end < rows->len && ((GeezerRow *)rows->pdata[end])->disk_number == disk) ++end;
        }
        GtkSliceListModel *slice = sections->len < count ?
            g_list_model_get_item(G_LIST_MODEL(self->row_sections), sections->len) : NULL;
        if (slice && (gtk_slice_list_model_get_model(slice) != G_LIST_MODEL(self->rows) ||
                      gtk_slice_list_model_get_offset(slice) != start)) g_clear_object(&slice);
        if (slice) {
            if (prefix == sections->len) ++prefix;
            if (end - start < gtk_slice_list_model_get_size(slice))
                gtk_slice_list_model_set_size(slice, end - start);
        } else slice = gtk_slice_list_model_new(G_LIST_MODEL(g_object_ref(self->rows)), start, end - start);
        g_ptr_array_add(sections, slice);
        start = end;
    }
    if (prefix != count || prefix != sections->len)
        g_list_store_splice(self->row_sections, prefix, count - prefix,
            sections->len > prefix ? sections->pdata + prefix : NULL, sections->len - prefix);
    /* Expand only after obsolete ranges are removed, so a disk regrouping
     * cannot momentarily project the same songs twice. */
    for (guint i = 0; i < sections->len; ++i) {
        GtkSliceListModel *slice = sections->pdata[i];
        guint end = i + 1 < sections->len ? gtk_slice_list_model_get_offset(sections->pdata[i + 1]) : rows->len;
        gtk_slice_list_model_set_size(slice, end - gtk_slice_list_model_get_offset(slice));
    }
    g_ptr_array_unref(sections);
}

static void album_header_setup(GtkSignalListItemFactory *factory, GtkListHeader *header, gpointer data)
{
    (void)factory; (void)data;
    GtkWidget *label = label_new("", "heading");
    gtk_widget_set_name(label, "album-disk-heading");
    gtk_widget_add_css_class(label, "album-disk-heading");
    gtk_widget_set_can_target(label, FALSE);
    gtk_list_header_set_child(header, label);
}

static void album_header_bind(GtkSignalListItemFactory *factory, GtkListHeader *header, gpointer data)
{
    (void)factory; (void)data;
    GeezerRow *row = gtk_list_header_get_item(header);
    GtkWidget *label = gtk_list_header_get_child(header);
    gchar text[32] = "";
    if (row && row->disk_number) g_snprintf(text, sizeof text, "Disk %u", row->disk_number);
    gtk_label_set_text(GTK_LABEL(label), text);
    gtk_widget_set_visible(label, text[0] != '\0');
}

typedef enum {
    SORT_FIXED, SORT_LIBRARY, SORT_RELEVANCE, SORT_RELEVANCE_WITH_DATE, SORT_TOP_TRACKS
} CatalogueSortMenu;

static CatalogueSortMenu catalogue_sort_menu(const gchar *path, const GeezerListing *listing)
{
    if (!path || listing->kind == GEEZER_ENTITY_PLAYLIST || listing->kind == GEEZER_ENTITY_ALBUM ||
        listing->search_all) return SORT_FIXED;
    if (!strcmp(path, "/albums") || !strcmp(path, "/artists") || !strcmp(path, "/playlists")) return SORT_LIBRARY;
    if (g_str_has_prefix(path, "/artist/")) {
        if (g_str_has_suffix(path, "/top")) return SORT_TOP_TRACKS;
        if (g_str_has_suffix(path, "/related")) return SORT_RELEVANCE;
    }
    GeezerSearchFilter filter;
    if (geezer_search_parse_route(path, NULL, &filter) && filter != GEEZER_SEARCH_ALL)
        return filter == GEEZER_SEARCH_TRACK || filter == GEEZER_SEARCH_ALBUM ? SORT_RELEVANCE_WITH_DATE : SORT_RELEVANCE;
    return SORT_FIXED;
}

static const gchar *find_query(GeezerApplication *self)
{ return gtk_editable_get_text(GTK_EDITABLE(self->local_find_entry)); }

static gboolean local_find_matches(const gchar *query, const gchar *title, const gchar *artist,
                                   const gchar *album, const gchar *extra)
{
    if (!*query) return TRUE;
    g_autofree gchar *fields = g_strjoin(" ", text_or(title, ""), text_or(artist, ""),
                                        text_or(album, ""), text_or(extra, ""), NULL);
    g_autofree gchar *valid = g_utf8_make_valid(fields, -1);
    return g_str_match_string(query, valid, TRUE);
}

static gboolean track_matches(const gchar *query, const gchar *title, const gchar *artist, const gchar *album,
                              const gchar *detail, const GeezerArtistCredit *artists, gsize n_artists)
{
    g_autoptr(GString) extra = NULL;
    if (n_artists) {
        extra = g_string_new(detail);
        for (gsize i = 0; i < n_artists; ++i)
            g_string_append_printf(extra, " %s", text_or(artists[i].name, ""));
    }
    return local_find_matches(query, title, artist, album, extra ? extra->str : detail);
}

static gsize library_size(const GeezerListing *listing)
{
    if (listing->local_snapshot || listing->offset_pages) return geezer_listing_retained(listing);
    return listing->playlist_order ? listing->playlist_total : listing->saved_total;
}

static gboolean published_card(gpointer item, gpointer data)
{
    const GByteArray *cards = data;
    guint index = ((GeezerRow *)item)->position;
    return index < cards->len && cards->data[index];
}

/* Keep explicit picks outside the ordinary batch, including on later scrolls
 * and sorts. A replacement listing must never inherit raw provider positions. */
static GtkBitset *catalogue_picks(GeezerApplication *self)
{
    if (self->find_hidden) {
        GtkBitset *picks = gtk_bitset_copy(self->find_hidden);
        if (self->find_single != GTK_INVALID_LIST_POSITION && (self->find_limit || !self->selection_mode))
            gtk_bitset_add(picks, self->find_single);
        return picks;
    }
    return self->selection ? source_selection(self, browser_selection(self)) : NULL;
}

static void clear_catalogue_index(CatalogueIndex *index)
{
    geezer_catalogue_order_clear(&index->order);
    g_clear_pointer(&index->counts, g_hash_table_unref);
    g_clear_pointer(&index->occurrences, g_free);
    g_clear_pointer(&index->hits, g_byte_array_unref);
    index->length = 0;
}

/* Only a growing index needs to own paths across controller deliveries.
 * Once complete, the occurrence numbers alone suffice for subsequent edits. */
static void index_occurrences(CatalogueIndex *index, const GeezerEntry *entries, guint end, gboolean growing)
{
    if (end <= index->length) return;
    gboolean own = growing || index->counts;
    if (!index->counts) {
        index->length = 0;
        index->counts = g_hash_table_new_full(g_str_hash, g_str_equal, own ? g_free : NULL, NULL);
    }
    index->occurrences = g_renew(guint, index->occurrences, end);
    for (guint i = index->length; i < end; ++i) {
        const gchar *path = text_or(entries[i].path, "");
        guint count = GPOINTER_TO_UINT(g_hash_table_lookup(index->counts, path));
        index->occurrences[i] = count;
        g_hash_table_insert(index->counts, own ? g_strdup(path) : (gpointer)path, GUINT_TO_POINTER(count + 1));
    }
    index->length = end;
    if (!growing) g_clear_pointer(&index->counts, g_hash_table_unref);
}

/* A sorted view owns rows, never the provider's listing. Occurrence numbers
 * are assigned before sorting so duplicate paths remain distinct. */
static void rebuild_catalogue_rows(GeezerApplication *self, const GeezerListing *listing)
{
    /* These overview pages create only their displayed preview cards. An
     * unattached list model would duplicate every entry without displaying
     * it. Drop the previous page's rows as well as its disk-section wrappers. */
    if (!g_strcmp0(self->browser_path, "/") ||
        listing->kind == GEEZER_ENTITY_ARTIST || listing->search_all) {
        g_list_store_remove_all(self->row_sections);
        g_list_store_remove_all(self->rows);
        return;
    }
    if (self->catalogue_sort != GEEZER_CATALOGUE_SORT_PROVIDER && catalogue_sort_menu(self->browser_path, listing) == SORT_FIXED)
        self->catalogue_sort = GEEZER_CATALOGUE_SORT_PROVIDER;
    /* Find sorts the retained metadata without advancing the browse prefix or
     * requesting dates. Keep selected results in order even when hidden. */
    gsize shown = self->browse_prefix ? self->browse_prefix : geezer_listing_loaded_count(listing);
    gsize retained = library_size(listing);
    const gchar *query = retained && self->find_limit ? find_query(self) : NULL;
    g_autoptr(GtkBitset) picks = query || retained > shown ? catalogue_picks(self) : NULL;
    gboolean snapshot = listing->saved_total && !listing->offset_pages;
    gboolean artist_az = snapshot && self->catalogue_sort == GEEZER_CATALOGUE_SORT_TITLE_ASC &&
        !g_strcmp0(self->browser_path, "/artists");
    gboolean by_rank = listing->playlist_order || artist_az || listing->local_snapshot;
    gboolean late = picks && !gtk_bitset_is_empty(picks) && (by_rank || gtk_bitset_get_maximum(picks) >= shown);
    gsize length = query || late ? retained : shown;
    gsize sort_length = by_rank ? geezer_listing_retained(listing) : length;
    gboolean presorted = listing->playlist_order || self->catalogue_sort == GEEZER_CATALOGUE_SORT_PROVIDER ||
        (snapshot && self->catalogue_sort == GEEZER_CATALOGUE_SORT_ADDED);
    /* A saved-album page already in flight can still change dates. Only
     * append-only reads may reuse sort keys, occurrence counts and hits. */
    gboolean reuse = self->find_hidden && (listing->local_snapshot || listing->offset_pages) &&
        (!listing->saved_total || page_controls_idle(self));
    CatalogueIndex temporary = {0}, *index = reuse ? &self->find_index : &temporary;
    if (!presorted) geezer_catalogue_order_update(&index->order, listing->entries, sort_length, self->catalogue_sort);
    const guint *order = presorted ? listing->playlist_order : index->order.indices;
    if (!listing->playlist_order) /* Verified playlist paths are unique. */
        index_occurrences(index, listing->entries, order ? sort_length : length, query && reuse && geezer_listing_find_more(listing));
    GPtrArray *old = g_ptr_array_new_with_free_func(g_object_unref);
    GHashTable *by_position = g_hash_table_new(g_direct_hash, g_direct_equal);
    for (guint i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(self->rows)); ++i) {
        GeezerRow *row = g_list_model_get_item(G_LIST_MODEL(self->rows), i);
        g_ptr_array_add(old, row);
        if (row->listing_revision == self->listing_revision)
            g_hash_table_insert(by_position, GUINT_TO_POINTER(row->position), row);
    }
    GPtrArray *rows = g_ptr_array_new_with_free_func(g_object_unref);
    g_autoptr(GByteArray) cards = query || (listing->playlist_order && (late || self->find_hidden)) ?
        g_byte_array_new_take(g_new0(guint8, sort_length), sort_length) : NULL;
    if (query && reuse) {
        if (!index->hits) index->hits = g_byte_array_new();
        for (gsize i = index->hits->len; i < length; ++i) {
            const GeezerEntry *e = &listing->entries[i];
            guint8 hit = track_matches(query, e->title, e->subtitle, e->album, e->detail, e->artists, e->n_artists);
            g_byte_array_append(index->hits, &hit, 1);
        }
    }
    self->find_matches = 0;
    for (gsize j = 0; j < length; ++j) {
        guint i = order ? order[j] : (guint)j;
        const GeezerEntry *entry = &listing->entries[i];
        if (self->playlist_filter && entry->playlist_group != self->playlist_filter) continue;
        if (query) {
            if (index->hits ? index->hits->data[i] :
                local_find_matches(query, entry->title, entry->subtitle, entry->album, entry->detail))
                cards->data[i] = ++self->find_matches <= self->find_limit;
            if (!cards->data[i] && !gtk_bitset_contains(picks, i)) continue;
        } else {
            if ((by_rank ? j : i) >= shown && (!picks || !gtk_bitset_contains(picks, i))) continue;
            if (cards) cards->data[i] = TRUE;
        }
        GeezerRow *row = g_hash_table_lookup(by_position, GUINT_TO_POINTER(i));
        if (row && !g_strcmp0(row->detail, entry->detail)) row = g_object_ref(row);
        else {
            row = row_from_entry(self, entry, i,
                listing->playable && entry->kind == GEEZER_ENTITY_TRACK ?
                    self->browser_path : NULL);
            row->occurrence = index->occurrences ? index->occurrences[i] : 0;
        }
        g_ptr_array_add(rows, row);
    }
    guint prefix = 0, suffix = 0;
    while (prefix < MIN(old->len, rows->len) && old->pdata[prefix] == rows->pdata[prefix]) prefix++;
    while (suffix < MIN(old->len, rows->len) - prefix &&
           old->pdata[old->len - suffix - 1] == rows->pdata[rows->len - suffix - 1]) suffix++;
    gboolean changing = self->changing_selection;
    self->changing_selection = TRUE;
    if (cards && listing->playlist_order) geezer_controller_set_playlist_cards(self->controller, cards);
    if (query) {
        g_autoptr(GtkCustomFilter) filter = gtk_custom_filter_new(published_card,
            g_byte_array_ref(cards), (GDestroyNotify)g_byte_array_unref);
        gtk_filter_list_model_set_filter(self->display_rows, GTK_FILTER(filter));
    }
    gboolean disks = listing->kind == GEEZER_ENTITY_ALBUM && listing->album_multiple_disks;
    /* A splice in the middle of several live slices changes their contents
     * together, but GtkFlattenListModel receives their notifications one at a
     * time. Publish a populated replacement instead. A pure append is beyond
     * every existing slice, so pagination can keep its rows and selection. */
    if (prefix < old->len && (disks || g_list_model_get_n_items(G_LIST_MODEL(self->row_sections)) > 1)) {
        GListStore *replacement = g_list_store_new(geezer_row_get_type());
        if (rows->len) g_list_store_splice(replacement, 0, 0, rows->pdata, rows->len);
        g_object_unref(self->rows); /* Existing slices retain the old store. */
        self->rows = replacement;
    } else if (prefix + suffix != old->len || prefix + suffix != rows->len) {
        g_list_store_splice(self->rows, prefix, old->len - prefix - suffix,
            rows->len > prefix ? rows->pdata + prefix : NULL, rows->len - prefix - suffix);
    }
    /* Never attach a new disk slice over rows that have not arrived yet. */
    update_row_sections(self, rows, disks);
    self->changing_selection = changing;
    g_hash_table_unref(by_position);
    g_ptr_array_unref(old);
    g_ptr_array_unref(rows);
    clear_catalogue_index(&temporary);
}

static void set_catalogue_context(GeezerApplication *self, const gchar *path, guint64 generation)
{
    /* Provider indices remain valid through presentation sorting and clean
     * continuation. A fresh same-path snapshot (including edited Favourites)
     * starts new row/action identities even if its first entries look equal. */
    if (!self->catalogue_valid || generation != self->catalogue_generation ||
        g_strcmp0(path, self->browser_path)) ++self->listing_revision;
    self->catalogue_generation = generation;
    self->catalogue_valid = TRUE;
    gchar *new_path = g_strdup(path);
    g_free(self->browser_path);
    self->browser_path = new_path;
}

static void add_sort_choice(GeezerApplication *self, const gchar **options, GeezerCatalogueSort sort, const gchar *label)
{
    options[self->sort_choices_length] = label;
    self->sort_choices[self->sort_choices_length++] = sort;
}

static guint catalogue_sort_options(GeezerApplication *self, const GeezerListing *listing,
                                     const gchar **options)
{
    self->sort_choices_length = 0;
    CatalogueSortMenu menu = catalogue_sort_menu(self->browser_path, listing);
    if (menu == SORT_FIXED) return GTK_INVALID_LIST_POSITION;
    if (menu == SORT_LIBRARY) {
        gboolean albums = !strcmp(self->browser_path, "/albums");
        gboolean playlists = !strcmp(self->browser_path, "/playlists");
        add_sort_choice(self, options, GEEZER_CATALOGUE_SORT_ADDED, "Recently added");
        if (playlists && self->playlist_filter == GEEZER_PLAYLIST_PERSONAL)
            add_sort_choice(self, options, GEEZER_CATALOGUE_SORT_PLAYLIST_UPDATED, "Recently updated");
        add_sort_choice(self, options, GEEZER_CATALOGUE_SORT_TITLE_ASC, albums ? "A-Z (album)" : "A–Z");
        if (albums) {
            add_sort_choice(self, options, GEEZER_CATALOGUE_SORT_ARTIST_ASC, "A-Z (artist)");
            add_sort_choice(self, options, GEEZER_CATALOGUE_SORT_DATE_DESC, "Release date");
        }
    } else {
        add_sort_choice(self, options, GEEZER_CATALOGUE_SORT_PROVIDER, menu == SORT_TOP_TRACKS ? "Popularity" : "Relevance");
        add_sort_choice(self, options, GEEZER_CATALOGUE_SORT_TITLE_ASC, "A-Z");
        if (menu == SORT_TOP_TRACKS || menu == SORT_RELEVANCE_WITH_DATE)
            add_sort_choice(self, options, GEEZER_CATALOGUE_SORT_DATE_DESC, "Release date");
    }
    for (guint i = 0; i < self->sort_choices_length; ++i)
        if (self->sort_choices[i] == self->catalogue_sort) return i;
    self->catalogue_sort = self->sort_choices[0];
    return 0;
}

static const struct { const gchar *label; GeezerReleaseOrder order; } release_choices[] = {
    {"Release date", GEEZER_RELEASE_ORDER_DATE}, {"A-Z", GEEZER_RELEASE_ORDER_ALPHA},
    {"Most played", GEEZER_RELEASE_ORDER_RANK}
};

static gsize update_catalogue_controls(GeezerApplication *self, const GeezerListing *listing)
{
    gsize visible_count = self->browse_prefix ? self->browse_prefix : geezer_listing_loaded_count(listing);
    if (self->playlist_filter && !listing->playlist_order) {
        visible_count = 0;
        for (gsize i = 0; i < listing->length; ++i)
            if (listing->entries[i].playlist_group == self->playlist_filter) ++visible_count;
    }
    gboolean artist = listing->kind == GEEZER_ENTITY_ARTIST;
    gboolean available = artist || (!listing->search_all && g_strcmp0(self->browser_path, "/") && visible_count);

    self->selection_allowed = available && !artist;
    if (!self->selection_allowed) set_selection_mode(self, FALSE);
    const gchar *options[MAX(GEEZER_CATALOGUE_SORT_COUNT, G_N_ELEMENTS(release_choices)) + 1] = {NULL};
    guint selected = 0;
    if (artist) {
        for (guint i = 0; i < G_N_ELEMENTS(release_choices); ++i) {
            options[i] = release_choices[i].label;
            if (listing->release_order == release_choices[i].order) selected = i;
        }
    } else selected = catalogue_sort_options(self, listing, options);
    self->changing_sort = TRUE;
    /* A sort re-renders the listing from inside notify::selected. Replacing
     * the dropdown model here would destroy GTK's notifying selection. */
    GtkStringList *model = GTK_STRING_LIST(gtk_drop_down_get_model(self->sort_dropdown));
    guint count = g_list_model_get_n_items(G_LIST_MODEL(model)), prefix = 0;
    while (prefix < count && options[prefix] &&
           !strcmp(gtk_string_list_get_string(model, prefix), options[prefix])) ++prefix;
    if (prefix != count || options[prefix])
        gtk_string_list_splice(model, prefix, count - prefix, options + prefix);
    gtk_drop_down_set_selected(self->sort_dropdown, selected);
    self->changing_sort = FALSE;
    gsize saved_artists = !g_strcmp0(self->browser_path, "/artists") ? listing->saved_total : 0;
    gboolean global_saved = listing->saved_total && !listing->offset_pages && !listing->saved_partial &&
        (saved_artists || self->catalogue_sort == GEEZER_CATALOGUE_SORT_ADDED);
    gtk_widget_set_tooltip_text(GTK_WIDGET(self->sort_dropdown), artist ? "Sort discography" :
        listing->playlist_order ? "Sort playlists" : global_saved ? "Sort library" : "Sort loaded results");
    gtk_widget_set_sensitive(GTK_WIDGET(self->sort_dropdown), artist ? !self->pending_state &&
        !geezer_controller_browsing(self->controller) : available && MAX(visible_count, saved_artists) > 1);
    gboolean sortable = available && options[0];
    gtk_widget_set_visible(GTK_WIDGET(self->sort_dropdown), sortable);
    gtk_widget_set_visible(self->select_toggle, self->selection_mode);
    gtk_widget_set_visible(GTK_WIDGET(self->sort_scope), sortable && !artist && !listing->playlist_order && !global_saved &&
        (listing->has_more || (listing->offset_pages && self->browse_prefix) || listing->saved_partial ||
         !g_strcmp0(self->browser_path, "/playlists")));
    const gchar *actions[] = {"select", "select-item", "select-all", "select-none", "selection-next", "selection-append"};
    for (guint i = 0; i < G_N_ELEMENTS(actions); ++i) {
        GAction *action = g_action_map_lookup_action(G_ACTION_MAP(self), actions[i]);
        if (action) g_simple_action_set_enabled(G_SIMPLE_ACTION(action), self->selection_allowed);
    }
    return visible_count;
}

static void catalogue_sort_changed(GObject *object, GParamSpec *spec, GeezerApplication *self)
{
    (void)object; (void)spec;
    if (self->changing_sort || !self->rows || !self->browser_path) return;
    guint choice = gtk_drop_down_get_selected(self->sort_dropdown);
    const GeezerListing *listing = visible_listing(self);
    if (listing->kind == GEEZER_ENTITY_ARTIST) {
        if (choice >= G_N_ELEMENTS(release_choices) || listing->release_order == release_choices[choice].order) return;
        if (self->pending_state || geezer_controller_browsing(self->controller)) {
            update_catalogue_controls(self, listing);
            return;
        }
        geezer_controller_set_release_order(self->controller, release_choices[choice].order);
    } else {
        if (choice >= self->sort_choices_length || self->catalogue_sort == self->sort_choices[choice]) return;
        gboolean playlists = !strcmp(self->browser_path, "/playlists");
        if (playlists && !page_controls_idle(self)) {
            update_catalogue_controls(self, listing);
            return;
        }
        self->catalogue_sort = self->sort_choices[choice];

        if (playlists) set_playlist_prefix(self, self->playlist_filter, self->catalogue_sort);
        render_listing(self, listing, self->browser_path);
    }
    save_page_state(self);
}

static gboolean row_matches(gpointer item, gpointer query)
{
    GeezerRow *row = item;
    return track_matches(query, row->title, row->subtitle, row->album, row->detail, row->artists, row->n_artists);
}

/* The wrapper, not the card inside it, owns the layout slot and focus target.
 * Only content items count; heading actions and placeholder labels do not. */
static guint filter_preview_items(GeezerApplication *self, GtkWidget *items, gboolean filtering, guint *loaded)
{
    guint count = 0, matches = 0;
    for (GtkWidget *child = gtk_widget_get_first_child(items); child; child = gtk_widget_get_next_sibling(child)) {
        GtkWidget *card = GTK_IS_LIST_BOX_ROW(child) ? gtk_list_box_row_get_child(GTK_LIST_BOX_ROW(child)) :
            GTK_IS_FLOW_BOX_CHILD(child) ? gtk_flow_box_child_get_child(GTK_FLOW_BOX_CHILD(child)) : NULL;
        GeezerRow *row = card ? g_object_get_data(G_OBJECT(card), "browser-row") : NULL;
        const gchar *label = GTK_IS_BUTTON(child) ? gtk_button_get_label(GTK_BUTTON(child)) :
            GTK_IS_MENU_BUTTON(child) ? gtk_menu_button_get_label(GTK_MENU_BUTTON(child)) : NULL;
        if (!row && !label) continue;
        gboolean match = !filtering || (row ? row_matches(row, (gpointer)find_query(self)) :
            local_find_matches(find_query(self), label, NULL, NULL, g_object_get_data(G_OBJECT(child), "find-extra")));
        gboolean collapsed = items == self->artist_tracks && !filtering && !self->top_tracks_expanded;
        gtk_widget_set_visible(child, match && (!collapsed || count < 5));
        matches += match;
        ++count;
    }
    if (loaded) *loaded += count;
    return matches;
}

static guint refresh_top_tracks(GeezerApplication *self, gboolean filtering, guint *loaded)
{
    guint count = 0;
    guint matches = filter_preview_items(self, self->artist_tracks, filtering, &count);
    gtk_widget_set_visible(gtk_widget_get_parent(self->artist_tracks), !filtering || matches);
    gtk_button_set_label(GTK_BUTTON(self->artist_tracks_toggle), self->top_tracks_expanded ? "See less" : "See more");
    gtk_accessible_update_state(GTK_ACCESSIBLE(self->artist_tracks_toggle),
        GTK_ACCESSIBLE_STATE_EXPANDED, self->top_tracks_expanded, -1);
    gtk_widget_set_visible(self->artist_tracks_toggle, !filtering && count > 5);
    guint shown = filtering || self->top_tracks_expanded ? matches : MIN(matches, 5);
    gchar *status = g_strdup_printf("%u top tracks shown", shown);
    set_label(self->status, status);
    g_free(status);
    if (loaded) *loaded += count;
    return matches;
}

static void top_tracks_toggled(GtkButton *button, GeezerApplication *self)
{
    if (self->artist_tracks_toggle != GTK_WIDGET(button) || !gtk_widget_get_visible(GTK_WIDGET(button))) return;
    self->top_tracks_expanded = !self->top_tracks_expanded;
    /* Keep keyboard focus on a visible control when rows 6–10 disappear. */
    gtk_widget_grab_focus(GTK_WIDGET(button));
    refresh_top_tracks(self, FALSE, NULL);
}

static void release_picture(gpointer picture)
{
    cancel_image(picture);
    g_object_unref(picture);
}

#define RELEASE_BATCH 12u
#define SIMILAR_BATCH 25u

static guint card_results(const ArtistCards *cards)
{
    return cards->matches ? gtk_bitset_get_size(cards->matches) : cards->count;
}

static const GeezerListing *artist_pane_cards(GeezerApplication *self, GeezerArtistPane pane)
{
    if (pane == GEEZER_ARTIST_SIMILAR) return geezer_controller_similar_artists(self->controller);
    if (pane == GEEZER_ARTIST_FEATURED) return geezer_controller_featured_releases(self->controller);
    return NULL;
}

static const gchar *const artist_pane_names[] = {"music", "similar", "bio"};

static GtkWidget *artist_pane_button(GeezerApplication *self, GeezerArtistPane pane)
{
    /* Clearing Find during a tab switch still updates the outgoing pane. */
    GtkWidget *page = pane == GEEZER_ARTIST_FEATURED ? gtk_expander_get_child(self->featured_expander) :
        gtk_stack_get_child_by_name(self->artist_stack, artist_pane_names[pane]);
    return gtk_widget_get_last_child(page);
}

static void reset_cards(ArtistCards *cards)
{
    g_clear_pointer(&cards->matches, gtk_bitset_unref);
    cards->count = cards->drawn = 0;
}

static void clear_pane_cards(GeezerApplication *self)
{
    if (self->pane_cards.drawn) {
        gtk_flow_box_remove_all(self->similar_grid);
        gtk_flow_box_remove_all(self->featured_grid);
    }
    reset_cards(&self->pane_cards);
}

static void clear_release_cards(GeezerApplication *self)
{
    g_clear_pointer(&self->release_images, g_hash_table_unref);
    GtkWidget *section;
    while ((section = gtk_widget_get_first_child(self->release_groups)))
        gtk_box_remove(GTK_BOX(self->release_groups), section);
    memset(self->release_flows, 0, sizeof self->release_flows);
    reset_cards(&self->releases);
}

static guint show_artist_cards(GeezerApplication *self, GeezerArtistPane pane, const GeezerListing *list, gboolean advance);

static void advance_artist_pane(GeezerApplication *self, GeezerArtistPane pane)
{
    const GeezerListing *list = artist_pane_cards(self, pane);
    guint length = list ? list->length : 0;
    guint target = length + (pane == GEEZER_ARTIST_FEATURED ? RELEASE_BATCH : SIMILAR_BATCH);
    if (pane == GEEZER_ARTIST_FEATURED) self->featured_browse = target;
    if (pane == GEEZER_ARTIST_SIMILAR) self->similar_browse = target;
    geezer_controller_load_artist_pane(self->controller, pane, target);
}

static void maybe_load_artist_page(GeezerApplication *self, const GeezerListing *listing)
{
    if (listing->kind != GEEZER_ENTITY_ARTIST) return;
    gboolean music = self->artist_pane == GEEZER_ARTIST_MUSIC;
    if (music && listing->releases_length != self->releases.count) return;
    if (music && self->releases.drawn < card_results(&self->releases)) {
        show_artist_cards(self, GEEZER_ARTIST_MUSIC, listing, TRUE);
        return;
    }
    if (g_strcmp0(self->browser_path, geezer_controller_path(self->controller))) return;
    /* Music has one scrollbar. Grow the main credits before continuing the guest section below. */
    if (music && !*find_query(self) && listing->releases_has_more && !listing->releases_failed) {
        geezer_controller_load_more_releases(self->controller);
        return;
    }
    GeezerArtistPane pane = visible_artist_read(self);
    const GeezerListing *cards = artist_pane_cards(self, pane);
    if (!cards) return;
    if (self->pane_cards.drawn < card_results(&self->pane_cards))
        show_artist_cards(self, pane, cards, TRUE);
    else if (!*find_query(self) && cards->has_more && !geezer_controller_artist_pane_loading(self->controller, pane) &&
             !geezer_controller_artist_pane_failed(self->controller, pane)) advance_artist_pane(self, pane);
}

static void update_release_art(GeezerApplication *self)
{
    if (!self->release_groups) return;
    GtkWidget *viewport = gtk_scrolled_window_get_child(self->artist_scroll);
    double height = gtk_widget_get_height(viewport);
    GHashTable *near = g_hash_table_new_full(g_direct_hash, g_direct_equal, release_picture, NULL);
    for (guint group = 0; group < GEEZER_RELEASE_GROUP_COUNT + 2; ++group) {
        gboolean similar = group == GEEZER_RELEASE_GROUP_COUNT, featured = group > GEEZER_RELEASE_GROUP_COUNT;
        GtkFlowBox *flow = similar ? self->similar_grid : featured ? self->featured_grid : self->release_flows[group];
        graphene_rect_t bounds;
        if (!flow || !gtk_widget_get_mapped(GTK_WIDGET(flow)) ||
            !gtk_widget_compute_bounds(GTK_WIDGET(flow), viewport, &bounds)) continue;
        /* Half a viewport of prefetch on either side, in flow coordinates. */
        double top = -height / 2 - bounds.origin.y, bottom = top + 2 * height;
        if (bottom <= 0 || top >= bounds.size.height) continue;

        gint limit = (gint)(similar || featured ? self->pane_cards.drawn : self->releases.drawn);
        gint lo = 0, hi = limit;
        while (lo < hi) {
            gint mid = lo + (hi - lo) / 2;
            GtkFlowBoxChild *child = gtk_flow_box_get_child_at_index(flow, mid);
            if (child && gtk_widget_get_mapped(GTK_WIDGET(child)) &&
                gtk_widget_compute_bounds(GTK_WIDGET(child), GTK_WIDGET(flow), &bounds) &&
                bounds.origin.y + bounds.size.height <= top) lo = mid + 1;
            else hi = mid;
        }
        for (; lo < limit; ++lo) {
            GtkFlowBoxChild *child = gtk_flow_box_get_child_at_index(flow, lo);
            if (!child) break;
            if (!gtk_widget_get_mapped(GTK_WIDGET(child)) ||
                !gtk_widget_compute_bounds(GTK_WIDGET(child), GTK_WIDGET(flow), &bounds)) continue;
            if (bounds.origin.y >= bottom) break;
            if (bounds.origin.y + bounds.size.height <= top) continue;
            GtkWidget *card = gtk_flow_box_child_get_child(child);
            GeezerRow *row = g_object_get_data(G_OBJECT(card), "browser-row");
            if (!row->art_uri || !*row->art_uri) continue;
            GtkWidget *picture = g_object_get_data(G_OBJECT(card), "picture");
            if (!self->release_images || !g_hash_table_steal(self->release_images, picture)) {
                geezer_application_bind_image(self, picture, row->art_uri);
                g_object_ref(picture);
            }
            g_hash_table_add(near, picture);
        }
    }
    /* Reused pictures moved into near with their reference and request intact. */
    g_clear_pointer(&self->release_images, g_hash_table_unref);
    self->release_images = near;
}

enum { LIBRARY_BATCH = 50 };

static void update_more_button(GeezerApplication *self)
{
    if (!self->window || !self->more_button) return;
    const GeezerListing *listing = visible_listing(self);
    GtkWidget *button = self->more_button;
    const gchar *label = NULL;
    GeezerArtistPane pane = visible_artist_read(self);
    if (self->artist_stack && pane != GEEZER_ARTIST_MUSIC) {
        gtk_widget_set_visible(button, FALSE);
        button = artist_pane_button(self, pane);
        if (!*find_query(self) && geezer_controller_artist_pane_failed(self->controller, pane)) label = "Retry";
    } else if (listing->has_more && listing->kind != GEEZER_ENTITY_ARTIST &&
               (listing->edited || (!self->find_limit && listing->length < GEEZER_BROWSE_LIMIT))) {
        if (listing->edited) label = "Refresh";
        else if (listing->more_failed && (!self->browse_prefix || self->browse_prefix >= listing->length)) label = "Retry";
        else if (*find_query(self) || gtk_stack_get_visible_child(self->content_stack) == GTK_WIDGET(self->empty))
            label = "Load More";
    }
    if (label && g_strcmp0(label, gtk_button_get_label(GTK_BUTTON(button)))) gtk_button_set_label(GTK_BUTTON(button), label);
    gtk_widget_set_visible(button, label != NULL);
}

static void load_browser_page(GeezerApplication *self)
{
    if (page_controls_idle(self) && !self->reveal_serial && geezer_controller_authenticated(self->controller) &&
        !g_strcmp0(self->browser_path, geezer_controller_path(self->controller)))
        geezer_controller_browse(self->controller, self->browser_path, TRUE);
}

static void set_browser_cover_needed(GeezerApplication *self, GtkListItem *item, gboolean needed)
{
    GtkWidget *picture = g_object_get_data(G_OBJECT(item), "picture");
    /* A failed request keeps its token: don't retry it on every scroll frame. */
    if (needed == (g_object_get_data(G_OBJECT(picture), "geezer-image-cancel") != NULL)) return;
    GeezerRow *row = gtk_list_item_get_item(item);
    geezer_application_bind_image(self, picture, needed ? row->art_uri : NULL);
}

static void update_browser_art(GeezerApplication *self)
{
    /* GTK binds well beyond the viewport. Request mapped covers first, then
     * allow one screen of lookahead on either side in current display order. */
    guint first = G_MAXUINT, last = 0, margin = 0;
    for (GList *link = self->cover_items.head; link; link = link->next) {
        GtkListItem *item = link->data;
        if (!gtk_widget_get_mapped(gtk_list_item_get_child(item))) continue;
        guint pos = gtk_list_item_get_position(item);
        first = MIN(first, pos);
        last = MAX(last, pos);
        ++margin;
        set_browser_cover_needed(self, item, TRUE);
    }
    for (GList *link = self->cover_items.head; link; link = link->next) {
        GtkListItem *item = link->data;
        guint pos = gtk_list_item_get_position(item);
        if (pos < first || pos > last)
            set_browser_cover_needed(self, item, pos + margin >= first && pos <= last + margin);
    }
}

static void update_browser_viewport(GdkFrameClock *clock, GeezerApplication *self)
{
    g_clear_signal_handler(&self->browser_after_paint, clock);
    GtkAdjustment *adj = browser_adjustment(self);
    GtkWidget *view = gtk_stack_get_visible_child(self->content_stack);
    if (!adj || !gtk_widget_get_mapped(view)) return;
    gboolean artist = view == GTK_WIDGET(self->artist_scroll);
    if (artist) update_release_art(self);
    else update_browser_art(self);
    if (!page_controls_idle(self) || self->reveal_serial || self->scroll_state) return;

    /* Fill a short page; otherwise wait for scrolling into the last half-viewport. */
    double page = gtk_adjustment_get_page_size(adj), end = gtk_adjustment_get_upper(adj) - page;
    double offset = gtk_adjustment_get_value(adj);
    if (page <= 0 || (end > 0 && (offset <= 0 || end - offset > page / 2))) return;

    const GeezerListing *listing = visible_listing(self);
    /* Closing Find changes the viewport height. Align a trailing pick after
     * layout, then wait for movement away from the edge before inserting above it. */
    if (!artist && !self->find_hidden && !self->selection_mode && end > 0) {
        guint shown = self->browse_prefix ? self->browse_prefix : geezer_listing_loaded_count(listing);
        if (gtk_single_selection_get_selected(self->selection) == shown && (self->find_picked || offset >= end - 1)) {
            self->find_picked = FALSE;
            gtk_adjustment_set_value(adj, end);
            return;
        }
    }
    if (artist) maybe_load_artist_page(self, listing);
    else if (self->find_limit) {
        if (self->find_limit >= self->find_matches) return;
        local_find_set_query(self, self->find_limit + LIBRARY_BATCH);
        local_find_update(self);
    } else if (!*find_query(self) && self->browse_prefix && self->browse_prefix < listing->length) {
        self->browse_prefix = MIN(listing->length, self->browse_prefix + LIBRARY_BATCH);
        if (self->browse_prefix == listing->length) self->browse_prefix = 0;
        render_listing(self, listing, self->browser_path);
    } else if (!*find_query(self) && listing->has_more && !listing->edited && !listing->more_failed &&
               listing->length < GEEZER_BROWSE_LIMIT)
        load_browser_page(self);
}

static void queue_browser_viewport(GeezerApplication *self)
{
    GtkWidget *stack = GTK_WIDGET(self->content_stack);
    if (self->browser_after_paint || !self->artist_scroll || !gtk_widget_get_mapped(stack)) return;
    if (g_queue_is_empty(&self->cover_items) && !self->release_groups &&
        (self->find_limit ? self->find_limit >= self->find_matches :
         !self->browse_prefix && !visible_listing(self)->has_more)) return;
    GdkFrameClock *clock = gtk_widget_get_frame_clock(stack);
    self->browser_after_paint = g_signal_connect(clock, "after-paint", G_CALLBACK(update_browser_viewport), self);
    gdk_frame_clock_request_phase(clock, GDK_FRAME_CLOCK_PHASE_AFTER_PAINT);
}

static void suspend_browser_viewport(GeezerApplication *self)
{
    if (self->browser_after_paint)
        g_clear_signal_handler(&self->browser_after_paint, gtk_widget_get_frame_clock(GTK_WIDGET(self->content_stack)));
    g_clear_pointer(&self->release_images, g_hash_table_unref);
}

static void watch_browser_scroll(GeezerApplication *self, gboolean watch)
{
    const gchar *views[] = {"list", "grid", "artist"};
    for (guint i = 0; i < G_N_ELEMENTS(views); ++i) {
        GtkWidget *scroll = gtk_stack_get_child_by_name(self->content_stack, views[i]);
        GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroll));
        if (watch) {
            g_signal_connect_swapped(adj, "value-changed", G_CALLBACK(queue_browser_viewport), self);
            g_signal_connect_swapped(adj, "changed", G_CALLBACK(queue_browser_viewport), self);
            g_signal_connect_swapped(scroll, "map", G_CALLBACK(queue_browser_viewport), self);
            g_signal_connect_swapped(scroll, "unmap", G_CALLBACK(suspend_browser_viewport), self);
        } else {
            g_signal_handlers_disconnect_by_data(adj, self);
            g_signal_handlers_disconnect_by_data(scroll, self);
        }
    }
}

static GtkFlowBox *card_grid(GeezerApplication *self, const gchar *style, guint columns)
{
    GtkFlowBox *flow = GTK_FLOW_BOX(gtk_flow_box_new());
    gtk_widget_add_css_class(GTK_WIDGET(flow), style);
    gtk_flow_box_set_selection_mode(flow, GTK_SELECTION_NONE);
    gtk_flow_box_set_activate_on_single_click(flow, FALSE);
    add_view_context_keys(GTK_WIDGET(flow));
    g_signal_connect(flow, "child-activated", G_CALLBACK(preview_release_activated), self);
    gtk_flow_box_set_min_children_per_line(flow, 1);
    gtk_flow_box_set_max_children_per_line(flow, columns);
    gtk_flow_box_set_homogeneous(flow, TRUE);
    gtk_flow_box_set_column_spacing(flow, 6);
    gtk_flow_box_set_row_spacing(flow, 6);
    return flow;
}

static GtkFlowBox *release_flow(GeezerApplication *self, GeezerReleaseGroup group)
{
    if (self->release_flows[group]) return self->release_flows[group];
    GtkWidget *section = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_box_append(GTK_BOX(section), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
    gtk_box_append(GTK_BOX(section), label_new(geezer_release_group_title(group), "heading"));
    GtkFlowBox *flow = card_grid(self, "discography-grid", 12);
    gtk_box_append(GTK_BOX(section), GTK_WIDGET(flow));

    GtkWidget *previous = NULL;
    for (guint i = 0; i < group; ++i)
        if (self->release_flows[i]) previous = gtk_widget_get_parent(GTK_WIDGET(self->release_flows[i]));
    gtk_box_insert_child_after(GTK_BOX(self->release_groups), section, previous);
    gtk_widget_set_visible(gtk_widget_get_first_child(section), previous != NULL);
    /* A later page can introduce a group ahead of the old first group. */
    GtkWidget *next = gtk_widget_get_next_sibling(section);
    if (next) gtk_widget_set_visible(gtk_widget_get_first_child(next), TRUE);
    return self->release_flows[group] = flow;
}

/* Music searches main credits before guest appearances. Similar is independent. */
static GeezerArtistPane find_pane(GeezerApplication *self)
{
    if (self->artist_pane == GEEZER_ARTIST_MUSIC && visible_listing(self)->releases_has_more)
        return GEEZER_ARTIST_MUSIC;
    return visible_artist_read(self);
}

static gboolean find_failed(GeezerApplication *self, GeezerArtistPane pane)
{
    const GeezerListing *listing = visible_listing(self);
    return pane == GEEZER_ARTIST_MUSIC ? listing->releases_failed || listing->more_failed || listing->saved_retry :
        geezer_controller_artist_pane_failed(self->controller, pane);
}

static void stop_find_pages(GeezerApplication *self)
{
    self->find_started = FALSE;
    g_clear_handle_id(&self->find_source, g_source_remove);
    if (!self->controller) return;
    geezer_controller_set_page_find(self->controller, FALSE);
    geezer_controller_set_artist_find(self->controller, visible_artist_read(self), FALSE);
}

static void request_continuation(GtkButton *button, GeezerApplication *self)
{
    if (!page_controls_idle(self) || g_strcmp0(self->browser_path, geezer_controller_path(self->controller)) ||
        !gtk_widget_get_visible(GTK_WIDGET(button))) return;
    if (GTK_WIDGET(button) == self->release_retry) geezer_controller_load_more_releases(self->controller);
    else if (GTK_WIDGET(button) == self->find_action) {
        self->find_stopped = !self->find_stopped && !find_failed(self, find_pane(self));
        if (self->find_stopped) stop_find_pages(self);
        else start_find_pages(self);
        local_find_update(self); /* Stop may precede the first request. */
    }
}

static void update_discography_visibility(GeezerApplication *self)
{
    gtk_widget_set_visible(gtk_widget_get_parent(self->release_groups),
        gtk_widget_get_visible(self->release_groups) || gtk_widget_get_visible(self->release_retry) ||
        (self->featured_expander && gtk_widget_get_visible(GTK_WIDGET(self->featured_expander))));
}

static void append_preview_item(GeezerApplication *self, GtkWidget *items, const GeezerEntry *entry,
                                guint position, const gchar *track_context, gboolean viewport_card)
{
    gboolean card = GTK_IS_FLOW_BOX(items);
    GeezerRow *row = row_from_entry(self, entry, position, track_context);
    GtkWidget *item = browser_row_new(card, card);
    browser_row_bind(self, item, row, viewport_card);
    g_object_unref(row);
    if (card) gtk_flow_box_append(GTK_FLOW_BOX(items), item);
    else gtk_list_box_append(GTK_LIST_BOX(items), item);
}

static void match_artist_cards(GtkBitset *matches, const gchar *query, const GeezerEntry *entries, guint start, guint length)
{
    for (guint i = start; i < length; ++i) {
        const GeezerEntry *e = &entries[i];
        if (track_matches(query, e->title, e->subtitle, e->album, e->detail, e->artists, e->n_artists))
            gtk_bitset_add(matches, i);
    }
}

static guint show_artist_cards(GeezerApplication *self, GeezerArtistPane pane, const GeezerListing *list, gboolean advance)
{
    gboolean music = pane == GEEZER_ARTIST_MUSIC, similar = pane == GEEZER_ARTIST_SIMILAR;
    ArtistCards *cards = music ? &self->releases : &self->pane_cards;
    /* Late main credits can remove guest entries and shift every later index. */
    if (!music && (!list || cards->count > list->length)) clear_pane_cards(self);
    if (!list) return 0;
    const GeezerEntry *entries = music ? list->releases : list->entries;
    guint length = music ? list->releases_length : list->length;
    guint *browse = music ? &self->release_browse : similar ? &self->similar_browse : &self->featured_browse;
    guint batch = similar ? SIMILAR_BATCH : RELEASE_BATCH;
    guint target = music ? MAX(batch, *browse) : *browse;
    const gchar *query = find_query(self);
    if (*query) {
        if (!cards->matches) cards->matches = gtk_bitset_new_empty();
        match_artist_cards(cards->matches, query, entries, cards->count, length);
        target = MAX(batch, cards->drawn);
    }
    cards->count = length;
    guint total = card_results(cards);
    if (advance) target = cards->drawn + batch;
    for (; cards->drawn < MIN(total, target); ++cards->drawn) {
        guint i = cards->matches ? gtk_bitset_get_nth(cards->matches, cards->drawn) : cards->drawn;
        GtkFlowBox *grid = music ? release_flow(self, geezer_release_group(entries[i].release_kind)) :
            similar ? self->similar_grid : self->featured_grid;
        append_preview_item(self, GTK_WIDGET(grid), &entries[i], i, NULL, TRUE);
    }
    if (!cards->matches && (music || advance)) *browse = cards->drawn;
    if (advance) queue_browser_viewport(self);
    return total;
}

static void refresh_discography(GeezerApplication *self, const GeezerListing *listing)
{
    if (!self->window || !self->release_groups || listing->kind != GEEZER_ENTITY_ARTIST) return;
    gsize length = listing->releases_length;
    if (self->releases.count > length || listing->release_order != self->rendered_release_order) {
        clear_release_cards(self);
        self->release_browse = 0;
        self->rendered_release_order = listing->release_order;
    }

    if (listing->releases_failed) set_label(self->release_status, "Some releases could not be loaded. Retry to continue.");
    else if (geezer_controller_loading_continuation(self->controller)) set_label(self->release_status, "Loading more releases…");
    else if (!length) set_label(self->release_status, "No releases were returned.");
    else {
        gchar *status = g_strdup_printf("%" G_GSIZE_FORMAT " %s loaded%s", length,
            length == 1 ? "release" : "releases", listing->releases_has_more ? " · more releases available" : "");
        set_label(self->release_status, status);
        g_free(status);
    }
    /* A full render updates Find after building the tabs and selecting the page. */
    if (self->featured_grid) local_find_update(self);
}

static void build_detail_header(GeezerApplication *self, GtkBox *content)
{
    self->detail_header = gtk_overlay_new();
    gtk_widget_set_name(self->detail_header, "detail-header");
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 16);
    gtk_widget_add_css_class(row, "detail-header");
    gtk_overlay_set_child(GTK_OVERLAY(self->detail_header), row);
    GtkWidget *backdrop = backdrop_picture();
    add_backdrop(GTK_OVERLAY(self->detail_header), backdrop, "detail-backdrop");
    GtkWidget *cover = gtk_overlay_new();
    gtk_widget_set_name(cover, "detail-artwork");
    gtk_overlay_set_child(GTK_OVERLAY(cover), cover_new(112, &self->detail_cover));
    setup_picture_fade(self->detail_cover, FALSE);
    g_object_bind_property(self->detail_cover, "paintable", backdrop, "paintable", G_BINDING_SYNC_CREATE);
    gtk_widget_set_valign(cover, GTK_ALIGN_START);
    self->detail_favourite = favourite_button_new("detail-favourite-button");
    favourite_overlay_add(cover, self->detail_favourite, 6);
    self->detail_play = icon_button("media-playback-start-symbolic", "Play", NULL);
    gtk_widget_set_name(self->detail_play, "detail-play-button");
    gtk_widget_add_css_class(self->detail_play, "circular");
    gtk_widget_add_css_class(self->detail_play, "suggested-action");
    gtk_widget_add_css_class(self->detail_play, "card-action");
    gtk_widget_set_halign(self->detail_play, GTK_ALIGN_END);
    gtk_widget_set_valign(self->detail_play, GTK_ALIGN_END);
    gtk_widget_set_margin_end(self->detail_play, 6);
    gtk_widget_set_margin_bottom(self->detail_play, 6);
    gtk_overlay_add_overlay(GTK_OVERLAY(cover), self->detail_play);
    gtk_box_append(GTK_BOX(row), cover);
    GtkWidget *labels = gtk_box_new(GTK_ORIENTATION_VERTICAL, 7);
    gtk_widget_set_hexpand(labels, TRUE);
    self->detail_title = GTK_LABEL(label_new("", "title-1"));
    gtk_widget_set_name(GTK_WIDGET(self->detail_title), "detail-title");
    gtk_label_set_wrap(self->detail_title, TRUE);
    gtk_label_set_wrap_mode(self->detail_title, PANGO_WRAP_WORD_CHAR);
    gtk_label_set_lines(self->detail_title, 2);
    self->detail_subtitle = GTK_LABEL(label_new("", "dim-label"));
    gtk_widget_set_name(GTK_WIDGET(self->detail_subtitle), "detail-subtitle");
    self->detail_artist = text_link_new("detail-artist-link", 40);
    self->detail_meta = GTK_LABEL(label_new("", "dim-label"));
    gtk_widget_set_name(GTK_WIDGET(self->detail_meta), "detail-meta");
    gtk_label_set_wrap(self->detail_meta, TRUE);
    gtk_label_set_lines(self->detail_meta, 2);
    gtk_box_append(GTK_BOX(labels), GTK_WIDGET(self->detail_title));
    gtk_box_append(GTK_BOX(labels), GTK_WIDGET(self->detail_subtitle));
    gtk_box_append(GTK_BOX(labels), self->detail_artist);
    gtk_box_append(GTK_BOX(labels), GTK_WIDGET(self->detail_meta));
    GtkWidget *actions = g_object_new(GTK_TYPE_FLOW_BOX, "selection-mode", GTK_SELECTION_NONE,
        "min-children-per-line", 1u, "max-children-per-line", 3u, "column-spacing", 8u, "row-spacing", 6u,
        "halign", GTK_ALIGN_START, "hexpand", TRUE, NULL);
    gtk_widget_add_css_class(actions, "header-actions");
    self->detail_add = gtk_button_new_with_label("Add to Queue");
    gtk_widget_set_name(self->detail_add, "detail-add-button");
    self->detail_menu = GTK_MENU_BUTTON(gtk_menu_button_new());
    gtk_widget_set_name(GTK_WIDGET(self->detail_menu), "detail-menu");
    g_signal_connect_object(self->detail_menu, "notify::active", G_CALLBACK(detail_menu_opened), self, 0);
    gtk_menu_button_set_icon_name(self->detail_menu, "view-more-symbolic");
    gtk_widget_set_tooltip_text(GTK_WIDGET(self->detail_menu), "More collection actions");
    gtk_accessible_update_property(GTK_ACCESSIBLE(self->detail_menu),
        GTK_ACCESSIBLE_PROPERTY_LABEL, "More collection actions", -1);
    gtk_flow_box_append(GTK_FLOW_BOX(actions), self->detail_add);
    self->detail_delete = gtk_button_new_with_label("Delete Playlist…");
    gtk_widget_set_name(self->detail_delete, "detail-playlist-delete");
    gtk_flow_box_append(GTK_FLOW_BOX(actions), self->detail_delete);
    gtk_flow_box_append(GTK_FLOW_BOX(actions), GTK_WIDGET(self->detail_menu));
    self->detail_action_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_append(GTK_BOX(self->detail_action_row), actions);
    gtk_box_append(GTK_BOX(labels), self->detail_action_row);
    gtk_box_append(GTK_BOX(row), labels);
    g_object_set_data(G_OBJECT(cover), "play", self->detail_play);
    g_object_set_data(G_OBJECT(cover), "favourite", self->detail_favourite);
    g_object_set_data(G_OBJECT(cover), "menu", self->detail_menu);
    card_actions_setup(cover);
    add_context_menu(cover, GTK_WIDGET(self->detail_menu));
    gtk_box_append(content, self->detail_header);
    self->page_notice = GTK_LABEL(label_new("", "page-notice"));
    gtk_widget_set_name(GTK_WIDGET(self->page_notice), "page-notice");
    gtk_label_set_wrap(self->page_notice, TRUE);
    gtk_label_set_wrap_mode(self->page_notice, PANGO_WRAP_WORD_CHAR);
    gtk_label_set_lines(self->page_notice, 3);
    gtk_box_append(content, GTK_WIDGET(self->page_notice));
}

static void refresh_detail_header(GeezerApplication *self, const GeezerListing *listing, const gchar *path, gboolean new_snapshot)
{
    gboolean visible = listing->kind == GEEZER_ENTITY_ALBUM ||
        listing->kind == GEEZER_ENTITY_PLAYLIST || listing->kind == GEEZER_ENTITY_ARTIST;
    gtk_widget_set_visible(self->detail_header, visible);
    /* Albums already identify the track list through their header and track
     * numbers. Disk labels belong to the list itself and remain visible. */
    gtk_widget_set_visible(self->heading_row,
        listing->kind != GEEZER_ENTITY_ARTIST && listing->kind != GEEZER_ENTITY_ALBUM);
    if (listing->kind == GEEZER_ENTITY_PLAYLIST) set_label(self->heading, "Tracks");
    gchar *recents_notice = !g_strcmp0(path, "/recents") ? g_strdup_printf(
        "From your Deezer listening history · up to %u tracks. Refresh to see newer plays.",
        GEEZER_RECENTS_MAX_ITEMS) : NULL;
    const gchar *notice = text_or(listing->notice, recents_notice);
    set_label(self->page_notice, notice);
    gtk_widget_set_visible(GTK_WIDGET(self->page_notice), notice && *notice);
    g_free(recents_notice);
    set_label(self->detail_title, text_or(listing->title,
        listing->kind == GEEZER_ENTITY_ARTIST ? "Artist" :
        listing->kind == GEEZER_ENTITY_ALBUM ? "Album" : "Playlist"));
    style_artist_line(self->detail_artist, listing->kind == GEEZER_ENTITY_ALBUM);
    g_autofree gchar *by = listing->playlist_foreign && text_or(listing->subtitle, NULL) ?
        g_strdup_printf("By %s", listing->subtitle) : NULL;
    set_entity_link(self->detail_artist, self->detail_subtitle,
                    listing->playlist_owned ? "Your playlist" : text_or(by, listing->subtitle), listing->artist_path);
    favourite_button_bind(self, self->detail_favourite,
        listing->kind == GEEZER_ENTITY_ALBUM || listing->kind == GEEZER_ENTITY_ARTIST ? path : NULL,
        gtk_label_get_text(self->detail_title));
    set_label(self->detail_meta, listing->detail);
    gtk_widget_set_visible(GTK_WIDGET(self->detail_meta), listing->detail && *listing->detail);
    geezer_application_bind_image(self, GTK_WIDGET(self->detail_cover), visible ? listing->art_uri : NULL);
    gboolean playable = visible && listing->play_path && *listing->play_path;
    const gchar *play_label = listing->kind == GEEZER_ENTITY_ARTIST ? "Play Top Tracks" : "Play";
    gtk_widget_set_tooltip_text(self->detail_play, play_label);
    gtk_accessible_update_property(GTK_ACCESSIBLE(self->detail_play),
        GTK_ACCESSIBLE_PROPERTY_LABEL, play_label, -1);
    gtk_button_set_label(GTK_BUTTON(self->detail_add),
        listing->kind == GEEZER_ENTITY_ARTIST ? "Add Top Tracks to Queue" : "Add to Queue");
    gtk_widget_set_sensitive(self->detail_play, playable);
    gtk_widget_set_sensitive(self->detail_add, playable);
    set_target(self->detail_play, playable ? "app.play-path" : NULL,
               playable ? g_variant_new_string(listing->play_path) : NULL);
    set_target(self->detail_add, playable ? "app.append-path" : NULL,
               playable ? g_variant_new_string(listing->play_path) : NULL);

    /* An append changes the rows, not the header's action targets. Replacing
     * the model dismisses an open menu. Still retire revoked permissions. */
    if (!new_snapshot && listing->kind == GEEZER_ENTITY_PLAYLIST &&
        (self->playlist_commands != NULL) == (listing->playlist_owned || listing->playlist_foreign)) {
        if (listing->playlist_foreign) update_playlist_commands(self, FALSE);
        return;
    }
    gtk_menu_button_popdown(self->detail_menu);
    g_clear_object(&self->playlist_commands);
    if (visible && (listing->playlist_owned || listing->playlist_foreign)) self->playlist_commands = g_menu_new();
    update_playlist_commands(self, new_snapshot); /* Also updates playlist cards outside detail pages. */
    if (!visible) {
        gtk_menu_button_set_menu_model(self->detail_menu, NULL);
        return;
    }

    GeezerRow row = {.kind=listing->kind, .path=(gchar *)path, .play_path=listing->play_path,
                     .artist_path=listing->artist_path};
    GMenu *menu = entry_menu(&row, FALSE);
    if (self->playlist_commands) g_menu_append_section(menu, NULL, G_MENU_MODEL(self->playlist_commands));
    if (listing->kind == GEEZER_ENTITY_ARTIST) {
        GMenu *artist = g_menu_new();
        if (listing->radio_path && *listing->radio_path)
            menu_action(artist, "Start Artist Radio", "app.play-path", g_variant_new_string(listing->radio_path));
        if (listing->related_path && *listing->related_path)
            menu_action(artist, "Related Artists", "app.browse", g_variant_new_string(listing->related_path));
        if (g_menu_model_get_n_items(G_MENU_MODEL(artist)))
            g_menu_append_section(menu, NULL, G_MENU_MODEL(artist));
        g_object_unref(artist);
    }
    gtk_menu_button_set_menu_model(self->detail_menu, menu_with_link(menu, path));
    gtk_widget_set_visible(GTK_WIDGET(self->detail_menu), g_menu_model_get_n_items(G_MENU_MODEL(menu)) > 0);
    g_object_unref(menu);
}

/* Keep headings and their actions with the items they describe when Find
 * hides an entire section. Preserve the original spacing within each group. */
static GtkBox *append_overview_section(GtkWidget *page, GtkWidget *heading)
{
    GtkBox *section = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, gtk_box_get_spacing(GTK_BOX(page))));
    gtk_box_append(section, heading);
    gtk_box_append(GTK_BOX(page), GTK_WIDGET(section));
    return section;
}

static GeezerArtistPane visible_artist_read(GeezerApplication *self)
{
    return self->artist_pane == GEEZER_ARTIST_MUSIC && self->featured_expander && gtk_expander_get_expanded(self->featured_expander)
        ? GEEZER_ARTIST_FEATURED : self->artist_pane;
}

static void artist_pane_result(GeezerController *controller, GeezerApplication *self)
{
    GeezerArtistPane pane = visible_artist_read(self);
    if (!self->window || !self->artist_stack || pane == GEEZER_ARTIST_MUSIC || self->pending_state ||
        g_strcmp0(self->browser_path, geezer_controller_path(controller))) return;
    gboolean featured = pane == GEEZER_ARTIST_FEATURED;
    GtkWidget *status = gtk_widget_get_prev_sibling(artist_pane_button(self, pane));
    gboolean loading = geezer_controller_artist_pane_loading(controller, pane);
    gboolean failed = geezer_controller_artist_pane_failed(controller, pane);
    const gchar *message = NULL;
    if (pane == GEEZER_ARTIST_BIO) {
        const gchar *bio = geezer_controller_artist_bio(controller);
        set_label(self->bio_text, bio);
        if (!text_or(bio, NULL)) message = "No biography is available for this artist.";
    } else {
        const GeezerListing *list = artist_pane_cards(self, pane);
        guint *browse = featured ? &self->featured_browse : &self->similar_browse;
        if (list && !loading) *browse = MIN(*browse, list->length);
        if (list && !list->length && !list->has_more)
            message = featured ? "No featured releases were returned." : "No similar artists were returned.";
        if (list && list->notice) message = list->notice;
        /* Fresh sort, or Back to an expanded section: reload only the saved prefix. */
        if (featured && !loading && !failed && !self->quit_pending && (!list || (list->has_more && list->length < self->featured_restore))) {
            *browse = self->featured_restore ? self->featured_restore : RELEASE_BATCH;
            geezer_controller_load_artist_pane(controller, pane, self->featured_restore);
            if (geezer_controller_artist_pane_loading(controller, pane)) return;
        }
        if (featured && !loading) self->featured_restore = 0;
    }
    if (failed) message = featured ? "Could not load featured releases." :
        pane == GEEZER_ARTIST_BIO ? "Could not load the biography." : "Could not load similar artists.";
    else if (loading) message = "Loading…";
    set_label(GTK_LABEL(status), message);
    gtk_widget_set_visible(status, message != NULL);
    local_find_update(self);
    queue_browser_viewport(self);
    if (!loading && self->scroll_state && !self->restore_source)
        restore_browser_scroll(self, self->scroll_state->scroll);
}

static void show_artist_pane(GeezerApplication *self, gsize target)
{
    GeezerArtistPane pane = visible_artist_read(self);
    if (pane == GEEZER_ARTIST_MUSIC) return;
    if (pane != GEEZER_ARTIST_FEATURED && !geezer_controller_artist_pane_failed(self->controller, pane))
        geezer_controller_load_artist_pane(self->controller, pane, target);
    artist_pane_result(self->controller, self);
    set_label(self->status, "");
}

static void artist_pane_more(GtkButton *button, GeezerApplication *self)
{
    GeezerArtistPane pane = visible_artist_read(self);
    if (self->artist_stack && page_controls_idle(self) && pane != GEEZER_ARTIST_MUSIC &&
        GTK_WIDGET(button) == artist_pane_button(self, pane)) advance_artist_pane(self, pane);
}

static void featured_toggled(GtkExpander *expander, GParamSpec *spec G_GNUC_UNUSED, GeezerApplication *self)
{
    if (expander != self->featured_expander || !self->window || self->pending_state || self->quit_pending) return;
    if (gtk_expander_get_expanded(expander)) show_artist_pane(self, 0);
    else {
        /* A hidden Featured reply won't resume a deferred Back restore. */
        if (self->scroll_state && !self->restore_source) cancel_page_restore(self);
        geezer_controller_set_artist_find(self->controller, GEEZER_ARTIST_FEATURED, FALSE);
        clear_pane_cards(self);
        self->featured_restore = 0;
        local_find_update(self);
        queue_browser_viewport(self);
    }
}

static void artist_pane_switched(GtkStack *stack, GParamSpec *spec, GeezerApplication *self)
{
    (void)spec;
    if (stack != self->artist_stack || !self->window || self->pending_state || self->quit_pending) return;
    const gchar *name = gtk_stack_get_visible_child_name(stack);
    if (!name) return;
    local_find_close(self);
    clear_pane_cards(self);
    clear_release_cards(self);
    self->artist_pane = !strcmp(name, "bio") ? GEEZER_ARTIST_BIO : !strcmp(name, "similar") ? GEEZER_ARTIST_SIMILAR : GEEZER_ARTIST_MUSIC;
    restore_browser_scroll(self, 0);
    show_artist_pane(self, 0);
    local_find_update(self);
}

static void clear_sections(GtkWidget *sections)
{
    geezer_cancel_widget_images(sections);
    GtkWidget *child;
    while ((child = gtk_widget_get_first_child(sections)))
        gtk_box_remove(GTK_BOX(sections), child);
}

static void rebuild_artist_sections(GeezerApplication *self, const GeezerListing *listing, const gchar *path,
                                    const GeezerPageState *restore)
{
    /* Rescue the shared sort control before destroying the previous section. */
    place_heading_control(GTK_WIDGET(self->sort_dropdown), self->heading_row);
    self->artist_tracks = self->artist_tracks_toggle = self->release_groups = self->release_retry = NULL;
    memset(self->release_flows, 0, sizeof self->release_flows);
    self->release_status = NULL;
    reset_cards(&self->releases);
    self->release_browse = restore ? restore->releases_count : 0;
    suspend_browser_viewport(self);
    self->artist_stack = NULL;
    self->similar_grid = self->featured_grid = NULL;
    self->featured_expander = NULL;
    self->bio_text = NULL;
    reset_cards(&self->pane_cards);
    self->similar_browse = restore && restore->similar_count ? restore->similar_count : SIMILAR_BATCH;
    self->featured_restore = restore ? restore->featured_count : 0;
    self->featured_browse = self->featured_restore ? self->featured_restore : RELEASE_BATCH;
    gtk_stack_switcher_set_stack(self->artist_switcher, NULL);
    gtk_widget_set_visible(self->artist_tab_row, listing->kind == GEEZER_ENTITY_ARTIST);
    gtk_widget_set_sensitive(GTK_WIDGET(self->artist_switcher), !self->pending_state);
    clear_sections(self->artist_sections);
    self->artist_pane = listing->kind == GEEZER_ENTITY_ARTIST && restore ? restore->artist_pane : GEEZER_ARTIST_MUSIC;
    if (listing->kind != GEEZER_ENTITY_ARTIST) return;
    GtkStack *stack = self->artist_stack = GTK_STACK(gtk_stack_new());
    gtk_stack_set_hhomogeneous(stack, FALSE);
    gtk_stack_set_vhomogeneous(stack, FALSE);
    gtk_box_append(GTK_BOX(self->artist_sections), GTK_WIDGET(stack));
    GtkWidget *music = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_stack_add_titled(stack, music, "music", "Music");
    GtkBox *top = append_overview_section(music,
        section_heading("Top Tracks", "All Top Tracks", listing->top_path));
    GtkWidget *tracks = gtk_list_box_new();
    self->artist_tracks = tracks;
    gtk_widget_set_name(tracks, "artist-top-tracks");
    gtk_widget_add_css_class(tracks, "boxed-list");
    gtk_widget_add_css_class(tracks, "song-list");
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(tracks), GTK_SELECTION_NONE);
    gtk_list_box_set_activate_on_single_click(GTK_LIST_BOX(tracks), FALSE);
    add_view_context_keys(tracks);
    g_signal_connect(tracks, "row-activated", G_CALLBACK(preview_track_activated), self);
    for (gsize i = 0; i < MIN(listing->length, 10); i++)
        append_preview_item(self, tracks, &listing->entries[i], (guint)i, path, FALSE);
    gtk_box_append(top, tracks);
    self->artist_tracks_toggle = gtk_button_new_with_label("See more");
    gtk_widget_set_name(self->artist_tracks_toggle, "artist-tracks-toggle");
    gtk_widget_add_css_class(self->artist_tracks_toggle, "flat");
    gtk_widget_set_halign(self->artist_tracks_toggle, GTK_ALIGN_START);
    gtk_widget_set_tooltip_text(self->artist_tracks_toggle, "Show five or ten top tracks");
    g_signal_connect(self->artist_tracks_toggle, "clicked", G_CALLBACK(top_tracks_toggled), self);
    gtk_box_append(top, self->artist_tracks_toggle);
    refresh_top_tracks(self, FALSE, NULL);
    if (!listing->length) {
        GtkWidget *empty = label_new("No top tracks were returned.", "dim-label");
        gtk_widget_set_name(empty, "artist-tracks-empty");
        gtk_box_append(top, empty);
    }
    GtkWidget *discography_heading = section_heading("Discography", NULL, NULL);
    gtk_widget_set_name(discography_heading, "artist-discography-heading");
    place_heading_control(GTK_WIDGET(self->sort_dropdown), discography_heading);
    GtkBox *discography = append_overview_section(music, discography_heading);
    self->release_groups = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_widget_set_name(self->release_groups, "artist-releases");
    gtk_box_append(discography, self->release_groups);
    self->release_status = GTK_LABEL(label_new("", "dim-label"));
    gtk_widget_set_name(GTK_WIDGET(self->release_status), "artist-releases-status");
    gtk_label_set_wrap(self->release_status, TRUE);
    gtk_label_set_wrap_mode(self->release_status, PANGO_WRAP_WORD_CHAR);
    gtk_box_append(discography, GTK_WIDGET(self->release_status));
    self->release_retry = gtk_button_new_with_label("Retry");
    gtk_widget_set_name(self->release_retry, "artist-releases-more");
    gtk_widget_set_halign(self->release_retry, GTK_ALIGN_START);
    g_signal_connect(self->release_retry, "clicked", G_CALLBACK(request_continuation), self);
    gtk_box_append(discography, self->release_retry);
    self->rendered_release_order = listing->release_order;
    refresh_discography(self, listing);
    for (guint i = GEEZER_ARTIST_SIMILAR; i <= GEEZER_ARTIST_FEATURED; ++i) {
        GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
        if (i != GEEZER_ARTIST_BIO) {
            gboolean guest = i == GEEZER_ARTIST_FEATURED;
            GtkFlowBox *grid = card_grid(self, guest ? "discography-grid" : "overview-cards", guest ? 12 : 6);
            if (guest) self->featured_grid = grid; else self->similar_grid = grid;
            gtk_widget_set_name(GTK_WIDGET(grid), guest ? "artist-featured-grid" : "artist-similar");
            gtk_box_append(GTK_BOX(page), GTK_WIDGET(grid));
        } else {
            GtkWidget *clamp = adw_clamp_new();
            self->bio_text = GTK_LABEL(gtk_label_new(NULL));
            gtk_widget_set_name(GTK_WIDGET(self->bio_text), "artist-bio-text");
            gtk_label_set_xalign(self->bio_text, 0);
            gtk_label_set_wrap(self->bio_text, TRUE);
            gtk_label_set_wrap_mode(self->bio_text, PANGO_WRAP_WORD_CHAR);
            gtk_label_set_selectable(self->bio_text, TRUE);
            adw_clamp_set_child(ADW_CLAMP(clamp), GTK_WIDGET(self->bio_text));
            gtk_box_append(GTK_BOX(page), clamp);
        }
        gtk_box_append(GTK_BOX(page), label_new("", "dim-label"));
        GtkWidget *more = gtk_button_new();
        gtk_widget_set_halign(more, GTK_ALIGN_START);
        gtk_box_append(GTK_BOX(page), more);
        g_signal_connect(more, "clicked", G_CALLBACK(artist_pane_more), self);
        if (i == GEEZER_ARTIST_FEATURED) {
            GtkWidget *expander = gtk_expander_new("Featured in");
            self->featured_expander = GTK_EXPANDER(expander);
            gtk_widget_set_name(expander, "artist-featured");
            gtk_widget_add_css_class(gtk_expander_get_label_widget(self->featured_expander), "heading");
            gtk_expander_set_child(self->featured_expander, page);
            gtk_expander_set_expanded(self->featured_expander, restore && restore->featured_expanded);
            gtk_box_append(discography, expander);
            g_signal_connect_object(expander, "notify::expanded", G_CALLBACK(featured_toggled), self, 0);
        } else gtk_stack_add_titled(stack, page, artist_pane_names[i], i == GEEZER_ARTIST_SIMILAR ? "Similar artists" : "Bio");
    }
    gtk_stack_set_visible_child_name(stack, artist_pane_names[self->artist_pane]);
    gtk_stack_switcher_set_stack(self->artist_switcher, stack);
    g_signal_connect_object(stack, "notify::visible-child-name", G_CALLBACK(artist_pane_switched), self, 0);
    show_artist_pane(self, restore ? restore->similar_count : 0);
}

static GtkWidget *preview_items(GeezerApplication *self, const GeezerListing *listing,
                                GeezerEntityKind kind, const gchar *path, guint limit)
{
    gboolean tracks = kind == GEEZER_ENTITY_TRACK;
    GtkWidget *items = tracks ? gtk_list_box_new() : GTK_WIDGET(card_grid(self, "overview-cards", limit));
    if (tracks) {
        gtk_widget_add_css_class(items, "boxed-list");
        gtk_widget_add_css_class(items, "song-list");
        gtk_list_box_set_selection_mode(GTK_LIST_BOX(items), GTK_SELECTION_NONE);
        gtk_list_box_set_activate_on_single_click(GTK_LIST_BOX(items), FALSE);
        g_signal_connect(items, "row-activated", G_CALLBACK(preview_track_activated), self);
        add_view_context_keys(items);
    }
    for (gsize i = 0, shown = 0; i < listing->length && shown < limit; ++i) {
        if (listing->entries[i].kind != kind) continue;
        append_preview_item(self, items, &listing->entries[i], (guint)i, tracks ? path : NULL, FALSE);
        ++shown;
    }
    return items;
}

static void rebuild_search_sections(GeezerApplication *self, const GeezerListing *listing, const gchar *path)
{
    clear_sections(self->search_sections);
    if (!listing->search_all) return;
    gchar *query = NULL;
    if (!geezer_search_parse_route(path, &query, NULL)) return;
    const GeezerEntityKind kinds[] = {GEEZER_ENTITY_TRACK, GEEZER_ENTITY_ARTIST, GEEZER_ENTITY_ALBUM, GEEZER_ENTITY_PLAYLIST};
    const GeezerSearchFilter filters[] = {GEEZER_SEARCH_TRACK, GEEZER_SEARCH_ARTIST, GEEZER_SEARCH_ALBUM, GEEZER_SEARCH_PLAYLIST};
    const gchar *titles[] = {"Tracks", "Artists", "Albums", "Playlists"};
    const gchar *names[] = {"tracks", "artists", "albums", "playlists"};
    for (guint section = 0; section < G_N_ELEMENTS(kinds); ++section) {
        guint count = 0;
        for (gsize i = 0; i < listing->length; ++i)
            if (listing->entries[i].kind == kinds[section]) ++count;
        if (!count) continue;
        GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
        gchar *name = g_strdup_printf("search-section-%s", names[section]);
        gtk_widget_set_name(box, name);
        g_free(name);
        gchar *route = geezer_search_build_route(query, filters[section]);
        GtkWidget *heading = section_heading(titles[section], "See all", route);
        name = g_strdup_printf("search-see-all-%s", names[section]);
        gtk_widget_set_name(gtk_widget_get_last_child(heading), name);
        g_free(name); g_free(route);
        gtk_box_append(GTK_BOX(box), heading);
        gtk_box_append(GTK_BOX(box), preview_items(self, listing, kinds[section], path, 6));
        gtk_box_append(GTK_BOX(self->search_sections), box);
    }
    g_free(query);
}

static void append_home_discovery(GeezerApplication *self, const GeezerListing *choices)
{
    if (!choices->length) return;
    gboolean mixes = FALSE;
    AdwWrapBox *buttons = self->flow_buttons;
    g_autoptr(GMenu) genres = g_menu_new();
    GString *names = g_string_new(NULL);
    for (gsize i = 0; i < choices->length; ++i) {
        const GeezerEntry *entry = &choices->entries[i];
        if (entry->kind == GEEZER_ENTITY_PLAYLIST) { mixes = TRUE; continue; }
        GVariant *target = g_variant_new_string(entry->path);
        if (!g_ascii_strncasecmp(entry->path, "/flow/genre", strlen("/flow/genre"))) {
            menu_action(genres, entry->title, "app.play-path", target);
            g_string_append_printf(names, " %s", entry->title);
        } else {
            GtkWidget *button = gtk_button_new_with_label(entry->title);
            set_target(button, "app.play-path", target);
            adw_wrap_box_append(buttons, button);
        }
    }
    if (names->len) {
        GtkWidget *menu = gtk_menu_button_new();
        gtk_widget_set_name(menu, "home-flow-genres");
        gtk_menu_button_set_label(GTK_MENU_BUTTON(menu), "Genres");
        gtk_menu_button_set_menu_model(GTK_MENU_BUTTON(menu), G_MENU_MODEL(genres));
        g_object_set_data_full(G_OBJECT(menu), "find-extra", g_string_free(names, FALSE), g_free);
        adw_wrap_box_append(buttons, menu);
    } else g_string_free(names, TRUE);
    if (mixes) {
        GtkWidget *discover = gtk_widget_get_last_child(self->home_sections);
        GtkBox *section = append_overview_section(self->home_sections, section_heading("Made for You", NULL, NULL));
        GtkWidget *cards = preview_items(self, choices, GEEZER_ENTITY_PLAYLIST, NULL, GEEZER_HOME_MAX_ITEMS);
        gtk_widget_set_name(cards, "home-mixes");
        gtk_box_append(section, cards);
        gtk_box_reorder_child_after(GTK_BOX(self->home_sections), discover, GTK_WIDGET(section));
    }
}

static void home_discovery_changed(GeezerController *controller, GeezerApplication *self)
{
    if (!self->flow_buttons) return;
    append_home_discovery(self, geezer_controller_ensure_home_discovery(controller));
    local_find_update(self);
}

static void home_albums_changed(GeezerController *controller, GeezerApplication *self)
{
    if (!self->home_albums) return;
    const GeezerListing *listing = geezer_controller_listing(controller);
    for (GtkWidget *child = gtk_widget_get_first_child(self->home_albums); child; child = gtk_widget_get_next_sibling(child)) {
        GtkWidget *card = gtk_flow_box_child_get_child(GTK_FLOW_BOX_CHILD(child));
        GeezerRow *row = g_object_get_data(G_OBJECT(card), "browser-row");
        if (row->position >= listing->length) continue;
        const GeezerEntry *entry = &listing->entries[row->position];
        if (g_strcmp0(row->path, entry->path)) continue;
        if (g_set_str(&row->artist_path, entry->artist_path)) {
            GtkPopover *popup = gtk_menu_button_get_popover(g_object_get_data(G_OBJECT(card), "menu"));
            if (popup) {
                g_autoptr(GMenu) model = entry_menu(row, TRUE);
                gtk_popover_menu_set_menu_model(GTK_POPOVER_MENU(popup), menu_with_link(model, row->path));
            }
        }
        g_set_str(&row->subtitle, entry->subtitle);
        g_set_str(&row->detail, entry->detail);
        bind_row_caption(self, card, row, FALSE);
    }
    local_find_update(self);
}

static void rebuild_home(GeezerApplication *self, const GeezerListing *listing, const gchar *path)
{
    self->home_albums = NULL;
    self->flow_buttons = NULL;
    clear_sections(self->home_sections);
    if (g_strcmp0(path, "/")) return;

    GtkBox *flow = append_overview_section(self->home_sections, section_heading("Your Flow", NULL, NULL));
    self->flow_buttons = ADW_WRAP_BOX(adw_wrap_box_new());
    adw_wrap_box_set_child_spacing(self->flow_buttons, 8);
    adw_wrap_box_set_line_spacing(self->flow_buttons, 8);
    gtk_box_append(flow, GTK_WIDGET(self->flow_buttons));
    GtkWidget *play = gtk_button_new_with_label("Play Flow");
    gtk_widget_set_name(play, "home-flow-play");
    gtk_widget_add_css_class(play, "suggested-action");
    gtk_widget_set_tooltip_text(play, "Your personalised continuous mix");
    g_object_set_data(G_OBJECT(play), "find-extra", "Your Flow personalised continuous mix");
    set_target(play, "app.play-path", g_variant_new_string("/flow"));
    adw_wrap_box_append(self->flow_buttons, play);


    GtkWidget *heading = section_heading("Jump Back In", "View listening history", "/recents");
    gtk_widget_set_name(gtk_widget_get_last_child(heading), "home-recents-link");
    GtkWidget *refresh = icon_button("view-refresh-symbolic", "Refresh Home", NULL);
    gtk_widget_set_name(refresh, "home-refresh");
    gtk_widget_set_margin_end(refresh, 8);
    gtk_widget_add_css_class(refresh, "flat");
    set_browse_target(refresh, "/");
    gtk_box_append(GTK_BOX(heading), refresh);
    GtkBox *jump = append_overview_section(self->home_sections, heading);
    if (listing->length) {
        self->home_albums = preview_items(self, listing, GEEZER_ENTITY_ALBUM, NULL, GEEZER_HOME_MAX_ITEMS);
        gtk_widget_set_name(self->home_albums, "home-recent-albums");
        gtk_box_append(jump, self->home_albums);
    } else {
        const gchar *message = listing->notice && *listing->notice ? "Refresh Home to try again." :
            geezer_controller_authenticated(self->controller) ? "No albums in your recent listening history." :
            "Connect your Deezer account to see recently played albums.";
        GtkWidget *empty = label_new(message, "dim-label");
        gtk_widget_set_name(empty, "home-recents-empty");
        gtk_label_set_wrap(GTK_LABEL(empty), TRUE);
        gtk_box_append(jump, empty);
    }

    GtkBox *discover = append_overview_section(self->home_sections, section_heading("Discover", NULL, NULL));
    GtkWidget *links = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    const gchar *titles[] = {"Genres", "Radios"};
    const gchar *paths[] = {"/genre", "/radio"};
    const gchar *names[] = {"home-genres-link", "home-radios-link"};
    for (guint i = 0; i < G_N_ELEMENTS(paths); ++i) {
        GtkWidget *button = gtk_button_new_with_label(titles[i]);
        gtk_widget_set_name(button, names[i]);
        set_browse_target(button, paths[i]);
        gtk_box_append(GTK_BOX(links), button);
    }
    gtk_box_append(discover, links);
    append_home_discovery(self, geezer_controller_ensure_home_discovery(self->controller));
}

static void filter_discography(GeezerApplication *self, gboolean filtering, guint *matched, guint *loaded)
{
    *matched += show_artist_cards(self, GEEZER_ARTIST_MUSIC, visible_listing(self), FALSE);
    *loaded += self->releases.count;
    gtk_widget_set_visible(self->release_groups, !filtering || self->releases.drawn);
    gtk_widget_set_visible(self->release_retry, !filtering && visible_listing(self)->releases_failed);
    gboolean expanded = gtk_expander_get_expanded(self->featured_expander);
    gtk_widget_set_visible(GTK_WIDGET(self->featured_expander), !filtering || expanded);
    update_discography_visibility(self);
    queue_browser_viewport(self);
}

static void local_find_sections(GeezerApplication *self, guint *matched, guint *loaded)
{
    *matched = *loaded = 0;
    if (!self->window || !self->content_stack) return;
    const gchar *view = gtk_stack_get_visible_child_name(self->content_stack);
    gboolean filtering = *find_query(self) != '\0';
    if (!g_strcmp0(view, "artist")) {
        /* Closing Find cancels reads on the outgoing tab. Don't redraw it during the switch. */
        if (!self->featured_grid || g_strcmp0(gtk_stack_get_visible_child_name(self->artist_stack),
                                            artist_pane_names[self->artist_pane])) return;
        GeezerArtistPane pane = visible_artist_read(self);
        if (pane == GEEZER_ARTIST_SIMILAR || pane == GEEZER_ARTIST_FEATURED) {
            const GeezerListing *cards = artist_pane_cards(self, pane);
            *matched = show_artist_cards(self, pane, cards, FALSE);
            *loaded = self->pane_cards.count;
            queue_browser_viewport(self);
            if (pane == GEEZER_ARTIST_SIMILAR) return;
        }
        *matched += refresh_top_tracks(self, filtering, loaded);
        filter_discography(self, filtering, matched, loaded);
        return;
    }
    GtkWidget *page = !g_strcmp0(view, "search") ? self->search_sections :
        !g_strcmp0(view, "home") ? self->home_sections : NULL;
    if (!page) return;
    for (GtkWidget *section = gtk_widget_get_first_child(page); section; section = gtk_widget_get_next_sibling(section)) {
        GtkWidget *items = gtk_widget_get_last_child(section);
        guint hits = filter_preview_items(self, items, filtering, loaded);
        *matched += hits;
        gtk_widget_set_visible(section, !filtering || hits);
    }
}

static gdouble pane_minimum(GtkWidget *widget, gdouble pixels_per_sp)
{
    gint minimum = 0;
    gtk_widget_measure(widget, GTK_ORIENTATION_HORIZONTAL, -1, &minimum, NULL, NULL, NULL);
    return minimum / pixels_per_sp;
}

static gboolean resolve_pane_widths(GeezerApplication *self, gint width,
                                    GeezerPaneSizing *sizing, gdouble *pixels_per_sp,
                                    gboolean *queue_retiring)
{
    if (queue_retiring) *queue_retiring = FALSE;
    if (!self->window || self->shutting_down || !self->pane_layout ||
        !self->sidebar || !self->browser_content || !self->queue_pane || !self->queue_split)
        return FALSE;
    if (width <= 0) width = gtk_widget_get_width(self->pane_layout);
    *pixels_per_sp = adw_length_unit_to_px(ADW_LENGTH_UNIT_SP, 1,
        gtk_widget_get_settings(GTK_WIDGET(self->window)));
    if (width <= 0 || !isfinite(*pixels_per_sp) || *pixels_per_sp <= 0) return FALSE;
    GeezerPaneSizingInput input = {
        .total_width = width / *pixels_per_sp,
        .navigation_min = pane_minimum(GTK_WIDGET(self->sidebar), *pixels_per_sp),
        .centre_min = pane_minimum(self->browser_content, *pixels_per_sp),
        .queue_min = pane_minimum(GTK_WIDGET(self->side_pages), *pixels_per_sp),
        .navigation_preferred = self->layout.navigation_width,
        .queue_preferred = self->layout.queue_width,
        .navigation_visible = gtk_widget_get_visible(self->sidebar_container),
        .queue_docked = adw_overlay_split_view_get_show_sidebar(self->queue_split) && !adw_overlay_split_view_get_collapsed(self->queue_split)
    };
    geezer_pane_sizing_resolve(&input, sizing);
    /* Closing a docked Queue still occupies part of the content allocation
     * during its animation. Constrain navigation to the observed remaining
     * space without depending on private mapping/animation state or changing
     * the stored width. Opening already reserves the full incoming Queue. */
    GtkWidget *body = adw_overlay_split_view_get_content(self->queue_split);
    gint content_width = body ? gtk_widget_get_width(body) : 0;
    gint occupied = MAX(0, gtk_widget_get_width(GTK_WIDGET(self->queue_split)) - content_width);
    if (sizing->valid && !adw_overlay_split_view_get_show_sidebar(self->queue_split) &&
        !adw_overlay_split_view_get_collapsed(self->queue_split) &&
        content_width > 0 && occupied > 1) {
        if (queue_retiring) *queue_retiring = TRUE;
        gdouble available = MAX(0, width - occupied) / *pixels_per_sp;
        gdouble reserve = MAX(400., input.centre_min);
        if (input.navigation_visible) {
            sizing->navigation_max = MAX(sizing->navigation_min,
                MIN(sizing->navigation_max, available - reserve));
            sizing->navigation_width = MIN(sizing->navigation_width, sizing->navigation_max);
        }
        sizing->centre_width = MAX(0., available - sizing->navigation_width);
        sizing->fits = sizing->fits && available - sizing->navigation_min >= reserve;
    }
    return sizing->valid;
}

static void pane_handle_visible(GtkWidget *handle, gboolean visible, GtkWidget *fallback)
{
    if (!handle) return;
    if (!visible) {
        geezer_pane_handle_cancel(handle);
        if (gtk_widget_has_focus(handle) && fallback && gtk_widget_is_visible(fallback))
            gtk_widget_grab_focus(fallback);
    }
    gtk_widget_set_visible(handle, visible);
}

static void update_pane_widths(GeezerApplication *self, gint width)
{
    if (self->updating_pane_widths) return;
    GeezerPaneSizing sizing;
    gdouble pixels_per_sp;
    gboolean retiring;
    if (!resolve_pane_widths(self, width, &sizing, &pixels_per_sp, &retiring)) return;
    self->updating_pane_widths = TRUE;
    gboolean navigation = gtk_widget_get_visible(self->sidebar_container);
    gboolean docked = adw_overlay_split_view_get_show_sidebar(self->queue_split) && !adw_overlay_split_view_get_collapsed(self->queue_split);
    if (navigation) {
        gint requested = (gint)CLAMP(ceil(sizing.navigation_width * pixels_per_sp), 0., G_MAXINT);
        gint previous;
        gtk_widget_get_size_request(self->sidebar_container, &previous, NULL);
        if (requested != previous) gtk_widget_set_size_request(self->sidebar_container, requested, -1);
    }
    /* A collapsed split ignores its fraction and uses the maximum. Preserve
     * the original overlay bounds independently of the docked preference. */
    if (!retiring) {
        gdouble minimum = docked ? sizing.queue_min : 340.;
        gdouble maximum = docked ? sizing.queue_width : 380.;
        if (minimum > adw_overlay_split_view_get_max_sidebar_width(self->queue_split))
            adw_overlay_split_view_set_max_sidebar_width(self->queue_split, maximum);
        if (adw_overlay_split_view_get_min_sidebar_width(self->queue_split) != minimum)
            adw_overlay_split_view_set_min_sidebar_width(self->queue_split, minimum);
        if (adw_overlay_split_view_get_max_sidebar_width(self->queue_split) != maximum)
            adw_overlay_split_view_set_max_sidebar_width(self->queue_split, maximum);
        gdouble available = (width > 0 ? width : gtk_widget_get_width(self->pane_layout)) / pixels_per_sp;
        gdouble fraction = docked ? CLAMP(sizing.queue_width / available, 0., 1.) : 0.3;
        if (adw_overlay_split_view_get_sidebar_width_fraction(self->queue_split) != fraction)
            adw_overlay_split_view_set_sidebar_width_fraction(self->queue_split, fraction);
    }
    if (self->navigation_handle) {
        geezer_pane_handle_configure(self->navigation_handle, sizing.navigation_min,
            sizing.navigation_max, sizing.navigation_width, pixels_per_sp);
        gtk_widget_set_sensitive(self->navigation_handle, sizing.fits && sizing.navigation_max > sizing.navigation_min);
        pane_handle_visible(self->navigation_handle, navigation, self->library_menu);
    }
    if (self->queue_handle) {
        geezer_pane_handle_configure(self->queue_handle, sizing.queue_min,
            sizing.queue_max, sizing.queue_width, pixels_per_sp);
        gtk_widget_set_sensitive(self->queue_handle, sizing.fits && sizing.queue_max > sizing.queue_min);
        pane_handle_visible(self->queue_handle, docked, self->queue_toggle);
    }
    self->updating_pane_widths = FALSE;
}

static void pane_layout_allocated(GtkWidget *layout, gint width, gint height, GeezerApplication *self)
{
    (void)layout; (void)height;
    update_pane_widths(self, width);
}

static void pane_visibility_changed(GObject *object, GParamSpec *spec, GeezerApplication *self)
{
    (void)object; (void)spec;
    update_pane_widths(self, 0);
}

static void pane_width_changed(GtkWidget *handle, gdouble value, GeezerApplication *self)
{
    if (self->updating_pane_widths || !self->window || self->shutting_down ||
        !isfinite(value) || value <= 0 || !gtk_widget_is_visible(handle) ||
        !gtk_widget_is_sensitive(handle)) return;
    GeezerPaneSizing sizing;
    gdouble pixels_per_sp;
    if (!resolve_pane_widths(self, 0, &sizing, &pixels_per_sp, NULL) || !sizing.fits) return;
    if (handle == self->navigation_handle)
        self->layout.navigation_width = CLAMP(value, sizing.navigation_min, sizing.navigation_max);
    else if (handle == self->queue_handle)
        self->layout.queue_width = CLAMP(value, sizing.queue_min, sizing.queue_max);
    else return;
    self->layout_fields |= handle == self->navigation_handle ? LAYOUT_NAV : LAYOUT_QUEUE;
    update_pane_widths(self, 0);
}

static void pane_width_reset(GtkWidget *handle, GeezerApplication *self)
{
    if (!self->window || self->shutting_down || !gtk_widget_is_visible(handle)) return;
    if (handle == self->navigation_handle) self->layout.navigation_width = 0;
    else if (handle == self->queue_handle) self->layout.queue_width = 0;
    else return;
    self->layout_fields |= handle == self->navigation_handle ? LAYOUT_NAV : LAYOUT_QUEUE;
    update_pane_widths(self, 0);
}

static void pane_resize_begin(GtkWidget *handle, GeezerApplication *self)
{
    if (handle == self->navigation_handle)
        self->navigation_width_before_drag = self->layout.navigation_width;
    else if (handle == self->queue_handle)
        self->queue_width_before_drag = self->layout.queue_width;
}

static void pane_resize_cancelled(GtkWidget *handle, GeezerApplication *self)
{
    if (!self->window || self->shutting_down) return;
    if (handle == self->navigation_handle)
        self->layout.navigation_width = self->navigation_width_before_drag;
    else if (handle == self->queue_handle)
        self->layout.queue_width = self->queue_width_before_drag;
    else return;
    update_pane_widths(self, 0);
}

static GtkWidget *pane_handle_new(GeezerApplication *self, GtkWidget *pane, gboolean end)
{
    GtkWidget *handle = geezer_pane_handle_new(GTK_WIDGET(self->queue_split), pane, end,
        end ? "Queue width" : "Navigation width");
    gtk_widget_set_name(handle, end ? "queue-resize-handle" : "navigation-resize-handle");
    gtk_widget_set_halign(handle, end ? GTK_ALIGN_START : GTK_ALIGN_END);
    gtk_widget_set_valign(handle, GTK_ALIGN_FILL);
    gtk_widget_set_visible(handle, FALSE);
    gtk_overlay_add_overlay(GTK_OVERLAY(pane), handle);
    gtk_overlay_set_measure_overlay(GTK_OVERLAY(pane), handle, FALSE);
    g_signal_connect_object(handle, "change-value", G_CALLBACK(pane_width_changed), self, 0);
    g_signal_connect_object(handle, "reset", G_CALLBACK(pane_width_reset), self, 0);
    g_signal_connect_object(handle, "resize-begin", G_CALLBACK(pane_resize_begin), self, 0);
    g_signal_connect_object(handle, "resize-cancelled", G_CALLBACK(pane_resize_cancelled), self, 0);
    return handle;
}

static void sync_playlist_buttons(GeezerApplication *self)
{
    for (GtkWidget *button = gtk_widget_get_first_child(self->playlist_filters); button;
         button = gtk_widget_get_next_sibling(button)) {
        if (GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(button), "playlist-group")) == self->playlist_filter) {
            gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(button), TRUE);
            break;
        }
    }
}

static void playlist_filter_toggled(GtkToggleButton *button, GeezerApplication *self)
{
    GeezerPlaylistGroup group = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(button), "playlist-group"));
    if (!gtk_toggle_button_get_active(button) || group == self->playlist_filter ||
        !self->window || self->quit_pending || self->shutting_down ||
        gtk_widget_get_parent(GTK_WIDGET(button)) != self->playlist_filters || g_strcmp0(self->browser_path, "/playlists")) return;
    if (!page_controls_idle(self)) {
        sync_playlist_buttons(self);
        return;
    }
    self->playlist_filter = group;
    self->selection_batch = 0;
    self->catalogue_valid = FALSE; /* Retire card actions captured in the previous group. */
    set_playlist_prefix(self, group, self->catalogue_sort);
    if (!self->window || self->shutting_down || self->quit_pending || self->pending_state ||
        g_strcmp0(self->browser_path, "/playlists")) return;
    render_listing(self, visible_listing(self), self->browser_path);
    save_page_state(self);
}

static GtkWidget *playlist_filter_bar_new(GeezerApplication *self)
{
    static const gchar *const labels[] = {
        [GEEZER_PLAYLIST_ALL] = "All", [GEEZER_PLAYLIST_PERSONAL] = "Personal", [GEEZER_PLAYLIST_ADDED] = "Added"
    };
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_name(box, "playlist-filters");
    gtk_widget_set_margin_start(box, 12);
    gtk_widget_add_css_class(box, "linked");
    gtk_widget_set_visible(box, FALSE);
    for (guint i = 0; i < G_N_ELEMENTS(labels); ++i) {
        GtkToggleButton *button = GTK_TOGGLE_BUTTON(gtk_toggle_button_new_with_label(labels[i]));
        if (i) gtk_toggle_button_set_group(button, GTK_TOGGLE_BUTTON(gtk_widget_get_first_child(box)));
        else gtk_toggle_button_set_active(button, TRUE);
        g_object_set_data(G_OBJECT(button), "playlist-group", GUINT_TO_POINTER(i));
        gtk_box_append(GTK_BOX(box), GTK_WIDGET(button));
        g_signal_connect_object(button, "toggled", G_CALLBACK(playlist_filter_toggled), self, 0);
    }
    return box;
}

static void show_item_count(GeezerApplication *self, gsize count, gboolean more)
{
    g_autofree gchar *status = g_strdup_printf("%" G_GSIZE_FORMAT " %s%s", count, count == 1 ? "item" : "items",
        !more ? "" : count >= GEEZER_BROWSE_LIMIT ? " · view limit reached" : " · more available");
    set_label(self->status, status);
}

static void local_find_set_query(GeezerApplication *self, guint limit)
{
    const gchar *query = find_query(self);
    if (!self->display_rows || (!*query && !self->find_hidden)) return;
    if (!self->find_hidden) {
        GtkAdjustment *adj = browser_adjustment(self);
        self->find_scroll = self->scroll_state ? self->scroll_state->scroll : adj ? gtk_adjustment_get_value(adj) : 0;
        GeezerRow *row = gtk_single_selection_get_selected_item(self->selection);
        self->find_single = row ? row->position : GTK_INVALID_LIST_POSITION;
        self->find_picked = FALSE;
    }
    cancel_page_restore(self);
    GtkBitset *all = source_selection(self, GTK_SELECTION_MODEL(self->multi_selection));
    g_clear_pointer(&self->find_hidden, gtk_bitset_unref);
    self->find_hidden = all;
    self->changing_selection = TRUE;
    const GeezerListing *listing = visible_listing(self);
    if (self->find_limit || (*query && library_size(listing))) {
        self->find_limit = *query ? limit : 0;

        if (listing->playlist_order && self->playlist_filter && !gtk_bitset_is_empty(all))
            for (guint i = 0; i < listing->length; ++i)
                if (listing->entries[i].playlist_group != self->playlist_filter) gtk_bitset_remove(all, i);
        rebuild_catalogue_rows(self, listing);
        if (!*query) {
            gtk_filter_list_model_set_filter(self->display_rows, NULL);
            if (listing->local_snapshot || listing->offset_pages)
                show_item_count(self, g_list_model_get_n_items(G_LIST_MODEL(self->rows)), listing->has_more || self->browse_prefix);
        }
    } else {
        g_autoptr(GtkCustomFilter) filter = *query ? gtk_custom_filter_new(row_matches, g_strdup(query), g_free) : NULL;
        gtk_filter_list_model_set_filter(self->display_rows, GTK_FILTER(filter));
    }
    GListModel *model = G_LIST_MODEL(self->display_rows);
    guint single = provider_position_in(model, self->find_single);
    g_autoptr(GtkBitset) selected = take_selection_in(model, all);
    g_autoptr(GtkBitset) mask = gtk_bitset_new_range(0, g_list_model_get_n_items(model));
    gtk_selection_model_set_selection(GTK_SELECTION_MODEL(self->multi_selection), selected, mask);
    gtk_single_selection_set_selected(self->selection, single);
    self->changing_selection = FALSE;
    if (!*query) {
        g_clear_pointer(&self->find_hidden, gtk_bitset_unref);
        if (self->find_picked && single != GTK_INVALID_LIST_POSITION && gtk_grid_view_get_model(self->browser_grid))
            gtk_grid_view_scroll_to(self->browser_grid, single, GTK_LIST_SCROLL_NONE, NULL);
        else if (self->find_picked && single != GTK_INVALID_LIST_POSITION && gtk_list_view_get_model(self->browser_list))
            gtk_list_view_scroll_to(self->browser_list, single, GTK_LIST_SCROLL_NONE, NULL);
        else restore_browser_scroll(self, self->find_scroll);
    }
    selection_changed(NULL, NULL, self);
}

static void local_find_close(GeezerApplication *self)
{
    if (!self->window || !self->local_find_bar) return;
    GtkEditable *entry = GTK_EDITABLE(self->local_find_entry);
    if (*gtk_editable_get_text(entry)) gtk_editable_set_text(entry, "");
    else local_find_set_query(self, 0);
    gtk_search_bar_set_search_mode(self->local_find_bar, FALSE);
}

static gboolean can_extend_find(GeezerApplication *self, GeezerArtistPane pane)
{
    if (!page_controls_idle(self) || !geezer_controller_authenticated(self->controller) || !*find_query(self) ||
        g_strcmp0(self->browser_path, geezer_controller_path(self->controller))) return FALSE;
    const GeezerListing *listing = visible_listing(self);
    if (listing->offset_pages)
        return geezer_listing_find_more(listing) && geezer_listing_retained(listing) < GEEZER_BROWSE_LIMIT;
    if (listing->kind != GEEZER_ENTITY_ARTIST || pane == GEEZER_ARTIST_BIO) return FALSE;
    if (pane == GEEZER_ARTIST_MUSIC) return listing->releases_has_more;
    const GeezerListing *cards = artist_pane_cards(self, pane);
    return cards ? cards->has_more : geezer_controller_artist_pane_failed(self->controller, pane);
}

static gboolean start_find_pages(gpointer data)
{
    GeezerApplication *self = data;
    self->find_source = 0;
    GeezerArtistPane pane = find_pane(self);
    if (!can_extend_find(self, pane) || self->find_stopped) return G_SOURCE_REMOVE;
    self->find_started = TRUE;
    if (pane == GEEZER_ARTIST_MUSIC) {
        const GeezerListing *listing = visible_listing(self);
        if (listing->offset_pages && !self->browse_prefix && (listing->playable || !library_mask(self->browser_path)))
            self->browse_prefix = listing->length;
        geezer_controller_set_page_find(self->controller, TRUE);
    } else if (artist_pane_cards(self, pane)) geezer_controller_set_artist_find(self->controller, pane, TRUE);
    else geezer_controller_load_artist_pane(self->controller, pane, 0); /* Retry an initial page. */
    return G_SOURCE_REMOVE;
}

/* Keep the scheduled read, action and status tied to the same continuation. */
static const gchar *update_find_pages(GeezerApplication *self, const GeezerListing *listing)
{
    GeezerArtistPane pane = find_pane(self);
    gboolean more = can_extend_find(self, pane);
    gtk_widget_set_visible(self->find_action, more);
    if (!more) {
        g_clear_handle_id(&self->find_source, g_source_remove);
        if (!self->find_limit) return "";
        if (listing->edited && listing->has_more) return " · refresh to continue";
        if (listing->saved_partial) return " · partial library";
        if (library_size(listing) >= GEEZER_BROWSE_LIMIT &&
            (listing->local_snapshot ? listing->has_more : geezer_listing_find_more(listing))) return " · view limit reached";
        return "";
    }
    gboolean failed = find_failed(self, pane);
    gboolean busy = pane == GEEZER_ARTIST_MUSIC ? geezer_controller_loading_continuation(self->controller) :
        geezer_controller_artist_pane_loading(self->controller, pane);
    /* An ordinary page or a completed batch will call us again with its new cursor. */
    if (self->find_stopped || failed || busy) g_clear_handle_id(&self->find_source, g_source_remove);
    else if (!self->find_source) self->find_source = self->find_started ?
        g_idle_add(start_find_pages, self) : g_timeout_add(350, start_find_pages, self);
    gtk_button_set_label(GTK_BUTTON(self->find_action), failed ? "Retry" : self->find_stopped ? "Resume" : "Stop");
    if (self->find_stopped && !failed) return " · search stopped";
    if (listing->offset_pages && listing->playable) return failed ? " · could not load tracks" : " · loading tracks…";
    if (listing->offset_pages) return failed ? " · could not load items" : " · loading items…";
    if (pane == GEEZER_ARTIST_SIMILAR) return failed ? " · could not load artists" : " · loading artists…";
    if (pane == GEEZER_ARTIST_FEATURED) return failed ? " · could not load featured releases" : " · loading featured releases…";
    return failed ? " · could not load releases" : " · loading releases…";
}

static void local_find_update(GeezerApplication *self)
{
    if (!self->window || !self->local_find_bar || !self->content_stack) return;
    update_more_button(self);
    gboolean enabled = (self->pending_state ? self->pending_state->artist_pane : self->artist_pane) != GEEZER_ARTIST_BIO;
    if (gtk_widget_get_visible(self->local_find_button) != enabled) {
        gtk_widget_set_visible(self->local_find_button, enabled);
        local_find_capture(self->window, NULL, self);
    }
    const GeezerListing *listing = visible_listing(self);
    const gchar *status = update_find_pages(self, listing);
    if (!enabled) return;
    if (self->pending_state) {
        set_label(self->local_find_count_label, "Waiting for this page…");
        return;
    }
    const gchar *view = gtk_stack_get_visible_child_name(self->content_stack);
    guint matches, loaded;
    if (self->find_limit) {
        matches = self->find_matches;
        loaded = library_size(listing);
        queue_browser_viewport(self); /* A short projection may not change the adjustment. */
    } else if (!g_strcmp0(view, "list") || !g_strcmp0(view, "grid")) {
        matches = g_list_model_get_n_items(G_LIST_MODEL(self->display_rows));
        loaded = g_list_model_get_n_items(G_LIST_MODEL(self->rows));
    } else local_find_sections(self, &matches, &loaded);

    const gchar *unit = loaded == 1 ? "item" : "items";
    g_autofree gchar *count = matches ? g_strdup_printf("%u of %u loaded %s%s", matches, loaded, unit, status) :
        g_strdup_printf("No matches in %u loaded %s%s", loaded, unit, status);
    set_label(self->local_find_count_label, count);
}

static void local_find_changed(GtkEditable *entry, GParamSpec *spec G_GNUC_UNUSED, GeezerApplication *self)
{
    if (!self->window || self->shutting_down || entry != GTK_EDITABLE(self->local_find_entry)) return;
    gboolean searching = *find_query(self) != '\0';
    g_clear_pointer(&self->find_index.hits, g_byte_array_unref);
    if (self->release_groups && !self->pending_state) {
        clear_pane_cards(self);
        clear_release_cards(self);
    }
    if (searching) g_clear_handle_id(&self->find_source, g_source_remove);
    else {
        self->find_stopped = FALSE;
        stop_find_pages(self);
    }
    if (!self->pending_state) {
        local_find_set_query(self, LIBRARY_BATCH);
        if (self->release_groups && searching)
            gtk_adjustment_set_value(gtk_scrolled_window_get_vadjustment(self->artist_scroll), 0);
    }
    if (!searching) clear_catalogue_index(&self->find_index);
    local_find_update(self);
}

static void local_find_stop(GtkSearchEntry *entry, GeezerApplication *self)
{
    if (!self->window || entry != self->local_find_entry || !gtk_search_bar_get_search_mode(self->local_find_bar)) return;
    local_find_close(self);
    focus_browsing(self);
}

static GtkSearchEntry *search_entry_new(const gchar *name, const gchar *prompt)
{
    GtkSearchEntry *entry = GTK_SEARCH_ENTRY(gtk_search_entry_new());
    gtk_widget_set_name(GTK_WIDGET(entry), name);
    gtk_search_entry_set_placeholder_text(entry, prompt);
    gtk_accessible_update_property(GTK_ACCESSIBLE(entry), GTK_ACCESSIBLE_PROPERTY_LABEL, prompt, -1);
    GtkEditable *delegate = gtk_editable_get_delegate(GTK_EDITABLE(entry));
    if (GTK_IS_TEXT(delegate)) gtk_text_set_max_length(GTK_TEXT(delegate), GEEZER_SEARCH_MAX_CHARS);
    return entry;
}

/* Let GTK handle text input and composition for both the sidebar and the
 * browse pane. A different editor or popup must never feed its keys to Find. */
static void local_find_capture(GtkWindow *window, GParamSpec *spec, GeezerApplication *self)
{
    (void)spec;
    if (window != self->window || !self->local_find_bar) return;
    GtkWidget *body = gtk_widget_get_parent(self->browser_content);
    for (GtkWidget *w = gtk_window_get_focus(window); w; w = gtk_widget_get_parent(w)) {
        if (w == GTK_WIDGET(self->local_find_entry) || gtk_widget_is_ancestor(w, GTK_WIDGET(self->local_find_entry))) break;
        if (GTK_IS_POPOVER(w) || ADW_IS_DIALOG(w) || w == self->suggestions || GTK_IS_EDITABLE(w) || GTK_IS_TEXT_VIEW(w)) {
            body = NULL;
            break;
        }
    }
    gtk_search_bar_set_key_capture_widget(self->local_find_bar, gtk_widget_get_visible(self->local_find_button) ? body : NULL);
}

static void build_local_find(GeezerApplication *self)
{
    self->local_find_bar = GTK_SEARCH_BAR(gtk_search_bar_new());
    self->local_find_button = find_button(self->local_find_bar, "local-find-button", "Find on this page");
    gtk_box_append(GTK_BOX(self->heading_row), self->local_find_button);
    self->local_find_entry = search_entry_new("local-find-entry", "Find on this page");
    self->local_find_count_label = GTK_LABEL(label_new("", "dim-label"));
    gtk_widget_set_name(GTK_WIDGET(self->local_find_count_label), "local-find-count");
    gtk_widget_add_css_class(GTK_WIDGET(self->local_find_count_label), "caption");
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_hexpand(GTK_WIDGET(self->local_find_entry), TRUE);
    gtk_box_append(GTK_BOX(row), GTK_WIDGET(self->local_find_entry));
    self->find_action = gtk_button_new();
    gtk_widget_set_name(self->find_action, "local-find-action");
    gtk_widget_set_visible(self->find_action, FALSE);
    g_signal_connect_object(self->find_action, "clicked", G_CALLBACK(request_continuation), self, 0);
    gtk_box_append(GTK_BOX(row), self->find_action);
    gtk_box_append(GTK_BOX(box), row);
    gtk_box_append(GTK_BOX(box), GTK_WIDGET(self->local_find_count_label));
    gtk_search_bar_set_child(self->local_find_bar, box);
    /* Run before the bar's own stop handler: only Escape returns focus to the list. */
    g_signal_connect_object(self->local_find_entry, "stop-search", G_CALLBACK(local_find_stop), self, 0);
    gtk_search_bar_connect_entry(self->local_find_bar, GTK_EDITABLE(self->local_find_entry));
    /* A replacement may emit changed for both deletion and insertion. Only
     * the final text tells us whether to cancel a running metadata read. */
    g_signal_connect_object(self->local_find_entry, "notify::text", G_CALLBACK(local_find_changed), self, 0);

    g_signal_connect_object(self->window, "notify::focus-widget", G_CALLBACK(local_find_capture), self, 0);
    local_find_capture(self->window, NULL, self);
}

static void build_browser(GeezerApplication *self, GtkBox *body, AdwBreakpoint *compact)
{
    GtkWidget *sidebar = gtk_list_box_new();
    self->sidebar = GTK_LIST_BOX(sidebar);
    gtk_widget_add_css_class(sidebar, "navigation-sidebar");
    gtk_widget_add_css_class(sidebar, "library-sidebar");
    gtk_widget_set_size_request(sidebar, 155, -1);
    self->sidebar_container = gtk_overlay_new();
    gtk_widget_set_name(self->sidebar_container, "library-sidebar");
    gtk_widget_set_size_request(self->sidebar_container, 155, -1);
    GtkWidget *sidebar_scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sidebar_scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(sidebar_scroll), sidebar);
    gtk_overlay_set_child(GTK_OVERLAY(self->sidebar_container), sidebar_scroll);
    self->navigation_handle = pane_handle_new(self, self->sidebar_container, FALSE);
    g_signal_connect_object(self->sidebar_container, "notify::visible", G_CALLBACK(pane_visibility_changed), self, 0);
    const gchar *names[] = {"Home", "Recents", "Tracks", "Albums", "Artists", "Playlists", "Flow"};
    const gchar *paths[] = {"/", "/recents", "/loved", "/albums", "/artists", "/playlists", "/flow"};
    const gchar *icons[] = {"go-home-symbolic", "document-open-recent-symbolic", "geezer-heart-filled-symbolic",
                            "media-optical-symbolic", "avatar-default-symbolic", "view-list-symbolic", "media-playlist-shuffle-symbolic"};
    GMenu *library = g_menu_new();
    for (guint i = 0; i < G_N_ELEMENTS(names); i++) {
        menu_action(library, names[i], "app.browse", g_variant_new_string(paths[i]));
        GtkWidget *row = gtk_list_box_row_new();
        GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
        gtk_box_append(GTK_BOX(box), gtk_image_new_from_icon_name(icons[i]));
        gtk_box_append(GTK_BOX(box), label_new(names[i], NULL));
        gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), box);
        g_object_set_data_full(G_OBJECT(row), "path", g_strdup(paths[i]), g_free);
        gtk_list_box_append(GTK_LIST_BOX(sidebar), row);
    }
    GMenu *refresh = g_menu_new();
    menu_action(refresh, "Refresh Library", "app.refresh-library", NULL);
    g_menu_append_section(library, NULL, G_MENU_MODEL(refresh));
    g_object_unref(refresh);
    g_signal_connect(sidebar, "row-activated", G_CALLBACK(sidebar_selected), self);
    gtk_box_append(body, self->sidebar_container);
    GtkWidget *content = adw_toolbar_view_new();
    self->browser_content = content;
    gtk_widget_set_hexpand(content, TRUE);
    gtk_widget_add_css_class(content, "catalogue-pane");
    gtk_box_append(body, content);
    /* Wrapped filters and collection actions can exceed the available height.
     * Scroll them only when needed, keeping the catalogue viewport independent. */
    GtkWidget *controls = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    GtkWidget *scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroll), TRUE);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), controls);
    gtk_widget_set_margin_bottom(scroll, 12);
    adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(content), scroll);
    GtkWidget *search_header = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_name(search_header, "search-header");
    GtkWidget *search_identity_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    self->search_area = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_name(self->search_area, "search-area");
    gtk_widget_set_hexpand(self->search_area, TRUE);
    GtkWidget *search_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    self->library_menu = gtk_menu_button_new();
    gtk_widget_set_name(self->library_menu, "library-menu");
    gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(self->library_menu), "sidebar-show-symbolic");
    gtk_widget_set_tooltip_text(self->library_menu, "Library");
    gtk_accessible_update_property(GTK_ACCESSIBLE(self->library_menu), GTK_ACCESSIBLE_PROPERTY_LABEL, "Library", -1);
    gtk_menu_button_set_menu_model(GTK_MENU_BUTTON(self->library_menu), G_MENU_MODEL(library));
    g_object_unref(library);
    gtk_widget_set_visible(self->library_menu, FALSE);
    gtk_box_append(GTK_BOX(search_row), self->library_menu);
    self->search = search_entry_new("search-entry", "Search Deezer");
    gtk_widget_set_hexpand(GTK_WIDGET(self->search), TRUE);
    g_signal_connect(self->search, "activate", G_CALLBACK(search_activate), self);
    g_signal_connect(self->search, "changed", G_CALLBACK(search_text_changed), self);
    g_signal_connect(self->search, "stop-search", G_CALLBACK(search_stop), self);
    gtk_box_append(GTK_BOX(search_row), GTK_WIDGET(self->search));
    self->spinner = GTK_SPINNER(gtk_spinner_new());
    gtk_box_append(GTK_BOX(search_row), GTK_WIDGET(self->spinner));
    gtk_box_append(GTK_BOX(self->search_area), search_row);
    /* Keep category controls usable when the browser narrows. A single
     * unbreakable row must not impose its combined width on the page. */
    self->search_filter_bar = gtk_flow_box_new();
    gtk_widget_set_name(self->search_filter_bar, "search-filters");
    gtk_widget_add_css_class(self->search_filter_bar, "search-filters");
    gtk_widget_set_halign(self->search_filter_bar, GTK_ALIGN_START);
    gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(self->search_filter_bar), GTK_SELECTION_NONE);
    gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(self->search_filter_bar), 1);
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(self->search_filter_bar), GEEZER_SEARCH_COUNT);
    gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(self->search_filter_bar), 6);
    gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(self->search_filter_bar), 6);
    const gchar *filter_labels[] = {"All", "Tracks", "Artists", "Albums", "Playlists"};
    const gchar *filter_names[] = {"all", "tracks", "artists", "albums", "playlists"};
    static_assert(G_N_ELEMENTS(filter_labels) == GEEZER_SEARCH_COUNT);
    static_assert(G_N_ELEMENTS(filter_names) == GEEZER_SEARCH_COUNT);
    for (guint i = 0; i < GEEZER_SEARCH_COUNT; ++i) {
        GtkWidget *button = gtk_toggle_button_new_with_label(filter_labels[i]);
        gchar *name = g_strdup_printf("search-filter-%s", filter_names[i]);
        gtk_widget_set_name(button, name);
        g_free(name);
        gtk_widget_add_css_class(button, "pill");
        self->search_filters[i] = GTK_TOGGLE_BUTTON(button);
        if (i) gtk_toggle_button_set_group(GTK_TOGGLE_BUTTON(button), self->search_filters[0]);
        g_object_set_data(G_OBJECT(button), "search-filter", GUINT_TO_POINTER(i));
        g_signal_connect(button, "toggled", G_CALLBACK(search_filter_toggled), self);
        gtk_flow_box_append(GTK_FLOW_BOX(self->search_filter_bar), button);
    }
    gtk_box_append(GTK_BOX(self->search_area), self->search_filter_bar);
    self->suggestions = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_name(self->suggestions, "search-suggestions");
    gtk_widget_add_css_class(self->suggestions, "search-suggestions");
    self->suggestion_status = GTK_LABEL(label_new("Suggestions", "dim-label"));
    gtk_label_set_wrap(self->suggestion_status, TRUE);
    gtk_box_append(GTK_BOX(self->suggestions), GTK_WIDGET(self->suggestion_status));
    GtkWidget *suggestion_scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(suggestion_scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(suggestion_scroll), 260);
    gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(suggestion_scroll), TRUE);
    self->suggestion_list = GTK_LIST_BOX(gtk_list_box_new());
    gtk_widget_set_name(GTK_WIDGET(self->suggestion_list), "search-suggestion-list");
    gtk_widget_add_css_class(GTK_WIDGET(self->suggestion_list), "boxed-list");
    gtk_widget_add_css_class(GTK_WIDGET(self->suggestion_list), "song-list");
    gtk_list_box_set_selection_mode(self->suggestion_list, GTK_SELECTION_SINGLE);
    gtk_list_box_set_activate_on_single_click(self->suggestion_list, TRUE);
    g_signal_connect(self->suggestion_list, "row-activated", G_CALLBACK(suggestion_activated), self);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(suggestion_scroll), GTK_WIDGET(self->suggestion_list));
    gtk_box_append(GTK_BOX(self->suggestions), suggestion_scroll);
    self->suggestion_more = gtk_button_new_with_label("See all results");
    gtk_widget_set_name(self->suggestion_more, "search-suggestion-more");
    gtk_widget_add_css_class(self->suggestion_more, "flat");
    gtk_widget_set_halign(self->suggestion_more, GTK_ALIGN_START);
    g_signal_connect(self->suggestion_more, "clicked", G_CALLBACK(suggestion_more_clicked), self);
    gtk_box_append(GTK_BOX(self->suggestions), self->suggestion_more);
    gtk_widget_set_visible(self->suggestions, FALSE);
    gtk_box_append(GTK_BOX(self->search_area), self->suggestions);
    GtkEventController *focus = gtk_event_controller_focus_new();
    self->search_focus = GTK_EVENT_CONTROLLER_FOCUS(focus);
    g_signal_connect(focus, "enter", G_CALLBACK(search_focus_enter), self);
    g_signal_connect(focus, "leave", G_CALLBACK(search_focus_leave), self);
    gtk_widget_add_controller(self->search_area, focus);
    GtkEventController *keys = gtk_event_controller_key_new();
    gtk_event_controller_set_name(keys, "search-shortcuts");
    gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_BUBBLE);
    g_signal_connect(keys, "key-pressed", G_CALLBACK(search_key), self);
    gtk_widget_add_controller(self->search_area, keys);
    keys = gtk_event_controller_key_new();
    gtk_event_controller_set_name(keys, "search-navigation");
    gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
    g_signal_connect(keys, "key-pressed", G_CALLBACK(search_navigation_key), self);
    gtk_widget_add_controller(self->search_area, keys);
    gtk_box_append(GTK_BOX(search_identity_row), self->search_area);
    gtk_box_append(GTK_BOX(search_identity_row), geezer_preferences_attach(self->preferences, self->window, compact));
    gtk_box_append(GTK_BOX(search_header), search_identity_row);
    GtkWidget *search_boundary = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_widget_set_name(search_boundary, "search-boundary");
    gtk_box_append(GTK_BOX(search_header), search_boundary);
    gtk_box_append(GTK_BOX(controls), search_header);
    sync_search_controls(self, "", GEEZER_SEARCH_ALL);

    self->sort_dropdown = GTK_DROP_DOWN(gtk_drop_down_new(G_LIST_MODEL(gtk_string_list_new(NULL)), NULL));
    gtk_widget_set_name(GTK_WIDGET(self->sort_dropdown), "catalogue-sort");
    gtk_widget_add_css_class(GTK_WIDGET(self->sort_dropdown), "flat");
    gtk_accessible_update_property(GTK_ACCESSIBLE(self->sort_dropdown), GTK_ACCESSIBLE_PROPERTY_LABEL, "Sort results", -1);
    g_signal_connect(self->sort_dropdown, "notify::selected", G_CALLBACK(catalogue_sort_changed), self);
    self->sort_scope = GTK_LABEL(label_new("Loaded items", "dim-label"));
    gtk_widget_set_name(GTK_WIDGET(self->sort_scope), "catalogue-sort-scope");
    gtk_label_set_max_width_chars(self->sort_scope, 20);
    gtk_widget_add_css_class(GTK_WIDGET(self->sort_scope), "caption");
    self->select_toggle = gtk_toggle_button_new_with_label("Exit selection");
    gtk_widget_set_name(self->select_toggle, "catalogue-select");
    gtk_widget_set_tooltip_text(self->select_toggle, "Return to browsing without another queue action");
    gtk_actionable_set_action_name(GTK_ACTIONABLE(self->select_toggle), "app.select");
    self->selection_bar = gtk_flow_box_new();
    gtk_widget_set_name(self->selection_bar, "catalogue-selection");
    gtk_widget_add_css_class(self->selection_bar, "selection-actions");
    gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(self->selection_bar), GTK_SELECTION_NONE);
    gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(self->selection_bar), 1);
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(self->selection_bar), 6);
    gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(self->selection_bar), 6);
    gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(self->selection_bar), 6);
    self->selection_count = GTK_LABEL(label_new("0 selected", "dim-label"));
    gtk_widget_set_name(GTK_WIDGET(self->selection_count), "selection-count");
    gtk_flow_box_append(GTK_FLOW_BOX(self->selection_bar), GTK_WIDGET(self->selection_count));
    self->selection_next = gtk_button_new_with_label("Play Next");
    gtk_widget_set_name(self->selection_next, "selection-next");
    gtk_actionable_set_action_name(GTK_ACTIONABLE(self->selection_next), "app.selection-next");
    gtk_flow_box_append(GTK_FLOW_BOX(self->selection_bar), self->selection_next);
    self->enqueue_button = gtk_button_new_with_label("Add to Queue");
    gtk_widget_set_name(self->enqueue_button, "selection-append");
    gtk_actionable_set_action_name(GTK_ACTIONABLE(self->enqueue_button), "app.selection-append");
    gtk_flow_box_append(GTK_FLOW_BOX(self->selection_bar), self->enqueue_button);
    GtkWidget *select_all = gtk_button_new_with_label("Select All");
    gtk_actionable_set_action_name(GTK_ACTIONABLE(select_all), "app.select-all");
    gtk_flow_box_append(GTK_FLOW_BOX(self->selection_bar), select_all);
    GtkWidget *select_none = gtk_button_new_with_label("Clear");
    gtk_actionable_set_action_name(GTK_ACTIONABLE(select_none), "app.select-none");
    gtk_flow_box_append(GTK_FLOW_BOX(self->selection_bar), select_none);
    gtk_flow_box_append(GTK_FLOW_BOX(self->selection_bar), self->select_toggle);
    gtk_widget_set_visible(self->selection_bar, FALSE);
    gtk_box_append(GTK_BOX(controls), self->selection_bar);
    build_detail_header(self, GTK_BOX(controls));
    self->artist_switcher = g_object_new(GTK_TYPE_STACK_SWITCHER, "name", "artist-pane-switcher",
        "halign", GTK_ALIGN_START, "hexpand", TRUE, NULL);
    self->artist_tab_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_append(GTK_BOX(self->artist_tab_row), GTK_WIDGET(self->artist_switcher));
    gtk_widget_set_visible(self->artist_tab_row, FALSE);
    gtk_box_append(GTK_BOX(controls), self->artist_tab_row);
    GtkWidget *heading_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    self->heading_row = heading_row;
    gtk_widget_set_name(heading_row, "catalogue-heading-row");
    self->heading = GTK_LABEL(label_new("Home", "content-heading"));
    gtk_widget_set_hexpand(GTK_WIDGET(self->heading), TRUE);
    gtk_box_append(GTK_BOX(heading_row), GTK_WIDGET(self->heading));
    self->playlist_filters = playlist_filter_bar_new(self);
    GtkWidget *actions = g_object_new(GTK_TYPE_FLOW_BOX, "selection-mode", GTK_SELECTION_NONE,
        "min-children-per-line", 1u, "max-children-per-line", 2u, "column-spacing", 12u, "row-spacing", 6u,
        "halign", GTK_ALIGN_START, "hexpand", TRUE, NULL);
    gtk_widget_add_css_class(actions, "header-actions");
    GtkWidget *create = gtk_button_new_with_label("+ New playlist");
    gtk_actionable_set_action_name(GTK_ACTIONABLE(create), "app.playlist-create");
    gtk_widget_set_halign(create, GTK_ALIGN_START);
    gtk_flow_box_append(GTK_FLOW_BOX(actions), self->playlist_filters);
    gtk_flow_box_append(GTK_FLOW_BOX(actions), create);
    g_object_bind_property(self->playlist_filters, "visible", actions, "visible", G_BINDING_SYNC_CREATE);
    gtk_box_append(GTK_BOX(heading_row), actions);
    self->play_all = gtk_button_new_with_label("Play All");
    g_signal_connect(self->play_all, "clicked", G_CALLBACK(play_all_clicked), self);
    gtk_box_append(GTK_BOX(heading_row), self->play_all);
    self->recents_refresh = gtk_button_new_from_icon_name("view-refresh-symbolic");
    gtk_widget_set_name(self->recents_refresh, "recents-refresh");
    gtk_widget_set_tooltip_text(self->recents_refresh, "Refresh Recents");
    gtk_accessible_update_property(GTK_ACCESSIBLE(self->recents_refresh),
        GTK_ACCESSIBLE_PROPERTY_LABEL, "Refresh Recents", -1);
    gtk_actionable_set_action_name(GTK_ACTIONABLE(self->recents_refresh), "app.refresh-recents");
    gtk_widget_set_visible(self->recents_refresh, FALSE);
    gtk_box_append(GTK_BOX(heading_row), self->recents_refresh);
    gtk_box_append(GTK_BOX(heading_row), GTK_WIDGET(self->sort_dropdown));
    build_local_find(self);
    gtk_box_append(GTK_BOX(controls), heading_row);

    create_catalogue_rows(self);
    self->display_rows = gtk_filter_list_model_new(G_LIST_MODEL(g_object_ref(self->sectioned_rows)), NULL);
    self->selection = gtk_single_selection_new(G_LIST_MODEL(g_object_ref(self->display_rows)));
    gtk_single_selection_set_autoselect(self->selection, FALSE);
    gtk_single_selection_set_can_unselect(self->selection, TRUE);
    g_signal_connect(self->selection, "notify::selected", G_CALLBACK(selection_changed), self);
    self->multi_selection = gtk_multi_selection_new(G_LIST_MODEL(g_object_ref(self->display_rows)));
    g_signal_connect(self->multi_selection, "selection-changed", G_CALLBACK(multi_selection_changed), self);
    GtkWidget *list = gtk_list_view_new(NULL, factory_new(self, FALSE));
    self->browser_list = GTK_LIST_VIEW(list);
    self->album_header_factory = gtk_signal_list_item_factory_new();
    g_signal_connect(self->album_header_factory, "setup", G_CALLBACK(album_header_setup), NULL);
    g_signal_connect(self->album_header_factory, "bind", G_CALLBACK(album_header_bind), NULL);
    gtk_widget_set_name(list, "browser-list");
    add_view_context_keys(list);
    g_signal_connect(list, "activate", G_CALLBACK(list_activated), self);
    GtkWidget *grid = gtk_grid_view_new(NULL, factory_new(self, TRUE));
    self->browser_grid = GTK_GRID_VIEW(grid);
    gtk_widget_set_name(grid, "browser-grid");
    add_view_context_keys(grid);
    gtk_grid_view_set_min_columns(GTK_GRID_VIEW(grid), 1);
    gtk_grid_view_set_max_columns(GTK_GRID_VIEW(grid), 6);
    g_signal_connect(grid, "activate", G_CALLBACK(list_activated), self);
    GtkWidget *catalogues[] = {list, grid};
    for (guint i = 0; i < G_N_ELEMENTS(catalogues); ++i) {
        GtkEventController *keys = gtk_event_controller_key_new();
        gtk_event_controller_set_name(keys, "catalogue-shortcuts");
        gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
        g_signal_connect(keys, "key-pressed", G_CALLBACK(catalogue_key), self);
        gtk_widget_add_controller(catalogues[i], keys);
    }
    self->content_stack = GTK_STACK(gtk_stack_new());
    gtk_widget_set_name(GTK_WIDGET(self->content_stack), "browser-stack");
    gtk_widget_set_vexpand(GTK_WIDGET(self->content_stack), TRUE);
    GtkWidget *list_scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(list_scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(list_scroll), list);
    GtkWidget *grid_scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(grid_scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(grid_scroll), grid);
    gtk_stack_add_named(self->content_stack, list_scroll, "list");
    gtk_stack_add_named(self->content_stack, grid_scroll, "grid");
    GtkWidget *artist_scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(artist_scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    self->artist_sections = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_widget_set_name(self->artist_sections, "artist-sections");
    self->artist_scroll = GTK_SCROLLED_WINDOW(artist_scroll);
    gtk_scrolled_window_set_child(self->artist_scroll, self->artist_sections);
    gtk_stack_add_named(self->content_stack, artist_scroll, "artist");
    watch_browser_scroll(self, TRUE);
    g_signal_connect_swapped(gtk_scrolled_window_get_hadjustment(self->artist_scroll), "changed",
                             G_CALLBACK(queue_browser_viewport), self);
    GtkWidget *search_scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(search_scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    self->search_sections = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
    gtk_widget_set_name(self->search_sections, "search-overview");
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(search_scroll), self->search_sections);
    gtk_stack_add_named(self->content_stack, search_scroll, "search");
    GtkWidget *home_scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_overlay_scrolling(GTK_SCROLLED_WINDOW(home_scroll), FALSE);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(home_scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    self->home_sections = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
    gtk_widget_set_name(self->home_sections, "home-sections");
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(home_scroll), self->home_sections);
    gtk_stack_add_named(self->content_stack, home_scroll, "home");
    self->empty = ADW_STATUS_PAGE(adw_status_page_new());
    gtk_widget_set_name(GTK_WIDGET(self->empty), "browser-empty");
    adw_status_page_set_icon_name(self->empty, "audio-x-generic-symbolic");
    adw_status_page_set_title(self->empty, "Welcome to Geezer");
    adw_status_page_set_description(self->empty, "Connect your Deezer account to browse and play your music.");
    GtkWidget *connect = gtk_button_new_with_label("Connect Account");
    gtk_widget_add_css_class(connect, "suggested-action");
    gtk_widget_set_halign(connect, GTK_ALIGN_CENTER);
    gtk_actionable_set_action_name(GTK_ACTIONABLE(connect), "app.account");
    adw_status_page_set_child(self->empty, connect);
    gtk_stack_add_named(self->content_stack, GTK_WIDGET(self->empty), "empty");
    gtk_stack_set_visible_child_name(self->content_stack, "empty");
    self->album_play_size = gtk_size_group_new(GTK_SIZE_GROUP_HORIZONTAL);
    self->album_tail_size = gtk_size_group_new(GTK_SIZE_GROUP_HORIZONTAL);
    self->album_columns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_widget_set_name(self->album_columns, "album-track-columns");
    gtk_widget_add_css_class(self->album_columns, "album-column-header");
    GtkWidget *leading = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_size_group_add_widget(self->album_play_size, leading);
    gtk_box_append(GTK_BOX(self->album_columns), leading);
    GtkWidget *track_heading = label_new("Track", "dim-label");
    gtk_widget_add_css_class(track_heading, "caption");
    gtk_widget_set_hexpand(track_heading, TRUE);
    gtk_box_append(GTK_BOX(self->album_columns), track_heading);
    self->album_column_title = GTK_LABEL(label_new("With", "dim-label"));
    gtk_widget_set_name(GTK_WIDGET(self->album_column_title), "album-artist-column");
    gtk_widget_add_css_class(GTK_WIDGET(self->album_column_title), "caption");
    gtk_label_set_width_chars(self->album_column_title, 24);
    gtk_label_set_max_width_chars(self->album_column_title, 24);
    gtk_box_append(GTK_BOX(self->album_columns), GTK_WIDGET(self->album_column_title));
    GtkWidget *time_heading = label_new("Time", "dim-label");
    gtk_widget_add_css_class(time_heading, "caption");
    gtk_size_group_add_widget(self->album_tail_size, time_heading);
    gtk_box_append(GTK_BOX(self->album_columns), time_heading);
    gtk_widget_set_visible(self->album_columns, FALSE);

    /* One breakpoint follows the actual catalogue width after sidebar/Queue
     * allocation. Keep each scroller directly around its virtualized view. */
    GtkWidget *album_breakpoints = adw_breakpoint_bin_new();
    gtk_widget_set_name(album_breakpoints, "album-breakpoints");
    gtk_widget_set_size_request(album_breakpoints, 240, 100);
    gtk_widget_set_vexpand(album_breakpoints, TRUE);
    GtkWidget *album_content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_box_append(GTK_BOX(album_content), GTK_WIDGET(self->local_find_bar));
    gtk_widget_set_margin_bottom(self->album_columns, 12);
    gtk_box_append(GTK_BOX(album_content), self->album_columns);
    gtk_box_append(GTK_BOX(album_content), GTK_WIDGET(self->content_stack));
    adw_breakpoint_bin_set_child(ADW_BREAKPOINT_BIN(album_breakpoints), album_content);
    AdwBreakpoint *album_breakpoint = adw_breakpoint_new(adw_breakpoint_condition_parse("max-width: 680sp"));
    g_signal_connect_object(album_breakpoint, "apply", G_CALLBACK(album_breakpoint_apply), self, 0);
    g_signal_connect_object(album_breakpoint, "unapply", G_CALLBACK(album_breakpoint_unapply), self, 0);
    adw_breakpoint_bin_add_breakpoint(ADW_BREAKPOINT_BIN(album_breakpoints), album_breakpoint);
    adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(content), album_breakpoints);
    GtkWidget *footer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_margin_top(footer, 12);
    self->status = GTK_LABEL(label_new("Connect your account to get started", "dim-label"));
    gtk_widget_set_hexpand(GTK_WIDGET(self->status), TRUE);
    gtk_box_append(GTK_BOX(footer), GTK_WIDGET(self->status));
    gtk_box_append(GTK_BOX(footer), GTK_WIDGET(self->sort_scope));
    self->more_button = gtk_button_new_with_label("Load More");
    gtk_widget_set_name(self->more_button, "browser-more");
    g_signal_connect_swapped(self->more_button, "clicked", G_CALLBACK(load_browser_page), self);
    gtk_box_append(GTK_BOX(footer), self->more_button);
    adw_toolbar_view_add_bottom_bar(ADW_TOOLBAR_VIEW(content), footer);
}

static void render_listing(GeezerApplication *self, const GeezerListing *listing, const gchar *path)
{
    if (!self->window || !self->rows) return;
    /* Check at delivery: the user may have moved to another control while the page loaded. */
    gboolean had_focus = page_has_focus(self);
    gboolean changed_path = g_strcmp0(self->browser_path, path) != 0;
    if (!self->find_hidden) self->find_picked = FALSE;
    guint64 generation = geezer_controller_listing_generation(self->controller);
#ifdef GEEZER_TESTING
    if (self->test_listing) generation = self->test_listing_generation;
#endif
    /* Navigation cleared the outgoing query before dispatch. Keystrokes while
     * waiting are for the incoming page, not the stale listing on screen. */
    if (changed_path || generation != self->catalogue_generation) {
        gsize depth = self->pending_state ? MAX(self->pending_state->loaded_count, LIBRARY_BATCH) : LIBRARY_BATCH;
        self->browse_prefix = listing->local_snapshot && depth < listing->length ? depth : 0;
        clear_catalogue_index(&self->find_index);
    }
    if (!self->pending_state && (changed_path || generation != self->catalogue_generation)) {
        self->find_limit = 0; /* The outgoing buffer no longer belongs to the visible listing. */
        local_find_close(self);
    }
    GHashTable *selected = changed_path || self->find_limit ? NULL : capture_bulk_selection(self);
    GeezerPageState *restore = NULL;
    /* Reopening a window can render the previous listing while a refresh
     * is pending. Only its completed response commits this checkpoint. */
    if (self->pending_state && !g_strcmp0(self->pending_state->path, path) &&
        !geezer_controller_browsing(self->controller)) {
        restore = g_steal_pointer(&self->pending_state);
        g_clear_pointer(&self->navigation_backup, geezer_navigation_free);
    } else if (!changed_path && !self->pending_state)
        restore = snapshot_page(self, FALSE);
    if (changed_path) {
        set_selection_mode(self, FALSE);
        self->catalogue_sort = GEEZER_CATALOGUE_SORT_PROVIDER;
    }
    if (listing->kind == GEEZER_ENTITY_ARTIST && g_strcmp0(path, self->artist_key)) {
        g_free(self->artist_key);
        self->artist_key = g_strdup(path);
        self->top_tracks_expanded = FALSE;
    }
    if (restore) {
        self->top_tracks_expanded = restore->top_tracks_expanded;
        self->catalogue_sort = restore->catalogue_sort < GEEZER_CATALOGUE_SORT_COUNT ?
            restore->catalogue_sort : GEEZER_CATALOGUE_SORT_PROVIDER;
    }
    if (changed_path && !restore) {
        gchar *query = NULL;
        GeezerSearchFilter filter;
        if (geezer_search_parse_route(path, &query, &filter)) {
            sync_search_controls(self, query, filter);
            g_free(query);
        }
    }
    guint64 previous_revision = self->listing_revision;
    set_catalogue_context(self, path, generation);
    path = self->browser_path;
    gboolean playlists = !strcmp(path, "/playlists");
    if ((listing->search_all || g_str_has_prefix(path, "/search/playlist?")) && !self->pending_state &&
        self->playlist_lookup_revision != self->listing_revision && !geezer_controller_playlists(self->controller)) {
        for (gsize i = 0; i < listing->length; ++i) if (listing->entries[i].playlist_followable) {
            self->playlist_lookup_revision = self->listing_revision;
            geezer_controller_ensure_playlists(self->controller);
            break;
        }
    }
    if (changed_path || !playlists) self->playlist_filter = 0;
    if (restore && playlists) self->playlist_filter = restore->playlist_filter;
    gtk_widget_set_visible(self->playlist_filters, playlists);
    gtk_widget_set_hexpand(GTK_WIDGET(self->heading), !playlists);
    if (playlists) sync_playlist_buttons(self);
    gsize count = update_catalogue_controls(self, listing);
    update_album_columns(self);
    gtk_list_view_set_header_factory(self->browser_list,
        listing->kind == GEEZER_ENTITY_ALBUM && listing->album_multiple_disks ? self->album_header_factory : NULL);
    if (listing->kind == GEEZER_ENTITY_ALBUM)
        gtk_widget_add_css_class(GTK_WIDGET(self->browser_list), "album-tracks");
    else gtk_widget_remove_css_class(GTK_WIDGET(self->browser_list), "album-tracks");
    gboolean artist = listing->kind == GEEZER_ENTITY_ARTIST;
    gboolean home = !strcmp(path, "/");

    gboolean use_list = listing->playable;
    const gchar *view = home ? "home" : artist ? "artist" :
        count ? (listing->search_all ? "search" : use_list ? "list" : "grid") : "empty";
    /* Detach the old page before inserting the new page's rows. Attach the
     * incoming view only after filling the shared model, so neither view
     * briefly creates cards or artwork requests for the wrong listing. */
    detach_inactive_browser_views(self, view);
    refresh_playback_marker(self, TRUE);
    /* Only refresh an existing filter here. A query typed during navigation
     * must capture the destination's selection and scroll after restore_page_view(). */
    if (self->find_hidden && library_size(listing) && !self->pending_state && *find_query(self))
        local_find_set_query(self, MAX(self->find_limit, LIBRARY_BATCH));
    else rebuild_catalogue_rows(self, listing);

    const gchar *heading = home ? "Home" :
                           !strcmp(path, "/recents") ? "Recents" :
                           !strcmp(path, "/loved") ? "Tracks" :
                           !strcmp(path, "/albums") ? "Albums" :
                           !strcmp(path, "/artists") ? "Artists" :
                           !strcmp(path, "/playlists") ? "Playlists" :
                           !strcmp(path, "/flow") ? "Flow" :
                           g_str_has_prefix(path, "/search/") ? "Search results" : "Browse";
    set_label(self->heading, text_or(listing->title, heading));
    refresh_detail_header(self, listing, path, previous_revision != self->listing_revision);
    rebuild_artist_sections(self, listing, path, restore);
    place_heading_control(self->local_find_button, artist ? self->artist_tab_row :
                          gtk_widget_get_visible(self->detail_header) ? self->detail_action_row : self->heading_row);
    rebuild_search_sections(self, listing, path);
    rebuild_home(self, listing, path);
    if (!count && self->playlist_filter) {
        adw_status_page_set_title(self->empty, listing->has_more || listing->saved_partial ? "No matching playlists loaded" :
            self->playlist_filter == GEEZER_PLAYLIST_PERSONAL ? "No personal playlists" : "No added playlists");
        adw_status_page_set_description(self->empty, listing->has_more ?
            "Load more playlists to keep looking." : "Choose All to see your loaded playlists.");
        gtk_widget_set_visible(adw_status_page_get_child(self->empty), FALSE);
    } else if (!count) {
        gboolean connected = geezer_controller_authenticated(self->controller);
        gboolean search_page = g_str_has_prefix(path, "/search/");
        gboolean recents = !strcmp(path, "/recents");
        adw_status_page_set_title(self->empty, recents ? "No recent tracks" : connected ? search_page ? "No search results" : "No items to show" : "Welcome to Geezer");
        adw_status_page_set_description(self->empty, recents ?
            "Your Deezer listening history has no tracks to show. Play something, then refresh." : connected ? search_page ?
            "Try another category or a different search." : "Try another section or a different search." :
                                        "Connect your Deezer account to browse and play your music.");
        gtk_widget_set_visible(adw_status_page_get_child(self->empty), !connected && !recents);
    }
    show_browser_view(self, view);
    if (home) set_label(self->status, "");
    else if (!artist) show_item_count(self, count, listing->has_more || self->browse_prefix);
    gtk_widget_set_sensitive(self->play_all, count && listing->playable);
    gtk_widget_set_visible(self->play_all, listing->playable && !gtk_widget_get_visible(self->detail_header));

    selection_changed(NULL, NULL, self);
    if (self->sidebar) {
        gtk_list_box_unselect_all(self->sidebar);
        for (GtkWidget *child = gtk_widget_get_first_child(GTK_WIDGET(self->sidebar)); child;
             child = gtk_widget_get_next_sibling(child))
            if (!g_strcmp0(g_object_get_data(G_OBJECT(child), "path"), path)) {
                gtk_list_box_select_row(self->sidebar, GTK_LIST_BOX_ROW(child));
                break;
            }
    }
    if (restore) {
        restore_page_view(self, restore);
        if (!self->find_hidden && *find_query(self)) local_find_set_query(self, LIBRARY_BATCH);
        geezer_page_state_free(restore);
    } else if (changed_path) {
        GeezerPageState initial = {.path=(gchar *)path};
        restore_page_view(self, &initial);
    }
    restore_bulk_selection(self, selected);
    g_clear_pointer(&selected, g_hash_table_unref);
    selection_changed(NULL, NULL, self);
    update_page_controls(self);
    local_find_update(self);
    if (had_focus && (changed_path || !page_has_focus(self))) focus_browsing(self);
    update_back(self);
}

static void rebuild_rows(GeezerApplication *self)
{
    render_listing(self, geezer_controller_listing(self->controller),
                    geezer_controller_path(self->controller));
}

static void listing_changed(GeezerController *controller, GeezerApplication *self)
{
    if (self->setting_playlist_prefix && !g_strcmp0(geezer_controller_path(controller), "/playlists")) return;
    if (g_strcmp0(self->browser_path, geezer_controller_path(controller))) close_credits(self);
    /* Successful catalogue navigation commits even while playback keeps the
     * application alive without a window. Retain only the view-state copy
     * until reopening; a later playback error must not roll back this page. */
    if (self->pending_state && !g_strcmp0(self->pending_state->path, geezer_controller_path(controller)))
        g_clear_pointer(&self->navigation_backup, geezer_navigation_free);
    rebuild_rows(self);
    finish_source_reveal(self);
    refresh_visible_library(self);
}

static void releases_changed(GeezerController *controller, GeezerApplication *self)
{
    if (!self->window || g_strcmp0(self->browser_path, geezer_controller_path(controller))) return;
    const GeezerListing *listing = geezer_controller_listing(controller);
    update_catalogue_controls(self, listing);
    /* A replacement, retry or the release limit can change the page notice
     * without replacing the artist header or its top-track rows. */
    set_label(self->page_notice, listing->notice);
    gtk_widget_set_visible(GTK_WIDGET(self->page_notice), listing->notice && *listing->notice);
    refresh_discography(self, listing);
}

static void favourites_changed(GeezerController *controller, GeezerApplication *self)
{
    (void)controller;
    GAction *refresh = g_action_map_lookup_action(G_ACTION_MAP(self), "refresh-library");
    if (refresh) g_simple_action_set_enabled(G_SIMPLE_ACTION(refresh),
        favourites_available(self) && !favourites_refreshing(self));
    if (self->window) update_favourite_tree(self, GTK_WIDGET(self->window));
    if (self->find_limit && visible_listing(self)->edited) local_find_update(self);
    else update_more_button(self);
}

static void favourites_refreshed(GeezerController *controller, GeezerApplication *self)
{
    (void)controller;
    /* Automatic membership reads repaint hearts without replacing rows.
     * Only Refresh Library marks sections for deliberate replacement. */
    refresh_visible_library(self);
}

typedef struct {
    GWeakRef application;
    gchar *source_uri;
    guint64 generation;
} MprisArtworkRequest;

/* This state belongs to the listening session, not to its optional window.
 * File cleanup is queued on the existing artwork scheduler and never waits
 * for a worker on GTK's main context. */
static void reset_mpris_artwork(GeezerApplication *self, gboolean clear_export)
{
    gboolean had_state = self->mpris_art_source || self->mpris_art_uri || self->mpris_art_cancel;
    ++self->mpris_art_generation;
    self->mpris_art_retry = FALSE;
    if (self->mpris_art_cancel) g_cancellable_cancel(self->mpris_art_cancel);
    g_clear_object(&self->mpris_art_cancel);
    g_clear_pointer(&self->mpris_art_source, g_free);
    g_clear_pointer(&self->mpris_art_uri, g_free);
    if (had_state && clear_export && self->artwork)
        geezer_artwork_clear_export(self->artwork);
}

static void mpris_artwork_ready(GObject *source, GAsyncResult *result, gpointer data)
{
    MprisArtworkRequest *request = data;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *uri = geezer_artwork_export_finish(GEEZER_ARTWORK(source), result, &error);
    g_autoptr(GeezerApplication) self = g_weak_ref_get(&request->application);
    if (self && !self->shutting_down && !self->quit_pending &&
        self->mpris_art_generation == request->generation &&
        geezer_artwork_same_image(self->mpris_art_source, request->source_uri)) {
        if (self->mpris_art_uri && !uri && !error) {
            /* Withdraw the dead link so Shell sees the repair even if the
             * content-addressed filename will be identical. */
            g_clear_pointer(&self->mpris_art_uri, g_free);
            geezer_artwork_export_async(self->artwork, request->source_uri, self->mpris_art_cancel,
                                       mpris_artwork_ready, request);
            if (self->mpris) geezer_mpris_changed(self->mpris);
            return;
        }
        g_clear_object(&self->mpris_art_cancel);
        self->mpris_art_retry = g_error_matches(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        if (g_strcmp0(self->mpris_art_uri, uri)) {
            g_free(self->mpris_art_uri);
            self->mpris_art_uri = g_steal_pointer(&uri);
            if (self->mpris) geezer_mpris_changed(self->mpris);
        }
    }
    g_weak_ref_clear(&request->application);
    g_free(request->source_uri);
    g_free(request);
}

static void update_mpris_artwork(GeezerApplication *self, const gchar *source_uri, guint64 serial)
{
    if (self->shutting_down || self->quit_pending || !self->artwork) return;
    if (source_uri && !*source_uri) source_uri = NULL;
    gboolean next_track = serial != self->mpris_art_serial;
    self->mpris_art_serial = serial;
    if (!next_track && !g_strcmp0(self->mpris_art_source, source_uri)) return;
    if (geezer_artwork_same_image(self->mpris_art_source, source_uri)) {
        g_set_str(&self->mpris_art_source, source_uri);
        if (!next_track || self->mpris_art_cancel || (!self->mpris_art_uri && !self->mpris_art_retry)) return;
    } else {
        reset_mpris_artwork(self, source_uri == NULL);
        if (!source_uri) return;
        self->mpris_art_source = g_strdup(source_uri);
    }
    self->mpris_art_cancel = g_cancellable_new();
    MprisArtworkRequest *request = g_new0(MprisArtworkRequest, 1);
    g_weak_ref_init(&request->application, self);
    request->source_uri = g_strdup(source_uri);
    request->generation = self->mpris_art_generation;
    if (self->mpris_art_uri)
        geezer_artwork_check_export_async(self->artwork, self->mpris_art_cancel, mpris_artwork_ready, request);
    else
        geezer_artwork_export_async(self->artwork, source_uri, self->mpris_art_cancel, mpris_artwork_ready, request);
}

typedef struct {
    GeezerConfig selected;
    GPtrArray *profiles;
    GeezerSessionLayout layout;
    gboolean layout_loaded;
    GeezerSession *queue;
} Startup;

static void startup_free(gpointer data)
{
    Startup *start = data;
    geezer_config_clear(&start->selected);
    g_clear_pointer(&start->profiles, g_ptr_array_unref);
    geezer_session_free(start->queue);
    g_free(start);
}

static void read_playback(GTask *task, gpointer source, gpointer data, GCancellable *cancel)
{
    (void)source; (void)cancel;
    Startup *start = data;
    const gchar *id = start->selected.active_id;
    GError *error = NULL;
    start->layout_loaded = geezer_window_load(&start->layout, &error);
    if (!start->layout_loaded) {
        g_message("Geezer could not restore the window: %s", error->message);
        g_clear_error(&error);
    }
    start->profiles = geezer_profiles_load(&error);
    if (start->profiles && *id && geezer_profile_load(id, &start->selected, &error))
        start->queue = geezer_session_load(id, TRUE, &error);
    if (error) g_task_return_error(task, error);
    else g_task_return_boolean(task, TRUE);
}

static void merge_layout(GeezerSessionLayout *dest, const GeezerSessionLayout *src, guint fields)
{
    if (fields & LAYOUT_NAV) dest->navigation_width = src->navigation_width;
    if (fields & LAYOUT_QUEUE) dest->queue_width = src->queue_width;
    if (fields & LAYOUT_OPEN) dest->queue_open = src->queue_open;
    if (fields & LAYOUT_VOLUME) dest->volume = src->volume;
    if (fields & LAYOUT_NOTICE) dest->background_notice_sent = src->background_notice_sent;
}

static void playback_read(GTask *task, GParamSpec *spec, GeezerApplication *self)
{
    (void)spec;
    if (self->shutting_down || self->quit_pending) return;
    Startup *start = g_task_get_task_data(task);
    g_autoptr(GError) error = NULL;
    if (!g_task_propagate_boolean(task, &error)) show_error(NULL, error->message, self);
    if (start->layout_loaded) {
        merge_layout(&self->layout, &start->layout, ~self->layout_fields);
        if (!(self->layout_fields & LAYOUT_VOLUME)) geezer_controller_set_volume(self->controller, self->layout.volume);
        self->layout_fields = LAYOUT_ALL;
    }
    GAction *queue = g_action_map_lookup_action(G_ACTION_MAP(self), "queue");
    g_simple_action_set_state(G_SIMPLE_ACTION(queue), g_variant_new_boolean(self->layout.queue_open));
    if (self->queue_split && !self->lyrics_open) adw_overlay_split_view_set_show_sidebar(self->queue_split, self->layout.queue_open);
    update_pane_widths(self, 0);
    self->connecting = start->selected.arl != NULL;
    if (self->connecting) {
        self->pending_session = g_steal_pointer(&start->queue);
        geezer_controller_connect_selected(self->controller, &start->selected);
    } else g_clear_pointer(&self->pending_open, g_free);
    refresh_player(self);
    geezer_preferences_take_profiles(self->preferences, g_steal_pointer(&start->profiles));
}

typedef struct {
    GeezerSession *snapshot;
    GeezerSessionLayout layout;
    guint layout_fields;
    GAsyncQueue *done;
} SessionWrite;

static gpointer write_playback(gpointer data)
{
    SessionWrite *write = data;
    GError *error = NULL;
    if (write->snapshot && !geezer_session_save(write->snapshot, &error)) {
        g_message("Geezer could not save playback: %s", error->message);
        g_clear_error(&error);
    }
    /* Early Quit or a failed startup read leaves untouched fields unknown. */
    GeezerSessionLayout layout;
    if (write->layout_fields && (write->layout_fields == LAYOUT_ALL || geezer_window_load(&layout, &error))) {
        merge_layout(&layout, &write->layout, write->layout_fields);
        geezer_window_save(&layout, &error);
    }
    if (error) {
        g_message("Geezer could not save the window: %s", error->message);
        g_error_free(error);
    }
    geezer_session_free(write->snapshot);
    g_async_queue_push(write->done, GINT_TO_POINTER(TRUE));
    g_async_queue_unref(write->done);
    g_free(write);
    return NULL;
}

static void save_playback(GeezerApplication *self)
{
    if (!self->controller) return;
    GeezerSession *snapshot = !self->connecting && geezer_controller_has_session(self->controller) ?
        geezer_controller_snapshot(self->controller) : NULL;
    if (!snapshot && !self->layout_fields) return;
    SessionWrite *write = g_new(SessionWrite, 1);
    write->snapshot = snapshot;
    write->layout = self->layout;
    write->layout.volume = geezer_player_get_volume(geezer_controller_player(self->controller));
    write->layout_fields = self->layout_fields;
    self->session_saved = g_async_queue_new();
    write->done = g_async_queue_ref(self->session_saved);
    g_thread_unref(g_thread_new("geezer-session", write_playback, write));
}

static void refresh_account_window(GeezerApplication *self)
{
    GeezerController *controller = self->controller;
    favourites_changed(controller, self);
    if (!self->window) return;
    adw_window_title_set_subtitle(self->window_title, "");
    refresh_visible_library(self);
}

static void sync_lyrics(GeezerController *controller, GeezerApplication *self)
{
    gboolean enabled = geezer_controller_authenticated(controller) && geezer_controller_config(controller)->show_lyrics;
    GAction *action = g_action_map_lookup_action(G_ACTION_MAP(self), "lyrics");
    if (self->lyrics_pane && (!enabled || g_strcmp0(self->listener, geezer_controller_account_id(controller)))) {
        if (self->lyrics_open) adw_overlay_split_view_set_show_sidebar(self->queue_split, FALSE);
        clear_side_frame(self->side_frame);
        geezer_lyrics_pane_reset(self->lyrics_pane);
        gtk_stack_set_visible_child(self->side_pages, self->queue_pane);
    }
    if (g_action_get_enabled(action) == enabled) return;
    g_simple_action_set_enabled(G_SIMPLE_ACTION(action), enabled);
    const gchar *keys[] = {enabled ? "<Control>l" : NULL, NULL};
    gtk_application_set_accels_for_action(GTK_APPLICATION(self), "app.lyrics", keys);
}

static void open_path(GeezerApplication *self, const gchar *path)
{
    if (g_str_has_prefix(path, "/artist/")) navigate(self, path);
    else geezer_controller_play_path(self->controller, path, FALSE);
}

static void account_changed(GeezerController *controller, GeezerApplication *self)
{
    sync_lyrics(controller, self);
    close_credits(self);
    gboolean connected = geezer_controller_authenticated(controller);
    if (self->create_playlist_dialog) {
        AdwDialog *dialog = ADW_DIALOG(self->create_playlist_dialog);
        g_clear_weak_pointer(&self->create_playlist_dialog);
        adw_dialog_force_close(dialog);
    }
    clear_playlist_menu(self);
    set_playlist_writing(self, PLAYLIST_IDLE);
    gboolean reset = g_set_str(&self->listener, geezer_controller_account_id(controller)) || !connected;
    if (reset) {
        ++self->listener_generation;
        if (self->queue_find_bar) gtk_search_bar_set_search_mode(self->queue_find_bar, FALSE);
        self->queue_selected_serial = self->marker_serial = 0;
        self->queue_scroll_value = 0;
        self->player_metadata_valid = FALSE;
        if (self->undo_toast) adw_toast_dismiss(self->undo_toast);
        self->reveal_serial = 0;
        reset_mpris_artwork(self, TRUE);
        self->library_refresh_pending = 0;
        set_selection_mode(self, FALSE);
        self->catalogue_sort = GEEZER_CATALOGUE_SORT_PROVIDER;
        dismiss_suggestions(self);
        cancel_page_restore(self);
        g_clear_pointer(&self->pending_state, geezer_page_state_free);
        g_clear_pointer(&self->navigation_backup, geezer_navigation_free);
        geezer_navigation_reset(self->navigation, "/");
        g_clear_pointer(&self->artist_key, g_free);
        self->top_tracks_expanded = FALSE;
        if (self->window) sync_search_controls(self, "", GEEZER_SEARCH_ALL);
        update_back(self);
    }
    gboolean playlist_page = geezer_controller_listing(controller)->kind == GEEZER_ENTITY_PLAYLIST;
    if (playlist_page) self->catalogue_valid = FALSE; /* Rebind ownership-dependent menus. */
    if (reset || playlist_page) rebuild_rows(self);
    refresh_account_window(self);
    if (self->connecting) {
        self->connecting = FALSE;
        if (connected && self->pending_open) open_path(self, self->pending_open);
        if (connected && self->pending_session) geezer_controller_restore_session(controller, self->pending_session);
        g_clear_pointer(&self->pending_open, g_free);
        g_clear_pointer(&self->pending_session, geezer_session_free);
        geezer_preferences_maybe_prompt(self->preferences);
    }
}

gboolean geezer_application_connecting(GeezerApplication *self)
{ return self->connecting; }

void geezer_application_refresh_spinner(GeezerApplication *self)
{
    if (!self->window) return;
    gboolean loading = geezer_preferences_changing_account(self->preferences) || self->connecting ||
        geezer_controller_browsing(self->controller) || geezer_controller_loading(self->controller) ||
        geezer_controller_loading_continuation(self->controller);
    gtk_spinner_set_spinning(self->spinner, loading);
    gtk_widget_set_visible(GTK_WIDGET(self->spinner), loading);
}

static void refresh_player(GeezerApplication *self)
{
    if (!self->window || !self->controller) return;
    GeezerPlayer *player = geezer_controller_player(self->controller);
    GeezerQueueItem *item = geezer_controller_current(self->controller);
    GeezerPlayerState state = geezer_controller_state(self->controller);
    refresh_playback_marker(self, FALSE);
    if (self->lyrics_pane) geezer_lyrics_pane_update(self->lyrics_pane, self->lyrics_open);
    self->updating = TRUE;
    const gchar *play_icon = state == GEEZER_PLAYER_PLAYING ? "media-playback-pause-symbolic" : "media-playback-start-symbolic";
    if (g_strcmp0(gtk_button_get_icon_name(GTK_BUTTON(self->play_button)), play_icon))
        gtk_button_set_icon_name(GTK_BUTTON(self->play_button), play_icon);
    gtk_widget_set_sensitive(self->play_button, geezer_controller_can_play(self->controller));
    gtk_widget_set_sensitive(self->previous_button, geezer_controller_can_previous(self->controller));
    gtk_widget_set_sensitive(self->next_button, geezer_controller_can_next(self->controller));
    gtk_toggle_button_set_active(self->shuffle_button, geezer_controller_shuffle(self->controller));
    GeezerRepeat repeat = geezer_controller_repeat(self->controller);
    const gchar *repeat_icon = repeat == GEEZER_REPEAT_TRACK ? "media-playlist-repeat-song-symbolic" : "media-playlist-repeat-symbolic";
    if (g_strcmp0(gtk_button_get_icon_name(GTK_BUTTON(self->repeat_button)), repeat_icon))
        gtk_button_set_icon_name(GTK_BUTTON(self->repeat_button), repeat_icon);
    const gchar *repeat_tip = repeat == GEEZER_REPEAT_TRACK ? "Repeat: Track" :
        repeat == GEEZER_REPEAT_ALL ? "Repeat: Queue" : "Repeat: Off";
    if (g_strcmp0(gtk_widget_get_tooltip_text(self->repeat_button), repeat_tip)) {
        gtk_widget_set_tooltip_text(self->repeat_button, repeat_tip);
        gtk_accessible_update_property(GTK_ACCESSIBLE(self->repeat_button), GTK_ACCESSIBLE_PROPERTY_LABEL, repeat_tip, -1);
    }
    if (repeat != GEEZER_REPEAT_NONE) gtk_widget_add_css_class(self->repeat_button, "accent");
    else gtk_widget_remove_css_class(self->repeat_button, "accent");
    guint64 revision = geezer_controller_queue_revision(self->controller);
    gboolean reported = item && item->track->media_format_reported;
    if (!self->player_metadata_valid || self->player_revision != revision) {
        /* Track changes and resolved metadata advance the queue revision.
         * Progress notifications need neither new links nor favourite binding. */
        set_label(self->track_title, item ? text_or(item->track->title, "Unknown track") : "Nothing playing");
        gtk_widget_set_sensitive(gtk_widget_get_parent(GTK_WIDGET(self->track_title)), item != NULL);
        geezer_caption_set(self->track_subtitle,
            item ? item->track->artist : "Choose some music to begin", item ? item->track->artist_path : NULL,
            item ? item->track->album : NULL, item ? item->track->album_path : NULL, item != NULL, TRUE);
        if (reported) {
            static const struct { const gchar *label, *tip; } formats[] = {
                [GEEZER_QUALITY_128] = {"MP3 128", "MP3 · 128 kbit/s"},
                [GEEZER_QUALITY_320] = {"MP3 320", "MP3 · 320 kbit/s"},
                [GEEZER_QUALITY_FLAC] = {"FLAC", "FLAC · Lossless"}
            };
            GeezerQuality quality = geezer_quality_from_name(item->track->media_format);
            set_label(GTK_LABEL(self->track_quality), formats[quality].label);
            gtk_widget_set_tooltip_text(self->track_quality, formats[quality].tip);
        }
        /* Fallback recordings do not change the catalogue favourite identity. */
        const gchar *track_id = item ? text_or(item->source_track_id, item->track->id) : NULL;
        gchar *favourite_path = track_id ? g_strdup_printf("/track/%s", track_id) : NULL;
        favourite_button_bind(self, self->player_favourite, favourite_path, item ? item->track->title : NULL);
        g_free(favourite_path);
        geezer_application_bind_image(self, GTK_WIDGET(self->cover), item ? item->track->art_uri : NULL);
        self->player_revision = revision;
        self->player_metadata_valid = TRUE;
    }
    gtk_widget_set_visible(self->track_quality, reported && self->marker_state != GEEZER_PLAYER_STOPPED &&
        geezer_controller_active(self->controller));
    gint64 duration = geezer_controller_duration(self->controller);
    gint64 position = geezer_controller_position(self->controller);
    gtk_range_set_range(self->seek, 0, MAX(1., (gdouble)duration / G_USEC_PER_SEC));
    gtk_range_set_value(self->seek, (gdouble)position / G_USEC_PER_SEC);
    gtk_widget_set_sensitive(GTK_WIDGET(self->seek), duration > 0 && geezer_controller_can_seek(self->controller));
    gchar elapsed[32], remaining[32];
    time_text(elapsed, sizeof elapsed, position);
    time_text(remaining, sizeof remaining, MAX((gint64)0, duration - position));
    set_label(self->elapsed, elapsed); set_label(self->remaining, remaining);
    gtk_range_set_value(self->volume, geezer_player_get_volume(player));
    geezer_application_refresh_spinner(self);
    gtk_widget_set_sensitive(self->more_button, !geezer_controller_browsing(self->controller));
    update_page_controls(self);
    self->updating = FALSE;
}

static void controller_changed(GeezerController *controller, GeezerApplication *self)
{
    if (self->shutting_down || self->quit_pending) return;
    gboolean active = geezer_controller_active(controller);
    gboolean pending = geezer_controller_listening_pending(controller) > 0;
    if ((active || pending) && !self->holding) {
        g_application_hold(G_APPLICATION(self)); self->holding = TRUE;
    } else if (!active && !pending && self->holding) {
        self->holding = FALSE; g_application_release(G_APPLICATION(self));
    }
    if (!self->window && !active && (pending || geezer_preferences_pending(self->preferences))) {
        request_quit(self);
        return;
    }
    if (self->mpris) {
        GeezerQueueItem *item = geezer_controller_current(controller);
        update_mpris_artwork(self, item ? item->track->art_uri : NULL, item ? item->serial : 0);
        geezer_mpris_changed(self->mpris);
    }
    refresh_player(self);
    refresh_queue(self);
    refresh_queue_actions(self);
}

static void listening_warning(GeezerController *controller, const gchar *message,
                               GeezerApplication *self)
{
    (void)controller;
    if (self->shutting_down || self->quit_pending) return;
    /* This notice must not use show_error(), which also reconciles failed
     * navigation. A background history request has no ownership of that page. */
    if (self->window && self->toasts)
        adw_toast_overlay_add_toast(self->toasts, adw_toast_new(message));
    else g_message("%s", message);
}

static void controller_seeked(GeezerController *controller, gint64 position, GeezerApplication *self)
{
    (void)controller;
    if (self->mpris) geezer_mpris_seeked(self->mpris, position);
    refresh_player(self);
}

static void detach_window(GeezerApplication *self, GtkWindow *window)
{
    /* Cancel widget callbacks before dropping their models. Model-only
     * instances also use this path, without a window or widget tree. */
    clear_playlist_menu(self);
    g_clear_object(&self->playlist_commands);
    close_credits(self);
    g_clear_weak_pointer(&self->create_playlist_dialog);
    cancel_source_reveal(self);
    dismiss_suggestions(self);
    cancel_page_restore(self);
    if (self->artist_scroll) {
        suspend_browser_viewport(self);
        watch_browser_scroll(self, FALSE);
        g_signal_handlers_disconnect_by_data(gtk_scrolled_window_get_hadjustment(self->artist_scroll), self);
        self->artist_scroll = NULL;
    }
    g_queue_clear(&self->cover_items);
    release_queue_projection(self);
    if (self->lyrics_pane) {
        geezer_lyrics_pane_reset(self->lyrics_pane);
        GAction *lyrics = g_action_map_lookup_action(G_ACTION_MAP(self), "lyrics");
        g_simple_action_set_state(G_SIMPLE_ACTION(lyrics), g_variant_new_boolean(FALSE));
        self->lyrics_open = FALSE;
        self->lyrics_pane = NULL;
    }
    self->side_frame = NULL;
    self->side_pages = NULL;
    if (self->undo_toast) adw_toast_dismiss(self->undo_toast);
    g_clear_object(&self->undo_toast);
    self->selection_mode = FALSE;
    self->selection_batch = 0;
    self->selection_allowed = FALSE;
    if (window) {
        GAction *select = g_action_map_lookup_action(G_ACTION_MAP(self), "select");
        if (select) g_simple_action_set_state(G_SIMPLE_ACTION(select), g_variant_new_boolean(FALSE));
        geezer_cancel_widget_images(GTK_WIDGET(window));
        geezer_pane_handle_cancel(self->navigation_handle);
        geezer_pane_handle_cancel(self->queue_handle);
        g_signal_handlers_disconnect_by_data(self->queue_split, self);
        g_signal_handlers_disconnect_by_data(window, self);
        geezer_preferences_detach(self->preferences);
    }
    self->window = NULL;
    clear_catalogue_index(&self->find_index);
    self->find_stopped = FALSE;
    stop_find_pages(self);
    self->artist_switcher = NULL;
    self->artist_stack = NULL;
    self->similar_grid = self->featured_grid = NULL;
    self->featured_expander = NULL;
    self->bio_text = NULL;
    self->artist_pane = GEEZER_ARTIST_MUSIC;
    reset_cards(&self->pane_cards);
    self->local_find_bar = self->queue_find_bar = NULL;
    self->local_find_button = self->find_action = self->artist_tab_row = self->detail_action_row = NULL;
    self->local_find_entry = NULL;
    self->local_find_count_label = NULL;
    self->find_limit = 0;
    if (self->controller) geezer_controller_set_playlist_cards(self->controller, NULL);
    g_clear_pointer(&self->find_hidden, gtk_bitset_unref);
    g_clear_object(&self->display_rows);
    self->queue_split = NULL;
    self->pane_layout = self->browser_content = self->queue_container = self->queue_pane = NULL;
    self->navigation_handle = self->queue_handle = self->queue_toggle = NULL;
    self->updating_pane_widths = FALSE;
    self->queue_list = NULL;
    self->queue_scroll = NULL;
    self->player_metadata_valid = FALSE;
    self->catalogue_valid = FALSE;
    if (self->selection) g_signal_handlers_disconnect_by_data(self->selection, self);
    if (self->multi_selection) g_signal_handlers_disconnect_by_data(self->multi_selection, self);
    g_clear_object(&self->selection);
    g_clear_object(&self->multi_selection);
    g_clear_object(&self->queue_selection);
    g_clear_object(&self->sectioned_rows);
    g_clear_object(&self->row_sections);
    g_clear_object(&self->album_header_factory);
    g_clear_object(&self->rows);
    self->browser_list = NULL;
    self->album_columns = NULL;
    self->album_column_title = NULL;
    self->album_narrow = FALSE;
    g_clear_object(&self->album_play_size);
    g_clear_object(&self->album_tail_size);
    self->browser_grid = NULL;
    self->search = NULL;
    self->search_area = self->search_filter_bar = self->search_sections = NULL;
    self->home_sections = self->home_albums = NULL;
    self->flow_buttons = NULL;
    self->suggestions = self->suggestion_more = NULL;
    self->suggestion_status = NULL;
    self->suggestion_list = self->sidebar = NULL;
    self->search_focus = NULL;
    self->sort_dropdown = NULL;
    self->sort_scope = self->selection_count = NULL;
    self->selection_bar = self->select_toggle = self->selection_next = NULL;
    self->library_menu = self->sidebar_container = NULL;
    self->content_stack = NULL;
    self->recents_refresh = self->more_button = NULL;
    self->detail_favourite = self->player_favourite = self->detail_delete = NULL;
    self->playlist_filters = NULL;
    memset(self->search_filters, 0, sizeof self->search_filters);
    g_clear_object(&self->queue_rows);
    self->artist_tracks = self->artist_tracks_toggle = self->release_groups = self->release_retry = NULL;
    memset(self->release_flows, 0, sizeof self->release_flows);
    self->release_status = NULL;
    reset_cards(&self->releases);
}

static gboolean pending_exit_work(GeezerApplication *self)
{
    return geezer_preferences_pending(self->preferences) ||
           (self->controller && geezer_controller_listening_pending(self->controller));
}

/* Wait for GTK to destroy the window. A quick reopen or stop needs no notice. */
static gboolean enter_background(gpointer data)
{
    GeezerApplication *self = data;
    self->background_source = 0;
    if (self->window || self->quit_pending || !geezer_controller_active(self->controller)) return G_SOURCE_REMOVE;
#ifdef __GLIBC__
    malloc_trim(0);
#endif
    if ((self->layout_fields & LAYOUT_NOTICE) && !self->layout.background_notice_sent &&
        g_application_get_dbus_connection(G_APPLICATION(self))) {
        g_autoptr(GNotification) notice = g_notification_new("Geezer Is Running in the Background");
        g_notification_set_body(notice, "Preferences → Appearance → Quit on Close");
        g_notification_set_default_action(notice, "app.present");
        g_notification_add_button(notice, "Quit", "app.quit");
        self->layout.background_notice_sent = TRUE;
        self->background_notice_live = TRUE;
        g_application_send_notification(G_APPLICATION(self), "background-playback", notice);
    }
    return G_SOURCE_REMOVE;
}

static void leave_background(GeezerApplication *self)
{
    g_clear_handle_id(&self->background_source, g_source_remove);
    if (!self->background_notice_live) return;
    self->background_notice_live = FALSE;
    g_application_withdraw_notification(G_APPLICATION(self), "background-playback");
}

static gboolean window_close(GtkWindow *window, GeezerApplication *self)
{
    if (geezer_preferences_quit_on_close(self->preferences)) {
        request_quit(self);
        return TRUE; /* The normal shutdown path owns the window until teardown. */
    }
    /* Close can leave playback running; keep the page for a later Raise. */
    save_page_state(self);
    detach_window(self, window);
    if (geezer_controller_active(self->controller))
        self->background_source = g_idle_add_full(G_PRIORITY_LOW, enter_background, self, NULL);
    else if (pending_exit_work(self)) request_quit(self);
    return FALSE;
}

static void mpris_snapshot(gpointer data, GeezerMprisState *state)
{
    GeezerApplication *self = data;
    GeezerController *controller = self->controller;
    GeezerPlayer *player = geezer_controller_player(controller);
    GeezerQueueItem *item = geezer_controller_current(controller);
    GeezerPlayerState status = geezer_controller_state(controller);
    memset(state, 0, sizeof *state);
    state->status = status == GEEZER_PLAYER_PLAYING ? "Playing" : status == GEEZER_PLAYER_PAUSED ? "Paused" : "Stopped";
    GeezerRepeat repeat = geezer_controller_repeat(controller);
    state->loop = repeat == GEEZER_REPEAT_TRACK ? "Track" : repeat == GEEZER_REPEAT_ALL ? "Playlist" : "None";
    state->shuffle = geezer_controller_shuffle(controller);
    state->can_next = geezer_controller_can_next(controller);
    state->can_previous = geezer_controller_can_previous(controller);
    state->can_play = geezer_controller_can_play(controller);
    state->can_pause = geezer_controller_active(controller);
    state->can_seek = geezer_controller_can_seek(controller);
    state->position_us = geezer_controller_position(controller);
    state->length_us = geezer_controller_duration(controller);
    state->volume = geezer_player_get_volume(player);
    if (item) {
        g_snprintf(self->mpris_track_path, sizeof self->mpris_track_path,
                   GEEZER_APP_PATH "/track/s%" G_GUINT64_FORMAT "_t%" G_GUINT64_FORMAT,
                   self->listener_generation, item->serial);
        state->track_path = self->mpris_track_path;
        state->title = item->track->title;
        state->artist = item->track->artist;
        state->album = item->track->album;
        state->track_id = item->source_track_id;
        state->art_uri = self->mpris_art_uri &&
            geezer_artwork_same_image(self->mpris_art_source, item->track->art_uri)
            ? self->mpris_art_uri : item->track->art_uri;

    }
}

static void mpris_command(gpointer data, const gchar *method)
{
    GeezerApplication *self = data;
    if (self->quit_pending) return;
    if (!strcmp(method, "Raise")) { g_application_activate(G_APPLICATION(self)); return; }
    if (!strcmp(method, "Quit")) { request_quit(self); return; }
    if (!strcmp(method, "Next")) geezer_controller_next(self->controller);
    else if (!strcmp(method, "Previous")) geezer_controller_previous(self->controller);
    else if (!strcmp(method, "Play")) geezer_controller_play(self->controller);
    else if (!strcmp(method, "Pause")) geezer_controller_pause(self->controller);
    else if (!strcmp(method, "PlayPause")) geezer_controller_toggle(self->controller);
    else if (!strcmp(method, "Stop")) geezer_controller_stop(self->controller);
}
static void mpris_seek(gpointer data, gint64 position, gboolean past_end)
{
    GeezerApplication *self = data;
    if (self->quit_pending) return;
    if (past_end) geezer_controller_seek_past_end(self->controller);
    else geezer_controller_seek(self->controller, position);
}
static gboolean open_link(GeezerApplication *self, const gchar *uri, gboolean allow_artist)
{
    if (!self->connecting && !allow_artist) return geezer_controller_open_uri(self->controller, uri);
    g_autofree gchar *path = geezer_controller_parse_open_uri(self->controller, uri, allow_artist);
    if (!path) return FALSE;
    g_clear_pointer(&self->pending_open, g_free);
    /* Verification can precede account_changed(). Playback can win over
     * restore immediately, but navigation must wait for the history reset. */
    if (self->connecting && (!geezer_controller_authenticated(self->controller) || g_str_has_prefix(path, "/artist/")))
        self->pending_open = g_steal_pointer(&path);
    else open_path(self, path);
    return TRUE;
}
static gboolean mpris_open(gpointer data, const gchar *uri, GError **error)
{
    if (open_link(GEEZER_APPLICATION(data), uri, FALSE)) return TRUE;
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Expected a Deezer track, album or playlist link.");
    return FALSE;
}
static void mpris_volume(gpointer data, gdouble volume)
{
    GeezerApplication *self = data;
    self->layout_fields |= LAYOUT_VOLUME;
    geezer_controller_set_volume(self->controller, volume);
}
static void mpris_loop(gpointer data, const gchar *loop)
{ geezer_controller_set_repeat(GEEZER_APPLICATION(data)->controller, !strcmp(loop, "Track") ? GEEZER_REPEAT_TRACK :
                               !strcmp(loop, "Playlist") ? GEEZER_REPEAT_ALL : GEEZER_REPEAT_NONE); }
static void mpris_shuffle(gpointer data, gboolean shuffle)
{ geezer_controller_set_shuffle(GEEZER_APPLICATION(data)->controller, shuffle); }

static void action_transport(GSimpleAction *action, GVariant *parameter, gpointer data)
{
    (void)parameter;
    GeezerApplication *self = data;
    const gchar *name = g_action_get_name(G_ACTION(action));
    if (!strcmp(name, "play-pause")) geezer_controller_toggle(self->controller);
    else if (!strcmp(name, "next")) geezer_controller_next(self->controller);
    else if (!strcmp(name, "previous")) geezer_controller_previous(self->controller);
    else if (!strcmp(name, "stop")) geezer_controller_stop(self->controller);
}

static gboolean quit_poll(gpointer data)
{
    GeezerApplication *self = data;
    if (pending_exit_work(self) && g_get_monotonic_time() < self->quit_deadline) return G_SOURCE_CONTINUE;
    if (geezer_preferences_pending(self->preferences)) g_message("Geezer preferences save did not finish before exit.");
    self->quit_source = 0;
    if (self->controller) geezer_controller_shutdown(self->controller);
    if (self->quit_hold) {
        self->quit_hold = FALSE;
        g_application_release(G_APPLICATION(self));
    }
    g_application_quit(G_APPLICATION(self));
    return G_SOURCE_REMOVE;
}

static void request_quit(GeezerApplication *self)
{
    if (self->quit_pending || self->shutting_down) return;
    self->quit_pending = TRUE;
    leave_background(self);
    geezer_preferences_prepare_quit(self->preferences);
    clear_playlist_menu(self);
    reset_mpris_artwork(self, TRUE);
    self->quit_hold = TRUE;
    g_application_hold(G_APPLICATION(self));
    self->quit_deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    save_playback(self);
    if (self->controller) geezer_controller_prepare_shutdown(self->controller);
    if (self->mpris) geezer_mpris_changed(self->mpris);
    if (self->window) gtk_widget_set_visible(GTK_WIDGET(self->window), FALSE);
    /* Let the main context deliver pending completions without a nested loop. */
    if (pending_exit_work(self))
        self->quit_source = g_timeout_add(50, quit_poll, self);
    else quit_poll(self);
}

static void action_quit(GSimpleAction *action, GVariant *parameter, gpointer data)
{ (void)action; (void)parameter; request_quit(GEEZER_APPLICATION(data)); }
static void action_present(GSimpleAction *action, GVariant *parameter, gpointer data)
{ (void)action; (void)parameter; g_application_activate(G_APPLICATION(data)); }

static void action_back(GSimpleAction *action, GVariant *parameter, gpointer data)
{
    (void)parameter;
    GeezerApplication *self = data;
    gboolean forward = !strcmp(g_action_get_name(G_ACTION(action)), "forward");
    if (!(forward ? geezer_navigation_can_forward(self->navigation) :
                    geezer_navigation_can_back(self->navigation))) return;
    save_page_state(self);
    if (!self->navigation_backup) self->navigation_backup = geezer_navigation_copy(self->navigation);
    const GeezerPageState *state = forward ?
        geezer_navigation_forward(self->navigation) : geezer_navigation_back(self->navigation);
    if (state) load_navigation_state(self, state, 0);
    update_back(self);
}

static void queue_visibility_changed(AdwOverlaySplitView *split, GParamSpec *spec, GeezerApplication *self)
{
    (void)spec;
    gboolean open = adw_overlay_split_view_get_show_sidebar(split);
    self->lyrics_open = open && gtk_stack_get_visible_child(self->side_pages) == self->lyrics_pane;
    if (open != self->layout.queue_open) self->layout_fields |= LAYOUT_OPEN; /* Overlay dismissal. */
    self->layout.queue_open = open && !self->lyrics_open; /* Never restore an external lookup. */
    GActionMap *map = G_ACTION_MAP(self);
    g_simple_action_set_state(G_SIMPLE_ACTION(g_action_map_lookup_action(map, "queue")), g_variant_new_boolean(self->layout.queue_open));
    g_simple_action_set_state(G_SIMPLE_ACTION(g_action_map_lookup_action(map, "lyrics")), g_variant_new_boolean(self->lyrics_open));
    if (self->layout.queue_open) refresh_queue(self);
    else {
        release_queue_projection(self);
        if (!open) {
            clear_side_frame(self->side_frame);
            gtk_search_bar_set_search_mode(self->queue_find_bar, FALSE);
        }
    }
    if (self->lyrics_pane) geezer_lyrics_pane_update(self->lyrics_pane, self->lyrics_open);
    update_pane_widths(self, 0);
}

static void pane_change_state(GSimpleAction *action, GVariant *state, gpointer data)
{
    if (!g_action_get_enabled(G_ACTION(action))) return;
    GeezerApplication *self = data;
    cancel_source_reveal(self);
    if (!self->window) g_application_activate(G_APPLICATION(self));
    if (!self->queue_split) return;
    gboolean lyrics = !strcmp(g_action_get_name(G_ACTION(action)), "lyrics");
    gboolean show = g_variant_get_boolean(state);
    if (!show && lyrics != self->lyrics_open) return;
    self->layout_fields |= LAYOUT_OPEN;
    if (show) {
        if (lyrics != self->lyrics_open && adw_overlay_split_view_get_show_sidebar(self->queue_split) &&
            gtk_widget_has_css_class(GTK_WIDGET(self->window), "normal-contrast")) {
            /* Capture before changing the stack: by the next frame the outgoing
             * Queue rows are gone. Only the rendered image survives the switch. */
            g_autoptr(GdkPaintable) live = gtk_widget_paintable_new(GTK_WIDGET(self->side_pages));
            g_autoptr(GdkPaintable) frame = gdk_paintable_get_current_image(live);
            gtk_picture_set_paintable(self->side_frame, frame);
        }
        if (lyrics && !self->lyrics_pane) {
            self->lyrics_pane = geezer_lyrics_pane_new(self->controller);
            gtk_stack_add_child(self->side_pages, self->lyrics_pane);
        }
        gtk_stack_set_visible_child(self->side_pages, lyrics ? self->lyrics_pane : self->queue_pane);
    }
    if (show == adw_overlay_split_view_get_show_sidebar(self->queue_split))
        queue_visibility_changed(self->queue_split, NULL, self);
    else adw_overlay_split_view_set_show_sidebar(self->queue_split, show);
}

static void action_search(GSimpleAction *action, GVariant *parameter, gpointer data)
{
    (void)action; (void)parameter;
    GeezerApplication *self = data;
    if (!self->window) g_application_activate(G_APPLICATION(self));
    gtk_widget_grab_focus(GTK_WIDGET(self->search));
}

static void action_preferences(GSimpleAction *action, GVariant *parameter G_GNUC_UNUSED, gpointer data)
{
    GeezerApplication *self = data;
    if (!self->shutting_down && !self->quit_pending)
        geezer_preferences_present(self->preferences, !strcmp(g_action_get_name(G_ACTION(action)), "account"));
}

static void link_response(AdwAlertDialog *dialog, const gchar *response, GeezerApplication *self)
{
    if (!strcmp(response, "open")) {
        GtkEditable *entry = g_object_get_data(G_OBJECT(dialog), "entry");
        open_link(self, gtk_editable_get_text(entry), TRUE);
    }
}

static void action_open_link(GSimpleAction *action, GVariant *parameter, gpointer data)
{
    (void)action; (void)parameter;
    GeezerApplication *self = data;
    AdwDialog *dialog = adw_alert_dialog_new("Open Deezer Link", "Play a track, album or playlist, or open an artist page.");
    GtkWidget *entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(entry), "https://www.deezer.com/album/…");
    adw_alert_dialog_set_extra_child(ADW_ALERT_DIALOG(dialog), entry);
    g_object_set_data(G_OBJECT(dialog), "entry", entry);
    adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Cancel", "open", "Open", NULL);
    adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "open", ADW_RESPONSE_SUGGESTED);
    adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "open");
    adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
    g_signal_connect_object(dialog, "response", G_CALLBACK(link_response), self, 0);
    adw_dialog_present(dialog, GTK_WIDGET(self->window));
}

static void action_about(GSimpleAction *action, GVariant *parameter, gpointer data)
{
    (void)action; (void)parameter;
    GeezerApplication *self = data;
    adw_show_about_dialog(GTK_WIDGET(self->window),
                          "application-name", "Geezer",
                          "application-icon", GEEZER_APP_ID,
                          "version", GEEZER_VERSION,
                          "comments", "A native music browser and player for GNOME.",
                          "copyright", "© 2026 Geezer contributors",
                          "license-type", GTK_LICENSE_GPL_3_0_ONLY,
                          "developer-name", "Geezer contributors", NULL);
}

static void action_shortcuts(GSimpleAction *action, GVariant *parameter, gpointer data)
{
    (void)action; (void)parameter;
    GeezerApplication *self = data;
    if (!self->window) g_application_activate(G_APPLICATION(self));
    AdwDialog *dialog = adw_dialog_new();
    adw_dialog_set_title(dialog, "Keyboard Shortcuts");
    adw_dialog_set_content_width(dialog, 520);
    adw_dialog_set_content_height(dialog, 540);
    GtkWidget *toolbar = adw_toolbar_view_new();
    adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), adw_header_bar_new());
    GtkWidget *scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
    gtk_widget_set_margin_top(box, 20); gtk_widget_set_margin_bottom(box, 20);
    gtk_widget_set_margin_start(box, 24); gtk_widget_set_margin_end(box, 24);
    const gchar *labels[] = {"Search Deezer", "Back / Forward", "Show or hide Queue",
        g_action_group_get_action_enabled(G_ACTION_GROUP(self), "lyrics") ? "Show or hide Lyrics" : NULL,
        "Select all loaded items¹", "Clear selection¹", "Exit selection",
        "Move selected upcoming track²", "Remove selected queue track²", "Open item menu",
        "Undo queue edit³", "Main menu", "Preferences", "Keyboard shortcuts", "Quit"};
    const gchar *keys[] = {"Ctrl+F", "Alt+← / Alt+→", "Ctrl+J", "Ctrl+L",
        "Ctrl+A", "Ctrl+Shift+A", "Esc", "Alt+↑ / Alt+↓", "Delete", "Menu / Shift+F10",
        "Ctrl+Z", "F10", "Ctrl+,", "Ctrl+?", "Ctrl+Q"};
    for (guint i = 0; i < G_N_ELEMENTS(labels); ++i) {
        if (!labels[i]) continue;
        GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 16);
        GtkWidget *label = label_new(labels[i], NULL);
        gtk_label_set_wrap(GTK_LABEL(label), TRUE);
        gtk_widget_set_hexpand(label, TRUE);
        gtk_box_append(GTK_BOX(row), label);
        gtk_box_append(GTK_BOX(row), label_new(keys[i], "dim-label"));
        gtk_box_append(GTK_BOX(box), row);
    }
    GtkWidget *hint = gtk_label_new("¹ With focus in a catalogue list or grid. Enter keeps a focused control's usual action.\n"
        "² With focus in Queue. The current track cannot be reordered.\n"
        "³ Outside text fields; affects the last queue edit while the current track is unchanged.\n"
        "Escape dismisses the focused search or dialog before selection. Space and Enter retain native control behavior.");
    gtk_label_set_xalign(GTK_LABEL(hint), 0);
    gtk_label_set_wrap(GTK_LABEL(hint), TRUE);
    gtk_widget_add_css_class(hint, "dim-label");
    gtk_box_append(GTK_BOX(box), hint);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), box);
    adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), scroll);
    adw_dialog_set_child(dialog, toolbar);
    adw_dialog_present(dialog, GTK_WIDGET(self->window));
}

static gboolean selection_exit_key(GtkEventControllerKey *controller, guint key, guint code,
                                    GdkModifierType state, GeezerApplication *self)
{
    (void)controller; (void)code;
    if (key != GDK_KEY_Escape || !self->window ||
        (state & (GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SUPER_MASK | GDK_META_MASK | GDK_SHIFT_MASK)))
        return FALSE;
    /* This is a bubbling fallback. Native dialogs, popovers, input methods
     * and the search interaction own their Escape before browsing selection.
     * A visible AdwDialog need not occur in the main window's focus ancestry. */
    if (adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(self->window))) return FALSE;
    GtkWidget *focus = gtk_root_get_focus(GTK_ROOT(self->window));
    if (focus && (focus == self->navigation_handle || focus == self->queue_handle) &&
        geezer_pane_handle_is_resizing(focus))
        return FALSE;
    if (focus && self->search_area &&
        (focus == self->search_area || gtk_widget_is_ancestor(focus, self->search_area))) return FALSE;
    for (GtkWidget *widget = focus; widget; widget = gtk_widget_get_parent(widget))
        if (ADW_IS_DIALOG(widget) || GTK_IS_POPOVER(widget) ||
            GTK_IS_EDITABLE(widget) || GTK_IS_TEXT_VIEW(widget)) return FALSE;
    if (focus && gtk_widget_is_ancestor(focus, self->queue_pane) && gtk_search_bar_get_search_mode(self->queue_find_bar)) {
        gtk_search_bar_set_search_mode(self->queue_find_bar, FALSE);
        return TRUE;
    }
    if (self->local_find_bar && gtk_search_bar_get_search_mode(self->local_find_bar)) {
        local_find_stop(self->local_find_entry, self);
        return TRUE;
    }
    if (!self->selection_mode) return FALSE;
    exit_selection(self);
    return TRUE;
}

static gboolean window_key(GtkEventControllerKey *controller, guint key, guint code,
                            GdkModifierType state, GeezerApplication *self)
{
    (void)controller; (void)code;
    if (!(state & GDK_CONTROL_MASK) || (state & (GDK_SHIFT_MASK | GDK_ALT_MASK)) ||
        (key != GDK_KEY_z && key != GDK_KEY_Z) || !self->window) return FALSE;
    for (GtkWidget *focus = gtk_root_get_focus(GTK_ROOT(self->window)); focus;
         focus = gtk_widget_get_parent(focus))
        if (GTK_IS_EDITABLE(focus)) return FALSE;
    if (!g_action_group_get_action_enabled(G_ACTION_GROUP(self), "undo")) return FALSE;
    g_action_group_activate_action(G_ACTION_GROUP(self), "undo", NULL);
    return TRUE;
}

static void sync_caption_contrast(AdwStyleManager *style, GParamSpec *spec G_GNUC_UNUSED, GtkWidget *window)
{
    if (adw_style_manager_get_high_contrast(style)) gtk_widget_remove_css_class(window, "normal-contrast");
    else gtk_widget_add_css_class(window, "normal-contrast");
}

static void create_window(GeezerApplication *self)
{
    leave_background(self);
    GtkBuilder *builder = gtk_builder_new_from_resource(GEEZER_APP_PATH "/window.ui");
    self->window = GTK_WINDOW(gtk_builder_get_object(builder, "window"));
    gtk_window_set_application(self->window, GTK_APPLICATION(self));
    AdwStyleManager *style = adw_style_manager_get_for_display(gtk_widget_get_display(GTK_WIDGET(self->window)));
    sync_caption_contrast(style, NULL, GTK_WIDGET(self->window));
    g_signal_connect_object(style, "notify::high-contrast", G_CALLBACK(sync_caption_contrast), self->window, 0);
    gtk_window_set_icon_name(self->window, GEEZER_APP_ID);
    self->toasts = ADW_TOAST_OVERLAY(gtk_builder_get_object(builder, "toasts"));
    self->window_title = ADW_WINDOW_TITLE(gtk_builder_get_object(builder, "window_title"));
    self->queue_split = ADW_OVERLAY_SPLIT_VIEW(gtk_builder_get_object(builder, "queue_split"));
    self->queue_container = GTK_WIDGET(gtk_builder_get_object(builder, "queue_container"));
    self->queue_pane = GTK_WIDGET(gtk_builder_get_object(builder, "queue_pane"));
    self->side_pages = GTK_STACK(gtk_builder_get_object(builder, "side_pages"));
    self->side_frame = GTK_PICTURE(backdrop_picture());
    gtk_overlay_add_overlay(GTK_OVERLAY(self->queue_container), GTK_WIDGET(self->side_frame));
    setup_picture_fade(self->side_frame, TRUE);
    g_signal_connect_object(self->side_frame, "notify::paintable", G_CALLBACK(sync_side_opacity), self->side_pages, 0);
    g_signal_connect_object(self->side_frame, "notify::opacity", G_CALLBACK(sync_side_opacity), self->side_pages, 0);

    AdwBreakpointBin *content_bin = ADW_BREAKPOINT_BIN(gtk_builder_get_object(builder, "content_breakpoints"));
    g_object_ref(self->queue_split);
    adw_breakpoint_bin_set_child(content_bin, NULL);
    self->pane_layout = geezer_pane_layout_new(GTK_WIDGET(self->queue_split));
    gtk_widget_set_name(self->pane_layout, "pane-layout");
    adw_breakpoint_bin_set_child(content_bin, self->pane_layout);
    g_object_unref(self->queue_split);
    g_signal_connect_object(self->pane_layout, "allocate", G_CALLBACK(pane_layout_allocated), self, 0);
    adw_overlay_split_view_set_show_sidebar(self->queue_split, self->layout.queue_open);
    g_signal_connect(self->queue_split, "notify::show-sidebar", G_CALLBACK(queue_visibility_changed), self);
    g_signal_connect_object(self->queue_split, "notify::collapsed", G_CALLBACK(pane_visibility_changed), self, 0);
    /* Keep all adaptive sizing inside the content-only breakpoint bin. The
     * outer toolbar and window controls retain their measured minimum. */
    AdwBreakpoint *compact = adw_breakpoint_new(adw_breakpoint_condition_parse("max-width: 820sp"));
    build_browser(self, GTK_BOX(gtk_builder_get_object(builder, "body")), compact);
    GValue value = G_VALUE_INIT;
    g_value_init(&value, G_TYPE_BOOLEAN);
    g_value_set_boolean(&value, TRUE);
    adw_breakpoint_add_setter(compact, G_OBJECT(self->queue_split), "collapsed", &value);
    adw_breakpoint_add_setter(compact, G_OBJECT(self->library_menu), "visible", &value);
    g_value_set_boolean(&value, FALSE);
    adw_breakpoint_add_setter(compact, G_OBJECT(self->sidebar_container), "visible", &value);
    g_value_unset(&value);
    adw_breakpoint_bin_add_breakpoint(ADW_BREAKPOINT_BIN(gtk_builder_get_object(builder, "content_breakpoints")), compact);
    build_queue(self, GTK_BOX(self->queue_pane));
    self->queue_handle = pane_handle_new(self, self->queue_container, TRUE);
    build_player_bar(self, GTK_BOX(gtk_builder_get_object(builder, "player_bar")));
    add_player_backdrop(GTK_OVERLAY(gtk_builder_get_object(builder, "window_overlay")), self->cover);
    g_signal_connect(self->window, "close-request", G_CALLBACK(window_close), self);
    GtkEventController *keys = gtk_event_controller_key_new();
    gtk_event_controller_set_name(keys, "selection-shortcuts");
    gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_BUBBLE);
    g_signal_connect(keys, "key-pressed", G_CALLBACK(selection_exit_key), self);
    gtk_widget_add_controller(GTK_WIDGET(self->window), keys);
    keys = gtk_event_controller_key_new();
    gtk_event_controller_set_name(keys, "window-shortcuts");
    gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_BUBBLE);
    g_signal_connect(keys, "key-pressed", G_CALLBACK(window_key), self);
    gtk_widget_add_controller(GTK_WIDGET(self->window), keys);
    g_object_unref(builder);
    self->queue_revision = G_MAXUINT64;
    const GeezerPageState *saved = geezer_navigation_current(self->navigation);
    if (!self->pending_state && saved && !g_strcmp0(saved->path, geezer_controller_path(self->controller)))
        self->pending_state = geezer_page_state_copy(saved);
    if (self->pending_state)
        sync_search_controls(self, text_or(self->pending_state->search_text, ""),
            MIN(self->pending_state->search_filter, GEEZER_SEARCH_COUNT - 1));
    rebuild_rows(self); refresh_player(self); refresh_queue(self); refresh_queue_actions(self);
    refresh_account_window(self);
    gtk_window_present(self->window);
    if (self->startup_error) {
        show_error(NULL, self->startup_error, self);
        g_clear_pointer(&self->startup_error, g_free);
    }
}

static void application_startup(GApplication *application)
{
    G_APPLICATION_CLASS(geezer_application_parent_class)->startup(application);
    GeezerApplication *self = GEEZER_APPLICATION(application);
    GeezerConfig config;
    geezer_config_init(&config);
    GError *error = NULL;
    if (!geezer_config_load(&config, &error)) {
        self->startup_error = g_strdup(error->message);
        g_clear_error(&error);
    }
    self->controller = geezer_controller_new(&config, self->silent, &error);
    geezer_config_clear(&config);
    if (!self->controller) {
        g_printerr("geezer: %s\n", error->message);
        g_clear_error(&error);
        self->failed = TRUE;
        g_application_quit(application);
        return;
    }
    self->preferences = geezer_preferences_new(self, self->controller);
    self->artwork = geezer_artwork_new();
    /* Dispose of stale exports even if this run never displays new artwork. */
    geezer_artwork_clear_export(self->artwork);
    g_signal_connect(self->controller, "changed", G_CALLBACK(controller_changed), self);
    g_signal_connect(self->controller, "listing-changed", G_CALLBACK(listing_changed), self);
    g_signal_connect(self->controller, "home-discovery-changed", G_CALLBACK(home_discovery_changed), self);
    g_signal_connect(self->controller, "home-albums-changed", G_CALLBACK(home_albums_changed), self);
    g_signal_connect(self->controller, "track-credits", G_CALLBACK(track_credits), self);
    g_signal_connect(self->controller, "releases-changed", G_CALLBACK(releases_changed), self);
    g_signal_connect(self->controller, "artist-pane-changed", G_CALLBACK(artist_pane_result), self);
    g_signal_connect(self->controller, "suggestions-changed", G_CALLBACK(suggestions_changed), self);
    g_signal_connect(self->controller, "account-changed", G_CALLBACK(account_changed), self);
    g_signal_connect(self->controller, "config-changed", G_CALLBACK(sync_lyrics), self);
    g_signal_connect(self->controller, "error", G_CALLBACK(show_error), self);
    g_signal_connect(self->controller, "listening-warning", G_CALLBACK(listening_warning), self);
    g_signal_connect(self->controller, "seeked", G_CALLBACK(controller_seeked), self);
    g_signal_connect(self->controller, "queue-edited", G_CALLBACK(queue_edited), self);
    g_signal_connect(self->controller, "queue-batch-finished", G_CALLBACK(selection_batch_finished), self);
    g_signal_connect(self->controller, "playlists-changed", G_CALLBACK(playlists_changed), self);
    g_signal_connect(self->controller, "playlists-error", G_CALLBACK(playlists_error), self);
    g_signal_connect(self->controller, "playlist-track-edited", G_CALLBACK(playlist_edited), self);
    g_signal_connect(self->controller, "playlist-error", G_CALLBACK(playlist_error), self);
    g_signal_connect(self->controller, "playlist-managed", G_CALLBACK(playlist_managed), self);
    g_signal_connect(self->controller, "favourites-changed", G_CALLBACK(favourites_changed), self);
    g_signal_connect(self->controller, "favourites-refreshed", G_CALLBACK(favourites_refreshed), self);
    const GActionEntry actions[] = {
        {.name="play-pause", .activate=action_transport}, {.name="next", .activate=action_transport},
        {.name="previous", .activate=action_transport}, {.name="stop", .activate=action_transport},
        {.name="quit", .activate=action_quit}, {.name="present", .activate=action_present},
        {.name="back", .activate=action_back}, {.name="forward", .activate=action_back},
        {.name="queue", .state="false", .change_state=pane_change_state},
        {.name="lyrics", .state="false", .change_state=pane_change_state},
        {.name="search", .activate=action_search}, {.name="account", .activate=action_preferences},
        {.name="open-link", .activate=action_open_link},
        {.name="about", .activate=action_about}, {.name="preferences", .activate=action_preferences},
        {.name="shortcuts", .activate=action_shortcuts},
        {.name="favourite", .parameter_type="(sb)", .activate=action_favourite},
        {.name="playlist-remove", .parameter_type="(ss)", .activate=action_playlist_remove},
        {.name="playlist-create", .activate=action_playlist_create},
        {.name="playlist-manage", .parameter_type="(tsi)", .activate=action_playlist_manage},
        {.name="refresh-library", .activate=action_refresh_library},
        {.name="refresh-recents", .activate=action_refresh_recents},
        {.name="select", .activate=action_select, .state="false", .change_state=selection_change_state},
        {.name="select-item", .parameter_type="(tssu)", .activate=action_select_item},
        {.name="select-all", .activate=action_select_items},
        {.name="select-none", .activate=action_select_items},
        {.name="selection-next", .activate=action_selection_queue},
        {.name="selection-append", .activate=action_selection_queue},
        {.name="queue-up", .parameter_type="t", .activate=action_queue_edit},
        {.name="queue-down", .parameter_type="t", .activate=action_queue_edit},
        {.name="queue-next-item", .parameter_type="t", .activate=action_queue_edit},
        {.name="queue-end", .parameter_type="t", .activate=action_queue_edit},
        {.name="queue-remove", .parameter_type="t", .activate=action_queue_edit},
        {.name="queue-move", .parameter_type="(tt)", .activate=action_queue_edit},
        {.name="queue-save", .activate=action_queue_edit},
        {.name="queue-clear", .activate=action_queue_edit},
        {.name="undo", .activate=action_queue_edit},
        {.name="browse", .parameter_type="s", .activate=action_catalogue},
        {.name="copy-link", .parameter_type="s", .activate=action_catalogue},
        {.name="track-credits", .parameter_type="s", .activate=action_catalogue},
        {.name="play-path", .parameter_type="s", .activate=action_catalogue},
        {.name="append-path", .parameter_type="s", .activate=action_catalogue},
        {.name="next-path", .parameter_type="s", .activate=action_catalogue},
        {.name="play-listed", .parameter_type="(tssu)", .activate=action_play_listed}
    };
    g_action_map_add_action_entries(G_ACTION_MAP(self), actions, G_N_ELEMENTS(actions), self);
    favourites_changed(self->controller, self);
    const gchar *quit[] = {"<Control>q", NULL}, *search[] = {"<Control>f", NULL};
    const gchar *queue[] = {"<Control>j", NULL};
    const gchar *back[] = {"<Alt>Left", NULL};
    const gchar *forward[] = {"<Alt>Right", NULL};
    const gchar *shortcuts[] = {"<Control>question", NULL}, *preferences[] = {"<Control>comma", NULL};
    gtk_application_set_accels_for_action(GTK_APPLICATION(self), "app.preferences", preferences);
    gtk_application_set_accels_for_action(GTK_APPLICATION(self), "app.quit", quit);
    gtk_application_set_accels_for_action(GTK_APPLICATION(self), "app.search", search);
    gtk_application_set_accels_for_action(GTK_APPLICATION(self), "app.queue", queue);
    sync_lyrics(self->controller, self);
    gtk_application_set_accels_for_action(GTK_APPLICATION(self), "app.back", back);
    gtk_application_set_accels_for_action(GTK_APPLICATION(self), "app.forward", forward);
    gtk_application_set_accels_for_action(GTK_APPLICATION(self), "app.shortcuts", shortcuts);
    GDBusConnection *connection = g_application_get_dbus_connection(application);
    if (connection) {
        const GeezerMprisOps ops = {mpris_snapshot, mpris_command, mpris_seek, mpris_open,
                                    mpris_volume, mpris_loop, mpris_shuffle};
        self->mpris = geezer_mpris_new(connection, &ops, self, TRUE, &error);
        if (!self->mpris) {
            if (!self->startup_error) self->startup_error = g_strdup(error->message);
            g_clear_error(&error);
        }
    }
    Startup *start = g_new0(Startup, 1);
    g_strlcpy(start->selected.active_id, geezer_controller_config(self->controller)->active_id, sizeof start->selected.active_id);
    self->connecting = *start->selected.active_id != '\0';
    GTask *read = g_task_new(NULL, NULL, NULL, NULL);
    g_task_set_task_data(read, start, startup_free);
    g_signal_connect_object(read, "notify::completed", G_CALLBACK(playback_read), self, 0);
    g_task_run_in_thread(read, read_playback);
    g_object_unref(read);
}

static void application_activate(GApplication *application)
{
    GeezerApplication *self = GEEZER_APPLICATION(application);
    if (self->quit_pending || self->shutting_down) return;
    if (self->failed) return;
    if (!self->window) {
        create_window(self);
        geezer_preferences_maybe_prompt(self->preferences);
    } else gtk_window_present(self->window);
}

static void application_open(GApplication *application, GFile **files, gint count, const gchar *hint)
{
    (void)hint;
    GeezerApplication *self = GEEZER_APPLICATION(application);
    application_activate(application);
    if (self->failed || self->quit_pending || !count) return;
    gchar *uri = g_file_get_uri(files[0]);
    if (open_link(self, uri, TRUE) && count > 1)
        show_error(NULL, "Geezer opens one Deezer link at a time.", self);
    g_free(uri);
}

static void end_session(GeezerApplication *self)
{
    if (self->shutting_down) return;
    self->shutting_down = TRUE;
    leave_background(self);
    if (!self->quit_pending) { /* Last window closed while idle. */
        self->quit_deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
        save_playback(self);
    }
    g_clear_pointer(&self->pending_open, g_free);
    g_clear_pointer(&self->listener, g_free);
    g_clear_pointer(&self->pending_session, geezer_session_free);
    g_clear_handle_id(&self->quit_source, g_source_remove);
    if (self->quit_hold) { self->quit_hold = FALSE; g_application_release(G_APPLICATION(self)); }
    reset_mpris_artwork(self, TRUE);
    g_clear_pointer(&self->mpris, geezer_mpris_free);
    if (self->controller) g_signal_handlers_disconnect_by_data(self->controller, self);

    /* GTK owns the toplevel until destroy. Detach while the widgets and
     * controller are valid; the window and its dialogs can own app refs. */
    GtkWindow *window = self->window;
    detach_window(self, window);
    g_clear_object(&self->preferences);
    if (window) gtk_window_destroy(window);

    if (self->controller) geezer_controller_shutdown(self->controller);
    /* No window or running audio remains. A stalled state filesystem must not
     * keep the process alive past the same grace period as listening reports. */
    if (self->session_saved) {
        gint64 remaining = MAX((gint64)0, self->quit_deadline - g_get_monotonic_time());
        if (!g_async_queue_timeout_pop(self->session_saved, remaining))
            g_message("Geezer playback save did not finish before exit.");
        g_clear_pointer(&self->session_saved, g_async_queue_unref);
    }
    if (self->holding) { self->holding = FALSE; g_application_release(G_APPLICATION(self)); }
}

static void application_shutdown(GApplication *application)
{
    end_session(GEEZER_APPLICATION(application));
    G_APPLICATION_CLASS(geezer_application_parent_class)->shutdown(application);
}

static void application_dispose(GObject *object)
{
    GeezerApplication *self = GEEZER_APPLICATION(object);
    end_session(self); /* A never-started application does not receive shutdown. */
    g_clear_object(&self->controller);
    g_clear_object(&self->artwork);
    G_OBJECT_CLASS(geezer_application_parent_class)->dispose(object);
}

static void application_finalize(GObject *object)
{
    GeezerApplication *self = GEEZER_APPLICATION(object);
    geezer_navigation_free(self->navigation);
    geezer_navigation_free(self->navigation_backup);
    geezer_page_state_free(self->pending_state);
    geezer_page_state_free(self->scroll_state);
    g_free(self->startup_error);
    g_free(self->browser_path);
    g_free(self->artist_key);
#ifdef GEEZER_TESTING
    g_free(self->test_favourite_path);
    g_free(self->test_favourites_error);
#endif
    G_OBJECT_CLASS(geezer_application_parent_class)->finalize(object);
}

static void geezer_application_class_init(GeezerApplicationClass *klass)
{
    playback_marker_signal = g_signal_new("playback-marker-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
                                          0, NULL, NULL, NULL, G_TYPE_NONE, 0);
    GApplicationClass *application = G_APPLICATION_CLASS(klass);
    application->startup = application_startup;
    application->activate = application_activate;
    application->open = application_open;
    application->shutdown = application_shutdown;
    GObjectClass *object = G_OBJECT_CLASS(klass);
    object->dispose = application_dispose;
    object->finalize = application_finalize;
}

static void geezer_application_init(GeezerApplication *self)
{ self->navigation = geezer_navigation_new("/"); }

GeezerApplication *geezer_application_new(gboolean silent)
{
    GeezerApplication *self = g_object_new(GEEZER_TYPE_APPLICATION,
                                           "application-id", GEEZER_APP_ID,
                                           "flags", G_APPLICATION_HANDLES_OPEN, NULL);
    self->silent = silent;
    return self;
}

gboolean geezer_application_failed(GeezerApplication *self) { return self->failed; }

#ifdef GEEZER_TESTING
void geezer_application_test_set_artwork(GeezerApplication *self, GeezerArtwork *artwork)
{
    g_return_if_fail(!self->controller && !self->window && !self->artwork);
    self->artwork = g_object_ref(artwork);
}

void geezer_application_test_mpris_artwork(GeezerApplication *self,
                                          GeezerArtwork *artwork, const gchar *source_uri, guint64 serial)
{
    g_return_if_fail(!self->controller && !self->window);
    g_return_if_fail(!self->artwork || self->artwork == artwork);
    if (!self->artwork) geezer_application_test_set_artwork(self, artwork);
    update_mpris_artwork(self, source_uri, serial);
}

const gchar *geezer_application_test_mpris_artwork_state(GeezerApplication *self,
                                                        gboolean *pending)
{
    if (pending) *pending = self->mpris_art_cancel != NULL;
    return self->mpris_art_uri;
}

guint64 geezer_application_test_selection_batch(GeezerApplication *self)
{ return self->selection_batch; }

void geezer_application_test_selection_batch_finished(GeezerApplication *self,
                                                       guint64 id, gboolean success)
{ selection_batch_finished(self->controller, id, success, self); }

void geezer_application_test_profile(GeezerApplication *self, const gchar *name, const gchar *art_uri)
{
    geezer_preferences_test_profile(self->preferences, name, art_uri);
}

GeezerController *geezer_application_test_controller(GeezerApplication *self)
{ return self->controller; }

GSource *geezer_application_test_find_source(GeezerApplication *self)
{ return self->find_source ? g_main_context_find_source_by_id(NULL, self->find_source) : NULL; }

void geezer_application_test_set_action_sink(GeezerApplication *self,
    GeezerTestActionSink sink, gpointer data)
{
    self->test_action_sink = sink;
    self->test_action_data = data;
}

void geezer_application_test_display_listing(GeezerApplication *self,
    const GeezerListing *listing, const gchar *path)
{
    if (!self->test_listing || !listing || !path) self->catalogue_valid = FALSE;
    self->test_listing = listing && path ? listing : NULL;
    ++self->test_listing_generation;
    if (listing && path) render_listing(self, listing, path);
    else rebuild_rows(self);
}

void geezer_application_test_append_listing(GeezerApplication *self,
    const GeezerListing *listing, const gchar *path)
{
    g_return_if_fail(self->test_listing && listing && !g_strcmp0(path, self->browser_path));
    self->test_listing = listing;
    render_listing(self, listing, path);
}

GListModel *geezer_application_test_project_listing(GeezerApplication *self,
    const GeezerListing *listing, const gchar *path, GeezerCatalogueSort sort, guint64 generation)
{
    g_return_val_if_fail(!self->window && !self->controller, NULL);
    if (!self->rows) create_catalogue_rows(self);
    self->catalogue_sort = sort;
    set_catalogue_context(self, path, generation);
    rebuild_catalogue_rows(self, listing);
    return G_LIST_MODEL(self->sectioned_rows);
}

GVariant *geezer_application_test_row_snapshot(GObject *object)
{
    GeezerRow *row = (GeezerRow *)object;
    g_return_val_if_fail(G_TYPE_CHECK_INSTANCE_TYPE(object, geezer_row_get_type()), NULL);
    return g_variant_ref_sink(g_variant_new("(tssuus)", row->listing_revision,
        text_or(row->listing_path, ""), text_or(row->path, ""), row->position,
        row->occurrence, text_or(row->title, "")));
}

GVariant *geezer_application_test_row_artists(GObject *object)
{
    GeezerRow *row = (GeezerRow *)object;
    g_return_val_if_fail(G_TYPE_CHECK_INSTANCE_TYPE(object, geezer_row_get_type()), NULL);
    GVariantBuilder builder;
    g_variant_builder_init(&builder, G_VARIANT_TYPE("a(ss)"));
    for (gsize i = 0; i < row->n_artists; ++i)
        g_variant_builder_add(&builder, "(ss)", text_or(row->artists[i].name, ""), text_or(row->artists[i].path, ""));
    return g_variant_ref_sink(g_variant_builder_end(&builder));
}

guint geezer_application_test_row_track_number(GObject *object)
{
    g_return_val_if_fail(G_TYPE_CHECK_INSTANCE_TYPE(object, geezer_row_get_type()), 0);
    return ((GeezerRow *)object)->track_number;
}

void geezer_application_test_pane_preferences(GeezerApplication *self,
                                             gdouble *navigation, gdouble *queue)
{
    if (navigation) *navigation = self->layout.navigation_width;
    if (queue) *queue = self->layout.queue_width;
}

void geezer_application_test_refresh_releases(GeezerApplication *self, const GeezerListing *listing)
{
    g_return_if_fail(self->test_listing && listing && listing->kind == GEEZER_ENTITY_ARTIST);
    self->test_listing = listing;
    update_catalogue_controls(self, listing);
    refresh_discography(self, listing);
}

guint64 geezer_application_test_queue_revision(GeezerApplication *self)
{
    return geezer_controller_queue_revision(self->controller);
}

void geezer_application_test_navigate(GeezerApplication *self, const gchar *path)
{ navigate(self, path); }

GeezerPageState *geezer_application_test_page_state(GeezerApplication *self)
{
    save_page_state(self);
    return geezer_page_state_copy(geezer_navigation_current(self->navigation));
}

void geezer_application_test_reset_navigation(GeezerApplication *self)
{
    cancel_page_restore(self);
    g_clear_pointer(&self->pending_state, geezer_page_state_free);
    g_clear_pointer(&self->navigation_backup, geezer_navigation_free);
    geezer_navigation_reset(self->navigation, text_or(self->browser_path, "/"));
    save_page_state(self);
    update_back(self);
    update_page_controls(self);
}

gboolean geezer_application_test_suggestion_pending(GeezerApplication *self)
{ return self->suggestion_source != 0; }

void geezer_application_test_display_suggestions(GeezerApplication *self,
    const GeezerListing *listing, const gchar *query, GeezerSearchFilter filter,
    const gchar *error)
{ render_suggestions(self, listing, query, filter, FALSE, error); }

void geezer_application_test_fail_navigation(GeezerApplication *self)
{ show_error(self->controller, "The requested page could not be loaded.", self); }

void geezer_application_test_favourite_state(GeezerApplication *self,
    const gchar *path, GeezerFavouriteState state, gboolean pending,
    gboolean refreshing, const gchar *error)
{
    g_free(self->test_favourite_path);
    g_free(self->test_favourites_error);
    self->test_favourite_path = geezer_service_favourite_path(path);
    self->test_favourites_error = g_strdup(error);
    self->test_favourite_state = state;
    self->test_favourite_pending = pending;
    self->test_favourites_refreshing = refreshing;
    favourites_changed(self->controller, self);
}

void geezer_application_test_favourites_refreshed(GeezerApplication *self)
{ favourites_refreshed(self->controller, self); }
#endif
