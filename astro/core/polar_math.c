/* SPDX-License-Identifier: GPL-2.0-only */
/* Polar alignment geometry: rotation axis from two solutions, error against the pole. */
#include "polar_math.h"
#include "astro_time.h"
#include "fixed_math.h"
#include "sphere.h"

#define SAMPLES 4

static int64_t abs64(int64_t x)
{
    return x < 0 ? -x : x;
}

/* Cross product of two small difference vectors without losing their low bits: halve the
 * components (|d| <= 2 in Q30) so the raw products and their difference fit in int64. */
static astro_vec3 halved(astro_vec3 v)
{
    astro_vec3 h = {v.x / 2, v.y / 2, v.z / 2};
    return h;
}

static astro_vec3 cross_raw(astro_vec3 a, astro_vec3 b)
{
    astro_vec3 c;
    a = halved(a);
    b = halved(b);
    c.x = a.y * b.z - a.z * b.y;
    c.y = a.z * b.x - a.x * b.z;
    c.z = a.x * b.y - a.y * b.x;
    return c;
}

static int64_t dot_raw_sign(astro_vec3 a, astro_vec3 b)
{
    /* Only the sign is used; scale both down so the products cannot overflow. */
    while (abs64(a.x) > (1LL << 30) || abs64(a.y) > (1LL << 30) || abs64(a.z) > (1LL << 30)) {
        a.x /= 2;
        a.y /= 2;
        a.z /= 2;
    }
    return a.x * (b.x >> 1) + a.y * (b.y >> 1) + a.z * (b.z >> 1);
}

static astro_vec3 normalized(astro_vec3 v)
{
    uint32_t ra;
    int32_t dec;
    astro_vec_to_radec(v, &ra, &dec);
    return astro_vec_from_radec(ra, dec);
}

static int sample_pixels(const astro_wcs *wcs, int width, int height, astro_vec3 out[SAMPLES])
{
    for (int i = 0; i < SAMPLES; i++) {
        int32_t x_q4 = (i & 1 ? 3 * width : width) * 4; /* quarter points, Q4 */
        int32_t y_q4 = (i & 2 ? 3 * height : height) * 4;
        uint32_t ra;
        int32_t dec;
        if (!astro_wcs_unproject(wcs, x_q4, y_q4, &ra, &dec)) {
            return 0;
        }
        out[i] = astro_vec_from_radec(ra, dec);
    }
    return 1;
}

/* v without its component along the unit vector axis. */
static astro_vec3 perpendicular(astro_vec3 v, astro_vec3 axis)
{
    int64_t along = astro_vec_dot(v, axis);
    astro_vec3 p = {v.x - ((along * axis.x) >> 30), v.y - ((along * axis.y) >> 30),
                    v.z - ((along * axis.z) >> 30)};
    return p;
}

/* Signed angle of the rotation about `axis` that takes `from` to `to`. */
static int32_t rotation_about(astro_vec3 axis, astro_vec3 from, astro_vec3 to)
{
    astro_vec3 a = perpendicular(from, axis);
    astro_vec3 b = perpendicular(to, axis);
    int64_t sine = astro_vec_dot(astro_vec_cross(a, b), axis);
    int64_t cosine = astro_vec_dot(a, b);
    return astro_atan2(sine, cosine);
}

astro_polar_status astro_polar_find_axis(const astro_wcs *first, const astro_wcs *second, int width,
                                         int height, astro_polar_axis *out)
{
    astro_vec3 before[SAMPLES], after[SAMPLES], moved[SAMPLES];
    astro_vec3 axis = {0, 0, 0};
    uint32_t centre_ra;
    int32_t centre_dec;

    if (!sample_pixels(first, width, height, before) ||
        !sample_pixels(second, width, height, after) ||
        !astro_wcs_unproject(first, width * 8, height * 8, &centre_ra, &centre_dec)) {
        return ASTRO_POLAR_BAD_SOLUTION;
    }
    for (int i = 0; i < SAMPLES; i++) {
        moved[i] = astro_vec_sub(after[i], before[i]);
    }

    /* Sum the cross products of all displacement pairs, oriented towards the frame. */
    astro_vec3 centre = astro_vec_from_radec(centre_ra, centre_dec);
    for (int i = 0; i < SAMPLES; i++) {
        for (int j = i + 1; j < SAMPLES; j++) {
            astro_vec3 c = cross_raw(moved[i], moved[j]);
            int sign = dot_raw_sign(c, centre) < 0 ? -1 : 1;
            /* Scale down before summing so six terms cannot overflow. */
            axis.x += sign * (c.x / 8);
            axis.y += sign * (c.y / 8);
            axis.z += sign * (c.z / 8);
        }
    }
    if (!astro_vec_to_radec(axis, &out->axis_ra, &out->axis_dec)) {
        return ASTRO_POLAR_SMALL_ROTATION;
    }

    astro_vec3 unit_axis = normalized(axis);
    out->rotation = rotation_about(unit_axis, before[0], after[0]);
    int32_t magnitude = out->rotation < 0 ? -out->rotation : out->rotation;
    if (magnitude < ASTRO_POLAR_MIN_ROTATION) {
        return ASTRO_POLAR_SMALL_ROTATION;
    }
    if (!astro_wcs_project(second, out->axis_ra, out->axis_dec, &out->axis_x_q4, &out->axis_y_q4)) {
        return ASTRO_POLAR_AXIS_OFF_FRAME_FAR;
    }
    return ASTRO_POLAR_OK;
}

