// SPDX-License-Identifier: MIT
// Copyright (c) 2026 A'rpi - part of jpeg-nitro (https://github.com/gereoffy/jpeg-nitro)
// nitropcx: see nitropcx.h
#include "nitropcx.h"
#include "nitro_os.h"   // parallel loop (a thread pool)

#include <stdlib.h>
#include <string.h>

static unsigned u16(const uint8_t *p) { return (unsigned)p[0] | (unsigned)p[1] << 8; }

int npcx_read_info(const uint8_t *d, size_t len, npcx_info *in) {
    memset(in, 0, sizeof *in);
    if (len < 128 || d[0] != 0x0a || d[1] > 5 || d[2] > 1) return -1;   // (version 0 .. 5; encoding: none, RLE)
    int bits = d[3], planes = d[65];
    unsigned x0 = u16(d + 4), y0 = u16(d + 6), x1 = u16(d + 8), y1 = u16(d + 10), bpl = u16(d + 66);
    if (x1 < x0 || y1 < y0 || !bpl || planes < 1 || planes > 4) return -1;
    if (bits != 1 && bits != 2 && bits != 4 && bits != 8) return -1;
    if (bits == 8 ? planes == 2 : bits * planes > 8) return -1;   // (8 bits: palette / grey, RGB, RGBA)
    in->width = (int)(x1 - x0 + 1);
    in->height = (int)(y1 - y0 + 1);
    in->bits = bits;
    in->planes = planes;
    in->bpl = (int)bpl;
    in->version = d[1];
    in->rle = d[2];
    in->palinfo = (int)u16(d + 68);
    return 0;
}

// ---------------------------------------------------------------------------
// the run-length data

typedef struct {
    size_t pos;      // the next byte of the data
    uint32_t left;   // what is left of a run (of val)
    uint8_t val;
} Run;

// The code at s[pos] (pos + 1 < len): a byte of the two high bits is a run of the next byte (its low six bits
// times; C0: none), any other is itself. Its value and count; returns its size. Without branches: in a
// picture of bright pixels every other byte is a run (a value of C0 or more can only be written as one).
static inline size_t code(const uint8_t *s, size_t pos, uint8_t *v, size_t *n) {
    uint8_t c = s[pos], x = s[pos + 1];
    int run = c >= 0xc0;
    *v = run ? x : c;
    *n = run ? (size_t)(c & 0x3f) : 1;
    return 1 + (size_t)run;
}

#define SLACK 72   // what unrle may write after the bytes asked for (a run is written 8 bytes at a time)

// The next n bytes of the image into dst (room for n + SLACK) from st (updated); returns how many there were.
static size_t unrle(const uint8_t *s, size_t len, int rle, Run *st, uint8_t *dst, size_t n) {
    size_t k = 0, pos = st->pos, c = 0;
    if (!rle) {
        k = pos < len ? MIN(n, len - pos) : 0;
        memcpy(dst, s + pos, k);
        st->pos += k;
        return k;
    }
    if (st->left) {   // a run going on from the row before
        k = MIN((size_t)st->left, n);
        memset(dst, st->val, k);
        st->left -= (uint32_t)k;
    }
    uint8_t v = 0;
    while (k < n && pos + 1 < len) {
        pos += code(s, pos, &v, &c);
        uint64_t w = v * 0x0101010101010101ull;
        memcpy(dst + k, &w, 8);
        if (c > 8) memset(dst + k + 8, v, c - 8);
        k += c;
    }
    if (k < n && pos + 1 == len && s[pos] < 0xc0) dst[k++] = s[pos++];   // (the data's last byte)
    st->pos = pos;
    if (k > n) {   // the last run goes on into the next row
        st->left = (uint32_t)(k - n);
        st->val = v;
        k = n;
    }
    return k;
}

