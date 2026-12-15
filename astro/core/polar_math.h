/* SPDX-License-Identifier: GPL-2.0-only */
/* Mount RA-axis direction from two plate solutions, and its error against the pole. */
#ifndef ASTRO_POLAR_MATH_H
#define ASTRO_POLAR_MATH_H

#include <stdint.h>
#include "altaz.h"
#include "wcs.h"

/* Rotations smaller than this give a poorly conditioned axis. */
#define ASTRO_POLAR_MIN_ROTATION 150000 /* 15 degrees, 1e-4 degree */

typedef enum {
    ASTRO_POLAR_OK = 0,
    ASTRO_POLAR_SMALL_ROTATION, /* rotate the RA axis further between the two frames */
    ASTRO_POLAR_BAD_SOLUTION,
    ASTRO_POLAR_AXIS_OFF_FRAME_FAR /* axis > ~78 degrees from the image: not near a pole */
} astro_polar_status;

typedef struct {
    uint32_t axis_ra; /* J2000, 1e-4 degree */
    int32_t axis_dec;
    int32_t rotation;  /* 1e-4 degree between the two frames */
    int32_t axis_x_q4; /* the axis' fixed pixel in the image (may lie outside it) */
    int32_t axis_y_q4;
} astro_polar_axis;

/*
 * The camera turns rigidly about the mount axis, so the sky point seen at any pixel moves
 * on a circle around that axis: its displacement between the two frames is perpendicular
 * to the axis. The cross product of two displacements is therefore the axis direction,
 * exactly, whatever the lens projection.
 */
astro_polar_status astro_polar_find_axis(const astro_wcs *first, const astro_wcs *second, int width,
                                         int height, astro_polar_axis *out);

typedef struct {
    uint32_t separation;    /* axis to pole, 1e-4 degree */
    int32_t altitude_error; /* axis altitude minus pole altitude: positive means lower it */
    int32_t azimuth_error;  /* on-sky azimuth offset: positive means move the axis west */
    int32_t pole_x_q4;      /* where the true pole is in the current image */
    int32_t pole_y_q4;
    int pole_projectable;
} astro_polar_error;

/* Error of a known axis pixel against the celestial pole of date, using the current
 * solution (live adjustment re-solves and calls this with the same axis pixel). */
astro_polar_status astro_polar_measure(const astro_wcs *current, int32_t axis_x_q4,
                                       int32_t axis_y_q4, const astro_site *site,
                                       int64_t seconds_since_j2000, astro_polar_error *out);

/*
 * Which way to turn the knobs, and the arrow split into the two knob moves. Facing the pole
 * (standing behind the mount), azimuth always grows to the right, so "left"/"right" mean the
 * same at either pole; in compass terms, left is west in the north and east in the south.
 *
 * The reticle (axis pixel) stays put while the knobs move the mount; the pole circle moves.
 * The altitude knob slides it along the image direction of the zenith, the azimuth knob along
 * the horizon. The elbow is where the pole lands after the altitude move alone, so the screen
 * can draw circle -> elbow (altitude) -> reticle (azimuth), each leg shrinking with its knob.
 */
typedef struct {
    int raise;       /* 1: raise the axis, 0: lower it */
    int turn_left;   /* 1: turn the axis left, 0: right (facing the pole) */
    int toward_east; /* the same azimuth move in compass terms */
    int has_elbow;   /* 0 when the pole is not projectable or the directions degenerate */
    int32_t elbow_x_q4;
    int32_t elbow_y_q4;
} astro_polar_moves;

/* From a successful astro_polar_measure with the same arguments. */
astro_polar_status astro_polar_plan_moves(const astro_wcs *current, int32_t axis_x_q4,
                                          int32_t axis_y_q4, const astro_site *site,
                                          int64_t seconds_since_j2000,
                                          const astro_polar_error *error, astro_polar_moves *out);

typedef struct {
    uint32_t separation; /* frame centre to the pole, 1e-4 degree */
    int in_frame;        /* the pole falls inside the image */
    int32_t tip_x_q4;    /* the pole if in frame, else the image edge in its direction */
    int32_t tip_y_q4;
} astro_pole_pointer;

/*
 * Where the celestial pole of date (north != 0: north, else south) lies from the centre of
 * a solved frame, for aiming the camera before frame A. The south pole has no bright star
 * near it (sigma Octantis is magnitude 5.4), so the arrow is the practical way to find it.
 * Off the frame, the tip follows the great circle towards the pole, kept inside the image.
 */
astro_polar_status astro_polar_point_to_pole(const astro_wcs *current, int width, int height,
                                             int north, int64_t seconds_since_j2000,
                                             astro_pole_pointer *out);

#endif
