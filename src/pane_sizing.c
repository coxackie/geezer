#include "pane_sizing.h"

#include <math.h>

/* Pure sizing policy: no widgets, allocation, callbacks or stored state.
 * Keeping this separate lets the UI constrain temporary widths without
 * overwriting the user's preferred pane sizes. */
static gboolean valid_minimum(gdouble width)
{
    return isfinite(width) && width >= 0;
}

static gdouble preferred_width(gdouble preferred, gdouble fallback)
{
    return isfinite(preferred) && preferred > 0 ? preferred : fallback;
}

static gdouble remaining_width(gdouble total, gdouble navigation, gdouble queue)
{
    return MAX(0., MAX(0., total - navigation) - queue);
}

static gboolean minima_fit(gdouble total, gdouble navigation, gdouble centre,
                            gdouble queue)
{
    /* Subtract the largest requirement first: summing finite minima can
     * overflow or lose a much smaller required width. */
    gdouble required[] = {navigation, centre, queue};
    for (guint i = 0; i < G_N_ELEMENTS(required); ++i) {
        for (guint j = i + 1; j < G_N_ELEMENTS(required); ++j) {
            if (required[j] > required[i]) {
                gdouble swap = required[i];
                required[i] = required[j]; required[j] = swap;
            }
        }
        if (required[i] > total) return FALSE;
        total -= required[i];
    }
    return TRUE;
}

void geezer_pane_sizing_resolve(const GeezerPaneSizingInput *input,
                               GeezerPaneSizing *output)
{
    if (!output) return;
    *output = (GeezerPaneSizing){0};
    if (!input || !isfinite(input->total_width) || input->total_width <= 0 ||
        !valid_minimum(input->centre_min) ||
        (input->navigation_visible && !valid_minimum(input->navigation_min)) ||
        (input->queue_docked && !valid_minimum(input->queue_min)))
        return;

    gdouble total = input->total_width;
    gdouble centre = MAX(400., input->centre_min);
    gdouble navigation_min = input->navigation_visible ? input->navigation_min : 0.;
    gdouble queue_min = input->queue_docked ? MAX(340., input->queue_min) : 0.;
    output->valid = TRUE;
    output->navigation_min = output->navigation_max = output->navigation_width = navigation_min;
    output->queue_min = output->queue_max = output->queue_width = queue_min;
    output->centre_width = remaining_width(total, navigation_min, queue_min);
    if (!minima_fit(total, navigation_min, centre, queue_min)) return;

    output->fits = TRUE;
    if (input->queue_docked) {
        gdouble maximum = MAX(queue_min, MIN(MAX(560., queue_min), total - centre - navigation_min));
        gdouble preferred = preferred_width(input->queue_preferred, CLAMP(total * 0.3, 340., 380.));
        output->queue_width = CLAMP(preferred, queue_min, maximum);
    }
    if (input->navigation_visible) {
        output->navigation_max = MAX(navigation_min,
            MIN(MAX(320., navigation_min), total - centre - output->queue_width));
        gdouble preferred = preferred_width(input->navigation_preferred, navigation_min);
        output->navigation_width = CLAMP(preferred, navigation_min, output->navigation_max);
    }
    if (input->queue_docked)
        output->queue_max = MAX(queue_min,
            MIN(MAX(560., queue_min), total - centre - output->navigation_width));
    output->centre_width = remaining_width(total, output->navigation_width, output->queue_width);
}
