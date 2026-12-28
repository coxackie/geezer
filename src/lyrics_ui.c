#include "lyrics_ui.h"
#include "lyrics.h"
#include <adwaita.h>

/* Owned by the pane. Workers see only a detached recording and cancellable;
 * the task's completion signal is weakly connected to the pane. */
typedef struct {
    GeezerController *controller;
    GtkWidget *root, *message, *retry, *spinner, *sheet, *back, *current;
    GtkLabel *title, *artist;
    GtkListBox *list;
    GtkAdjustment *scroll;
    AdwAnimation *animation;
    GCancellable *cancel;
    guint delay;
    gulong follow_after_paint;
    gdouble scroll_value;
    guint64 serial;
    gchar *id;
    GPtrArray *lines;
    gboolean open, completed;
} Lyrics;

static void refresh(Lyrics *l);

static void stop_following(Lyrics *l)
{
    if (l->follow_after_paint)
        g_clear_signal_handler(&l->follow_after_paint, gtk_widget_get_frame_clock(l->root));
    if (adw_animation_get_state(l->animation) == ADW_ANIMATION_PLAYING)
        adw_animation_pause(l->animation);
}

static void scroll_to(gdouble value, gpointer data)
{
    Lyrics *l = data;
    l->scroll_value = value;
    gtk_adjustment_set_value(l->scroll, value);
}

static void scrolled(GtkAdjustment *adjustment, Lyrics *l)
{
    /* Rewrapping the previously bold line can shorten the sheet. GTK clamps
     * the adjustment to the new end without any input from the listener. */
    gdouble end = gtk_adjustment_get_upper(adjustment) - gtk_adjustment_get_page_size(adjustment);
    if (gtk_adjustment_get_value(adjustment) == MIN(l->scroll_value, end)) return;
    if (l->lines && l->open && gtk_widget_get_mapped(GTK_WIDGET(l->list))) {
        stop_following(l);
        gtk_widget_set_visible(l->back, TRUE);
    }
}

static void position_line(GdkFrameClock *clock, Lyrics *l)
{
    GtkWidget *list = GTK_WIDGET(l->list);
    gdouble page = gtk_adjustment_get_page_size(l->scroll);
    gdouble anchor = page * .4;
    /* Leave room below the last line, then use the updated scroll range. */
    gint margin = (gint)(page - anchor);
    if (page > 0 && gtk_widget_get_margin_bottom(list) != margin) {
        gtk_widget_set_margin_bottom(list, margin);
        return;
    }
    g_clear_signal_handler(&l->follow_after_paint, clock);
    graphene_rect_t row = GRAPHENE_RECT_INIT(0, 0, 0, 0);
    if (page <= 0 || (l->current && !gtk_widget_compute_bounds(l->current, list, &row))) return;
    gdouble from = gtk_adjustment_get_value(l->scroll);
    gdouble to = CLAMP(row.origin.y + row.size.height / 2. - anchor, 0., gtk_adjustment_get_upper(l->scroll) - page);
    if (from == to) return;
    if (ABS(to - from) >= page) scroll_to(to, l);
    else {
        AdwTimedAnimation *animation = ADW_TIMED_ANIMATION(l->animation);
        adw_timed_animation_set_value_from(animation, from);
        adw_timed_animation_set_value_to(animation, to);
        adw_animation_play(l->animation);
    }
}

static void follow(Lyrics *l)
{
    if (l->follow_after_paint || !l->open || !l->lines ||
        gtk_widget_get_visible(l->back) || !gtk_widget_get_mapped(l->root)) return;
    /* Changing the bold line can rewrap two rows without changing total height. */
    stop_following(l);
    GdkFrameClock *clock = gtk_widget_get_frame_clock(l->root);
    l->follow_after_paint = g_signal_connect(clock, "after-paint", G_CALLBACK(position_line), l);
    gdk_frame_clock_request_phase(clock, GDK_FRAME_CLOCK_PHASE_AFTER_PAINT);
}

static void resume_following(Lyrics *l)
{
    gtk_widget_set_visible(l->back, FALSE);
    follow(l);
}

static void seek_line(GtkListBox *list, GtkListBoxRow *row, Lyrics *l)
{
    (void)list;
    gint index = gtk_list_box_row_get_index(row);
    if (index < 0 || !l->lines || !geezer_controller_can_seek(l->controller)) return;
    GeezerLyric *line = l->lines->pdata[index];
    geezer_controller_seek_serial(l->controller, l->serial, line->at_us);
    resume_following(l);
}

