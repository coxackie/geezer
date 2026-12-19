#ifndef GEEZER_PANE_HANDLE_H
#define GEEZER_PANE_HANDLE_H

#include <gtk/gtk.h>

#define GEEZER_TYPE_PANE_HANDLE (geezer_pane_handle_get_type())
G_DECLARE_FINAL_TYPE(GeezerPaneHandle, geezer_pane_handle, GEEZER, PANE_HANDLE, GtkWidget)

/* An 8px overlay hit area; keep it unmeasured by its GtkOverlay. The handle
 * borrows reference/pane weakly. Drag coordinates belong to the stationary
 * reference, while the starting width comes from the actual allocated pane.
 * end_pane follows logical start/end, including right-to-left layout.
 * User input emits change-value(double width_sp), or reset() for the default.
 * resize-begin() precedes a drag's first change. Owners can snapshot a stored
 * preference separately from the temporarily constrained effective value.
 * Escape silently restores the pre-drag effective value, stops the sequence,
 * then emits resize-cancelled(); the owner restores its stored preference and
 * configures the effective width again. Escape emits no change-value.
 */
GtkWidget *geezer_pane_handle_new(GtkWidget *reference, GtkWidget *pane,
                                 gboolean end_pane, const gchar *label);
void geezer_pane_handle_configure(GtkWidget *handle, double min_sp, double max_sp,
                                  double value_sp, double pixels_per_sp);
/* End an input sequence without changing its last selected width or emitting
 * resize-cancelled. Hiding/unmapping/disabling uses this same silent path. */
void geezer_pane_handle_cancel(GtkWidget *handle);
/* A capture-phase window shortcut can defer Escape to an active pointer
 * resize without changing the normal selection-mode Escape priority. */
gboolean geezer_pane_handle_is_resizing(GtkWidget *handle);

/* One child, no extra size request. allocate(int width, int height) is emitted
 * before allocating that child, allowing bounded pane constraints to use the
 * incoming allocation. No idle, frame/tick callback or surface observer. */
GtkWidget *geezer_pane_layout_new(GtkWidget *child);

#endif
