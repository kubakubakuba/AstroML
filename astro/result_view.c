/* SPDX-License-Identifier: GPL-2.0-only */
/* Result screen: the captured frame contrast-stretched to 600x400, overlays on top. Also the
 * polar photo/replay screen, which adds the polar guide and its instruction. */
#include <dryos.h>
#include <bmp.h>
#include <gui-common.h>
#include <mem.h>
#include <menu.h>
#include <powersave.h>
#include <string.h>
#include "camera.h"
#include "draw.h"
#include "overlay.h"
#include "result_view.h"
#include "state.h"

#define VIEW_X            60
#define VIEW_Y            30
#define VIEW_W            600
#define VIEW_H            400
#define LOW_PERMILLE      10  /* black point: 1 % of samples darker */
#define HIGH_PERMILLE     998 /* white point: 0.2 % brighter */
#define MIN_RANGE         10
#define MENU_CLOSE_MS     350
#define PLAY_SWITCH_STEPS 30 /* 100 ms each */
#define CAPTION_W         696

/* Image -> screen scale 5/3 (360 -> 600). */
static const astro_map view_map = {
    5, 3, VIEW_X, VIEW_Y, VIEW_X, VIEW_Y, VIEW_X + VIEW_W - 1, VIEW_Y + VIEW_H - 1};

static struct {
    uint8_t *frame;
    uint8_t lut[256]; /* display stretch only; the solver never sees it */
    astro_solve_result result;
    astro_scene scene;
    int polar; /* polar replay: caption and arrow instead of "SKY FOUND" */
    int has_guide;
    astro_polar_guide guide;
    char caption[96];
    int caption_color;
    char footer[48];
    volatile int visible;
    int canon_paused;          /* Canon's own drawing (GPS icon, info) is held off while we show */
    int entered_play;          /* we switched to playback for the view, so we switch back */
    volatile int leaving_play; /* that switch back was requested and may still be pending */
} view;

/* Canon keeps repainting its shooting screen (clock, battery, GPS icon) into the same overlay,
 * through the 1 Hz redraw and past ML's front-buffer hold (seen in QEMU). Its playback screen
 * repaints nothing on its own, so the view is shown over playback, with Canon held off too. */
static void pause_canon(void)
{
    if (!view.canon_paused) {
        canon_gui_disable_front_buffer();
        view.canon_paused = 1;
    }
}

static void resume_canon(void)
{
    if (view.canon_paused) {
        view.canon_paused = 0;
        canon_gui_enable_front_buffer(1); /* and let Canon repaint its screen */
    }
}

int astro_result_keep_frame(const uint8_t *image)
{
    if (!view.frame) {
        view.frame = malloc(ASTRO_IMAGE_BYTES);
    }
    if (view.frame) {
        memcpy(view.frame, image, ASTRO_IMAGE_BYTES);
    }
    return view.frame != NULL;
}

static int percentile(const uint16_t *histogram, int threshold)
{
    int count = 0;
    for (int level = 0; level < 256; level++) {
        count += histogram[level];
        if (count > threshold) {
            return level;
        }
    }
    return 255;
}

static int clamp_percent(int value)
{
    if (value < 0) {
        return 0;
    }
    return value > 100 ? 100 : value;
}

/* Percentile stretch so faint stars are visible on the LCD. */
static void build_lut(void)
{
    uint16_t histogram[256] = {0};
    int samples = 0;

    for (int i = 0; i < ASTRO_IMAGE_BYTES; i += 4) {
        histogram[view.frame[i]]++;
        samples++;
    }
    int black = percentile(histogram, samples * LOW_PERMILLE / 1000);
    int white = percentile(histogram, samples * HIGH_PERMILLE / 1000);
    if (white <= black + MIN_RANGE) {
        white = black + MIN_RANGE;
    }
    for (int level = 0; level < 256; level++) {
        int value = clamp_percent((level - black) * 100 / (white - black));
        view.lut[level] = (uint8_t)COLOR_GRAY(value);
    }
}

/* Worker only: entering playback blocks until Canon has switched. */
static void open_view(void)
{
    build_lut();
    gui_stop_menu();
    msleep(MENU_CLOSE_MS);
    /* Reopened right after a hide (polar photo loop): let that switch back finish first, or
     * playback would look like the user's own and never be left. */
    for (int i = 0; i < PLAY_SWITCH_STEPS && view.leaving_play && is_play_or_qr_mode(); i++) {
        msleep(100);
    }
    view.leaving_play = 0;
    if (!is_play_or_qr_mode()) {
        enter_play_mode();
        view.entered_play = 1;
    }
    view.visible = 1;
    display_on();
    bmp_on();
    pause_canon();
    clrscr();
    astro_result_redraw();
}

