#include "equaliser_response.h"
#include <math.h>

/* equalizer-10bands uses arithmetic midpoints of logarithmically spaced
 * edges, not the rounded labels. Match the frequency and bandwidth limits
 * in gst-plugins-good/gst/equalizer/gstiirequalizer.c. */
GeezerEqResponse geezer_equaliser_response(const double *gains, int rate)
{
    GeezerEqResponse r = { .rate = rate, .step = pow(GEEZER_EQ_MAX_HZ / GEEZER_EQ_MIN_HZ, 1.0 / GEEZER_EQ_BANDS) };
    double low = GEEZER_EQ_MIN_HZ;
    for (guint i = 0; i < GEEZER_EQ_BANDS; i++, low *= r.step) {
        if (!gains[i]) continue;
        double high = low * r.step, width = (high - low) / rate;
        r.filters[r.count++] = (GeezerEqFilter){
            .a = pow(10, gains[i] / 40),
            .cosine = cos(G_PI * MIN((high + low) / rate, 1.0)),
            .alpha = tan(width >= 0.5 ? (G_PI - 1e-8) / 2 : G_PI * width),
            .shelf = i == 0 ? 1 : i == GEEZER_EQ_BANDS - 1 ? -1 : 0
        };
    }
    return r;
}

static double square(double x) { return x * x; }

/* Evaluate each biquad on the unit circle. Cancelling the common phase
 * leaves real and imaginary parts whose squared magnitudes multiply. */
double geezer_equaliser_db(const GeezerEqResponse *r, double hz)
{
    double angle = 2 * G_PI * hz / r->rate, x = cos(angle), s = sin(angle), power = 1;
    for (guint i = 0; i < r->count; i++) {
        const GeezerEqFilter *b = &r->filters[i];
        double a = b->a, c = b->cosine, t = b->alpha * s;
        if (b->shelf) {
            double u = (a + 1) * (x - c), v = b->shelf * (a - 1) * (1 - c * x);
            double d = 4 * a * square(t);
            power *= square(a) * (square(u + v) + d) / (square(u - v) + d);
        } else {
            double base = square(x - c);
            power *= (base + square(a * t)) / (base + square(t / a));
        }
    }
    return 10 * log10(power);
}