static int32_t wrap_signed(int64_t angle)
{
    angle %= ASTRO_FULL_CIRCLE;
    if (angle > ASTRO_HALF_CIRCLE) {
        angle -= ASTRO_FULL_CIRCLE;
    } else if (angle <= -ASTRO_HALF_CIRCLE) {
        angle += ASTRO_FULL_CIRCLE;
    }
    return (int32_t)angle;
}

astro_polar_status astro_polar_measure(const astro_wcs *current, int32_t axis_x_q4,
                                       int32_t axis_y_q4, const astro_site *site, int64_t seconds,
                                       astro_polar_error *out)
{
    uint32_t axis_ra, pole_ra;
    int32_t axis_dec, pole_dec;
    astro_horizontal axis_h, pole_h;
    int32_t sin_alt, cos_alt;

    if (!astro_wcs_unproject(current, axis_x_q4, axis_y_q4, &axis_ra, &axis_dec)) {
        return ASTRO_POLAR_BAD_SOLUTION;
    }
    astro_pole_of_date(seconds, site->latitude >= 0, &pole_ra, &pole_dec);
    out->separation = astro_separation(axis_ra, axis_dec, pole_ra, pole_dec);
    out->pole_projectable =
        astro_wcs_project(current, pole_ra, pole_dec, &out->pole_x_q4, &out->pole_y_q4);

    astro_altaz(site, seconds, axis_ra, axis_dec, &axis_h);
    astro_altaz(site, seconds, pole_ra, pole_dec, &pole_h);
    out->altitude_error = axis_h.altitude - pole_h.altitude;

    /* Azimuth difference is shortened by cos(altitude) to an on-sky angle. */
    int32_t azimuth = wrap_signed((int64_t)axis_h.azimuth - (int64_t)pole_h.azimuth);
    astro_sincos(pole_h.altitude, &sin_alt, &cos_alt);
    out->azimuth_error = (int32_t)(((int64_t)azimuth * cos_alt) >> 30);
    return ASTRO_POLAR_OK;
}

/* Image displacement (Q4) of a 1 degree step from p towards t (any length, not along p). */
static int step_q4(const astro_wcs *wcs, astro_vec3 p, astro_vec3 t, int32_t p_x, int32_t p_y,
                   int64_t step[2])
{
    int32_t s, c, x, y;
    uint32_t ra;
    int32_t dec;
    int64_t along = astro_vec_dot(t, p);
    astro_vec3 tangent = {t.x - ((along * p.x) >> 30), t.y - ((along * p.y) >> 30),
                          t.z - ((along * p.z) >> 30)};

    if (astro_vec_length(tangent) == 0) {
        return 0;
    }
    tangent = normalized(tangent);
    astro_sincos(10000, &s, &c);
    astro_vec3 q = {((p.x * c) >> 30) + ((tangent.x * s) >> 30),
                    ((p.y * c) >> 30) + ((tangent.y * s) >> 30),
                    ((p.z * c) >> 30) + ((tangent.z * s) >> 30)};
    if (!astro_vec_to_radec(q, &ra, &dec) || !astro_wcs_project(wcs, ra, dec, &x, &y)) {
        return 0;
    }
    step[0] = (int64_t)x - p_x;
    step[1] = (int64_t)y - p_y;
    return 1;
}

