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
#include <menu.h>
#include <module.h>
#include <notify_box.h>
#include "core/drift.h"
#include "core/polar_math.h"
#include "camera.h"
#include "capture.h"
#include "draw.h"
#include "live.h"
#include "location.h"
#include "polar.h"
#include "result_view.h"
#include "sdcard.h"
#include "solve_actions.h"
#include "state.h"
#include "worker.h"

#define SETTLE_MS       2000
#define SOLVE_BUDGET_MS 30000
#define NOTIFY_MS       5000
#define HUD_TEXT        96
#define GOOD_ENOUGH     50   /* 1e-4 degree: 18 arcsec */
#define DRIFT_MIN_S     30   /* shorter baselines are dominated by solve noise */
#define DRIFT_PHOTO_MS  5000 /* the drift result stays on screen before the next photo */

/* Replay frames, written by `astroml fixtures polar`. */
#define REPLAY_A "POLARA.PGM"
#define REPLAY_B "POLARB.PGM"

int astro_polar_replay;

/* Where frames come from. The axis is a pixel position, so A, B, Adjust and Drift must all use
 * the same source: Live View and playback buffers need not crop the sensor alike. */
enum { SOURCE_LIVEVIEW = ASTRO_POLAR_LIVEVIEW, SOURCE_PHOTO = ASTRO_POLAR_PHOTO, SOURCE_REPLAY };

