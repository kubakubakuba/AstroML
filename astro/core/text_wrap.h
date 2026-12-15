/* SPDX-License-Identifier: GPL-2.0-only */
/* Word wrap for on-screen messages. Pure logic: the caller measures text in its own font. */
#ifndef ASTRO_TEXT_WRAP_H
#define ASTRO_TEXT_WRAP_H

/* Width of a NUL-terminated string in pixels. */
typedef int (*astro_text_width_fn)(const char *text, void *context);

/* Copies text into out (truncated to size - 1 bytes), turning spaces into '\n' so that no line
 * is wider than max_width. A single word wider than max_width keeps a line of its own. Line
 * breaks already in the text are kept. Returns the number of lines. */
int astro_wrap_text(const char *text, int max_width, astro_text_width_fn width, void *context,
                    char *out, int size);

#endif