astro_polar_status astro_polar_plan_moves(const astro_wcs *current, int32_t axis_x_q4,
                                          int32_t axis_y_q4, const astro_site *site,
                                          int64_t seconds, const astro_polar_error *error,
                                          astro_polar_moves *out)
{
    int north = site->latitude >= 0;
    uint32_t pole_ra, zenith_ra;
    int32_t pole_dec, zenith_dec;
    int64_t up[2], right[2];

    out->raise = error->altitude_error < 0;
    out->turn_left = error->azimuth_error > 0; /* the axis sits right of the pole */
    out->toward_east = north ? !out->turn_left : out->turn_left;
    out->has_elbow = 0;
    if (!error->pole_projectable) {
        return ASTRO_POLAR_OK;
    }

    astro_pole_of_date(seconds, north, &pole_ra, &pole_dec);
    astro_precess_to_j2000(seconds, astro_local_sidereal_time(site, seconds), site->latitude,
                           &zenith_ra, &zenith_dec);
    astro_vec3 pole = astro_vec_from_radec(pole_ra, pole_dec);
    astro_vec3 zenith = astro_vec_from_radec(zenith_ra, zenith_dec);
    /* pole x zenith points along the horizon towards growing azimuth: to the right. */
    astro_vec3 rightward = astro_vec_cross(pole, zenith);
    if (!step_q4(current, pole, zenith, error->pole_x_q4, error->pole_y_q4, up) ||
        !step_q4(current, pole, rightward, error->pole_x_q4, error->pole_y_q4, right)) {
        return ASTRO_POLAR_OK;
    }

    /* pole - axis = a * up + b * right; the altitude move removes a * up. */
    int64_t det = up[0] * right[1] - up[1] * right[0];
    if (det == 0) {
        return ASTRO_POLAR_OK;
    }
    int64_t dx = (int64_t)error->pole_x_q4 - axis_x_q4;
    int64_t dy = (int64_t)error->pole_y_q4 - axis_y_q4;
    int64_t a_det = dx * right[1] - dy * right[0];
    out->elbow_x_q4 = error->pole_x_q4 - (int32_t)(up[0] * a_det / det);
    out->elbow_y_q4 = error->pole_y_q4 - (int32_t)(up[1] * a_det / det);
    out->has_elbow = 1;
    return ASTRO_POLAR_OK;
}

static int ratio_not_greater(int64_t a_num, int64_t a_den, int64_t b_num, int64_t b_den)
{
    /* a_num / a_den <= b_num / b_den, all positive. */
    return a_num * b_den <= b_num * a_den;
}

astro_polar_status astro_polar_point_to_pole(const astro_wcs *current, int width, int height,
                                             int north, int64_t seconds, astro_pole_pointer *out)
{
    const int32_t centre_x = width * 8; /* Q4 */
    const int32_t centre_y = height * 8;
    const int32_t reach_x = centre_x - centre_x / 8; /* keep the tip 1/16 inside the edge */
    const int32_t reach_y = centre_y - centre_y / 8;
    uint32_t centre_ra, pole_ra;
    int32_t centre_dec, pole_dec, pole_x, pole_y;
    int64_t dx, dy;

    if (!astro_wcs_unproject(current, centre_x, centre_y, &centre_ra, &centre_dec)) {
        return ASTRO_POLAR_BAD_SOLUTION;
    }
    astro_pole_of_date(seconds, north, &pole_ra, &pole_dec);
    out->separation = astro_separation(centre_ra, centre_dec, pole_ra, pole_dec);

    if (astro_wcs_project(current, pole_ra, pole_dec, &pole_x, &pole_y)) {
        if (pole_x >= 0 && pole_y >= 0 && pole_x < width * 16 && pole_y < height * 16) {
            out->in_frame = 1;
            out->tip_x_q4 = pole_x;
            out->tip_y_q4 = pole_y;
            return ASTRO_POLAR_OK;
        }
        dx = (int64_t)pole_x - centre_x;
        dy = (int64_t)pole_y - centre_y;
    } else {
        /* Too far to project: the way to either pole from the centre is the local north. */
        int32_t north_q4[2], east_q4[2];
        if (!astro_wcs_axes(current, centre_ra, centre_dec, north_q4, east_q4)) {
            return ASTRO_POLAR_BAD_SOLUTION;
        }
        dx = north ? north_q4[0] : -north_q4[0];
        dy = north ? north_q4[1] : -north_q4[1];
    }
    out->in_frame = 0;
    if (dx == 0 && dy == 0) {
        return ASTRO_POLAR_BAD_SOLUTION;
    }

    /* Scale (dx, dy) by the smaller of reach_x / |dx| and reach_y / |dy|. */
    int64_t adx = abs64(dx), ady = abs64(dy);
    int64_t num, den;
    if (ady == 0 || (adx != 0 && ratio_not_greater(reach_x, adx, reach_y, ady))) {
        num = reach_x;
        den = adx;
    } else {
        num = reach_y;
        den = ady;
    }
    out->tip_x_q4 = centre_x + (int32_t)(dx * num / den);
    out->tip_y_q4 = centre_y + (int32_t)(dy * num / den);
    return ASTRO_POLAR_OK;
}
