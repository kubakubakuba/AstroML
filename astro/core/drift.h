/* SPDX-License-Identifier: GPL-2.0-only */
/* Tracking drift between two solved frames taken with the tracker running. */
#ifndef ASTRO_DRIFT_H
#define ASTRO_DRIFT_H

#include <stdint.h>
#include "wcs.h"

typedef struct {
    uint32_t moved;       /* sky under the frame centre moved, 1e-4 degree */
    int32_t ra_rate_x10;  /* on-sky RA drift, 0.1 arcsec/min, + east: tracking speed */
    int32_t dec_rate_x10; /* Dec drift, 0.1 arcsec/min, + north: polar alignment */
    int32_t rate_x10;     /* total, 0.1 arcsec/min */
    int32_t scale_x100;   /* full-size photo pixel, 0.01 arcsec */
    int32_t pixels_per_min_x10;
    int32_t seconds_per_pixel; /* longest exposure keeping drift under one photo pixel */
} astro_drift;

/* A perfectly aligned tracker at the right speed keeps the same sky under the centre.
 * photo_width_px turns arcseconds into full-size photo pixels. Returns 0 for elapsed <= 0 or
 * a degenerate solution. Drift is assumed linear: measure over a few minutes. */
int astro_drift_measure(const astro_wcs *reference, const astro_wcs *now, int width, int height,
                        int32_t elapsed_s, int photo_width_px, astro_drift *out);

#endif
