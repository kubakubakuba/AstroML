/* SPDX-License-Identifier: GPL-2.0-only */
/* 360x240 8-bit luma frames from Live View, playback or a test file. */
#ifndef ASTRO_CAPTURE_H
#define ASTRO_CAPTURE_H

#include <stdint.h>

/* Photo-mode Live View at 1x zoom: the only mode the solver's scale assumptions fit. */
int astro_liveview_ready(void);

/* Downscaled luma of the current Live View (or playback) YUV buffer. */
int astro_capture_display(uint8_t *image);

/* ML/ASTRO/TEST.PGM or TEST<index>.PGM: strict "P5\n360 240\n255\n" header. */
int astro_capture_test_file(uint8_t *image, int index);
/* Any ML/ASTRO/<name> with the same strict header (polar replay frames). */
int astro_capture_pgm(uint8_t *image, const char *name);

/* Worker: takes a photo with the camera's current exposure settings, then reads it back from
 * playback as the 360x240 analysis image. Blocks for the exposure; Q ends the wait for the
 * file. Returns 0 with a status on failure. */
int astro_capture_photo(uint8_t *image);

/* Worker: the newest photo on the card, read back from playback (which then closes). */
int astro_capture_last_photo(uint8_t *image);
const char *astro_test_file_name(int index);

/* Cheap hash of the displayed playback photo, to notice when the user changes photos. */
uint32_t astro_playback_signature(void);

#endif
