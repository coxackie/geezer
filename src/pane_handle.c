#include "pane_handle.h"

#include <math.h>

/* The handle owns its separator and gesture references, but only observes
 * the pane and coordinate reference weakly. Gestures live on that stationary
 * reference so moving the divider does not change an active drag's origin. */
struct _GeezerPaneHandle {
    GtkWidget parent_instance;
    GtkWidget *separator, *reference, *pane;
    GtkGesture *drag, *click;
    double minimum, maximum, value, pixels_per_sp;
    double drag_width, drag_value, drag_scale, drag_direction;
    gboolean end_pane, dragging, drag_moved, reset_press;
};

static void accessible_range_init(GtkAccessibleRangeInterface *iface);
G_DEFINE_TYPE_WITH_CODE(GeezerPaneHandle, geezer_pane_handle, GTK_TYPE_WIDGET,
    G_IMPLEMENT_INTERFACE(GTK_TYPE_ACCESSIBLE_RANGE, accessible_range_init))

enum { CHANGE_VALUE, RESET, RESIZE_BEGIN, RESIZE_CANCELLED, N_SIGNALS };
static guint signals[N_SIGNALS];

static void update_accessible(GeezerPaneHandle *self)
{
    gchar text[48];
    g_snprintf(text, sizeof text, "%.0f pixels wide", self->value * self->pixels_per_sp);
    gtk_accessible_update_property(GTK_ACCESSIBLE(self),
        GTK_ACCESSIBLE_PROPERTY_VALUE_MIN, self->minimum,
        GTK_ACCESSIBLE_PROPERTY_VALUE_MAX, self->maximum,
        GTK_ACCESSIBLE_PROPERTY_VALUE_NOW, self->value,
        GTK_ACCESSIBLE_PROPERTY_VALUE_TEXT, text, -1);
}

static gboolean can_interact(GeezerPaneHandle *self)
{
    return self->reference && self->pane && gtk_widget_get_mapped(GTK_WIDGET(self)) &&
        gtk_widget_get_mapped(self->pane) && gtk_widget_is_sensitive(GTK_WIDGET(self));
}

static gboolean change_value(GeezerPaneHandle *self, double value)
{
    if (!can_interact(self) || !isfinite(value)) return FALSE;
    value = CLAMP(value, self->minimum, self->maximum);
    if (fabs(value - self->value) < 0.001) return TRUE;
    self->value = value;
    update_accessible(self);
    g_signal_emit(self, signals[CHANGE_VALUE], 0, value);
    return TRUE;
}

static gboolean accessible_set_value(GtkAccessibleRange *range, double value)
{
    geezer_pane_handle_cancel(GTK_WIDGET(range));
    return change_value(GEEZER_PANE_HANDLE(range), value);
}

static void accessible_range_init(GtkAccessibleRangeInterface *iface)
{ iface->set_current_value = accessible_set_value; }

static double width_direction(GeezerPaneHandle *self)
{
    gboolean rtl = gtk_widget_get_direction(self->reference) == GTK_TEXT_DIR_RTL;
    return (self->end_pane != rtl) ? -1.0 : 1.0;
}

static gboolean contains_point(GeezerPaneHandle *self, double x, double y)
{
    graphene_rect_t bounds;
    graphene_point_t point = GRAPHENE_POINT_INIT((float)x, (float)y);
    return can_interact(self) &&
        gtk_widget_compute_bounds(GTK_WIDGET(self), self->reference, &bounds) &&
        graphene_rect_contains_point(&bounds, &point);
}

void geezer_pane_handle_cancel(GtkWidget *handle)
{
    g_return_if_fail(GEEZER_IS_PANE_HANDLE(handle));
    GeezerPaneHandle *self = GEEZER_PANE_HANDLE(handle);
    self->dragging = self->drag_moved = self->reset_press = FALSE;
    gtk_widget_unset_state_flags(handle, GTK_STATE_FLAG_ACTIVE);
    if (self->drag) gtk_event_controller_reset(GTK_EVENT_CONTROLLER(self->drag));
    if (self->click) gtk_event_controller_reset(GTK_EVENT_CONTROLLER(self->click));
}

gboolean geezer_pane_handle_is_resizing(GtkWidget *handle)
{
    g_return_val_if_fail(GEEZER_IS_PANE_HANDLE(handle), FALSE);
    return GEEZER_PANE_HANDLE(handle)->dragging;
}

