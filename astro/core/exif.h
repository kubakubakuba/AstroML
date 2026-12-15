/* SPDX-License-Identifier: GPL-2.0-only */
/* Minimal, bounds-checked EXIF reader: capture time and GPS fix from a JPEG or CR2 header. */
#ifndef ASTRO_EXIF_H
#define ASTRO_EXIF_H

#include <stdint.h>
#include "astro_time.h"

/* Callers pass the first bytes of the file. That holds a JPEG's whole APP1 segment (at most
 * 4 + 65533 bytes after SOI) and a CR2's IFD0 and EXIF time, but not always a CR2's GPS block:
 * a 6D puts it behind the maker notes, ~69 KB in. See astro_exif_gps_beyond. */
#define ASTRO_EXIF_HEAD_BYTES (65536 + 64)

/* The GPS block and its values fit in this many bytes from its start (a 6D: ~1.8 KB). */
#define ASTRO_EXIF_GPS_WINDOW_BYTES 4096

typedef struct {
    int has_capture_time;
    astro_datetime capture_local; /* DateTimeOriginal: camera clock, local time */
    int has_gps;
    int32_t latitude;  /* 1e-4 degree, north positive */
    int32_t longitude; /* 1e-4 degree, east positive */
    int32_t altitude_m;
    int has_gps_time;
    astro_datetime gps_utc; /* GPSDateStamp + GPSTimeStamp */
} astro_exif;

/* Returns 1 if the buffer is a JPEG or TIFF/CR2 with an EXIF block (fields that are absent
 * are flagged in out), 0 otherwise. Never reads outside [data, data + size). */
int astro_exif_parse(const uint8_t *data, uint32_t size, astro_exif *out);

/* For a TIFF/CR2 head that astro_exif_parse found no GPS in: returns 1 and the file offset
 * of the GPS IFD when IFD0 points to one that may lie (partly) beyond the head, else 0. */
int astro_exif_gps_beyond(const uint8_t *head, uint32_t head_size, uint32_t *gps_offset);

/* Reads the GPS fields into out (other fields are kept) from `window`, the bytes of the same
 * file starting at file offset gps_offset; the byte order comes from the head. Returns
 * out->has_gps. Never reads outside the window. */
int astro_exif_parse_gps_window(const uint8_t *head, uint32_t head_size, const uint8_t *window,
                                uint32_t window_size, uint32_t gps_offset, astro_exif *out);

#endif
