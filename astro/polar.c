/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The camera rides on the RA axis, so the axis stays at one fixed pixel while the alt/az
 * knobs move the whole mount. Find that pixel once from two frames, then keep re-solving
 * and show where the true pole is relative to it. Works for either pole: the hemisphere
 * comes from the location, or without one from the sky the camera points at. An optional
 * first step points the way to the pole, which matters in the south (Octans is faint), and a
 * last one measures the tracking drift that is left.
 *
 * Refraction needs no correction here: the solver maps each pixel to the catalogue position
 * of the star seen there, so an axis reported on the pole physically points at the refracted
 * pole, where the stars near it appear to turn (tests/test_polar.py).
 */
#include <dryos.h>
#include <bmp.h>
#include <notify_box.h>
#include "core/drift.h"
#include "core/polar_math.h"
#include "camera.h"
#include "capture.h"
#include "draw.h"
#include "live.h"
#include "location.h"
#include "polar.h"
#include "solve_actions.h"
#include "state.h"
#include "worker.h"

#define SETTLE_MS       2000
#define SOLVE_BUDGET_MS 30000
#define NOTIFY_MS       5000
#define HUD_TEXT        96
#define GOOD_ENOUGH     50 /* 1e-4 degree: 18 arcsec */
#define DRIFT_MIN_S     30 /* shorter baselines are dominated by solve noise */

/* Replay frames, written by `astroml fixtures polar`. */
#define REPLAY_A "POLARA.PGM"
#define REPLAY_B "POLARB.PGM"

int astro_polar_replay;

static struct {
    int step;
    astro_wcs first;
    astro_polar_axis axis;
    char summary[64];
    char text[HUD_TEXT]; /* the last HUD line, repeated in a NotifyBox when replaying */
    int arrow_drawn;
    int32_t arrow[4]; /* arrow start and end pixels last drawn, Q4 */
} polar;

static struct {
    int have_reference;
    astro_wcs reference;
    int64_t reference_time;
    char result[64]; /* the latest measurement, kept as the status when the check stops */
} drift;

/* The pole to align on: the site's hemisphere, else the one the camera points into. */
static int north_hemisphere(int32_t pointing_dec)
{
    astro_site site;
    if (astro_location_site(&site)) {
        return site.latitude >= 0;
    }
    return pointing_dec >= 0;
}

static const char *pole_name(int north)
{
    return north ? "NCP" : "SCP";
}

int astro_polar_step(void)
{
    return polar.step;
}

const char *astro_polar_summary(void)
{
    return polar.summary;
}

static void show(int color)
{
    astro_hud(polar.text, color);
}

/* Live View after a settling delay, or the replay file. */
static int capture_and_solve(astro_solve_result *result, const char *replay_file)
{
    uint8_t *image = astro_image();

    if (astro_polar_replay) {
        if (!astro_capture_pgm(image, replay_file)) {
            return 0; /* status set by the reader */
        }
    } else {
        if (!astro_liveview_ready()) {
            astro_set_status("Use 1x photo Live View");
            return 0;
        }
        for (int waited = 0; waited < SETTLE_MS; waited += 100) {
            if (astro_cancel_requested()) {
                return 0;
            }
            msleep(100);
        }
        if (!astro_capture_display(image)) {
            astro_set_status("No Live View image");
            return 0;
        }
    }
    astro_solve_status status = astro_solve_frame(image, SOLVE_BUDGET_MS, result);
    astro_solve_release();
    if (status != ASTRO_SOLVE_OK) {
        astro_set_status("%s", astro_solve_status_text(status));
        return 0;
    }
    astro_remember_solution(result);
    return 1;
}

static const char *axis_problem(astro_polar_status status)
{
    switch (status) {
        case ASTRO_POLAR_SMALL_ROTATION:
            return "Rotate the RA axis more (30-90 deg)";
        case ASTRO_POLAR_AXIS_OFF_FRAME_FAR:
            return "Axis far from the frame: use 0. Find the pole";
        default:
            return "Bad solution, capture again";
    }
}