// The first pass: where the image's bands (of bb bytes each) start in the data, into st[0 .. nb) (a band the
// data does not reach: at its end). The runs are carried on from row to row: the specification says a run
// ends with its row, a writer that lets it go on is read right this way too. Returns the bytes of the
// image there are (total, unless the file is cut off); *end: where the image data ends.
static size_t scan(const uint8_t *s, size_t len, int rle, size_t total, size_t bb, Run *st, int nb, size_t *end) {
    for (int k = 0; k < nb; k++) st[k] = (Run){len, 0, 0};
    if (!rle) {
        size_t have = len > 128 ? MIN(total, len - 128) : 0;
        for (int k = 0; k < nb && (size_t)k * bb < have; k++) st[k].pos = 128 + (size_t)k * bb;
        *end = 128 + have;
        return have;
    }
    size_t pos = 128, out = 0, next = 0, n;   // next: where band k starts in the image
    int k = 0;
    uint8_t v;
    while (out < total && pos + 1 < len) {
        pos += code(s, pos, &v, &n);
        for (; next < out + n; next = ++k < nb ? next + bb : SIZE_MAX)   // band k starts in this code: the rest of it after pos
            st[k] = (Run){pos, (uint32_t)(out + n - next), v};
        out += n;
    }
    if (out < total && pos + 1 == len && s[pos] < 0xc0) {   // (the data's last byte)
        if (next == out) st[k] = (Run){pos + 1, 1, s[pos]};
        out++;
        pos++;
    }
    *end = pos;
    return MIN(out, total);
}

// ---------------------------------------------------------------------------
// the colours

static const uint8_t g_ega[16][3] = {   // the standard EGA palette (CGA's 16 colours)
    {0, 0, 0},      {0, 0, 170},    {0, 170, 0},    {0, 170, 170},  {170, 0, 0},    {170, 0, 170},
    {170, 85, 0},   {170, 170, 170}, {85, 85, 85},  {85, 85, 255},  {85, 255, 85},  {85, 255, 255},
    {255, 85, 85},  {255, 85, 255}, {255, 255, 85}, {255, 255, 255}};

static void put(uint8_t pal[4], const uint8_t rgb[3]) {
    pal[0] = rgb[2];
    pal[1] = rgb[1];
    pal[2] = rgb[0];
    pal[3] = 255;
}

// The palette of an indexed image as B G R X (end: where the image data ends, the VGA palette may follow).
static void palette(const uint8_t *d, size_t len, const npcx_info *in, size_t end, uint8_t pal[256][4]) {
    int nb = in->bits * in->planes, n = 1 << nb;
    const uint8_t *h = d + 16;   // the header's 16 colours
    memset(pal, 0, 256 * 4);
    for (int i = 0; i < 256; i++) pal[i][3] = 255;
    if (nb == 1) {   // black and white
        memset(pal[1], 255, 4);
    } else if (nb <= 4) {
        int none = in->version == 0 || in->version == 3, zero = 1, distinct = 1;
        for (int i = 0; i < 48; i++) zero &= !h[i];
        for (int i = 0; i < 4; i++)
            for (int j = 0; j < i; j++) distinct &= !!memcmp(h + 3 * i, h + 3 * j, 3);
        if (in->bits == 2 && in->planes == 1 && (none || !distinct)) {
            // CGA: the background (any of the 16 colours), the palette of the other three
            int sel, bright;
            if (in->palinfo == 0) {   // PC Paintbrush up to 3: byte 19's bits (colour burst 0x80 left out)
                sel = h[3] >> 6 & 1;
                bright = h[3] >> 5 & 1;
            } else {                  // PC Paintbrush IV: the second colour's green and blue
                sel = h[4] <= h[5];
                bright = MAX(h[4], h[5]) > 200;
            }
            put(pal[0], g_ega[h[0] >> 4]);
            for (int i = 1; i < 4; i++) put(pal[i], g_ega[2 * i + sel + 8 * bright]);
        } else {
            const uint8_t *c = none || zero ? g_ega[0] : h;
            for (int i = 0; i < n; i++) put(pal[i], c + 3 * i);
        }
    } else {   // 256 colours: the VGA palette after the data (else grey)
        const uint8_t *v = NULL;
        if (end < len && len - end >= 769 && d[end] == 0x0c) v = d + end + 1;
        else if (len >= 769 && len - 769 >= end && d[len - 769] == 0x0c) v = d + len - 768;
        for (int i = 0; i < n; i++) {
            uint8_t g[3] = {(uint8_t)(i * 255 / (n - 1)), (uint8_t)(i * 255 / (n - 1)), (uint8_t)(i * 255 / (n - 1))};
            put(pal[i], v ? v + 3 * i : g);
        }
    }
}

