/* SPDX-License-Identifier: GPL-2.0-only */
/* Polar alignment (either pole): find the pole, two solves around the RA axis, then alt/az
 * adjustment, from Live View or, for skies too faint for it, from photos. */
#ifndef ASTRO_POLAR_H
#define ASTRO_POLAR_H

/* Worker: live loop with an arrow from the frame centre to the pole (step 0). */
void astro_polar_find(void);

/* Worker: solve frame A (second == 0) or frame B and compute the mount axis. */
void astro_polar_capture(int second);

/* Worker: live loop showing the axis-to-pole arrow and the knob corrections. */
void astro_polar_adjust(void);

/* Worker: live loop measuring tracking drift (RA: tracker speed, Dec: polar error). */
void astro_polar_drift(void);

/* Key hook while a photo/replay step waits: SET takes the next frame, Q stops. Returns 0 when
 * it used the key, as a module key handler does. */
int astro_polar_key(unsigned int key);

/* Developer: A, B, Find and Adjust read ML/ASTRO/POLARA.PGM / POLARB.PGM instead of Live
 * View, once each (QEMU has no sensor). Not saved: off after every restart. */
extern int astro_polar_replay;

/* Menu readouts. */
int astro_polar_step(void); /* 0 nothing, 1 A captured, 2 axis known */
const char *astro_polar_summary(void);

#endif