static void drag_begin(GtkGestureDrag *gesture, double x, double y, GeezerPaneHandle *self)
{
    if (self->reset_press) return;
    if (!contains_point(self, x, y)) {
        gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_DENIED);
        return;
    }
    self->drag_width = gtk_widget_get_width(self->pane) / self->pixels_per_sp;
    self->drag_value = self->value;
    self->drag_scale = self->pixels_per_sp;
    self->drag_direction = width_direction(self);
    self->dragging = TRUE;
    self->drag_moved = FALSE;
    gtk_widget_grab_focus(GTK_WIDGET(self));
    gtk_widget_set_state_flags(GTK_WIDGET(self), GTK_STATE_FLAG_ACTIVE, FALSE);
    gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
    g_signal_emit(self, signals[RESIZE_BEGIN], 0);
}

static void drag_update(GtkGestureDrag *gesture, double x, double y, GeezerPaneHandle *self)
{
    (void)gesture; (void)y;
    if (!self->dragging) return;
    if (!can_interact(self)) { geezer_pane_handle_cancel(GTK_WIDGET(self)); return; }
    if (fabs(x) >= 0.001) self->drag_moved = TRUE;
    /* Merely focusing the divider must not replace a default or fractional
     * preference with the pane's rounded allocation. A real drag may return
     * to zero and must still commit its final position. */
    if (!self->drag_moved) return;
    change_value(self, self->drag_width + self->drag_direction * x / self->drag_scale);
}

static void drag_end(GtkGestureDrag *gesture, double x, double y, GeezerPaneHandle *self)
{
    drag_update(gesture, x, y, self);
    self->dragging = FALSE;
    gtk_widget_unset_state_flags(GTK_WIDGET(self), GTK_STATE_FLAG_ACTIVE);
}

static void click_pressed(GtkGestureClick *gesture, int presses, double x, double y,
                           GeezerPaneHandle *self)
{
    if (!contains_point(self, x, y)) {
        gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_DENIED);
        return;
    }
    gtk_widget_grab_focus(GTK_WIDGET(self));
    gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
    self->reset_press = presses >= 2;
    if (self->reset_press) {
        self->dragging = FALSE;
        gtk_widget_unset_state_flags(GTK_WIDGET(self), GTK_STATE_FLAG_ACTIVE);
        g_signal_emit(self, signals[RESET], 0);
    }
}

static void click_released(GtkGestureClick *gesture, int presses, double x, double y,
                            GeezerPaneHandle *self)
{
    (void)gesture; (void)presses; (void)x; (void)y;
    self->reset_press = FALSE;
}

static gboolean key_pressed(GtkEventControllerKey *keys, guint key, guint code,
                             GdkModifierType state, GeezerPaneHandle *self)
{
    (void)keys; (void)code;
    if (!can_interact(self) ||
        (state & (GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SUPER_MASK | GDK_META_MASK))) return FALSE;
    if (key == GDK_KEY_Escape) {
        if (!self->dragging) return FALSE;
        self->value = self->drag_value;
        update_accessible(self);
        geezer_pane_handle_cancel(GTK_WIDGET(self));
        g_signal_emit(self, signals[RESIZE_CANCELLED], 0);
        return TRUE;
    }
    double value = self->value, step = (state & GDK_SHIFT_MASK) ? 32 : 8;
    switch (key) {
    case GDK_KEY_Left: case GDK_KEY_KP_Left: value -= width_direction(self) * step; break;
    case GDK_KEY_Right: case GDK_KEY_KP_Right: value += width_direction(self) * step; break;
    case GDK_KEY_Home: case GDK_KEY_KP_Home: value = self->minimum; break;
    case GDK_KEY_End: case GDK_KEY_KP_End: value = self->maximum; break;
    case GDK_KEY_Return: case GDK_KEY_KP_Enter:
        geezer_pane_handle_cancel(GTK_WIDGET(self));
        g_signal_emit(self, signals[RESET], 0);
        return TRUE;
    default: return FALSE;
    }
    geezer_pane_handle_cancel(GTK_WIDGET(self));
    return change_value(self, value);
}

static void pointer_enter(GtkEventControllerMotion *motion, double x, double y, GtkWidget *handle)
{ (void)motion; (void)x; (void)y; gtk_widget_set_state_flags(handle, GTK_STATE_FLAG_PRELIGHT, FALSE); }

static void pointer_leave(GtkEventControllerMotion *motion, GtkWidget *handle)
{ (void)motion; gtk_widget_unset_state_flags(handle, GTK_STATE_FLAG_PRELIGHT); }

