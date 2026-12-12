/* SPDX-License-Identifier: GPL-2.0-only */
/* Tracking drift from the sky position under the frame centre in two solutions. */
#include "drift.h"
#include "fixed_math.h"

#define MAX_SECONDS_PER_PIXEL 3600

static int32_t wrap_signed(int32_t angle)
{
    if (angle > ASTRO_HALF_CIRCLE) {
        angle -= ASTRO_FULL_CIRCLE;
    } else if (angle <= -ASTRO_HALF_CIRCLE) {
        angle += ASTRO_FULL_CIRCLE;
    }
    return angle;
}

/* a / b rounded to nearest, b > 0. */
static int64_t div_round(int64_t a, int64_t b)
{
    return a >= 0 ? (a + b / 2) / b : -((-a + b / 2) / b);
}

/* 1e-4 degree over elapsed seconds -> 0.1 arcsec per minute: * 0.36 * 10 * 60. */
static int32_t rate_x10(int64_t angle, int32_t elapsed_s)
{
    return (int32_t)div_round(angle * 216, elapsed_s);
}

int astro_drift_measure(const astro_wcs *reference, const astro_wcs *now, int width, int height,
                        int32_t elapsed_s, int photo_width_px, astro_drift *out)
{
    uint32_t ra0, ra1;
    int32_t dec0, dec1, sin_d, cos_d;
    int fov_cdeg = astro_wcs_fov_cdeg(now, width, height);

    if (elapsed_s <= 0 || photo_width_px <= 0 || fov_cdeg <= 0 ||
        !astro_wcs_unproject(reference, width * 8, height * 8, &ra0, &dec0) ||
        !astro_wcs_unproject(now, width * 8, height * 8, &ra1, &dec1)) {
        return 0;
    }
    out->moved = astro_separation(ra0, dec0, ra1, dec1);
    astro_sincos(dec0, &sin_d, &cos_d);
    int64_t ra_on_sky = ((int64_t)wrap_signed((int32_t)ra1 - (int32_t)ra0) * cos_d) >> 30;
    out->ra_rate_x10 = rate_x10(ra_on_sky, elapsed_s);
    out->dec_rate_x10 = rate_x10(dec1 - dec0, elapsed_s);
    out->rate_x10 = rate_x10(out->moved, elapsed_s);

    out->scale_x100 = (int32_t)div_round((int64_t)fov_cdeg * 3600, photo_width_px);
    if (out->scale_x100 < 1) {
        out->scale_x100 = 1;
    }
    out->pixels_per_min_x10 = (int32_t)div_round((int64_t)out->rate_x10 * 100, out->scale_x100);
    /* elapsed * scale / moved, with moved in arcsec = 0.36 * moved(1e-4 deg). */
    int64_t limit = out->moved
                        ? div_round((int64_t)elapsed_s * out->scale_x100, 36 * (int64_t)out->moved)
                        : MAX_SECONDS_PER_PIXEL;
    out->seconds_per_pixel =
        (int32_t)(limit > MAX_SECONDS_PER_PIXEL ? MAX_SECONDS_PER_PIXEL : limit);
    return 1;
}
