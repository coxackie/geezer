#ifndef GEEZER_EQUALISER_RESPONSE_H
#define GEEZER_EQUALISER_RESPONSE_H

#include "config.h"

#define GEEZER_EQ_MIN_HZ 20.0
#define GEEZER_EQ_MAX_HZ 20000.0

typedef struct {
    double a, cosine, alpha;
    int shelf; /* +1 low, 0 peak, −1 high */
} GeezerEqFilter;

typedef struct {
    double rate, step;
    guint count;
    GeezerEqFilter filters[GEEZER_EQ_BANDS];
} GeezerEqResponse;

GeezerEqResponse geezer_equaliser_response(const double *gains, int rate);
double geezer_equaliser_db(const GeezerEqResponse *response, double hz);

#endif