static void handle_measure(GtkWidget *widget, GtkOrientation orientation, int for_size,
                            int *minimum, int *natural, int *minimum_baseline, int *natural_baseline)
{
    (void)widget; (void)for_size;
    *minimum = *natural = orientation == GTK_ORIENTATION_HORIZONTAL ? 8 : 0;
    if (minimum_baseline) *minimum_baseline = -1;
    if (natural_baseline) *natural_baseline = -1;
}

static void handle_allocate(GtkWidget *widget, int width, int height, int baseline)
{
    GeezerPaneHandle *self = GEEZER_PANE_HANDLE(widget);
    int minimum, natural;
    gtk_widget_measure(self->separator, GTK_ORIENTATION_HORIZONTAL, height,
                       &minimum, &natural, NULL, NULL);
    int line = MIN(width, MAX(1, natural));
    GtkAllocation allocation = {(width - line) / 2, 0, line, height};
    gtk_widget_size_allocate(self->separator, &allocation, baseline);
}

static void handle_snapshot(GtkWidget *widget, GtkSnapshot *snapshot)
{
    GeezerPaneHandle *self = GEEZER_PANE_HANDLE(widget);
    gtk_widget_snapshot_child(widget, self->separator, snapshot);
}

static void handle_unmap(GtkWidget *widget)
{
    geezer_pane_handle_cancel(widget);
    gtk_widget_unset_state_flags(widget, GTK_STATE_FLAG_PRELIGHT);
    GTK_WIDGET_CLASS(geezer_pane_handle_parent_class)->unmap(widget);
}

static void handle_hide(GtkWidget *widget)
{
    geezer_pane_handle_cancel(widget);
    GTK_WIDGET_CLASS(geezer_pane_handle_parent_class)->hide(widget);
}

static void handle_state_changed(GtkWidget *widget, GtkStateFlags previous)
{
    GtkWidgetClass *parent = GTK_WIDGET_CLASS(geezer_pane_handle_parent_class);
    if (parent->state_flags_changed) parent->state_flags_changed(widget, previous);
    if (!gtk_widget_is_sensitive(widget)) geezer_pane_handle_cancel(widget);
}

static void remove_gesture(GtkGesture **gesture)
{
    if (!*gesture) return;
    GtkEventController *controller = GTK_EVENT_CONTROLLER(*gesture);
    GtkWidget *owner = gtk_event_controller_get_widget(controller);
    if (owner) gtk_widget_remove_controller(owner, controller);
    g_clear_object(gesture);
}

static void handle_dispose(GObject *object)
{
    GeezerPaneHandle *self = GEEZER_PANE_HANDLE(object);
    if (self->drag) g_signal_handlers_disconnect_by_data(self->drag, self);
    if (self->click) g_signal_handlers_disconnect_by_data(self->click, self);
    self->dragging = FALSE;
    remove_gesture(&self->drag);
    remove_gesture(&self->click);
    if (self->reference) g_object_remove_weak_pointer(G_OBJECT(self->reference), (gpointer *)&self->reference);
    if (self->pane) g_object_remove_weak_pointer(G_OBJECT(self->pane), (gpointer *)&self->pane);
    self->reference = self->pane = NULL;
    g_clear_pointer(&self->separator, gtk_widget_unparent);
    G_OBJECT_CLASS(geezer_pane_handle_parent_class)->dispose(object);
}