/* The site, or without one only the hemisphere the axis points into (sign of latitude). */
static int site_or_hemisphere(astro_site *site)
{
    if (astro_location_site(site)) {
        return 1;
    }
    site->latitude = polar.axis.axis_dec >= 0 ? 1 : -1;
    site->longitude = 0;
    return 0;
}

void astro_polar_capture(int second)
{
    astro_solve_result result;

    if (second && polar.step < 1) {
        astro_set_status("Capture frame A first");
    } else if (capture_and_solve(&result, second ? REPLAY_B : REPLAY_A)) {
        if (!second) {
            polar.first = result.sky.wcs;
            polar.step = 1;
            astro_set_status("A solved. Rotate RA 30-90 deg, then capture B");
        } else {
            astro_polar_status status = astro_polar_find_axis(
                &polar.first, &result.sky.wcs, ASTRO_IMAGE_WIDTH, ASTRO_IMAGE_HEIGHT, &polar.axis);
            if (status == ASTRO_POLAR_OK) {
                astro_polar_error error;
                astro_site site;
                int turned =
                    (int)((polar.axis.rotation < 0 ? -polar.axis.rotation : polar.axis.rotation) /
                          10000);
                site_or_hemisphere(&site);
                polar.step = 2;
                /* Doubles as the check after adjusting: repeat A and B to read what is left. */
                if (astro_polar_measure(&result.sky.wcs, polar.axis.axis_x_q4, polar.axis.axis_y_q4,
                                        &site, astro_now_utc(), &error) == ASTRO_POLAR_OK) {
                    snprintf(polar.summary, sizeof(polar.summary), "Axis %d.%02d deg off (%d deg)",
                             (int)(error.separation / 10000), (int)(error.separation / 100 % 100),
                             turned);
                } else {
                    snprintf(polar.summary, sizeof(polar.summary), "Axis found (%d deg)", turned);
                }
                astro_set_status("%s. Now: Adjust", polar.summary);
            } else {
                astro_set_status("%s", axis_problem(status));
            }
        }
    }
    NotifyBox(NOTIFY_MS, "Polar: %s", astro_status());
}

/* "Alt: lower 0.25  Az: move west 0.10  (0.27 deg off)". */
static void correction_text(const astro_polar_error *e, int have_site, char *out, int size)
{
    int alt = e->altitude_error < 0 ? -e->altitude_error : e->altitude_error;
    int az = e->azimuth_error < 0 ? -e->azimuth_error : e->azimuth_error;
    int off = (int)e->separation;

    if (e->separation < GOOD_ENOUGH) {
        snprintf(out, size, "ALIGNED (%d arcsec)   %s: stop", off * 36 / 100, astro_q_key());
    } else if (!have_site) {
        snprintf(out, size, "%d.%02d deg off: move to the circle  (set location)", off / 10000,
                 off / 100 % 100);
    } else {
        snprintf(out, size, "Alt: %s %d.%02d  Az: %s %d.%02d  (%d.%02d off)",
                 e->altitude_error > 0 ? "lower" : "raise", alt / 10000, alt / 100 % 100,
                 e->azimuth_error > 0 ? "west" : "east", az / 10000, az / 100 % 100, off / 10000,
                 off / 100 % 100);
    }
}

static void paint_arrow(int color)
{
    astro_draw_arrow(&astro_liveview_map, polar.arrow[0], polar.arrow[1], polar.arrow[2],
                     polar.arrow[3], color);
}

/* Erases the previous arrow, then draws one from (x, y) to (to_x, to_y) if `show_it`.
 * Call under BMP_LOCK. */
static void replace_arrow(int show_it, int32_t x, int32_t y, int32_t to_x, int32_t to_y)
{
    if (polar.arrow_drawn) {
        paint_arrow(COLOR_EMPTY);
    }
    polar.arrow_drawn = show_it;
    if (show_it) {
        polar.arrow[0] = x;
        polar.arrow[1] = y;
        polar.arrow[2] = to_x;
        polar.arrow[3] = to_y;
        paint_arrow(COLOR_CYAN);
    }
}