static void highlight(Lyrics *l)
{
    gint64 position = geezer_controller_position(l->controller);
    gint index = -1;
    gboolean singing = FALSE;
    for (guint i = 0; i < l->lines->len; ++i) {
        GeezerLyric *line = l->lines->pdata[i];
        if (line->at_us > position) break;
        /* During instrumental breaks keep the last line in view, without emphasis. */
        singing = *line->text != '\0';
        if (singing) index = (gint)i;
    }
    GtkWidget *row = index < 0 ? NULL : GTK_WIDGET(gtk_list_box_get_row_at_index(l->list, index));
    if (l->current == row && (!row || gtk_widget_has_css_class(row, "current") == singing)) return;
    if (l->current) gtk_widget_remove_css_class(l->current, "current");
    l->current = row;
    if (singing) gtk_widget_add_css_class(row, "current");
    follow(l);
}

static void status(Lyrics *l, const gchar *message, gboolean retry)
{
    gtk_widget_set_visible(l->sheet, FALSE);
    gtk_label_set_text(GTK_LABEL(l->message), message);
    gtk_widget_set_visible(l->message, *message != '\0');
    gtk_widget_set_visible(l->retry, retry);
}

static void load(GTask *task, gpointer source, gpointer data, GCancellable *cancel)
{
    (void)source;
    GError *error = NULL;
    GPtrArray *lines = geezer_lyrics_load(data, cancel, &error);
    if (error) g_task_return_error(task, error);
    else g_task_return_pointer(task, lines, (GDestroyNotify)g_ptr_array_unref);
}

static gboolean show_spinner(gpointer data)
{
    Lyrics *l = data;
    l->delay = 0;
    gtk_widget_set_visible(l->spinner, TRUE);
    return G_SOURCE_REMOVE;
}

static void stop_spinner(Lyrics *l)
{
    g_clear_handle_id(&l->delay, g_source_remove);
    gtk_widget_set_visible(l->spinner, FALSE);
}

static void loaded(GTask *task, GParamSpec *spec, GtkWidget *pane)
{
    (void)spec;
    Lyrics *l = g_object_get_data(G_OBJECT(pane), "lyrics");
    stop_spinner(l);
    gboolean cancelled = g_cancellable_is_cancelled(l->cancel);
    g_clear_object(&l->cancel);
    if (cancelled) {
        refresh(l); /* Only now admit the latest visible replacement. */
        return;
    }
    g_autoptr(GError) error = NULL;
    l->completed = TRUE;
    l->lines = g_task_propagate_pointer(task, &error);
    if (!l->lines) {
        if (error) status(l, "Could not load lyrics.", TRUE);
        else status(l, "Lyrics unavailable for this track.", FALSE);
        return;
    }
    for (guint i = 0; i < l->lines->len; ++i) {
        GeezerLyric *line = l->lines->pdata[i];
        GtkWidget *label = gtk_label_new(line->text);
        gtk_label_set_xalign(GTK_LABEL(label), 0);
        gtk_label_set_wrap(GTK_LABEL(label), TRUE);
        gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
        gtk_list_box_append(l->list, label);
        if (!*line->text) gtk_widget_set_visible(gtk_widget_get_parent(label), FALSE);
    }

    gtk_widget_set_visible(l->sheet, TRUE);
    highlight(l);
}

static void suspend_pane(Lyrics *l)
{
    if (l->cancel) g_cancellable_cancel(l->cancel);
    stop_spinner(l);
    stop_following(l);
}

static void clear_recording(Lyrics *l)
{
    suspend_pane(l);
    l->current = NULL;
    l->completed = FALSE;
    l->serial = 0;
    g_clear_pointer(&l->id, g_free);
    g_clear_pointer(&l->lines, g_ptr_array_unref);
    gtk_list_box_remove_all(l->list);
    scroll_to(0, l);
    gtk_widget_set_visible(l->back, FALSE);
}

static void header_text(GtkLabel *label, const gchar *text)
{
    if (!text) text = "";
    if (!g_strcmp0(gtk_label_get_text(label), text)) return;
    g_autofree gchar *valid = g_utf8_make_valid(text, -1);
    gtk_label_set_text(label, valid);
    gtk_widget_set_tooltip_text(GTK_WIDGET(label), valid);
    gtk_widget_set_visible(GTK_WIDGET(label), *valid != '\0');
}