static void geezer_pane_handle_class_init(GeezerPaneHandleClass *klass)
{
    GObjectClass *object = G_OBJECT_CLASS(klass);
    GtkWidgetClass *widget = GTK_WIDGET_CLASS(klass);
    object->dispose = handle_dispose;
    widget->measure = handle_measure;
    widget->size_allocate = handle_allocate;
    widget->snapshot = handle_snapshot;
    widget->unmap = handle_unmap;
    widget->hide = handle_hide;
    widget->state_flags_changed = handle_state_changed;
    gtk_widget_class_set_css_name(widget, "panehandle");
    gtk_widget_class_set_accessible_role(widget, GTK_ACCESSIBLE_ROLE_SEPARATOR);
    signals[CHANGE_VALUE] = g_signal_new("change-value", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_DOUBLE);
    signals[RESET] = g_signal_new("reset", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 0);
    signals[RESIZE_BEGIN] = g_signal_new("resize-begin", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 0);
    signals[RESIZE_CANCELLED] = g_signal_new("resize-cancelled", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void geezer_pane_handle_init(GeezerPaneHandle *self)
{
    GtkWidget *widget = GTK_WIDGET(self);
    self->pixels_per_sp = 1;
    gtk_widget_set_focusable(widget, TRUE);
    gtk_widget_set_cursor_from_name(widget, "col-resize");
    gtk_widget_add_css_class(widget, "pane-resize-handle");
    self->separator = gtk_separator_new(GTK_ORIENTATION_VERTICAL);
    gtk_widget_set_can_target(self->separator, FALSE);
    gtk_accessible_update_state(GTK_ACCESSIBLE(self->separator), GTK_ACCESSIBLE_STATE_HIDDEN, TRUE, -1);
    gtk_widget_set_parent(self->separator, widget);
    gtk_accessible_update_property(GTK_ACCESSIBLE(self),
        GTK_ACCESSIBLE_PROPERTY_ORIENTATION, GTK_ORIENTATION_VERTICAL, -1);
    update_accessible(self);
    GtkEventController *keys = gtk_event_controller_key_new();
    gtk_event_controller_set_name(keys, "pane-resize-keys");
    g_signal_connect(keys, "key-pressed", G_CALLBACK(key_pressed), self);
    gtk_widget_add_controller(widget, keys);
    GtkEventController *motion = gtk_event_controller_motion_new();
    g_signal_connect(motion, "enter", G_CALLBACK(pointer_enter), self);
    g_signal_connect(motion, "leave", G_CALLBACK(pointer_leave), self);
    gtk_widget_add_controller(widget, motion);
}

GtkWidget *geezer_pane_handle_new(GtkWidget *reference, GtkWidget *pane,
                                 gboolean end_pane, const gchar *label)
{
    g_return_val_if_fail(GTK_IS_WIDGET(reference) && GTK_IS_WIDGET(pane), NULL);
    GeezerPaneHandle *self = g_object_new(GEEZER_TYPE_PANE_HANDLE, NULL);
    self->reference = reference; self->pane = pane; self->end_pane = end_pane;
    gtk_widget_set_halign(GTK_WIDGET(self), end_pane ? GTK_ALIGN_START : GTK_ALIGN_END);
    g_object_add_weak_pointer(G_OBJECT(reference), (gpointer *)&self->reference);
    g_object_add_weak_pointer(G_OBJECT(pane), (gpointer *)&self->pane);
    gtk_widget_set_tooltip_text(GTK_WIDGET(self), label);
    gtk_accessible_update_property(GTK_ACCESSIBLE(self), GTK_ACCESSIBLE_PROPERTY_LABEL, label, -1);
    self->drag = gtk_gesture_drag_new();
    self->click = gtk_gesture_click_new();
    GtkGesture *gestures[] = {self->drag, self->click};
    for (guint i = 0; i < G_N_ELEMENTS(gestures); ++i) {
        gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(gestures[i]), GDK_BUTTON_PRIMARY);
        gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(gestures[i]), GTK_PHASE_CAPTURE);
        g_object_ref(gestures[i]);
        gtk_widget_add_controller(reference, GTK_EVENT_CONTROLLER(gestures[i]));
    }
    gtk_event_controller_set_name(GTK_EVENT_CONTROLLER(self->drag), "pane-resize-drag");
    gtk_event_controller_set_name(GTK_EVENT_CONTROLLER(self->click), "pane-resize-click");
    gtk_gesture_group(self->drag, self->click);
    g_signal_connect(self->drag, "drag-begin", G_CALLBACK(drag_begin), self);
    g_signal_connect(self->drag, "drag-update", G_CALLBACK(drag_update), self);
    g_signal_connect(self->drag, "drag-end", G_CALLBACK(drag_end), self);
    g_signal_connect(self->click, "pressed", G_CALLBACK(click_pressed), self);
    g_signal_connect(self->click, "released", G_CALLBACK(click_released), self);
    return GTK_WIDGET(self);
}

void geezer_pane_handle_configure(GtkWidget *handle, double min_sp, double max_sp,
                                  double value_sp, double pixels_per_sp)
{
    g_return_if_fail(GEEZER_IS_PANE_HANDLE(handle));
    g_return_if_fail(isfinite(min_sp) && min_sp >= 0 && isfinite(max_sp) && max_sp >= min_sp);
    g_return_if_fail(isfinite(value_sp) && isfinite(pixels_per_sp) && pixels_per_sp > 0);
    GeezerPaneHandle *self = GEEZER_PANE_HANDLE(handle);
    value_sp = CLAMP(value_sp, min_sp, max_sp);
    if (self->minimum == min_sp && self->maximum == max_sp &&
        self->value == value_sp && self->pixels_per_sp == pixels_per_sp) return;
    if (self->pixels_per_sp != pixels_per_sp) geezer_pane_handle_cancel(handle);
    self->minimum = min_sp; self->maximum = max_sp;
    self->value = value_sp;
    self->pixels_per_sp = pixels_per_sp;
    update_accessible(self);
}