void astro_result_show(const astro_solve_result *result, const astro_scene *scene)
{
    if (!view.frame) {
        return;
    }
    view.result = *result;
    view.scene = *scene;
    view.polar = 0;
    open_view();
}

void astro_result_show_polar(const astro_solve_result *result, const char *caption, int color,
                             const astro_polar_guide *guide, const char *footer)
{
    if (!view.frame) {
        return;
    }
    view.result = *result;
    astro_build_overlay(result, &view.scene);
    view.polar = 1;
    view.has_guide = guide != NULL;
    if (guide) {
        view.guide = *guide;
    }
    snprintf(view.caption, sizeof(view.caption), "%s", caption);
    view.caption_color = color;
    snprintf(view.footer, sizeof(view.footer), "%s", footer);
    open_view();
}

int astro_result_visible(void)
{
    return view.visible;
}

static void release_frame(void)
{
    free(view.frame);
    view.frame = NULL;
}

void astro_result_release(void)
{
    view.visible = 0;
    resume_canon();
    BMP_LOCK(release_frame());
}

void astro_result_hide(void)
{
    if (!view.visible && !view.canon_paused) {
        return; /* nothing shown: leave the screen alone */
    }
    view.visible = 0;
    clrscr();
    resume_canon();
    if (view.entered_play) {
        /* Called from the key handler too, so only request the switch: waiting for it here
         * (as exit_play_qr_mode does) would stall the GUI task that performs it. */
        view.entered_play = 0;
        view.leaving_play = 1;
        SetGUIRequestMode(0);
    }
}

static void blit_frame(uint8_t *vram)
{
    for (int y = 0; y < VIEW_H; y++) {
        const uint8_t *row = view.frame + (y * 3 / 5) * ASTRO_IMAGE_WIDTH;
        uint8_t *out = vram + (y + VIEW_Y) * BMPPITCH + VIEW_X;
        for (int x = 0; x < VIEW_W; x++) {
            out[x] = view.lut[row[x * 3 / 5]];
        }
    }
}

/* One line above the frame: FONT_MED when it fits, else the narrower FONT_SMALL. */
static void draw_caption(void)
{
    int font = bmp_string_width(FONT_MED, view.caption) <= CAPTION_W ? FONT_MED : FONT_SMALL;
    bmp_printf(FONT(font, view.caption_color, COLOR_BLACK), 12, 2, "%s", view.caption);
}

static void draw_text(void)
{
    const astro_solve_result *r = &view.result;
    char target[64];

    if (view.polar) {
        draw_caption();
        bmp_printf(FONT(FONT_MED, COLOR_WHITE, COLOR_BLACK), 12, 432, "RA %s  Dec %s", r->ra_text,
                   r->dec_text);
        bmp_printf(FONT(FONT_SMALL, COLOR_WHITE, COLOR_BLACK), 12, 461, "%d stars   %s",
                   r->sky.matched, view.footer);
        return;
    }

    astro_target_status(&view.scene, target, sizeof(target));
    bmp_printf(FONT(FONT_MED, COLOR_YELLOW, COLOR_BLACK), 12, 2, "SKY FOUND   %d stars",
               r->sky.matched);
    bmp_printf(FONT(FONT_MED, COLOR_WHITE, COLOR_BLACK), 12, 432, "RA %s  Dec %s", r->ra_text,
               r->dec_text);
    if (target[0]) {
        bmp_printf(FONT(FONT_SMALL, COLOR_RED, COLOR_BLACK), 430, 438, "%s", target);
    }
    bmp_printf(FONT(FONT_SMALL, COLOR_WHITE, COLOR_BLACK), 12, 461,
               "%s %d.%02d s  lens ~%s  %s: back", r->hinted ? "Hinted" : "Blind",
               r->elapsed_ms / 1000, r->elapsed_ms % 1000 / 10, r->lens_text, astro_q_key());
}

/* Whole screen: frame, overlays, matched stars and text. Call under BMP_LOCK. */
static void paint(void)
{
    uint8_t *vram = bmp_vram();

    /* Checked again under the lock: the frame may have been released while waiting. */
    if (!vram || !view.visible || !view.frame) {
        return;
    }
    bmp_fill(COLOR_BLACK, 0, 0, 720, 480);
    blit_frame(vram);
    astro_draw_scene(&view.scene, &view_map, 0);
    astro_draw_matches(&view.result, &view_map);
    if (view.polar && view.has_guide) {
        astro_draw_polar_guide(&view_map, &view.guide, ASTRO_POLAR_ARROW_COLOR, 0);
    }
    draw_text();
}

void astro_result_redraw(void)
{
    if (!view.visible || !view.frame || gui_menu_shown()) {
        return;
    }
    display_on();
    bmp_on();
    BMP_LOCK(paint());
}