static void refresh(Lyrics *l)
{
    if (!l->open && !l->serial) return;
    GeezerQueueItem *item = geezer_controller_current(l->controller);

    if (l->open) {
        const gchar *title = item ? item->track->title : NULL;
        header_text(l->title, title && *title ? title : "Lyrics");
        header_text(l->artist, item ? item->track->artist : NULL);
    }

    if (!geezer_controller_active(l->controller) ||
        geezer_controller_source_state(l->controller) == GEEZER_PLAYER_STOPPED) item = NULL;
    if (l->serial && (!item || item->serial != l->serial || !item->track->recording_verified ||
                      g_strcmp0(item->track->id, l->id))) clear_recording(l);
    if (!l->open || !gtk_widget_get_mapped(l->root) || !geezer_controller_authenticated(l->controller) ||
        !geezer_controller_config(l->controller)->show_lyrics) return;
    if (l->completed) {
        if (l->lines) highlight(l);
        return;
    }
    if (!item || !item->track->recording_verified) {
        status(l, item ? "Lyrics unavailable for this track." : "Play a track to see its lyrics.", FALSE);
        return;
    }
    if (l->cancel) return;
    gint64 duration = geezer_controller_duration(l->controller);
    if (duration <= 0) {
        status(l, "Waiting for track duration…", FALSE);
        return;
    }
    if (!l->serial) {
        l->serial = item->serial;
        l->id = g_strdup(item->track->id);
    }
    status(l, "", FALSE);
    l->delay = g_timeout_add(250, show_spinner, l);
    GeezerTrack *track = g_new0(GeezerTrack, 1);
    track->id = g_strdup(l->id);
    track->recording_verified = TRUE;
    track->duration_us = duration;
    /* A replacement stream still displays the requested song's metadata.
     * Let the worker resolve the actual recording rather than sending that title. */
    if (!g_strcmp0(item->source_track_id, l->id)) {
        track->title = g_strdup(item->track->title);
        track->version = g_strdup(item->track->version);
        track->artist = g_strdup(item->track->artist);
        track->album = g_strdup(item->track->album);
    }
    l->cancel = g_cancellable_new();
    g_autoptr(GTask) task = g_task_new(NULL, l->cancel, NULL, NULL);
    g_task_set_task_data(task, track, (GDestroyNotify)geezer_track_free);
    g_signal_connect_object(task, "notify::completed", G_CALLBACK(loaded), l->root, 0);
    g_task_run_in_thread(task, load);
}

static void retry(Lyrics *l)
{
    l->completed = FALSE;
    refresh(l);
}

void geezer_lyrics_pane_update(GtkWidget *pane, gboolean visible)
{
    Lyrics *l = g_object_get_data(G_OBJECT(pane), "lyrics");
    if (l->open && !visible) suspend_pane(l);
    gboolean opening = visible && !l->open;
    l->open = visible;
    refresh(l);
    if (opening && l->lines) resume_following(l);
}

void geezer_lyrics_pane_reset(GtkWidget *pane)
{
    Lyrics *l = g_object_get_data(G_OBJECT(pane), "lyrics");
    l->open = FALSE;
    clear_recording(l);
    header_text(l->title, "Lyrics");
    header_text(l->artist, NULL);
    status(l, "", FALSE);
}

static void free_pane(gpointer data)
{
    Lyrics *l = data;
    g_clear_handle_id(&l->delay, g_source_remove);
    if (l->cancel) g_cancellable_cancel(l->cancel);
    g_clear_object(&l->cancel);
    g_clear_object(&l->animation);
    g_clear_pointer(&l->lines, g_ptr_array_unref);
    g_free(l->id);
    g_object_unref(l->controller);
    g_free(l);
}

static GtkLabel *header_label(GtkBox *box, const gchar *style)
{
    GtkWidget *label = g_object_new(GTK_TYPE_LABEL, "xalign", 0., "single-line-mode", TRUE,
        "ellipsize", PANGO_ELLIPSIZE_END, "visible", FALSE, NULL);
    gtk_widget_add_css_class(label, style);
    gtk_box_append(box, label);
    return GTK_LABEL(label);
}

