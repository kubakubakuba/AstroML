/* SPDX-License-Identifier: GPL-2.0-only */
/* Greedy word wrap: ML's NotifyBox and bmp_printf draw one long line off the screen edge. */
#include "text_wrap.h"

/* Width of out[start..end), measured in place by terminating it there for a moment. */
static int segment_width(char *out, int start, int end, astro_text_width_fn width, void *context)
{
    char saved = out[end];
    out[end] = 0;
    int w = width(out + start, context);
    out[end] = saved;
    return w;
}

int astro_wrap_text(const char *text, int max_width, astro_text_width_fn width, void *context,
                    char *out, int size)
{
    int n = 0;
    if (size <= 0) {
        return 0;
    }
    while (text[n] && n < size - 1) {
        out[n] = text[n];
        n++;
    }
    out[n] = 0;

    int lines = 1;
    int start = 0;     /* first character of the current line */
    int last_gap = -1; /* the last space on the current line, where it can break */
    for (int i = 0; i <= n; i++) {
        char c = out[i];
        if (c != ' ' && c != '\n' && c != 0) {
            continue;
        }
        /* The line would end with the word before i: break at the previous gap if too wide. */
        if (last_gap >= 0 && segment_width(out, start, i, width, context) > max_width) {
            out[last_gap] = '\n';
            start = last_gap + 1;
            lines++;
        }
        if (c == '\n') {
            start = i + 1;
            last_gap = -1;
            lines++;
        } else {
            last_gap = i;
        }
    }
    return lines;
}
