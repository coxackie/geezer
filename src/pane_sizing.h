#ifndef GEEZER_PANE_SIZING_H
#define GEEZER_PANE_SIZING_H

#include <glib.h>

/* All widths are in sp. The caller accounts for fixed dividers/gaps before
 * passing total_width, and supplies the navigation's existing minimum.
 * Zero preferences select defaults; preferences belong to the caller. */
typedef struct {
    gdouble total_width;
    gdouble navigation_min, centre_min, queue_min;
    gdouble navigation_preferred, queue_preferred;
    gboolean navigation_visible, queue_docked;
} GeezerPaneSizingInput;

typedef struct {
    gdouble navigation_width, centre_width, queue_width;
    gdouble navigation_min, navigation_max;
    gdouble queue_min, queue_max;
    gboolean valid, fits;
} GeezerPaneSizing;

/* Resolve allocation without changing input or storing session state.
 *
 * Reserve MAX(400, centre_min) for the centre. Active navigation uses its
 * measured minimum; docked Queue uses MAX(340, queue_min). Default navigation
 * width is its minimum; default Queue is CLAMP(0.3 * total_width, 340, 380).
 * Navigation/Queue caps are 320/560, raised if their measured minima require
 * more. Queue receives its preferred width first while leaving navigation's
 * minimum and the centre reserve; navigation then uses the remaining space.
 * Each handle's maximum also preserves the OTHER pane's effective width.
 * Hidden navigation and undocked Queue have zero widths and handle ranges.
 *
 * A missing input, nonpositive/nonfinite total, or negative/nonfinite active
 * minimum produces a zero result with valid=FALSE. Inactive minima are ignored;
 * nonpositive/nonfinite preferences use defaults. With valid inputs but
 * insufficient space for all minima and the centre reserve, valid=TRUE and
 * fits=FALSE: active panes stay at their minima, handles are locked there, and
 * centre_width is the nonnegative remainder. The caller must choose a layout
 * fallback; this result does not claim the minima fit within total_width.
 * A NULL output is ignored. */
void geezer_pane_sizing_resolve(const GeezerPaneSizingInput *input,
                               GeezerPaneSizing *output);

#endif