static struct {
    int step;
    int source;    /* of frame A */
    int first_fov; /* frame A's field width, centidegrees */
    astro_wcs first;
    astro_polar_axis axis;
    char summary[64];
    char text[HUD_TEXT]; /* the last HUD line; the caption of the replay screen */
    int text_color;
    volatile int session; /* photo/replay loop waiting for SET (next frame) or Q */
    volatile int next;
    int offscreen; /* replay: keep the arrow and text for the result screen, draw nothing */
    int guide_drawn;
    astro_polar_guide guide; /* last drawn, so it can be erased exactly */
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

static int current_source(void)
{
    if (astro_polar_replay) {
        return SOURCE_REPLAY;
    }
    return astro_cfg_polar_source == ASTRO_POLAR_PHOTO ? SOURCE_PHOTO : SOURCE_LIVEVIEW;
}

/* The axis from A and B only holds for frames from the same source. */
static int same_source_as_a(void)
{
    if (polar.source == current_source()) {
        return 1;
    }
    astro_set_status("Source changed since A: capture A and B again");
    return 0;
}

/* ML/ASTRO/POLAR.LOG: one line per polar frame with everything needed to recompute it on a
 * desktop (full WCS, time, site, axis), for checking a session that went wrong at the sky. */
#define POLAR_LOG "POLAR.LOG"

static void log_frame(const char *step, const astro_solve_result *r)
{
    const astro_wcs *w = &r->sky.wcs;
    astro_site site;
    int have_site = astro_location_site(&site);

    astro_card_append_line(
        POLAR_LOG, "%s t=%d utcoff=%d site=%d,%d,%d src=%d fov=%d n=%d wcs=%d,%d,%d,%d,%d,%d,%d,%d",
        step, (int)astro_now_utc(), astro_cfg_utc_offset, have_site, have_site ? site.latitude : 0,
        have_site ? site.longitude : 0, current_source(), r->sky.fov_cdeg, r->sky.matched,
        (int)w->ra0, (int)w->dec0, (int)w->m_q24[0], (int)w->m_q24[1], (int)w->m_q24[2],
        (int)w->m_q24[3], (int)w->t_q16[0], (int)w->t_q16[1]);
}

/* Every frame must share A's pixel geometry, or the axis pixel means nothing. A photo the
 * camera tags as portrait (Auto rotate on, camera rolled past ~45 degrees by the RA turn) is
 * shown rotated and shrunk in playback: its field width per 360 pixels jumps by ~1.5x. */
#define SCALE_TOLERANCE 20 /* 1/20: 5 % */

static int same_scale_as_a(const astro_solve_result *result)
{
    int a = polar.first_fov;
    int difference = result->sky.fov_cdeg - a;
    if (!a || SCALE_TOLERANCE * (difference < 0 ? -difference : difference) <= a) {
        return 1;
    }
    astro_set_status("Image scale changed: set Auto rotate Off, redo A and B");
    return 0;
}

/* "   Q: stop" on the Live View HUD; the full-screen view shows its own key line. */
static const char *stop_hint(void)
{
    static char hint[16];
    if (polar.offscreen) {
        return "";
    }
    snprintf(hint, sizeof(hint), "   %s: stop", astro_q_key());
    return hint;
}

static void show(int color)
{
    polar.text_color = color;
    if (!polar.offscreen) {
        astro_hud(polar.text, color);
    }
}

/* Live View after a settling delay, a photo, or the replay file. Photos and replay frames are
 * also kept for the full-screen view. */
static int capture_and_solve(astro_solve_result *result, const char *replay_file)
{
    uint8_t *image = astro_image();
    int source = current_source();

    if (source != SOURCE_LIVEVIEW) {
        int read = source == SOURCE_REPLAY ? astro_capture_pgm(image, replay_file)
                                           : astro_capture_photo(image);
        if (!read) {
            return 0; /* status set by the reader */
        }
        if (!astro_result_keep_frame(image)) {
            astro_set_status("Out of RAM for the polar view");
            return 0;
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
    } else if (second && !same_source_as_a()) {
        /* status set */
    } else if (capture_and_solve(&result, second ? REPLAY_B : REPLAY_A)) {
        if (second) {
            log_frame("B", &result);
        }
        if (!second) {
            astro_card_append_line(POLAR_LOG, "---- new session");
            log_frame("A", &result);
            polar.first = result.sky.wcs;
            polar.first_fov = result.sky.fov_cdeg;
            polar.source = current_source();
            polar.step = 1;
            astro_set_status("A solved. Rotate RA 30-90 deg, then capture B");
        } else if (same_scale_as_a(&result)) {
            astro_polar_status status = astro_polar_find_axis(
                &polar.first, &result.sky.wcs, ASTRO_IMAGE_WIDTH, ASTRO_IMAGE_HEIGHT, &polar.axis);
            astro_card_append_line(POLAR_LOG, "AXIS status=%d radec=%d,%d rot=%d px=%d,%d",
                                   (int)status, (int)polar.axis.axis_ra, (int)polar.axis.axis_dec,
                                   (int)polar.axis.rotation, (int)polar.axis.axis_x_q4,
                                   (int)polar.axis.axis_y_q4);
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
    astro_notify(NOTIFY_MS, "Polar: %s", astro_status());
}

/* "Alt: lower 0.25  Az: move west 0.10  (0.27 deg off)". */
/* "Alt UP 0.25  Az LEFT 0.10 (east)  0.27 off": up/down and left/right as seen standing
 * behind the mount, facing the pole, for the knobs; the compass word as a cross-check. */
static void correction_text(const astro_polar_error *e, const astro_polar_moves *moves,
                            int have_site, char *out, int size)
{
    int alt = e->altitude_error < 0 ? -e->altitude_error : e->altitude_error;
    int az = e->azimuth_error < 0 ? -e->azimuth_error : e->azimuth_error;
    int off = (int)e->separation;

    if (e->separation < GOOD_ENOUGH) {
        snprintf(out, size, "ALIGNED (%d arcsec)%s", off * 36 / 100, stop_hint());
    } else if (!have_site) {
        snprintf(out, size, "%d.%02d deg off: move to the circle  (set location)", off / 10000,
                 off / 100 % 100);
    } else {
        snprintf(out, size, "Alt %s %d.%02d  Az %s %d.%02d (%s)  %d.%02d off",
                 moves->raise ? "UP" : "DOWN", alt / 10000, alt / 100 % 100,
                 moves->turn_left ? "LEFT" : "RIGHT", az / 10000, az / 100 % 100,
                 moves->toward_east ? "east" : "west", off / 10000, off / 100 % 100);
    }
}

/* Erases the previous guide, then draws `guide` (NULL: none). Call under BMP_LOCK. Offscreen
 * (photo/replay) it is only kept, for the full-screen view. */
static void replace_guide(const astro_polar_guide *guide)
{
    if (polar.guide_drawn && !polar.offscreen) {
        astro_draw_polar_guide(&astro_liveview_map, &polar.guide, ASTRO_POLAR_ARROW_COLOR, 1);
    }
    polar.guide_drawn = guide != NULL;
    if (guide) {
        polar.guide = *guide;
        if (!polar.offscreen) {
            astro_draw_polar_guide(&astro_liveview_map, guide, ASTRO_POLAR_ARROW_COLOR, 0);
        }
    }
}

static void erase_guide(void)
{
    if (polar.guide_drawn) {
        BMP_LOCK(
            astro_draw_polar_guide(&astro_liveview_map, &polar.guide, ASTRO_POLAR_ARROW_COLOR, 1));
    }
    polar.guide_drawn = 0;
}

int astro_polar_key(unsigned int key)
{
    if (!polar.session) {
        return 1;
    }
    if (key == MODULE_KEY_PRESS_SET) {
        polar.next = 1;
        return 0;
    }
    if (key == MODULE_KEY_Q) {
        astro_cancel();
        return 0;
    }
    return 1;
}

/* SET (or, with interval_ms, the interval) asks for the next frame; Q ends the session. */
static int wait_for_next(int interval_ms)
{
    polar.next = 0;
    polar.session = 1;
    for (int waited = 0; !astro_cancel_requested(); waited += 100) {
        if (polar.next || (interval_ms && waited >= interval_ms)) {
            polar.session = 0;
            return 1;
        }
        msleep(100);
    }
    polar.session = 0;
    return 0;
}

/* Photos (or replay frames) one at a time, each shown full screen with the arrow and the
 * instruction. Live View is too dim for faint polar fields; a 10 s photo is not. */
static void run_frames(astro_live_frame_fn on_frame, const char *replay_file, const char *name,
                       int interval_ms)
{
    char footer[48];
    int frames = 0, solved = 0;

    const char *frame = current_source() == SOURCE_REPLAY ? "frame" : "photo";
    if (interval_ms) {
        snprintf(footer, sizeof(footer), "Next %s in %d s   %s: stop", frame, interval_ms / 1000,
                 astro_q_key());
    } else {
        snprintf(footer, sizeof(footer), "SET: next %s   %s: stop", frame, astro_q_key());
    }
    do {
        astro_solve_result result;
        astro_result_hide();
        if (current_source() == SOURCE_PHOTO) {
            astro_notify(NOTIFY_MS, "%s: photo %d, hold still", name, frames + 1);
        }
        frames++;
        if (!capture_and_solve(&result, replay_file)) {
            if (astro_cancel_requested()) {
                break;
            }
            astro_notify(NOTIFY_MS, "%s: %s. SET: try again", name, astro_status());
            continue;
        }
        solved++;
        polar.guide_drawn = 0;
        polar.offscreen = 1;
        on_frame(NULL, ASTRO_SOLVE_OK, &result);
        polar.offscreen = 0;
        astro_set_status("%s", polar.text);
        astro_result_show_polar(&result, polar.text, polar.text_color,
                                polar.guide_drawn ? &polar.guide : NULL, footer);
        polar.guide_drawn = 0;
    } while (wait_for_next(interval_ms));
    astro_result_hide();
    gui_open_menu();
    astro_set_status("%s stopped: %d/%d frames solved", name, solved, frames);
}

/* Live View: call on_frame until Q. Photo or replay: see run_frames. */
static void run(astro_live_frame_fn on_frame, const char *replay_file, const char *name,
                int interval_ms)
{
    astro_live_stats stats = {0, 0};

    polar.guide_drawn = 0;
    polar.text[0] = 0;
    if (current_source() != SOURCE_LIVEVIEW) {
        run_frames(on_frame, replay_file, name, interval_ms);
        return;
    }
    if (!astro_liveview_ready()) {
        astro_set_status("Use 1x photo Live View");
        astro_notify(NOTIFY_MS, "Polar: %s", astro_status());
        return;
    }
    astro_live_loop(on_frame, NULL, &stats);
    erase_guide();
    astro_set_status("%s stopped: %d/%d frames solved", name, stats.solved, stats.frames);
}

static void adjust_frame(void *unused, astro_solve_status status, const astro_solve_result *result)
{
    astro_polar_error error;
    astro_site site;

    if (status != ASTRO_SOLVE_OK) {
        snprintf(polar.text, sizeof(polar.text), "%s%s", astro_solve_status_text(status),
                 stop_hint());
        show(COLOR_WHITE);
        return;
    }
    log_frame("ADJ", result);
    if (!same_scale_as_a(result)) {
        BMP_LOCK(replace_guide(NULL));
        snprintf(polar.text, sizeof(polar.text), "%s%s", astro_status(), stop_hint());
        show(COLOR_RED);
        return;
    }
    int have_site = site_or_hemisphere(&site);
    if (astro_polar_measure(&result->sky.wcs, polar.axis.axis_x_q4, polar.axis.axis_y_q4, &site,
                            astro_now_utc(), &error) != ASTRO_POLAR_OK) {
        snprintf(polar.text, sizeof(polar.text), "Axis outside the solved field%s", stop_hint());
        show(COLOR_WHITE);
        return;
    }
    astro_polar_moves moves = {0};
    astro_polar_guide guide = {
        polar.axis.axis_x_q4, polar.axis.axis_y_q4, error.pole_x_q4, error.pole_y_q4, 0, 0, 0};
    /* Without a location there is no zenith: one straight arrow and no knob directions. */
    if (have_site &&
        astro_polar_plan_moves(&result->sky.wcs, polar.axis.axis_x_q4, polar.axis.axis_y_q4, &site,
                               astro_now_utc(), &error, &moves) == ASTRO_POLAR_OK) {
        guide.has_elbow = moves.has_elbow;
        guide.elbow_x = moves.elbow_x_q4;
        guide.elbow_y = moves.elbow_y_q4;
    }
    astro_card_append_line(POLAR_LOG,
                           "ERR sep=%d alt=%d az=%d pole=%d,%d,%d elbow=%d,%d,%d up=%d left=%d "
                           "east=%d",
                           (int)error.separation, (int)error.altitude_error,
                           (int)error.azimuth_error, error.pole_projectable, (int)error.pole_x_q4,
                           (int)error.pole_y_q4, moves.has_elbow, (int)moves.elbow_x_q4,
                           (int)moves.elbow_y_q4, moves.raise, moves.turn_left, moves.toward_east);
    BMP_LOCK(replace_guide(error.pole_projectable ? &guide : NULL));
    correction_text(&error, &moves, have_site, polar.text, sizeof(polar.text));
    show(error.separation < GOOD_ENOUGH ? COLOR_GREEN1 : COLOR_YELLOW);
}

void astro_polar_adjust(void)
{
    if (polar.step < 2) {
        astro_set_status("Capture A and B first");
        return;
    }
    if (!same_source_as_a()) {
        return;
    }
    run(adjust_frame, REPLAY_B, "Adjust", 0);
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
        snprintf(polar.text, sizeof(polar.text), "%s: aim at the pole region%s",
                 astro_solve_status_text(status), stop_hint());
        show(COLOR_WHITE);
        return;
    }
    astro_remember_solution(result);
    int north = north_hemisphere(result->sky.dec);
    if (astro_polar_point_to_pole(&result->sky.wcs, ASTRO_IMAGE_WIDTH, ASTRO_IMAGE_HEIGHT, north,
                                  astro_now_utc(), &pointer) != ASTRO_POLAR_OK) {
        snprintf(polar.text, sizeof(polar.text), "Bad solution%s", stop_hint());
        show(COLOR_WHITE);
        return;
    }

    /* From the frame centre (Q4) to the pole, or towards it. */
    astro_polar_guide guide = {
        ASTRO_IMAGE_WIDTH * 8, ASTRO_IMAGE_HEIGHT * 8, pointer.tip_x_q4, pointer.tip_y_q4, 0, 0, 0};
    BMP_LOCK(replace_guide(&guide));
    if (pointer.in_frame) {
        snprintf(polar.text, sizeof(polar.text), "%s in frame (%d.%d deg): Capture A%s",
                 pole_name(north), (int)(pointer.separation / 10000),
                 (int)(pointer.separation / 1000 % 10), stop_hint());
    } else {
        snprintf(polar.text, sizeof(polar.text), "%s %d deg away: follow arrow", pole_name(north),
                 (int)((pointer.separation + 5000) / 10000));
        append_aim(polar.text, sizeof(polar.text), north);
    }
    show(pointer.in_frame ? COLOR_GREEN1 : COLOR_YELLOW);
}

void astro_polar_find(void)
{
    run(find_frame, REPLAY_A, "Find pole", 0);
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
        snprintf(polar.text, sizeof(polar.text), "%s%s", astro_solve_status_text(status),
                 stop_hint());
        show(COLOR_WHITE);
        return;
    }
    if (!same_scale_as_a(result)) {
        snprintf(polar.text, sizeof(polar.text), "%s%s", astro_status(), stop_hint());
        show(COLOR_RED);
        return;
    }
    if (!drift.have_reference) {
        drift.reference = result->sky.wcs;
        drift.reference_time = now;
        drift.have_reference = 1;
    }
    int32_t elapsed = (int32_t)(now - drift.reference_time);
    if (elapsed < DRIFT_MIN_S) {
        snprintf(polar.text, sizeof(polar.text), "Drift: tracking on, measuring %d s...%s",
                 (int)elapsed, stop_hint());
        show(COLOR_WHITE);
        return;
    }
    if (!astro_drift_measure(&drift.reference, &result->sky.wcs, ASTRO_IMAGE_WIDTH,
                             ASTRO_IMAGE_HEIGHT, elapsed, astro_image_width_px(), &d)) {
        snprintf(polar.text, sizeof(polar.text), "Bad solution%s", stop_hint());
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
        astro_notify(NOTIFY_MS, "Polar: %s", astro_status());
        return;
    }
    if (polar.step >= 1 && !same_source_as_a()) {
        return;
    }
    drift.have_reference = 0;
    drift.result[0] = 0;
    run(drift_frame, NULL, "Drift check", DRIFT_PHOTO_MS);
    if (drift.result[0]) {
        astro_set_status("%s", drift.result);
    }
}
