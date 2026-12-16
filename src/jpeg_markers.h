// SPDX-License-Identifier: MIT
// Copyright (c) 2026 A'rpi - part of jpeg-nitro (https://github.com/gereoffy/jpeg-nitro)
// jpeg_markers.h (internal): walking a JPEG stream's marker segments, and reading its frame header and Huffman
// tables - shared by nitrojpeg, nitrodng (lossless JPEG), nitrodicom and the macOS viewer. As forgiving as
// nitrojpeg always was (show what can be decoded): bytes between segments that are not a marker are skipped, fill
// bytes (0xFF) too; SOI, TEM and RST0..7 carry no length and are passed over. Header-only.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "nitro_bytes.h"   // be16

typedef struct {
    const uint8_t *d;
    size_t len;
    size_t pos;   // where the search for the next marker starts: past the last segment (for SOS: its scan data)
} JpegWalk;

// Starts a walk after the stream's SOI; 0 if the data does not begin with one.
static inline int jw_start(JpegWalk *w, const uint8_t *d, size_t len) {
    w->d = d;
    w->len = len;
    w->pos = 2;
    return len >= 4 && d[0] == 0xFF && d[1] == 0xD8;
}

// The next segment: its marker (0xC0 ... 0xFE: SOFn, DHT, SOS, DQT, DRI, APPn ...); *seg its data after the length
// bytes, *sl their count, *at (if not NULL) where the segment begins (its 0xFF: the segment is *sl + 4 bytes).
// 0: none left (EOI, the data ended, or a length too short or past the end).
static inline unsigned jw_next(JpegWalk *w, const uint8_t **seg, size_t *sl, size_t *at) {
    const uint8_t *d = w->d;
    size_t len = w->len, pos = w->pos;
    for (;;) {
        while (pos < len && d[pos] != 0xFF) pos++;   // (not a marker: skipped)
        while (pos < len && d[pos] == 0xFF) pos++;   // (fill bytes)
        if (pos + 2 >= len) return 0;
        unsigned m = d[pos++];
        if (m == 0xD8 || m == 0x01 || (m >= 0xD0 && m <= 0xD7)) continue;   // SOI, TEM, RSTn: no length
        if (m == 0xD9) return 0;                                            // EOI
        size_t L = be16(d + pos);
        if (L < 2 || pos + L > len) return 0;
        if (at) *at = pos - 2;
        *seg = d + pos + 2;
        *sl = L - 2;
        w->pos = pos + L;
        return m;
    }
}

// A frame marker: SOF0 .. SOF15 (0xC0 .. 0xCF but DHT 0xC4, JPG 0xC8 and DAC 0xCC).
static inline int jpeg_is_sof(unsigned m) { return m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC; }

// A frame header (an SOFn segment).
typedef struct {
    int prec, height, width, ncomp;   // bits per sample, lines, samples per line, components
    const uint8_t *comp;              // ncomp x 3 bytes: id, H << 4 | V (sampling factors), quantisation table
} JpegSof;

// Reads a frame header from its segment (jw_next's *seg, *sl): 0; 1 if its component bytes are cut off (all but
// comp read); -1 if it is too short for even that.
static inline int jpeg_sof(const uint8_t *seg, size_t sl, JpegSof *f) {
    if (sl < 6) return -1;
    f->prec = seg[0];
    f->height = (int)be16(seg + 1);
    f->width = (int)be16(seg + 3);
    f->ncomp = seg[5];
    f->comp = seg + 6;
    return sl < 6 + 3 * (size_t)f->ncomp ? 1 : 0;
}

// One table of a DHT segment (jw_next's *seg, *sl), at q: its class (*tc: 0 DC, 1 AC) and id (*th), the code
// counts per length (bits[1..16]) and their total (*n; the values follow at q + 17). -1 if not a valid one.
static inline int jpeg_dht_table(const uint8_t *seg, size_t sl, size_t q, int *tc, int *th, uint8_t bits[17], int *n) {
    *tc = seg[q] >> 4;
    *th = seg[q] & 15;
    *n = 0;
    bits[0] = 0;
    for (int l = 1; l <= 16; l++) { bits[l] = seg[q + l]; *n += bits[l]; }
    return *th > 3 || *tc > 1 || q + 17 + (size_t)*n > sl ? -1 : 0;
}