GtkWidget *geezer_lyrics_pane_new(GeezerController *controller)
{
    Lyrics *l = g_new0(Lyrics, 1);
    l->controller = g_object_ref(controller);
    l->root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_name(l->root, "lyrics-pane");
    g_object_set_data_full(G_OBJECT(l->root), "lyrics", l, free_pane);
    GtkBox *pane = GTK_BOX(l->root);
    GtkBox *header = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8));
    gtk_widget_add_css_class(GTK_WIDGET(header), "queue-header");
    GtkWidget *labels = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_hexpand(labels, TRUE);
    gtk_widget_set_valign(labels, GTK_ALIGN_CENTER);
    gtk_widget_add_css_class(labels, "accent");
    l->title = header_label(GTK_BOX(labels), "title-4");
    l->artist = header_label(GTK_BOX(labels), "body");
    gtk_box_append(header, labels);
    GtkWidget *close = gtk_button_new_from_icon_name("window-close-symbolic");
    gtk_widget_set_valign(close, GTK_ALIGN_CENTER);
    gtk_widget_set_tooltip_text(close, "Close Lyrics");
    gtk_widget_add_css_class(close, "flat");
    gtk_actionable_set_action_name(GTK_ACTIONABLE(close), "app.lyrics");
    gtk_box_append(header, close);
    gtk_box_append(pane, GTK_WIDGET(header));

    l->message = gtk_label_new(NULL);
    gtk_label_set_wrap(GTK_LABEL(l->message), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(l->message), PANGO_WRAP_WORD_CHAR);
    gtk_label_set_justify(GTK_LABEL(l->message), GTK_JUSTIFY_CENTER);
    gtk_widget_set_margin_start(l->message, 20);
    gtk_widget_set_margin_end(l->message, 20);
    gtk_widget_set_margin_bottom(l->message, 12);
    gtk_widget_set_vexpand(l->message, TRUE);
    gtk_box_append(pane, l->message);
    l->retry = gtk_button_new_with_label("Retry");
    gtk_widget_set_name(l->retry, "lyrics-retry");
    gtk_widget_set_halign(l->retry, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(l->retry, GTK_ALIGN_START);
    gtk_widget_set_vexpand(l->retry, TRUE);
    g_signal_connect_swapped(l->retry, "clicked", G_CALLBACK(retry), l);
    gtk_box_append(pane, l->retry);
    l->spinner = adw_spinner_new();
    gtk_widget_set_vexpand(l->spinner, TRUE);
    gtk_widget_set_valign(l->spinner, GTK_ALIGN_CENTER);
    gtk_box_append(pane, l->spinner);

    l->sheet = gtk_overlay_new();
    gtk_widget_set_vexpand(l->sheet, TRUE);
    GtkScrolledWindow *scroll = GTK_SCROLLED_WINDOW(gtk_scrolled_window_new());
    gtk_scrolled_window_set_policy(scroll, GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_overlay_set_child(GTK_OVERLAY(l->sheet), GTK_WIDGET(scroll));
    l->list = GTK_LIST_BOX(gtk_list_box_new());
    gtk_widget_add_css_class(GTK_WIDGET(l->list), "lyrics-lines");
    gtk_list_box_set_selection_mode(l->list, GTK_SELECTION_NONE);
    g_signal_connect(l->list, "row-activated", G_CALLBACK(seek_line), l);
    gtk_scrolled_window_set_child(scroll, GTK_WIDGET(l->list));
    l->scroll = gtk_scrolled_window_get_vadjustment(scroll);
    l->animation = adw_timed_animation_new(l->root, 0, 0, 180, adw_callback_animation_target_new(scroll_to, l, NULL));
    l->back = gtk_button_new_with_label("Back to current line");
    g_signal_connect(l->scroll, "value-changed", G_CALLBACK(scrolled), l);
    g_signal_connect_swapped(l->scroll, "changed", G_CALLBACK(follow), l);
    gtk_widget_add_css_class(l->back, "pill");
    gtk_widget_add_css_class(l->back, "opaque");
    gtk_widget_set_halign(l->back, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(l->back, GTK_ALIGN_END);
    gtk_widget_set_margin_bottom(l->back, 12);
    g_signal_connect_swapped(l->back, "clicked", G_CALLBACK(resume_following), l);
    gtk_overlay_add_overlay(GTK_OVERLAY(l->sheet), l->back);
    gtk_box_append(pane, l->sheet);
    g_signal_connect_swapped(l->root, "map", G_CALLBACK(refresh), l);
    g_signal_connect_swapped(l->root, "unmap", G_CALLBACK(suspend_pane), l);
    geezer_lyrics_pane_reset(l->root);
    return l->root;
}