/* A deterministic allocation boundary around the existing split view. */
typedef struct { GtkWidget parent_instance; GtkWidget *child; gboolean allocating; } GeezerPaneLayout;
typedef GtkWidgetClass GeezerPaneLayoutClass;
G_DEFINE_TYPE(GeezerPaneLayout, geezer_pane_layout, GTK_TYPE_WIDGET)
static guint layout_allocate_signal;

static GtkSizeRequestMode layout_request_mode(GtkWidget *widget)
{
    GeezerPaneLayout *self = (GeezerPaneLayout *)widget;
    return self->child ? gtk_widget_get_request_mode(self->child) : GTK_SIZE_REQUEST_CONSTANT_SIZE;
}

static void layout_measure(GtkWidget *widget, GtkOrientation orientation, int for_size,
                            int *minimum, int *natural, int *minimum_baseline, int *natural_baseline)
{
    GeezerPaneLayout *self = (GeezerPaneLayout *)widget;
    if (self->child && gtk_widget_should_layout(self->child))
        gtk_widget_measure(self->child, orientation, for_size, minimum, natural,
                           minimum_baseline, natural_baseline);
    else {
        *minimum = *natural = 0;
        if (minimum_baseline) *minimum_baseline = -1;
        if (natural_baseline) *natural_baseline = -1;
    }
}

static void layout_allocate(GtkWidget *widget, int width, int height, int baseline)
{
    GeezerPaneLayout *self = (GeezerPaneLayout *)widget;
    if (self->allocating) return;
    self->allocating = TRUE;
    g_object_ref(self);
    g_signal_emit(self, layout_allocate_signal, 0, width, height);
    if (self->child && gtk_widget_should_layout(self->child))
        gtk_widget_allocate(self->child, width, height, baseline, NULL);
    if (self->child && width > 0 && !gtk_widget_get_child_visible(self->child)) {
        /* An initially open overlay reveals its dimming layer during the first
         * allocation. Let the split allocate that layer before first paint. */
        gtk_widget_queue_allocate(self->child);
        gtk_widget_set_child_visible(self->child, TRUE);
    }
    self->allocating = FALSE;
    g_object_unref(self);
}

static void layout_snapshot(GtkWidget *widget, GtkSnapshot *snapshot)
{
    GeezerPaneLayout *self = (GeezerPaneLayout *)widget;
    if (self->child) gtk_widget_snapshot_child(widget, self->child, snapshot);
}

static void layout_dispose(GObject *object)
{
    GeezerPaneLayout *self = (GeezerPaneLayout *)object;
    g_clear_pointer(&self->child, gtk_widget_unparent);
    G_OBJECT_CLASS(geezer_pane_layout_parent_class)->dispose(object);
}

static void geezer_pane_layout_class_init(GeezerPaneLayoutClass *klass)
{
    G_OBJECT_CLASS(klass)->dispose = layout_dispose;
    klass->get_request_mode = layout_request_mode;
    klass->measure = layout_measure;
    klass->size_allocate = layout_allocate;
    klass->snapshot = layout_snapshot;
    gtk_widget_class_set_accessible_role(klass, GTK_ACCESSIBLE_ROLE_PRESENTATION);
    layout_allocate_signal = g_signal_new("allocate", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 2, G_TYPE_INT, G_TYPE_INT);
}

static void geezer_pane_layout_init(GeezerPaneLayout *self) { (void)self; }

GtkWidget *geezer_pane_layout_new(GtkWidget *child)
{
    g_return_val_if_fail(GTK_IS_WIDGET(child) && !gtk_widget_get_parent(child), NULL);
    GeezerPaneLayout *self = g_object_new(geezer_pane_layout_get_type(), NULL);
    self->child = child;
    /* Restore Queue without animating until the split has a swipe distance.
     * Child visibility delays mapping, not measurement or allocation. */
    gtk_widget_set_child_visible(child, FALSE);
    gtk_widget_set_parent(child, GTK_WIDGET(self));
    return GTK_WIDGET(self);
}
