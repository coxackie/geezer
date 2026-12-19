#include "control_hint.h"

/* A popover owns a native surface. Keep it click-through even when GTK
 * recalculates its input region after the text or allocation changes. */
typedef GtkPopover GeezerHintBubble;
typedef GtkPopoverClass GeezerHintBubbleClass;
G_DEFINE_TYPE(GeezerHintBubble, geezer_hint_bubble, GTK_TYPE_POPOVER)

static void bubble_allocate(GtkWidget *widget, int width, int height, int baseline)
{
    GTK_WIDGET_CLASS(geezer_hint_bubble_parent_class)->size_allocate(widget, width, height, baseline);
    GdkSurface *surface = gtk_native_get_surface(GTK_NATIVE(widget));
    if (surface) {
        cairo_region_t *empty = cairo_region_create();
        gdk_surface_set_input_region(surface, empty);
        cairo_region_destroy(empty);
    }
}

static void geezer_hint_bubble_class_init(GeezerHintBubbleClass *klass)
{ GTK_WIDGET_CLASS(klass)->size_allocate = bubble_allocate; }

static void geezer_hint_bubble_init(GeezerHintBubble *bubble)
{
    GtkLabel *label = GTK_LABEL(gtk_label_new(NULL));
    gtk_label_set_wrap(label, TRUE);
    gtk_label_set_max_width_chars(label, 38);
    gtk_popover_set_child(bubble, GTK_WIDGET(label));
    gtk_accessible_update_state(GTK_ACCESSIBLE(bubble), GTK_ACCESSIBLE_STATE_HIDDEN, TRUE, -1);
}

/* Preferences has one keyboard focus and one pointer. Borrow eligible mapped
 * controls until unmap; the most recently entered control gets the only bubble. */
static GSList *eligible;
static GtkWidget *bubble;
#define HINT_TEXT "geezer-hint-text"

static void show_hint(GtkWidget *widget)
{
    if (bubble) {
        if (gtk_widget_get_parent(bubble) == widget) return;
        GtkWidget *old = g_steal_pointer(&bubble);
        gtk_widget_set_visible(old, FALSE);
        gtk_widget_unparent(old);
    }
    if (!widget) return;
    bubble = g_object_new(geezer_hint_bubble_get_type(), "position", GTK_POS_TOP, "autohide", FALSE,
                          "has-arrow", FALSE, "can-focus", FALSE, "can-target", FALSE, NULL);
    GtkLabel *label = GTK_LABEL(gtk_popover_get_child(GTK_POPOVER(bubble)));
    /* GTK dismisses a popup if the first gain edit adds a sign before layout. */
    if (GTK_IS_RANGE(widget)) gtk_label_set_width_chars(label, 8);
    gtk_label_set_text(label, g_object_get_data(G_OBJECT(widget), HINT_TEXT));
    gtk_widget_set_parent(bubble, widget);
    gtk_popover_popup(GTK_POPOVER(bubble));
}

static GtkStateFlags interest(GtkStateFlags flags)
{
    return flags & GTK_STATE_FLAG_INSENSITIVE ? 0 : flags & (GTK_STATE_FLAG_PRELIGHT | GTK_STATE_FLAG_FOCUS_WITHIN | GTK_STATE_FLAG_ACTIVE);
}

static void hint_state(GtkWidget *widget, GtkStateFlags previous, gpointer unused G_GNUC_UNUSED)
{
    GtkStateFlags now = interest(gtk_widget_get_state_flags(widget));
    if (!gtk_widget_get_mapped(widget) || interest(previous) == now) return;
    if (!now || (now & ~interest(previous))) {
        eligible = g_slist_remove(eligible, widget);
        if (now) eligible = g_slist_prepend(eligible, widget);
    }
    show_hint(eligible ? eligible->data : NULL);
}

static void hint_map(GtkWidget *widget, gpointer unused G_GNUC_UNUSED) { hint_state(widget, 0, NULL); }
static void hint_unmap(GtkWidget *widget, gpointer unused G_GNUC_UNUSED)
{
    eligible = g_slist_remove(eligible, widget);
    if (bubble && gtk_widget_get_parent(bubble) == widget) show_hint(NULL);
}

void geezer_control_hint(GtkWidget *widget, const char *text)
{
    const char *old = g_object_get_data(G_OBJECT(widget), HINT_TEXT);
    if (!g_strcmp0(old, text)) return;
    gboolean install = !old;
    g_object_set_data_full(G_OBJECT(widget), HINT_TEXT, g_strdup(text), g_free);
    if (install) {
        g_signal_connect(widget, "state-flags-changed", G_CALLBACK(hint_state), NULL);
        g_signal_connect(widget, "map", G_CALLBACK(hint_map), NULL);
        g_signal_connect(widget, "unmap", G_CALLBACK(hint_unmap), NULL);
        hint_map(widget, NULL);
    } else if (bubble && gtk_widget_get_parent(bubble) == widget)
        gtk_label_set_text(GTK_LABEL(gtk_popover_get_child(GTK_POPOVER(bubble))), text);
}
