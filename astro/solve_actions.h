/* SPDX-License-Identifier: GPL-2.0-only */
/* One-shot solves started from the menu, and the last result for the menu readout. */
#ifndef ASTRO_SOLVE_ACTIONS_H
#define ASTRO_SOLVE_ACTIONS_H

#include "solve.h"

typedef enum {
    ASTRO_SOLVE_FROM_LIVEVIEW = 0, /* after a 3 s settling delay */
    ASTRO_SOLVE_FROM_FILE,         /* the selected test PGM */
    ASTRO_SOLVE_FROM_LAST_PHOTO,   /* the newest photo, from playback */
    ASTRO_SOLVE_FROM_NEW_PHOTO     /* one photo with the camera's settings, then as above */
} astro_solve_source;

/* Worker: capture from `source`, solve, show the annotated result full screen. */
void astro_run_solve(astro_solve_source source);

/* The most recent successful solution (valid == 0 before the first one). */
const astro_solve_result *astro_last_solution(void);
void astro_remember_solution(const astro_solve_result *result);

#endif