// One row (the planes' bytes one after the other) -> B G R X; wx: the pixels the row's bytes hold.
static void convert_row(const npcx_info *in, const uint8_t *r, int wx, const uint8_t (*pal)[4], uint8_t *o) {
    int bits = in->bits, P = in->planes, x = 0;
    size_t bpl = (size_t)in->bpl;
    if (bits == 8 && P >= 3) {   // R G B (A) planes
        const uint8_t *R = r, *G = r + bpl, *B = r + 2 * bpl, *A = r + 3 * bpl;
        for (; x < wx; x++, o += 4) {
            if (P == 4) {
                int a = A[x];
                o[0] = (uint8_t)((B[x] * a + 127) / 255);
                o[1] = (uint8_t)((G[x] * a + 127) / 255);
                o[2] = (uint8_t)((R[x] * a + 127) / 255);
            } else {
                o[0] = B[x];
                o[1] = G[x];
                o[2] = R[x];
            }
            o[3] = 255;
        }
    } else if (bits == 8) {
        for (; x < wx; x++, o += 4) memcpy(o, pal[r[x]], 4);
    } else {   // packed pixels, the leftmost in the high bits; planes: the low bits of the index first
        int mask = (1 << bits) - 1;
        for (; x < wx; x++, o += 4) {
            int bit = x * bits, sh = 8 - bits - (bit & 7), v = 0;
            for (int p = 0; p < P; p++) v |= (r[p * bpl + (bit >> 3)] >> sh & mask) << (p * bits);
            memcpy(o, pal[v], 4);
        }
    }
    for (; x < in->width; x++, o += 4) o[0] = o[1] = o[2] = 0, o[3] = 255;   // (past a too short BytesPerLine)
}

int npcx_decode(const uint8_t *data, size_t len, const npcx_info *in, uint8_t *bgrx, size_t pitch, int nthreads, int *bands) {
    const int band = 32;
    int w = in->width, h = in->height, nb = (h + band - 1) / band;
    int wx = (int)MIN((long long)w, (long long)in->bpl * 8 / in->bits);
    size_t L = (size_t)in->bpl * in->planes, total = L * h, end;
    Run *st = malloc((size_t)nb * sizeof *st);
    if (!st) return -1;
    size_t have = scan(data, len, in->rle, total, L * band, st, nb, &end);
    uint8_t pal[256][4];
    if (!(in->bits == 8 && in->planes >= 3)) palette(data, len, in, end, pal);
    const uint8_t(*pl)[4] = (const uint8_t(*)[4])pal;
    volatile int err = 0;
    volatile int *errp = &err;
    int small = total < (1 << 18);   // (a small picture: on one thread)
    if (bands) *bands = small ? 1 : nb;
    nitro_parallel_n((size_t)nb, small ? 1 : nthreads, ^(size_t bi) {
        uint8_t *row = malloc(L + SLACK);
        if (!row) { *errp = 1; return; }
        Run s = st[bi];
        int y = (int)bi * band, y1 = MIN(h, y + band);
        for (; y < y1; y++) {
            size_t got = unrle(data, len, in->rle, &s, row, L);
            if (!got) break;
            memset(row + got, 0, L - got);
            convert_row(in, row, wx, pl, bgrx + pitch * y);
        }
        for (; y < y1; y++) {   // rows the data does not reach: black
            uint8_t *o = bgrx + pitch * y;
            for (int x = 0; x < w; x++, o += 4) o[0] = o[1] = o[2] = 0, o[3] = 255;
        }
        free(row);
    });
    free(st);
    return err ? -1 : have < total || wx < w;
}