static void erase_arrow(void)
{
    if (polar.arrow_drawn) {
        BMP_LOCK(paint_arrow(COLOR_EMPTY));
    }
    polar.arrow_drawn = 0;
}

/* Live View: call on_frame until Q. Replay: solve the file once and hold the result. */
static void run(astro_live_frame_fn on_frame, const char *replay_file, const char *name)
{
    astro_live_stats stats = {0, 0};

    polar.arrow_drawn = 0;
    polar.text[0] = 0;
    if (astro_polar_replay) {
        astro_solve_result result;
        if (!capture_and_solve(&result, replay_file)) {
            NotifyBox(NOTIFY_MS, "Polar: %s", astro_status());
            return;
        }
        on_frame(NULL, ASTRO_SOLVE_OK, &result);
        astro_set_status("%s", polar.text);
        NotifyBox(NOTIFY_MS, "%s", polar.text);
        msleep(NOTIFY_MS);
        erase_arrow();
        return;
    }
    if (!astro_liveview_ready()) {
        astro_set_status("Use 1x photo Live View");
        NotifyBox(NOTIFY_MS, "Polar: %s", astro_status());
        return;
    }
    astro_live_loop(on_frame, NULL, &stats);
    erase_arrow();
    astro_set_status("%s stopped: %d/%d frames solved", name, stats.solved, stats.frames);
}

static void adjust_frame(void *unused, astro_solve_status status, const astro_solve_result *result)
{
    astro_polar_error error;
    astro_site site;

    if (status != ASTRO_SOLVE_OK) {
        snprintf(polar.text, sizeof(polar.text), "%s   %s: stop", astro_solve_status_text(status),
                 astro_q_key());
        show(COLOR_WHITE);
        return;
    }
    int have_site = site_or_hemisphere(&site);
    if (astro_polar_measure(&result->sky.wcs, polar.axis.axis_x_q4, polar.axis.axis_y_q4, &site,
                            astro_now_utc(), &error) != ASTRO_POLAR_OK) {
        snprintf(polar.text, sizeof(polar.text), "Axis outside the solved field   %s: stop",
                 astro_q_key());
        show(COLOR_WHITE);
        return;
    }
    BMP_LOCK(replace_arrow(error.pole_projectable, polar.axis.axis_x_q4, polar.axis.axis_y_q4,
                           error.pole_x_q4, error.pole_y_q4));
    correction_text(&error, have_site, polar.text, sizeof(polar.text));
    show(error.separation < GOOD_ENOUGH ? COLOR_GREEN1 : COLOR_YELLOW);
}

void astro_polar_adjust(void)
{
    if (polar.step < 2) {
        astro_set_status("Capture A and B first");
        return;
    }
    run(adjust_frame, REPLAY_B, "Adjust");
}

/* "  (alt 34 due S)" from the location: the pole's altitude is the latitude. */
static void append_aim(char *text, int size, int north)
{
    astro_site site;
    int used = (int)strlen(text);

    if (astro_location_site(&site)) {
        int32_t lat = site.latitude < 0 ? -site.latitude : site.latitude;
        snprintf(text + used, size - used, "  (alt %d due %s)", (int)((lat + 5000) / 10000),
                 north ? "N" : "S");
    }
}

static void find_frame(void *unused, astro_solve_status status, const astro_solve_result *result)
{
    astro_pole_pointer pointer;

    if (status != ASTRO_SOLVE_OK) {
        snprintf(polar.text, sizeof(polar.text), "%s: aim at the pole region   %s: stop",
                 astro_solve_status_text(status), astro_q_key());
        show(COLOR_WHITE);
        return;
    }
    astro_remember_solution(result);
    int north = north_hemisphere(result->sky.dec);
    if (astro_polar_point_to_pole(&result->sky.wcs, ASTRO_IMAGE_WIDTH, ASTRO_IMAGE_HEIGHT, north,
                                  astro_now_utc(), &pointer) != ASTRO_POLAR_OK) {
        snprintf(polar.text, sizeof(polar.text), "Bad solution   %s: stop", astro_q_key());
        show(COLOR_WHITE);
        return;
    }

    /* From the frame centre (Q4) to the pole, or towards it. */
    BMP_LOCK(replace_arrow(1, ASTRO_IMAGE_WIDTH * 8, ASTRO_IMAGE_HEIGHT * 8, pointer.tip_x_q4,
                           pointer.tip_y_q4));
    if (pointer.in_frame) {
        snprintf(polar.text, sizeof(polar.text), "%s in frame (%d.%d deg): Capture A   %s: stop",
                 pole_name(north), (int)(pointer.separation / 10000),
                 (int)(pointer.separation / 1000 % 10), astro_q_key());
    } else {
        snprintf(polar.text, sizeof(polar.text), "%s %d deg away: follow arrow", pole_name(north),
                 (int)((pointer.separation + 5000) / 10000));
        append_aim(polar.text, sizeof(polar.text), north);
    }
    show(pointer.in_frame ? COLOR_GREEN1 : COLOR_YELLOW);
}

void astro_polar_find(void)
{
    run(find_frame, REPLAY_A, "Find pole");
}

/* "+3.6" from tenths. */
static void tenths(char *out, int size, int32_t value, int with_sign)
{
    int32_t magnitude = value < 0 ? -value : value;
    snprintf(out, size, "%s%d.%d", value < 0 ? "-" : (with_sign ? "+" : ""), (int)(magnitude / 10),
             (int)(magnitude % 10));
}

static void drift_frame(void *unused, astro_solve_status status, const astro_solve_result *result)
{
    astro_drift d;
    char total[12], ra[12], dec[12];
    int64_t now = astro_now_utc();

    if (status != ASTRO_SOLVE_OK) {
        snprintf(polar.text, sizeof(polar.text), "%s   %s: stop", astro_solve_status_text(status),
                 astro_q_key());
        show(COLOR_WHITE);
        return;
    }
    if (!drift.have_reference) {
        drift.reference = result->sky.wcs;
        drift.reference_time = now;
        drift.have_reference = 1;
    }
    int32_t elapsed = (int32_t)(now - drift.reference_time);
    if (elapsed < DRIFT_MIN_S) {
        snprintf(polar.text, sizeof(polar.text), "Drift: tracking on, measuring %d s...   %s: stop",
                 (int)elapsed, astro_q_key());
        show(COLOR_WHITE);
        return;
    }
    if (!astro_drift_measure(&drift.reference, &result->sky.wcs, ASTRO_IMAGE_WIDTH,
                             ASTRO_IMAGE_HEIGHT, elapsed, astro_image_width_px(), &d)) {
        snprintf(polar.text, sizeof(polar.text), "Bad solution   %s: stop", astro_q_key());
        show(COLOR_WHITE);
        return;
    }
    tenths(total, sizeof(total), d.rate_x10, 0);
    tenths(ra, sizeof(ra), d.ra_rate_x10, 1);
    tenths(dec, sizeof(dec), d.dec_rate_x10, 1);
    /* Dec drift comes from polar error, RA drift from the tracker's speed. */
    snprintf(polar.text, sizeof(polar.text), "%s\"/min RA%s Dec%s  1px:%ds  %dm%02ds", total, ra,
             dec, (int)d.seconds_per_pixel, (int)(elapsed / 60), (int)(elapsed % 60));
    snprintf(drift.result, sizeof(drift.result), "Drift %s\"/min (RA%s Dec%s), 1 px in %d s", total,
             ra, dec, (int)d.seconds_per_pixel);
    show(COLOR_GREEN1);
}

void astro_polar_drift(void)
{
    if (astro_polar_replay) {
        astro_set_status("Drift check needs Live View (turn off Polar replay)");
        NotifyBox(NOTIFY_MS, "Polar: %s", astro_status());
        return;
    }
    drift.have_reference = 0;
    drift.result[0] = 0;
    run(drift_frame, NULL, "Drift check");
    if (drift.result[0]) {
        astro_set_status("%s", drift.result);
    }
}
